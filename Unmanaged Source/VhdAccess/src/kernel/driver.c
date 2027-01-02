/* Independent file-like VhdAccess adapter. Mapping stays in the common engine. */
#include <ntifs.h>
#include <wdmsec.h>
#include "storage_kernel.h"
#include "readonly_image.h"
#include "chain_kernel.h"
#include "writable_kernel.h"
#include "awealloc_kernel.h"
#include "image_limits.h"

#define VHD_MAX_OPENS 32
#define VHD_MAX_QUEUED 64
#define VHD_MAX_VIRTUAL VHD_CLASSIC_MAX_VIRTUAL
#if VHD_KERNEL_DEFERRED_MAINTENANCE
#define VHD_TAIL_DELAY (250ULL * 10000)
#define VHD_TAIL_MAX_RETRIES 2u
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
#define VHD_TAIL_CONTINUE_DELAY (20ULL * 10000)
#endif
_Static_assert(((FSCTL_SET_ZERO_DATA >> 14) & 3u) == FILE_WRITE_ACCESS,
               "ZERO requires per-handle write access at the I/O manager");
#if VHD_KERNEL_EXTENDED_ZERO
_Static_assert(VHD_MAX_REQUEST == VHD_ZERO_CONTROL_MAX_REQUEST &&
               (VHD_MAX_REQUEST & (VHD_MAX_REQUEST - 1u)) == 0,
               "Mounted discard splits on the admitted power-of-two block grid");
#endif

typedef struct vhd_open {
    EX_RUNDOWN_REF requests;
    volatile LONG closing;
    vhd_kernel_storage backing;
    vhd_ro_image image;
    vhd_kernel_chain *chain;
    vhd_kernel_writable *writable;
    vhd_ram_instance *ram;
    UNICODE_STRING name;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    LIST_ENTRY tail_link; /* NULL Flink when not queued. */
    ULONGLONG tail_due;
    unsigned tail_retries;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN tail_continuing;
#endif
#endif
#if VHD_KERNEL_TAIL_QUALIFICATION
    uint8_t qualification_id[16];
    BOOLEAN qualification;
#endif
} vhd_open;

typedef struct vhd_device {
    vhd_ram_manager ram;
    IO_CSQ csq;
    KSPIN_LOCK lock;
    LIST_ENTRY queue;
    LIST_ENTRY creates;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    LIST_ENTRY tail_queue;
#endif
    KEVENT ready;
#if VHD_KERNEL_TAIL_QUALIFICATION || VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    KEVENT qualification_ready; /* Published worker identity. */
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN host_reclaim_enabled;
#endif
    EX_RUNDOWN_REF requests;
    HANDLE worker;
    PKTHREAD worker_thread;
    volatile LONG stopping, opens, queued;
} vhd_device;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_UNLOAD unload;
static DRIVER_DISPATCH dispatch;
static IO_CSQ_INSERT_IRP csq_insert;
static IO_CSQ_REMOVE_IRP csq_remove;
static IO_CSQ_PEEK_NEXT_IRP csq_peek;
static IO_CSQ_ACQUIRE_LOCK csq_lock;
static IO_CSQ_RELEASE_LOCK csq_unlock;
static IO_CSQ_COMPLETE_CANCELED_IRP csq_cancel;
static KSTART_ROUTINE worker;

typedef struct create_guard {
    LIST_ENTRY link;
    PKTHREAD thread;
} create_guard;

/* Reject recursive filtered paths/DOS aliases before another backing open.
 * This does not change the filesystem's TopLevelIrp or the caller's token. */
static NTSTATUS guarded_create(vhd_device *, PIO_STACK_LOCATION);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static BOOLEAN
queue_tail_maintenance(vhd_device *, vhd_open *);
#endif
#if VHD_KERNEL_TAIL_QUALIFICATION
static NTSTATUS enqueue(vhd_device *, vhd_open *, PIRP);
static NTSTATUS copy_result(PIRP, const void *, ULONG, ULONG);
#include "tail_qualification_driver.h"
#endif

static NTSTATUS complete(PIRP irp, NTSTATUS status, ULONG_PTR information)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = information;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

/* Called once by CSQ cancellation OR by the worker/cleanup after dequeue.
 * DriverContext[3] belongs to IO_CSQ and is never used by this driver. */
static void complete_queued(vhd_device *device, PIRP irp, NTSTATUS status, ULONG_PTR information)
{
    vhd_open *file = irp->Tail.Overlay.DriverContext[0];
    InterlockedDecrement(&device->queued);
    ExReleaseRundownProtection(&file->requests);
    ExReleaseRundownProtection(&device->requests);
    (void)complete(irp, status, information);
}

static void csq_insert(PIO_CSQ csq, PIRP irp)
{
    vhd_device *device = CONTAINING_RECORD(csq, vhd_device, csq);
    InsertTailList(&device->queue, &irp->Tail.Overlay.ListEntry);
}
static void csq_remove(PIO_CSQ csq, PIRP irp)
{
    UNREFERENCED_PARAMETER(csq);
    RemoveEntryList(&irp->Tail.Overlay.ListEntry);
}
static PIRP csq_peek(PIO_CSQ csq, PIRP previous, void *context)
{
    vhd_device *device = CONTAINING_RECORD(csq, vhd_device, csq);
    LIST_ENTRY *entry = previous == NULL ? device->queue.Flink : previous->Tail.Overlay.ListEntry.Flink;
    while (entry != &device->queue) {
        PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
        if (context == NULL || IoGetCurrentIrpStackLocation(irp)->FileObject == context) return irp;
        entry = entry->Flink;
    }
    return NULL;
}
static void csq_lock(PIO_CSQ csq, PKIRQL old)
{
    vhd_device *device = CONTAINING_RECORD(csq, vhd_device, csq);
    KeAcquireSpinLock(&device->lock, old);
}
static void csq_unlock(PIO_CSQ csq, KIRQL old)
{
    vhd_device *device = CONTAINING_RECORD(csq, vhd_device, csq);
    KeReleaseSpinLock(&device->lock, old);
}
static void csq_cancel(PIO_CSQ csq, PIRP irp)
{
    complete_queued(CONTAINING_RECORD(csq, vhd_device, csq), irp, STATUS_CANCELLED, 0);
}

static NTSTATUS create(vhd_device *device, PIO_STACK_LOCATION stack)
{
    vhd_open *file;
    NTSTATUS status = STATUS_SUCCESS;
    ACCESS_MASK desired = stack->Parameters.Create.SecurityContext->DesiredAccess;
    PACCESS_STATE access = stack->Parameters.Create.SecurityContext->AccessState;
    ULONG options = stack->Parameters.Create.Options;
    UNICODE_STRING name = stack->FileObject->FileName;
    UNICODE_STRING writable = RTL_CONSTANT_STRING(L"\\Writable\\");
    BOOLEAN explicit_writable = RtlPrefixUnicodeString(&writable, &name, TRUE);
    BOOLEAN writing = explicit_writable;
    BOOLEAN ram_path = FALSE;
#if VHD_KERNEL_TAIL_QUALIFICATION
    uint8_t qualification_id[16] = {0};
    size_t qualification_skip = 0;
    int qualification = vhd_tq_parse_name((const uint16_t *)name.Buffer,
        name.Length / sizeof(WCHAR), &qualification_skip, qualification_id);
    if (qualification < 0 || (qualification && name.Length % sizeof(WCHAR))) return STATUS_OBJECT_NAME_INVALID;
    if (qualification) {
        status = tq_authorize();
        if (!NT_SUCCESS(status)) return status;
        if (!KeReadStateEvent(&device->qualification_ready)) return STATUS_DEVICE_NOT_READY;
        KeMemoryBarrier(); /* Observe worker identity published before event signal. */
        if (device->worker_thread == NULL) return STATUS_DEVICE_NOT_READY;
        name.Buffer += qualification_skip;
        name.Length = (USHORT)(name.Length - qualification_skip * sizeof(WCHAR));
        name.MaximumLength = name.Length;
        writing = TRUE;
    }
#endif
    const ACCESS_MASK modifying = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
        FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED;
    /* MAXIMUM_ALLOWED is not explicit data-write intent, even if the I/O
     * manager has already resolved it into specific granted rights. Never
     * modify AccessState or manufacture a handle grant. */
    if ((desired | access->OriginalDesiredAccess | access->RemainingDesiredAccess) & MAXIMUM_ALLOWED)
        return STATUS_NOT_SUPPORTED;
    RtlMapGenericMask(&desired, IoGetFileObjectGenericMapping());
#if VHD_KERNEL_TAIL_QUALIFICATION
    if (qualification && (desired & (DELETE | WRITE_DAC | WRITE_OWNER))) return STATUS_NOT_SUPPORTED;
#endif
    if (!writing && (desired & modifying)) {
        if (!(desired & FILE_READ_DATA) || !(desired & FILE_WRITE_DATA)) return STATUS_MEDIA_WRITE_PROTECTED;
        writing = TRUE;
    }
    if (writing) {
        /* The explicit namespace OR an ordinary data-read/data-write CREATE
         * acknowledges mutation of this selected leaf with no descendants to
         * preserve. Exclusive ownership cannot discover dormant children.
         * Eligible ordinary differencing writes reuse the protected leaf
         * profile; ancestors are never authorized by this acknowledgement.
         * No read-handle upgrade. */
        if (!(desired & FILE_READ_DATA) || !(desired & FILE_WRITE_DATA)) return STATUS_ACCESS_DENIED;
        if (explicit_writable && (desired & (DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_ALL)))
            return STATUS_NOT_SUPPORTED;
        if (options & (FILE_OPEN_BY_FILE_ID | FILE_OPEN_REQUIRING_OPLOCK | FILE_RESERVE_OPFILTER))
            return STATUS_NOT_SUPPORTED;
        if (explicit_writable) {
            name.Buffer += writable.Length / sizeof(WCHAR) - 1;
            name.Length = (USHORT)(name.Length - writable.Length + sizeof(WCHAR));
            name.MaximumLength = name.Length;
            if (name.Length <= sizeof(WCHAR)) return STATUS_OBJECT_NAME_INVALID;
        }
    }
    if ((options >> 24) != FILE_OPEN || options & FILE_DELETE_ON_CLOSE) return STATUS_MEDIA_WRITE_PROTECTED;
    if (stack->Parameters.Create.EaLength != 0 || options & FILE_DIRECTORY_FILE) return STATUS_NOT_SUPPORTED;
    if (name.Length % sizeof(WCHAR) != 0 || name.Length > 32766) return STATUS_OBJECT_NAME_INVALID;
    for (USHORT i = 0; i < name.Length / sizeof(WCHAR); ++i)
        if (name.Buffer[i] == 0) return STATUS_OBJECT_NAME_INVALID;
    if (name.Length != 0 && !(name.Length == sizeof(WCHAR) && name.Buffer[0] == L'\\')) {
        UNICODE_STRING prefix = RTL_CONSTANT_STRING(L"\\??\\");
        UNICODE_STRING native = RTL_CONSTANT_STRING(L"\\Device\\");
        UNICODE_STRING ram = RTL_CONSTANT_STRING(L"\\??\\AWEAlloc\\");
        UNICODE_STRING ram_device = RTL_CONSTANT_STRING(L"\\??\\AWEAlloc");
        if (!RtlPrefixUnicodeString(&prefix, &name, TRUE) && !RtlPrefixUnicodeString(&native, &name, TRUE))
            return STATUS_OBJECT_PATH_SYNTAX_BAD;
        ram_path = RtlPrefixUnicodeString(&ram, &name, TRUE);
        if (RtlPrefixUnicodeString(&ram_device, &name, TRUE) && !ram_path) return STATUS_NOT_SUPPORTED;
    }
    if (InterlockedIncrement(&device->opens) > VHD_MAX_OPENS) {
        InterlockedDecrement(&device->opens); return STATUS_INSUFFICIENT_RESOURCES;
    }
    file = ExAllocatePoolZero(NonPagedPoolNx, sizeof(*file), VHD_POOL_TAG);
    if (file == NULL) { InterlockedDecrement(&device->opens); return STATUS_INSUFFICIENT_RESOURCES; }
    ExInitializeRundownProtection(&file->requests);
    if (name.Length != 0 && !(name.Length == sizeof(WCHAR) && name.Buffer[0] == L'\\')) {
        vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
        file->name.Buffer = ExAllocatePoolZero(PagedPool, name.Length, VHD_POOL_TAG);
        if (file->name.Buffer == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; goto failed; }
        file->name.Length = file->name.MaximumLength = name.Length;
        RtlCopyMemory(file->name.Buffer, name.Buffer, name.Length);
        /* Still in CREATE's caller context. The worker never opens a pathname. */
        if (ram_path) {
            UNICODE_STRING source = file->name;
            vhd_kernel_storage *source_file = NULL;
            vhd_ro_member member = {0};
            vhd_ro_chain_host host = {0};
            source.Buffer += 12; /* Remove \??\AWEAlloc; leave the source's \??\ prefix. */
            source.Length = (USHORT)(source.Length - 12 * sizeof(WCHAR)); source.MaximumLength = source.Length;
            status = vhd_kernel_chain_acquire_source(&file->backing, &source, &file->chain,
                &source_file, &member, &host);
            if (!NT_SUCCESS(status)) goto failed;
            status = vhd_ram_open(&device->ram, &file->backing, source_file, writing, VHD_MAX_VIRTUAL, &file->ram);
            if (!NT_SUCCESS(status)) goto failed;
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
            /* Only the writable type-3 preload can acquire this capability.
             * The sparse writer snapshots the descriptor at admission. */
            if (writing) (void)vhd_ram_enable_resize(file->ram);
#endif
            member.storage = &file->backing.storage; /* Keep original source identity for cycle discovery. */
            if (writing) status = vhd_kernel_writable_open_ram(&file->backing, VHD_MAX_VIRTUAL,
                device->ram.budget.limit, &file->chain, &member, &host, &file->writable, &file->image.info);
            else {
                vhd_status result = vhd_ro_image_open(&file->image, &file->backing.storage,
                    &allocator, VHD_MAX_VIRTUAL);
                if (result == VHD_NOT_SUPPORTED)
                    status = vhd_kernel_chain_bind_read(file->chain, &member, VHD_MAX_VIRTUAL, &file->image.info);
                else {
                    status = vhd_kernel_chain_status(file->chain, result);
                    if (NT_SUCCESS(status)) vhd_kernel_chain_close(&file->chain);
                }
            }
        } else if (writing) {
#if VHD_KERNEL_TAIL_QUALIFICATION
            if (qualification) {
                status = vhd_kernel_writable_open_tail(&file->backing, &file->name,
                    VHD_TQ_CAPACITY, device->worker_thread, &file->writable, &file->image.info);
                if (NT_SUCCESS(status)) status = vhd_kernel_writable_tail_fixture(file->writable, qualification_id);
                if (NT_SUCCESS(status)) {
                    RtlCopyMemory(file->qualification_id, qualification_id, sizeof(qualification_id));
                    file->qualification = TRUE;
                }
            } else
#endif
            {
                PKTHREAD tail_worker = NULL;
#if VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
                if (
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
                    device->host_reclaim_enabled &&
#endif
                    KeReadStateEvent(&device->qualification_ready)) {
                    KeMemoryBarrier();
                    tail_worker = device->worker_thread;
                }
#endif
                status = vhd_kernel_writable_open(&file->backing, &file->name,
                    VHD_MAX_VIRTUAL, explicit_writable, tail_worker, &file->writable, &file->image.info);
            }
        } else {
            status = vhd_kernel_open_readonly(&file->backing, &file->name, stack->Parameters.Create.ShareAccess,
                VHD_MAX_VIRTUAL, &file->chain, &file->image);
        }
        if (!NT_SUCCESS(status)) goto failed;
    }
    /* Separate open-lifetime protection survives the CREATE IRP's completion. */
    if (!ExAcquireRundownProtection(&device->requests)) { status = STATUS_DELETE_PENDING; goto failed; }
    stack->FileObject->FsContext = file;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (vhd_kernel_writable_host_reclaim(file->writable))
        (void)queue_tail_maintenance(device, file);
#endif
    return STATUS_SUCCESS;
failed:
    vhd_kernel_writable_close(&file->writable);
    vhd_kernel_chain_close(&file->chain);
    vhd_ro_image_close(&file->image);
    vhd_ram_close(&file->ram);
    vhd_kernel_storage_close(&file->backing);
    if (file->name.Buffer != NULL) ExFreePoolWithTag(file->name.Buffer, VHD_POOL_TAG);
    ExFreePoolWithTag(file, VHD_POOL_TAG);
    InterlockedDecrement(&device->opens);
    return status;
}

static NTSTATUS guarded_create(vhd_device *device, PIO_STACK_LOCATION stack)
{
    create_guard guard;
    SECURITY_SUBJECT_CONTEXT current;
    PSECURITY_SUBJECT_CONTEXT origin = &stack->Parameters.Create.SecurityContext->AccessState->SubjectSecurityContext;
    BOOLEAN same_subject;
    KIRQL old;
    NTSTATUS status;
    /* A filter may defer CREATE to another thread. Do not turn that into a
     * system-context open: this initial adapter admits only the exact captured
     * subject. No token is substituted or elevated on a caller's thread. */
    SeCaptureSubjectContext(&current);
    same_subject = current.ClientToken == origin->ClientToken && current.PrimaryToken == origin->PrimaryToken &&
        (current.ClientToken == NULL || current.ImpersonationLevel == origin->ImpersonationLevel);
    SeReleaseSubjectContext(&current);
    if (!same_subject) return STATUS_ACCESS_DENIED;
    guard.thread = KeGetCurrentThread();
    KeAcquireSpinLock(&device->lock, &old);
    for (LIST_ENTRY *p = device->creates.Flink; p != &device->creates; p = p->Flink) {
        if (CONTAINING_RECORD(p, create_guard, link)->thread == guard.thread) {
            KeReleaseSpinLock(&device->lock, old);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
    InsertTailList(&device->creates, &guard.link);
    KeReleaseSpinLock(&device->lock, old);
    status = create(device, stack);
    KeAcquireSpinLock(&device->lock, &old);
    RemoveEntryList(&guard.link);
    KeReleaseSpinLock(&device->lock, old);
    return status;
}

#if VHD_KERNEL_DEFERRED_MAINTENANCE
/* CREATE has published the open lifetime, or the worker holds a request
 * reference. A queued pass owns one file rundown reference. */
static BOOLEAN queue_tail_maintenance(vhd_device *device, vhd_open *file)
{
    KIRQL old;
    BOOLEAN queued = FALSE;
    KeAcquireSpinLock(&device->lock, &old);
    if (!file->closing && file->tail_link.Flink == NULL &&
        ExAcquireRundownProtection(&file->requests)) {
        ULONGLONG delay = VHD_TAIL_DELAY << file->tail_retries;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        if (file->tail_continuing) delay = VHD_TAIL_CONTINUE_DELAY;
#endif
        file->tail_due = KeQueryInterruptTime() + delay;
        InsertTailList(&device->tail_queue, &file->tail_link);
        queued = TRUE;
    }
    KeReleaseSpinLock(&device->lock, old);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    /* Initial discovery can be queued from CREATE while the worker sleeps. */
    if (queued) KeSetEvent(&device->ready, IO_NO_INCREMENT, FALSE);
#endif
    return queued;
}

static void cancel_tail_maintenance(vhd_device *device, vhd_open *file)
{
    KIRQL old;
    BOOLEAN queued;
    KeAcquireSpinLock(&device->lock, &old);
    InterlockedExchange(&file->closing, 1);
    queued = file->tail_link.Flink != NULL;
    if (queued) {
        RemoveEntryList(&file->tail_link);
        file->tail_link.Flink = NULL;
    }
    KeReleaseSpinLock(&device->lock, old);
    if (queued) ExReleaseRundownProtection(&file->requests);
}

/* Share the queue lock with CLEANUP. Dequeue is the start boundary; cleanup
 * cancels only still-linked work and waits for a dequeued pass to drain. */
static vhd_open *take_tail_maintenance(vhd_device *device, LARGE_INTEGER *timeout)
{
    KIRQL old;
    vhd_open *first = NULL;
    timeout->QuadPart = 0;
    KeAcquireSpinLock(&device->lock, &old);
    /* At most one entry for each of the VHD_MAX_OPENS open files. */
    for (LIST_ENTRY *p = device->tail_queue.Flink; p != &device->tail_queue; p = p->Flink) {
        vhd_open *file = CONTAINING_RECORD(p, vhd_open, tail_link);
        if (first == NULL || file->tail_due < first->tail_due) first = file;
    }
    if (first != NULL) {
        ULONGLONG now = KeQueryInterruptTime();
        if (first->tail_due <= now) {
            RemoveEntryList(&first->tail_link);
            first->tail_link.Flink = NULL;
        } else {
            timeout->QuadPart = -(LONGLONG)(first->tail_due - now);
            first = NULL;
        }
    }
    KeReleaseSpinLock(&device->lock, old);
    return first;
}

static void run_tail_maintenance(vhd_device *device, vhd_open *file)
{
    vhd_kernel_deferred_tail_result result = vhd_kernel_writable_deferred_tail(file->writable);
    BOOLEAN retry = FALSE;
    if (result.outcome == VHD_KERNEL_DEFERRED_TAIL_RETRYABLE &&
        file->tail_retries < VHD_TAIL_MAX_RETRIES) {
        ++file->tail_retries;
        retry = queue_tail_maintenance(device, file);
    }
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (result.more_work) {
        file->tail_retries = 0;
        file->tail_continuing = TRUE;
        retry = queue_tail_maintenance(device, file);
        file->tail_continuing = FALSE;
    }
    if (result.outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED || result.outcome == VHD_KERNEL_DEFERRED_TAIL_LIMIT ||
        result.outcome == VHD_KERNEL_DEFERRED_TAIL_RETRYABLE || result.eof_reduced_bytes)
#endif
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,
        result.outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED ? DPFLTR_ERROR_LEVEL : DPFLTR_INFO_LEVEL,
        "VhdAccess deferred tail: outcome=%u status=0x%08lx check=%u condition=%u effect=%u eof=%I64u allocation=%I64u retry=%u"
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        " moved=%Iu"
#endif
        " image=%wZ\n",
        (unsigned)result.outcome, (unsigned long)result.status, (unsigned)result.check,
        (unsigned)result.condition, (unsigned)result.effect_attempted,
        result.eof_reduced_bytes, result.allocation_reduced_bytes,
        (unsigned)retry,
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        result.moved,
#endif
        &file->name);
    if (!retry) file->tail_retries = 0;
    ExReleaseRundownProtection(&file->requests);
}
#endif

static void cleanup(vhd_device *device, PFILE_OBJECT object, vhd_open *file)
{
    PIRP irp;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    cancel_tail_maintenance(device, file);
#else
    InterlockedExchange(&file->closing, 1);
#endif
    while ((irp = IoCsqRemoveNextIrp(&device->csq, object)) != NULL)
        complete_queued(device, irp, STATUS_CANCELLED, 0);
    /* Active synchronous backing I/O retains the IRP/MDL until completion.
     * Cancellation cannot release its memory or close the handle prematurely. */
    ExWaitForRundownProtectionRelease(&file->requests);
    /* CLEANUP finishes before final CLOSE calls this helper again. Publish
     * completed rundown only after all holders drain: later waits return
     * immediately and new acquisitions remain blocked. */
    ExRundownCompleted(&file->requests);
}

static NTSTATUS copy_result(PIRP irp, const void *source, ULONG required, ULONG supplied)
{
    if (supplied < required) return STATUS_INFO_LENGTH_MISMATCH;
    if (required != 0 && irp->AssociatedIrp.SystemBuffer == NULL) return STATUS_INVALID_USER_BUFFER;
    RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, source, required);
    irp->IoStatus.Information = required;
    return STATUS_SUCCESS;
}

static NTSTATUS query(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack)
{
    ULONG length = stack->Parameters.QueryFile.Length;
    void *buffer = irp->AssociatedIrp.SystemBuffer;
    IO_STATUS_BLOCK io = {0};
    NTSTATUS status;
    if (file->backing.handle == NULL) return STATUS_INVALID_DEVICE_REQUEST;
    switch (stack->Parameters.QueryFile.FileInformationClass) {
    case FileStandardInformation: {
        FILE_STANDARD_INFORMATION info;
        RtlZeroMemory(&info, sizeof(info));
        info.AllocationSize.QuadPart = info.EndOfFile.QuadPart = (LONGLONG)file->image.info.virtual_size;
        info.NumberOfLinks = 1;
        return copy_result(irp, &info, sizeof(info), length);
    }
    case FilePositionInformation: {
        FILE_POSITION_INFORMATION info = {stack->FileObject->CurrentByteOffset};
        return copy_result(irp, &info, sizeof(info), length);
    }
    case FileAlignmentInformation: {
        FILE_ALIGNMENT_INFORMATION info = {FILE_BYTE_ALIGNMENT};
        return copy_result(irp, &info, sizeof(info), length);
    }
    case FileNameInformation: {
        FILE_NAME_INFORMATION *info = buffer;
        ULONG copied;
        if (length < (ULONG)FIELD_OFFSET(FILE_NAME_INFORMATION, FileName)) return STATUS_INFO_LENGTH_MISMATCH;
        if (info == NULL) return STATUS_INVALID_USER_BUFFER;
        copied = length - FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
        if (copied > file->name.Length) copied = file->name.Length;
        copied &= ~(ULONG)1;
        info->FileNameLength = file->name.Length;
        RtlCopyMemory(info->FileName, file->name.Buffer, copied);
        irp->IoStatus.Information = FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + copied;
        return copied == file->name.Length ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
    }
    case FileBasicInformation: {
        FILE_BASIC_INFORMATION info;
        RtlZeroMemory(&info, sizeof(info));
        status = ZwQueryInformationFile(file->backing.handle, &io, &info, sizeof(info), FileBasicInformation);
        if (!NT_SUCCESS(status)) return status;
        if (file->writable == NULL)
            info.FileAttributes = (info.FileAttributes & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_READONLY;
        return copy_result(irp, &info, sizeof(info), length);
    }
    case FileNetworkOpenInformation: {
        FILE_NETWORK_OPEN_INFORMATION info;
        RtlZeroMemory(&info, sizeof(info));
        status = ZwQueryInformationFile(file->backing.handle, &io, &info, sizeof(info), FileNetworkOpenInformation);
        if (!NT_SUCCESS(status)) return status;
        info.AllocationSize.QuadPart = info.EndOfFile.QuadPart = (LONGLONG)file->image.info.virtual_size;
        if (file->writable == NULL)
            info.FileAttributes = (info.FileAttributes & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_READONLY;
        return copy_result(irp, &info, sizeof(info), length);
    }
    case FileInternalInformation: {
        FILE_INTERNAL_INFORMATION info;
        RtlZeroMemory(&info, sizeof(info));
        status = ZwQueryInformationFile(file->backing.handle, &io, &info, sizeof(info), FileInternalInformation);
        return NT_SUCCESS(status) ? copy_result(irp, &info, sizeof(info), length) : status;
    }
    case FileEaInformation: {
        FILE_EA_INFORMATION info;
        RtlZeroMemory(&info, sizeof(info));
        status = ZwQueryInformationFile(file->backing.handle, &io, &info, sizeof(info), FileEaInformation);
        return NT_SUCCESS(status) ? copy_result(irp, &info, sizeof(info), length) : status;
    }
    default: return STATUS_INVALID_INFO_CLASS;
    }
}

/* One queued IRP owns its original MDL and both rundown references until the
 * worker completes it once. Zero-aware HOST and private RAM writes classify and publish
 * each bounded chunk from the same stable copy.
 * BYTE alignment remains supported; a sector-aligned caller stays aligned at
 * every boundary because the internal maximum is a multiple of 512. */
_Static_assert(VHD_MAX_REQUEST != 0 && VHD_MAX_REQUEST % 512 == 0,
               "Sector-aligned internal transfers");
static NTSTATUS transfer(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack, BOOLEAN writing,
                         BOOLEAN *mapping_retired)
{
    ULONG length = writing ? stack->Parameters.Write.Length : stack->Parameters.Read.Length;
    LONGLONG offset = writing ? stack->Parameters.Write.ByteOffset.QuadPart : stack->Parameters.Read.ByteOffset.QuadPart;
    ULONG done = 0;
    UCHAR *buffer = NULL;
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    UCHAR *snapshot = NULL;
#endif
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN retired = FALSE;
    if (mapping_retired != NULL) *mapping_retired = FALSE;
    if (writing && file->writable == NULL) return STATUS_MEDIA_WRITE_PROTECTED;
    if (file->backing.handle == NULL) return STATUS_INVALID_DEVICE_REQUEST;
    if (file->ram != NULL && vhd_ram_failed(file->ram)) return STATUS_FILE_INVALID;
    if (offset == (LONGLONG)(LONG)FILE_USE_FILE_POINTER_POSITION && stack->FileObject->Flags & FO_SYNCHRONOUS_IO)
        offset = stack->FileObject->CurrentByteOffset.QuadPart;
    if (offset < 0) return STATUS_INVALID_PARAMETER; /* No append/EOF extension. */
    if ((uint64_t)length > (uint64_t)INT64_MAX - (uint64_t)offset) return STATUS_FILE_TOO_LARGE;
    /* Validate the WHOLE write before any mapping, reservation or mutation.
     * Reads keep the existing short-at-EOF / zero-byte EOF behavior. */
    if (writing && ((uint64_t)offset > file->image.info.virtual_size ||
        (uint64_t)length > file->image.info.virtual_size - (uint64_t)offset))
        return STATUS_FILE_TOO_LARGE;
    if (length != 0) {
        if (irp->MdlAddress == NULL || MmGetMdlByteCount(irp->MdlAddress) < length) return STATUS_INVALID_USER_BUFFER;
        buffer = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute |
                                              (writing ? MdlMappingNoWrite : 0));
        if (buffer == NULL) return STATUS_INSUFFICIENT_RESOURCES;
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        if (writing && (
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
            vhd_kernel_writable_initialized_host(file->writable) ||
#endif
            (file->ram != NULL && file->backing.storage.set_length != NULL))) {
            snapshot = vhd_kernel_allocate(NULL, length < VHD_MAX_REQUEST ? length : VHD_MAX_REQUEST);
            if (snapshot == NULL) return STATUS_INSUFFICIENT_RESOURCES;
        }
#endif
    }
    do {
        ULONG chunk = length - done;
        vhd_io_result io;
        if (chunk > VHD_MAX_REQUEST) chunk = VHD_MAX_REQUEST;
        /* A dequeued IRP is owned by this worker, not a cancel routine. Active
         * lower I/O finishes before the next check; CLEANUP waits for rundown.
         * Confirmed prefixes survive cancellation or a later chunk failure. */
        if (irp->Cancel || InterlockedCompareExchange(&file->closing, 0, 0)) {
            status = STATUS_CANCELLED; break;
        }
        const UCHAR *input = buffer == NULL ? NULL : buffer + done;
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        if (snapshot != NULL) {
            RtlCopyMemory(snapshot, input, chunk);
            input = snapshot;
        }
#endif
        if (writing && file->ram != NULL && chunk != 0) {
            status = vhd_ram_begin(file->ram,
                vhd_kernel_writable_sparse(file->writable) ? VHD_DYNAMIC_IMAGE_MAX_APPEND : 0);
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
            if (status == STATUS_QUOTA_EXCEEDED && snapshot != NULL) {
                size_t block = vhd_kernel_writable_mounted_discard(file->writable);
                uint64_t capacity = file->image.info.virtual_size;
                /* On complete physical blocks the zero-aware writer never
                 * appends for all-zero input. The short final block uses the
                 * ordinary writer and still needs its normal reservation. */
                if (block && (uint64_t)offset + done + chunk <= capacity - capacity % block) {
                    ULONG i = 0;
                    while (i < chunk && snapshot[i] == 0) ++i;
                    if (i == chunk) status = vhd_ram_begin(file->ram, 0);
                }
            }
#endif
            if (!NT_SUCCESS(status)) break;
        }
        if (writing) {
            BOOLEAN chunk_retired = FALSE;
            io = vhd_kernel_writable_write(file->writable, (uint64_t)offset + done,
                                           input, chunk,
                                           mapping_retired != NULL ? &chunk_retired : NULL);
            if (chunk_retired) retired = TRUE;
            /* A contradictory successful write must fail BEFORE RAM end, so
             * its reservation stays conservative and the instance is terminal. */
            if (io.transferred > chunk || (io.status == VHD_OK && io.transferred != chunk))
                io.status = VHD_IO_ERROR;
            if (file->ram != NULL && chunk != 0) {
                NTSTATUS ended = vhd_ram_end(file->ram, (BOOLEAN)(io.status == VHD_OK));
                if (io.status == VHD_OK && !NT_SUCCESS(ended)) io.status = VHD_IO_ERROR;
            }
        } else {
            io = file->writable != NULL ? vhd_kernel_writable_read(file->writable, (uint64_t)offset + done,
                    buffer == NULL ? NULL : buffer + done, chunk) :
                 file->chain != NULL ? vhd_kernel_chain_read(file->chain, (uint64_t)offset + done,
                    buffer == NULL ? NULL : buffer + done, chunk) :
                    vhd_ro_image_read(&file->image, (uint64_t)offset + done,
                    buffer == NULL ? NULL : buffer + done, chunk);
        }
        status = file->writable != NULL ? vhd_kernel_writable_status(file->writable, io.status) :
                 file->chain != NULL ? vhd_kernel_chain_status(file->chain, io.status) :
                                      vhd_kernel_status(io.status, &file->backing);
        if (io.transferred > chunk) { status = STATUS_IO_DEVICE_ERROR; break; }
        done += (ULONG)io.transferred; /* <= remaining ULONG length, checked above. */
        if (!NT_SUCCESS(status)) break;
        if (io.transferred != chunk) {
            if (writing) status = STATUS_IO_DEVICE_ERROR; /* Never acknowledge a short write. */
            break;
        }
    } while (done < length);
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (snapshot != NULL) vhd_kernel_deallocate(NULL, snapshot);
#endif
    irp->IoStatus.Information = done;
    if (stack->FileObject->Flags & FO_SYNCHRONOUS_IO)
        stack->FileObject->CurrentByteOffset.QuadPart = offset + done;
    if (!writing && NT_SUCCESS(status) && length != 0 && done == 0) return STATUS_END_OF_FILE;
    /* Each writer chunk retains its existing HOST/VOLATILE completion barrier.
     * A large write is not atomic; an error can follow a confirmed prefix. */
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    /* A subsequent cancelled/rejected chunk does not undo completed units. */
    if (mapping_retired != NULL)
#else
    if (mapping_retired != NULL && NT_SUCCESS(status) && done == length)
#endif
        *mapping_retired = retired;
    return status;
}

static NTSTATUS read(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack)
{ return transfer(file, irp, stack, FALSE, NULL); }

static NTSTATUS write(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack, BOOLEAN *mapping_retired)
{ return transfer(file, irp, stack, TRUE, mapping_retired); }

static NTSTATUS zero_data(vhd_open *file, PIRP irp, PIO_STACK_LOCATION stack
#if VHD_KERNEL_DEFERRED_MAINTENANCE
                          , BOOLEAN *schedule
#endif
                          )
{
    uint64_t offset;
    size_t length;
    size_t max_length = VHD_ZERO_CONTROL_MAX_REQUEST;
    vhd_status decoded;
    vhd_io_result io;
    if (file->writable == NULL) return STATUS_MEDIA_WRITE_PROTECTED;
#if VHD_KERNEL_EXTENDED_ZERO
    size_t block = vhd_kernel_writable_mounted_discard(file->writable);
    if (block) max_length = SIZE_MAX;
#endif
    decoded = vhd_zero_control_decode(irp->AssociatedIrp.SystemBuffer,
        stack->Parameters.FileSystemControl.InputBufferLength,
        stack->Parameters.FileSystemControl.OutputBufferLength, max_length, &offset, &length);
    if (decoded != VHD_OK) return decoded == VHD_OUT_OF_RANGE ?
        STATUS_INVALID_BUFFER_SIZE : STATUS_INVALID_PARAMETER;
#if VHD_KERNEL_EXTENDED_ZERO
    if (block && (length > VHD_ZERO_CONTROL_MAX_REQUEST || (file->ram != NULL && length != 0))) {
        uint64_t capacity = file->image.info.virtual_size;
        size_t done = 0;
        size_t grid = block > VHD_MAX_REQUEST ? block : VHD_MAX_REQUEST;
#if VHD_KERNEL_MOUNTED_DISCARD
        BOOLEAN retired = FALSE;
#endif
        /* The whole exclusive-end range must fit before any native effect.
         * AIM sends a separate FSCTL for each UNMAP descriptor. */
        if (offset > capacity || (uint64_t)length > capacity - offset)
            return STATUS_FILE_TOO_LARGE;
        while (done < length) {
            uint64_t start = offset + done;
            /* Group small blocks, but never cut through a large block except
             * at the original range boundaries. Lower I/O stays bounded. */
            size_t to_boundary = grid - (size_t)(start % grid);
            size_t chunk = length - done < to_boundary ? length - done : to_boundary;
            if (irp->Cancel || InterlockedCompareExchange(&file->closing, 0, 0))
                return STATUS_CANCELLED;
            if (file->ram != NULL) {
                /* Full standalone blocks need no append. Each distinct partial
                 * edge can stage one bitmap, one payload and one footer. */
                size_t within = (size_t)(start % block);
                size_t edges = within != 0;
                if ((start + chunk) % block && (!within || chunk > block - within)) ++edges;
                size_t bitmap = ((block / 512 + 4095) / 4096) * 512;
                NTSTATUS status = vhd_ram_begin(file->ram, edges * (block + bitmap + 512));
                if (!NT_SUCCESS(status)) return status;
            }
#if VHD_KERNEL_MOUNTED_DISCARD || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
            BOOLEAN chunk_retired = FALSE;
            io = vhd_kernel_writable_zero(file->writable, start, chunk, &chunk_retired);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
            if (chunk_retired) *schedule = TRUE;
#else
            if (chunk_retired) retired = TRUE;
#endif
#else
            io = vhd_kernel_writable_zero(file->writable, start, chunk, NULL);
#endif
            if (file->ram != NULL) {
                NTSTATUS ended = vhd_ram_end(file->ram, (BOOLEAN)(io.status == VHD_OK && io.transferred == chunk));
                if (io.status == VHD_OK && !NT_SUCCESS(ended)) return ended;
            }
            if (io.status != VHD_OK) return vhd_kernel_writable_status(file->writable, io.status);
            if (io.transferred != chunk) return STATUS_IO_DEVICE_ERROR;
            done += chunk;
        }
        /* Each chunk used its existing flush contract. This FSCTL has no
         * output, even on partial progress. */
#if VHD_KERNEL_MOUNTED_DISCARD
        *schedule = (BOOLEAN)(retired && !irp->Cancel &&
            !InterlockedCompareExchange(&file->closing, 0, 0));
#endif
        return STATUS_SUCCESS;
    }
#endif
    if (file->ram != NULL && length != 0) {
        NTSTATUS status = vhd_ram_begin(file->ram, vhd_kernel_writable_sparse(file->writable) ? VHD_DYNAMIC_IMAGE_MAX_APPEND : 0);
        if (!NT_SUCCESS(status)) return status;
    }
#if VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN mapping_removed;
    io = vhd_kernel_writable_zero(file->writable, offset, length, &mapping_removed);
#else
    io = vhd_kernel_writable_zero(file->writable, offset, length, NULL);
#endif
    if (file->ram != NULL && length != 0) {
        NTSTATUS status = vhd_ram_end(file->ram, (BOOLEAN)(io.status == VHD_OK));
        if (io.status == VHD_OK && !NT_SUCCESS(status)) io.status = VHD_IO_ERROR;
    }
#if VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    /* ZERO has finished. Do not start optional maintenance after cancellation
     * or CLEANUP. The deferred path takes its own rundown reference. */
    if (io.status == VHD_OK && mapping_removed && !irp->Cancel &&
        !InterlockedCompareExchange(&file->closing, 0, 0)) {
#if VHD_KERNEL_DEFERRED_MAINTENANCE
        *schedule = TRUE;
#else
        return vhd_kernel_writable_trim_after_zero(file->writable);
#endif
    }
#endif
    /* No output payload. Logical prefix progress is not an output byte count.
     * Errors can retain effects; close is not rollback or recovery. */
    return vhd_kernel_writable_status(file->writable, io.status);
}

static void worker(void *context)
{
    vhd_device *device = context;
    device->worker_thread = KeGetCurrentThread();
#if VHD_KERNEL_TAIL_QUALIFICATION || VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    KeSetEvent(&device->qualification_ready, IO_NO_INCREMENT, FALSE);
#endif
    for (;;) {
        PIRP irp;
#if !VHD_KERNEL_DEFERRED_MAINTENANCE
        (void)KeWaitForSingleObject(&device->ready, Executive, KernelMode, FALSE, NULL);
        while ((irp = IoCsqRemoveNextIrp(&device->csq, NULL)) != NULL) {
#else
        /* Give a queued foreground request a turn before each bounded tail
         * pass. Check due work between IRPs even on a continuously busy queue. */
        irp = IoCsqRemoveNextIrp(&device->csq, NULL);
        if (irp != NULL) {
            BOOLEAN schedule = FALSE;
#endif
            PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
            vhd_open *file = irp->Tail.Overlay.DriverContext[0];
            NTSTATUS status = STATUS_CANCELLED;
            irp->IoStatus.Information = 0;
            /* An enqueue admitted just before CLEANUP may reach the CSQ after
             * its drain. The held rundown keeps it safe; closing must also
             * prevent that late queued request from starting a write. */
            if (!irp->Cancel && !InterlockedCompareExchange(&file->closing, 0, 0)) {
#if VHD_KERNEL_TAIL_QUALIFICATION
                /* The experimental owner also gates metadata QUERY I/O after
                 * terminal failure. Ordinary profiles retain their dispatch. */
                if (file->qualification && stack->MajorFunction != IRP_MJ_DEVICE_CONTROL &&
                    !vhd_kernel_writable_tail_healthy(file->writable)) status = STATUS_FILE_INVALID;
                else
#endif
                switch (stack->MajorFunction) {
                case IRP_MJ_DEVICE_CONTROL: {
#if VHD_KERNEL_TAIL_QUALIFICATION
                    if (stack->Parameters.DeviceIoControl.IoControlCode == VHD_TQ_CONTROL) {
                        status = tq_execute(file, irp, stack); break;
                    }
#endif
                    vhd_ram_report report;
                    status = vhd_ram_query(&device->ram, file->ram, &report);
                    if (NT_SUCCESS(status)) status = copy_result(irp, &report, sizeof(report), stack->Parameters.DeviceIoControl.OutputBufferLength);
                    break;
                }
                case IRP_MJ_READ: status = read(file, irp, stack); break;
                case IRP_MJ_WRITE:
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
                    status = write(file, irp, stack, &schedule);
                    if (schedule) (void)queue_tail_maintenance(device, file);
#elif VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
                    status = write(file, irp, stack, &schedule);
                    /* Only a fully successful, durably completed WRITE is
                     * eligible. Queue with the IRP's rundown still owned.
                     * The worker completes the IRP before taking due work. */
                    if (schedule && !irp->Cancel) (void)queue_tail_maintenance(device, file);
#else
                    status = write(file, irp, stack, NULL);
#endif
                    break;
                case IRP_MJ_FILE_SYSTEM_CONTROL:
#if VHD_KERNEL_DEFERRED_MAINTENANCE
                    status = zero_data(file, irp, stack, &schedule);
                    if (schedule) (void)queue_tail_maintenance(device, file);
#else
                    status = zero_data(file, irp, stack);
#endif
                    break;
                case IRP_MJ_QUERY_INFORMATION: status = query(file, irp, stack); break;
                case IRP_MJ_SET_INFORMATION:
                    status = STATUS_MEDIA_WRITE_PROTECTED;
                    if (stack->Parameters.SetFile.FileInformationClass == FilePositionInformation) {
                        status = STATUS_INFO_LENGTH_MISMATCH;
                        if (stack->Parameters.SetFile.Length >= sizeof(FILE_POSITION_INFORMATION) &&
                            irp->AssociatedIrp.SystemBuffer != NULL) {
                            FILE_POSITION_INFORMATION *position = irp->AssociatedIrp.SystemBuffer;
                            status = STATUS_INVALID_PARAMETER;
                            if (position->CurrentByteOffset.QuadPart >= 0) {
                                stack->FileObject->CurrentByteOffset = position->CurrentByteOffset;
                                status = STATUS_SUCCESS;
                            }
                        }
                    }
                    break;
                case IRP_MJ_FLUSH_BUFFERS:
                    status = file->writable == NULL ? STATUS_SUCCESS : vhd_kernel_writable_flush(file->writable);
                    break;
                default: status = STATUS_INVALID_DEVICE_REQUEST; break;
                }
            }
            complete_queued(device, irp, status, irp->IoStatus.Information);
        }
#if VHD_KERNEL_DEFERRED_MAINTENANCE
        LARGE_INTEGER timeout;
        vhd_open *tail = take_tail_maintenance(device, &timeout);
        if (tail != NULL) {
            run_tail_maintenance(device, tail);
            continue;
        }
        if (irp != NULL) continue;
        if (InterlockedCompareExchange(&device->stopping, 0, 0)) break;
        (void)KeWaitForSingleObject(&device->ready, Executive, KernelMode, FALSE,
                                    timeout.QuadPart == 0 ? NULL : &timeout);
#else
        if (InterlockedCompareExchange(&device->stopping, 0, 0)) break;
#endif
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS enqueue(vhd_device *device, vhd_open *file, PIRP irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    /* Read/write ULONG lengths are chunked by the retained-MDL worker. Keep
     * the existing information-buffer bounds and queued-request admission. */
    if ((stack->MajorFunction == IRP_MJ_QUERY_INFORMATION && stack->Parameters.QueryFile.Length > VHD_MAX_REQUEST) ||
        (stack->MajorFunction == IRP_MJ_SET_INFORMATION && stack->Parameters.SetFile.Length > VHD_MAX_REQUEST))
        return STATUS_INVALID_BUFFER_SIZE;
    if (InterlockedCompareExchange(&file->closing, 0, 0) ||
        !ExAcquireRundownProtection(&file->requests)) return STATUS_FILE_CLOSED;
    if (!ExAcquireRundownProtection(&device->requests)) {
        ExReleaseRundownProtection(&file->requests); return STATUS_DELETE_PENDING;
    }
    if (InterlockedIncrement(&device->queued) > VHD_MAX_QUEUED) {
        InterlockedDecrement(&device->queued);
        ExReleaseRundownProtection(&file->requests);
        ExReleaseRundownProtection(&device->requests);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->Tail.Overlay.DriverContext[0] = file;
    IoMarkIrpPending(irp);
    IoCsqInsertIrp(&device->csq, irp, NULL);
    /* The dispatch rundown reference keeps device alive even if CSQ already
     * completed a cancelled IRP. Never access irp after insertion. */
    KeSetEvent(&device->ready, IO_NO_INCREMENT, FALSE);
    return STATUS_PENDING;
}

static NTSTATUS dispatch(PDEVICE_OBJECT object, PIRP irp)
{
    vhd_device *device = object->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    vhd_open *file = stack->FileObject == NULL ? NULL : stack->FileObject->FsContext;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    if (!ExAcquireRundownProtection(&device->requests)) return complete(irp, STATUS_DELETE_PENDING, 0);
    switch (stack->MajorFunction) {
    case IRP_MJ_CREATE:
        if (stack->FileObject == NULL || stack->Parameters.Create.SecurityContext == NULL ||
            stack->Parameters.Create.SecurityContext->AccessState == NULL)
            status = STATUS_INVALID_PARAMETER;
        else if (KeGetCurrentThread() == device->worker_thread) status = STATUS_INVALID_DEVICE_STATE;
        else status = KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled() ?
                          guarded_create(device, stack) : STATUS_INVALID_DEVICE_STATE;
        if (NT_SUCCESS(status)) information = FILE_OPENED;
        break;
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        status = STATUS_SUCCESS;
        if (file != NULL) {
            /* I/O-manager cleanup/close callbacks run at PASSIVE_LEVEL. */
            cleanup(device, stack->FileObject, file);
            if (stack->MajorFunction == IRP_MJ_CLOSE) {
                stack->FileObject->FsContext = NULL;
                vhd_kernel_writable_close(&file->writable);
                vhd_kernel_chain_close(&file->chain);
                vhd_ro_image_close(&file->image);
                vhd_ram_close(&file->ram);
                vhd_kernel_storage_close(&file->backing);
                if (file->name.Buffer != NULL) ExFreePoolWithTag(file->name.Buffer, VHD_POOL_TAG);
                ExFreePoolWithTag(file, VHD_POOL_TAG);
                InterlockedDecrement(&device->opens);
                ExReleaseRundownProtection(&device->requests); /* Open lifetime. */
            }
        }
        break;
    case IRP_MJ_DEVICE_CONTROL:
#if VHD_KERNEL_TAIL_QUALIFICATION
        if (stack->Parameters.DeviceIoControl.IoControlCode == VHD_TQ_CONTROL) {
            status = tq_dispatch(device, file, irp, stack); break;
        }
#endif
        if (stack->Parameters.DeviceIoControl.IoControlCode != VHD_RAM_QUERY_CODE) break;
        if (stack->Parameters.DeviceIoControl.InputBufferLength != 0 ||
            stack->Parameters.DeviceIoControl.OutputBufferLength != sizeof(vhd_ram_report) ||
            irp->AssociatedIrp.SystemBuffer == NULL) { status = STATUS_INVALID_PARAMETER; break; }
        if (KeGetCurrentThread() == device->worker_thread) status = STATUS_INVALID_DEVICE_STATE;
        else status = file == NULL ? STATUS_INVALID_HANDLE : enqueue(device, file, irp);
        break;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        if (stack->MinorFunction != IRP_MN_USER_FS_REQUEST ||
            stack->Parameters.FileSystemControl.FsControlCode != FSCTL_SET_ZERO_DATA) break;
        if (file == NULL) { status = STATUS_INVALID_HANDLE; break; }
        if (file->writable == NULL) { status = STATUS_MEDIA_WRITE_PROTECTED; break; }
        /* The I/O manager enforces this exact control's FILE_WRITE_ACCESS for
         * each user handle, including reduced-rights duplicates. WriteAccess
         * in FILE_OBJECT is sharing state populated by share-access routines;
         * this adapter's CREATE does not populate it. The private writable
         * session above remains mandatory, including for kernel requests.
         * METHOD_BUFFERED supplies the I/O-manager-owned input copy. */
        if (stack->Parameters.FileSystemControl.InputBufferLength != sizeof(FILE_ZERO_DATA_INFORMATION) ||
            stack->Parameters.FileSystemControl.OutputBufferLength != 0 ||
            irp->AssociatedIrp.SystemBuffer == NULL) { status = STATUS_INVALID_PARAMETER; break; }
        if (KeGetCurrentThread() == device->worker_thread) status = STATUS_INVALID_DEVICE_STATE;
        else status = enqueue(device, file, irp);
        break;
    case IRP_MJ_WRITE:
        if (file == NULL || file->writable == NULL) { status = STATUS_MEDIA_WRITE_PROTECTED; break; }
        /* Writes share the existing serialized, cancel-safe queue. */
        /* fall through */
    case IRP_MJ_READ:
    case IRP_MJ_QUERY_INFORMATION:
    case IRP_MJ_SET_INFORMATION:
    case IRP_MJ_FLUSH_BUFFERS:
        if (KeGetCurrentThread() == device->worker_thread) status = STATUS_INVALID_DEVICE_STATE;
        else status = file == NULL ? STATUS_INVALID_HANDLE : enqueue(device, file, irp);
        break;
    default: break; /* No arbitrary FSCTL/IOCTL forwarding or successful no-ops. */
    }
    ExReleaseRundownProtection(&device->requests);
    if (status == STATUS_PENDING) return status;
    return complete(irp, status, information);
}

static void unload(PDRIVER_OBJECT driver)
{
    PDEVICE_OBJECT object = driver->DeviceObject;
    vhd_device *device = object->DeviceExtension;
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\VhdAccess");
    ExWaitForRundownProtectionRelease(&device->requests);
    InterlockedExchange(&device->stopping, 1);
    KeSetEvent(&device->ready, IO_NO_INCREMENT, FALSE);
    (void)ZwWaitForSingleObject(device->worker, FALSE, NULL);
    (void)ZwClose(device->worker);
    (void)IoDeleteSymbolicLink(&link);
    IoDeleteDevice(object);
}

#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static BOOLEAN host_reclaim_enabled(PUNICODE_STRING registry_path)
{
    UNICODE_STRING parameters = RTL_CONSTANT_STRING(L"Parameters");
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"DisableAutomaticHostReclamation");
    OBJECT_ATTRIBUTES attributes;
    HANDLE service, key;
    ULONG used = 0, disabled = 0;
    union { KEY_VALUE_PARTIAL_INFORMATION info; UCHAR bytes[32]; } value;
    InitializeObjectAttributes(&attributes, registry_path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&service, KEY_QUERY_VALUE, &attributes))) return TRUE;
    InitializeObjectAttributes(&attributes, &parameters, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, service, NULL);
    NTSTATUS status = ZwOpenKey(&key, KEY_QUERY_VALUE, &attributes);
    ZwClose(service);
    if (!NT_SUCCESS(status)) return TRUE;
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, &value, sizeof(value), &used);
    ZwClose(key);
    if (NT_SUCCESS(status) && value.info.Type == REG_DWORD && value.info.DataLength == sizeof(disabled) &&
        used >= FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(disabled))
        RtlCopyMemory(&disabled, value.info.Data, sizeof(disabled));
    return (BOOLEAN)(disabled == 0);
}
#endif

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry_path)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\VhdAccess");
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\VhdAccess");
    UNICODE_STRING sddl = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;WD)");
    /* Device-class identity only; no new public device-interface/control ABI. */
    static const GUID device_class = {0x97eff9c2, 0x4396, 0x44c1, {0x84,0x39,0xd5,0xdc,0x65,0x96,0xd9,0x1c}};
    PDEVICE_OBJECT object;
    vhd_device *device;
    OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    ExInitializeDriverRuntime(0);
    status = IoCreateDeviceSecure(driver, sizeof(vhd_device), &name, FILE_DEVICE_NULL,
                                   FILE_DEVICE_SECURE_OPEN, FALSE, &sddl, &device_class, &object);
    if (!NT_SUCCESS(status)) return status;
    device = object->DeviceExtension;
    vhd_ram_initialize(&device->ram, registry_path);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    device->host_reclaim_enabled = host_reclaim_enabled(registry_path);
#endif
    KeInitializeSpinLock(&device->lock);
    InitializeListHead(&device->queue);
    InitializeListHead(&device->creates);
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    InitializeListHead(&device->tail_queue);
#endif
    KeInitializeEvent(&device->ready, SynchronizationEvent, FALSE);
#if VHD_KERNEL_TAIL_QUALIFICATION || VHD_KERNEL_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    KeInitializeEvent(&device->qualification_ready, NotificationEvent, FALSE);
#endif
    ExInitializeRundownProtection(&device->requests);
    status = IoCsqInitialize(&device->csq, csq_insert, csq_remove, csq_peek, csq_lock, csq_unlock, csq_cancel);
    if (!NT_SUCCESS(status)) { IoDeleteDevice(object); return status; }
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&device->worker, SYNCHRONIZE, &attributes, NULL, NULL, worker, device);
    if (!NT_SUCCESS(status)) { IoDeleteDevice(object); return status; }
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    (void)KeWaitForSingleObject(&device->qualification_ready, Executive, KernelMode, FALSE, NULL);
#endif
    status = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&device->stopping, 1); KeSetEvent(&device->ready, IO_NO_INCREMENT, FALSE);
        (void)ZwWaitForSingleObject(device->worker, FALSE, NULL); (void)ZwClose(device->worker);
        IoDeleteDevice(object); return status;
    }
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) driver->MajorFunction[i] = dispatch;
    driver->DriverUnload = unload;
    object->Flags |= DO_DIRECT_IO;
    object->AlignmentRequirement = FILE_BYTE_ALIGNMENT;
    object->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
