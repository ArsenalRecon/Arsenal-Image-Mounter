// User-mode interleavings against the real write and control dispatch.
// Use the WDK headers and the build flags in README.md.
#include <ntifs.h>
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#ifdef NDEBUG
#error Admission regression requires assertions enabled
#endif

bool locked;
static bool refuseLock, failAllocation;
static ULONG references, saves, allocations;
static PVOID tags[16];
static void (*beforeAcquire)();

static NTSTATUS Acquire(PVOID tag)
{
    if (beforeAcquire)
        beforeAcquire();
    if (refuseLock)
        return STATUS_DELETE_PENDING;
    for (PVOID& slot : tags)
    {
        if (!slot)
        {
            slot = tag;
            return STATUS_SUCCESS;
        }
    }
    abort();
}

static void Release(PVOID tag)
{
    assert(!locked && tag);
    for (PVOID& slot : tags)
    {
        if (slot == tag)
        {
            slot = NULL;
            return;
        }
    }
    abort();
}

static void CompleteIrp(PIRP irp)
{
    assert(!locked && !irp->CancelRoutine && !irp->Tail.Overlay.DriverContext[0]);
    irp->Tail.Overlay.DriverContext[0] = irp;
}

// Match the filter's zero-filled nonpaged allocations, including failure.
void* __cdecl operator new(size_t size)
{
    if (failAllocation)
        return NULL;
    ++allocations;
    return calloc(1, size);
}

void __cdecl operator delete(void* p)
{
    if (p)
    {
        assert(allocations);
        --allocations;
        free(p);
    }
}

#undef IoAcquireRemoveLock
#undef IoReleaseRemoveLock
#undef IoCompleteRequest
#undef ExAllocatePoolWithTag
#undef MmGetSystemAddressForMdlSafe
#define IoAcquireRemoveLock(lock, tag) Acquire(tag)
#define IoReleaseRemoveLock(lock, tag) ((void)(lock), Release(tag))
#define IoCompleteRequest(irp, priority) CompleteIrp(irp)
#define ExAllocatePoolWithTag(pool, bytes, tag) ::operator new(bytes)
#define MmGetSystemAddressForMdlSafe(...) NULL
#define DbgPrint(...) ((void)0)
#include "../aimwrfltr.h"
#include <common.h>

static DEVICE_EXTENSION extension;
static DEVICE_OBJECT filter, backing;
static FILE_OBJECT owner, other;
FILE_OBJECT overlay;
static LONG table[16];
static PSCATTERED_IRP outstanding[2];
static bool failSave;
static PIRP cancelDuringSave;
static void (*duringSave)();

static void Lock()
{
    assert(!locked);
    locked = true;
}

static void UnlockQueue()
{
    assert(locked);
    locked = false;
}

static void (*onDisposition)();
static NTSTATUS Disposition(HANDLE h, PIO_STATUS_BLOCK io,
    PFILE_DISPOSITION_INFORMATION info, ULONG length, FILE_INFORMATION_CLASS what)
{
    assert(!locked && h && info->DeleteFile && length == sizeof(*info));
    assert(what == FileDispositionInformation && extension.Preparation.DirectMutations);
    assert(onDisposition);
    onDisposition();
    return io->Status = STATUS_SUCCESS;
}

// Keep one lower reference outstanding until the test completes it.
PIRP SCATTERED_IRP::BuildIrp(UCHAR major, PDEVICE_OBJECT, PFILE_OBJECT,
    ULONG, ULONG bytes, PLARGE_INTEGER offset)
{
    assert(!locked && bytes == 512);
    if (major == IRP_MJ_READ)
    {
        assert(!DirectMutation);
        BytesCompleted = bytes;
        return NULL;
    }
    assert(major == IRP_MJ_WRITE);
    ULONG index = offset->LowPart == 512 ? 0 : 1;
    assert(!outstanding[index] && DirectMutation == &extension);
    outstanding[index] = this;
    ++ScatterCount;
    return NULL;
}

static void Finish(ULONG index)
{
    PSCATTERED_IRP scatter = outstanding[index];
    outstanding[index] = NULL;
    scatter->Complete();
}

static NTSTATUS FixtureSave(PDEVICE_EXTENSION ext, PULONG step)
{
    assert(ext == &extension && !locked && !ext->Preparation.DirectMutations);
    assert(!outstanding[0] && !outstanding[1]);
    ++saves;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (ext->DiffHeaderBuffer)
        return AIMWrFltrSaveDiffDevice(ext, step);
#endif
    if (duringSave)
        duringSave();
    if (cancelDuringSave)
        cancelDuringSave->Cancel = TRUE;
    *step = failSave ? AIMWRFLTR_STEP_FLUSH : AIMWRFLTR_STEP_NONE;
    return failSave ? STATUS_DISK_FULL : STATUS_SUCCESS;
}

static FILE_OBJECT adapterOpen;
static POBJECT_TYPE fileType = (POBJECT_TYPE)&adapterOpen;
static ULONG adapterReferences, lookups;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
static FILE_OBJECT diskOpen;
static ULONG diskReferences;
#endif
static KIRQL currentIrql;
static PETHREAD issuer = (PETHREAD)&owner;
static PEPROCESS process = (PEPROCESS)&filter;

static NTSTATUS ReferenceAdapter(HANDLE handle, ACCESS_MASK access, POBJECT_TYPE type,
    KPROCESSOR_MODE mode, PVOID* object, POBJECT_HANDLE_INFORMATION info)
{
    assert(!locked && !currentIrql && process == (PEPROCESS)&filter);
    assert(access == (FILE_READ_DATA | FILE_WRITE_DATA) && mode == UserMode);
    assert(type == fileType && !info);
    ++lookups;
    if (handle == (HANDLE)8)
        return STATUS_ACCESS_DENIED;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (handle == (HANDLE)20)
    {
        ++diskReferences;
        *object = &diskOpen;
        return STATUS_SUCCESS;
    }
#endif
    if (handle != (HANDLE)4)
        return STATUS_INVALID_HANDLE;
    ++adapterReferences;
    *object = &adapterOpen;
    return STATUS_SUCCESS;
}

static PFILE_OBJECT retainedOwner;

static void ReferenceOwner(PFILE_OBJECT open)
{
    assert(locked && !retainedOwner && !references && (open == &owner || open == &other));
    retainedOwner = open;
    ++references;
}

static void ReleaseOwner(PFILE_OBJECT open)
{
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (open == &diskOpen)
    {
        assert(!locked && diskReferences == 1);
        --diskReferences;
        return;
    }
#endif
    if (open == &adapterOpen)
    {
        assert(!locked && adapterReferences);
        --adapterReferences;
        return;
    }
    assert(!locked && open == retainedOwner && references == 1);
    retainedOwner = NULL;
    --references;
}

static NTSTATUS Forward(PIRP irp)
{
    assert(!locked && IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_CLEANUP);
    CompleteIrp(irp);
    return STATUS_SUCCESS;
}

#undef ObDereferenceObject
#define ObDereferenceObject ReleaseOwner
#undef IoCallDriver
#undef IoReleaseCancelSpinLock
#undef ObReferenceObject
#undef AIMWrFltrAcquireLock
#undef AIMWrFltrReleaseLock
static NTSTATUS UnexpectedCall() { abort(); }
#define IoCallDriver(...) UnexpectedCall()
#define IoReleaseCancelSpinLock(irql) ((void)(irql))
#define ObReferenceObject ReferenceOwner
#define AIMWrFltrAcquireLock(a,b,c) ((void)(b),(void)(c),Lock())
#define AIMWrFltrReleaseLock(...) UnlockQueue()
#define KeSetEvent(...) ((void)0)
#define ZwSetInformationFile Disposition
#define AIMWrFltrForwardIrpSynchronous(...) STATUS_INVALID_DEVICE_REQUEST
#define AIMWrFltrSendToNextDriver(device, irp) Forward(irp)
#define AIMWrFltrInitializeDiffDevice(...) STATUS_DEVICE_NOT_READY
#undef KeGetCurrentIrql
#undef PsGetCurrentThread
#undef PsGetCurrentProcess
#undef ObReferenceObjectByHandle
#define KeGetCurrentIrql() currentIrql
#define PsGetCurrentThread() issuer
#define IoThreadToProcess(thread) ((PEPROCESS)&filter)
#define PsGetCurrentProcess() process
#define ObReferenceObjectByHandle ReferenceAdapter
#define IoFileObjectType (&fileType)
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
#include "binding.h"
static ULONG controllerReferences;
static PDEVICE_OBJECT ReferenceController(PDEVICE_OBJECT object)
{
    assert(!locked && object);
    ++controllerReferences;
    return object;
}

static void ReleaseOwner(PDEVICE_OBJECT object)
{
    assert(!locked && object && controllerReferences);
    --controllerReferences;
}

#undef IoAcquireCancelSpinLock
static void InitializeAccess(ACCESS_MASK access, ULONG, PFILE_OBJECT file, PSHARE_ACCESS)
{
    assert(!locked);
    file->ReadAccess = (access & FILE_READ_DATA) != 0;
    file->WriteAccess = (access & FILE_WRITE_DATA) != 0;
}
#define IoSetShareAccess InitializeAccess
#define IoAcquireCancelSpinLock(irql) (*(irql) = PASSIVE_LEVEL)
#define IoGetAttachedDeviceReference ReferenceController
#define IoGetRelatedDeviceObject(open) ((open)->DeviceObject)
#define AIMWrFltrSynchronousDeviceControl SendStop
#endif
#define AIMWrFltrSaveDiffDevice FixtureSave
#include "../ioctl.cpp"
#undef AIMWrFltrSaveDiffDevice
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
#undef AIMWrFltrSynchronousDeviceControl
#endif

#define KeReadStateEvent(...) FALSE
#define AIMWrFltrIsQueueDeeperThan(a,b,c,irql) ((void)(irql),0UL)
ULONG MaxQueueDepth;
PKEVENT HighCommitCondition;
namespace
{
namespace Writes
{
#include "../write.cpp"
}
}

struct Request
{
    IRP irp;
    IO_STACK_LOCATION stack;
    AIMWRFLTR_PREPARATION message;
    LARGE_INTEGER offset;
    UCHAR data[512];

    explicit Request(ULONG control = IOCTL_AIMWRFLTR_PREPARATION)
    {
        memset(this, 0, sizeof(*this));
        irp.Tail.Overlay.CurrentStackLocation = &stack;
        stack.FileObject = &owner;
        stack.MajorFunction = IRP_MJ_DEVICE_CONTROL;
        auto& p = stack.Parameters.DeviceIoControl;
        p.IoControlCode = control;
        if (control == IOCTL_AIMWRFLTR_PREPARATION)
        {
            irp.AssociatedIrp.SystemBuffer = &message;
            p.InputBufferLength = p.OutputBufferLength = sizeof(message);
            message.Size = sizeof(message);
            message.Version = AIMWRFLTR_PREPARATION_VERSION;
            message.Operation = AIMWRFLTR_PREPARE;
            message.AttachmentId = extension.Preparation.AttachmentId;
        }
        else
        {
            irp.AssociatedIrp.SystemBuffer = &offset;
            p.InputBufferLength = sizeof(offset);
            p.OutputBufferLength = sizeof(data);
        }
    }

    bool Done() const { return irp.Tail.Overlay.DriverContext[0] == &irp; }

    NTSTATUS Dispatch()
    {
        NTSTATUS status = AIMWrFltrDeviceControl(&filter, &irp);
        assert(Done() == (status != STATUS_PENDING));
        return status;
    }

    NTSTATUS Write(ULONG slot)
    {
        stack.MajorFunction = IRP_MJ_WRITE;
        stack.Parameters.Write.Length = sizeof(data);
        stack.Parameters.Write.ByteOffset.QuadPart = slot * DIFF_BLOCK_SIZE;
        irp.AssociatedIrp.SystemBuffer = data;
        NTSTATUS status = Writes::AIMWrFltrWrite(&filter, &irp);
        assert(Done() == (status != STATUS_PENDING));
        return status;
    }

    void Cancel(bool workerRaces = false)
    {
        irp.Cancel = TRUE;
        PDRIVER_CANCEL cancel = IoSetCancelRoutine(&irp, NULL);
        assert(cancel && !Done());
        if (workerRaces)
        {
            Lock();
            PLIST_ENTRY entry = extension.ListHead.Flink;
            assert(!AIMWrFltrClaimPreparationLocked(&extension, entry));
            assert(entry == &extension.ListHead);
            UnlockQueue();
        }
        cancel(&filter, &irp);
        assert(Done() && irp.IoStatus.Status == STATUS_CANCELLED);
    }
};

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
static NTSTATUS Endpoint(Request& call, PFILE_OBJECT open);
#endif

// The admission-only tests still use a synthetic disk reservation.
static NTSTATUS SessionRequest(Request& call, PFILE_OBJECT open)
{
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (extension.OwnerControl)
        return Endpoint(call, open);
#endif
    call.stack.FileObject = open;
    return call.Dispatch();
}

static void Start()
{
    extension = {};
    extension.Statistics.IsProtected = extension.Statistics.Initialized = TRUE;
    extension.Preparation.AttachmentId = 12;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    static KEVENT live;
    live.Header.SignalState = 0;
    extension.Binding = { 1, 12, 0, 0, &live, NULL, NULL, false };
#endif
    extension.DiffDeviceHandle = extension.WorkerThread = &extension;
    extension.DeviceObject = &filter;
    filter.DeviceExtension = &extension;
    filter.Flags = DO_BUFFERED_IO;
    backing.SectorSize = 512;
    extension.TargetDeviceObject = extension.DiffDeviceObject = &backing;
    extension.DiffFileObject = &overlay;
    extension.DiffDeviceSectorSize = 512;
    auto& head = extension.Statistics.DiffDeviceVbr.Fields.Head;
    head.Size.QuadPart = sizeof(table) / sizeof(*table) * DIFF_BLOCK_SIZE;
    head.OffsetToPrivateData = 1;
    head.OffsetToLogData = 2;
    head.SizeOfPrivateData = head.SizeOfLogData = 1;
    extension.AllocationTable = table;
    table[0] = 515;
    owner.ReadAccess = owner.WriteAccess = other.ReadAccess = other.WriteAccess = TRUE;
    InitializeListHead(&extension.ListHead);
    saves = 0;
}

static void CleanupOpen(PFILE_OBJECT open)
{
    Request cleanup;
    cleanup.stack.MajorFunction = IRP_MJ_CLEANUP;
    cleanup.stack.FileObject = open;
    assert(AIMWrFltrCleanup(&filter, &cleanup.irp) == STATUS_SUCCESS && cleanup.Done());
}

static void CheckDrained()
{
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (extension.OwnerControl)
        assert(!extension.Preparation.Owner);
#endif
    if (extension.Preparation.Owner && extension.Preparation.PreparationId)
        CleanupOpen(&owner);
    assert(!locked && !allocations && !adapterReferences && !extension.Preparation.Queued);
    assert(!extension.Preparation.DirectMutations && IsListEmpty(&extension.ListHead));
    for (PVOID tag : tags)
        assert(!tag);
    assert(!references && !retainedOwner && !extension.Preparation.Owner && !extension.Preparation.OwnerCleanup);
}

// Step the FIFO one entry at a time. The combined teardown tests also
// run the real save against the memory-backed image in metadata.cpp.
static void Run(UCHAR major, bool save = false)
{
    Lock();
    PLIST_ENTRY entry = extension.ListHead.Flink;
    assert(entry != &extension.ListHead);
    assert(AIMWrFltrClaimPreparationLocked(&extension, entry) == save);
    UnlockQueue();
    PCACHED_IRP item = CONTAINING_RECORD(entry, CACHED_IRP, ListEntry);
    assert(item->IoStack.MajorFunction == major);
    NTSTATUS status = save ? AIMWrFltrRunPreparation(&extension, item) : STATUS_SUCCESS;
    if (item->Irp)
    {
        item->Irp->IoStatus.Status = status;
        CompleteIrp(item->Irp);
    }
    Release(item);
    RemoveEntryList(entry);
    delete item;
}

static NTSTATUS Trim()
{
    Request request(IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES);
    struct
    {
        DEVICE_MANAGE_DATA_SET_ATTRIBUTES attrs;
        DEVICE_DATA_SET_RANGE range;
    } input = {};
    input.attrs.Action = DeviceDsmAction_Trim;
    input.attrs.DataSetRangesOffset = (ULONG)sizeof(input) - sizeof(input.range);
    input.attrs.DataSetRangesLength = sizeof(input.range);
    input.range.LengthInBytes = 512;
    request.stack.Parameters.DeviceIoControl.InputBufferLength = sizeof(input);
    request.irp.AssociatedIrp.SystemBuffer = &input;
    return request.Dispatch();
}

static void RejectMutations()
{
    assert(Request().Write(0) == STATUS_DEVICE_BUSY);
    assert(Request().Write(1) == STATUS_DEVICE_BUSY);
    extension.DiffDeviceSectorSize = 4096;
    Request deferred;
    assert(deferred.Write(1) == STATUS_DEVICE_BUSY && !(deferred.stack.Control & SL_PENDING_RETURNED));
    extension.DiffDeviceSectorSize = 512;
    assert(Trim() == STATUS_DEVICE_BUSY);
    assert(Request(IOCTL_DISK_IS_WRITABLE).Dispatch() == STATUS_MEDIA_WRITE_PROTECTED);
    Request read(IOCTL_AIMWRFLTR_READ_PRIVATE_DATA);
    assert(AIMWrFltrDeviceControl(&filter, &read.irp) == STATUS_PENDING);
    assert(read.Done() && read.irp.IoStatus.Status == STATUS_SUCCESS && read.irp.IoStatus.Information == 512);
    assert(Request(IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA).Dispatch() == STATUS_DEVICE_BUSY);
    assert(Request(IOCTL_AIMWRFLTR_WRITE_LOG_DATA).Dispatch() == STATUS_DEVICE_BUSY);
    assert(Request(IOCTL_AIMWRFLTR_DELETE_ON_CLOSE).Dispatch() == STATUS_DEVICE_BUSY);
    Request competing;
    assert(SessionRequest(competing, &other) == STATUS_SUCCESS &&
        competing.message.Result == AIMWRFLTR_RESULT_BUSY);
    AIMWRFLTR_DEVICE_STATISTICS stats = {};
    Request query(IOCTL_AIMWRFLTR_GET_DEVICE_DATA);
    query.stack.Parameters.DeviceIoControl.OutputBufferLength = sizeof(stats);
    query.irp.AssociatedIrp.SystemBuffer = &stats;
    assert(query.Dispatch() == STATUS_SUCCESS && stats.Initialized && stats.IsProtected);
}

static void Ordering()
{
    Start();
    Request data(IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA), log(IOCTL_AIMWRFLTR_WRITE_LOG_DATA);
    assert(data.Dispatch() == STATUS_PENDING && log.Dispatch() == STATUS_PENDING);
    assert(extension.Preparation.DirectMutations == 2);
    Request prior, flush, late, prepare;
    assert(prior.Write(0) == STATUS_SUCCESS);
    flush.stack.MajorFunction = IRP_MJ_FLUSH_BUFFERS;
    assert(Writes::AIMWrFltrFlushBuffers(&filter, &flush.irp) == STATUS_PENDING);
    // Force the pending, uncopied write path after an ordinary flush.
    extension.DiffDeviceSectorSize = 4096;
    assert(late.Write(1) == STATUS_PENDING);
    extension.DiffDeviceSectorSize = 512;
    // Exercise the existing trim dispatch's queueing branch.
    extension.TrimNotSupported = true;
    assert(Trim() == STATUS_SUCCESS);
    assert(prepare.Dispatch() == STATUS_PENDING);
    RejectMutations();
    Run(IRP_MJ_WRITE);
    Finish(0);
    Run(IRP_MJ_FLUSH_BUFFERS);
    Run(IRP_MJ_WRITE);
    assert(late.Done() && flush.Done() && data.Done() && !log.Done());
    Finish(1);
    Run(IRP_MJ_DEVICE_CONTROL);
    assert(!saves && !prepare.Done());
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(saves == 1 && prepare.Done() && prepare.message.Result == AIMWRFLTR_RESULT_PREPARED);
    assert(prepare.message.PreparationId && extension.Preparation.Owner == &owner);
    RejectMutations();
    CheckDrained();
}

static void CancelAndRetry()
{
    Start();
    Request data(IOCTL_AIMWRFLTR_WRITE_LOG_DATA), parked, queued, racing, active;
    assert(data.Dispatch() == STATUS_PENDING && parked.Dispatch() == STATUS_PENDING);
    parked.Cancel();
    Finish(1);
    assert(!extension.Preparation.Owner && IsListEmpty(&extension.ListHead));
    assert(queued.Dispatch() == STATUS_PENDING);
    queued.Cancel();
    assert(racing.Dispatch() == STATUS_PENDING);
    racing.Cancel(true);
    assert(!saves && active.Dispatch() == STATUS_PENDING);
    cancelDuringSave = &active.irp;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    cancelDuringSave = NULL;
    assert(active.irp.IoStatus.Status == STATUS_CANCELLED && !active.irp.IoStatus.Information);
    assert(!extension.Preparation.Owner && !extension.Preparation.PreparationId);
    Request failed, retry, diskFull;
    failSave = true;
    assert(diskFull.Dispatch() == STATUS_PENDING);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(diskFull.message.Result == AIMWRFLTR_RESULT_FAILED && diskFull.message.Status == STATUS_DISK_FULL);
    assert(!extension.Preparation.Owner && !extension.Preparation.PreparationId);
    assert(failed.Dispatch() == STATUS_PENDING);
    cancelDuringSave = &failed.irp;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    cancelDuringSave = NULL;
    assert(failed.irp.IoStatus.Status == STATUS_SUCCESS && failed.irp.IoStatus.Information == sizeof(failed.message));
    assert(failed.message.Result == AIMWRFLTR_RESULT_FAILED && failed.message.Status == STATUS_DISK_FULL);
    assert(failed.message.FailedOperation == AIMWRFLTR_STEP_FLUSH && !extension.Preparation.Owner);
    failSave = false;
    assert(Request().Write(1) == STATUS_SUCCESS && retry.Dispatch() == STATUS_PENDING);
    Run(IRP_MJ_WRITE);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(retry.message.Result == AIMWRFLTR_RESULT_PREPARED && saves == 4);
    CheckDrained();
}

static void Failures()
{
    Start();
    refuseLock = true;
    assert(Request().Dispatch() == STATUS_DELETE_PENDING);
    assert(Request().Write(0) == STATUS_DELETE_PENDING);
    Request blocked;
    assert(AIMWrFltrQueueMutation(&extension, CACHED_IRP::CreateEnqueuedIrp(&blocked.irp)) == STATUS_DELETE_PENDING);
    assert(!allocations && !(blocked.stack.Control & SL_PENDING_RETURNED));
    refuseLock = false;
    failAllocation = true;
    assert(Request().Dispatch() == STATUS_INSUFFICIENT_RESOURCES);
    assert(Request().Write(0) == STATUS_INSUFFICIENT_RESOURCES);
    assert(Request(IOCTL_AIMWRFLTR_WRITE_LOG_DATA).Dispatch() == STATUS_INSUFFICIENT_RESOURCES);
    failAllocation = false;
    assert(!extension.Preparation.Owner);
    Request removing;
    assert(removing.Dispatch() == STATUS_PENDING);
    extension.ShutdownThread = true;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(removing.irp.IoStatus.Status == STATUS_DEVICE_REMOVED && !saves && !extension.Preparation.Owner);
    CheckDrained();
}

static Request* waiting;

static void ReserveBeforePublish()
{
    beforeAcquire = NULL;
    assert(waiting->Dispatch() == STATUS_PENDING);
}

static void TrimRace()
{
    Start();
    extension.TrimNotSupported = true;
    Request prepare;
    waiting = &prepare;
    // The trim passed its initial check and copied the input. Reserve
    // the save just before the queue acquires the item's remove lock.
    beforeAcquire = ReserveBeforePublish;
    assert(Trim() == STATUS_DEVICE_BUSY);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(prepare.message.Result == AIMWRFLTR_RESULT_PREPARED);
    CheckDrained();
}

static void DuringDisposition()
{
    assert(waiting->Dispatch() == STATUS_PENDING);
    assert(IsListEmpty(&extension.ListHead));
    RejectMutations();
}

static void DispositionRace()
{
    Start();
    Request prepare;
    waiting = &prepare;
    onDisposition = DuringDisposition;
    assert(Request(IOCTL_AIMWRFLTR_DELETE_ON_CLOSE).Dispatch() == STATUS_SUCCESS);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(prepare.message.Result == AIMWRFLTR_RESULT_DISPOSABLE && !saves);
    assert(!extension.Preparation.Owner && extension.Statistics.IgnoreFlushBuffers);
    CheckDrained();
}

static NTSTATUS AbortSave(ULONGLONG id, PFILE_OBJECT open = &owner, bool cancel = false)
{
    Request abortSave;
    abortSave.stack.FileObject = open;
    abortSave.message.Operation = AIMWRFLTR_ABORT;
    abortSave.message.PreparationId = id;
    abortSave.irp.Cancel = cancel;
    NTSTATUS status = abortSave.Dispatch();
    if (NT_SUCCESS(status))
    {
        assert(abortSave.message.Result == AIMWRFLTR_RESULT_ABORTED);
        assert(abortSave.message.PreparationId == id && !extension.Preparation.Reserved());
    }
    else
    {
        assert(!abortSave.irp.IoStatus.Information);
    }
    return status;
}

// Model the missing adapter decision at its required serialization point.
// Nothing in the legacy miniport can currently make this call.
static bool Accept(PFILE_OBJECT open, ULONGLONG attachment, ULONGLONG id)
{
    Lock();
    PFILE_OBJECT release = AIMWrFltrAcceptPreparationLocked(&extension, open, attachment, id);
    UnlockQueue();
    if (release)
        ReleaseOwner(release);
    return release != NULL;
}

static ULONGLONG Prepare()
{
    Request save;
    assert(save.Dispatch() == STATUS_PENDING);
    Run(IRP_MJ_DEVICE_CONTROL, true);
    assert(save.message.Result == AIMWRFLTR_RESULT_PREPARED && references == 1);
    return save.message.PreparationId;
}

static void AbortAndHandoff()
{
    Start();
    extension.Preparation.AttachmentId = 0;
    Request query;
    query.message.Operation = AIMWRFLTR_QUERY;
    assert(query.Dispatch() == STATUS_SUCCESS && query.message.Result == AIMWRFLTR_RESULT_UNAVAILABLE);
    CleanupOpen(&owner);
    extension.Preparation.AttachmentId = 12;
    ULONGLONG first = Prepare();
    assert(AbortSave(first, &other) == STATUS_ACCESS_DENIED);
    assert(AbortSave(first, &owner, true) == STATUS_CANCELLED);
    CleanupOpen(&other);
    RejectMutations();
    assert(AbortSave(first) == STATUS_SUCCESS);
    assert(AbortSave(first) == STATUS_ACCESS_DENIED);
    assert(!references && Request().Write(1) == STATUS_SUCCESS);
    Run(IRP_MJ_WRITE);

    ULONGLONG next = Prepare();
    assert(next != first && AbortSave(first) == STATUS_INVALID_DEVICE_STATE);
    assert(!Accept(&other, 12, next) && !Accept(&owner, 13, next) && !Accept(&owner, 12, first));
    RejectMutations();
    assert(Accept(&owner, 12, next) && !references);
    assert(!Accept(&owner, 12, next));
    CleanupOpen(&owner);
    assert(AbortSave(next) == STATUS_ACCESS_DENIED);
    // PnP can be delayed indefinitely after the owner has gone away.
    Request busy;
    busy.message.Operation = AIMWRFLTR_QUERY;
    busy.message.AttachmentId = 0;
    assert(busy.Dispatch() == STATUS_SUCCESS && busy.message.Result == AIMWRFLTR_RESULT_BUSY);
    RejectMutations();
    AIMWrFltrBeginRemoval(&extension, false);
    assert(extension.Preparation.PreparationId == next && extension.ShutdownThread);
    assert(AIMWrFltrBeginDirectMutation(&extension) == STATUS_DEVICE_REMOVED);
    CheckDrained();
}

static void CloseDuringSave()
{
    CleanupOpen(&owner);
    assert(extension.Preparation.OwnerCleanup && !references);
    assert(Request().Write(0) == STATUS_DEVICE_BUSY);
}

static void OwnerExit()
{
    Start();
    Request data(IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA), parked, queued, active;
    assert(data.Dispatch() == STATUS_PENDING && parked.Dispatch() == STATUS_PENDING);
    CleanupOpen(&owner);
    assert(parked.Done() && parked.irp.IoStatus.Status == STATUS_CANCELLED);
    Finish(0);
    assert(queued.Dispatch() == STATUS_PENDING);
    CleanupOpen(&owner);
    assert(queued.Done() && queued.irp.IoStatus.Status == STATUS_CANCELLED);
    assert(!saves && IsListEmpty(&extension.ListHead));
    assert(active.Dispatch() == STATUS_PENDING);
    duringSave = CloseDuringSave;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    duringSave = NULL;
    assert(active.irp.IoStatus.Status == STATUS_CANCELLED && !extension.Preparation.Reserved());
    ULONGLONG id = Prepare();
    CleanupOpen(&owner);
    assert(!references && !Accept(&owner, 12, id));
    assert(Request().Write(1) == STATUS_SUCCESS);
    Run(IRP_MJ_WRITE);
    CheckDrained();
}

static void SurpriseDuringSave()
{
    AIMWrFltrBeginRemoval(&extension, true);
}

static void Removal()
{
    Start();
    Request direct(IOCTL_AIMWRFLTR_WRITE_LOG_DATA), parked;
    assert(direct.Dispatch() == STATUS_PENDING && parked.Dispatch() == STATUS_PENDING);
    AIMWrFltrBeginRemoval(&extension, true);
    Finish(1);
    assert(parked.Done() && parked.irp.IoStatus.Status == STATUS_DEVICE_REMOVED);
    CheckDrained();

    Start();
    Request queued;
    assert(queued.Dispatch() == STATUS_PENDING);
    AIMWrFltrBeginRemoval(&extension, false);
    assert(queued.Done() && queued.irp.IoStatus.Status == STATUS_DEVICE_REMOVED);
    CheckDrained();

    Start();
    Request racing;
    assert(racing.Dispatch() == STATUS_PENDING);
    racing.irp.Cancel = TRUE;
    PDRIVER_CANCEL cancel = IoSetCancelRoutine(&racing.irp, NULL);
    CleanupOpen(&owner);
    AIMWrFltrBeginRemoval(&extension, true);
    assert(cancel && !racing.Done());
    cancel(&filter, &racing.irp);
    assert(racing.Done() && racing.irp.IoStatus.Status == STATUS_CANCELLED);
    CheckDrained();

    Start();
    Request active;
    assert(active.Dispatch() == STATUS_PENDING);
    duringSave = SurpriseDuringSave;
    Run(IRP_MJ_DEVICE_CONTROL, true);
    duringSave = NULL;
    assert(active.irp.IoStatus.Status == STATUS_DEVICE_REMOVED && !active.irp.IoStatus.Information);
    CheckDrained();

    Start();
    ULONGLONG id = Prepare();
    AIMWrFltrBeginRemoval(&extension, true);
    assert(!references && !extension.Preparation.Reserved() && !Accept(&owner, 12, id));
    CleanupOpen(&owner);
    AIMWrFltrBeginRemoval(&extension, false);
    assert(extension.SurpriseRemoveDeviceSent);
    refuseLock = true;
    CleanupOpen(&owner);
    refuseLock = false;
    CheckDrained();

    Start();
    id = Prepare();
    assert(Accept(&owner, 12, id));
    AIMWrFltrBeginRemoval(&extension, true);
    CleanupOpen(&owner);
    AIMWrFltrBeginRemoval(&extension, false);
    assert(extension.SurpriseRemoveDeviceSent && extension.Preparation.PreparationId == id);
    CheckDrained();
}

#include "confirmedremove.inl"

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
#include "binding.inl"
#include "confirmedstop.inl"
#include "owner.inl"
#include "rundown.inl"
void RunMetadataTests();
#endif

int main()
{
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    BindingTests();
    StopTests();
    OwnerTests();
    RundownTests();
    RunMetadataTests();
#endif
    LegacyRemove(0x123456);
    LegacyRemove(IMSCSI_ALL_DEVICES);
    RemoveRequests();
    RemoveReplies();
    puts("PASS: legacy remove packets, confirmed removal access, ownership and reply validation");
    AbortAndHandoff();
    OwnerExit();
    Removal();
    Ordering();
    CancelAndRetry();
    Failures();
    TrimRace();
    DispositionRace();
    puts("PASS: admission, cancellation, retry, abort, owner cleanup, modeled acceptance, removal and remove locks");
}
