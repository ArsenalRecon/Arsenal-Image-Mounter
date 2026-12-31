C_ASSERT(sizeof(AIMWRFLTR_OWNER_BINDING) == 24);
C_ASSERT(FIELD_OFFSET(AIMWRFLTR_OWNER_BINDING, AttachmentId) == 8);
C_ASSERT(FIELD_OFFSET(AIMWRFLTR_OWNER_BINDING, DiskHandle) == 16);
C_ASSERT(IOCTL_AIMWRFLTR_BIND_OWNER == 0x8844F420UL);
C_ASSERT(sizeof(AIMWRFLTR_PREPARATION) == 40);
C_ASSERT(sizeof(AIMWRFLTR_CONFIRMED_REMOVE) == 48);

static NTSTATUS
AIMWrFltrCompleteOwner(PIRP Irp, NTSTATUS Status, ULONG_PTR Information = 0)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

// Validate in the issuing thread, before any work can be queued. On
// the qualified whole-disk route RAW can be the related device. Compare
// the actual disk object on the open with this attachment's lower disk.
static NTSTATUS
AIMWrFltrBindOwner(AIMWRFLTR_OWNER_DEVICE* Control, PDEVICE_EXTENSION Device, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    const auto& io = stack->Parameters.DeviceIoControl;
    PAIMWRFLTR_OWNER_BINDING request = (PAIMWRFLTR_OWNER_BINDING)Irp->AssociatedIrp.SystemBuffer;
    if (io.InputBufferLength < sizeof(*request) || io.OutputBufferLength < sizeof(*request))
        return STATUS_BUFFER_TOO_SMALL;
    if (io.InputBufferLength != sizeof(*request) || io.OutputBufferLength != sizeof(*request) ||
        !request || request->Size != sizeof(*request))
        return STATUS_INVALID_PARAMETER;
    if (request->Version != AIMWRFLTR_OWNER_VERSION)
        return STATUS_REVISION_MISMATCH;
    if (!request->AttachmentId || !request->DiskHandle || request->DiskHandle >= 0xFFFFFFFFUL)
        return STATUS_INVALID_PARAMETER;
    if (Irp->Tail.Overlay.Thread != PsGetCurrentThread() ||
        IoThreadToProcess(Irp->Tail.Overlay.Thread) != PsGetCurrentProcess())
        return STATUS_ACCESS_DENIED;
    if (Irp->Cancel)
        return STATUS_CANCELLED;
    if (request->AttachmentId != Device->Preparation.AttachmentId ||
        !Device->Binding.Live(request->AttachmentId))
        return STATUS_INVALID_DEVICE_STATE;

    PFILE_OBJECT disk;
    NTSTATUS status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)request->DiskHandle,
        FILE_READ_DATA | FILE_WRITE_DATA, *IoFileObjectType, UserMode, (PVOID*)&disk, NULL);
    if (!NT_SUCCESS(status))
        return status;

    bool matches = disk->DeviceObject == Device->TargetDeviceObject &&
        disk->DeviceObject && disk->DeviceObject->DeviceType == FILE_DEVICE_DISK &&
        (disk->Flags & (FO_VOLUME_OPEN | FO_CLEANUP_COMPLETE)) == FO_VOLUME_OPEN;
    ObDereferenceObject(disk);
    if (!matches)
        return STATUS_ACCESS_DENIED;

    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Control->Gate, &handle, irql);
    if (Control->Revoked || !Device->Binding.Live(request->AttachmentId))
        status = STATUS_DEVICE_REMOVED;
    else if (stack->FileObject->FsContext)
        status = STATUS_INVALID_DEVICE_STATE;
    else if (Irp->Cancel)
        status = STATUS_CANCELLED;
    else
    {
        stack->FileObject->FsContext = Control;
        request->DiskHandle = 0;
    }
    AIMWrFltrReleaseLock(&handle, &irql);
    return status;
}

// The last handle can close while the file object is still referenced.
// Pin the original disk only until rundown has handed off any active work.
// PnP revokes under this gate before running its own rundown and draining
// remove locks. Never take ListLock or complete an IRP under the gate.
static void
AIMWrFltrCleanupOwner(AIMWRFLTR_OWNER_DEVICE* Control, PFILE_OBJECT File, PIRP Irp)
{
    PDEVICE_EXTENSION disk = NULL;
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Control->Gate, &handle, irql);
    if (InterlockedExchangePointer(&File->FsContext, File) == Control && !Control->Revoked)
    {
        if (NT_SUCCESS(IoAcquireRemoveLock(&Control->Disk->RemoveLock, Irp)))
            disk = Control->Disk;
    }
    AIMWrFltrReleaseLock(&handle, &irql);

    if (disk)
    {
        AIMWrFltrRundownPreparation(disk, File, false);
        IoReleaseRemoveLock(&disk->RemoveLock, Irp);
    }
}

// FsContext belongs to this endpoint. NULL means unbound, Control means
// bound, and the file object itself marks cleanup. Duplicates share it.
NTSTATUS
AIMWrFltrOwnerDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT file = stack->FileObject;
    AIMWRFLTR_OWNER_DEVICE* control = (AIMWRFLTR_OWNER_DEVICE*)DeviceObject->DeviceExtension;
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    NTSTATUS status;
    switch (stack->MajorFunction)
    {
    case IRP_MJ_CREATE:
    {
        const auto& create = stack->Parameters.Create;
        if (!file || file->FileName.Length || file->RelatedFileObject ||
            (create.Options & FILE_DIRECTORY_FILE))
            return AIMWrFltrCompleteOwner(Irp, STATUS_OBJECT_NAME_INVALID);
        if (!create.SecurityContext)
            return AIMWrFltrCompleteOwner(Irp, STATUS_ACCESS_DENIED);

        // Each create is an independent session. Initialize the access
        // flags used by both validators on this newly created file object.
        SHARE_ACCESS share;
        IoSetShareAccess(create.SecurityContext->DesiredAccess, create.ShareAccess, file, &share);
        AIMWrFltrAcquireLock(&control->Gate, &handle, irql);
        status = control->Revoked ? STATUS_DEVICE_REMOVED : STATUS_SUCCESS;
        AIMWrFltrReleaseLock(&handle, &irql);
        return AIMWrFltrCompleteOwner(Irp, status, NT_SUCCESS(status) ? FILE_OPENED : 0);
    }

    case IRP_MJ_CLEANUP:
        if (file)
            AIMWrFltrCleanupOwner(control, file, Irp);
        return AIMWrFltrCompleteOwner(Irp, STATUS_SUCCESS);

    case IRP_MJ_CLOSE:
        return AIMWrFltrCompleteOwner(Irp, STATUS_SUCCESS);

    case IRP_MJ_DEVICE_CONTROL:
        break;

    default:
        return AIMWrFltrCompleteOwner(Irp, STATUS_INVALID_DEVICE_REQUEST);
    }

    if (!file || !file->ReadAccess || !file->WriteAccess ||
        Irp->RequestorMode != UserMode || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AIMWrFltrCompleteOwner(Irp, STATUS_ACCESS_DENIED);

    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    if (code != IOCTL_AIMWRFLTR_BIND_OWNER && code != IOCTL_AIMWRFLTR_PREPARATION &&
        code != IOCTL_AIMWRFLTR_CONFIRMED_REMOVE)
        return AIMWrFltrCompleteOwner(Irp, STATUS_INVALID_DEVICE_REQUEST);

    // Revoke under the same gate before draining the disk remove lock.
    // The existing dispatchers acquire their own locks for pending work.
    PDEVICE_EXTENSION device = NULL;
    AIMWrFltrAcquireLock(&control->Gate, &handle, irql);
    if (control->Revoked)
        status = STATUS_DEVICE_REMOVED;
    else if (code == IOCTL_AIMWRFLTR_BIND_OWNER && file->FsContext)
        status = STATUS_INVALID_DEVICE_STATE;
    else if (code != IOCTL_AIMWRFLTR_BIND_OWNER && file->FsContext != control)
        status = STATUS_ACCESS_DENIED;
    else
    {
        device = control->Disk;
        status = IoAcquireRemoveLock(&device->RemoveLock, &device);
    }
    AIMWrFltrReleaseLock(&handle, &irql);
    if (!NT_SUCCESS(status))
        return AIMWrFltrCompleteOwner(Irp, status);

    if (code == IOCTL_AIMWRFLTR_BIND_OWNER)
    {
        status = AIMWrFltrBindOwner(control, device, Irp);
        AIMWrFltrCompleteOwner(Irp, status, NT_SUCCESS(status) ? sizeof(AIMWRFLTR_OWNER_BINDING) : 0);
    }
    else if (code == IOCTL_AIMWRFLTR_PREPARATION)
        status = AIMWrFltrDispatchPreparation(device, Irp);
    else
        status = AIMWrFltrDispatchConfirmedRemove(device, Irp);

    IoReleaseRemoveLock(&device->RemoveLock, &device);
    return status;
}
