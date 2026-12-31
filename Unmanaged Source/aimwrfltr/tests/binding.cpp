// Link with admission.cpp and metadata.cpp to exercise both drivers.
#define USE_STORPORT 1
#include <phdskmnt.h>
#include <initguid.h>
#include <devpkey.h>
#include <assert.h>
#include "binding.h"

static MPDriverInfo driver;
pMPDriverInfo pMPDrvInfoGlobal = &driver;
static HW_HBA_EXT adapters[2];
static HW_LU_EXTENSION lun;
DEVICE_OBJECT controller;
DEVICE_OBJECT diskPdo;
static FILE_OBJECT wrong;
Fault fault;
ULONG fileRefs, eventRefs;
static bool portLocked, pinned;
static ULONG joins, parentRefs;
static POBJECT_TYPE eventType = (POBJECT_TYPE)&driver, diskType = (POBJECT_TYPE)&lun;

static NTSTATUS Reference(HANDLE h, ACCESS_MASK, POBJECT_TYPE type, KPROCESSOR_MODE mode,
    PVOID* object, POBJECT_HANDLE_INFORMATION)
{
    assert(!locked && !portLocked && mode == KernelMode);
    if (type == eventType)
    {
        if (fault == NoPortEventRef)
            return STATUS_INVALID_HANDLE;
        ++eventRefs;
        *object = h;
    }
    else
    {
        assert(type == diskType);
        if (fault == NoFile || fault == NoFileRef)
            return STATUS_INVALID_HANDLE;
        ++fileRefs;
        *object = fault == WrongFile ? &wrong : h;
    }
    return STATUS_SUCCESS;
}

static void Dereference(PVOID object)
{
    assert(!locked && !portLocked);
    if (object == &controller)
    {
        assert(parentRefs && !pinned);
        --parentRefs;
    }
    else if (object == &overlay || object == &wrong)
    {
        assert(fileRefs);
        --fileRefs;
    }
    else
    {
        assert(eventRefs);
        --eventRefs;
    }
}

static NTSTATUS Name(PDEVICE_OBJECT pdo, const DEVPROPKEY* key, ULONG, ULONG,
    ULONG size, PWCHAR result, PULONG bytes, PDEVPROPTYPE type)
{
    assert(!locked && !portLocked && !pinned);
    assert((pdo == &diskPdo && key == &DEVPKEY_Device_Parent) ||
        (pdo == &controller && key == &DEVPKEY_Device_InstanceId));
    if (fault == NoName || fault == NoParent)
        return STATUS_NOT_FOUND;
    assert(size >= 4);
    result[0] = fault == WrongParent && pdo == &diskPdo ? L'B' : L'A';
    *bytes = 4;
    *type = DEVPROP_TYPE_STRING;
    return STATUS_SUCCESS;
}

static ULONG Objects(PVOID, PVOID* fdo, PVOID* pdo, PVOID* lower)
{
    *fdo = *pdo = *lower = &controller;
    return fault == NoAdapter ? STOR_STATUS_NOT_IMPLEMENTED : STOR_STATUS_SUCCESS;
}

static ULONG Port(PVOID, PSTOR_ADDRESS address)
{
    ((PSTOR_ADDR_BTL8)address)->Port = 3;
    return fault == NoPort ? STOR_STATUS_INVALID_DEVICE_STATE : STOR_STATUS_SUCCESS;
}

static bool Pin(PEX_RUNDOWN_REF)
{
    assert(portLocked && !pinned);
    pinned = fault != NoRundown;
    return pinned;
}

static void Enter(PKSPIN_LOCK lock)
{
    assert(!portLocked && !locked);
    if (lock == &lun.pHBAExt->LUListLock && lun.Binding.LunId && fault == StopDuringLookup)
    {
        assert(pinned);
        lun.pHBAExt->BindingClosed = TRUE;
    }
    portLocked = true;
}

static MP_WorkRtnParms join;

#undef ImScsiAcquireLock
#undef ImScsiReleaseLock
#undef ObReferenceObjectByHandle
#undef ObDereferenceObject
#undef ObReferenceObject
#define ObReferenceObject(p) (assert((p) == &controller && pinned), ++parentRefs)
#undef ExAllocatePoolWithTag
#undef IoCompleteRequest
#undef PsGetCurrentProcess
#undef KeGetCurrentIrql
#define ImScsiAcquireLock(a,b,c) ((void)(b),(void)(c),Enter(a))
#define ImScsiReleaseLock(...) (assert(portLocked),portLocked = false)
#define ExAcquireRundownProtection Pin
#define ExReleaseRundownProtection(x) (assert(!portLocked && pinned),pinned = false)
#define ExAllocatePoolWithTag(...) (fault == NoMemory ? NULL : (++joins, &join))
#define IoFileObjectType (&diskType)
#define ExEventObjectType (&eventType)
#define ObReferenceObjectByHandle Reference
#define ObDereferenceObject Dereference
#define IoGetDevicePropertyData Name
#define StorPortGetSystemPortNumber Port
#define StorPortGetDeviceObjects Objects
#define KeReadStateEvent(e) ((e)->Header.SignalState)
#define KeSetEvent(e,p,w) ((e)->Header.SignalState = 1)
#define KeGetCurrentIrql() PASSIVE_LEVEL
#define PsGetCurrentProcess() ((PEPROCESS)&driver)
#define PsInitialSystemProcess ((PEPROCESS)&driver)
#define IoCompleteRequest(irp,p) (assert(!portLocked && !pinned && !(irp)->Cancel),(irp)->Cancel = TRUE)
#include "../../phdskmnt/overlaybinding.inl"
#include "../../phdskmnt/withdrawbinding.inl"

void MountLun(bool second)
{
    assert(!pinned && !portLocked && !joins && !fileRefs);
    driver = {};
    InitializeListHead(&driver.ListMPHBAObj);
    pHW_HBA_EXT adapter = &adapters[second];
    *adapter = {};
    InitializeListHead(&adapter->LUList);
    InsertTailList(&driver.ListMPHBAObj, &adapter->List);
    lun = {};
    lun.pHBAExt = adapter;
    lun.WriteOverlay = &overlay;
    lun.WorkerThread = fault == NoWorker ? NULL : (PKTHREAD)&lun;
    InsertTailList(&adapter->LUList, &lun.List);
    diskPdo.DeviceType = FILE_DEVICE_DISK;
    controller.DeviceType = FILE_DEVICE_CONTROLLER;
    ImScsiStageBinding(&lun);
    ImScsiPublishLun(&lun);
}

void OtherAdapter(bool add)
{
    if (add)
    {
        InsertTailList(&driver.ListMPHBAObj, &adapters[1].List);
    }
    else
    {
        RemoveEntryList(&adapters[1].List);
    }
}

void StopLun()
{
    lun.StopThread.Header.SignalState = 1;
}

void RetireLun()
{
    fault = None;
    PFILE_OBJECT file;
    PKEVENT revoked;
    pMP_WorkRtnParms cleanup = lun.Binding.Cleanup;
    Enter(&lun.pHBAExt->LUListLock);
    ImScsiWithdrawLunLocked(&lun, file, revoked);
    assert(!lun.Binding.Cleanup && !lun.Binding.File && !lun.Binding.Revoked &&
        !lun.Binding.LunId && !lun.Binding.AttachmentId);
    portLocked = false;
    if (file)
        Dereference(file);
    if (revoked)
        Dereference(revoked);
    if (cleanup)
    {
        assert(joins == 1 && cleanup == &join);
        --joins;
    }
}

void CheckPortDrained()
{
    assert(!portLocked && !pinned && !joins && !fileRefs && !eventRefs && !parentRefs);
}

NTSTATUS SendBinding(PDEVICE_OBJECT disk, IMSCSI_OVERLAY_BINDING* packet, PIO_STATUS_BLOCK result)
{
    assert(!locked && disk == &diskPdo);
    if (fault == OldPort)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (fault == WrongPort)
        ++packet->Port;
    if (fault == BadVersion)
        ++packet->Version;
    if (fault == MissingCapability)
        packet->Capabilities &= ~IMSCSI_BIND_REMOVAL;
    IRP irp = {};
    IO_STACK_LOCATION stack = {};
    irp.AssociatedIrp.SystemBuffer = packet;
    stack.Parameters.DeviceIoControl.InputBufferLength = sizeof(*packet);
    stack.Parameters.DeviceIoControl.OutputBufferLength = sizeof(*packet);
    irp.RequestorMode = UserMode;
    assert(ImScsiBindingControl(disk, &irp, &stack) == STATUS_ACCESS_DENIED && irp.Cancel);
    irp.Cancel = FALSE;
    irp.RequestorMode = KernelMode;
    NTSTATUS status = ImScsiBindingControl(disk, &irp, &stack);
    assert(irp.Cancel && irp.IoStatus.Status == status);
    *result = irp.IoStatus;
    if (fault == NoAck)
        packet->Acknowledged = 0;
    if (fault == ShortReply && NT_SUCCESS(status))
        --result->Information;
    return fault == LostReply ? STATUS_CANCELLED : status;
}

// Count actual stop and wake events, the port notification and completion.
// These pause points run in the fixture only and simulate the other CPU.
ULONG stopped, woken, notified, completed;
void (*pauseBefore)();
void (*pauseAfter)();
void (*beforeService)();
static PIRP servicing;
static IMSCSI_STOP_DECISION* activePacket;
static bool serviceCompleted;

static LONG Decide(volatile LONG* word, LONG value, LONG expected)
{
    assert(portLocked && pinned && servicing);
    if (word == &activePacket->Decision && pauseBefore)
        pauseBefore();
    LONG result = InterlockedCompareExchange(word, value, expected);
    if (word == &activePacket->Decision && pauseAfter)
        pauseAfter();
    return result;
}

static void Signal(PKEVENT event)
{
    assert(portLocked && pinned && activePacket->Decision == IMSCSI_DECISION_ACCEPTED);
    assert(event == &lun.StopThread || event == &lun.RequestEvent);
    if (event == &lun.StopThread)
    {
        assert(!woken && !stopped && !KeReadStateEvent(event));
        ++stopped;
    }
    else
    {
        assert(stopped == 1 && !woken);
        ++woken;
    }
    event->Header.SignalState = 1;
}

static void Notify(pHW_HBA_EXT hba, UCHAR path)
{
    assert(!portLocked && pinned && hba == lun.pHBAExt && path == lun.DeviceNumber.PathId);
    assert(stopped == 1 && woken == 1 && !notified);
    ++notified;
}

static void CompleteService(PVOID, PIRP irp)
{
    assert(!portLocked && !pinned && !locked && irp == servicing && !serviceCompleted);
    serviceCompleted = true;
    ++completed;
}

#undef KeSetEvent
#undef InterlockedCompareExchange
#undef StoragePortNotification
#define KeSetEvent(event,p,w) Signal(event)
#define InterlockedCompareExchange Decide
#define StoragePortNotification(type,hba,path) Notify(hba,path)
#define StorPortCompleteServiceIrp CompleteService
#include "../../phdskmnt/confirmedstop.inl"

NTSTATUS SendStop(PDEVICE_OBJECT target, PFILE_OBJECT open, UCHAR major, ULONG code,
    IMSCSI_STOP_DECISION* packet, ULONG input, ULONG output, PIO_STATUS_BLOCK result)
{
    assert(!locked && !portLocked && !servicing && target == &controller);
    assert(major == IRP_MJ_DEVICE_CONTROL && code == IOCTL_MINIPORT_PROCESS_SERVICE_IRP);
    if (fault == NoTransport)
        return STATUS_INSUFFICIENT_RESOURCES;

    pHW_HBA_EXT adapter = lun.pHBAExt;
    IRP irp = {};
    IO_STACK_LOCATION stack = {};
    stack.MajorFunction = major;
    stack.FileObject = open;
    stack.Parameters.DeviceIoControl.InputBufferLength = input;
    stack.Parameters.DeviceIoControl.OutputBufferLength = output;
    stack.Parameters.DeviceIoControl.IoControlCode = code;
    irp.Tail.Overlay.CurrentStackLocation = &stack;
    irp.RequestorMode = KernelMode;
    IMSCSI_STOP_DECISION copy = *packet;
    irp.AssociatedIrp.SystemBuffer = packet;
    if (fault == UserService)
        irp.RequestorMode = UserMode;
    if (fault == CopiedService)
        irp.AssociatedIrp.SystemBuffer = &copy;
    if (fault == ShortService)
        --stack.Parameters.DeviceIoControl.InputBufferLength;
    if (fault == WrongOpen)
        stack.FileObject = &wrong;
    if (fault == StaleAttachment)
        ++packet->AttachmentId;
    if (fault == WrongEvent)
        packet->Revoked = &driver.StopWorker;
    if (fault == CloseService)
        ImScsiCloseService(adapter);
    if (fault == WrongAdapter)
        adapter = &adapters[1];
    if (beforeService)
        beforeService();

    servicing = &irp;
    activePacket = packet;
    serviceCompleted = false;
    ImScsiProcessStop(adapter, &irp);
    assert(serviceCompleted);
    servicing = NULL;
    activePacket = NULL;
    *result = irp.IoStatus;
    if (fault == ShortReply)
        --result->Information;
    if (fault == NoAck)
        packet->Acknowledged = 0;
    if (fault == WrongReceipt)
        ++packet->PreparationId;
    return fault == LostReply ? STATUS_IO_DEVICE_ERROR : result->Status;
}
