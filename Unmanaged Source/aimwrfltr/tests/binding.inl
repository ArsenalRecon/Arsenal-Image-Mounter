// Run real filter dispatch and worker preparation against the miniport
// fixture. The original admission-only tests have no disk PDO.
#include "binding.h"
static KEVENT events[128];
static ULONG created, handles;

static NTSTATUS NewEvent(PHANDLE h, ACCESS_MASK, POBJECT_ATTRIBUTES attrs, EVENT_TYPE type, BOOLEAN state)
{
    assert(!locked && attrs->Attributes == OBJ_KERNEL_HANDLE && type == NotificationEvent && !state);
    if (fault == NoEvent)
        return STATUS_INSUFFICIENT_RESOURCES;
    assert(created < RTL_NUMBER_OF(events));
    *h = &events[created++];
    ++handles;
    return STATUS_SUCCESS;
}

static NTSTATUS ReferenceEvent(HANDLE h, PVOID* object)
{
    assert(!locked && handles == 1);
    if (fault == NoEventRef)
        return STATUS_INVALID_HANDLE;
    ++eventRefs;
    *object = h;
    return STATUS_SUCCESS;
}

static NTSTATUS Control(PDEVICE_OBJECT disk, UCHAR major, ULONG code, IMSCSI_OVERLAY_BINDING* packet,
    ULONG input, ULONG output, PIO_STATUS_BLOCK result)
{
    assert(!locked && major == IRP_MJ_DEVICE_CONTROL && code == IOCTL_IMSCSI_BIND_OVERLAY);
    assert(input == sizeof(*packet) && output == input);
    if (!disk)
    {
        assert(packet->Operation == IMSCSI_BIND_VERIFY);
        result->Information = input;
        packet->Acknowledged = IMSCSI_BIND_REQUIRED;
        return STATUS_SUCCESS;
    }
    return SendBinding(disk, packet, result);
}

#undef KeSetEvent
#undef KeReadStateEvent
#undef ObReferenceObjectByHandle
#undef ObDereferenceObject
#define KeReadStateEvent(e) ((e)->Header.SignalState)
#define KeSetEvent(e,p,w) ((e)->Header.SignalState = 1)
#define ObReferenceObjectByHandle(h,a,t,m,o,i) ReferenceEvent(h,o)
#define ObDereferenceObject(o) (assert(!locked && eventRefs),--eventRefs)
#define ZwCreateEvent NewEvent
#define ZwClose(h) (assert(handles == 1),--handles)
#define AIMWrFltrSynchronousDeviceControl(d,f,m,c,p,i,o,r) Control(d,m,c,p,i,o,r)
#include "../overlaybinding.inl"

static void BeginBinding()
{
    Start();
    extension.Preparation.AttachmentId = 0;
    extension.Binding = {};
    extension.PhysicalDeviceObject = &diskPdo;
    extension.DiffDeviceHandle = &overlay;
    overlay.DeviceObject = &backing;
    backing.DeviceType = FILE_DEVICE_DISK;
}

static void Detach()
{
    AIMWrFltrBeginRemoval(&extension, true);
    AIMWrFltrBeginRemoval(&extension, false);
    CheckDrained();
    extension.Binding.Release();
    extension.Binding.Release();
    assert(!handles);
}

static IMSCSI_OVERLAY_BINDING Probe()
{
    IMSCSI_OVERLAY_BINDING request = {};
    assert(AIMWrFltrProbeBinding(&diskPdo, 3, 0, request));
    return request;
}

static void Attach(IMSCSI_OVERLAY_BINDING request)
{
    AIMWrFltrRegisterBinding(&extension, request);
    assert(!handles && !extension.Preparation.AttachmentId);
}

static ULONGLONG EnableFixture()
{
    Attach(Probe());
    // Enable only in the host, after checking public readiness stayed off.
    Request query;
    query.message.Operation = AIMWRFLTR_QUERY;
    assert(query.Dispatch() == STATUS_SUCCESS && query.message.Result == AIMWRFLTR_RESULT_UNAVAILABLE);
    extension.Preparation.AttachmentId = extension.Binding.AttachmentId;
    assert(AIMWrFltrVerifyBinding(&extension));
    return extension.Binding.AttachmentId;
}

static void BindingPdoType(DEVICE_TYPE type)
{
    BeginBinding();
    MountLun();
    diskPdo.DeviceType = type;
    auto stale = Probe();
    RetireLun();
    CheckPortDrained();

    // Reuse the same number and backing file between probe and register.
    MountLun();
    diskPdo.DeviceType = type;
    Attach(stale);
    assert(!extension.Binding.Revoked && !eventRefs && fileRefs == 1);
    auto probe = Probe();
    assert(probe.LunId != stale.LunId);

    diskPdo.DeviceType = FILE_DEVICE_CONTROLLER;
    IMSCSI_OVERLAY_BINDING invalid = {};
    assert(!AIMWrFltrProbeBinding(&diskPdo, 3, 0, invalid));
    Attach(probe);
    assert(!extension.Binding.Revoked && !eventRefs && fileRefs == 1);

    diskPdo.DeviceType = type;
    const Fault mismatches[] = { WrongParent, WrongPort, WrongFile };
    for (Fault f : mismatches)
    {
        fault = f;
        Attach(probe);
        assert(!extension.Binding.Revoked && !eventRefs && fileRefs == 1);
    }
    fault = None;
    Attach(probe);
    assert(extension.Binding.Revoked && extension.Binding.AttachmentId);
    extension.Preparation.AttachmentId = extension.Binding.AttachmentId;
    assert(AIMWrFltrVerifyBinding(&extension));

    // Send stale IDs to the miniport without changing the live filter state.
    auto verify = probe;
    verify.Operation = IMSCSI_BIND_VERIFY;
    verify.AttachmentId = extension.Binding.AttachmentId;
    assert(AIMWrFltrBindingRequest(&diskPdo, verify));
    verify.LunId = stale.LunId;
    assert(!AIMWrFltrBindingRequest(&diskPdo, verify));
    verify.LunId = probe.LunId;
    ++verify.AttachmentId;
    assert(!AIMWrFltrBindingRequest(&diskPdo, verify));

    diskPdo.DeviceType = FILE_DEVICE_CONTROLLER;
    assert(!AIMWrFltrVerifyBinding(&extension));
    // The disk PDO can change from mass storage to disk after AddDevice.
    diskPdo.DeviceType = FILE_DEVICE_DISK;
    assert(AIMWrFltrVerifyBinding(&extension));
    RetireLun();
    MountLun();
    assert(!AIMWrFltrVerifyBinding(&extension));
    Detach();
    RetireLun();
    CheckPortDrained();
}

static void BindingTests()
{
    BindingPdoType(FILE_DEVICE_DISK);
    BindingPdoType(FILE_DEVICE_MASS_STORAGE);
    puts("PASS: disk and mass storage PDO binding, type change, identity checks and reuse");

    const Fault failures[] = { NoFile, NoPort, NoAdapter, NoName, NoMemory, NoWorker,
        NoParent, NoRundown, StopDuringLookup, WrongParent, WrongPort, BadVersion,
        MissingCapability, OldPort, LostReply, ShortReply, NoAck };
    for (Fault f : failures)
    {
        BeginBinding();
        fault = f;
        MountLun();
        IMSCSI_OVERLAY_BINDING probe = {};
        assert(!AIMWrFltrProbeBinding(&diskPdo, 3, 0, probe));
        Detach();
        RetireLun();
        CheckPortDrained();
    }

    const Fault registration[] = { NoEvent, NoEventRef, NoFileRef, NoPortEventRef,
        WrongFile, WrongPort, NoParent, MissingCapability, OldPort, NoRundown,
        ShortReply, LostReply, NoAck, StopDuringLookup };
    for (Fault f : registration)
    {
        BeginBinding();
        MountLun();
        auto probe = Probe();
        fault = f;
        Attach(probe);
        assert(!extension.Binding.Revoked);
        Detach();
        RetireLun();
        CheckPortDrained();
    }

    BeginBinding();
    backing.DeviceType = FILE_DEVICE_NULL;
    MountLun();
    IMSCSI_OVERLAY_BINDING ram = {};
    assert(!AIMWrFltrProbeBinding(&diskPdo, 3, 0, ram));
    RetireLun();
    CheckPortDrained();
    BeginBinding();
    MountLun();
    auto stale = Probe();
    extension.WorkerThread = NULL;
    Attach(stale);
    assert(!extension.Binding.Revoked);
    extension.WorkerThread = &extension;
    extension.Statistics.Initialized = FALSE;
    Attach(stale);
    assert(!extension.Binding.Revoked);
    extension.Statistics.Initialized = TRUE;
    overlay.Flags |= FO_DELETE_ON_CLOSE;
    Attach(stale);
    assert(!extension.Binding.Revoked);
    overlay.Flags &= ~FO_DELETE_ON_CLOSE;
    extension.Statistics.IgnoreFlushBuffers = TRUE;
    Attach(stale);
    assert(!extension.Binding.Revoked);
    extension.Statistics.IgnoreFlushBuffers = FALSE;
    OtherAdapter(true);
    Attach(stale);
    assert(!extension.Binding.Revoked);
    OtherAdapter(false);
    RetireLun();
    MountLun();
    Attach(stale);
    assert(!extension.Binding.Revoked);
    RetireLun();
    MountLun(true);
    Attach(stale);
    assert(!extension.Binding.Revoked);

    auto concurrent = Probe();
    ULONGLONG first = EnableFixture();
    PKEVENT original = extension.Binding.Revoked;
    AIMWrFltrRegisterBinding(&extension, concurrent);
    assert(extension.Binding.Revoked == original && eventRefs == 2 && !handles);
    assert(AIMWrFltrVerifyBinding(&extension));
    ULONGLONG id = Prepare();
    assert(AbortSave(id, &other) == STATUS_ACCESS_DENIED);
    Detach();
    BeginBinding();
    assert(EnableFixture() != first);
    assert(eventRefs == 2 && fileRefs == 1);
    Request old;
    old.message.AttachmentId = first;
    assert(old.Dispatch() == STATUS_INVALID_DEVICE_STATE);
    Request save;
    assert(save.Dispatch() == STATUS_PENDING);
    duringSave = StopLun;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    duringSave = NULL;
    assert(save.irp.IoStatus.Status == STATUS_DEVICE_REMOVED && !save.irp.IoStatus.Information);
    assert(!extension.Preparation.Reserved());
    RetireLun();
    assert(!AIMWrFltrVerifyBinding(&extension));
    Detach();
    CheckPortDrained();

    BeginBinding();
    MountLun();
    EnableFixture();
    Request queued;
    assert(queued.Dispatch() == STATUS_PENDING);
    RetireLun();
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(!saves && queued.irp.IoStatus.Status == STATUS_DEVICE_REMOVED);
    Request query;
    query.message.Operation = AIMWRFLTR_QUERY;
    query.message.AttachmentId = 0;
    assert(query.Dispatch() == STATUS_SUCCESS && query.message.Result == AIMWRFLTR_RESULT_UNAVAILABLE);
    Detach();
    CheckPortDrained();

    BeginBinding();
    MountLun();
    EnableFixture();
    fault = NoAck;
    Request unconfirmed;
    assert(unconfirmed.Dispatch() == STATUS_PENDING);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(!saves && unconfirmed.irp.IoStatus.Status == STATUS_DEVICE_REMOVED);
    RetireLun();
    Detach();
    CheckPortDrained();
    BeginBinding();
    MountLun();
    EnableFixture();
    id = Prepare();
    RetireLun();
    RetireLun();
    assert(!AIMWrFltrVerifyBinding(&extension));
    assert(AbortSave(id, &other) == STATUS_ACCESS_DENIED);
    assert(AbortSave(id) == STATUS_SUCCESS);
    Detach();
    CheckPortDrained();
    puts("PASS: registration, partial failure, reattachment, adapter and LU reuse, save rundown");
}
