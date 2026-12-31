// Real endpoint lifecycle and dispatch with simulated device creation,
// process handle lookup and the same miniport as the stop tests.
#pragma comment(lib, "legacy_stdio_definitions.lib") // RtlStringCchPrintfW in the host
static DEVICE_OBJECT testEndpoint;
static AIMWRFLTR_OWNER_DEVICE association;
static bool failCreate, deleted;

static NTSTATUS CreateEndpoint(PDRIVER_OBJECT driver, ULONG bytes, PUNICODE_STRING name,
    DEVICE_TYPE type, ULONG flags, BOOLEAN exclusive, const UNICODE_STRING* security,
    const GUID* deviceClass, PDEVICE_OBJECT* result)
{
    assert(!locked && driver == filter.DriverObject && bytes == sizeof(association));
    assert(type == IOCTL_AIMWRFLTR_BASE && flags == FILE_DEVICE_SECURE_OPEN && !exclusive);
    assert(security && deviceClass && name->Buffer && name->Buffer[0] == L'\\');
    if (failCreate)
        return STATUS_INSUFFICIENT_RESOURCES;

    testEndpoint = {};
    association = {};
    testEndpoint.DeviceType = type;
    testEndpoint.Characteristics = flags;
    testEndpoint.Flags = DO_DEVICE_INITIALIZING;
    testEndpoint.DeviceExtension = &association;
    *result = &testEndpoint;
    return STATUS_SUCCESS;
}

static const UNICODE_STRING ownerSecurity = {};
#define IoCreateDeviceSecure CreateEndpoint
#define SDDL_DEVOBJ_SYS_ALL_ADM_ALL ownerSecurity
#define IoDeleteDevice(o) (assert((o) == &testEndpoint && !association.Disk && !deleted), deleted = true)
#define RtlInitUnicodeString(s,p) ((s)->Buffer = (p))
#undef KeInitializeSpinLock
#define KeInitializeSpinLock(p) (*(p) = 0)
#include "../ownerdevice.inl"
#undef RtlInitUnicodeString
#undef IoCreateDeviceSecure
#undef SDDL_DEVOBJ_SYS_ALL_ADM_ALL
#undef IoDeleteDevice
#undef KeInitializeSpinLock

static NTSTATUS Endpoint(Request& call, PFILE_OBJECT open = &owner)
{
    call.stack.FileObject = open;
    call.stack.DeviceObject = &testEndpoint;
    call.irp.Tail.Overlay.Thread = issuer;
    call.irp.RequestorMode = UserMode;
    // A nested cleanup may run while the submitter still owns the adapter.
    ULONG adapters = adapterReferences, controllers = controllerReferences;
    NTSTATUS status = AIMWrFltrDispatch(&testEndpoint, &call.irp);
    assert(call.Done() == (status != STATUS_PENDING));
    assert(!locked && !diskReferences && adapters == adapterReferences && controllers == controllerReferences);
    if (!NT_SUCCESS(status))
        assert(call.irp.IoStatus.Status == status && !call.irp.IoStatus.Information);
    return status;
}

static NTSTATUS Major(UCHAR major, PFILE_OBJECT open)
{
    Request call;
    call.stack.MajorFunction = major;
    IO_SECURITY_CONTEXT security = {};
    security.DesiredAccess = FILE_READ_DATA | FILE_WRITE_DATA;
    call.stack.Parameters.Create.SecurityContext = &security;
    call.stack.Parameters.Create.Options = 0;
    return Endpoint(call, open);
}

typedef AIMWRFLTR_OWNER_BINDING OwnerPacket;

static NTSTATUS Bind(OwnerPacket input, PFILE_OBJECT open = &owner, ULONG bytes = sizeof(OwnerPacket))
{
    OwnerPacket reply = input;
    Request call(IOCTL_AIMWRFLTR_BIND_OWNER);
    call.irp.AssociatedIrp.SystemBuffer = &reply;
    call.stack.Parameters.DeviceIoControl.InputBufferLength = sizeof(input);
    call.stack.Parameters.DeviceIoControl.OutputBufferLength = bytes;
    NTSTATUS status = Endpoint(call, open);
    assert(AIMWrFltrOwnerBound(&input, status, (ULONG)call.irp.IoStatus.Information, &reply)
        == (status == STATUS_SUCCESS));
    return status;
}

static ULONGLONG PrepareEndpoint()
{
    Request save;
    assert(Endpoint(save) == STATUS_PENDING);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(save.Done() && save.message.Result == AIMWRFLTR_RESULT_PREPARED);
    assert(save.message.PreparationId && retainedOwner == &owner);
    return save.message.PreparationId;
}

static void OwnerTests()
{
    BeginBinding();
    MountLun();
    Attach(Probe());
    failCreate = true;
    AIMWrFltrPublishOwnerDevice(filter.DriverObject, &extension);
    failCreate = false;
    assert(!extension.OwnerControl && !extension.Preparation.AttachmentId);
    assert(extension.Binding.AttachmentId && !extension.Binding.Live(extension.Binding.AttachmentId));
    AIMWrFltrDeleteOwnerDevice(&extension);
    Detach();
    RetireLun();
    CheckPortDrained();

    BeginBinding();
    MountLun();
    stopped = woken = notified = completed = 0;
    Attach(Probe());
    ULONGLONG id = extension.Binding.AttachmentId;
    AIMWrFltrPublishOwnerDevice(filter.DriverObject, &extension);
    assert(extension.OwnerControl == &testEndpoint && !(testEndpoint.Flags & DO_DEVICE_INITIALIZING));
    owner.DeviceObject = other.DeviceObject = &testEndpoint;
    adapterOpen.DeviceObject = &controller;
    owner.ReadAccess = owner.WriteAccess = FALSE;
    assert(Major(IRP_MJ_CREATE, &owner) == STATUS_SUCCESS);
    assert(owner.ReadAccess && owner.WriteAccess);
    assert(Major(IRP_MJ_CREATE, &other) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_WRITE, &owner) == STATUS_INVALID_DEVICE_REQUEST);
    Request unbound;
    assert(Endpoint(unbound) == STATUS_ACCESS_DENIED);

    OwnerPacket input = { sizeof(OwnerPacket), AIMWRFLTR_OWNER_VERSION, id, 20 };
    assert(!extension.Preparation.AttachmentId && Bind(input) == STATUS_INVALID_DEVICE_STATE);
    extension.Preparation.AttachmentId = id;
    assert(AIMWrFltrVerifyBinding(&extension));

    // Disk discovery still works. A client using only the old disk
    // controls cannot reserve or submit, even with the current ID.
    AIMWrFltrDiskDispatch[IRP_MJ_DEVICE_CONTROL] = AIMWrFltrDeviceControl;
    Request discovery;
    discovery.message.Operation = AIMWRFLTR_QUERY;
    discovery.message.AttachmentId = 0;
    assert(AIMWrFltrDispatch(&filter, &discovery.irp) == STATUS_SUCCESS);
    assert(discovery.message.Result == AIMWRFLTR_RESULT_READY && discovery.message.AttachmentId == id);
    Packet query = { sizeof(Packet), 1, AIMWRFLTR_REMOVE_QUERY, 0, id, 0, 4, 0, 0 };
    RemoveCall(query).Reject(STATUS_INVALID_DEVICE_REQUEST);
    assert(Request().Dispatch() == STATUS_ACCESS_DENIED && !extension.Preparation.Reserved());

    OwnerPacket reply = input;
    reply.DiskHandle = 0;
    assert(!AIMWrFltrOwnerBound(&input, STATUS_INVALID_DEVICE_REQUEST, 0, NULL));
    assert(!AIMWrFltrOwnerBound(&input, STATUS_SUCCESS, sizeof(reply) - 1, &reply));
    assert(!AIMWrFltrOwnerBound(&input, STATUS_SUCCESS, sizeof(reply), &input));
    ++reply.Version;
    assert(!AIMWrFltrOwnerBound(&input, STATUS_SUCCESS, sizeof(reply), &reply));
    --reply.Version;
    ++reply.AttachmentId;
    assert(!AIMWrFltrOwnerBound(&input, STATUS_SUCCESS, sizeof(reply), &reply));

    ULONG initial = lookups;
    OwnerPacket bad = input;
    ++bad.Version;
    assert(Bind(bad) == STATUS_REVISION_MISMATCH);
    bad = input;
    ++bad.AttachmentId;
    assert(Bind(bad) == STATUS_INVALID_DEVICE_STATE);
    bad = input;
    bad.DiskHandle |= 1ULL << 32;
    assert(Bind(bad) == STATUS_INVALID_PARAMETER);
    assert(Bind(input, &owner, sizeof(input) - 1) == STATUS_BUFFER_TOO_SMALL);
    owner.WriteAccess = FALSE;
    assert(Bind(input) == STATUS_ACCESS_DENIED);
    owner.WriteAccess = TRUE;
    process = NULL;
    assert(Bind(input) == STATUS_ACCESS_DENIED);
    process = (PEPROCESS)&filter;
    refuseLock = true;
    assert(Bind(input) == STATUS_DELETE_PENDING);
    refuseLock = false;
    assert(initial == lookups);
    bad.DiskHandle = 8;
    assert(Bind(bad) == STATUS_ACCESS_DENIED);
    bad.DiskHandle = 16;
    assert(Bind(bad) == STATUS_INVALID_HANDLE);
    bad.DiskHandle = 4;
    assert(Bind(bad) == STATUS_ACCESS_DENIED);
    diskOpen.DeviceObject = &filter;
    diskOpen.Flags = FO_VOLUME_OPEN;
    assert(Bind(input) == STATUS_ACCESS_DENIED);
    diskOpen.DeviceObject = &backing;
    diskOpen.Flags |= FO_CLEANUP_COMPLETE;
    assert(Bind(input) == STATUS_ACCESS_DENIED);
    diskOpen.Flags = 0;
    assert(Bind(input) == STATUS_ACCESS_DENIED);
    diskOpen.Flags = FO_VOLUME_OPEN;
    assert(!owner.FsContext && Bind(input) == STATUS_SUCCESS);
    assert(Bind(input) == STATUS_INVALID_DEVICE_STATE);
    assert(Bind(input, &other) == STATUS_SUCCESS);
    diskOpen.DeviceObject = NULL;
    assert(!diskReferences);

    Packet probe = query;
    probe.AdapterHandle = 8;
    RemoveCall denied(probe);
    assert(Endpoint(denied) == STATUS_ACCESS_DENIED);
    adapterOpen.DeviceObject = &filter;
    probe = query;
    RemoveCall wrong(probe);
    assert(Endpoint(wrong) == STATUS_SUCCESS && probe.Result == AIMWRFLTR_REMOVE_REFUSED);
    adapterOpen.DeviceObject = &controller;
    probe = query;
    RemoveCall supported(probe);
    assert(Endpoint(supported) == STATUS_SUCCESS && probe.Result == AIMWRFLTR_REMOVE_SUPPORTED);

    Request pending;
    assert(Endpoint(pending) == STATUS_PENDING);
    pending.irp.Cancel = TRUE;
    PDRIVER_CANCEL cancel = IoSetCancelRoutine(&pending.irp, NULL);
    assert(cancel);
    cancel(&testEndpoint, &pending.irp);
    assert(pending.Done() && pending.irp.IoStatus.Status == STATUS_CANCELLED);
    CheckDrained();

    Packet commit = query;
    commit.Operation = AIMWRFLTR_REMOVE_COMMIT;
    commit.PreparationId = PrepareEndpoint();
    Packet copy = commit;
    RemoveCall copied(copy);
    assert(Endpoint(copied, &other) == STATUS_SUCCESS && copy.Result == AIMWRFLTR_REMOVE_REFUSED);
    assert(copy.Status == STATUS_ACCESS_DENIED && !stopped);
    Request abortOther;
    abortOther.message.Operation = AIMWRFLTR_ABORT;
    abortOther.message.PreparationId = commit.PreparationId;
    assert(Endpoint(abortOther, &other) == STATUS_ACCESS_DENIED);
    assert(references == 1 && !diskReferences);

    // Duplicated handles refer to the same FILE_OBJECT.
    PFILE_OBJECT duplicate = &owner;
    Request abortSame;
    abortSame.message = abortOther.message;
    assert(Endpoint(abortSame, duplicate) == STATUS_SUCCESS);
    assert(abortSame.message.Result == AIMWRFLTR_RESULT_ABORTED && !references);
    commit.PreparationId = PrepareEndpoint();
    RemoveCall accept(commit);
    assert(Endpoint(accept, duplicate) == STATUS_SUCCESS && commit.Result == AIMWRFLTR_REMOVE_ACCEPTED);
    assert(stopped == 1 && !references && !diskReferences);

    Detach();
    AIMWrFltrDeleteOwnerDevice(&extension);
    assert(deleted && !extension.OwnerControl && !association.Disk && association.Revoked);
    RetireLun();
    CheckPortDrained();

    // Reuse the disk extension and number while both old opens survive.
    BeginBinding();
    MountLun();
    assert(EnableFixture() != id);
    Request stale;
    assert(Endpoint(stale) == STATUS_DEVICE_REMOVED);
    assert(Bind(input, &other) == STATUS_DEVICE_REMOVED);
    assert(Major(IRP_MJ_CREATE, &owner) == STATUS_DEVICE_REMOVED);
    ULONGLONG replacement = Prepare();
    assert(Major(IRP_MJ_CLEANUP, &owner) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CLOSE, &owner) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CLEANUP, &other) == STATUS_SUCCESS);
    assert(Major(IRP_MJ_CLOSE, &other) == STATUS_SUCCESS);
    assert(extension.Preparation.PreparationId == replacement && references == 1 && saves == 1);
    assert(AbortSave(replacement) == STATUS_SUCCESS);
    owner.DeviceObject = other.DeviceObject = NULL;
    owner.FsContext = other.FsContext = NULL;
    Detach();
    RetireLun();
    CheckPortDrained();
    puts("PASS: owner endpoint, negotiation, scoped disk access, duplicate and foreign opens, stop and late close");
}
