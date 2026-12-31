// User-mode regression fixture for the driver's metadata path.
// Build from an x64 VS developer prompt with the WDK headers (see README).
#include "../aimwrfltr.h"
#ifdef NDEBUG
#error Metadata regression requires assertions enabled
#endif
#include <assert.h>
#include <malloc.h>

static const ULONG block = 65536;
static const ULONG slot = 32;
static const ULONG payload = 515 * block;

enum Fault
{
    None, ShortHeader, ShortRead, FailedRead, FailedHeader, FailedTable,
    ShortTable, FailedTableRead, NoTableMemory, FailedFlush, FailedClose,
    MultipleFailures
};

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
    ULONG sector;
    Fault fault;
} file;

NTSTATUS AIMWrFltrSynchronousReadWrite(PDEVICE_OBJECT, PFILE_OBJECT,
    UCHAR operation, PVOID buffer, ULONG length, PLARGE_INTEGER offset,
    PETHREAD, PIO_STATUS_BLOCK result)
{
    result->Information = 0;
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
            ++file.tableWrites;
            if (file.fault == FailedTable)
                return STATUS_DISK_FULL;
            if (file.fault == ShortTable)
                --length;
        }
        memcpy(file.bytes + pos, buffer, length);
        file.eof = max(file.eof, pos + length);
    }
    result->Information = length;
    return STATUS_SUCCESS;
}

// Replace kernel services only. Compile the same header, initialization,
// save and teardown logic as the filter, including its on-disk structures.
static NTSTATUS Flush(HANDLE, PIO_STATUS_BLOCK)
{
    ++file.flushes;
    return file.fault == FailedFlush || file.fault == MultipleFailures ?
        STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

static PDEVICE_EXTENSION worker;

static void Join(HANDLE handle)
{
    assert(worker && handle == worker && worker->StopWorker);
    assert(worker->WorkerBuffer && worker->AllocationTable);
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

static NTSTATUS Open(DEVICE_EXTENSION& device)
{
    device = {};
    backing.SectorSize = (USHORT)file.sector;
    object.Flags = FO_NO_INTERMEDIATE_BUFFERING;
    device.DiffDeviceObject = &backing;
    device.DiffFileObject = &object;
    device.DiffDeviceHandle = &object;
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

static void SaveRetry()
{
    DEVICE_EXTENSION device;
    Start(None);
    assert(Open(device) == STATUS_SUCCESS);
    device.AllocationTable[slot] = 515;
    device.Statistics.DiffDeviceVbr.Fields.Head.LastAllocatedBlock = 515;
    file.fault = FailedTable;
    assert(AIMWrFltSaveDiffHeader(&device) == STATUS_DISK_FULL);
    assert(device.Statistics.LastErrorCode == STATUS_DISK_FULL);
    assert(device.AllocationTable[slot] == 515 && !Decode(0x10080));
    file.fault = None;
    assert(AIMWrFltSaveDiffHeader(&device) == STATUS_SUCCESS);
    assert(Decode(0x10080) == 515 && Decode(0x5C) == 515);
    CheckCleanup(device, STATUS_SUCCESS);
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
    TerminalFailure(FailedClose, STATUS_UNSUCCESSFUL, 1);
    TerminalFailure(MultipleFailures, STATUS_DISK_FULL, 0);
    SaveRetry();
}

int main()
{
    GeometryTests();
    FailureTests();
    DrainTests();
    HeaderTests();
    RoundTrip(512, None, true);
    RoundTrip(4096, None, true);
    RoundTrip(512, ShortHeader, false);
    puts("PASS: geometry and teardown, 512/4Kn persistence, header preservation, metadata faults and retry");
}
