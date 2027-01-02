// The IDs live only within this miniport lifetime. Do not recycle an ID
// even on a different HBA or when a filter reattaches to the same LU.
static ULONGLONG
ImScsiNextBindingId()
{
    static DECLSPEC_ALIGN(8) volatile LONG64 next;
    LONG64 id;
    do
    {
        id = InterlockedCompareExchange64(&next, 0, 0);
        if (id == MAXLONGLONG)
            return 0;
    } while (InterlockedCompareExchange64(&next, id + 1, id) != id);
    return id + 1;
}

// Exclude ambiguous legacy attachment and protect the exact HBA before
// dropping the driver lock. Never nest driver and LU locks.
static pHW_HBA_EXT
ImScsiPinBindingAdapter(pHW_HBA_EXT Expected)
{
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    pHW_HBA_EXT adapter = NULL;
    ImScsiAcquireLock(&pMPDrvInfoGlobal->DrvInfoLock, &handle, irql);
    PLIST_ENTRY head = &pMPDrvInfoGlobal->ListMPHBAObj;
    if (!IsListEmpty(head) && head->Flink == head->Blink)
    {
        pHW_HBA_EXT only = CONTAINING_RECORD(head->Flink, HW_HBA_EXT, List);
        if ((!Expected || only == Expected) && !only->BindingClosed &&
            ExAcquireRundownProtection(&only->BindingRundown))
            adapter = only;
    }
    ImScsiReleaseLock(&handle, &irql);
    return adapter;
}

// Use the PnP parent as well as the Storport system port number. Never
// derive either from the first nonempty HBA used by the legacy query.
static bool
ImScsiReadBindingName(PDEVICE_OBJECT Pdo, const DEVPROPKEY* Key, PWCHAR Buffer, ULONG Size)
{
    DEVPROPTYPE type;
    ULONG bytes;
    return NT_SUCCESS(IoGetDevicePropertyData(Pdo, Key, LOCALE_NEUTRAL, 0,
        Size, Buffer, &bytes, &type)) && type == DEVPROP_TYPE_STRING &&
        bytes >= 2 * sizeof(WCHAR) && bytes <= Size && !(bytes & 1) &&
        Buffer[bytes / sizeof(WCHAR) - 1] == 0 && Buffer[0] != 0;
}

static bool
ImScsiBindingParent(pHW_LU_EXTENSION Lu)
{
    PVOID fdo = NULL, pdo = NULL, lower = NULL;
    STOR_ADDR_BTL8 address = {};
    address.Type = STOR_ADDRESS_TYPE_BTL8;
    address.AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
    pHW_HBA_EXT adapter = ImScsiPinBindingAdapter(Lu->pHBAExt);
    if (!adapter)
        return false;

    bool valid = StorPortGetSystemPortNumber(adapter, (PSTOR_ADDRESS)&address) == STOR_STATUS_SUCCESS &&
        address.Port <= MAXUCHAR &&
        StorPortGetDeviceObjects(adapter, &fdo, &pdo, &lower) == STOR_STATUS_SUCCESS &&
        pdo && fdo && ((PDEVICE_OBJECT)fdo)->DeviceType == FILE_DEVICE_CONTROLLER;
    if (valid)
        ObReferenceObject(pdo);
    ExReleaseRundownProtection(&adapter->BindingRundown);
    if (!valid)
        return false;

    // Do not wait on a PnP property while adapter shutdown waits on us.
    Lu->Binding.Port = address.Port;
    Lu->Binding.ControllerIdentity = fdo; // Opaque, only while this HBA is live.
    valid = ImScsiReadBindingName((PDEVICE_OBJECT)pdo, &DEVPKEY_Device_InstanceId,
        Lu->Binding.Parent, sizeof(Lu->Binding.Parent));
    ObDereferenceObject(pdo);
    return valid;
}

// Passive setup. The LU is already on LUList, but it is ineligible until
// the worker reference and the resources for its eventual join are ready.
void
ImScsiStageBinding(pHW_LU_EXTENSION Lu)
{
    if (!Lu->WriteOverlay || Lu->VMDisk || Lu->AWEAllocDisk || Lu->DeviceType != DIRECT_ACCESS_DEVICE)
        return;

    PFILE_OBJECT file = NULL;
    if (!NT_SUCCESS(ObReferenceObjectByHandle(Lu->WriteOverlay, FILE_READ_DATA | FILE_WRITE_DATA,
        *IoFileObjectType, KernelMode, (PVOID*)&file, NULL)))
        return;

    // Exclude RAM devices, including an AWEAlloc buffer initialized from a
    // file. The overlay open itself must be on a filesystem.
    if (!(file->Flags & (FO_DELETE_ON_CLOSE | FO_DIRECT_DEVICE_OPEN)) &&
        file->DeviceObject && file->DeviceObject->DeviceType != FILE_DEVICE_NULL && ImScsiBindingParent(Lu))
    {
        Lu->Binding.Cleanup = (pMP_WorkRtnParms)ExAllocatePoolWithTag(
            NonPagedPool, sizeof(MP_WorkRtnParms), MP_TAG_GENERAL);
        if (Lu->Binding.Cleanup)
        {
            Lu->Binding.File = file;
            return;
        }
    }
    ObDereferenceObject(file);
}

void
ImScsiPublishLun(pHW_LU_EXTENSION Lu)
{
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    pHW_HBA_EXT adapter = ImScsiPinBindingAdapter(Lu->pHBAExt);
    if (!adapter)
        return;
    ImScsiAcquireLock(&adapter->LUListLock, &handle, irql);
    if (Lu->Binding.File && Lu->WorkerThread && !KeReadStateEvent(&Lu->StopThread) &&
        !adapter->BindingClosed && !KeReadStateEvent(&pMPDrvInfoGlobal->StopWorker))
    {
        Lu->Binding.LunId = ImScsiNextBindingId();
    }
    ImScsiReleaseLock(&handle, &irql);
    ExReleaseRundownProtection(&adapter->BindingRundown);
}

// The returned LU is borrowed only under LUListLock. No LU or filter
// extension pointer crosses the driver boundary or survives this lock.
static pHW_LU_EXTENSION
ImScsiFindBindingLocked(pHW_HBA_EXT Adapter, ULONG Number)
{
    PLIST_ENTRY head = &Adapter->LUList;
    for (PLIST_ENTRY entry = head->Flink; entry != head; entry = entry->Flink)
    {
        pHW_LU_EXTENSION lu = CONTAINING_RECORD(entry, HW_LU_EXTENSION, List);
        if (lu->DeviceNumber.LongNumber == Number && lu->Binding.LunId &&
            !KeReadStateEvent(&lu->StopThread) && !KeReadStateEvent(&pMPDrvInfoGlobal->StopWorker) &&
            !Adapter->BindingClosed)
            return lu;
    }
    return NULL;
}

static NTSTATUS
ImScsiBindLocked(pHW_HBA_EXT Adapter, IMSCSI_OVERLAY_BINDING& Packet,
    PCWSTR Parent, PFILE_OBJECT File, PKEVENT& Revoked)
{
    pHW_LU_EXTENSION lu = ImScsiFindBindingLocked(Adapter, Packet.Number);
    if (!lu || lu->Binding.Port != Packet.Port ||
        !RtlEqualMemory(lu->Binding.Parent, Parent, sizeof(lu->Binding.Parent)))
        return STATUS_NO_SUCH_DEVICE;

    if (Packet.Operation == IMSCSI_BIND_VERIFY)
    {
        return Packet.LunId == lu->Binding.LunId && Packet.AttachmentId == lu->Binding.AttachmentId &&
            lu->Binding.Revoked && !KeReadStateEvent(lu->Binding.Revoked) ?
            STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    }

    if (lu->Binding.Revoked && !KeReadStateEvent(lu->Binding.Revoked))
        return STATUS_DEVICE_BUSY;

    if (Packet.Operation == IMSCSI_BIND_PROBE)
    {
        Packet.LunId = lu->Binding.LunId;
        return STATUS_SUCCESS;
    }
    if (Packet.LunId != lu->Binding.LunId || File != lu->Binding.File ||
        !Revoked || KeReadStateEvent(Revoked) || (File->Flags & FO_DELETE_ON_CLOSE))
        return STATUS_INVALID_DEVICE_STATE;

    Packet.AttachmentId = ImScsiNextBindingId();
    if (!Packet.AttachmentId)
        return STATUS_INTEGER_OVERFLOW;

    // Exchange references. Drop a previous, revoked registration outside
    // the lock. The old filter can only signal its own event.
    PKEVENT previous = lu->Binding.Revoked;
    lu->Binding.Revoked = Revoked;
    lu->Binding.AttachmentId = Packet.AttachmentId;
    Packet.ControllerIdentity = lu->Binding.ControllerIdentity;
    Revoked = previous;
    return STATUS_SUCCESS;
}

static NTSTATUS
ImScsiBindOverlay(PDEVICE_OBJECT Disk, IMSCSI_OVERLAY_BINDING& Packet)
{
    if (Packet.Size != sizeof(Packet) || Packet.Version != IMSCSI_BIND_VERSION ||
        Packet.BufferIdentity != &Packet || Packet.Capabilities != IMSCSI_BIND_REQUIRED ||
        Packet.Acknowledged || Packet.Reserved || Packet.ControllerIdentity ||
        Packet.Number >= IMSCSI_ALL_DEVICES)
        return STATUS_INVALID_PARAMETER;

    switch (Packet.Operation)
    {
    case IMSCSI_BIND_PROBE:
        if (Packet.LunId || Packet.AttachmentId || Packet.Overlay || Packet.Revoked)
            return STATUS_INVALID_PARAMETER;
        break;
    case IMSCSI_BIND_REGISTER:
        if (!Packet.LunId || Packet.AttachmentId || !Packet.Overlay || !Packet.Revoked)
            return STATUS_INVALID_PARAMETER;
        break;
    case IMSCSI_BIND_VERIFY:
        if (!Packet.LunId || !Packet.AttachmentId || Packet.Overlay || Packet.Revoked)
            return STATUS_INVALID_PARAMETER;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    WCHAR parent[IMSCSI_BIND_PARENT_LENGTH] = {};
    // The same Storport PDO can report mass storage during AddDevice
    // and disk when the worker verifies the binding. Check each request.
    const DEVICE_TYPE type = Disk->DeviceType;
    if ((type != FILE_DEVICE_DISK && type != FILE_DEVICE_MASS_STORAGE) ||
        !ImScsiReadBindingName(Disk, &DEVPKEY_Device_Parent, parent, sizeof(parent)))
        return STATUS_NO_SUCH_DEVICE;

    PFILE_OBJECT file = NULL;
    PKEVENT revoked = NULL;
    if (Packet.Operation == IMSCSI_BIND_REGISTER)
    {
        NTSTATUS status = ObReferenceObjectByHandle(Packet.Overlay, FILE_READ_DATA | FILE_WRITE_DATA,
            *IoFileObjectType, KernelMode, (PVOID*)&file, NULL);
        if (!NT_SUCCESS(status))
            return status;
        status = ObReferenceObjectByHandle(Packet.Revoked, EVENT_MODIFY_STATE | EVENT_QUERY_STATE,
            *ExEventObjectType, KernelMode, (PVOID*)&revoked, NULL);
        if (!NT_SUCCESS(status))
        {
            ObDereferenceObject(file);
            return status;
        }
    }

    NTSTATUS result = STATUS_NOT_SUPPORTED;
    pHW_HBA_EXT adapter = ImScsiPinBindingAdapter(NULL);
    if (adapter)
    {
        KLOCK_QUEUE_HANDLE handle;
        KIRQL irql = PASSIVE_LEVEL;
        ImScsiAcquireLock(&adapter->LUListLock, &handle, irql);
        result = ImScsiBindLocked(adapter, Packet, parent, file, revoked);
        ImScsiReleaseLock(&handle, &irql);
        ExReleaseRundownProtection(&adapter->BindingRundown);
    }

    if (file)
        ObDereferenceObject(file);
    if (revoked)
        ObDereferenceObject(revoked);
    return result;
}

static NTSTATUS
ImScsiBindingControl(PDEVICE_OBJECT Disk, PIRP Irp, PIO_STACK_LOCATION Stack)
{
    const auto& control = Stack->Parameters.DeviceIoControl;
    IMSCSI_OVERLAY_BINDING* packet = (IMSCSI_OVERLAY_BINDING*)Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_ACCESS_DENIED;
    if (Irp->RequestorMode == KernelMode && !Stack->FileObject &&
        KeGetCurrentIrql() == PASSIVE_LEVEL && PsGetCurrentProcess() == PsInitialSystemProcess &&
        packet && control.InputBufferLength == sizeof(*packet) &&
        control.OutputBufferLength == sizeof(*packet))
    {
        status = ImScsiBindOverlay(Disk, *packet);
        if (status == STATUS_SUCCESS)
            packet->Acknowledged = IMSCSI_BIND_REQUIRED;
    }
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = NT_SUCCESS(status) ? sizeof(*packet) : 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}
