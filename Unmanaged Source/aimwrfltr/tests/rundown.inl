// Use the same filter-owned file object for every phase of the exchange.
// Only the host fixture publishes readiness.
static void EnableOwners()
{
    ULONGLONG id = EnableFixture();
    deleted = false;
    AIMWrFltrPublishOwnerDevice(filter.DriverObject, &extension);
    assert(extension.OwnerControl == &testEndpoint && association.Disk == &extension);
    OwnerPacket input = { sizeof(OwnerPacket), AIMWRFLTR_OWNER_VERSION, id, 20 };
    diskOpen.DeviceObject = &backing;
    diskOpen.Flags = FO_VOLUME_OPEN;
    owner.DeviceObject = other.DeviceObject = &testEndpoint;
    assert(Major(IRP_MJ_CREATE, &owner) == STATUS_SUCCESS && Bind(input) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CREATE, &other) == STATUS_SUCCESS && Bind(input, &other) == STATUS_SUCCESS);
    diskOpen.DeviceObject = NULL;
}

static void ReleaseOwners()
{
    assert(!references && !diskReferences && !extension.Preparation.Owner);
    assert(owner.FsContext == &owner && other.FsContext == &other);
    assert(Major(IRP_MJ_CLOSE, &owner) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CLOSE, &other) == STATUS_SUCCESS);
    AIMWrFltrDeleteOwnerDevice(&extension);
    assert(deleted && !association.Disk && association.Revoked);
    owner.DeviceObject = other.DeviceObject = NULL;
    owner.FsContext = other.FsContext = NULL;
}

static void EndOwners()
{
    if (owner.FsContext != &owner)
        assert(Major(IRP_MJ_CLEANUP, &owner) == STATUS_SUCCESS);
    if (other.FsContext != &other)
        assert(Major(IRP_MJ_CLEANUP, &other) == STATUS_SUCCESS);
    Detach();
    ReleaseOwners();
    RetireLun();
    CheckPortDrained();
}

// Model duplicate handles to one FILE_OBJECT. The I/O manager delivers
// cleanup on the last close, even while the driver still has a reference.
struct OwnerHandles
{
    ULONG Count = 2;

    void Close()
    {
        assert(Count);
        if (!--Count)
            assert(Major(IRP_MJ_CLEANUP, &owner) == STATUS_SUCCESS);
    }
};

static OwnerHandles* activeHandles;

static void CloseLastDuringSave()
{
    activeHandles->Close();
    assert(extension.Preparation.OwnerCleanup && !references);
    assert(Request().Write(0) == STATUS_DEVICE_BUSY);
}

// The endpoint has already checked FsContext and pinned the disk.
// Close just before the inner dispatcher acquires the queued item's lock.
static void CloseBeforeReservation()
{
    if (locked)
        return;

    beforeAcquire = NULL;
    activeHandles->Close();
}

static void ResumeAndSave(ULONGLONG previous)
{
    assert(!extension.Preparation.Reserved() && !references);
    assert(AIMWrFltrVerifyBinding(&extension));
    Request write, retry;
    assert(write.Write(0) == STATUS_SUCCESS && Endpoint(retry, &other) == STATUS_PENDING);
    Run(IRP_MJ_WRITE);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(retry.Done() && retry.message.Result == AIMWRFLTR_RESULT_PREPARED);
    assert(retry.message.PreparationId > previous && retainedOwner == &other);
    assert(Major(IRP_MJ_CLEANUP, &other) == STATUS_SUCCESS);
    assert(!references && !extension.Preparation.Reserved());
}

static void CloseInDispatch()
{
    BeginBinding();
    MountLun();
    EnableOwners();
    OwnerHandles duplicates;
    duplicates.Close();
    activeHandles = &duplicates;
    beforeAcquire = CloseBeforeReservation;
    Request save;
    assert(Endpoint(save) == STATUS_CANCELLED);
    assert(!beforeAcquire && !duplicates.Count && !saves && !save.irp.CancelRoutine);
    activeHandles = NULL;
    ResumeAndSave(0);
    EndOwners();
}

enum SaveStage { Parked, Queued, Active, ActiveFailure, Prepared };

static void LastClose(SaveStage stage)
{
    BeginBinding();
    MountLun();
    EnableOwners();
    OwnerHandles duplicates;
    Request direct(IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA), save;
    if (stage == Parked)
        assert(direct.Dispatch() == STATUS_PENDING);
    assert(Endpoint(save) == STATUS_PENDING);
    if (stage == Prepared)
        Run(IRP_MJ_DEVICE_CONTROL, true);

    duplicates.Close();
    // Another bound session on the same endpoint cannot release this save.
    FILE_OBJECT unrelated = {};
    unrelated.DeviceObject = &testEndpoint;
    assert(Major(IRP_MJ_CREATE, &unrelated) == STATUS_SUCCESS);
    OwnerPacket input = { sizeof(OwnerPacket), AIMWRFLTR_OWNER_VERSION,
        extension.Preparation.AttachmentId, 20 };
    diskOpen.DeviceObject = &backing;
    assert(Bind(input, &unrelated) == STATUS_SUCCESS);
    diskOpen.DeviceObject = NULL;
    assert(Major(IRP_MJ_CLEANUP, &unrelated) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CLOSE, &unrelated) == STATUS_SUCCESS);
    assert(extension.Preparation.Owner == &owner && !extension.Preparation.OwnerCleanup);
    assert(Request().Write(0) == STATUS_DEVICE_BUSY);
    if (stage == Active || stage == ActiveFailure)
    {
        failSave = stage == ActiveFailure;
        activeHandles = &duplicates;
        duringSave = CloseLastDuringSave;
        Run(IRP_MJ_DEVICE_CONTROL, true);
        duringSave = NULL;
        activeHandles = NULL;
        failSave = false;
    }
    else
        duplicates.Close();

    assert(!duplicates.Count && save.Done() && !extension.Preparation.Reserved() && !references);
    if (stage == Prepared)
        assert(save.message.Result == AIMWRFLTR_RESULT_PREPARED);
    else if (stage == ActiveFailure)
    {
        assert(save.irp.IoStatus.Status == STATUS_SUCCESS && save.message.Result == AIMWRFLTR_RESULT_FAILED);
        assert(save.message.Status == STATUS_DISK_FULL && save.message.FailedOperation == AIMWRFLTR_STEP_FLUSH);
    }
    else
        assert(save.irp.IoStatus.Status == STATUS_CANCELLED && !save.irp.IoStatus.Information);
    if (stage == Parked)
        Finish(0);
    assert(saves == (stage >= Active ? 1UL : 0UL));
    assert(IsListEmpty(&extension.ListHead));
    ResumeAndSave(save.message.PreparationId);
    EndOwners();
}

// The I/O manager has taken the cancel routine but it has not yet
// unlinked the save. Cleanup must leave completion to the cancel winner.
static void CancelAndClose(bool parked)
{
    BeginBinding();
    MountLun();
    EnableOwners();
    Request direct(IOCTL_AIMWRFLTR_WRITE_LOG_DATA), save;
    if (parked)
        assert(direct.Dispatch() == STATUS_PENDING);
    assert(Endpoint(save) == STATUS_PENDING);
    save.irp.Cancel = TRUE;
    PDRIVER_CANCEL cancel = IoSetCancelRoutine(&save.irp, NULL);
    assert(cancel);
    assert(Major(IRP_MJ_CLEANUP, &owner) == STATUS_SUCCESS);
    assert(!save.Done() && extension.Preparation.Queued && Request().Write(0) == STATUS_DEVICE_BUSY);
    if (parked)
        Finish(1);
    Lock();
    PLIST_ENTRY entry = extension.ListHead.Flink;
    assert(!AIMWrFltrClaimPreparationLocked(&extension, entry) && entry == &extension.ListHead);
    UnlockQueue();
    cancel(&testEndpoint, &save.irp);
    assert(save.Done() && save.irp.IoStatus.Status == STATUS_CANCELLED && !saves);
    assert(!save.irp.IoStatus.Information && IsListEmpty(&extension.ListHead));
    ResumeAndSave(0);
    EndOwners();
}

static Packet SaveForRemoval()
{
    stopped = woken = notified = completed = 0;
    adapterOpen.DeviceObject = &controller;
    Packet request = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_QUERY, 0,
        extension.Preparation.AttachmentId, 0, 4, 0, 0 };
    Exchange(request, AIMWRFLTR_REMOVE_SUPPORTED);
    request.Operation = AIMWRFLTR_REMOVE_COMMIT;
    request.PreparationId = PrepareEndpoint();
    return request;
}

// A lost abort reply cannot be reconstructed from a later READY query.
static bool AbortAttempt(const Packet& input, bool loseReply = false)
{
    Request abortSave;
    abortSave.message.Operation = AIMWRFLTR_ABORT;
    abortSave.message.AttachmentId = input.AttachmentId;
    abortSave.message.PreparationId = input.PreparationId;
    NTSTATUS status = Endpoint(abortSave);
    ULONG bytes = (ULONG)abortSave.irp.IoStatus.Information;
    const auto& receipt = abortSave.message;
    if (loseReply)
    {
        assert(status == STATUS_SUCCESS && receipt.Result == AIMWRFLTR_RESULT_ABORTED);
        return AIMWrFltrAbortConfirmed(&input, STATUS_IO_DEVICE_ERROR, 0, NULL);
    }
    return AIMWrFltrAbortConfirmed(&input, status, bytes, &receipt);
}

static void RefusalAndRetry()
{
    BeginBinding();
    MountLun();
    EnableOwners();
    Packet first = SaveForRemoval();
    fault = WrongAdapter;
    Exchange(first, AIMWRFLTR_REMOVE_REFUSED, STATUS_DEVICE_REMOVED);
    fault = None;
    assert(!stopped && completed == 1 && AbortAttempt(first));
    assert(AIMWrFltrVerifyBinding(&extension));
    assert(Request().Write(0) == STATUS_SUCCESS);
    Run(IRP_MJ_WRITE);
    Packet retry = SaveForRemoval();
    assert(first.PreparationId != retry.PreparationId && !AbortAttempt(first));
    Exchange(retry, AIMWRFLTR_REMOVE_ACCEPTED);
    assert(stopped == 1 && completed == 1 && !AbortAttempt(retry));
    assert(Major(IRP_MJ_CLEANUP, &owner) == STATUS_SUCCESS);
    RejectMutations();
    EndOwners();
}

static void LostAbort()
{
    BeginBinding();
    MountLun();
    EnableOwners();
    Packet input = SaveForRemoval();
    assert(!AbortAttempt(input, true) && !AbortAttempt(input));
    Request query;
    query.message.Operation = AIMWRFLTR_QUERY;
    query.message.AttachmentId = 0;
    assert(query.Dispatch() == STATUS_SUCCESS && query.message.Result == AIMWRFLTR_RESULT_READY);
    EndOwners();

    // A separate stop can win even when the owner can still abort.
    BeginBinding();
    MountLun();
    EnableOwners();
    input = SaveForRemoval();
    StopLun();
    assert(AbortAttempt(input) && !AIMWrFltrVerifyBinding(&extension));
    ReplaceLun();
    assert(!AIMWrFltrVerifyBinding(&extension));
    EndOwners();
}

// These hooks run during the actual filter submission. The miniport's
// before/after hooks hold its LU lock. Cleanup must never wait for it.
static void CloseInStop()
{
    IMSCSI_STOP_DECISION* pending = extension.Binding.Pending;
    activeHandles->Close();
    assert(!activeHandles->Count && !references && !extension.Binding.Pending);
    // The synchronous submitter still owns the packet until it returns.
    if (pending)
    {
        assert(pending->Decision != IMSCSI_DECISION_OPEN);
        if (pending->Decision == IMSCSI_DECISION_ACCEPTED)
            assert(Request().Write(0) == STATUS_DEVICE_BUSY);
        else
            assert(pending->Decision == IMSCSI_DECISION_WITHDRAWN && !extension.Preparation.Reserved());
    }
}

static void AbortThenClose()
{
    assert(AbortAttempt(attempt));
    CloseInStop();
}

static void CancelThenClose()
{
    CancelStop();
    CloseInStop();
}

static void RawStopThenClose()
{
    StopLun();
    CloseInStop();
}

static void SurpriseThenClose()
{
    AIMWrFltrBeginRemoval(&extension, true);
    CloseInStop();
}

static void RaceStop(Timing timing, void (*action)(), bool accepted, Fault failure = None)
{
    BeginBinding();
    MountLun();
    EnableOwners();
    attempt = SaveForRemoval();
    OwnerHandles duplicates;
    duplicates.Close();
    assert(references == 1 && extension.Preparation.Owner == &owner);
    Packet reply = attempt;
    RemoveCall call(reply);
    outer = &call;
    activeHandles = &duplicates;
    beforeService = timing == BeforeLookup ? action : NULL;
    pauseBefore = timing == BeforeDecision ? action : NULL;
    pauseAfter = timing == AfterDecision ? action : NULL;
    fault = failure;
    NTSTATUS status = Endpoint(call);
    fault = None;
    beforeService = pauseBefore = pauseAfter = NULL;
    outer = NULL;
    if (!action)
    {
        // Refusal has returned to the owner, which exits without aborting.
        assert(reply.Result == AIMWRFLTR_REMOVE_REFUSED && references == 1);
        CloseInStop();
    }
    activeHandles = NULL;
    assert(!duplicates.Count && !references && !call.irp.CancelRoutine && !extension.Binding.Pending);
    assert(call.Done() && completed == 1 && stopped == (accepted ? 1UL : 0UL));
    assert(woken == stopped && notified == stopped && !controllerReferences && !adapterReferences);
    ULONG result = AIMWrFltrRemoveResult(&attempt, status, (ULONG)call.irp.IoStatus.Information, &reply);
    if (failure == LostReply)
        assert(status == STATUS_IO_DEVICE_ERROR && result == AIMWRFLTR_REMOVE_INDETERMINATE);
    else
        assert(status == STATUS_SUCCESS &&
            result == (accepted ? AIMWRFLTR_REMOVE_ACCEPTED : AIMWRFLTR_REMOVE_REFUSED));
    assert(!AbortAttempt(attempt));
    if (accepted)
    {
        assert(extension.Preparation.PreparationId == attempt.PreparationId);
        if (action == SurpriseThenClose)
            assert(Request().Write(0) == STATUS_DEVICE_DOES_NOT_EXIST);
        else
            RejectMutations();
    }
    else if (action == SurpriseThenClose || action == RawStopThenClose)
    {
        assert(!extension.Preparation.Reserved() && !AIMWrFltrVerifyBinding(&extension));
        if (action == SurpriseThenClose)
            assert(Request().Write(0) == STATUS_DEVICE_DOES_NOT_EXIST);
    }
    else
        ResumeAndSave(attempt.PreparationId);
    EndOwners();
}

static void RundownTests()
{
    CloseInDispatch();
    LastClose(Parked);
    LastClose(Queued);
    LastClose(Active);
    LastClose(ActiveFailure);
    LastClose(Prepared);
    CancelAndClose(false);
    CancelAndClose(true);
    RefusalAndRetry();
    LostAbort();
    RaceStop(BeforeLookup, CloseInStop, false);
    RaceStop(BeforeLookup, RawStopThenClose, false);
    RaceStop(BeforeLookup, NULL, false, WrongAdapter);
    RaceStop(BeforeDecision, AbortThenClose, false);
    RaceStop(BeforeDecision, CloseInStop, false);
    RaceStop(AfterDecision, CloseInStop, true);
    RaceStop(BeforeDecision, CancelThenClose, false);
    RaceStop(AfterDecision, CancelThenClose, true);
    RaceStop(BeforeDecision, CloseInStop, false, LostReply);
    RaceStop(AfterDecision, CloseInStop, true, LostReply);
    RaceStop(BeforeDecision, SurpriseThenClose, false);
    RaceStop(AfterDecision, SurpriseThenClose, true);
    puts("PASS: endpoint cleanup, cancellation, abort, retry, lost replies and both sides of stop acceptance");
}

// metadata.cpp initializes and later tears down this same extension.
DEVICE_EXTENSION& HandoffDevice()
{
    Start();
    return extension;
}

void RunHandoff(bool surprise, bool accepted, bool loseReply)
{
    extension.DeviceObject = &filter;
    extension.TargetDeviceObject = &backing;
    extension.PhysicalDeviceObject = &diskPdo;
    InitializeListHead(&extension.ListHead);
    MountLun();
    EnableOwners();
    OwnerHandles duplicates;
    Packet input = SaveForRemoval();
    duplicates.Close();
    assert(references == 1);
    if (loseReply)
    {
        Packet reply = input;
        RemoveCall call(reply);
        outer = &call;
        if (!accepted)
            pauseBefore = CancelStop;
        fault = LostReply;
        NTSTATUS status = Endpoint(call);
        fault = None;
        pauseBefore = NULL;
        outer = NULL;
        assert(status == STATUS_IO_DEVICE_ERROR && !call.irp.IoStatus.Information);
        assert(AIMWrFltrRemoveResult(&input, status, 0, &reply) == AIMWRFLTR_REMOVE_INDETERMINATE);
        assert(AbortAttempt(input) == !accepted);
        assert(AIMWrFltrVerifyBinding(&extension) == !accepted);
    }
    else if (accepted)
        Exchange(input, AIMWRFLTR_REMOVE_ACCEPTED);
    else
        assert(AbortAttempt(input));

    assert(stopped == (accepted ? 1UL : 0UL) && woken == stopped && notified == stopped);
    assert(completed == (accepted || loseReply ? 1UL : 0UL) && !references);
    duplicates.Close();
    assert(Major(IRP_MJ_CLEANUP, &other) == STATUS_SUCCESS);
    assert(extension.Preparation.Reserved() == accepted);
    if (accepted)
        assert(Request().Write(0) == STATUS_DEVICE_BUSY);

    if (surprise)
        AIMWrFltrBeginRemoval(&extension, true);
    else
        RetireLun();
    AIMWrFltrBeginRemoval(&extension, false);
    CheckDrained();
    assert(!extension.Binding.Pending && !controllerReferences && !extension.Preparation.Owner);
    assert(extension.Preparation.PreparationId == (accepted ? input.PreparationId : 0));
    assert(extension.SurpriseRemoveDeviceSent == surprise);
    ReleaseOwners();
    extension.Binding.Release();
    assert(!extension.Binding.Revoked && !extension.Binding.AttachmentId && !duplicates.Count && !handles);
    if (surprise)
        RetireLun();
    CheckPortDrained();
}
