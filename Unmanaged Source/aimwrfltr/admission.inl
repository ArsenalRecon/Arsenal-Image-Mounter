// All admission decisions and queue publication share ListLock. The
// worker is the only consumer. Direct writers retain their own remove
// locks until after they have left the admission count.
static NTSTATUS
AIMWrFltrMutationStatusLocked(PDEVICE_EXTENSION Device)
{
    if (Device->ShutdownThread)
    {
        return STATUS_DEVICE_REMOVED;
    }
    return Device->Preparation.Reserved() ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

static NTSTATUS
AIMWrFltrMutationStatus(PDEVICE_EXTENSION Device)
{
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    NTSTATUS status = AIMWrFltrMutationStatusLocked(Device);
    AIMWrFltrReleaseLock(&handle, &irql);
    return status;
}

static void
AIMWrFltrPublishLocked(PDEVICE_EXTENSION Device, PCACHED_IRP Item)
{
    InsertTailList(&Device->ListHead, &Item->ListEntry);
    KeSetEvent(&Device->ListEvent, IO_NO_INCREMENT, FALSE);
}

// Consumes the item on every path. An original IRP is marked pending
// only after admission succeeds and before the worker can see it.
NTSTATUS
AIMWrFltrQueueMutation(PDEVICE_EXTENSION Device, PCACHED_IRP Item)
{
    if (Item == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = IoAcquireRemoveLock(&Device->RemoveLock, Item);
    if (NT_SUCCESS(status))
    {
        KLOCK_QUEUE_HANDLE handle;
        KIRQL irql = PASSIVE_LEVEL;
        AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
        status = AIMWrFltrMutationStatusLocked(Device);
        if (NT_SUCCESS(status))
        {
            if (Item->Irp != NULL)
            {
                IoMarkIrpPending(Item->Irp);
                status = STATUS_PENDING;
            }
            AIMWrFltrPublishLocked(Device, Item);
        }
        AIMWrFltrReleaseLock(&handle, &irql);

        if (NT_SUCCESS(status))
        {
            return status;
        }
        IoReleaseRemoveLock(&Device->RemoveLock, Item);
    }
    delete Item;
    return status;
}

NTSTATUS
AIMWrFltrBeginDirectMutation(PDEVICE_EXTENSION Device)
{
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    NTSTATUS status = AIMWrFltrMutationStatusLocked(Device);
    if (NT_SUCCESS(status))
    {
        ++Device->Preparation.DirectMutations;
    }
    AIMWrFltrReleaseLock(&handle, &irql);
    return status;
}

void
AIMWrFltrEndDirectMutation(PDEVICE_EXTENSION Device, bool DeleteOnClose)
{
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    if (DeleteOnClose)
    {
        Device->Statistics.IgnoreFlushBuffers = TRUE;
    }
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    ASSERT(state.DirectMutations != 0);
    if (--state.DirectMutations == 0 && state.Queued != NULL)
    {
        // A direct completion can itself need the worker. Park the save
        // off the FIFO until the last such completion, never wait in it.
        AIMWrFltrPublishLocked(Device, state.Queued);
    }
    AIMWrFltrReleaseLock(&handle, &irql);
}

// The caller won the cancel-routine exchange. A parked item has no
// list links until the last direct mutation publishes it.
static PCACHED_IRP
AIMWrFltrUnlinkPreparationLocked(PDEVICE_EXTENSION Device)
{
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    PCACHED_IRP item = state.Queued;
    if (state.DirectMutations == 0)
    {
        RemoveEntryList(&item->ListEntry);
    }
    state.Queued = NULL;
    state.Owner = NULL;
    // The worker may have yielded the head to the cancel routine.
    KeSetEvent(&Device->ListEvent, IO_NO_INCREMENT, FALSE);
    return item;
}

static void
AIMWrFltrFailQueuedPreparation(PDEVICE_EXTENSION Device, PCACHED_IRP Item, NTSTATUS Status)
{
    Item->Irp->IoStatus.Status = Status;
    Item->Irp->IoStatus.Information = 0;
    IoCompleteRequest(Item->Irp, IO_NO_INCREMENT);
    IoReleaseRemoveLock(&Device->RemoveLock, Item);
    delete Item;
}

static DRIVER_CANCEL AIMWrFltrCancelPreparation;

static void
AIMWrFltrCancelPreparation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    IoReleaseCancelSpinLock(Irp->CancelIrql);

    PDEVICE_EXTENSION device = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    // The queued item owns a disk remove lock until completion.
    if (DeviceObject->DeviceType == IOCTL_AIMWRFLTR_BASE)
        device = ((AIMWRFLTR_OWNER_DEVICE*)DeviceObject->DeviceExtension)->Disk;
#endif
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&device->ListLock, &handle, irql);
    ASSERT(device->Preparation.Queued && device->Preparation.Queued->Irp == Irp);
    PCACHED_IRP item = AIMWrFltrUnlinkPreparationLocked(device);
    AIMWrFltrReleaseLock(&handle, &irql);

    AIMWrFltrFailQueuedPreparation(device, item, STATUS_CANCELLED);
}

// Reconcile only an irrevocable decision on this exact preparation.
// Return the reference to release outside all locks, or NULL to refuse.
inline PFILE_OBJECT
AIMWrFltrAcceptPreparationLocked(PDEVICE_EXTENSION Device, PFILE_OBJECT Owner,
    ULONGLONG AttachmentId, ULONGLONG PreparationId)
{
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    if (Device->ShutdownThread || !Owner || Owner != state.Owner ||
        !AttachmentId || AttachmentId != state.AttachmentId ||
        !PreparationId || PreparationId != state.PreparationId)
    {
        return NULL;
    }
    state.Owner = NULL;
    return Owner;
}

// ListLock protects the packet pointer. The miniport needs only the
// decision word, never this lock. The dispatch path owns packet storage.
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
// Return the previous state. An accepted decision cannot be withdrawn.
static LONG
AIMWrFltrWithdrawDecision(IMSCSI_STOP_DECISION* Packet)
{
    return InterlockedCompareExchange(&Packet->Decision, IMSCSI_DECISION_WITHDRAWN,
        IMSCSI_DECISION_OPEN);
}
#endif

// Abort, owner exit and PnP race acceptance on the same word. Even if
// submission has not returned yet, an accepted save must stay frozen.
static PFILE_OBJECT
AIMWrFltrReleasePreparationLocked(PDEVICE_EXTENSION Device)
{
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    ASSERT(state.Owner && state.PreparationId);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    IMSCSI_STOP_DECISION* packet = Device->Binding.Pending;
    Device->Binding.Pending = NULL;
    if (packet && AIMWrFltrWithdrawDecision(packet) == IMSCSI_DECISION_ACCEPTED)
    {
        return AIMWrFltrAcceptPreparationLocked(Device, state.Owner,
            state.AttachmentId, state.PreparationId);
    }
#endif
    PFILE_OBJECT release = state.Owner;
    state.Owner = NULL;
    state.PreparationId = 0;
    return release;
}

// A pending IRP pins its open. A completed preparation instead owns one
// reference. Neither the worker nor cleanup waits for the other to finish.
static void
AIMWrFltrRundownPreparation(PDEVICE_EXTENSION Device, PFILE_OBJECT Closing, bool Surprise)
{
    PCACHED_IRP item = NULL;
    PFILE_OBJECT release = NULL;
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    if (state.Owner && (!Closing || Closing == state.Owner))
    {
        if (state.PreparationId)
        {
            release = AIMWrFltrReleasePreparationLocked(Device);
        }
        else if (state.Queued)
        {
            if (IoSetCancelRoutine(state.Queued->Irp, NULL) != NULL)
            {
                item = AIMWrFltrUnlinkPreparationLocked(Device);
            }
        }
        else if (Closing)
        {
            // Save already claimed. Keep admission closed until it returns.
            state.OwnerCleanup = true;
        }
    }
    if (!Closing)
    {
        Device->ShutdownThread = true;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
        Device->Binding.Withdraw();
#endif
        if (Surprise)
        {
            Device->SurpriseRemoveDeviceSent = true;
        }
    }

    AIMWrFltrReleaseLock(&handle, &irql);

    if (release)
    {
        ObDereferenceObject(release);
    }
    if (item)
    {
        AIMWrFltrFailQueuedPreparation(Device, item, Closing ? STATUS_CANCELLED : STATUS_DEVICE_REMOVED);
    }
}

void
AIMWrFltrBeginRemoval(PDEVICE_EXTENSION Device, bool Surprise)
{
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (Device->OwnerControl)
    {
        AIMWRFLTR_OWNER_DEVICE* control =
            (AIMWRFLTR_OWNER_DEVICE*)Device->OwnerControl->DeviceExtension;
        KLOCK_QUEUE_HANDLE handle;
        KIRQL irql = PASSIVE_LEVEL;
        AIMWrFltrAcquireLock(&control->Gate, &handle, irql);
        control->Revoked = true;
        AIMWrFltrReleaseLock(&handle, &irql);
    }
#endif
    AIMWrFltrRundownPreparation(Device, NULL, Surprise);
}

NTSTATUS
AIMWrFltrCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION device = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    PFILE_OBJECT closing = IoGetCurrentIrpStackLocation(Irp)->FileObject;
    // Attachments without negotiated support keep the legacy pass-through.
    if (!closing || !device->Preparation.AttachmentId)
    {
        return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    }
    if (!NT_SUCCESS(IoAcquireRemoveLock(&device->RemoveLock, Irp)))
    {
        // Final removal already owns rundown and can detach the stack.
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    AIMWrFltrRundownPreparation(device, closing, false);
    NTSTATUS status = AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    IoReleaseRemoveLock(&device->RemoveLock, Irp);
    return status;
}

// Called with ListLock held. Only the winner of the cancel-routine
// exchange (worker, cancellation or rundown) may complete the item.
bool
AIMWrFltrClaimPreparationLocked(PDEVICE_EXTENSION Device, PLIST_ENTRY& Entry)
{
    PCACHED_IRP item = Device->Preparation.Queued;
    if (item == NULL || Entry != &item->ListEntry)
    {
        return false;
    }
    if (IoSetCancelRoutine(item->Irp, NULL) == NULL)
    {
        Entry = &Device->ListHead;
        return false;
    }
    Device->Preparation.Queued = NULL;
    return true;
}

static NTSTATUS
AIMWrFltrReservePreparationLocked(PDEVICE_EXTENSION Device, PIRP Irp,
    PIO_STACK_LOCATION Stack, PCACHED_IRP Item, PFILE_OBJECT& Release)
{
    if (Device->ShutdownThread)
    {
        return STATUS_DEVICE_REMOVED;
    }
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    PAIMWRFLTR_PREPARATION request =
        (PAIMWRFLTR_PREPARATION)Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = AIMWrFltrCheckPreparation(request,
        Stack->Parameters.DeviceIoControl.InputBufferLength,
        Stack->Parameters.DeviceIoControl.OutputBufferLength,
        Stack->FileObject, state, Device->Statistics.IgnoreFlushBuffers != 0,
        Irp->Cancel != FALSE);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (NT_SUCCESS(status) && request->Result == AIMWRFLTR_RESULT_READY &&
        !Device->Binding.Live(request->AttachmentId))
    {
        request->AttachmentId = 0;
        request->Result = AIMWRFLTR_RESULT_UNAVAILABLE;
    }
#endif
    if (!NT_SUCCESS(status) || request->Result != 0)
    {
        return status;
    }

    // The validator already matched the open, attachment and attempt.
    if (request->Operation == AIMWRFLTR_ABORT)
    {
        Release = AIMWrFltrReleasePreparationLocked(Device);
        if (state.PreparationId)
            return STATUS_INVALID_DEVICE_STATE;
        request->Result = AIMWRFLTR_RESULT_ABORTED;
        return STATUS_SUCCESS;
    }

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    // Cleanup can finish after the endpoint gate check but before we
    // reserve this open. Recheck under ListLock so cleanup either sees
    // the reservation or has already marked the file closed.
    if (Device->OwnerControl &&
        InterlockedCompareExchangePointer(&Stack->FileObject->FsContext, NULL, NULL) !=
            Device->OwnerControl->DeviceExtension)
        return STATUS_CANCELLED;
    if (!Device->Binding.Live(request->AttachmentId))
        return STATUS_DEVICE_REMOVED;
#endif

    // Only the test fixture publishes an attachment before qualification.
    if (request->Operation != AIMWRFLTR_PREPARE || state.NextId == ~0ULL)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Item == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!Device->WorkerThread)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    IoSetCancelRoutine(Irp, AIMWrFltrCancelPreparation);
    if (Irp->Cancel && IoSetCancelRoutine(Irp, NULL) != NULL)
    {
        return STATUS_CANCELLED;
    }
    // Until completion the pending IRP keeps the original open alive.
    IoMarkIrpPending(Irp);
    state.Owner = Stack->FileObject;
    state.Queued = Item;
    if (!state.DirectMutations)
    {
        AIMWrFltrPublishLocked(Device, Item);
    }
    return STATUS_PENDING;
}

static NTSTATUS
AIMWrFltrDispatchPreparation(PDEVICE_EXTENSION Device, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PAIMWRFLTR_PREPARATION request =
        (PAIMWRFLTR_PREPARATION)Irp->AssociatedIrp.SystemBuffer;
    PCACHED_IRP item = NULL;
    if (stack->Parameters.DeviceIoControl.InputBufferLength == sizeof(*request) &&
        request && request->Operation == AIMWRFLTR_PREPARE)
    {
        item = CACHED_IRP::CreateEnqueuedIrp(Irp);
    }

    PVOID tag = item ? (PVOID)item : (PVOID)Irp;
    NTSTATUS status = IoAcquireRemoveLock(&Device->RemoveLock, tag);
    bool acquired = NT_SUCCESS(status);
    if (acquired)
    {
        KLOCK_QUEUE_HANDLE handle;
        KIRQL irql = PASSIVE_LEVEL;
        AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
        PFILE_OBJECT release = NULL;
        status = AIMWrFltrReservePreparationLocked(Device, Irp, stack, item, release);
        AIMWrFltrReleaseLock(&handle, &irql);
        if (release)
        {
            ObDereferenceObject(release);
        }

        if (status == STATUS_PENDING)
        {
            // The worker or cancel routine now owns both item and lock.
            return status;
        }
    }
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = NT_SUCCESS(status) ? sizeof(*request) : 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    if (acquired)
    {
        IoReleaseRemoveLock(&Device->RemoveLock, tag);
    }
    delete item;
    return status;
}

// Only the worker gets here, after the last direct completion and
// earlier FIFO work. Do not hold ListLock across backing I/O.
NTSTATUS
AIMWrFltrRunPreparation(PDEVICE_EXTENSION Device, PCACHED_IRP Item)
{
    PIRP irp = Item->Irp;
    PAIMWRFLTR_PREPARATION reply =
        (PAIMWRFLTR_PREPARATION)irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Information = 0;
    bool available = !irp->Cancel && !Device->ShutdownThread;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    available = available && AIMWrFltrVerifyBinding(Device);
#endif
    if (available)
    {
        if (Device->Statistics.IgnoreFlushBuffers ||
            (Device->DiffFileObject && (Device->DiffFileObject->Flags & FO_DELETE_ON_CLOSE)))
        {
            reply->Result = AIMWRFLTR_RESULT_DISPOSABLE;
        }
        else
        {
            reply->Status = AIMWrFltrSaveDiffDevice(Device, &reply->FailedOperation);
            reply->Result = reply->Status == STATUS_SUCCESS ?
                AIMWRFLTR_RESULT_PREPARED : AIMWRFLTR_RESULT_FAILED;
        }
    }

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (reply->Result == AIMWRFLTR_RESULT_PREPARED)
        available = !Device->ShutdownThread && AIMWrFltrVerifyBinding(Device);
#endif
    KLOCK_QUEUE_HANDLE handle;
    KIRQL irql = PASSIVE_LEVEL;
    AIMWrFltrAcquireLock(&Device->ListLock, &handle, irql);
    AIMWRFLTR_PREPARATION_STATE& state = Device->Preparation;
    ASSERT(state.Owner == Item->IoStack.FileObject && !state.DirectMutations);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    available = available && Device->Binding.Live(reply->AttachmentId);
#endif
    NTSTATUS status = STATUS_SUCCESS;
    // A cancellation racing the backing I/O must not erase a real
    // save failure or leave a successful preparation behind.
    bool cancelled = irp->Cancel || state.OwnerCleanup;
    state.OwnerCleanup = false;
    if (reply->Result != AIMWRFLTR_RESULT_FAILED && (!available || cancelled || Device->ShutdownThread))
    {
        reply->Result = 0;
        status = cancelled ? STATUS_CANCELLED : STATUS_DEVICE_REMOVED;
    }
    if (NT_SUCCESS(status) && reply->Result == AIMWRFLTR_RESULT_PREPARED)
    {
        ObReferenceObject(state.Owner);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
        Device->Binding.Submitted = false;
#endif
        state.PreparationId = ++state.NextId;
        reply->PreparationId = state.PreparationId;
    }
    else
    {
        state.Owner = NULL;
    }
    AIMWrFltrReleaseLock(&handle, &irql);

    if (NT_SUCCESS(status))
    {
        irp->IoStatus.Information = sizeof(*reply);
    }
    return status;
}
