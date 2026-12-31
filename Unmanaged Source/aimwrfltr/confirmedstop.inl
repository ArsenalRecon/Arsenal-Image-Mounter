// The outer IRP, remove lock, adapter open and packet all remain owned
// by the synchronous dispatch path. Cancellation only withdraws the offer.
// Hold no other locks while arming or disarming the cancel routine.
static DRIVER_CANCEL AIMWrFltrCancelStop;

static void
AIMWrFltrCancelStop(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    IMSCSI_STOP_DECISION* packet = (IMSCSI_STOP_DECISION*)Irp->Tail.Overlay.DriverContext[0];
    (void)AIMWrFltrWithdrawDecision(packet);
    IoReleaseCancelSpinLock(Irp->CancelIrql);
}

static NTSTATUS
AIMWrFltrSendStop(PDEVICE_EXTENSION Device, PIRP Irp, PDEVICE_OBJECT Target,
    IMSCSI_STOP_DECISION* Packet)
{
    KIRQL irql;
    IoAcquireCancelSpinLock(&irql);
    PVOID previous = Irp->Tail.Overlay.DriverContext[0];
    Irp->Tail.Overlay.DriverContext[0] = Packet;
    IoSetCancelRoutine(Irp, AIMWrFltrCancelStop);
    if (Irp->Cancel)
        (void)AIMWrFltrWithdrawDecision(Packet);
    IoReleaseCancelSpinLock(irql);

    PFILE_OBJECT adapter = Packet->AdapterOpen;
    IO_STATUS_BLOCK result = {};
    NTSTATUS status = AIMWrFltrSynchronousDeviceControl(Target, adapter,
        IRP_MJ_DEVICE_CONTROL, IOCTL_MINIPORT_PROCESS_SERVICE_IRP,
        Packet, sizeof(*Packet), sizeof(*Packet), &result);

    IoAcquireCancelSpinLock(&irql);
    IoSetCancelRoutine(Irp, NULL);
    Irp->Tail.Overlay.DriverContext[0] = previous;
    IoReleaseCancelSpinLock(irql);

    // Reconcile even if transport lost the reply. A winning abort may
    // already have released this owner and admitted another preparation.
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PAIMWRFLTR_CONFIRMED_REMOVE request =
        (PAIMWRFLTR_CONFIRMED_REMOVE)Irp->AssociatedIrp.SystemBuffer;
    PFILE_OBJECT release = NULL;
    KLOCK_QUEUE_HANDLE handle;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    bool accepted = AIMWrFltrWithdrawDecision(Packet) == IMSCSI_DECISION_ACCEPTED;
    if (Device->Binding.Pending == Packet)
    {
        Device->Binding.Pending = NULL;
        if (accepted)
        {
            release = AIMWrFltrAcceptPreparationLocked(Device, stack->FileObject,
                request->AttachmentId, request->PreparationId);
            ASSERT(release);
        }
    }
    AIMWrFltrReleaseLock(&handle, &irql);
    if (release)
        ObDereferenceObject(release);

    if (status != STATUS_SUCCESS)
        return NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status;

    if (result.Information != sizeof(*Packet) || Packet->Acknowledged != IMSCSI_BIND_REQUIRED ||
        Packet->BufferIdentity != Packet || Packet->Version != IMSCSI_BIND_VERSION ||
        Packet->AdapterOpen != adapter || Packet->Port != Device->Binding.Port ||
        Packet->Number != request->DeviceNumber ||
        Packet->LunId != Device->Binding.LunId || Packet->Revoked != Device->Binding.Revoked ||
        Packet->AttachmentId != request->AttachmentId || Packet->PreparationId != request->PreparationId ||
        (accepted ? Packet->Status != STATUS_SUCCESS : NT_SUCCESS(Packet->Status)))
        return STATUS_IO_DEVICE_ERROR;

    request->Result = accepted ? AIMWRFLTR_REMOVE_ACCEPTED : AIMWRFLTR_REMOVE_REFUSED;
    request->Status = Packet->Status;
    return STATUS_SUCCESS;
}

// Never send a private packet to an arbitrary caller-selected controller.
// Require the referenced top device itself to be the registered adapter
// FDO. An intervening adapter filter remains unsupported.
static NTSTATUS
AIMWrFltrSubmitStop(PDEVICE_EXTENSION Device, PIRP Irp, PFILE_OBJECT Adapter)
{
    PAIMWRFLTR_CONFIRMED_REMOVE request =
        (PAIMWRFLTR_CONFIRMED_REMOVE)Irp->AssociatedIrp.SystemBuffer;
    if (!Adapter->DeviceObject || (Adapter->Flags & FO_CLEANUP_COMPLETE))
    {
        request->Result = AIMWRFLTR_REMOVE_REFUSED;
        request->Status = STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }
    PDEVICE_OBJECT target = IoGetAttachedDeviceReference(Adapter->DeviceObject);
    NTSTATUS status = STATUS_SUCCESS;
    IMSCSI_STOP_DECISION* packet = NULL;
    if (target != Device->Binding.ControllerIdentity || target->DeviceType != FILE_DEVICE_CONTROLLER ||
        target->DriverObject != Device->PhysicalDeviceObject->DriverObject ||
        IoGetRelatedDeviceObject(Adapter) != target)
    {
        request->Result = AIMWRFLTR_REMOVE_REFUSED;
        request->Status = STATUS_ACCESS_DENIED;
    }
    else if (request->Operation == AIMWRFLTR_REMOVE_QUERY)
    {
        request->Result = AIMWRFLTR_REMOVE_SUPPORTED;
    }
    else if ((packet = new IMSCSI_STOP_DECISION) == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    else
    {
        RtlZeroMemory(packet, sizeof(*packet));
        packet->Version = IMSCSI_BIND_VERSION;
        packet->BufferIdentity = packet;
        packet->AdapterOpen = Adapter;
        packet->Number = request->DeviceNumber;
        packet->Port = Device->Binding.Port;
        packet->LunId = Device->Binding.LunId;
        packet->AttachmentId = request->AttachmentId;
        packet->PreparationId = request->PreparationId;
        packet->Revoked = Device->Binding.Revoked;

        KLOCK_QUEUE_HANDLE handle;
        KIRQL irql = PASSIVE_LEVEL;
        AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
        AIMWrFltrCheckRemoveLocked(Device, IoGetCurrentIrpStackLocation(Irp)->FileObject, request);
        if (!request->Result)
        {
            Device->Binding.Submitted = true;
            Device->Binding.Pending = packet;
        }
        AIMWrFltrReleaseLock(&handle, &irql);
        if (!request->Result)
            status = AIMWrFltrSendStop(Device, Irp, target, packet);

        delete packet;
    }
    ObDereferenceObject(target);
    return status;
}
