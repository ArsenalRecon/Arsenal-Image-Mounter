// The bound control open identifies the preparation owner.
// Capture the caller's adapter open before leaving the issuing thread.
static NTSTATUS
AIMWrFltrReferenceRemoveAdapter(PIRP Irp, PFILE_OBJECT* Adapter)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PAIMWRFLTR_CONFIRMED_REMOVE request =
        (PAIMWRFLTR_CONFIRMED_REMOVE)Irp->AssociatedIrp.SystemBuffer;
    ULONG input_length = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG output_length = stack->Parameters.DeviceIoControl.OutputBufferLength;
    if (input_length < sizeof(*request) || output_length < sizeof(*request))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (input_length != sizeof(*request) || output_length != sizeof(*request) ||
        !request || request->Size != sizeof(*request))
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (request->Version != AIMWRFLTR_REMOVE_VERSION)
    {
        return STATUS_REVISION_MISMATCH;
    }
    if (!AIMWrFltrValidRemoveRequest(request))
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (stack->MajorFunction != IRP_MJ_DEVICE_CONTROL || Irp->RequestorMode != UserMode ||
        !stack->FileObject || !stack->FileObject->ReadAccess || !stack->FileObject->WriteAccess ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || Irp->Tail.Overlay.Thread != PsGetCurrentThread() ||
        IoThreadToProcess(Irp->Tail.Overlay.Thread) != PsGetCurrentProcess())
    {
        return STATUS_ACCESS_DENIED;
    }
    if (Irp->Cancel)
    {
        return STATUS_CANCELLED;
    }

    return ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)request->AdapterHandle,
        FILE_READ_DATA | FILE_WRITE_DATA, *IoFileObjectType, UserMode, (PVOID*)Adapter, NULL);
}

// ListLock protects the owner and both IDs. A zero result admits the
// request for further validation outside the filter lock.
static void
AIMWrFltrCheckRemoveLocked(PDEVICE_EXTENSION Device, PFILE_OBJECT Owner,
    PAIMWRFLTR_CONFIRMED_REMOVE Request)
{
    const AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    Request->AdapterHandle = 0;
    Request->Result = AIMWRFLTR_REMOVE_REFUSED;
    if (Device->ShutdownThread)
    {
        Request->Status = STATUS_DEVICE_REMOVED;
    }
    else if (state.AttachmentId && Request->AttachmentId != state.AttachmentId)
    {
        Request->Status = STATUS_INVALID_DEVICE_STATE;
    }
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    else if (state.AttachmentId && (!Device->Binding.Live(Request->AttachmentId) ||
        Device->Binding.Number != Request->DeviceNumber))
    {
        Request->Status = STATUS_INVALID_DEVICE_STATE;
    }
#endif
    else if (Request->Operation == AIMWRFLTR_REMOVE_QUERY)
    {
        Request->Result = AIMWRFLTR_REMOVE_UNSUPPORTED;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
        if (state.AttachmentId && Device->Binding.ControllerIdentity)
            Request->Result = 0;
#endif
    }
    else if (!state.AttachmentId || Owner != state.Owner)
    {
        Request->Status = STATUS_ACCESS_DENIED;
    }
    else if (Request->PreparationId != state.PreparationId)
    {
        Request->Status = STATUS_INVALID_DEVICE_STATE;
    }
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    else if (Device->Binding.Submitted)
    {
        Request->Status = STATUS_DEVICE_BUSY;
    }
    else if (Device->Binding.ControllerIdentity)
    {
        Request->Result = 0;
    }
#endif
    else
    {
        Request->Status = STATUS_NOT_SUPPORTED;
    }
}

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
#include "confirmedstop.inl"
#endif

static NTSTATUS
AIMWrFltrDispatchConfirmedRemove(PDEVICE_EXTENSION Device, PIRP Irp)
{
    NTSTATUS status = IoAcquireRemoveLock(&Device->RemoveLock, Irp);
    bool acquired = NT_SUCCESS(status);
    if (acquired)
    {
        PFILE_OBJECT adapter = NULL;
        status = AIMWrFltrReferenceRemoveAdapter(Irp, &adapter);
        if (NT_SUCCESS(status))
        {
            KLOCK_QUEUE_HANDLE handle;
            KIRQL irql = PASSIVE_LEVEL;
            AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
            PAIMWRFLTR_CONFIRMED_REMOVE request =
                (PAIMWRFLTR_CONFIRMED_REMOVE)Irp->AssociatedIrp.SystemBuffer;
            AIMWrFltrCheckRemoveLocked(Device, IoGetCurrentIrpStackLocation(Irp)->FileObject, request);
            AIMWrFltrReleaseLock(&handle, &irql);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
            if (!request->Result)
                status = AIMWrFltrSubmitStop(Device, Irp, adapter);
#endif
            ObDereferenceObject(adapter);
        }
    }
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = NT_SUCCESS(status) ? sizeof(AIMWRFLTR_CONFIRMED_REMOVE) : 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    if (acquired)
    {
        IoReleaseRemoveLock(&Device->RemoveLock, Irp);
    }
    return status;
}
