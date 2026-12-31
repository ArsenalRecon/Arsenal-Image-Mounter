bool AIMWRFLTR_BINDING::Live(ULONGLONG Id) const
{
    return Revoked && Id && Id == AttachmentId && !KeReadStateEvent(Revoked);
}

void AIMWRFLTR_BINDING::Withdraw()
{
    if (Revoked)
        KeSetEvent(Revoked, IO_NO_INCREMENT, FALSE);
}

// Only after remove lock rundown.
void AIMWRFLTR_BINDING::Release()
{
    ASSERT(!Pending);
    if (Revoked)
    {
        ASSERT(KeReadStateEvent(Revoked));
        ObDereferenceObject(Revoked);
        *this = {};
    }
}

// AddDevice and the preparation worker run at PASSIVE_LEVEL. Send directly
// to the same disk PDO as the legacy overlay query, never via a user SRB.
static bool
AIMWrFltrBindingRequest(PDEVICE_OBJECT Disk, IMSCSI_OVERLAY_BINDING& Packet)
{
    IO_STATUS_BLOCK result = {};
    Packet.BufferIdentity = &Packet;
    Packet.Acknowledged = 0;
    IMSCSI_OVERLAY_BINDING expected;
    RtlCopyMemory(&expected, &Packet, sizeof(expected));
    expected.Acknowledged = IMSCSI_BIND_REQUIRED;
    NTSTATUS status = AIMWrFltrSynchronousDeviceControl(Disk, NULL, IRP_MJ_DEVICE_CONTROL,
        IOCTL_IMSCSI_BIND_OVERLAY, &Packet, sizeof(Packet), sizeof(Packet), &result);

    if (expected.Operation == IMSCSI_BIND_PROBE)
        expected.LunId = Packet.LunId;
    if (expected.Operation == IMSCSI_BIND_REGISTER)
    {
        if (!Packet.ControllerIdentity)
            return false;
        expected.ControllerIdentity = Packet.ControllerIdentity;
        expected.AttachmentId = Packet.AttachmentId;
    }

    return status == STATUS_SUCCESS && result.Information == sizeof(Packet) &&
        Packet.LunId && (Packet.Operation == IMSCSI_BIND_PROBE || Packet.AttachmentId) &&
        RtlEqualMemory(&expected, &Packet, sizeof(Packet));
}

static bool
AIMWrFltrProbeBinding(PDEVICE_OBJECT Disk, ULONG Port, ULONG Number,
    IMSCSI_OVERLAY_BINDING& Packet)
{
    Packet.Size = sizeof(Packet);
    Packet.Version = IMSCSI_BIND_VERSION;
    Packet.Capabilities = IMSCSI_BIND_REQUIRED;
    Packet.Operation = IMSCSI_BIND_PROBE;
    Packet.Port = Port;
    Packet.Number = Number;
    return AIMWrFltrBindingRequest(Disk, Packet);
}

// One unnamed notification event per registration. Both sides own an
// independent reference. A lost registration reply revokes even a binding
// that the adapter already installed. No callbacks or extension pointers.
static void
AIMWrFltrRegisterBinding(PDEVICE_EXTENSION Device, IMSCSI_OVERLAY_BINDING& Packet)
{
    if (!Device->WorkerThread || !Device->Statistics.Initialized ||
        Device->Statistics.IgnoreFlushBuffers || !Device->DiffFileObject ||
        (Device->DiffFileObject->Flags & FO_DELETE_ON_CLOSE))
        return;

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE event;
    ACCESS_MASK access = EVENT_MODIFY_STATE | EVENT_QUERY_STATE;
    if (!NT_SUCCESS(ZwCreateEvent(&event, access, &attributes, NotificationEvent, FALSE)))
        return;

    PKEVENT revoked = NULL;
    if (NT_SUCCESS(ObReferenceObjectByHandle(event, access, *ExEventObjectType,
        KernelMode, (PVOID*)&revoked, NULL)))
    {
        Packet.Operation = IMSCSI_BIND_REGISTER;
        Packet.Overlay = Device->DiffDeviceHandle;
        Packet.Revoked = event;
        if (AIMWrFltrBindingRequest(Device->PhysicalDeviceObject, Packet) &&
            !KeReadStateEvent(revoked))
        {
            Device->Binding.LunId = Packet.LunId;
            Device->Binding.AttachmentId = Packet.AttachmentId;
            Device->Binding.Port = Packet.Port;
            Device->Binding.Number = Packet.Number;
            Device->Binding.Revoked = revoked;
            Device->Binding.ControllerIdentity = Packet.ControllerIdentity;
            // Do not publish Preparation.AttachmentId until coordinated
            // stop and recovery have been qualified.
        }
        else
        {
            KeSetEvent(revoked, IO_NO_INCREMENT, FALSE);
            ObDereferenceObject(revoked);
        }
    }
    ZwClose(event);
}

bool
AIMWrFltrVerifyBinding(PDEVICE_EXTENSION Device)
{
    IMSCSI_OVERLAY_BINDING packet = {};
    packet.Size = sizeof(packet);
    packet.Version = IMSCSI_BIND_VERSION;
    packet.Capabilities = IMSCSI_BIND_REQUIRED;
    packet.Operation = IMSCSI_BIND_VERIFY;
    packet.Number = Device->Binding.Number;
    packet.Port = Device->Binding.Port;
    packet.LunId = Device->Binding.LunId;
    packet.AttachmentId = Device->Binding.AttachmentId;
    return Device->Binding.Live(Device->Preparation.AttachmentId) &&
        AIMWrFltrBindingRequest(Device->PhysicalDeviceObject, packet);
}
