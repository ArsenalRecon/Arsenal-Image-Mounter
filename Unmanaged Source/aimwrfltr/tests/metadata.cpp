// User-mode regression fixture for the driver's metadata path.
// Build from an x64 VS developer prompt with the WDK headers (see README).
#include "../aimwrfltr.h"
#ifdef NDEBUG
#error Metadata regression requires assertions enabled
#endif
#include <assert.h>
#include <malloc.h>

#include "../preparation.inl"

// Pin the legacy ABI independently of the new buffered exchange.
static_assert(IOCTL_AIMWRFLTR_GET_DEVICE_DATA == 0x88443404, "statistics");
static_assert(IOCTL_AIMWRFLTR_DELETE_ON_CLOSE == 0x8844F407, "delete");
static_assert(IOCTL_AIMWRFLTR_PREPARATION == 0x8844F418, "read/write, buffered");
static_assert(sizeof(AIMWRFLTR_DEVICE_STATISTICS) == 744, "statistics size");

static AIMWRFLTR_PREPARATION Request(ULONG op, ULONGLONG attachment = 0,
    ULONGLONG preparation = 0)
{
    AIMWRFLTR_PREPARATION request = {};
    request.Size = sizeof(request);
    request.Version = AIMWRFLTR_PREPARATION_VERSION;
    request.Operation = op;
    request.AttachmentId = attachment;
    request.PreparationId = preparation;
    return request;
}

// A transport success is not a persistence receipt. Model a strict caller
// independently of the filter, including a legacy stack rejecting QUERY.
enum Outcome { Unsupported, Error, Saved };

static Outcome Interpret(ULONG operation, NTSTATUS transport, ULONG bytes,
    const AIMWRFLTR_PREPARATION& reply, ULONGLONG attachment)
{
    if (operation == AIMWRFLTR_QUERY && bytes == 0 &&
        (transport == STATUS_INVALID_DEVICE_REQUEST || transport == STATUS_NOT_SUPPORTED))
        return Unsupported;

    if (transport == STATUS_SUCCESS && bytes == sizeof(reply) &&
        reply.Size == bytes && reply.Version == AIMWRFLTR_PREPARATION_VERSION &&
        operation == AIMWRFLTR_PREPARE && reply.Operation == operation &&
        reply.Result == AIMWRFLTR_RESULT_PREPARED && attachment &&
        reply.AttachmentId == attachment && reply.PreparationId &&
        !reply.FailedOperation && reply.Status == STATUS_SUCCESS)
        return Saved;

    return Error;
}

static void PreparationTests()
{
    FILE_OBJECT owner = {}, other = {};
    owner.ReadAccess = other.ReadAccess = TRUE;
    owner.WriteAccess = other.WriteAccess = TRUE;
    AIMWRFLTR_PREPARATION_STATE state = {};
    const ULONGLONG id = 0x100000001ULL;
    AIMWRFLTR_PREPARATION r = Request(AIMWRFLTR_QUERY);
    const ULONG size = sizeof(r);
    auto check = [&](PFILE_OBJECT fileObject, bool disposable = false, bool cancel = false)
    {
        return AIMWrFltrCheckPreparation(&r, size, size, fileObject, state, disposable, cancel);
    };

    for (ULONG n = size - 1; n <= size + 1; n += 2)
    {
        NTSTATUS failure = n < size ? STATUS_BUFFER_TOO_SMALL : STATUS_INVALID_PARAMETER;
        assert(AIMWrFltrCheckPreparation(&r, n, size, &owner, state, false, false) == failure);
        assert(AIMWrFltrCheckPreparation(&r, size, n, &owner, state, false, false) == failure);
        r.Size = n;
        assert(check(&owner) == STATUS_INVALID_PARAMETER);
    }
    r.Size = size;
    ++r.Version;
    assert(check(&owner) == STATUS_REVISION_MISMATCH);
    r = Request(99);
    assert(check(&owner) == STATUS_INVALID_PARAMETER);
    r = Request(AIMWRFLTR_QUERY, id);
    assert(check(&owner) == STATUS_INVALID_PARAMETER);
    r = Request(AIMWRFLTR_QUERY);
    assert(check(&owner) == STATUS_SUCCESS && r.Result == AIMWRFLTR_RESULT_UNAVAILABLE);
    assert(check(&owner) == STATUS_INVALID_PARAMETER); // reply reused as input
    state.AttachmentId = id;
    r = Request(AIMWRFLTR_QUERY);
    assert(check(&owner, true) == STATUS_SUCCESS && r.Result == AIMWRFLTR_RESULT_DISPOSABLE);
    r = Request(AIMWRFLTR_QUERY);
    assert(check(&owner) == STATUS_SUCCESS && r.Result == AIMWRFLTR_RESULT_READY);
    assert(r.AttachmentId == id && !state.Owner && !state.PreparationId);

    r = Request(AIMWRFLTR_PREPARE, id);
    owner.WriteAccess = FALSE;
    assert(check(&owner) == STATUS_ACCESS_DENIED);
    owner.WriteAccess = TRUE;
    assert(check(NULL) == STATUS_ACCESS_DENIED);
    assert(check(&owner, false, true) == STATUS_CANCELLED);
    assert(check(&owner) == STATUS_SUCCESS && !r.Result);
    assert(Interpret(r.Operation, STATUS_SUCCESS, size, r, id) == Error);
    assert(check(&owner, true) == STATUS_SUCCESS && r.Result == AIMWRFLTR_RESULT_DISPOSABLE);
    r = Request(AIMWRFLTR_PREPARE, 1);
    assert(check(&owner) == STATUS_INVALID_DEVICE_STATE);
    state.Owner = &owner;
    state.PreparationId = 78;
    r = Request(AIMWRFLTR_PREPARE, id);
    assert(check(&other) == STATUS_SUCCESS && r.Result == AIMWRFLTR_RESULT_BUSY);
    r = Request(AIMWRFLTR_ABORT, id, 78);
    assert(check(&other) == STATUS_ACCESS_DENIED);
    assert(check(&owner) == STATUS_SUCCESS && !r.Result);
    r.PreparationId = 77;
    assert(check(&owner) == STATUS_INVALID_DEVICE_STATE);
    assert(state.Owner == &owner && state.PreparationId == 78);

    r = Request(AIMWRFLTR_PREPARE, id);
    r.Result = AIMWRFLTR_RESULT_PREPARED;
    r.PreparationId = 78;
    assert(Interpret(AIMWRFLTR_QUERY, STATUS_INVALID_DEVICE_REQUEST, 0, r, id) == Unsupported);
    assert(Interpret(AIMWRFLTR_QUERY, STATUS_INVALID_PARAMETER, 0, r, id) == Error);
    assert(Interpret(r.Operation, STATUS_NOT_SUPPORTED, 0, r, id) == Error);
    assert(Interpret(r.Operation, STATUS_CANCELLED, size, r, id) == Error);
    assert(Interpret(r.Operation, STATUS_SUCCESS, size - 1, r, id) == Error);
    assert(Interpret(r.Operation, STATUS_SUCCESS, size, r, 1) == Error);
    assert(Interpret(r.Operation, STATUS_SUCCESS, size, r, id) == Saved);
    r.Status = STATUS_DISK_FULL;
    r.FailedOperation = AIMWRFLTR_STEP_WRITE_TABLE;
    assert(Interpret(r.Operation, STATUS_SUCCESS, size, r, id) == Error);
    r.Result = AIMWRFLTR_RESULT_FAILED;
    assert(Interpret(r.Operation, STATUS_SUCCESS, size, r, id) == Error);
}

static const ULONG block = 65536;
static const ULONG slot = 32;
static const ULONG payload = 515 * block;

namespace
{
enum Fault
{
    None, ShortHeader, ShortRead, FailedRead, FailedHeader, FailedTable,
    ShortTable, FailedTableRead, NoTableMemory, FailedFlush, FailedClose,
    MultipleFailures, FailedPayload, FailedFlushCompletion, DelayedFailure
};
}

static struct
{
    UCHAR bytes[payload + block];
    ULONG eof;
    ULONG headerWrites;
    ULONG tableWrites;
    ULONG closes;
    ULONG joins;
    ULONG workerCloses;
    ULONG releases;
    ULONG flushes;
    ULONG ordinaryFlushes;
    ULONG sector;
    Fault fault;
} file;

NTSTATUS AIMWrFltrSynchronousReadWrite(PDEVICE_OBJECT, PFILE_OBJECT,
    UCHAR operation, PVOID buffer, ULONG length, PLARGE_INTEGER offset,
    PETHREAD, PIO_STATUS_BLOCK result)
{
    result->Information = 0;
    if (operation == IRP_MJ_FLUSH_BUFFERS)
    {
        assert(!buffer && !length && !offset);
        ++file.ordinaryFlushes;
        return STATUS_SUCCESS;
    }
    assert(offset->QuadPart >= 0 && offset->QuadPart <= (LONGLONG)sizeof(file.bytes));
    ULONG pos = offset->LowPart;
    assert(length <= sizeof(file.bytes) - pos);
    if (pos == 0)
    {
        assert(((ULONG_PTR)buffer & (PAGE_SIZE - 1)) == 0);
        assert(length == file.sector);
        if (operation == IRP_MJ_READ && file.fault == FailedRead)
            return STATUS_IO_DEVICE_ERROR;
        if (operation == IRP_MJ_READ && file.fault == ShortRead)
            length = 512;
    }
    if (pos >= payload)
        assert(pos % file.sector == 0 && length % file.sector == 0);
    if (operation == IRP_MJ_READ)
    {
        if (pos == block && file.fault == FailedTableRead)
            return STATUS_IO_DEVICE_ERROR;
        if (pos >= file.eof)
            return STATUS_END_OF_FILE;

        length = min(length, file.eof - pos);
        memcpy(buffer, file.bytes + pos, length);
    }
    else
    {
        assert(operation == IRP_MJ_WRITE);
        if (pos == 0)
        {
            // The empty-file write succeeded even on the failing 4Kn host.
            if (++file.headerWrites > 1 && length % file.sector)
                return STATUS_NOT_IMPLEMENTED;

            if (file.fault == FailedHeader || file.fault == MultipleFailures)
                return STATUS_DISK_FULL;
            if (file.fault == ShortHeader)
                --length;
        }
        else if (pos == block)
        {
            assert(length == 2 * block);
            ++file.tableWrites;
            if (file.fault == FailedTable)
                return STATUS_DISK_FULL;
            if (file.fault == ShortTable)
                --length;
        }
        else if (file.fault == FailedPayload)
            return STATUS_DISK_FULL;
        memcpy(file.bytes + pos, buffer, length);
        file.eof = max(file.eof, pos + length);
    }
    result->Information = length;
    return STATUS_SUCCESS;
}

// Replace kernel services only. Compile the same header, initialization,
// save and teardown logic as the filter, including its on-disk structures.
static NTSTATUS Flush(HANDLE, PIO_STATUS_BLOCK io)
{
    io->Status = file.fault == FailedFlushCompletion ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
    ++file.flushes;
    return file.fault == FailedFlush || file.fault == MultipleFailures ?
        STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

static PDEVICE_EXTENSION worker;

static void Join(HANDLE handle)
{
    assert(worker && handle == worker && worker->StopWorker);
    assert(worker->WorkerBuffer && worker->AllocationTable);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    if (file.flushes)
    {
        // The preparation routine already saved this mapping.
        assert(file.flushes == 1 && file.tableWrites == 1 && worker->AllocationTable[slot] == 515);
        ++file.joins;
        return;
    }
#endif
    assert(file.headerWrites == 1 && file.tableWrites == 0);
    // Model the last queued allocation completing before the join returns.
    worker->AllocationTable[slot] = 515;
    worker->Statistics.DiffDeviceVbr.Fields.Head.LastAllocatedBlock = 515;
    ++file.joins;
}

static NTSTATUS Close(HANDLE handle)
{
    if (handle == worker)
    {
        assert(file.joins == 1);
        ++file.workerCloses;
        return STATUS_SUCCESS;
    }
    ++file.closes;
    return file.fault == FailedClose || file.fault == MultipleFailures ?
        STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}

#undef ObDereferenceObject
#define ObDereferenceObject(object) (++file.releases)
#define ZwClose Close
#define ZwFlushBuffersFile Flush
#define KeSetEvent(...) ((void)0)
#define ZwWaitForSingleObject(handle, ...) Join(handle)
static NTSTATUS QueryLength(HANDLE, PIO_STATUS_BLOCK io, PFILE_STANDARD_INFORMATION info,
    ULONG, FILE_INFORMATION_CLASS)
{
    info->EndOfFile.QuadPart = file.eof;
    io->Information = sizeof(*info);
    return STATUS_SUCCESS;
}
#define ZwQueryInformationFile QueryLength

static ULONG reportedLogical;
static ULONG physical;
static ULONG queries;
static ULONG allocations;
static bool failAllocation;

static NTSTATUS QuerySize(HANDLE, PIO_STATUS_BLOCK io,
    PFILE_FS_SECTOR_SIZE_INFORMATION info, ULONG, FS_INFORMATION_CLASS)
{
    ++queries;
    if (!reportedLogical && !physical)
        return STATUS_NOT_SUPPORTED;

    io->Information = sizeof(*info);
    info->LogicalBytesPerSector = reportedLogical;
    info->FileSystemEffectivePhysicalBytesPerSectorForAtomicity = physical;
    return STATUS_SUCCESS;
}

static PUCHAR Allocate(SIZE_T size)
{
    if (failAllocation || (file.fault == NoTableMemory && size > PAGE_SIZE))
        return NULL;

    ++allocations;
    return (PUCHAR)_aligned_malloc(size, PAGE_SIZE);
}

static void Release(PVOID buffer)
{
    assert(allocations > 0);
    --allocations;
    _aligned_free(buffer);
}

#undef ExAllocateNonPagedPool
#undef ExFreePool
#define ExAllocateNonPagedPool Allocate
#define ExFreePool Release
#define ZwQueryVolumeInformationFile QuerySize

#define AIMWrFltrSynchronousDeviceControl(...) STATUS_NOT_SUPPORTED
#define DbgPrint(...) ((void)0)
#define RtlCompareMemoryUlong(buffer, size, value) ZeroPrefix(buffer, size)

static size_t ZeroPrefix(const UCHAR* buffer, size_t size)
{
    size_t i = 0;
    while (i < size && !buffer[i])
        ++i;
    return i;
}

#include "../diffmetadata.inl"

#undef MmGetSystemAddressForMdlSafe
#define MmGetSystemAddressForMdlSafe(...) NULL
// Internal linkage lets /Zc:inline omit the kernel-only dispatch paths.
namespace
{
namespace Payload
{
#include "../write.cpp"
}
}

static DEVICE_OBJECT backing;
static FILE_OBJECT object;

static NTSTATUS Open(DEVICE_EXTENSION& device, FILE_OBJECT& fileObject = object)
{
    device = {};
    backing.SectorSize = (USHORT)file.sector;
    fileObject.Flags = FO_NO_INTERMEDIATE_BUFFERING;
    fileObject.DeviceObject = &backing;
    device.DiffDeviceObject = &backing;
    device.DiffFileObject = &fileObject;
    device.DiffDeviceHandle = &fileObject;
    device.Statistics.IsProtected = TRUE;
    NTSTATUS status = AIMWrFltrReadDiffDeviceVbr(&device);
    if (!NT_SUCCESS(status))
        return status;

    device.Statistics.DiffDeviceVbr.Fields.Head.Size.QuadPart = 64 << 20;
    return AIMWrFltrInitializeDiffDeviceUnsafe(&device);
}

static UCHAR ReadMarker(const DEVICE_EXTENSION& device)
{
    LONG mapped = device.AllocationTable[slot];
    return mapped ? file.bytes[mapped * block] : 51;
}

// Decode the snapshot independently of the driver's struct and reopen logic.
static ULONG Decode(ULONG offset)
{
    ULONG value;
    memcpy(&value, file.bytes + offset, sizeof(value));
    return value;
}

static void RoundTrip(ULONG sector, Fault fault, bool persisted)
{
    memset(&file, 0, sizeof(file));
    file.sector = sector;
    DEVICE_EXTENSION device;
    assert(Open(device) == STATUS_SUCCESS);
    assert(ReadMarker(device) == 51);
    assert(device.Statistics.DiffDeviceVbr.Fields.Head.LastAllocatedBlock == 514);

    // Exercise the real deferred write on a new block, then update one
    // 512-byte guest sector inside the existing backing sector.
    static __declspec(align(4096)) UCHAR scratch[block];
    static __declspec(align(16)) UCHAR storage[sizeof(CACHED_IRP) + block];
    PCACHED_IRP request = (PCACHED_IRP)storage;
    request->IoStack.Parameters.Write.ByteOffset.QuadPart = slot * block;
    request->IoStack.Parameters.Write.Length = block;
    memset(request->Buffer, 65, block);
    assert(Payload::AIMWrFltrDeferredWrite(&device, request, scratch) == STATUS_SUCCESS);
    assert(device.AllocationTable[slot] == 515);

    request->IoStack.Parameters.Write.ByteOffset.QuadPart += 512;
    request->IoStack.Parameters.Write.Length = 512;
    memset(request->Buffer, 92, 512);
    assert(Payload::AIMWrFltrDeferredWrite(&device, request, scratch) == STATUS_SUCCESS);
    assert(file.bytes[payload + 511] == 65 && file.bytes[payload + 1024] == 65);
    assert(file.bytes[payload + 512] == 92 && file.bytes[payload + 1023] == 92);
    assert(ReadMarker(device) == 65);

    file.fault = fault;
    AIMWrFltrCleanupDevice(&device);
    assert(file.headerWrites == 2);
    assert(file.tableWrites == (persisted ? 1UL : 0UL));
    assert(Decode(0x5C) == (persisted || fault == ShortHeader ? 515UL : 514UL));
    assert(Decode(0x10080) == (persisted ? 515UL : 0UL));
    assert(file.bytes[payload] == 65);

    file.fault = None;
    assert(Open(device) == STATUS_SUCCESS);
    assert(ReadMarker(device) == (persisted ? 65 : 51));
    AIMWrFltrCleanupDevice(&device);
}

static void Geometry(USHORT reported, ULONG queried, ULONG expected,
    ULONG type = FILE_DEVICE_DISK_FILE_SYSTEM, ULONG mask = 4095,
    ULONG flags = FO_NO_INTERMEDIATE_BUFFERING)
{
    DEVICE_EXTENSION device = {};
    device.DiffDeviceObject = &backing;
    device.DiffFileObject = &object;
    backing.SectorSize = reported;
    backing.AlignmentRequirement = mask;
    backing.DeviceType = type;
    object.Flags = flags;
    reportedLogical = queried;
    queries = 0;
    for (ULONG power = 9; power <= 12; power += 3)
    {
        device.SectorPower = power;
        NTSTATUS status = AIMWrFltrPrepareDiffIo(&device);
        if (!expected)
        {
            assert(status == (failAllocation ? STATUS_INSUFFICIENT_RESOURCES : STATUS_NOT_SUPPORTED));
            assert(!device.DiffHeaderBuffer);
            break;
        }
        assert(status == STATUS_SUCCESS && device.DiffDeviceSectorSize == expected);
        assert(((ULONG_PTR)device.DiffHeaderBuffer & mask) == 0);
        assert(device.SectorPower == power);
    }
    assert(queries <= 1);
    AIMWrFltrCleanupDevice(&device);
    assert(!allocations);
}

static void GeometryTests()
{
    Geometry(512, 0, 512);
    Geometry(4096, 0, 4096);
    Geometry(512, 4096, 4096);
    Geometry(4096, 512, 4096);
    Geometry(0, 0, 512, FILE_DEVICE_NULL);
    Geometry(1, 4096, 4096, FILE_DEVICE_NETWORK_FILE_SYSTEM);
    Geometry(0, 0, 512, FILE_DEVICE_DISK_FILE_SYSTEM, 0, 0);
    Geometry(0, 0, 4096, FILE_DEVICE_NETWORK_FILE_SYSTEM);
    Geometry(0, 0, 0);
    Geometry(513, 0, 0);
    Geometry(512, 768, 0);
    Geometry(512, 131072, 0);
    Geometry(512, 0, 0, FILE_DEVICE_DISK_FILE_SYSTEM, 4096);
    Geometry(512, 0, 0, FILE_DEVICE_DISK_FILE_SYSTEM, 123);
    physical = 4096;
    Geometry(0, 512, 512);
    Geometry(0, 0, 4096);
    physical = 0;
    failAllocation = true;
    Geometry(4096, 0, 0);
    failAllocation = false;
}

static void HeaderTests()
{
    DEVICE_EXTENSION device;
    // Prepare a legacy 512-byte header independently of the driver.
    const UCHAR magic[16] = { 0xF4, 0xEB, 0xFD, 0, 0, 0, 0,
        'A', 'I', 'M', 'W', 'r', 'F', 'l', 't', 'r' };
    memset(&file, 0, sizeof(file));
    file.sector = 4096;
    memcpy(file.bytes, magic, sizeof(magic));
    file.bytes[16] = 1;
    file.bytes[96] = 16;
    file.bytes[510] = 0x55;
    file.bytes[511] = 0xAA;

    file.eof = 511;
    assert(Open(device) == STATUS_DISK_CORRUPT_ERROR);
    AIMWrFltrCleanupDevice(&device);
    file.eof = 512;
    file.bytes[510] = 0;
    assert(Open(device) == STATUS_WRONG_VOLUME);
    AIMWrFltrCleanupDevice(&device);
    file.bytes[510] = 0x55;
    file.fault = FailedRead;
    assert(Open(device) == STATUS_IO_DEVICE_ERROR);
    AIMWrFltrCleanupDevice(&device);
    assert(file.headerWrites == 0);

    file.fault = None;
    for (ULONG i = 512; i < 4096; ++i)
        file.bytes[i] = (UCHAR)i;
    file.eof = 1025;
    assert(Open(device) == STATUS_SUCCESS);
    assert(file.eof == 4096);
    for (ULONG i = 512; i < 4096; ++i)
        assert(file.bytes[i] == (i < 1025 ? (UCHAR)i : 0));
    AIMWrFltrCleanupDevice(&device);

    file.fault = ShortRead;
    assert(Open(device) == STATUS_DATA_ERROR);
    AIMWrFltrCleanupDevice(&device);

    // Pre-populated table and payload, as with a prepared repair overlay.
    file.fault = None;
    file.bytes[0x5C] = 3;
    file.bytes[0x10080] = 3;
    file.bytes[0x10081] = 2;
    file.bytes[payload] = 71;
    file.eof = sizeof(file.bytes);
    for (ULONG i = 512; i < 4096; ++i)
        file.bytes[i] = (UCHAR)i;
    assert(Open(device) == STATUS_SUCCESS);
    assert(ReadMarker(device) == 71);
    for (ULONG i = 512; i < 4096; ++i)
    {
        assert(file.bytes[i] == (UCHAR)i);
        file.bytes[i] ^= 0x55;
    }
    AIMWrFltrCleanupDevice(&device);
    for (ULONG i = 512; i < 4096; ++i)
        assert(file.bytes[i] == ((UCHAR)i ^ 0x55));
    assert(!allocations);
}

static void Start(Fault fault)
{
    assert(!allocations);
    memset(&file, 0, sizeof(file));
    file.sector = 4096;
    file.fault = fault;
}

static void CheckCleanup(DEVICE_EXTENSION& device, NTSTATUS expected)
{
    assert(AIMWrFltrCleanupDevice(&device) == expected);
    assert(device.Statistics.LastErrorCode == expected);
    assert(!device.Statistics.Initialized && !device.AllocationTable);
    assert(!device.DiffHeaderBuffer && !device.DiffDeviceHandle && !device.DiffFileObject);
    assert(!allocations && file.closes == 1 && file.releases == 1 && file.flushes == 1);
    assert(AIMWrFltrCleanupDevice(&device) == expected);
    assert(!allocations && file.closes == 1 && file.releases == 1 && file.flushes == 1);
}

static void InitializationFailure(Fault fault, NTSTATUS expected)
{
    DEVICE_EXTENSION device;
    Start(fault);
    assert(Open(device) == expected);
    ULONG step = 0;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == expected);
    assert(step == AIMWRFLTR_STEP_INITIALIZE && !file.flushes);
    assert(!device.Statistics.Initialized && !device.AllocationTable);
    assert(device.Statistics.LastErrorCode == expected);
    file.fault = None;
    assert(AIMWrFltrInitializeDiffDeviceUnsafe(&device) == expected);
    CheckCleanup(device, expected);
    assert(!file.tableWrites);
}

static void TerminalFailure(Fault fault, NTSTATUS expected, ULONG tables)
{
    DEVICE_EXTENSION device;
    Start(None);
    assert(Open(device) == STATUS_SUCCESS);
    assert(AIMWrFltrInitializeDiffDeviceUnsafe(&device) == STATUS_SUCCESS);
    assert(file.headerWrites == 1);
    file.fault = fault;
    CheckCleanup(device, expected);
    assert(file.tableWrites == tables);
}

static NTSTATUS WriteMarker(DEVICE_EXTENSION& device, UCHAR marker, PIRP original = NULL)
{
    static __declspec(align(4096)) UCHAR scratch[block];
    static __declspec(align(16)) UCHAR storage[sizeof(CACHED_IRP) + block];
    PCACHED_IRP request = (PCACHED_IRP)storage;
    request->IoStack.Parameters.Write.ByteOffset.QuadPart = slot * block;
    request->IoStack.Parameters.Write.Length = block;
    request->Irp = original;
    if (original)
        original->AssociatedIrp.SystemBuffer = request->Buffer;
    memset(request->Buffer, marker, block);
    return Payload::AIMWrFltrDeferredWrite(&device, request, scratch);
}

static void OrdinaryFlush(DEVICE_EXTENSION& device)
{
    static __declspec(align(16)) UCHAR storage[sizeof(CACHED_IRP)];
    PCACHED_IRP request = (PCACHED_IRP)storage;
    request->IoStack.MajorFunction = IRP_MJ_FLUSH_BUFFERS;
    ULONG count = file.ordinaryFlushes;
    assert(Payload::AIMWrFltrDeferredFlushBuffers(&device, request) == STATUS_SUCCESS);
    assert(file.ordinaryFlushes == count + 1);
}

static void LiveSave(ULONG sector, Fault fault, NTSTATUS expected, ULONG step)
{
    Start(None);
    file.sector = sector;
    DEVICE_EXTENSION device;
    assert(Open(device) == STATUS_SUCCESS);
    ULONG failure = MAXULONG;
    assert(!device.DiffMetadataDirty);
    OrdinaryFlush(device);
    assert(AIMWrFltrSaveDiffDevice(&device, &failure) == STATUS_SUCCESS);
    assert(!failure && file.headerWrites == 1 && !file.tableWrites && file.flushes == 1);

    // Change the suffix after initialization. The 4Kn write must refresh it.
    if (sector == 4096)
        memset(file.bytes + 512, 0xD5, 4096 - 512);
    assert(WriteMarker(device, 65) == STATUS_SUCCESS);
    assert(device.DiffMetadataDirty);
    OrdinaryFlush(device);
    assert(file.headerWrites == 1 && !file.tableWrites && file.flushes == 1);
    assert(Decode(0x5C) == 514 && !Decode(0x10080) && file.bytes[payload] == 65);

    PUCHAR buffer = device.DiffHeaderBuffer;
    volatile LONG* table = device.AllocationTable;
    file.fault = fault;
    assert(AIMWrFltrSaveDiffDevice(&device, &failure) == expected);
    assert(failure == step && device.Statistics.LastErrorCode == expected);
    assert(device.DiffHeaderBuffer == buffer && device.AllocationTable == table);
    assert(device.Statistics.Initialized && device.DiffDeviceHandle && !file.closes);
    assert(device.AllocationTable[slot] == 515 && ReadMarker(device) == 65);
    bool wroteTable = step == AIMWRFLTR_STEP_WRITE_TABLE || step == AIMWRFLTR_STEP_FLUSH || !step;
    bool flushed = step == AIMWRFLTR_STEP_FLUSH || !step;
    assert(file.headerWrites == (step == AIMWRFLTR_STEP_READ_HEADER ? 1UL : 2UL));
    assert(file.tableWrites == (wroteTable ? 1UL : 0UL));
    assert(file.flushes == (flushed ? 2UL : 1UL));

    if (fault != None)
    {
        assert(device.DiffMetadataDirty);
        ULONG writes = file.headerWrites;
        file.fault = None;
        assert(AIMWrFltrSaveDiffDevice(&device, &failure) == STATUS_SUCCESS);
        assert(!failure && device.Statistics.LastErrorCode == STATUS_SUCCESS);
        assert(file.headerWrites == writes + 1);
        assert(file.tableWrites == (wroteTable ? 2UL : 1UL));
        assert(file.flushes == (flushed ? 3UL : 2UL));
    }
    assert(!device.DiffMetadataDirty);
    assert(Decode(0x5C) == 515 && Decode(0x10080) == 515);
    for (ULONG i = 512; i < sector; ++i)
        assert(file.bytes[i] == 0xD5);

    // Overwrite after a confirmed save. There is no metadata to write,
    // but even a previously successful flush cannot cover this payload.
    ULONG headers = file.headerWrites, tables = file.tableWrites, flushes = file.flushes;
    assert(WriteMarker(device, 73) == STATUS_SUCCESS);
    assert(!device.DiffMetadataDirty);
    file.fault = FailedFlush;
    assert(AIMWrFltrSaveDiffDevice(&device, &failure) == STATUS_IO_DEVICE_ERROR);
    assert(failure == AIMWRFLTR_STEP_FLUSH && file.flushes == flushes + 1);
    file.fault = None;
    assert(AIMWrFltrSaveDiffDevice(&device, &failure) == STATUS_SUCCESS);
    assert(!failure && !device.Statistics.LastErrorCode && file.flushes == flushes + 2);
    assert(file.headerWrites == headers && file.tableWrites == tables);
    assert(Decode(0x5C) == 515 && Decode(0x10080) == 515 && file.bytes[payload] == 73);

    // Reload before terminal cleanup has a chance to repair a missed save.
    DEVICE_EXTENSION reopened;
    assert(Open(reopened) == STATUS_SUCCESS && ReadMarker(reopened) == 73);
    assert(AIMWrFltrCleanupDevice(&reopened) == STATUS_SUCCESS);
    assert(AIMWrFltrCleanupDevice(&device) == STATUS_SUCCESS && !allocations);
}

// A failed allocation can advance the high-water mark without writing
// any payload. A fresh overlay must then persist its implicit zero table
// before reopen. This failure goes to the original IRP, unlike a lost
// delayed write that has already been acknowledged.
static void FailedFirstAllocation(ULONG sector)
{
    Start(None);
    file.sector = sector;
    DEVICE_EXTENSION device;
    ULONG step = 0;
    assert(Open(device) == STATUS_SUCCESS);
    file.fault = FailedPayload;
    DEVICE_OBJECT filter = {};
    filter.Flags = DO_BUFFERED_IO;
    device.DeviceObject = &filter;
    IRP original = {};
    assert(WriteMarker(device, 88, &original) == STATUS_DISK_FULL);
    assert(!device.AllocationTable[slot]);
    file.fault = None;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_SUCCESS && !step);
    assert(file.tableWrites == 1 && Decode(0x5C) == 515 && !Decode(0x10080));
    DEVICE_EXTENSION reopened;
    assert(Open(reopened) == STATUS_SUCCESS && ReadMarker(reopened) == 51);
    assert(AIMWrFltrCleanupDevice(&reopened) == STATUS_SUCCESS);
    assert(AIMWrFltrCleanupDevice(&device) == STATUS_SUCCESS && !allocations);
}

static void SavePrerequisites()
{
    Start(None);
    DEVICE_EXTENSION device = {};
    ULONG step = 0;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_DEVICE_NOT_READY);
    device.Statistics.LastErrorCode = STATUS_NO_SUCH_DEVICE;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_NO_SUCH_DEVICE);
    assert(step == AIMWRFLTR_STEP_INITIALIZE);

    assert(Open(device) == STATUS_SUCCESS);
    device.Statistics.IgnoreFlushBuffers = TRUE;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_INVALID_DEVICE_STATE);
    device.Statistics.IgnoreFlushBuffers = FALSE;
    object.Flags |= FO_DELETE_ON_CLOSE;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_INVALID_DEVICE_STATE);
    object.Flags &= ~FO_DELETE_ON_CLOSE;
    assert(file.headerWrites == 1 && !file.tableWrites && !file.flushes);
    CheckCleanup(device, STATUS_SUCCESS);
}

static void LiveSaveTests()
{
    SavePrerequisites();
    for (ULONG sector = 512; sector <= 4096; sector *= 8)
    {
        FailedFirstAllocation(sector);
        LiveSave(sector, None, STATUS_SUCCESS, AIMWRFLTR_STEP_NONE);
        LiveSave(sector, FailedHeader, STATUS_DISK_FULL, AIMWRFLTR_STEP_WRITE_HEADER);
        LiveSave(sector, ShortHeader, STATUS_DEVICE_DATA_ERROR, AIMWRFLTR_STEP_WRITE_HEADER);
        LiveSave(sector, FailedTable, STATUS_DISK_FULL, AIMWRFLTR_STEP_WRITE_TABLE);
        LiveSave(sector, ShortTable, STATUS_DEVICE_DATA_ERROR, AIMWRFLTR_STEP_WRITE_TABLE);
        LiveSave(sector, FailedFlush, STATUS_IO_DEVICE_ERROR, AIMWRFLTR_STEP_FLUSH);
        LiveSave(sector, FailedFlushCompletion, STATUS_IO_DEVICE_ERROR, AIMWRFLTR_STEP_FLUSH);

        Start(None);
        file.sector = sector;
        DEVICE_EXTENSION device;
        ULONG step = 0;
        assert(Open(device) == STATUS_SUCCESS);
        assert(WriteMarker(device, 65) == STATUS_SUCCESS);
        file.fault = FailedPayload;
        NTSTATUS status = WriteMarker(device, 88);
        assert(status == STATUS_DISK_FULL);
        AIMWrFltrRecordDelayedWriteFailure(&device, status);
        AIMWrFltrRecordDelayedWriteFailure(&device, STATUS_IO_DEVICE_ERROR);
        file.fault = None;
        OrdinaryFlush(device);
        assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_DISK_FULL);
        assert(step == AIMWRFLTR_STEP_DELAYED_WRITE && device.Statistics.DelayWriteFailed);
        assert(ReadMarker(device) == 65 && device.DiffMetadataDirty);
        assert(file.headerWrites == 1 && !file.tableWrites && !file.flushes);
        CheckCleanup(device, STATUS_DISK_FULL);
    }
    LiveSave(4096, ShortRead, STATUS_DISK_CORRUPT_ERROR, AIMWRFLTR_STEP_READ_HEADER);
    LiveSave(4096, FailedRead, STATUS_IO_DEVICE_ERROR, AIMWRFLTR_STEP_READ_HEADER);
}

static void DrainTests()
{
    DEVICE_EXTENSION device;
    Start(None);
    assert(Open(device) == STATUS_SUCCESS);
    worker = &device;
    device.WorkerThread = worker;
    device.WorkerBuffer = Allocate(block);
    CheckCleanup(device, STATUS_SUCCESS);
    assert(file.joins == 1 && file.workerCloses == 1 && !device.WorkerBuffer);
    assert(Decode(0x10080) == 515 && Decode(0x5C) == 515);
    worker = NULL;

    // A truncated backing file must not turn a referenced table into zeros.
    file.eof = block + 1;
    assert(Open(device) == STATUS_DATA_ERROR);
    assert(!device.AllocationTable && !device.Statistics.Initialized);
    AIMWrFltrCleanupDevice(&device);
    assert(!allocations && file.tableWrites == 1);

    Start(None);
    assert(Open(device) == STATUS_SUCCESS);
    device.Statistics.DelayWriteFailed = TRUE;
    device.Statistics.LastErrorCode = STATUS_DATA_ERROR;
    file.fault = MultipleFailures;
    CheckCleanup(device, STATUS_DATA_ERROR);
}

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
extern FILE_OBJECT overlay;
DEVICE_EXTENSION& HandoffDevice();
void RunHandoff(bool surprise, bool accepted, bool loseReply);
#endif

static void ConfirmedCleanup(ULONG sector, Fault fault, NTSTATUS expected,
    bool surprise = false, bool dirty = false, bool accepted = true, bool loseReply = false)
{
    Start(None);
    file.sector = sector;
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    DEVICE_EXTENSION& device = HandoffDevice();
    assert(Open(device, overlay) == STATUS_SUCCESS);
    assert(WriteMarker(device, 65) == STATUS_SUCCESS);
    worker = &device;
    device.WorkerThread = worker;
    device.WorkerBuffer = Allocate(block);
    RunHandoff(surprise, accepted, loseReply);
#else
    assert(!loseReply);
    DEVICE_EXTENSION device;
    assert(Open(device) == STATUS_SUCCESS);
    assert(WriteMarker(device, 65) == STATUS_SUCCESS);
    ULONG step = MAXULONG;
    assert(AIMWrFltrSaveDiffDevice(&device, &step) == STATUS_SUCCESS && !step);
    // Standalone metadata tests model the result of the handoff.
    device.ShutdownThread = true;
    device.SurpriseRemoveDeviceSent = surprise;
    device.Preparation.AttachmentId = 12;
    device.Preparation.PreparationId = accepted ? 1 : 0;
#endif
    assert(file.flushes == 1 && file.headerWrites == 2 && file.tableWrites == 1);
    assert(!device.DiffMetadataDirty);
    device.DiffMetadataDirty = dirty;
    if (fault == DelayedFailure)
    {
        device.Statistics.DelayWriteFailed = TRUE;
        device.Statistics.LastErrorCode = STATUS_DATA_ERROR;
    }
    file.fault = fault;
    assert(AIMWrFltrCleanupDevice(&device) == expected);
    assert(device.Statistics.LastErrorCode == expected && !device.Preparation.Reserved());
    assert(!device.Statistics.Initialized && !device.AllocationTable && !device.DiffHeaderBuffer);
    assert(AIMWrFltrCleanupDevice(&device) == expected);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    assert(file.joins == 1 && file.workerCloses == 1);
    worker = NULL;
#endif
    ULONG fallback = surprise || dirty || !accepted || fault == DelayedFailure ? 1UL : 0UL;
    assert(file.headerWrites == 2 + fallback && file.tableWrites == 1 + fallback);
    assert(!allocations && file.closes == 1 && file.releases == 1 && file.flushes == 2);
    assert(Decode(0x10080) == 515 && Decode(0x5C) == 515 && file.bytes[payload] == 65);
}

static void HandoffTests()
{
    for (ULONG sector = 512; sector <= 4096; sector *= 8)
    {
        ConfirmedCleanup(sector, None, STATUS_SUCCESS);
        ConfirmedCleanup(sector, FailedFlush, STATUS_IO_DEVICE_ERROR);
        ConfirmedCleanup(sector, FailedFlushCompletion, STATUS_IO_DEVICE_ERROR);
        ConfirmedCleanup(sector, FailedClose, STATUS_UNSUCCESSFUL);
        ConfirmedCleanup(sector, DelayedFailure, STATUS_DATA_ERROR);
        ConfirmedCleanup(sector, MultipleFailures, STATUS_IO_DEVICE_ERROR);
        ConfirmedCleanup(sector, None, STATUS_SUCCESS, true);
        ConfirmedCleanup(sector, None, STATUS_SUCCESS, false, true);
        ConfirmedCleanup(sector, None, STATUS_SUCCESS, false, false, false);
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
        ConfirmedCleanup(sector, None, STATUS_SUCCESS, false, false, true, true);
        ConfirmedCleanup(sector, None, STATUS_SUCCESS, false, false, false, true);
#endif
    }
}

static void FailureTests()
{
    InitializationFailure(FailedHeader, STATUS_DISK_FULL);
    InitializationFailure(ShortHeader, STATUS_DEVICE_DATA_ERROR);
    InitializationFailure(FailedTableRead, STATUS_IO_DEVICE_ERROR);
    InitializationFailure(NoTableMemory, STATUS_INSUFFICIENT_RESOURCES);
    TerminalFailure(FailedHeader, STATUS_DISK_FULL, 0);
    TerminalFailure(ShortHeader, STATUS_DEVICE_DATA_ERROR, 0);
    TerminalFailure(ShortRead, STATUS_DISK_CORRUPT_ERROR, 0);
    TerminalFailure(FailedRead, STATUS_IO_DEVICE_ERROR, 0);
    TerminalFailure(FailedTable, STATUS_DISK_FULL, 1);
    TerminalFailure(ShortTable, STATUS_DEVICE_DATA_ERROR, 1);
    TerminalFailure(FailedFlush, STATUS_IO_DEVICE_ERROR, 1);
    TerminalFailure(FailedFlushCompletion, STATUS_IO_DEVICE_ERROR, 1);
    TerminalFailure(FailedClose, STATUS_UNSUCCESSFUL, 1);
    TerminalFailure(MultipleFailures, STATUS_DISK_FULL, 0);
    LiveSaveTests();
}

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
void RunMetadataTests()
#else
int main()
#endif
{
    PreparationTests();
    GeometryTests();
    FailureTests();
    DrainTests();
    HandoffTests();
    HeaderTests();
    RoundTrip(512, None, true);
    RoundTrip(4096, None, true);
    RoundTrip(512, ShortHeader, false);
    puts("PASS: geometry, handoff and teardown, 512/4Kn persistence, preparation contract, live saves, faults and retry");
}
