// Included by admission.cpp to use the same dispatch, owner and FIFO.
static_assert(IOCTL_AIMWRFLTR_CONFIRMED_REMOVE == 0x8844F41C, "buffered, read/write");
static_assert(sizeof(SRB_IMSCSI_REMOVE_DEVICE) == 32, "legacy remove");
static_assert(IMSCSI_ALL_DEVICES == 0x00FFFFFFUL, "legacy remove all");

static void LegacyRemove(ULONG number)
{
    SRB_IMSCSI_REMOVE_DEVICE srb = {};
    ImScsiInitializeSrbIoBlock(&srb.SrbIoControl, sizeof(srb), SMP_IMSCSI_REMOVE_DEVICE, 30);
    srb.DeviceNumber.LongNumber = number;
    const UCHAR expected[] = {
        28, 0, 0, 0, 'P', 'h', 'D', 's', 'k', 'M', 'n', 't',
        30, 0, 0, 0, 6, 8, 0x73, 0x83, 0, 0, 0, 0, 4, 0, 0, 0,
        (UCHAR)number, (UCHAR)(number >> 8), (UCHAR)(number >> 16), 0
    };
    static_assert(sizeof(expected) == sizeof(srb), "legacy packet bytes");
    assert(!memcmp(&srb, expected, sizeof(srb)));
}

typedef AIMWRFLTR_CONFIRMED_REMOVE Packet;

struct RemoveCall : Request
{
    explicit RemoveCall(Packet& packet) : Request(IOCTL_AIMWRFLTR_CONFIRMED_REMOVE)
    {
        irp.AssociatedIrp.SystemBuffer = &packet;
        irp.Tail.Overlay.Thread = issuer;
        irp.RequestorMode = UserMode;
        stack.Parameters.DeviceIoControl.InputBufferLength = sizeof(packet);
        stack.Parameters.DeviceIoControl.OutputBufferLength = sizeof(packet);
    }

    void Reject(NTSTATUS status)
    {
        assert(!NT_SUCCESS(status) && Dispatch() == status && irp.IoStatus.Status == status);
        assert(!irp.IoStatus.Information && !adapterReferences && !locked);
    }
};

static void Reject(Packet input, NTSTATUS status)
{
    RemoveCall(input).Reject(status);
}

static void Exchange(Packet input, ULONG result, NTSTATUS reason = 0, PFILE_OBJECT open = &owner)
{
    Packet reply = input;
    RemoveCall call(reply);
    assert(SessionRequest(call, open) == STATUS_SUCCESS && call.irp.IoStatus.Status == STATUS_SUCCESS);
    assert(!adapterReferences && !locked && call.irp.IoStatus.Information == sizeof(reply));
    assert(reply.Status == reason && reply.Result == result);
    assert(AIMWrFltrRemoveResult(&input, STATUS_SUCCESS, sizeof(reply), &reply) == result);
}

static void RemoveRequests()
{
    Start();
    lookups = 0;
    Packet query = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_QUERY, 0, 12, 0, 4, 0, 0 };
    for (ULONG size = sizeof(Packet) - 1; size <= sizeof(Packet) + 1; size += 2)
    {
        NTSTATUS status = size < sizeof(Packet) ? STATUS_BUFFER_TOO_SMALL : STATUS_INVALID_PARAMETER;
        RemoveCall in(query), out(query);
        in.stack.Parameters.DeviceIoControl.InputBufferLength = size;
        out.stack.Parameters.DeviceIoControl.OutputBufferLength = size;
        in.Reject(status);
        out.Reject(status);
    }
    RemoveCall empty(query);
    empty.irp.AssociatedIrp.SystemBuffer = NULL;
    empty.Reject(STATUS_INVALID_PARAMETER);
    Packet bad = query;
    bad.Version++;
    Reject(bad, STATUS_REVISION_MISMATCH);
    bad = query;
    bad.Size--;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.Operation = AIMWRFLTR_REMOVE_COMMIT;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad.Operation = 42;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.DeviceNumber = IMSCSI_ALL_DEVICES;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad.DeviceNumber++;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.AdapterHandle |= 1ULL << 32;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad.AdapterHandle = 0;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.AttachmentId = 0;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.PreparationId = 1;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.Result = AIMWRFLTR_REMOVE_ACCEPTED;
    Reject(bad, STATUS_INVALID_PARAMETER);
    bad = query;
    bad.Status = STATUS_PENDING;
    Reject(bad, STATUS_INVALID_PARAMETER);

    owner.WriteAccess = FALSE;
    Reject(query, STATUS_ACCESS_DENIED);
    owner.WriteAccess = TRUE;
    owner.ReadAccess = FALSE;
    Reject(query, STATUS_ACCESS_DENIED);
    owner.ReadAccess = TRUE;
    RemoveCall missing(query), kernel(query), worker(query), cancelled(query);
    missing.stack.FileObject = NULL;
    missing.Reject(STATUS_ACCESS_DENIED);
    kernel.irp.RequestorMode = KernelMode;
    kernel.Reject(STATUS_ACCESS_DENIED);
    worker.irp.Tail.Overlay.Thread = NULL;
    worker.Reject(STATUS_ACCESS_DENIED);
    cancelled.irp.Cancel = TRUE;
    cancelled.Reject(STATUS_CANCELLED);
    process = (PEPROCESS)&backing;
    Reject(query, STATUS_ACCESS_DENIED);
    process = (PEPROCESS)&filter;
    currentIrql = APC_LEVEL;
    Reject(query, STATUS_ACCESS_DENIED);
    currentIrql = PASSIVE_LEVEL;
    refuseLock = true;
    Reject(query, STATUS_DELETE_PENDING);
    refuseLock = false;
    assert(!lookups && !saves && !extension.Preparation.Reserved());

    bad = query;
    bad.AdapterHandle = 8;
    Reject(bad, STATUS_ACCESS_DENIED);
    bad.AdapterHandle = 12;
    Reject(bad, STATUS_INVALID_HANDLE);
    assert(lookups == 2);

    // Old miniport or no registration. Even a synthetic save is not a stop.
    extension.Preparation.AttachmentId = 0;
    Exchange(query, AIMWRFLTR_REMOVE_UNSUPPORTED);
    extension.Preparation.AttachmentId = query.AttachmentId;
    Exchange(query, AIMWRFLTR_REMOVE_UNSUPPORTED);
    Packet commit = query;
    commit.Operation = AIMWRFLTR_REMOVE_COMMIT;
    commit.PreparationId = Prepare();
    Exchange(commit, AIMWRFLTR_REMOVE_REFUSED, STATUS_ACCESS_DENIED, &other);
    bad = commit;
    bad.AttachmentId++;
    Exchange(bad, AIMWRFLTR_REMOVE_REFUSED, STATUS_INVALID_DEVICE_STATE);
    bad = commit;
    bad.PreparationId++;
    Exchange(bad, AIMWRFLTR_REMOVE_REFUSED, STATUS_INVALID_DEVICE_STATE);
    Exchange(commit, AIMWRFLTR_REMOVE_REFUSED, STATUS_NOT_SUPPORTED);
    assert(references == 1 && saves == 1);
    assert(AbortSave(commit.PreparationId) == STATUS_SUCCESS);
    Exchange(commit, AIMWRFLTR_REMOVE_REFUSED, STATUS_ACCESS_DENIED);
    CheckDrained();
}

static void RemoveReplies()
{
    const Packet query = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_QUERY, 0x123456,
        0x123400000001ULL, 0, 4, 0, 0 };
    const ULONG unknown = AIMWRFLTR_REMOVE_INDETERMINATE;
    const ULONG size = sizeof(Packet);
    // Only the initial probe recognizes an unknown control on an old filter.
    assert(AIMWrFltrRemoveResult(&query, STATUS_INVALID_DEVICE_REQUEST, 0, NULL) == AIMWRFLTR_REMOVE_UNSUPPORTED);
    assert(AIMWrFltrRemoveResult(&query, STATUS_NOT_SUPPORTED, 0, NULL) == AIMWRFLTR_REMOVE_UNSUPPORTED);
    assert(AIMWrFltrRemoveResult(&query, STATUS_ACCESS_DENIED, 0, NULL) == unknown);
    Packet reply = query;
    reply.AdapterHandle = 0;
    reply.Result = AIMWRFLTR_REMOVE_SUPPORTED;
    assert(AIMWrFltrRemoveResult(&query, 0, size, &reply) == AIMWRFLTR_REMOVE_SUPPORTED);
    reply.Result = AIMWRFLTR_REMOVE_ACCEPTED;
    assert(AIMWrFltrRemoveResult(&query, 0, size, &reply) == unknown);

    Packet commit = query;
    commit.Operation = AIMWRFLTR_REMOVE_COMMIT;
    commit.PreparationId = 0x567800000002ULL;
    reply = commit;
    reply.AdapterHandle = 0;
    reply.Result = AIMWRFLTR_REMOVE_ACCEPTED;
    assert(AIMWrFltrRemoveResult(&commit, 0, size, &reply) == AIMWRFLTR_REMOVE_ACCEPTED);
    assert(AIMWrFltrRemoveResult(&commit, STATUS_OBJECT_NAME_NOT_FOUND, 0, NULL) == unknown);
    assert(AIMWrFltrRemoveResult(&commit, STATUS_NOT_SUPPORTED, 0, NULL) == unknown);
    assert(AIMWrFltrRemoveResult(&commit, STATUS_CANCELLED, size, &reply) == unknown);
    assert(AIMWrFltrRemoveResult(&commit, 0, size, NULL) == unknown);
    assert(AIMWrFltrRemoveResult(&commit, 0, size - 1, &reply) == unknown);
    assert(AIMWrFltrRemoveResult(&commit, 0, size + 1, &reply) == unknown);
    // A one-byte difference anywhere, including high ID bytes, invalidates acceptance.
    for (ULONG i = 0; i < size; ++i)
    {
        Packet changed = reply;
        ((PUCHAR)&changed)[i] ^= 1;
        assert(AIMWrFltrRemoveResult(&commit, 0, size, &changed) == unknown);
    }
    reply.Result = AIMWRFLTR_REMOVE_REFUSED;
    assert(AIMWrFltrRemoveResult(&commit, 0, size, &reply) == unknown);
    reply.Status = STATUS_NO_SUCH_DEVICE;
    assert(AIMWrFltrRemoveResult(&commit, 0, size, &reply) == AIMWRFLTR_REMOVE_REFUSED);
    reply.Result = AIMWRFLTR_REMOVE_ACCEPTED;
    assert(AIMWrFltrRemoveResult(&commit, 0, size, &reply) == unknown);
    const AIMWRFLTR_PREPARATION receipt = { sizeof(receipt), AIMWRFLTR_PREPARATION_VERSION,
        AIMWRFLTR_ABORT, AIMWRFLTR_RESULT_ABORTED, commit.AttachmentId, commit.PreparationId, 0, 0 };
    const ULONG bytes = sizeof(receipt);
    assert(AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes, &receipt));
    assert(!AIMWrFltrAbortConfirmed(&query, STATUS_SUCCESS, bytes, &receipt));
    assert(!AIMWrFltrAbortConfirmed(NULL, STATUS_SUCCESS, bytes, &receipt));
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes, NULL));
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_CANCELLED, bytes, &receipt));
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_PENDING, bytes, &receipt));
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes - 1, &receipt));
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes + 1, &receipt));
    for (ULONG i = 0; i < bytes; ++i)
    {
        AIMWRFLTR_PREPARATION changed = receipt;
        ((PUCHAR)&changed)[i] ^= 1;
        assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes, &changed));
    }

    commit.DeviceNumber = reply.DeviceNumber = IMSCSI_ALL_DEVICES;
    assert(!AIMWrFltrAbortConfirmed(&commit, STATUS_SUCCESS, bytes, &receipt));
    reply.Status = STATUS_SUCCESS;
    assert(AIMWrFltrRemoveResult(&commit, 0, size, &reply) == unknown);
}
