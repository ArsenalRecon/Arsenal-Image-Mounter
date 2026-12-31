// Execute the real submission, service decision and reconciliation. The
// three pause hooks run before service dispatch and on either side of CAS.
static RemoveCall* outer;
static Packet attempt;
static ULONG pauses;

static void CancelStop()
{
    ++pauses;
    outer->irp.Cancel = TRUE;
    PDRIVER_CANCEL cancel = IoSetCancelRoutine(&outer->irp, NULL);
    assert(cancel && !outer->Done());
    cancel(extension.OwnerControl ? extension.OwnerControl : &filter, &outer->irp);
    assert(!outer->Done());
}

static void CloseOwner()
{
    ++pauses;
    CleanupOpen(&owner);
}

static void AbortFirst()
{
    ++pauses;
    assert(AbortSave(attempt.PreparationId) == STATUS_SUCCESS);
}

static void AbortAndPrepare()
{
    AbortFirst();
    assert(Prepare() != attempt.PreparationId);
}

static void AbortLate()
{
    ++pauses;
    assert(AbortSave(attempt.PreparationId) == STATUS_INVALID_DEVICE_STATE);
    RejectMutations();
}

static void Surprise()
{
    ++pauses;
    AIMWrFltrBeginRemoval(&extension, true);
}

static void Compete()
{
    ++pauses;
    Packet copy = attempt;
    RemoveCall competing(copy);
    assert(competing.Dispatch() == STATUS_SUCCESS);
    assert(copy.Result == AIMWRFLTR_REMOVE_REFUSED && copy.Status == STATUS_DEVICE_BUSY);
    assert(adapterReferences == 1 && controllerReferences == 1);
}

static void ReplaceLun()
{
    ++pauses;
    RetireLun();
    MountLun();
}

static void RawStop()
{
    ++pauses;
    StopLun();
}

enum Timing { BeforeLookup, BeforeDecision, AfterDecision };

static void Decide(Fault failure, bool accepted, NTSTATUS transport = STATUS_SUCCESS,
    void (*action)() = NULL, Timing timing = BeforeLookup)
{
    BeginBinding();
    MountLun();
    stopped = woken = notified = completed = pauses = 0;
    ULONGLONG attachment = EnableFixture();
    adapterOpen.DeviceObject = &controller;
    Packet query = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_QUERY, 0, attachment, 0, 4, 0, 0 };
    Exchange(query, AIMWRFLTR_REMOVE_SUPPORTED);
    attempt = query;
    attempt.Operation = AIMWRFLTR_REMOVE_COMMIT;
    attempt.PreparationId = Prepare();
    Packet reply = attempt;
    RemoveCall call(reply);
    outer = &call;
    fault = failure;
    beforeService = timing == BeforeLookup ? action : NULL;
    pauseBefore = timing == BeforeDecision ? action : NULL;
    pauseAfter = timing == AfterDecision ? action : NULL;
    assert(call.Dispatch() == transport && call.irp.IoStatus.Status == transport);
    assert(call.Done() && !call.irp.CancelRoutine && !extension.Binding.Pending);
    assert(!controllerReferences && !adapterReferences && !allocations);
    assert(pauses == (action ? 1UL : 0UL));
    assert(completed == (failure == NoTransport ? 0UL : 1UL));
    assert(stopped == (accepted ? 1UL : 0UL) && woken == stopped && notified == stopped);

    ULONG outcome = AIMWrFltrRemoveResult(&attempt, transport, (ULONG)call.irp.IoStatus.Information, &reply);
    if (transport == STATUS_SUCCESS)
        assert(outcome == (accepted ? AIMWRFLTR_REMOVE_ACCEPTED : AIMWRFLTR_REMOVE_REFUSED));
    else
        assert(!call.irp.IoStatus.Information && outcome == AIMWRFLTR_REMOVE_INDETERMINATE);

    beforeService = pauseBefore = pauseAfter = NULL;
    fault = None;
    if (accepted)
    {
        assert(extension.Preparation.PreparationId == attempt.PreparationId);
        assert(!references && !extension.Preparation.Owner);
        CleanupOpen(&owner);
        if (!extension.ShutdownThread)
        {
            assert(AbortSave(attempt.PreparationId) == STATUS_ACCESS_DENIED);
            Exchange(attempt, AIMWRFLTR_REMOVE_REFUSED, STATUS_ACCESS_DENIED);
            RejectMutations();
        }
        assert(extension.Preparation.PreparationId == attempt.PreparationId && stopped == 1);
    }
    else if (action == AbortAndPrepare)
    {
        assert(extension.Preparation.PreparationId > attempt.PreparationId);
        assert(AbortSave(extension.Preparation.PreparationId) == STATUS_SUCCESS);
    }
    else if (action == AbortFirst || action == CloseOwner || action == Surprise)
        assert(!extension.Preparation.Reserved());
    else
    {
        assert(extension.Preparation.Owner == &owner && references == 1);
        if (action != ReplaceLun)
            Exchange(attempt, AIMWRFLTR_REMOVE_REFUSED, STATUS_DEVICE_BUSY);
        assert(AbortSave(attempt.PreparationId) == STATUS_SUCCESS);
    }
    Detach();
    RetireLun();
    CheckPortDrained();
}

static void StopTests()
{
    BeginBinding();
    MountLun();
    ULONGLONG attachment = EnableFixture();
    Packet commit = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_COMMIT, 0, attachment, Prepare(), 4, 0, 0 };
    adapterOpen.DeviceObject = &backing;
    Exchange(commit, AIMWRFLTR_REMOVE_REFUSED, STATUS_ACCESS_DENIED);
    adapterOpen.DeviceObject = &controller;
    adapterOpen.Flags = FO_CLEANUP_COMPLETE;
    Exchange(commit, AIMWRFLTR_REMOVE_REFUSED, STATUS_ACCESS_DENIED);
    adapterOpen.Flags = 0;
    failAllocation = true;
    Reject(commit, STATUS_INSUFFICIENT_RESOURCES);
    failAllocation = false;
    assert(!extension.Binding.Submitted && !controllerReferences);
    assert(AbortSave(commit.PreparationId) == STATUS_SUCCESS);
    Detach();
    RetireLun();
    CheckPortDrained();

    Decide(None, true);
    Decide(None, true, STATUS_SUCCESS, Compete);
    Decide(None, true, STATUS_SUCCESS, Compete, AfterDecision);
    Decide(None, false, STATUS_SUCCESS, RawStop);
    Decide(None, false, STATUS_SUCCESS, ReplaceLun);
    Decide(None, false, STATUS_SUCCESS, AbortAndPrepare);
    Decide(None, false, STATUS_SUCCESS, AbortFirst, BeforeDecision);
    Decide(None, true, STATUS_SUCCESS, AbortLate, AfterDecision);
    Decide(None, false, STATUS_SUCCESS, CloseOwner, BeforeDecision);
    Decide(None, true, STATUS_SUCCESS, CloseOwner, AfterDecision);
    Decide(None, false, STATUS_SUCCESS, CancelStop, BeforeDecision);
    Decide(None, true, STATUS_SUCCESS, CancelStop, AfterDecision);
    Decide(None, false, STATUS_SUCCESS, Surprise, BeforeDecision);
    Decide(None, true, STATUS_SUCCESS, Surprise, AfterDecision);
    Decide(CloseService, false);
    Decide(WrongAdapter, false);
    Decide(NoRundown, false);
    Decide(NoTransport, false, STATUS_INSUFFICIENT_RESOURCES);
    Decide(UserService, false, STATUS_ACCESS_DENIED);
    Decide(CopiedService, false, STATUS_ACCESS_DENIED);
    Decide(ShortService, false, STATUS_ACCESS_DENIED);
    Decide(WrongOpen, false, STATUS_ACCESS_DENIED);
    Decide(StaleAttachment, false, STATUS_IO_DEVICE_ERROR);
    Decide(WrongEvent, false, STATUS_IO_DEVICE_ERROR);
    Decide(WrongReceipt, true, STATUS_IO_DEVICE_ERROR);
    Decide(ShortReply, true, STATUS_IO_DEVICE_ERROR);
    Decide(NoAck, true, STATUS_IO_DEVICE_ERROR);
    Decide(LostReply, true, STATUS_IO_DEVICE_ERROR, CloseOwner, AfterDecision);
    Decide(LostReply, false, STATUS_IO_DEVICE_ERROR, CancelStop, BeforeDecision);
    puts("PASS: confirmed stop, abort, cancellation, competing requests, lost replies and delayed PnP");
}
