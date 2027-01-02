// Run the miniport's create path with a manually scheduled worker and a recording port.
#include <ntifs.h>
static PVOID AllocateMock(POOL_TYPE, SIZE_T, ULONG);
static void FreeMock(PVOID);
#define ExAllocatePoolWithTag AllocateMock
#define ExFreePoolWithTag(p, tag) FreeMock(p)
#include <phdskmnt.h>
#include <stdlib.h>

static void Check(bool ok, const char* expression, int line)
{
    if (!ok)
    {
        printf("create.cpp:%d failed: %s\n", line, expression);
        exit(1);
    }
}

#define CHECK(expr) Check(!!(expr), #expr, __LINE__)

static MPDriverInfo driver;
pMPDriverInfo pMPDrvInfoGlobal = &driver;
static HW_HBA_EXT adapter;
static HW_LU_EXTENSION lu;
static MP_WorkRtnParms work;
static SCSI_REQUEST_BLOCK createSrb;
alignas(SRB_IMSCSI_CREATE_DATA) static UCHAR createBuffer[sizeof(SRB_IMSCSI_CREATE_DATA)];
static auto& packet = *reinterpret_cast<PSRB_IMSCSI_CREATE_DATA>(createBuffer);
static auto& extend = *reinterpret_cast<PSRB_IMSCSI_EXTEND_DEVICE>(createBuffer);
// Completion poisons the device number at the same location in either request.
C_ASSERT(FIELD_OFFSET(SRB_IMSCSI_EXTEND_DEVICE, DeviceNumber) == FIELD_OFFSET(SRB_IMSCSI_CREATE_DATA, Fields.DeviceNumber));
static PETHREAD caller = (PETHREAD)&createSrb;
enum Fault { None, Duplicate, NoMemory, OpenFailed, StartFailed };
static Fault fault;
enum Interleave { Normal, StopDuringInit, StopOnNotice, ReuseAddress, Shutdown };
static Interleave scenario;
static HW_LU_EXTENSION sibling;
static bool removing, completed, withdrawn, stoppedAdapter;
static unsigned removals;
static bool allocated;
static HW_LU_EXTENSION existing;
static bool locked, inlineWorker, ready, queued, extending, serviced;
static unsigned waits, cleanups;
static int references;
static NTSTATUS expectedStatus;
static const UCHAR path = 2;

enum Step { Queue, Inserted, Initialized, Change, Complete };
static Step steps[10];
static unsigned stepCount;

static void Record(Step step)
{
    CHECK(stepCount < RTL_NUMBER_OF(steps));
    steps[stepCount++] = step;
}

// Probe the adapter independently while the user-mode create is still pending.
// The private list may contain the new address before a worker can service it.
static void Scan(ULONG expected)
{
    CHECK(!completed && !locked);
    alignas(SRB_IMSCSI_QUERY_ADAPTER) UCHAR bytes[sizeof(SRB_IMSCSI_QUERY_ADAPTER) + 2 * sizeof(DEVICE_NUMBER)] = {};
    auto list = reinterpret_cast<PSRB_IMSCSI_QUERY_ADAPTER>(bytes);
    KIRQL irql = DISPATCH_LEVEL;
    CHECK(ImScsiQueryAdapter(&adapter, list, sizeof(bytes), &irql) == STATUS_SUCCESS);
    CHECK(list->NumberOfDevices == expected);
    if (expected == 2)
        CHECK(list->DeviceList[0].PathId == path && list->DeviceList[1].PathId == sibling.DeviceNumber.PathId);
}

static void Stop()
{
    KIRQL irql = DISPATCH_LEVEL;
    removing = true;
    CHECK(ImScsiRemoveDevice(&adapter, &lu.DeviceNumber, &irql) == STATUS_SUCCESS);
    removing = false;
    CHECK(lu.StopThread.Header.SignalState && lu.RequestEvent.Header.SignalState);
    CHECK(!sibling.StopThread.Header.SignalState);
}

#ifdef USE_SCSIPORT
static bool draining;

static void Notify(SCSI_NOTIFICATION_TYPE type, PVOID hba)
{
    CHECK(completed && draining && type == NextRequest && hba == &adapter);
}
#endif

static void Notify(SCSI_NOTIFICATION_TYPE type, PVOID hba, ULONG bus)
{
    CHECK(!locked && hba == &adapter && type == BusChangeDetected);
    if (extending)
    {
        // The SRB may already be back with the port. Its path must not be reread.
        if (bus != path)
            printf("Extend BusChangeDetected path=%lu completed=%d\n", bus, completed);
        CHECK(!stoppedAdapter && bus == path);
        Record(Change);
        return;
    }
    CHECK(!completed && !stoppedAdapter && bus == path);
    if (removing)
    {
        ++removals;
        return;
    }
    if (!ready)
        printf("Premature BusChangeDetected path=%lu allocated=%d\n", bus, allocated);
#ifdef USE_SCSIPORT
    CHECK(draining);
#endif
    CHECK(ready);
    Scan(2);
    if (withdrawn)
    {
        // A path rescan observes the current occupant. It cannot bind the old LU.
        CHECK(adapter.LUList.Flink == &existing.List && !existing.StopThread.Header.SignalState);
    }
    else
    {
        CHECK(lu.WorkerThread && lu.ImageFile && lu.Initialized.Header.SignalState);
        CHECK(!!lu.WriteOverlay == !!IMSCSI_WRITE_OVERLAY(packet.Fields.Flags));
    }
    Record(Change);
    if (scenario == StopOnNotice)
        Stop();
}

static void Notify(SCSI_NOTIFICATION_TYPE type, PVOID hba, PSCSI_REQUEST_BLOCK srb)
{
    CHECK(!locked && hba == &adapter && type == RequestComplete && srb == &createSrb);
    CHECK(!completed && !stoppedAdapter);
    CHECK(srb->SrbStatus == SRB_STATUS_SUCCESS && packet.SrbIoControl.ReturnCode == (ULONG)expectedStatus);
    completed = true;
#ifdef USE_STORPORT
    // Allow adapter stop at the earliest boundary after the outstanding SRB drains.
    stoppedAdapter = scenario == Shutdown;
#endif
    Record(Complete);
    // Port owns the buffer from this point. Poison the path to catch a late notification.
    packet.Fields.DeviceNumber.PathId = 0xff;
    srb->DataBuffer = NULL;
}

pMP_WorkRtnParms ImScsiCreateWorkItem(pHW_HBA_EXT hba, pHW_LU_EXTENSION device, PSCSI_REQUEST_BLOCK srb)
{
    CHECK(device == (extending ? &lu : NULL) && !queued);
    work.pHBAExt = hba;
    work.pLUExt = device;
    work.pSrb = srb;
    return &work;
}

// Select the queue and event as the scheduler in phdskmnt.cpp does. Creates have
// no device yet and use the global worker. Other work uses the device's worker.
void ImScsiScheduleWorkItem(pMP_WorkRtnParms item, PKIRQL)
{
    pHW_LU_EXTENSION device = item->pLUExt;
    CHECK(item == &work && (extending || packet.SrbIoControl.ReturnCode == STATUS_PENDING));
    Record(Queue);
    queued = true;
    InsertTailList(device ? &device->RequestList : &driver.RequestList, &item->RequestListEntry);
    (device ? device->RequestEvent : driver.RequestEvent).Header.SignalState = 1;
    if (scenario == Shutdown)
        driver.StopWorker.Header.SignalState = 1;
    if (inlineWorker)
        ImScsiWorkerThread(device);
}

UCHAR ScsiGetLUExtension(pHW_HBA_EXT, pHW_LU_EXTENSION* device, UCHAR bus, UCHAR, UCHAR, PKIRQL)
{
    if (extending)
    {
        CHECK(bus == path);
        *device = &lu;
        return SRB_STATUS_SUCCESS;
    }
    // Force automatic selection onto a nonzero bus.
    if (bus < path)
    {
        *device = &existing;
        return SRB_STATUS_SUCCESS;
    }
    *device = NULL;
    return SRB_STATUS_NO_DEVICE;
}

NTSTATUS ImScsiInitializeLU(pHW_LU_EXTENSION device, PSRB_IMSCSI_CREATE_DATA data, PETHREAD thread)
{
    CHECK(!locked && thread == caller && references == 1 && data == &packet);
    CHECK(device == &lu && adapter.LUList.Flink == &lu.List && lu.DeviceNumber.PathId == path);
    Record(Inserted);
    CHECK(stepCount == 2);
    CHECK(!ready && !lu.Initialized.Header.SignalState);
    Scan(2);
    if (scenario == StopDuringInit)
        Stop();
    if (fault == OpenFailed)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    lu.ImageFile = &packet;
    if (IMSCSI_WRITE_OVERLAY(data->Fields.Flags))
        lu.WriteOverlay = &adapter;
    lu.Initialized.Header.SignalState = 1;
    // The real initializer sets Initialized before starting the disk worker.
    if (fault == StartFailed)
        return STATUS_INSUFFICIENT_RESOURCES;

    lu.WorkerThread = (PKTHREAD)&work;
    ready = true;
    Record(Initialized);
    if (scenario == ReuseAddress)
    {
        Stop();
        KIRQL irql = PASSIVE_LEVEL;
        ImScsiCleanupLU(&lu, &irql);
        existing.DeviceNumber = data->Fields.DeviceNumber;
        InsertHeadList(&adapter.LUList, &existing.List);
        withdrawn = true;
    }
    return STATUS_SUCCESS;
}

void ImScsiCleanupLU(pHW_LU_EXTENSION device, PKIRQL)
{
    CHECK(device == &lu && !locked);
    if (extending)
    {
        // The device's worker cleans up on exit, and the global worker then
        // frees the device. The submitting thread must not read it any more.
        CHECK(serviced && IsListEmpty(&device->RequestList));
        CHECK(device->StopThread.Header.SignalState && !driver.StopWorker.Header.SignalState);
        device->DeviceNumber.PathId = 0xff;
        ++cleanups;
        return;
    }
    CHECK(allocated);
    RemoveEntryList(&device->List);
    device->ImageFile = NULL;
    device->WriteOverlay = NULL;
    device->WorkerThread = NULL;
    allocated = false;
}

static PVOID AllocateMock(POOL_TYPE, SIZE_T bytes, ULONG)
{
    CHECK(bytes == sizeof(lu));
    CHECK(locked && !allocated);
    if (fault == NoMemory)
        return NULL;
    allocated = true;
    return &lu;
}

// The worker is done with its request. End the global worker at the next empty
// queue. A device's worker goes on to its idle wait instead.
static void Serviced()
{
    serviced = true;
    if (!extending)
        driver.StopWorker.Header.SignalState = 1;
}

static void FreeMock(PVOID p)
{
    CHECK(p == &work && queued);
    queued = false;
    Serviced();
}

static void AcquireMockLock(PKSPIN_LOCK spin)
{
    CHECK(!locked);
    if (spin == &adapter.LUListLock)
        CHECK(!stoppedAdapter);
    // Creates belong to the global queue and extends to the device's queue.
    if (spin == &driver.RequestListLock)
        CHECK(!extending);
    if (spin == &lu.RequestListLock)
        CHECK(extending);
    locked = true;
}

static void ReleaseMockLock()
{
    CHECK(locked);
    locked = false;
}

// Preserve runtime control flow in the included non-create paths under /W4 /WX.
static volatile NTSTATUS unexpectedStatus = STATUS_UNSUCCESSFUL;
static unsigned unexpectedCalls;

template<class... Args> static NTSTATUS Unexpected(Args&&...)
{
    ++unexpectedCalls;
    return unexpectedStatus;
}

// A caller below DISPATCH_LEVEL waits for the worker. Run a held work item here,
// so that it also completes the SRB before the caller resumes.
template<class... Args> static NTSTATUS Wait(PVOID object, Args&&...)
{
    if (!extending)
        return Unexpected();
    ++waits;
    if (queued)
        ImScsiWorkerThread(&lu);
    CHECK(static_cast<PKEVENT>(object)->Header.SignalState);
    return STATUS_SUCCESS;
}

// The worker found its queue empty. Only a device's worker gets this far here.
template<class... Args> static NTSTATUS Idle(ULONG count, PVOID* objects, Args&&...)
{
    CHECK(extending && !locked && count == 2);
    CHECK(objects[0] == &lu.RequestEvent && objects[1] == &driver.StopWorker);
    if (lu.RequestEvent.Header.SignalState)
    {
        // Still set from scheduling. The wait returns and resets it.
        lu.RequestEvent.Header.SignalState = 0;
        return STATUS_SUCCESS;
    }
    // A real worker would block here until the next request. Stop it the way a
    // device removal does, to return control to the test.
    CHECK(serviced);
    lu.StopThread.Header.SignalState = 1;
    return STATUS_SUCCESS;
}

// Each call runs one worker until it exits. No actual kernel threads or I/O.
#undef ImScsiAcquireLock
#undef ImScsiReleaseLock
#undef ObReferenceObject
#undef ObDereferenceObject
#undef PsGetCurrentThread
#undef KeInitializeSpinLock
#undef KeReadStateEvent
#define ImScsiAcquireLock(spin, handle, irql) ((void)(handle), (void)(irql), AcquireMockLock(spin))
#define ImScsiReleaseLock(handle, irql) ((void)(handle), (void)(irql), ReleaseMockLock())
#define PsGetCurrentThread() caller
static volatile KIRQL portIrql = DISPATCH_LEVEL;
#define KeGetCurrentIrql() portIrql
#define ObReferenceObject(p) (CHECK((p) == caller), ++references)
#define ObDereferenceObject(p) (CHECK((p) == caller), --references)
#define KeInitializeSpinLock(p) (*(p) = 0)
#define KeInitializeEvent(e, type, state) ((e)->Header.SignalState = (state))
#define KeReadStateEvent(e) ((e)->Header.SignalState)
#define KeSetEvent(e, inc, wait) ((e)->Header.SignalState = 1)
#define KeSetPriorityThread(t, priority) ((void)0)
#define PsTerminateSystemThread(status) CHECK(IsListEmpty(extending ? &lu.RequestList : &driver.RequestList))
#define KeWaitForMultipleObjects Idle
#define KeWaitForSingleObject Wait
#define DbgPrint(...) ((void)0)
#ifdef USE_STORPORT
#define StorPortNotification Notify
#else
// Either worker posts to the response queue. Drive its timer callback separately.
static NTSTATUS Post(PIRP, pMP_WorkRtnParms item, PKIRQL)
{
    CHECK(item == &work && queued && !locked);
    InsertTailList(&driver.ResponseList, &item->ResponseListEntry);
    Serviced();
    return STATUS_SUCCESS;
}
#define ImScsiGetControllerObject() ((void)0)
#define ImScsiBuildCompletionIrp() ((PIRP)NULL)
#define ImScsiCallForCompletion Post
#undef IoCallDriver
#define IoCallDriver Unexpected
#define ScsiPortNotification Notify
#endif
#define ImScsiFillMemoryDisk Unexpected
#define ImScsiReadDevice Unexpected
#define ImScsiWriteDevice Unexpected
#define ImScsiUnmapOrZeroProxy Unexpected
#define ScsiSetCheckCondition Unexpected
#define ZwFsControlFile Unexpected
#undef ZwWaitForSingleObject
#define ZwWaitForSingleObject Unexpected
#define ScsiGetUnmapDescriptorCount(srb, count) ((UCHAR)Unexpected(srb, count))
#define ZwAllocateVirtualMemory Unexpected
#define ZwFreeVirtualMemory Unexpected
#define ZwQueryInformationFile Unexpected
#define ZwSetInformationFile Unexpected
#undef StoragePortGetSystemAddress
#define StoragePortGetSystemAddress Unexpected

#include "../srbioctl.cpp"
#include "../workerthread.cpp"

#ifdef USE_SCSIPORT
#include "../scsiportcompletion.inl"
#endif

static void Run(bool immediate, bool overlay, Fault failure, NTSTATUS status, Interleave interleave = Normal)
{
    stepCount = 0;
    removals = 0;
    completed = withdrawn = stoppedAdapter = serviced = false;
    scenario = interleave;
    driver.StopWorker.Header.SignalState = driver.RequestEvent.Header.SignalState = 0;
    ready = false;
    expectedStatus = status;
    fault = failure;
    inlineWorker = immediate;
#ifdef USE_SCSIPORT
    InitializeListHead(&driver.ResponseList);
    adapter.WorkItems = 1;
#endif
    InitializeListHead(&driver.RequestList);
    InitializeListHead(&adapter.LUList);
    sibling.DeviceNumber.PathId = path + 1;
    InsertHeadList(&adapter.LUList, &sibling.List);
    work = {};
    createSrb = {};
    RtlZeroMemory(&packet, sizeof(packet));
    ImScsiInitializeSrbIoBlock(&packet.SrbIoControl, sizeof(packet), SMP_IMSCSI_CREATE_DEVICE, 30);
    driver.MPRegInfo.NumberOfBuses = path + 1;
    if (overlay && failure != Duplicate)
        packet.Fields.DeviceNumber.LongNumber = IMSCSI_AUTO_DEVICE_NUMBER;
    else
        packet.Fields.DeviceNumber.PathId = path;
    packet.Fields.Flags = overlay ? IMSCSI_OPTION_WRITE_OVERLAY : 0;
    if (failure == Duplicate)
    {
        // The port lookup has no slot, but the worker still finds an existing LU.
        existing.DeviceNumber = packet.Fields.DeviceNumber;
        InsertHeadList(&adapter.LUList, &existing.List);
    }
    createSrb.DataBuffer = &packet;
    createSrb.DataTransferLength = sizeof(packet);
    createSrb.Function = SRB_FUNCTION_IO_CONTROL;
    KIRQL irql = DISPATCH_LEVEL;
    ResultType result = ResultDone;
    ScsiIoControl(&adapter, &createSrb, &result, &irql);
    CHECK(result == ResultQueued);
    if (!immediate)
    {
        CHECK(stepCount == 1 && queued && !allocated);
        Scan(failure == Duplicate ? 2 : 1);
        ImScsiWorkerThread(NULL);
    }

#ifdef USE_SCSIPORT
    CHECK(queued && !IsListEmpty(&driver.ResponseList));
    draining = true;
    CHECK(ImScsiCompletePendingSrbs(&adapter, &irql) == 0);
    draining = false;
    CHECK(IsListEmpty(&driver.ResponseList));
    stoppedAdapter = scenario == Shutdown;
#endif
    CHECK(!unexpectedCalls && completed);
    CHECK(stoppedAdapter == (scenario == Shutdown));
    const bool removed = scenario == StopDuringInit || scenario == StopOnNotice || scenario == ReuseAddress;
    CHECK(removals == (removed ? 1u : 0u));
    CHECK(!locked && !queued && !references && IsListEmpty(&driver.RequestList));
    CHECK(driver.RequestEvent.Header.SignalState);
    CHECK(steps[0] == Queue);
    if (failure == Duplicate || failure == NoMemory)
    {
        CHECK(stepCount == 2 && steps[1] == Complete);
        if (failure == Duplicate)
        {
            CHECK(adapter.LUList.Flink == &existing.List && existing.List.Flink == &sibling.List);
            RemoveEntryList(&existing.List);
        }
    }
    else if (NT_SUCCESS(status))
    {
        CHECK(stepCount == 5 && steps[1] == Inserted && steps[2] == Initialized);
        CHECK(steps[3] == Change && steps[4] == Complete);
        if (withdrawn)
        {
            CHECK(!allocated && adapter.LUList.Flink == &existing.List && !existing.StopThread.Header.SignalState);
            RemoveEntryList(&existing.List);
        }
        else
        {
            CHECK(!!lu.StopThread.Header.SignalState == (scenario == StopDuringInit || scenario == StopOnNotice));
            ImScsiCleanupLU(&lu, &irql);
        }
    }
    else
        CHECK(stepCount == 3 && steps[1] == Inserted && steps[2] == Complete);
    CHECK(adapter.LUList.Flink == &sibling.List && adapter.LUList.Blink == &sibling.List);
    CHECK(!sibling.StopThread.Header.SignalState && sibling.DeviceNumber.PathId == path + 1);
    RemoveEntryList(&sibling.List);
    CHECK(IsListEmpty(&adapter.LUList) && !allocated && !lu.ImageFile && !lu.WriteOverlay && !lu.WorkerThread);
}

static void Extend(bool immediate, KIRQL callerIrql)
{
    const LONGLONG size = 1 << 20;
    stepCount = waits = cleanups = 0;
    completed = stoppedAdapter = serviced = false;
    scenario = Normal;
    expectedStatus = STATUS_SUCCESS;
    inlineWorker = immediate;
    extending = true;
    portIrql = callerIrql;
    driver.StopWorker.Header.SignalState = driver.RequestEvent.Header.SignalState = 0;
    InitializeListHead(&driver.RequestList);
#ifdef USE_SCSIPORT
    InitializeListHead(&driver.ResponseList);
    adapter.WorkItems = 1;
#endif
    work = {};
    createSrb = {};
    // An idle device, with its queue, lock and events as ImScsiCreateLU leaves them.
    RtlZeroMemory(&lu, sizeof(lu));
    KeInitializeEvent(&lu.StopThread, NotificationEvent, FALSE);
    KeInitializeSpinLock(&lu.RequestListLock);
    InitializeListHead(&lu.RequestList);
    KeInitializeEvent(&lu.RequestEvent, SynchronizationEvent, FALSE);
    lu.pHBAExt = &adapter;
    lu.DeviceNumber.PathId = path;
    // A proxy device accepts the new size without backing file I/O.
    lu.UseProxy = TRUE;
    lu.DiskSize.QuadPart = size;
    RtlZeroMemory(createBuffer, sizeof(createBuffer));
    ImScsiInitializeSrbIoBlock(&extend.SrbIoControl, sizeof(extend), SMP_IMSCSI_EXTEND_DEVICE, 30);
    extend.DeviceNumber.PathId = path;
    extend.ExtendSize.QuadPart = size;
    createSrb.DataBuffer = &extend;
    createSrb.DataTransferLength = sizeof(extend);
    createSrb.Function = SRB_FUNCTION_IO_CONTROL;
    KIRQL irql = callerIrql;
    ResultType result = ResultDone;
    ScsiIoControl(&adapter, &createSrb, &result, &irql);
    CHECK(result == ResultQueued);
    const bool waiting = callerIrql < DISPATCH_LEVEL;
    CHECK(waits == (waiting ? 1u : 0u));
    if (!immediate && !waiting)
    {
        CHECK(queued && !completed && !serviced);
        CHECK(lu.RequestList.Flink == &work.RequestListEntry && lu.RequestEvent.Header.SignalState);
        ImScsiWorkerThread(&lu);
    }
    bool late = immediate || waiting;
#ifdef USE_SCSIPORT
    draining = true;
    CHECK(ImScsiCompletePendingSrbs(&adapter, &irql) == 0);
    draining = false;
    // StartIo and the timer are serialized, so the SRB outlives the notification.
    late = false;
#endif
    CHECK(stepCount == 3 && steps[0] == Queue);
    CHECK(steps[1] == (late ? Complete : Change) && steps[2] == (late ? Change : Complete));
    CHECK(!unexpectedCalls && completed && !queued && !locked);
    // The device's worker did all of this. The global one was never involved.
    CHECK(cleanups == 1 && IsListEmpty(&lu.RequestList) && IsListEmpty(&driver.RequestList));
    CHECK(!driver.RequestEvent.Header.SignalState && !driver.StopWorker.Header.SignalState);
    CHECK(lu.DiskSize.QuadPart == 2 * size);
    extending = false;
    portIrql = DISPATCH_LEVEL;
}

#ifdef USE_SCSIPORT
static void OtherResponse(UCHAR function)
{
    // A non-create IOCTL or a data SRB must not generate a bus change.
    stepCount = 0;
    stoppedAdapter = completed = false;
    queued = true;
    expectedStatus = STATUS_SUCCESS;
    packet.SrbIoControl.ControlCode = SMP_IMSCSI_EXTEND_DEVICE;
    packet.SrbIoControl.ReturnCode = STATUS_SUCCESS;
    createSrb.Function = function;
    createSrb.DataBuffer = function == SRB_FUNCTION_IO_CONTROL ? &packet : NULL;
    createSrb.SrbStatus = SRB_STATUS_SUCCESS;
    work.pHBAExt = &adapter;
    work.pSrb = &createSrb;
    adapter.WorkItems = 1;
    InitializeListHead(&driver.ResponseList);
    Post(NULL, &work, NULL);
    KIRQL irql = DISPATCH_LEVEL;
    draining = true;
    CHECK(ImScsiCompletePendingSrbs(&adapter, &irql) == 0);
    draining = false;
    CHECK(stepCount == 1 && steps[0] == Complete && !queued && !locked);
}
#endif

int main()
{
    for (int i = 0; i < 4; ++i)
    {
        bool immediate = (i & 1) != 0;
        bool overlay = (i & 2) != 0;
        Run(immediate, overlay, None, STATUS_SUCCESS);
        Run(immediate, overlay, None, STATUS_SUCCESS, StopDuringInit);
        Run(immediate, overlay, None, STATUS_SUCCESS, StopOnNotice);
        Run(immediate, overlay, None, STATUS_SUCCESS, ReuseAddress);
        Run(immediate, overlay, None, STATUS_SUCCESS, Shutdown);
        Run(immediate, overlay, Duplicate, STATUS_OBJECT_NAME_COLLISION);
        Run(immediate, overlay, NoMemory, STATUS_INSUFFICIENT_RESOURCES);
        Run(immediate, overlay, OpenFailed, STATUS_OBJECT_NAME_NOT_FOUND);
        Run(immediate, overlay, StartFailed, STATUS_INSUFFICIENT_RESOURCES);
    }
    Extend(false, DISPATCH_LEVEL);
    Extend(true, DISPATCH_LEVEL);
#ifdef USE_SCSIPORT
    OtherResponse(SRB_FUNCTION_IO_CONTROL);
    OtherResponse(SRB_FUNCTION_EXECUTE_SCSI);
    puts("PASS SCSIport: 36 create cases, 2 extend cases and 2 other responses");
#else
    // Only Storport can submit below DISPATCH_LEVEL.
    Extend(false, PASSIVE_LEVEL);
    Extend(true, PASSIVE_LEVEL);
    puts("PASS Storport: 36 create cases and 4 extend cases");
#endif
    return 0;
}
