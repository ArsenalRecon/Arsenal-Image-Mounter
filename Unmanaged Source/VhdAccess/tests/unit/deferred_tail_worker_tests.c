/* The production worker, WRITE/ZERO, pending queue, cleanup and completion execute
 * with a controlled NT clock/CSQ. The same ordinary-writer, P8 and NTFS model
 * used by kernel_tail_tests handles every retirement and shrink. This is not a
 * Windows scheduler/filesystem runtime test. */
#define KERNEL_TAIL_TEST_MAIN prior_kernel_tail_main
#include "kernel_tail_tests.c"
#include "readonly_image.h"

typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef int32_t LONG;
typedef unsigned KIRQL;
typedef struct { unsigned references; BOOLEAN waiting; } EX_RUNDOWN_REF;
typedef unsigned IO_CSQ;
typedef unsigned KSPIN_LOCK;
typedef unsigned KEVENT;
typedef struct list_entry { struct list_entry *Flink, *Blink; } LIST_ENTRY;
typedef struct { LARGE_INTEGER CurrentByteOffset; ULONG Flags; } request_file_object;
typedef struct { void *buffer; ULONG length; } request_mdl;
typedef struct stack_location {
    unsigned MajorFunction;
    request_file_object *FileObject;
    struct {
        struct { ULONG InputBufferLength, OutputBufferLength; } FileSystemControl;
        struct { ULONG OutputBufferLength; } DeviceIoControl;
        struct { ULONG FileInformationClass, Length; } SetFile;
        struct { LARGE_INTEGER ByteOffset; ULONG Length; } Read, Write;
    } Parameters;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;
typedef struct request {
    struct { struct { void *DriverContext[4]; } Overlay; } Tail;
    struct { void *SystemBuffer; } AssociatedIrp;
    struct { NTSTATUS Status; ULONG_PTR Information; } IoStatus;
    IO_STACK_LOCATION stack;
    request_mdl mdl, *MdlAddress;
    struct { LONGLONG start, end; } zero_range;
    unsigned completed;
    BOOLEAN Cancel;
} request, *PIRP;
typedef struct { LARGE_INTEGER CurrentByteOffset; } FILE_POSITION_INFORMATION;
#define STATUS_CANCELLED ((NTSTATUS)UINT32_C(0xc0000120))
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)UINT32_C(0xc0000206))
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)UINT32_C(0xc0000004))
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)UINT32_C(0xc0000010))
#define STATUS_INVALID_USER_BUFFER ((NTSTATUS)UINT32_C(0xc00000e8))
#define FILE_USE_FILE_POINTER_POSITION ((ULONG)UINT32_C(0xfffffffe))
#define FO_SYNCHRONOUS_IO 2u
#define NormalPagePriority 16u
#define MdlMappingNoExecute 0x40000000u
#define MdlMappingNoWrite 0x80000000u
#define IRP_MJ_READ 3u
#define IRP_MJ_WRITE 4u
#define IRP_MJ_QUERY_INFORMATION 5u
#define IRP_MJ_SET_INFORMATION 6u
#define IRP_MJ_FLUSH_BUFFERS 9u
#define IRP_MJ_FILE_SYSTEM_CONTROL 13u
#define IRP_MJ_DEVICE_CONTROL 14u
#define FilePositionInformation 14u
#define IO_NO_INCREMENT 0
#define Executive 0
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define DPFLTR_IHVDRIVER_ID 0u
#define DPFLTR_ERROR_LEVEL 0u
#define DPFLTR_INFO_LEVEL 3u
#define CONTAINING_RECORD(p, type, member) ((type *)((unsigned char *)(p) - offsetof(type, member)))
#include "awealloc_kernel.h"

#define DEFERRED_TEST_TYPES
#include "deferred_tail_body.inc"
#undef DEFERRED_TEST_TYPES

static vhd_device model_device;
static vhd_open writer;
static request_file_object request_file;
static request irps[4];
static size_t submitted, cursor;
static unsigned wait_count, timed_wait_count, foreground_reads, terminated, reports, completed_requests;
static unsigned allocations_in_report, last_outcome, last_retry;
static size_t completed_before_shrink, reads_before_shrink;
static ULONGLONG clock_now, first_deadline;
static vhd_open *active_cleanup;
static unsigned char *prefix_at_zero;
static size_t prefix_length;
static void (*during_complete)(PIRP);
static void (*during_read)(void);

static LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static LONG InterlockedExchange(volatile LONG *p, LONG value)
{ LONG previous = *p; *p = value; return previous; }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG new_value, LONG old_value)
{ LONG previous = *p; if (previous == old_value) *p = new_value; return previous; }
static BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{ if (r->waiting) return FALSE; ++r->references; return TRUE; }
static void ExReleaseRundownProtection(EX_RUNDOWN_REF *r)
{ CHECK(!model_device.lock && r->references != 0); --r->references; }
static void ExRundownCompleted(EX_RUNDOWN_REF *r) { CHECK(r->waiting && r->references == 0); }
static void IoCompleteRequest(PIRP irp, unsigned priority)
{ CHECK(priority == IO_NO_INCREMENT && !model_device.lock && !irp->completed++); ++completed_requests; if (during_complete) during_complete(irp); }
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP irp) { return &irp->stack; }
static PIRP IoCsqRemoveNextIrp(IO_CSQ *csq, PFILE_OBJECT owner)
{ (void)csq; (void)owner; CHECK(!model_device.lock); return cursor < submitted ? &irps[cursor++] : NULL; }
#if VHD_KERNEL_DEFERRED_MAINTENANCE
static void KeAcquireSpinLock(KSPIN_LOCK *lock, KIRQL *old) { CHECK(!*lock); *old = 0; *lock = 1; }
static void KeReleaseSpinLock(KSPIN_LOCK *lock, KIRQL old) { CHECK(*lock && !old); *lock = 0; }
static ULONGLONG KeQueryInterruptTime(void) { return clock_now; }
static void InitializeListHead(LIST_ENTRY *list) { list->Flink = list->Blink = list; }
static void InsertTailList(LIST_ENTRY *list, LIST_ENTRY *entry)
{
    entry->Flink = list; entry->Blink = list->Blink;
    list->Blink->Flink = entry; list->Blink = entry;
}
static BOOLEAN RemoveEntryList(LIST_ENTRY *entry)
{
    LIST_ENTRY *previous = entry->Blink, *next = entry->Flink;
    previous->Flink = next; next->Blink = previous; return (BOOLEAN)(previous == next);
}
static void run_tail_maintenance(vhd_device *, vhd_open *);
#include <stdarg.h>
static void DbgPrintEx(unsigned component, unsigned level, const char *format, ...)
{
    va_list ap;
    CHECK(component == DPFLTR_IHVDRIVER_ID && !model_device.lock &&
          (VHD_KERNEL_AUTOMATIC_HOST_RECLAIM || completed_requests > 0));
    va_start(ap, format);
    last_outcome = va_arg(ap, unsigned);
    (void)va_arg(ap, unsigned long); /* NTSTATUS */
    (void)va_arg(ap, unsigned int); /* compaction check */
    (void)va_arg(ap, unsigned int); /* condition */
    (void)va_arg(ap, unsigned int); /* attempted effect */
    (void)va_arg(ap, uint64_t);
    uint64_t reduced = va_arg(ap, uint64_t);
    CHECK(reduced <= UINT32_MAX);
    allocations_in_report += (unsigned)reduced;
    last_retry = va_arg(ap, unsigned);
    va_end(ap);
    CHECK((level == DPFLTR_ERROR_LEVEL) == (last_outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED));
    ++reports;
}
#endif
static void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    r->waiting = TRUE;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    if (active_cleanup) {
        vhd_open *f = active_cleanup; active_cleanup = NULL;
        CHECK(r == &f->requests && r->references == 1 && f->closing &&
            f->writable && f->backing.handle && handles == 1 && model_device.requests.references >= 1);
        run_tail_maintenance(&model_device, f);
        CHECK(f->writable && f->backing.handle && handles == 1);
    }
#endif
    CHECK(!r->references);
}
#if VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static LONG KeSetEvent(KEVENT *event, unsigned increment, BOOLEAN wait)
{ CHECK(increment == IO_NO_INCREMENT && !wait); *event = 1; return 0; }
#endif
static NTSTATUS KeWaitForSingleObject(KEVENT *event, int reason, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    CHECK(!model_device.lock && reason == Executive && mode == KernelMode && !alertable && ++wait_count < 12);
    if (*event) { *event = 0; return STATUS_SUCCESS; }
    if (timeout) { CHECK(timeout->QuadPart < 0); ++timed_wait_count; clock_now += (ULONGLONG)(-timeout->QuadPart); return STATUS_TIMEOUT; }
    CHECK(cursor == submitted);
    model_device.stopping = 1;
    return STATUS_SUCCESS;
}
static void PsTerminateSystemThread(NTSTATUS status) { CHECK(status == STATUS_SUCCESS); ++terminated; }
/* Observe reservation boundaries at the actual worker calls. Storage and P7
 * execute normally. Lower AWEAlloc accounting has a separate adapter fixture. */
struct vhd_ram_instance {
    uint64_t append[8];
    size_t begins, ends, failed_ends, deny_at, fail_end_at, fail_flush_at;
    HANDLE original_handle;
    size_t shrinks;
    BOOLEAN active, failed, fail_shrink, full_quota;
};
static vhd_ram_instance private_ram;
#define STATUS_QUOTA_EXCEEDED ((NTSTATUS)UINT32_C(0xc0000044))
NTSTATUS vhd_ram_begin(vhd_ram_instance *r, uint64_t append)
{
    CHECK(r == &private_ram && !r->active && r->begins < sizeof(r->append) / sizeof(*r->append));
    if (r->failed) return STATUS_FILE_INVALID;
    r->append[r->begins++] = append;
    if (r->begins == r->deny_at || (r->full_quota && append)) return STATUS_QUOTA_EXCEEDED;
    if (r->begins == r->fail_flush_at) flush_status = STATUS_IO_DEVICE_ERROR;
    r->active = TRUE;
    return STATUS_SUCCESS;
}
NTSTATUS vhd_ram_end(vhd_ram_instance *r, BOOLEAN success)
{
    CHECK(r == &private_ram && r->active);
    if (!success) ++r->failed_ends;
    r->active = FALSE;
    if (++r->ends == r->fail_end_at) { r->failed = TRUE; return STATUS_IO_DEVICE_ERROR; }
    return STATUS_SUCCESS;
}
NTSTATUS vhd_ram_query(vhd_ram_manager *m, vhd_ram_instance *r, vhd_ram_report *out)
{ (void)m; (void)r; (void)out; return STATUS_NOT_SUPPORTED; }
static NTSTATUS copy_result(PIRP irp, const void *result, ULONG required, ULONG supplied)
{ (void)irp; (void)result; (void)required; (void)supplied; return STATUS_NOT_SUPPORTED; }
BOOLEAN vhd_ram_failed(const vhd_ram_instance *r) { CHECK(r == &private_ram); return r->failed; }
vhd_io_result vhd_kernel_chain_read(vhd_kernel_chain *s, uint64_t offset, void *p, size_t n)
{ (void)s; (void)offset; (void)p; (void)n; return (vhd_io_result){VHD_NOT_SUPPORTED, 0}; }
static ULONG MmGetMdlByteCount(const request_mdl *mdl) { return mdl->length; }
static void *MmGetSystemAddressForMdlSafe(const request_mdl *mdl, unsigned flags)
{
    CHECK(flags == (NormalPagePriority | MdlMappingNoExecute) ||
        flags == (NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite));
    return mdl->buffer;
}
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
/* Count scratch owned by transfer() separately from sparse-writer allocations. */
static size_t snapshot_allocations, snapshot_frees, snapshot_bytes, fail_snapshot_at;
static void *allocate_snapshot(void *context, size_t n)
{
    CHECK(n && n <= VHD_MAX_REQUEST);
    snapshot_bytes += n;
    if (++snapshot_allocations == fail_snapshot_at) return NULL;
    return vhd_kernel_allocate(context, n);
}
static void free_snapshot(void *context, void *snapshot)
{
    ++snapshot_frees;
    vhd_kernel_deallocate(context, snapshot);
}
#define vhd_kernel_allocate allocate_snapshot
#define vhd_kernel_deallocate free_snapshot
#define RtlCopyMemory(dst, src, n) memcpy((dst), (src), (n))
#endif
#define DEFERRED_TEST_TRANSFER
#define read production_read
#include "deferred_tail_body.inc"
#undef read
#undef DEFERRED_TEST_TRANSFER
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
#undef RtlCopyMemory
#undef vhd_kernel_allocate
#undef vhd_kernel_deallocate
#endif

static NTSTATUS read(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack)
{
    unsigned char byte = 0;
    ++foreground_reads;
    if (during_read) during_read();
    irp->mdl = (request_mdl){&byte, 1}; irp->MdlAddress = &irp->mdl;
    stack->Parameters.Read.ByteOffset.QuadPart = 0;
    stack->Parameters.Read.Length = 1;
    NTSTATUS status = production_read(file, irp, stack);
    irp->MdlAddress = NULL;
    return status;
}
static NTSTATUS query(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack)
{ (void)file; (void)irp; (void)stack; return STATUS_NOT_SUPPORTED; }

#define DEFERRED_TEST_COMPLETION
#define DEFERRED_TEST_CLEANUP
#define DEFERRED_TEST_WORKER
#include "deferred_tail_body.inc"
#undef DEFERRED_TEST_COMPLETION
#undef DEFERRED_TEST_CLEANUP
#undef DEFERRED_TEST_WORKER

static void reset_worker(void)
{
    tail_reset(8192);
    private_ram = (vhd_ram_instance){0};
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
    snapshot_allocations = snapshot_frees = snapshot_bytes = fail_snapshot_at = 0;
#endif
    test_be32(bytes + 4100, UINT32_MAX);
    model_device = (vhd_device){0}; writer = (vhd_open){0};
    request_file = (request_file_object){0};
    memset(irps, 0, sizeof(irps));
    submitted = cursor = wait_count = timed_wait_count = foreground_reads = terminated = 0;
    reports = completed_requests = allocations_in_report = last_outcome = last_retry = 0;
    completed_before_shrink = reads_before_shrink = 0;
    clock_now = 17; first_deadline = 0;
    active_cleanup = NULL; during_complete = NULL; during_read = NULL; prefix_at_zero = NULL; prefix_length = 0;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    InitializeListHead(&model_device.tail_queue);
#endif
    model_device.ready = 1;
    model_device.requests.references = 1; /* Usual already-admitted open lifetime. */
}
static void enqueue_request(unsigned major, LONGLONG offset)
{
    CHECK(submitted < sizeof(irps) / sizeof(*irps));
    request *irp = &irps[submitted++];
    irp->stack.MajorFunction = major;
    irp->stack.FileObject = &request_file;
    irp->stack.Parameters.FileSystemControl.InputBufferLength = (ULONG)sizeof(irp->zero_range);
    irp->zero_range.start = offset; irp->zero_range.end = offset + 4096;
    irp->AssociatedIrp.SystemBuffer = &irp->zero_range;
    irp->Tail.Overlay.DriverContext[0] = &writer;
    CHECK(ExAcquireRundownProtection(&writer.requests) && ExAcquireRundownProtection(&model_device.requests));
    ++model_device.queued;
}
static void enqueue_write(LONGLONG offset, void *buffer, ULONG length)
{
    enqueue_request(IRP_MJ_WRITE, offset);
    request *irp = &irps[submitted - 1];
    irp->stack.Parameters.Write.ByteOffset.QuadPart = offset;
    irp->stack.Parameters.Write.Length = length;
    irp->mdl = (request_mdl){buffer, length};
    irp->MdlAddress = &irp->mdl;
}
static void finish_open(void)
{
    CHECK(terminated == 1 && !model_device.queued && model_device.requests.references == 1 && !writer.requests.references);
    cleanup(&model_device, &fixture_object, &writer);
    tail_close(&writer.writable, &writer.backing);
}
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
static void require_held_shrink(char event_kind)
{
    /* Ordinary admission installs the native setter directly. The engine's
     * footer write during the due pass is an earlier mutation witness. */
    if (event_kind == 'W' && clock_now >= first_deadline && first_deadline) {
        CHECK(writer.requests.references && model_device.requests.references >= 1 && writer.writable &&
            writer.backing.handle && handles == 1 && !model_device.lock);
        completed_before_shrink = completed_requests; reads_before_shrink = foreground_reads;
    }
}
static void inspect_completion(PIRP irp)
{
    if (irp->stack.MajorFunction != IRP_MJ_FILE_SYSTEM_CONTROL && irp->stack.MajorFunction != IRP_MJ_WRITE)
        return;
    CHECK(irp->IoStatus.Status == STATUS_SUCCESS && !sets);
    if (!first_deadline) first_deadline = writer.tail_due;
    CHECK(first_deadline == writer.tail_due && writer.tail_link.Flink && writer.requests.references >= 1);
    if (irp->stack.MajorFunction == IRP_MJ_WRITE) CHECK(trace_count && trace[trace_count - 1] == 'F');
    if (prefix_at_zero) memcpy(prefix_at_zero, bytes, prefix_length);
}
static void idle(void)
{
    unsigned char prefix[sizeof(bytes)], expected[8192], observed[8192], data[512];
    memset(data, 0x64, sizeof(data));
    reset_worker();
    uint64_t original = eof;
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, expected, sizeof(expected)).status == VHD_OK);
    ordinary_append(writer.writable, data);
    uint64_t grown = eof;
    prefix_at_zero = prefix;
    prefix_length = (size_t)original;
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    during_complete = inspect_completion;
    tail_model_observer = require_held_shrink;
    worker(&model_device);
    CHECK(irps[0].completed == 1 && !foreground_reads && completed_before_shrink == 1 &&
        timed_wait_count == 1 && clock_now == first_deadline && first_deadline == 17 + VHD_TAIL_DELAY && reports == 1 &&
        last_outcome == VHD_KERNEL_DEFERRED_TAIL_REDUCED);
    CHECK(eof == original + 512 && eof < grown && sets == 2 && allocation_sets == 1 &&
        fixture_allocation == eof && allocations_in_report > 0);
    CHECK(!memcmp(prefix, bytes, (size_t)original) && sw_u32(bytes + 4100) == UINT32_MAX &&
        !memcmp(bytes, bytes + eof - 512, 512) &&
        vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(expected, observed, sizeof(expected)));
    finish_open();
    CHECK(!memcmp(prefix, bytes, (size_t)original));
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(expected, observed, sizeof(expected)));
    tail_close(&writer.writable, &writer.backing);
}
static void coalesce_read(void)
{
    /* Make the first due pass eligible while another foreground IRP is
     * already queued. The worker must service this read first. */
    CHECK(!sets && reports == 0 && clock_now < first_deadline);
    clock_now = first_deadline;
    during_read = NULL;
}
static void coalesce(void)
{
    unsigned char data[512]; memset(data, 0x68, sizeof(data));
    reset_worker();
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    ordinary_append(writer.writable, data);
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 0);
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    enqueue_request(IRP_MJ_READ, 0);
    enqueue_request(IRP_MJ_READ, 0);
    during_complete = inspect_completion; during_read = coalesce_read;
    tail_model_observer = require_held_shrink;
    worker(&model_device);
    CHECK(completed_before_shrink == 3 && reads_before_shrink == 1 && foreground_reads == 2 &&
        completed_requests == 4 && reports == 1 && sets == 2 && timed_wait_count == 0);
    CHECK(irps[2].IoStatus.Status == STATUS_SUCCESS && irps[3].IoStatus.Status == STATUS_SUCCESS);
    finish_open();
}
static void cancel_at_completion(PIRP irp)
{
    CHECK(irp->IoStatus.Status == STATUS_SUCCESS && writer.requests.references == 1 && writer.tail_link.Flink);
    cleanup(&model_device, &fixture_object, &writer);
    CHECK(!writer.requests.references && !writer.tail_link.Flink && writer.closing);
}
static void cleanup_pending(void)
{
    unsigned char data[512] = {0x68};
    reset_worker();
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    ordinary_append(writer.writable, data);
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    during_complete = cancel_at_completion;
    worker(&model_device);
    CHECK(!sets && !reports && !timed_wait_count && completed_requests == 1 && writer.closing);
    finish_open();
}
static void cleanup_active(void)
{
    unsigned char data[512] = {0x68};
    LARGE_INTEGER timeout;
    reset_worker();
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    ordinary_append(writer.writable, data);
    /* Use the already-completed ZERO boundary, then model competing CLEANUP
     * precisely between production dequeue and lower work. */
    ordinary_retire(writer.writable, 4096);
    completed_requests = 1;
    queue_tail_maintenance(&model_device, &writer);
    clock_now = writer.tail_due;
    first_deadline = clock_now;
    active_cleanup = take_tail_maintenance(&model_device, &timeout);
    CHECK(active_cleanup == &writer && !writer.tail_link.Flink);
    tail_model_observer = require_held_shrink;
    cleanup(&model_device, &fixture_object, &writer);
    CHECK(!active_cleanup && writer.closing && !writer.requests.references && sets == 2 && reports == 1 && handles == 1);
    tail_close(&writer.writable, &writer.backing);
}
static void failure_or_limit(const char *mode)
{
    unsigned char data[512] = {0x68};
    reset_worker();
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    ordinary_append(writer.writable, data);
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    if (strcmp(mode, "failure") == 0) { set_status = STATUS_IO_DEVICE_ERROR; set_effect = 2; }
    else fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
    worker(&model_device);
    CHECK(irps[0].IoStatus.Status == STATUS_SUCCESS && reports == 1 && timed_wait_count == 1 && !last_retry);
    if (strcmp(mode, "failure") == 0) {
        CHECK(last_outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED && sets == 1);
        size_t prior_calls = calls;
        CHECK(vhd_kernel_writable_write(writer.writable, 0, data, sizeof(data), NULL).status != VHD_OK && calls == prior_calls);
    } else CHECK(last_outcome == VHD_KERNEL_DEFERRED_TAIL_LIMIT && !sets);
    finish_open();
}
static void fail_first_maintenance(PIRP irp)
{
    CHECK(irp->IoStatus.Status == STATUS_SUCCESS && !sets);
    fail_pool_allocation = 1;
}
static void retry_backoff(void)
{
    unsigned char data[512] = {0x68};
    reset_worker();
    writer.writable = ordinary_open(&writer.backing, FALSE, TRUE);
    ordinary_append(writer.writable, data);
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    during_complete = fail_first_maintenance;
    worker(&model_device);
    fail_pool_allocation = 0;
    CHECK(irps[0].IoStatus.Status == STATUS_SUCCESS && !sets && !last_retry &&
        last_outcome == VHD_KERNEL_DEFERRED_TAIL_RETRYABLE && !writer.tail_retries &&
        reports == 1 + VHD_TAIL_MAX_RETRIES && timed_wait_count == 1 + VHD_TAIL_MAX_RETRIES &&
        clock_now == 17 + VHD_TAIL_DELAY * (1 + 2 + 4));
    finish_open();
}
#endif
static void open_worker_fixture(uint64_t capacity, BOOLEAN eligible)
{
    writer.image.info.virtual_size = capacity;
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
    writer.writable = ordinary_open_capacity(&writer.backing, FALSE, eligible, capacity);
#else
    CHECK(vhd_kernel_writable_open(&writer.backing, &path, capacity, FALSE, NULL,
        &writer.writable, &writer.image.info) == STATUS_SUCCESS);
    CHECK(vhd_kernel_writable_mounted_discard(writer.writable) == (eligible ? 4096u : 0u));
    CHECK(!writer.backing.shrink_enabled && !writer.backing.storage.set_length);
#endif
}
static void extend_worker_fixture(uint32_t capacity)
{
    /* Grow the logical BAT into existing padding without creating extents. */
    CHECK(capacity % 4096 == 0 && capacity >= 8192 && capacity / 4096 <= 1024);
    test_be64(bytes + 40, capacity); test_be64(bytes + 48, capacity);
    test_be32(bytes + 540, capacity / 4096);
    memset(bytes + 4100, 0xff, (capacity / 4096 - 1) * 4);
    test_seal_header(bytes + 512); test_seal_footer(bytes);
    memcpy(bytes + eof - 512, bytes, 512);
}
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
static void write_fallback(BOOLEAN eligible)
{
    unsigned char zeroes[4096] = {0}, observed[4096];
    reset_worker();
    if (!eligible) fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
    open_worker_fixture(8192, eligible);
    uint64_t before = eof;
    uint32_t entry = sw_u32(bytes + 4096);
    enqueue_write(0, zeroes, sizeof(zeroes));
    worker(&model_device);
    CHECK(irps[0].IoStatus.Status == STATUS_SUCCESS && irps[0].IoStatus.Information == sizeof(zeroes));
    CHECK(!sets && !reports && !timed_wait_count && eof == before &&
        sw_u32(bytes + 4096) == entry && bytes[(uint64_t)entry * 512] == 0xff);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(observed, zeroes, sizeof(observed)));
    finish_open();
}
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE || VHD_KERNEL_EXTENDED_ZERO
static vhd_sparse_writer_accounting worker_accounting(void)
{
    vhd_sparse_writer_diagnostics observation;
    CHECK(vhd_sparse_writer_get_diagnostics(writer.writable->dynamic.writer, &observation) == VHD_OK);
    return observation.accounting;
}
#endif

#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
static void write_idle(void)
{
    unsigned char prefix[sizeof(bytes)], expected[8192], observed[8192], zeroes[4096] = {0}, data[512] = {0x62};
    reset_worker();
    uint64_t original = eof;
    open_worker_fixture(8192, TRUE);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, expected, sizeof(expected)).status == VHD_OK);
    ordinary_append(writer.writable, data);
    uint64_t grown = eof;
    prefix_at_zero = prefix; prefix_length = (size_t)original;
    enqueue_write(4096, zeroes, sizeof(zeroes));
    during_complete = inspect_completion;
    tail_model_observer = require_held_shrink;
    worker(&model_device);
    CHECK(irps[0].IoStatus.Information == sizeof(zeroes) && completed_before_shrink == 1 && !foreground_reads &&
        timed_wait_count == 1 && clock_now == first_deadline && reports == 1 &&
        last_outcome == VHD_KERNEL_DEFERRED_TAIL_REDUCED);
    CHECK(eof == original + 512 && eof < grown && sets == 2 && allocation_sets == 1 &&
        fixture_allocation == eof && allocations_in_report > 0);
    CHECK(!memcmp(prefix, bytes, (size_t)original) && sw_u32(bytes + 4100) == UINT32_MAX &&
        !memcmp(bytes, bytes + eof - 512, 512) &&
        vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(expected, observed, sizeof(expected)));
    finish_open();
    open_worker_fixture(8192, TRUE);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(expected, observed, sizeof(expected)));
    tail_close(&writer.writable, &writer.backing);
}
static void fail_write_after_retirement(char kind)
{
    if (kind == 'W' && worker_accounting().retired_units) {
        write_status = STATUS_IO_DEVICE_ERROR;
        tail_model_observer = NULL;
    }
}
static void write_balanced(BOOLEAN chunked, BOOLEAN fail_later)
{
    /* All first-block sectors become absent, while one nonzero byte allocates
     * a different BAT entry. Check both one internal call and an IRP split. */
    const uint32_t new_offset = chunked ? VHD_MAX_REQUEST : 4096;
    const uint32_t capacity = new_offset + 4096;
    const uint32_t length = new_offset + 512;
    const size_t new_entry = 4096 + new_offset / 4096 * 4;
    unsigned char *data = calloc(1, length);
    unsigned char observed[4096], prefix[4096];
    CHECK(data != NULL);
    data[new_offset + 511] = 0x35;
    reset_worker();
    if (chunked) extend_worker_fixture(capacity);
    memcpy(prefix, bytes, sizeof(prefix));
    uint64_t old_eof = eof;
    open_worker_fixture(capacity, TRUE);
    const vhd_sparse_writer_accounting before = worker_accounting();
    CHECK(before.live_mappings == 1 && sw_u32(bytes + 4096) != UINT32_MAX && sw_u32(bytes + new_entry) == UINT32_MAX);
    enqueue_write(0, data, length);
    if (fail_later) tail_model_observer = fail_write_after_retirement;
    else during_complete = inspect_completion;
    worker(&model_device);
    const vhd_sparse_writer_accounting after = worker_accounting();
    if (fail_later) {
        CHECK(irps[0].IoStatus.Status == STATUS_IO_DEVICE_ERROR && irps[0].IoStatus.Information == new_offset &&
            after.retired_units == before.retired_units + 1 && sw_u32(bytes + 4096) == UINT32_MAX &&
            sw_u32(bytes + new_entry) == UINT32_MAX && !tail_model_observer);
        CHECK(!sets && !reports && !timed_wait_count);
        assert_failed(writer.writable);
        finish_open();
        free(data);
        return;
    }
    CHECK(irps[0].IoStatus.Information == length && irps[0].IoStatus.Status == STATUS_SUCCESS &&
        after.live_mappings == before.live_mappings && after.retired_units == before.retired_units + 1);
    CHECK(timed_wait_count == 1 && reports == 1 && last_outcome == VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT && !sets);
    CHECK(sw_u32(bytes + 4096) == UINT32_MAX && (uint64_t)sw_u32(bytes + new_entry) * 512 == old_eof &&
        !memcmp(prefix, bytes, sizeof(prefix)) && !memcmp(bytes, bytes + eof - 512, 512));
    for (uint32_t offset = 0; offset < capacity; offset += sizeof(observed)) {
        size_t compared = offset == new_offset ? 512 : sizeof(observed);
        vhd_io_result readback = vhd_kernel_writable_read(writer.writable, offset, observed, sizeof(observed));
        CHECK(readback.status == VHD_OK && readback.transferred == sizeof(observed) &&
            !memcmp(data + offset, observed, compared));
        if (offset == new_offset) CHECK(!memcmp(data, observed + 512, sizeof(observed) - 512));
    }
    finish_open();
    free(data);
}
static void write_partial(void)
{
    unsigned char expected[8192], observed[8192], zeroes[512] = {0}, prefix[4096];
    reset_worker();
    uint64_t old_eof = eof;
    uint32_t entry = sw_u32(bytes + 4096);
    memcpy(prefix, bytes, sizeof(prefix));
    open_worker_fixture(8192, TRUE);
    CHECK(vhd_kernel_writable_read(writer.writable, 0, expected, sizeof(expected)).status == VHD_OK);
    memset(expected + 1, 0, 510);
    memset(expected + 512, 0, sizeof(zeroes));
    enqueue_write(1, zeroes, 510);
    enqueue_write(512, zeroes, sizeof(zeroes));
    enqueue_write(4097, zeroes, sizeof(zeroes)); /* Partial zero writes to absent sectors are no-ops. */
    worker(&model_device);
    for (size_t i = 0; i < submitted; ++i)
        CHECK(irps[i].IoStatus.Status == STATUS_SUCCESS && irps[i].IoStatus.Information == (i == 0 ? 510u : 512u));
    CHECK(!sets && !reports && !timed_wait_count && eof == old_eof &&
        sw_u32(bytes + 4096) == entry && sw_u32(bytes + 4100) == UINT32_MAX &&
        bytes[(uint64_t)entry * 512] == 0xbf);
    CHECK(!memcmp(prefix, bytes, sizeof(prefix)) && !memcmp(bytes, bytes + eof - 512, 512) &&
        !memcmp(bytes + (uint64_t)entry * 512 + 512, expected, 4096) &&
        vhd_kernel_writable_read(writer.writable, 0, observed, sizeof(observed)).status == VHD_OK &&
        !memcmp(expected, observed, sizeof(expected)));
    finish_open();
}
static int cancel_during_final_flush;
static void interrupt_after_retirement(char kind)
{
    /* The real writer charges retirement only after BAT publication has
     * completed. This targets the subsequent durable completion barrier. */
    if (kind == 'F' && worker_accounting().retired_units) {
        if (cancel_during_final_flush) irps[0].Cancel = TRUE;
        else flush_status = STATUS_IO_DEVICE_ERROR;
        tail_model_observer = NULL;
    }
}
static void write_interrupted(const char *mode)
{
    unsigned char zeroes[4096] = {0};
    reset_worker();
    open_worker_fixture(8192, TRUE);
    enqueue_write(0, zeroes, sizeof(zeroes));
    cancel_during_final_flush = strcmp(mode, "write_cancellation") == 0;
    if (strcmp(mode, "write_native_failure") == 0) write_status = STATUS_IO_DEVICE_ERROR;
    else tail_model_observer = interrupt_after_retirement;
    worker(&model_device);
    CHECK(!sets && !reports && !timed_wait_count && completed_requests == 1);
    CHECK(irps[0].IoStatus.Status == (cancel_during_final_flush ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR));
    if (write_status == STATUS_SUCCESS) {
        CHECK(!tail_model_observer && worker_accounting().retired_units == 1 &&
            sw_u32(bytes + 4096) == UINT32_MAX && irps[0].IoStatus.Information == sizeof(zeroes));
    } else CHECK(!worker_accounting().retired_units && sw_u32(bytes + 4096) != UINT32_MAX);
    if (!cancel_during_final_flush) assert_failed(writer.writable);
    finish_open();
}
static void write_cleanup(void)
{
    unsigned char zeroes[4096] = {0};
    reset_worker();
    open_worker_fixture(8192, TRUE);
    enqueue_write(0, zeroes, sizeof(zeroes));
    during_complete = cancel_at_completion;
    worker(&model_device);
    CHECK(!sets && !reports && !timed_wait_count && completed_requests == 1 && writer.closing);
    finish_open();
}
#endif

#define DISCARD_CAPACITY (3u * VHD_MAX_REQUEST)
#define DISCARD_BLOCK 4096u

static void enqueue_discard(LONGLONG start, LONGLONG end)
{
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 0);
    irps[submitted - 1].zero_range.start = start;
    irps[submitted - 1].zero_range.end = end;
}
static void open_discard_fixture(BOOLEAN eligible)
{
    reset_worker();
    extend_worker_fixture(DISCARD_CAPACITY);
    if (!eligible) fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
    open_worker_fixture(DISCARD_CAPACITY, eligible);
}
static void check_discard_completions(const NTSTATUS *statuses)
{
    CHECK(completed_requests == submitted);
    for (size_t i = 0; i < submitted; ++i)
        CHECK(irps[i].completed == 1 && irps[i].IoStatus.Status == statuses[i] && irps[i].IoStatus.Information == 0);
}
static void discard_rejected(BOOLEAN eligible)
{
    const NTSTATUS status = STATUS_INVALID_BUFFER_SIZE;
    open_discard_fixture(eligible);
    size_t before = calls;
    enqueue_discard(0, 2 * VHD_MAX_REQUEST);
    worker(&model_device);
    check_discard_completions(&status);
    CHECK(calls == before && !reports && !sets && !timed_wait_count);
    finish_open();
}

#if VHD_KERNEL_EXTENDED_ZERO
static uint32_t discard_bat(uint64_t offset)
{ return sw_u32(bytes + 4096 + (size_t)(offset / DISCARD_BLOCK) * 4); }
static void discard_seed(uint64_t offset, unsigned char value)
{
    BOOLEAN retired = TRUE;
    vhd_io_result result = vhd_kernel_writable_write(writer.writable, offset, &value, 1, &retired);
    CHECK(result.status == VHD_OK && result.transferred == 1 && !retired && discard_bat(offset) != UINT32_MAX);
}
static void discard_expect(uint64_t offset, const unsigned char *expected, size_t length)
{
    unsigned char actual[DISCARD_BLOCK];
    CHECK(length <= sizeof(actual));
    vhd_io_result result = vhd_kernel_writable_read(writer.writable, offset, actual, length);
    CHECK(result.status == VHD_OK && result.transferred == length && !memcmp(actual, expected, length));
}
static void discard_unaligned(void)
{
    const NTSTATUS status = STATUS_SUCCESS;
    const uint64_t left = VHD_MAX_REQUEST - DISCARD_BLOCK;
    unsigned char lower[DISCARD_BLOCK] = {0}, upper[DISCARD_BLOCK] = {0}, zero[DISCARD_BLOCK] = {0};
    unsigned char prefix[4096];
    open_discard_fixture(TRUE);
    CHECK(vhd_kernel_writable_mounted_discard(writer.writable));
    CHECK(vhd_kernel_writable_read(writer.writable, 0, lower, 1).transferred == 1 && lower[0] != 0);
    upper[16] = 0x73;
    discard_seed(left, 0x47);
    discard_seed(VHD_MAX_REQUEST, 0x6e);
    discard_seed(2 * VHD_MAX_REQUEST + 7, 0xa7);
    discard_seed(2 * VHD_MAX_REQUEST + 16, upper[16]);
    memcpy(prefix, bytes, sizeof(prefix));
    /* An offset-relative 1 MiB split would touch only byte zero of the
     * middle mapping on the first chunk and leave its BAT entry present. */
    enqueue_discard(1, 2 * VHD_MAX_REQUEST + 16);
#if VHD_KERNEL_MOUNTED_DISCARD
    during_complete = inspect_completion;
#else
    uint64_t original_eof = eof, original_allocation = fixture_allocation;
#endif
    worker(&model_device);
    check_discard_completions(&status);
#if VHD_KERNEL_MOUNTED_DISCARD
    CHECK(timed_wait_count == 1 && reports == 1 && !sets &&
        last_outcome == VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT);
#else
    /* A partial edge may append a replacement extent through the normal writer. */
    CHECK(!timed_wait_count && !reports && !sets && eof >= original_eof && fixture_allocation == original_allocation);
#endif
    CHECK(discard_bat(left) == UINT32_MAX && discard_bat(VHD_MAX_REQUEST) == UINT32_MAX &&
        discard_bat(0) != UINT32_MAX && discard_bat(2 * VHD_MAX_REQUEST) != UINT32_MAX &&
        worker_accounting().live_mappings == 2);
    CHECK(!memcmp(bytes, prefix, sizeof(prefix)) && !memcmp(bytes, bytes + eof - 512, 512));
    discard_expect(0, lower, sizeof(lower));
    discard_expect(left, zero, sizeof(zero));
    discard_expect(VHD_MAX_REQUEST, zero, sizeof(zero));
    discard_expect(2 * VHD_MAX_REQUEST, upper, sizeof(upper));
    finish_open();
    open_worker_fixture(DISCARD_CAPACITY, TRUE);
    discard_expect(0, lower, sizeof(lower));
    discard_expect(VHD_MAX_REQUEST, zero, sizeof(zero));
    discard_expect(2 * VHD_MAX_REQUEST, upper, sizeof(upper));
    tail_close(&writer.writable, &writer.backing);
}
#if VHD_KERNEL_MOUNTED_DISCARD
static void discard_coalesce(void)
{
    const NTSTATUS statuses[] = {STATUS_SUCCESS, STATUS_SUCCESS};
    unsigned char prefix[sizeof(bytes)], zero[DISCARD_BLOCK] = {0};
    open_discard_fixture(TRUE);
    uint64_t original = eof;
    discard_seed(VHD_MAX_REQUEST, 0x54);
    discard_seed(2 * VHD_MAX_REQUEST, 0x63);
    uint64_t grown = eof;
    prefix_at_zero = prefix; prefix_length = (size_t)original;
    /* AIM forwards separate UNMAP descriptors as separate FSCTLs. */
    enqueue_discard(DISCARD_BLOCK, VHD_MAX_REQUEST + 2 * DISCARD_BLOCK);
    enqueue_discard(VHD_MAX_REQUEST + 2 * DISCARD_BLOCK, DISCARD_CAPACITY);
    during_complete = inspect_completion;
    tail_model_observer = require_held_shrink;
    worker(&model_device);
    check_discard_completions(statuses);
    CHECK(completed_before_shrink == 2 && !foreground_reads && timed_wait_count == 1 &&
        clock_now == first_deadline && reports == 1 && last_outcome == VHD_KERNEL_DEFERRED_TAIL_REDUCED);
    CHECK(eof == original + 512 && eof < grown && sets == 2 && allocation_sets == 1 &&
        fixture_allocation == eof && allocations_in_report > 0);
    CHECK(!memcmp(prefix, bytes, (size_t)original) && !memcmp(bytes, bytes + eof - 512, 512) &&
        discard_bat(VHD_MAX_REQUEST) == UINT32_MAX && discard_bat(2 * VHD_MAX_REQUEST) == UINT32_MAX);
    discard_expect(VHD_MAX_REQUEST, zero, sizeof(zero));
    discard_expect(2 * VHD_MAX_REQUEST, zero, sizeof(zero));
    finish_open();
}
#endif
static void discard_bounds(void)
{
    const NTSTATUS statuses[] = {STATUS_FILE_TOO_LARGE, STATUS_INVALID_PARAMETER,
                                STATUS_INVALID_PARAMETER, STATUS_FILE_TOO_LARGE};
    open_discard_fixture(TRUE);
    size_t before = calls;
    enqueue_discard(0, (LONGLONG)DISCARD_CAPACITY + 1);
    enqueue_discard(-1, 2 * VHD_MAX_REQUEST);
    enqueue_discard(VHD_MAX_REQUEST, 0);
    enqueue_discard(INT64_MAX - VHD_MAX_REQUEST - 1, INT64_MAX);
    worker(&model_device);
    check_discard_completions(statuses);
    CHECK(calls == before && !reports && !sets && !timed_wait_count && discard_bat(0) != UINT32_MAX);
    finish_open();
}
enum discard_interrupt_kind {
    DISCARD_NATIVE_FAILURE, DISCARD_FLUSH_FAILURE, DISCARD_CANCEL, DISCARD_CLOSING
};
static enum discard_interrupt_kind discard_interrupt_kind;
static void interrupt_discard(char kind)
{
    if (discard_interrupt_kind == DISCARD_CANCEL || discard_interrupt_kind == DISCARD_CLOSING) {
        /* Between the raw first BAT publication and its successful flush.
         * The chunk is still entitled to finish while holding rundown. */
        if (kind != 'F' || discard_bat(0) != UINT32_MAX) return;
        if (discard_interrupt_kind == DISCARD_CANCEL) irps[0].Cancel = TRUE;
        else (void)InterlockedExchange(&writer.closing, 1);
    } else {
        /* Fail the next lower WRITE or HOST barrier only after the first
         * chunk accounted for its completed retirement. */
        if (!worker_accounting().retired_units) return;
        if (discard_interrupt_kind == DISCARD_NATIVE_FAILURE) {
            if (kind != 'W') return;
            write_status = STATUS_IO_DEVICE_ERROR;
        } else {
            if (kind != 'F') return;
            flush_status = STATUS_IO_DEVICE_ERROR;
        }
    }
    tail_model_observer = NULL;
}
static void discard_interrupted(enum discard_interrupt_kind interruption)
{
    const BOOLEAN failed = (BOOLEAN)(interruption == DISCARD_NATIVE_FAILURE || interruption == DISCARD_FLUSH_FAILURE);
    const NTSTATUS status = failed ? STATUS_IO_DEVICE_ERROR : STATUS_CANCELLED;
    open_discard_fixture(TRUE);
    discard_seed(VHD_MAX_REQUEST, 0x67);
    uint32_t second = discard_bat(VHD_MAX_REQUEST);
    discard_interrupt_kind = interruption;
    tail_model_observer = interrupt_discard;
    enqueue_discard(0, 2 * VHD_MAX_REQUEST);
    worker(&model_device);
    check_discard_completions(&status);
    CHECK(!tail_model_observer && worker_accounting().retired_units == 1 &&
        discard_bat(0) == UINT32_MAX && !reports && !sets && !timed_wait_count);
    if (interruption != DISCARD_NATIVE_FAILURE) CHECK(discard_bat(VHD_MAX_REQUEST) == second);
    if (failed) {
        unsigned char ignored;
        size_t before = calls;
        CHECK(vhd_kernel_writable_read(writer.writable, 0, &ignored, 1).status != VHD_OK && calls == before);
#if VHD_KERNEL_MOUNTED_DISCARD
        assert_failed(writer.writable);
#endif
    } else {
        unsigned char marker = 0x67, zero = 0;
        discard_expect(0, &zero, 1);
        discard_expect(VHD_MAX_REQUEST, &marker, 1);
    }
    finish_open();
}
#if VHD_KERNEL_MOUNTED_DISCARD
static void discard_cleanup(void)
{
    const NTSTATUS status = STATUS_SUCCESS;
    open_discard_fixture(TRUE);
    discard_seed(VHD_MAX_REQUEST, 0x67);
    enqueue_discard(DISCARD_BLOCK, 2 * VHD_MAX_REQUEST);
    during_complete = cancel_at_completion;
    worker(&model_device);
    check_discard_completions(&status);
    CHECK(writer.closing && discard_bat(VHD_MAX_REQUEST) == UINT32_MAX && !reports && !sets && !timed_wait_count);
    finish_open();
}
#endif
#endif
#if !VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
static void discard_standard_exclusions(void)
{
    enum { fixed, compressed, removable, short_standard, short_volume };
    for (int mode = fixed; mode <= short_volume; ++mode) {
        reset_worker();
        uint32_t capacity = DISCARD_CAPACITY;
        if (mode == fixed) {
            reset(2);
            capacity = 8192;
            bytes[eof - 512 + 84] = 0;
            test_seal_footer(bytes + eof - 512);
        } else {
            extend_worker_fixture(capacity);
            if (mode == compressed) fixture_attributes = FILE_ATTRIBUTE_COMPRESSED;
            if (mode == removable) characteristics = FILE_REMOVABLE_MEDIA;
            if (mode == short_standard) query_bad = 1;
            if (mode == short_volume) fs_name_short = 1;
        }
        CHECK(vhd_kernel_writable_open(&writer.backing, &path, capacity, FALSE, NULL,
            &writer.writable, &writer.image.info) == STATUS_SUCCESS);
        CHECK(!vhd_kernel_writable_mounted_discard(writer.writable) && !writer.backing.storage.set_length);
        size_t before = calls;
        const NTSTATUS status = STATUS_INVALID_BUFFER_SIZE;
        enqueue_discard(0, 2 * VHD_MAX_REQUEST);
        worker(&model_device);
        check_discard_completions(&status);
        CHECK(calls == before && !reports && !sets && !timed_wait_count);
        finish_open();
    }
}
enum backing_mode { ordinary_host, explicit_host, volatile_ram, resizable_ram };
static vhd_status shrink_private_copy(void *context, uint64_t wanted)
{
    vhd_kernel_storage *f = context;
    CHECK(f == &writer.backing && f->handle == private_ram.original_handle && f->handle == bytes &&
        handles == 1 && references == 1 && writer.ram == &private_ram &&
        private_ram.active && writer.requests.references && !model_device.lock);
    CHECK(wanted >= 512 && wanted < eof && !(wanted % 512) && !memcmp(bytes, bytes + wanted - 512, 512));
    ++private_ram.shrinks;
    ++calls;
    if (private_ram.fail_shrink) {
        f->last_status = STATUS_IO_DEVICE_ERROR;
        return VHD_IO_ERROR;
    }
    f->write_limit = eof = wanted;
    return VHD_OK;
}
static void open_block_writer(enum backing_mode mode, uint32_t block, uint32_t capacity)
{
    if (mode == volatile_ram || mode == resizable_ram) {
        vhd_kernel_chain *source = NULL; vhd_ro_member member; vhd_ro_chain_host host;
        CHECK(model_acquire(&writer.backing, capacity, 0, &source, &member, &host) == STATUS_SUCCESS);
        /* model_acquire opens an NTFS file. The private AWEAlloc leaf is a
         * separate volatile backing and must not select initialized HOST writes. */
        writer.backing.exclusive_ntfs = FALSE;
        writer.backing.plain_file = FALSE;
        writer.backing.append_ceiling = sizeof(bytes);
        writer.backing.storage.flush_scope = VHD_FLUSH_VOLATILE;
        private_ram.original_handle = writer.backing.handle;
        if (mode == resizable_ram) {
            writer.backing.storage.flags |= VHD_STORAGE_RESIZABLE;
            writer.backing.storage.set_length = shrink_private_copy;
        }
        CHECK(vhd_kernel_writable_open_ram(&writer.backing, capacity, sizeof(bytes), &source,
            &member, &host, &writer.writable, &writer.image.info) == STATUS_SUCCESS && !source);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        CHECK(!vhd_kernel_writable_initialized_host(writer.writable));
        CHECK(!vhd_kernel_writable_host_reclaim(writer.writable));
#endif
        writer.ram = &private_ram;
    } else {
        CHECK(vhd_kernel_writable_open(&writer.backing, &path, capacity, mode == explicit_host,
            NULL, &writer.writable, &writer.image.info) == STATUS_SUCCESS);
    }
    CHECK(vhd_kernel_writable_mounted_discard(writer.writable) == block);
    CHECK((writer.backing.storage.set_length != NULL) == (mode == resizable_ram));
}
static void check_block_contents(const unsigned char *expected, uint32_t capacity)
{
    unsigned char *readback = malloc(VHD_MAX_REQUEST);
    CHECK(readback);
    for (size_t off = 0; off < capacity; off += VHD_MAX_REQUEST) {
        size_t n = capacity - off;
        if (n > VHD_MAX_REQUEST) n = VHD_MAX_REQUEST;
        vhd_io_result r = vhd_kernel_writable_read(writer.writable, off, readback, n);
        CHECK(r.status == VHD_OK && r.transferred == n && !memcmp(expected + off, readback, n));
    }
    free(readback);
}
enum block_case { zero_to_eof, cancel_suffix, deny_reservation, fail_observation, fail_barrier };
static void cancel_after_first_block(char event_kind)
{
    if (event_kind == 'F' && sw_u32(bytes + 4096) == UINT32_MAX) {
        irps[1].Cancel = TRUE;
        tail_model_observer = NULL;
    }
}
static size_t calls_before_bad_range;
static void check_bad_range(PIRP irp)
{
    if (irp != &irps[0]) return;
    CHECK(irp->IoStatus.Status == STATUS_FILE_TOO_LARGE && calls == calls_before_bad_range &&
        !private_ram.begins && !private_ram.ends);
}
static void discard_large_blocks(enum backing_mode mode, uint32_t block, enum block_case kind)
{
    const uint32_t capacity = 3 * block - 512;
    diff_image fixture;
    reset_worker();
    CHECK(diff_init(&fixture, 3, capacity, block) && fixture.count == 3 && fixture.size < sizeof(bytes));
    unsigned char *expected = malloc(capacity);
    CHECK(expected);
    for (size_t i = 0; i < fixture.count; ++i) {
        size_t start = diff_block_start(&fixture, i);
        size_t live = i == 2 ? block - 512u : block;
        int value = 0x41 + (int)i;
        test_be32(fixture.bytes + fixture.table + i * 4, (uint32_t)(start / 512));
        memset(fixture.bytes + start, 0xff, fixture.bitmap);
        memset(fixture.bytes + start + fixture.bitmap, value, block);
        memset(expected + i * block, value, live);
    }
    fixture.bytes[84] = 0;
    diff_seal(&fixture);
    memcpy(bytes, fixture.bytes, fixture.size);
    eof = fixture.size;
    open_block_writer(mode, block, capacity);
    check_block_contents(expected, capacity);
    uint32_t second = sw_u32(bytes + 4100);
    uint32_t last = sw_u32(bytes + 4104);
    uint64_t original_eof = eof;
    const uint64_t extent = block + fixture.bitmap + 512;
    calls_before_bad_range = calls;
    during_complete = check_bad_range;
    enqueue_discard(0, (LONGLONG)capacity + 1);
    if (kind == cancel_suffix) tail_model_observer = cancel_after_first_block;
    if (kind == deny_reservation) private_ram.deny_at = 2;
    if (kind == fail_observation) private_ram.fail_end_at = 1;
    if (kind == fail_barrier) private_ram.fail_flush_at = 2;
    enqueue_discard(kind == zero_to_eof ? 17 : 0, kind == zero_to_eof ? capacity : 2 * block - 17);
    worker(&model_device);
    const NTSTATUS statuses[] = {STATUS_FILE_TOO_LARGE, kind == zero_to_eof ? STATUS_SUCCESS :
        kind == cancel_suffix ? STATUS_CANCELLED : kind == deny_reservation ? STATUS_QUOTA_EXCEEDED : STATUS_IO_DEVICE_ERROR};
    check_discard_completions(statuses);
    CHECK(!sets && !timed_wait_count && !reports && !private_ram.active);
    if (kind == zero_to_eof) {
        memset(expected + 17, 0, capacity - 17u);
        uint32_t replacement = sw_u32(bytes + 4104);
        CHECK(sw_u32(bytes + 4096) != UINT32_MAX && sw_u32(bytes + 4100) == UINT32_MAX &&
            replacement != last && replacement != UINT32_MAX && eof == original_eof + 2 * extent);
        /* The addressable suffix is zero. The last physical sector outside
         * virtual EOF retains its original bytes and presence bit. */
        size_t physical = (size_t)replacement * 512;
        CHECK((bytes[physical + block / 4096 - 1] & 1) != 0);
        CHECK(!memcmp(bytes + physical + fixture.bitmap + block - 512,
            fixture.bytes + (size_t)last * 512 + fixture.bitmap + block - 512, 512));
        if (mode == volatile_ram) {
            CHECK(private_ram.begins == 3 && private_ram.ends == 3 &&
                private_ram.append[0] == extent && !private_ram.append[1] && private_ram.append[2] == extent);
        }
    } else {
        memset(expected, 0, block);
        CHECK(sw_u32(bytes + 4096) == UINT32_MAX && sw_u32(bytes + 4100) == second &&
            sw_u32(bytes + 4104) == last && eof >= original_eof);
        if (kind != fail_barrier) CHECK(eof == original_eof);
        if (kind == cancel_suffix) CHECK(!tail_model_observer);
        if (kind == deny_reservation) CHECK(private_ram.begins == 2 && private_ram.ends == 1 &&
            !private_ram.append[0] && private_ram.append[1] == extent);
        if (kind == fail_observation) CHECK(private_ram.begins == 1 && private_ram.ends == 1 && !private_ram.append[0]);
    }
    if (kind == fail_barrier) CHECK(private_ram.begins == 2 && private_ram.ends == 2 &&
        private_ram.failed_ends == 1 && private_ram.append[1] == extent);
    else CHECK(!private_ram.failed_ends);
    if (mode != volatile_ram) CHECK(!private_ram.begins && !private_ram.ends);
    if (kind != fail_observation && kind != fail_barrier) check_block_contents(expected, capacity);
    finish_open();
    if (mode != volatile_ram) {
        open_block_writer(mode, block, capacity);
        check_block_contents(expected, capacity);
        tail_close(&writer.writable, &writer.backing);
    }
    free(expected); free(fixture.bytes);
}
static void discard_small_ram_edges(void)
{
    reset_worker();
    open_block_writer(volatile_ram, 4096, 8192);
    const NTSTATUS statuses[] = {STATUS_SUCCESS, STATUS_SUCCESS, STATUS_SUCCESS, STATUS_SUCCESS};
    enqueue_discard(7, 29);       /* Two edges in one allocation unit. */
    enqueue_discard(12, 4101);    /* Edges in distinct units. */
    enqueue_discard(0, 8192);     /* Two whole units. */
    enqueue_discard(8192, 8192);  /* Empty request at EOF. */
    worker(&model_device);
    check_discard_completions(statuses);
    CHECK(private_ram.begins == 3 && private_ram.ends == 3 && !private_ram.active &&
        private_ram.append[0] == 5120 && private_ram.append[1] == 10240 && !private_ram.append[2]);
    finish_open();
}
/* A dense three-extent source leaves exactly one legal relocation destination
 * when the middle mapping retires. The footer copy, header and BAT fill the
 * prefix. P8 must copy the last live bitmap/payload before moving the footer. */
#define RAM_RECLAIM_BLOCK (2u * VHD_MAX_REQUEST)
#define RAM_RECLAIM_CAPACITY (3u * RAM_RECLAIM_BLOCK)
#define RAM_RECLAIM_STRIDE (RAM_RECLAIM_BLOCK + 512u)
#define RAM_RECLAIM_BAT 1536u
#define RAM_RECLAIM_DATA 2048u
#define RAM_RECLAIM_SIZE (RAM_RECLAIM_DATA + 3u * RAM_RECLAIM_STRIDE + 512u)
static unsigned char *private_source;
static unsigned char *private_expected;
static void prepare_private_source(void)
{
    private_source = malloc(RAM_RECLAIM_SIZE);
    private_expected = malloc(RAM_RECLAIM_CAPACITY);
    CHECK(private_source && private_expected);
    memcpy(private_source, bytes, RAM_RECLAIM_BAT);
    test_be64(private_source + 40, RAM_RECLAIM_CAPACITY); test_be64(private_source + 48, RAM_RECLAIM_CAPACITY);
    test_be64(private_source + 528, RAM_RECLAIM_BAT); test_be32(private_source + 540, 3);
    test_be32(private_source + 544, RAM_RECLAIM_BLOCK);
    memset(private_source + RAM_RECLAIM_BAT, 0, 512);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned start = RAM_RECLAIM_DATA + i * RAM_RECLAIM_STRIDE;
        test_be32(private_source + RAM_RECLAIM_BAT + 4 * i, start / 512);
        memset(private_source + start, 0xff, 512);
        memset(private_source + start + 512, 0x41 + (int)i, RAM_RECLAIM_BLOCK);
        memset(private_expected + i * RAM_RECLAIM_BLOCK, 0x41 + (int)i, RAM_RECLAIM_BLOCK);
    }
    test_seal_header(private_source + 512); test_seal_footer(private_source);
    memcpy(private_source + RAM_RECLAIM_SIZE - 512, private_source, 512);
    memcpy(bytes, private_source, RAM_RECLAIM_SIZE);
    eof = RAM_RECLAIM_SIZE;
}
static void check_private_retirement(PIRP irp)
{
    if (irp == &irps[0]) {
        CHECK(irp->IoStatus.Status == STATUS_MEDIA_WRITE_PROTECTED && !private_ram.shrinks && eof == RAM_RECLAIM_SIZE);
        return;
    }
    if (irp != &irps[1]) return;
    CHECK(sw_u32(bytes + RAM_RECLAIM_BAT + 4) == UINT32_MAX);
    if (private_ram.fail_shrink) {
        CHECK(irp->IoStatus.Status == STATUS_IO_DEVICE_ERROR && private_ram.shrinks == 1);
        return;
    }
    CHECK(irp->IoStatus.Status == STATUS_SUCCESS);
    if (writer.backing.storage.set_length) {
        CHECK(private_ram.shrinks == 1 && eof == RAM_RECLAIM_SIZE - RAM_RECLAIM_STRIDE);
        CHECK(sw_u32(bytes + RAM_RECLAIM_BAT + 8) == (RAM_RECLAIM_DATA + RAM_RECLAIM_STRIDE) / 512);
        CHECK(!memcmp(bytes + RAM_RECLAIM_DATA + RAM_RECLAIM_STRIDE,
                      private_source + RAM_RECLAIM_DATA + 2u * RAM_RECLAIM_STRIDE, RAM_RECLAIM_STRIDE));
        CHECK(!memcmp(bytes, bytes + eof - 512, 512));
    } else {
        CHECK(!private_ram.shrinks && eof == RAM_RECLAIM_SIZE &&
            sw_u32(bytes + RAM_RECLAIM_BAT + 8) == (RAM_RECLAIM_DATA + 2u * RAM_RECLAIM_STRIDE) / 512);
    }
    memset(private_expected + RAM_RECLAIM_BLOCK, 0, RAM_RECLAIM_BLOCK);
    check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
}
static void reclaim_private_copy(enum backing_mode mode, BOOLEAN zero_write, BOOLEAN fail, BOOLEAN full_quota)
{
    reset_worker();
    prepare_private_source();
    open_block_writer(mode, RAM_RECLAIM_BLOCK, RAM_RECLAIM_CAPACITY);
    CHECK(writer.writable->dynamic.info.virtual_size == RAM_RECLAIM_CAPACITY);
    check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
    private_ram.fail_shrink = fail;
    private_ram.full_quota = full_quota;
    during_complete = check_private_retirement;

    FILE_END_OF_FILE_INFORMATION new_eof = {{RAM_RECLAIM_BLOCK}};
    enqueue_request(IRP_MJ_SET_INFORMATION, 0);
    irps[0].stack.Parameters.SetFile.FileInformationClass = FileEndOfFileInformation;
    irps[0].stack.Parameters.SetFile.Length = (ULONG)sizeof(new_eof);
    irps[0].AssociatedIrp.SystemBuffer = &new_eof;

    unsigned char *zeroes = calloc(1, RAM_RECLAIM_BLOCK);
    unsigned char marker[512];
    memset(marker, 0x97, sizeof(marker));
    CHECK(zeroes);
    if (zero_write) enqueue_write(RAM_RECLAIM_BLOCK, zeroes, RAM_RECLAIM_BLOCK);
    else enqueue_discard(RAM_RECLAIM_BLOCK, 2u * RAM_RECLAIM_BLOCK);
    if (!fail && !full_quota && mode == resizable_ram) enqueue_write(RAM_RECLAIM_BLOCK + 512, marker, (ULONG)sizeof(marker));
    worker(&model_device);
    CHECK(completed_requests == submitted && !private_ram.active && !sets && !timed_wait_count && !reports);
    CHECK(irps[0].completed == 1 && !irps[0].IoStatus.Information && irps[1].completed == 1);
    if (fail) {
        CHECK(!irps[1].IoStatus.Information && private_ram.failed_ends == 1);
        /* The lower callback failed exactly once. Even a new request which
         * fits entirely within this retained object cannot reuse the writer. */
        size_t before = calls;
        CHECK(vhd_kernel_writable_read(writer.writable, 0, marker, 1).status != VHD_OK);
        CHECK(vhd_kernel_writable_write(writer.writable, 0, marker, 1, NULL).status != VHD_OK);
        CHECK(!NT_SUCCESS(vhd_kernel_writable_flush(writer.writable)) && calls == before);
    } else {
        CHECK(irps[1].IoStatus.Information == (zero_write ? RAM_RECLAIM_BLOCK : 0));
        if (full_quota) {
            CHECK(private_ram.shrinks == 1 && !private_ram.failed_ends && private_ram.begins == 4 && private_ram.ends == 2);
            CHECK(private_ram.append[0] == VHD_DYNAMIC_IMAGE_MAX_APPEND && !private_ram.append[1] &&
                private_ram.append[2] == VHD_DYNAMIC_IMAGE_MAX_APPEND && !private_ram.append[3]);
            CHECK(snapshot_allocations == 1 && snapshot_frees == 1 && snapshot_bytes == VHD_MAX_REQUEST);
        } else if (mode == resizable_ram) {
            CHECK(irps[2].completed == 1 && irps[2].IoStatus.Status == STATUS_SUCCESS &&
                irps[2].IoStatus.Information == sizeof(marker));
            CHECK(private_ram.shrinks == 1 && !private_ram.failed_ends &&
                private_ram.ends == (zero_write ? 3u : 2u) && private_ram.begins == private_ram.ends);
            CHECK(eof > RAM_RECLAIM_SIZE - RAM_RECLAIM_STRIDE && writer.backing.handle == private_ram.original_handle);
            memcpy(private_expected + RAM_RECLAIM_BLOCK + 512, marker, sizeof(marker));
            check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
        }
    }
    finish_open();

    /* A fresh modeled preload sees the byte-identical source. */
    reset_worker();
    memcpy(bytes, private_source, RAM_RECLAIM_SIZE); eof = RAM_RECLAIM_SIZE;
    open_block_writer(mode, RAM_RECLAIM_BLOCK, RAM_RECLAIM_CAPACITY);
    for (unsigned i = 0; i < 3; ++i) memset(private_expected + i * RAM_RECLAIM_BLOCK, 0x41 + (int)i, RAM_RECLAIM_BLOCK);
    check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
    CHECK(!memcmp(private_source, bytes, RAM_RECLAIM_SIZE));
    tail_close(&writer.writable, &writer.backing);
    free(zeroes); free(private_expected); free(private_source);
    private_expected = private_source = NULL;
}
/* The native model's W callback runs after the zero-aware planner inspected
 * the buffer and immediately before the ordinary payload publication. */
static void change_original_mdl(char event_kind)
{
    if (event_kind != 'W') return;
    memset(irps[0].mdl.buffer, 0xbf, irps[0].mdl.length);
    tail_model_observer = NULL;
}
static void ram_write_snapshot(void)
{
    reset_worker();
    prepare_private_source();
    open_block_writer(resizable_ram, RAM_RECLAIM_BLOCK, RAM_RECLAIM_CAPACITY);
    unsigned char input[1024] = {0};
    memset(input + 512, 0xa7, 512);
    memcpy(private_expected, input, sizeof(input));
    size_t held = pools;
    enqueue_write(0, input, sizeof(input));
    tail_model_observer = change_original_mdl;
    worker(&model_device);
    CHECK(!tail_model_observer && input[0] == 0xbf && irps[0].completed == 1 &&
        irps[0].IoStatus.Status == STATUS_SUCCESS && irps[0].IoStatus.Information == sizeof(input));
    CHECK(snapshot_allocations == 1 && snapshot_frees == 1 && snapshot_bytes == sizeof(input) && pools == held);
    CHECK(!(bytes[RAM_RECLAIM_DATA] & 0x80) && !memcmp(bytes + RAM_RECLAIM_DATA + 512, private_expected, sizeof(input)));
    check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
    finish_open();
    free(private_expected); free(private_source); private_expected = private_source = NULL;
}
static void ram_quota_rejections(void)
{
    reset_worker();
    /* An all-zero request in the short final block goes to the ordinary writer. */
    const uint32_t capacity = 8192 - 512;
    test_be64(bytes + 40, capacity); test_be64(bytes + 48, capacity);
    test_seal_footer(bytes); memcpy(bytes + eof - 512, bytes, 512);
    open_block_writer(resizable_ram, DISCARD_BLOCK, capacity);
    size_t before = calls, held = pools;
    unsigned char zero[512] = {0}, nonzero[512] = {1};
    private_ram.full_quota = TRUE;
    fail_snapshot_at = 1;
    enqueue_write(0, zero, sizeof(zero));              /* Scratch allocation fails. */
    enqueue_write(0, nonzero, sizeof(nonzero));        /* Whole block geometry, nonzero input. */
    enqueue_write(DISCARD_BLOCK, zero, sizeof(zero));  /* Incomplete physical block at virtual EOF. */
    worker(&model_device);
    const NTSTATUS statuses[] = {STATUS_INSUFFICIENT_RESOURCES, STATUS_QUOTA_EXCEEDED, STATUS_QUOTA_EXCEEDED};
    check_discard_completions(statuses);
    CHECK(private_ram.begins == 2 && !private_ram.ends &&
        private_ram.append[0] == VHD_DYNAMIC_IMAGE_MAX_APPEND && private_ram.append[1] == VHD_DYNAMIC_IMAGE_MAX_APPEND);
    CHECK(snapshot_allocations == 3 && snapshot_frees == 2 && calls == before && pools == held);
    finish_open();

    reset_worker();
    open_block_writer(volatile_ram, DISCARD_BLOCK, 8192);
    private_ram.full_quota = TRUE;
    enqueue_write(0, zero, sizeof(zero));
    worker(&model_device);
    CHECK(irps[0].completed == 1 && irps[0].IoStatus.Status == STATUS_QUOTA_EXCEEDED && !irps[0].IoStatus.Information);
    CHECK(!snapshot_allocations && !snapshot_frees && private_ram.begins == 1 && !private_ram.ends);
    finish_open();
}
static void cancel_active_write(char event_kind)
{
    if (event_kind != 'W') return;
    irps[0].Cancel = TRUE;
    tail_model_observer = NULL;
}
static void ram_snapshot_cancel(void)
{
    reset_worker();
    prepare_private_source();
    open_block_writer(resizable_ram, RAM_RECLAIM_BLOCK, RAM_RECLAIM_CAPACITY);
    unsigned char *input = calloc(1, RAM_RECLAIM_BLOCK);
    CHECK(input);
    size_t held = pools;
    enqueue_write(0, input, RAM_RECLAIM_BLOCK);
    tail_model_observer = cancel_active_write;
    worker(&model_device);
    CHECK(!tail_model_observer && irps[0].completed == 1 && irps[0].IoStatus.Status == STATUS_CANCELLED &&
        irps[0].IoStatus.Information == VHD_MAX_REQUEST);
    CHECK(snapshot_allocations == 1 && snapshot_frees == 1 && snapshot_bytes == VHD_MAX_REQUEST && pools == held);
    memset(private_expected, 0, VHD_MAX_REQUEST);
    check_block_contents(private_expected, RAM_RECLAIM_CAPACITY);
    finish_open();
    free(input); free(private_expected); free(private_source); private_expected = private_source = NULL;
}
static void disabled(void)
{
    unsigned char data[512]; memset(data, 0x68, sizeof(data));
    vhd_fixed_info info = {0};
    reset_worker();
    CHECK(vhd_kernel_writable_open(&writer.backing, &path, 8192, FALSE, NULL, &writer.writable, &info) == STATUS_SUCCESS);
    CHECK(vhd_kernel_writable_write(writer.writable, 4096, data, sizeof(data), NULL).status == VHD_OK);
    uint64_t before = eof;
    enqueue_request(IRP_MJ_FILE_SYSTEM_CONTROL, 4096);
    worker(&model_device);
    CHECK(irps[0].completed == 1 && irps[0].IoStatus.Status == STATUS_SUCCESS && !sets && !reports &&
        !timed_wait_count && eof == before);
    finish_open();
}
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
enum { HOST_BLOCK = 4096, HOST_STRIDE = 4608, HOST_CAPACITY = 14336 };
static void host_fixture(void)
{
    reset_worker();
    memset(bytes + 1536, 0, 2048 + 7 * HOST_STRIDE + 512 - 1536);
    test_be32(bytes + 8, 2);
    test_be64(bytes + 40, HOST_CAPACITY);
    test_be64(bytes + 48, HOST_CAPACITY);
    test_be64(bytes + 528, 1536);
    test_be32(bytes + 540, 4);
    test_seal_header(bytes + 512);
    test_seal_footer(bytes);
    const uint32_t slots[] = {6, UINT32_MAX, 4, 5};
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t slot = slots[i];
        uint32_t start = 2048 + slot * HOST_STRIDE;
        test_be32(bytes + 1536 + i * 4, slot == UINT32_MAX ? UINT32_MAX : start / 512);
        if (slot != UINT32_MAX) {
            bytes[start] = 0xff;
            memset(bytes + start + 512, (int)(0x40 + i), i == 3 ? HOST_CAPACITY - 3 * HOST_BLOCK : HOST_BLOCK);
        }
    }
    eof = 2048 + 7 * HOST_STRIDE + 512;
    memcpy(bytes + eof - 512, bytes, 512);
    fixture_allocation = eof + 4096;
}

static void host_open(BOOLEAN enabled)
{
    vhd_fixed_info info = {0};
    CHECK(vhd_kernel_writable_open(&writer.backing, &path, HOST_CAPACITY, FALSE,
        enabled ? &worker_token : NULL, &writer.writable, &info) == STATUS_SUCCESS);
    CHECK(info.virtual_size == HOST_CAPACITY && vhd_kernel_writable_host_reclaim(writer.writable) == enabled);
    CHECK(!writer.backing.shrink_enabled && !sets);
    writer.image.info = info;
}

static void host_expected(unsigned char *out)
{
    memset(out, 0x40, HOST_BLOCK);
    memset(out + HOST_BLOCK, 0, HOST_BLOCK);
    memset(out + 2 * HOST_BLOCK, 0x42, HOST_BLOCK);
    memset(out + 3 * HOST_BLOCK, 0x43, HOST_CAPACITY - 3 * HOST_BLOCK);
}

static void host_verify(const unsigned char *expected)
{
    unsigned char got[HOST_CAPACITY];
    vhd_io_result r = vhd_kernel_writable_read(writer.writable, 0, got, sizeof(got));
    CHECK(r.status == VHD_OK && r.transferred == sizeof(got) && !memcmp(got, expected, sizeof(got)));
}

static void host_idle(void)
{
    unsigned char expected[HOST_CAPACITY];
    host_fixture();
    host_expected(expected);
    host_open(TRUE);
    host_verify(expected);
    uint64_t before = fixture_allocation;
    CHECK(queue_tail_maintenance(&model_device, &writer));
    worker(&model_device);
    CHECK(!completed_requests && timed_wait_count == 3 && reports == 3);
    CHECK(eof == 2048 + 3 * HOST_STRIDE + 512 && before - fixture_allocation == allocations_in_report);
    CHECK(sw_u32(bytes + 1536) == 4 && sw_u32(bytes + 1544) == 22 && sw_u32(bytes + 1548) == 13);
    host_verify(expected);
    finish_open();

    sets = 0;
    writer = (vhd_open){0};
    host_open(FALSE);
    host_verify(expected);
    tail_close(&writer.writable, &writer.backing);
}

static void host_logical(BOOLEAN enabled)
{
    unsigned char expected[HOST_CAPACITY], zeros[HOST_BLOCK] = {0}, live = 0x9a;
    host_fixture();
    host_expected(expected);
    host_open(enabled);
    uint64_t initial = eof;
    CHECK(vhd_kernel_writable_write(writer.writable, 0, &live, 1, NULL).status == VHD_OK && eof == initial);
    expected[0] = live;
    CHECK(vhd_kernel_writable_write(writer.writable, HOST_BLOCK, zeros, HOST_BLOCK, NULL).status == VHD_OK);
    CHECK(eof == initial && sw_u32(bytes + 1540) == UINT32_MAX);
    enqueue_write(HOST_BLOCK - 2, zeros, 6);
    enqueue_write(0, zeros, HOST_BLOCK - 2);
    enqueue_write(3 * HOST_BLOCK, zeros, HOST_CAPACITY - 3 * HOST_BLOCK);
    memset(expected, 0, HOST_BLOCK);
    memset(expected + 3 * HOST_BLOCK, 0, HOST_CAPACITY - 3 * HOST_BLOCK);
    worker(&model_device);
    for (size_t i = 0; i < 3; ++i) CHECK(irps[i].IoStatus.Status == STATUS_SUCCESS);
    if (enabled) {
        CHECK(sw_u32(bytes + 1536) == UINT32_MAX && sw_u32(bytes + 1548) == UINT32_MAX &&
            eof == 2048 + HOST_STRIDE + 512);
        CHECK(allocation_sets != 0 && allocations_in_report != 0);
    } else {
        CHECK(!sets && !timed_wait_count && eof == initial + 3 * (HOST_STRIDE + 512));
    }
    host_verify(expected);
    uint64_t previous = eof;
    CHECK(vhd_kernel_writable_write(writer.writable, HOST_BLOCK + 23, &live, 1, NULL).status == VHD_OK);
    uint64_t grown = eof;
    CHECK(grown == previous + HOST_STRIDE + 512);
    CHECK(vhd_kernel_writable_write(writer.writable, HOST_BLOCK + 513, &live, 1, NULL).status == VHD_OK &&
          eof == grown);
    expected[HOST_BLOCK + 23] = expected[HOST_BLOCK + 513] = live;
    host_verify(expected);
    finish_open();
}

static void host_lifetime(void)
{
    host_fixture();
    host_open(TRUE);
    vhd_open second = {0};
    CHECK(queue_tail_maintenance(&model_device, &writer));
    CHECK(!queue_tail_maintenance(&model_device, &writer));
    CHECK(queue_tail_maintenance(&model_device, &second));
    clock_now += VHD_TAIL_DELAY;
    LARGE_INTEGER timeout;
    CHECK(take_tail_maintenance(&model_device, &timeout) == &writer);
    active_cleanup = &writer;
    cleanup(&model_device, &fixture_object, &writer);
    CHECK(writer.requests.references == 0 && writer.tail_link.Flink == NULL);
    CHECK(take_tail_maintenance(&model_device, &timeout) == &second);
    ExReleaseRundownProtection(&second.requests);
    cleanup(&model_device, &fixture_object, &second);
    CHECK(second.requests.references == 0);
    tail_close(&writer.writable, &writer.backing);
}

static void change_host_mdl_during_plan(char event_kind)
{
    if (event_kind != 'R') return;
    memset(irps[0].mdl.buffer, 0xbf, irps[0].mdl.length);
    tail_model_observer = NULL;
}

static void host_write_snapshot(BOOLEAN enabled, BOOLEAN fail_allocation)
{
    unsigned char expected[HOST_CAPACITY], input[512 + HOST_BLOCK] = {0};
    unsigned char marker = 0x71;
    host_fixture();
    host_expected(expected);
    host_open(enabled);
    CHECK(vhd_kernel_writable_initialized_host(writer.writable));
    CHECK(vhd_kernel_writable_write(writer.writable, HOST_BLOCK, &marker, 1, NULL).status == VHD_OK);
    expected[HOST_BLOCK] = marker;
    memset(input, 0x79, 512);
    enqueue_write(2 * HOST_BLOCK - 512, input, sizeof(input));
    uint64_t old_eof = eof;
    size_t before = calls, held = pools;
    if (fail_allocation) {
        fail_snapshot_at = 1;
    } else {
        /* The first slice reads its live bitmap before the planner classifies
         * the following zero block. Change both portions of the original MDL. */
        tail_model_observer = change_host_mdl_during_plan;
        memcpy(expected + 2 * HOST_BLOCK - 512, input, sizeof(input));
    }
    worker(&model_device);
    CHECK(irps[0].completed == 1 && snapshot_allocations == 1 &&
        snapshot_bytes == sizeof(input) && pools == held);
    if (fail_allocation) {
        CHECK(irps[0].IoStatus.Status == STATUS_INSUFFICIENT_RESOURCES &&
            irps[0].IoStatus.Information == 0 && snapshot_frees == 0 &&
            calls == before && eof == old_eof && sw_u32(bytes + 1544) != UINT32_MAX);
    } else {
        CHECK(!tail_model_observer && input[0] == 0xbf && input[512] == 0xbf);
        CHECK(irps[0].IoStatus.Status == STATUS_SUCCESS &&
            irps[0].IoStatus.Information == sizeof(input) && snapshot_frees == 1 &&
            sw_u32(bytes + 1544) == UINT32_MAX);
        if (!enabled) CHECK(eof == old_eof && !sets && !timed_wait_count);
    }
    host_verify(expected);
    finish_open();
}

static void host_failures(void)
{
    for (unsigned mode = 0; mode < 14; ++mode) {
        host_fixture();
        host_open(TRUE);
        native_read_count = native_flush_count = 0;
        if (mode == 0) fail_read_at = 4; /* Actual relocation source. */
        if (mode >= 1 && mode <= 3) fail_flush_at = mode;
        if (mode == 4) { set_status = STATUS_IO_DEVICE_ERROR; set_effect = 1; }
        if (mode == 5) allocation_status = STATUS_IO_DEVICE_ERROR;
        if (mode == 6) allocation_eof_bad = 1;
        if (mode == 7) write_status = STATUS_IO_DEVICE_ERROR;
        if (mode == 8) fail_pool_allocation = 1;
        if (mode == 9) mapped = 2; /* A read-only section outlives its handle. */
        if (mode == 10) fixture_attributes = FILE_ATTRIBUTE_ENCRYPTED;
        if (mode == 11) { fault_write_at = 1; fault_write_prefix = 256; fault_write_status = STATUS_IO_DEVICE_ERROR; }
        if (mode == 12) { fault_write_at = 2; fault_write_prefix = 1; } /* Short BAT word. */
        if (mode == 13) { fault_write_at = 3; fault_write_prefix = 16; fault_write_status = STATUS_IO_DEVICE_ERROR; }
        vhd_kernel_deferred_tail_result r = vhd_kernel_writable_deferred_tail(writer.writable);
        fail_pool_allocation = 0;
        if (mode == 0 || mode == 8 || mode == 9 || mode == 10) {
            CHECK(r.outcome == (mode == 8 ? VHD_KERNEL_DEFERRED_TAIL_RETRYABLE : VHD_KERNEL_DEFERRED_TAIL_LIMIT));
            CHECK(!sets && !writes);
            unsigned char expected[HOST_CAPACITY];
            host_expected(expected);
            host_verify(expected);
        } else {
            CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED && !r.more_work);
            unsigned char byte;
            size_t before = calls;
            CHECK(vhd_kernel_writable_read(writer.writable, 0, &byte, 1).status == VHD_INVALID_ARGUMENT);
            CHECK(vhd_kernel_writable_flush(writer.writable) == STATUS_FILE_INVALID && calls == before);
        }
        tail_close(&writer.writable, &writer.backing);
    }
}

static void host_inventory(void)
{
    reset_worker();
    const uint64_t capacity = UINT64_C(400) * 1024 * 1024 * 1024;
    const uint32_t entries = 819200, block = 512 * 1024;
    const uint32_t stride = block + 512, data_start = 1536 + entries * 4;
    uint32_t source = data_start + 3 * stride;
    test_fixed_footer(bytes, capacity);
    test_be32(bytes + 8, 2);
    test_be64(bytes + 16, 512);
    test_be32(bytes + 60, 3);
    bytes[84] = 0;
    test_seal_footer(bytes);
    test_be64(bytes + 528, 1536);
    test_be32(bytes + 540, entries);
    test_be32(bytes + 544, block);
    test_seal_header(bytes + 512);
    memset(bytes + 1536, 0xff, entries * 4);
    test_be32(bytes + 1536 + (entries - 1) * 4, source / 512);
    memset(bytes + source, 0xff, 512);
    memset(bytes + source + 512, 0x69, block);
    eof = source + stride + 512;
    memcpy(bytes + eof - 512, bytes, 512);
    fixture_allocation = eof + 512;
    vhd_fixed_info info = {0};
    CHECK(vhd_kernel_writable_open(&writer.backing, &path, capacity, FALSE, &worker_token,
        &writer.writable, &info) == STATUS_SUCCESS);
    CHECK(vhd_kernel_writable_host_reclaim(writer.writable));
    native_read_count = 0;
    vhd_kernel_deferred_tail_result r = vhd_kernel_writable_deferred_tail(writer.writable);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_REDUCED && r.moved == 1 && !r.more_work);
    CHECK(native_read_count == 4 && r.eof_reduced_bytes == 3 * stride);
    unsigned char got = 0;
    CHECK(vhd_kernel_writable_read(writer.writable, capacity - 1, &got, 1).status == VHD_OK && got == 0x69);
    tail_close(&writer.writable, &writer.backing);
}
#endif

int main(int argc, char **argv)
{
    CHECK(argc == 2);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (strcmp(argv[1], "host_idle") == 0) host_idle();
    else if (strcmp(argv[1], "host_logical") == 0) host_logical(TRUE);
    else if (strcmp(argv[1], "host_disabled") == 0) host_logical(FALSE);
    else if (strcmp(argv[1], "host_lifetime") == 0) host_lifetime();
    else if (strcmp(argv[1], "host_failures") == 0) host_failures();
    else if (strcmp(argv[1], "host_inventory") == 0) host_inventory();
    else if (strcmp(argv[1], "host_snapshot") == 0) {
        host_write_snapshot(TRUE, FALSE);
        host_write_snapshot(FALSE, FALSE);
        host_write_snapshot(TRUE, TRUE);
        host_write_snapshot(FALSE, TRUE);
    }
    else
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
    if (strcmp(argv[1], "idle") == 0) idle();
    else if (strcmp(argv[1], "coalesce") == 0) coalesce();
    else if (strcmp(argv[1], "cleanup_pending") == 0) cleanup_pending();
    else if (strcmp(argv[1], "cleanup_active") == 0) cleanup_active();
    else if (strcmp(argv[1], "retry_backoff") == 0) retry_backoff();
    else if (strcmp(argv[1], "failure") == 0 || strcmp(argv[1], "limit") == 0) failure_or_limit(argv[1]);
#if VHD_KERNEL_MOUNTED_DISCARD
    else if (strcmp(argv[1], "discard_unaligned") == 0) discard_unaligned();
    else if (strcmp(argv[1], "discard_coalesce") == 0) discard_coalesce();
    else if (strcmp(argv[1], "discard_bounds") == 0) discard_bounds();
    else if (strcmp(argv[1], "discard_ineligible") == 0) discard_rejected(FALSE);
    else if (strcmp(argv[1], "discard_native_failure") == 0) discard_interrupted(DISCARD_NATIVE_FAILURE);
    else if (strcmp(argv[1], "discard_flush_failure") == 0) discard_interrupted(DISCARD_FLUSH_FAILURE);
    else if (strcmp(argv[1], "discard_cancel") == 0) discard_interrupted(DISCARD_CANCEL);
    else if (strcmp(argv[1], "discard_closing") == 0) discard_interrupted(DISCARD_CLOSING);
    else if (strcmp(argv[1], "discard_cleanup") == 0) discard_cleanup();
#else
    else if (strcmp(argv[1], "discard_default_off") == 0) discard_rejected(TRUE);
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
    else if (strcmp(argv[1], "write_idle") == 0) write_idle();
    else if (strcmp(argv[1], "write_balanced") == 0) write_balanced(FALSE, FALSE);
    else if (strcmp(argv[1], "write_chunked") == 0) write_balanced(TRUE, FALSE);
    else if (strcmp(argv[1], "write_chunk_failure") == 0) write_balanced(TRUE, TRUE);
    else if (strcmp(argv[1], "write_partial") == 0) write_partial();
    else if (strcmp(argv[1], "write_ineligible") == 0) write_fallback(FALSE);
    else if (strcmp(argv[1], "write_cancellation") == 0 || strcmp(argv[1], "write_native_failure") == 0 ||
             strcmp(argv[1], "write_flush_failure") == 0) write_interrupted(argv[1]);
    else if (strcmp(argv[1], "write_cleanup") == 0) write_cleanup();
#else
    else if (strcmp(argv[1], "write_default_off") == 0) write_fallback(TRUE);
#endif
    else CHECK(0);
#else
    if (strcmp(argv[1], "disabled") == 0) disabled();
    else if (strcmp(argv[1], "discard_unaligned") == 0) discard_unaligned();
    else if (strcmp(argv[1], "discard_bounds") == 0) discard_bounds();
    else if (strcmp(argv[1], "discard_sparse") == 0) discard_rejected(FALSE);
    else if (strcmp(argv[1], "discard_exclusions") == 0) discard_standard_exclusions();
    else if (strcmp(argv[1], "ram_compact_snapshot") == 0) ram_write_snapshot();
    else if (strcmp(argv[1], "ram_compact_quota_rejections") == 0) ram_quota_rejections();
    else if (strcmp(argv[1], "ram_compact_snapshot_cancel") == 0) ram_snapshot_cancel();
    else if (strcmp(argv[1], "ram_compact_full_quota") == 0) reclaim_private_copy(resizable_ram, TRUE, FALSE, TRUE);
    else if (strcmp(argv[1], "ram_compact_zero") == 0) reclaim_private_copy(resizable_ram, FALSE, FALSE, FALSE);
    else if (strcmp(argv[1], "ram_compact_write") == 0) reclaim_private_copy(resizable_ram, TRUE, FALSE, FALSE);
    else if (strcmp(argv[1], "ram_compact_failure") == 0) reclaim_private_copy(resizable_ram, FALSE, TRUE, FALSE);
    else if (strcmp(argv[1], "ram_compact_guards") == 0) {
        reclaim_private_copy(ordinary_host, FALSE, FALSE, FALSE);
        reclaim_private_copy(volatile_ram, FALSE, FALSE, FALSE);
    }
    else if (strcmp(argv[1], "discard_host_blocks") == 0) {
        discard_large_blocks(ordinary_host, 2 * VHD_MAX_REQUEST, zero_to_eof);
        discard_large_blocks(explicit_host, 4 * VHD_MAX_REQUEST, zero_to_eof);
    } else if (strcmp(argv[1], "discard_ram_blocks") == 0) {
        discard_large_blocks(volatile_ram, 2 * VHD_MAX_REQUEST, zero_to_eof);
        discard_large_blocks(volatile_ram, 4 * VHD_MAX_REQUEST, zero_to_eof);
    } else if (strcmp(argv[1], "discard_block_interruptions") == 0) {
        discard_large_blocks(ordinary_host, 4 * VHD_MAX_REQUEST, cancel_suffix);
        discard_large_blocks(volatile_ram, 2 * VHD_MAX_REQUEST, deny_reservation);
        discard_large_blocks(volatile_ram, 4 * VHD_MAX_REQUEST, fail_observation);
        discard_large_blocks(volatile_ram, 2 * VHD_MAX_REQUEST, fail_barrier);
    } else if (strcmp(argv[1], "discard_ram_edges") == 0) discard_small_ram_edges();
    else if (strcmp(argv[1], "discard_native_failure") == 0) discard_interrupted(DISCARD_NATIVE_FAILURE);
    else if (strcmp(argv[1], "discard_flush_failure") == 0) discard_interrupted(DISCARD_FLUSH_FAILURE);
    else if (strcmp(argv[1], "discard_cancel") == 0) discard_interrupted(DISCARD_CANCEL);
    else if (strcmp(argv[1], "discard_closing") == 0) discard_interrupted(DISCARD_CLOSING);
    else CHECK(0);
#endif
    puts("PASS: production deferred-tail worker/cleanup with controlled NT and real writer/compaction");
    return 0;
}
