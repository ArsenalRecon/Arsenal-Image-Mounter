#include "awealloc_kernel.h"
#include "metadata_io.h"
#include "dynamic_image.h"

struct vhd_ram_instance {
    vhd_ram_manager *manager;
    vhd_kernel_storage *leaf;
    uint64_t charge, source_eof, eof, allocated;
    NTSTATUS failure;
    BOOLEAN writable_dynamic;
};
_Static_assert(VHD_MAX_REQUEST <= VHD_RAM_GRANULARITY, "Bound each lower allocation to one RAM unit");

static NTSTATUS finish_io(HANDLE handle, NTSTATUS status, IO_STATUS_BLOCK *io)
{
    if (status == STATUS_PENDING) {
        NTSTATUS waited = ZwWaitForSingleObject(handle, FALSE, NULL);
        if (waited != STATUS_SUCCESS) return NT_SUCCESS(waited) ? STATUS_FILE_INVALID : waited;
        return io->Status == STATUS_PENDING ? STATUS_FILE_CORRUPT_ERROR : io->Status;
    }
    return status;
}
static NTSTATUS sizes(vhd_ram_instance *s, uint64_t *eof, uint64_t *allocated)
{
    IO_STATUS_BLOCK io = {0}; FILE_STANDARD_INFORMATION info = {0};
    NTSTATUS status = ZwQueryInformationFile(s->leaf->handle, &io, &info, sizeof(info), FileStandardInformation);
    status = finish_io(s->leaf->handle, status, &io);
    if (!NT_SUCCESS(status)) return status;
    if (io.Information != sizeof(info) || info.Directory || info.EndOfFile.QuadPart < 0 ||
        info.AllocationSize.QuadPart < info.EndOfFile.QuadPart ||
        ((uint64_t)info.AllocationSize.QuadPart % VHD_RAM_GRANULARITY) != 0)
        return STATUS_FILE_CORRUPT_ERROR;
    *eof = (uint64_t)info.EndOfFile.QuadPart; *allocated = (uint64_t)info.AllocationSize.QuadPart;
    return STATUS_SUCCESS; /* DeletePending=TRUE is normal for this private device. */
}
static BOOLEAN reserve(vhd_ram_instance *s, uint64_t wanted)
{
    KIRQL old; int ok;
    KeAcquireSpinLock(&s->manager->lock, &old);
    ok = vhd_ram_reserve(&s->manager->budget, &s->charge, wanted);
    KeReleaseSpinLock(&s->manager->lock, old);
    return (BOOLEAN)ok;
}
/* Upper operations clear last_status before dispatch. Preserve the first native
 * failure independently and restore it without touching the uncertain object. */
static BOOLEAN blocked(vhd_ram_instance *s)
{
    if (s->failure == STATUS_SUCCESS) return FALSE;
    s->leaf->last_status = s->failure;
    return TRUE;
}
static NTSTATUS observe(vhd_ram_instance *s)
{
    uint64_t eof, allocated;
    if (blocked(s)) return s->failure;
    NTSTATUS status = sizes(s, &eof, &allocated);
    if (NT_SUCCESS(status) && (allocated > s->charge || allocated < s->allocated || eof < s->eof))
        status = STATUS_FILE_CORRUPT_ERROR;
    if (NT_SUCCESS(status)) { s->eof = eof; s->allocated = allocated; }
    else { s->failure = status; s->leaf->last_status = status; }
    return status;
}
/* This callback only shortens a private, gaplessly populated lower object.
 * Appends still use the quota-checked WRITE path. An MDL can straddle EOF, so
 * credit only the actual allocation decrease seen on this same handle. */
static vhd_status shrink_at(void *context, uint64_t length)
{
    vhd_ram_instance *s = context;
    FILE_END_OF_FILE_INFORMATION info = {0};
    IO_STATUS_BLOCK io = {0};
    uint64_t eof = 0, allocated = 0;
    NTSTATUS status;
    if (blocked(s)) return VHD_IO_ERROR;
    if (length < 512 || length % 512 || length > s->eof) return VHD_OUT_OF_RANGE;
    if (length == s->eof) return VHD_OK;

    info.EndOfFile.QuadPart = (LONGLONG)length;
    status = ZwSetInformationFile(s->leaf->handle, &io, &info, sizeof(info), FileEndOfFileInformation);
    status = finish_io(s->leaf->handle, status, &io);
    if (NT_SUCCESS(status) && io.Information != 0) status = STATUS_FILE_CORRUPT_ERROR;
    if (NT_SUCCESS(status)) {
        status = sizes(s, &eof, &allocated);
        if (NT_SUCCESS(status) &&
            (eof != length || allocated > s->allocated || s->allocated > s->charge))
            status = STATUS_FILE_CORRUPT_ERROR;
        if (NT_SUCCESS(status) && !reserve(s, s->charge - (s->allocated - allocated)))
            status = STATUS_INTERNAL_ERROR;
    }
    s->leaf->last_status = status;
    if (!NT_SUCCESS(status)) {
        s->failure = status; /* No operational retry/query or refund after uncertain effects. */
        return VHD_IO_ERROR;
    }
    s->eof = eof;
    s->allocated = allocated;
    return VHD_OK;
}
BOOLEAN vhd_ram_enable_resize(vhd_ram_instance *s)
{
    if (s == NULL || !s->writable_dynamic || s->failure != STATUS_SUCCESS || s->leaf->handle == NULL)
        return FALSE;
    vhd_storage *target = &s->leaf->storage;
    if (target->context != s || target->flags != (VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE) ||
        target->flush_scope != VHD_FLUSH_VOLATILE || target->set_length != NULL)
        return FALSE;
    target->flags |= VHD_STORAGE_RESIZABLE;
    target->set_length = shrink_at;
    return TRUE;
}
static vhd_status length_at(void *context, uint64_t *length)
{
    vhd_ram_instance *s = context;
    if (!NT_SUCCESS(observe(s))) return VHD_IO_ERROR;
    *length = s->eof; return VHD_OK;
}
static vhd_io_result transfer(vhd_ram_instance *s, uint64_t offset, void *buffer, size_t n, BOOLEAN writing)
{
    IO_STATUS_BLOCK io = {0}; LARGE_INTEGER pos; NTSTATUS status; uint64_t rounded;
    if (blocked(s)) return (vhd_io_result){VHD_IO_ERROR, 0};
    if (offset > INT64_MAX || n > VHD_MAX_REQUEST || (uint64_t)n > (uint64_t)INT64_MAX - offset)
        return (vhd_io_result){VHD_OUT_OF_RANGE, 0};
    if (writing && (offset > s->eof || !vhd_ram_round(offset + n, &rounded) || rounded > s->charge))
        return (vhd_io_result){VHD_OUT_OF_RANGE, 0};
    pos.QuadPart = (LONGLONG)offset;
    status = writing ? ZwWriteFile(s->leaf->handle, NULL, NULL, NULL, &io, buffer, (ULONG)n, &pos, NULL) :
                       ZwReadFile(s->leaf->handle, NULL, NULL, NULL, &io, buffer, (ULONG)n, &pos, NULL);
    status = finish_io(s->leaf->handle, status, &io);
    if (!writing && status == STATUS_END_OF_FILE) { s->leaf->last_status = STATUS_SUCCESS; return (vhd_io_result){VHD_OK, 0}; }
    if (io.Information > n) { status = STATUS_FILE_CORRUPT_ERROR; io.Information = 0; }
    s->leaf->last_status = status;
    if (writing) {
        if (!NT_SUCCESS(status)) s->failure = status; /* No assumed rollback/refund. */
        else if (!NT_SUCCESS(observe(s))) status = s->leaf->last_status;
    }
    return (vhd_io_result){NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR, (size_t)io.Information};
}
static vhd_io_result read_at(void *c, uint64_t o, void *b, size_t n) { return transfer(c, o, b, n, FALSE); }
static vhd_io_result write_at(void *c, uint64_t o, const void *b, size_t n) { return transfer(c, o, (void *)b, n, TRUE); }
static vhd_status flush_at(void *context)
{
    vhd_ram_instance *s = context; IO_STATUS_BLOCK io = {0}; NTSTATUS status;
    if (blocked(s)) return VHD_IO_ERROR;
    status = finish_io(s->leaf->handle, ZwFlushBuffersFile(s->leaf->handle, &io), &io);
    s->leaf->last_status = status;
    if (!NT_SUCCESS(status)) s->failure = status;
    return NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR;
}

void vhd_ram_initialize(vhd_ram_manager *m, PUNICODE_STRING registry_path)
{
    PPHYSICAL_MEMORY_RANGE ranges; uint64_t physical = 0; HANDLE key = NULL, parameters = NULL;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"Parameters"), value = RTL_CONSTANT_STRING(L"AweAllocBudgetBytes");
    OBJECT_ATTRIBUTES attributes; ULONG used = 0;
    union { KEY_VALUE_PARTIAL_INFORMATION info; UCHAR bytes[64]; } data;
    KeInitializeSpinLock(&m->lock);
    m->status = STATUS_INSUFFICIENT_RESOURCES;
    ranges = MmGetPhysicalMemoryRanges();
    if (ranges == NULL) return;
    for (size_t i = 0; ranges[i].NumberOfBytes.QuadPart != 0; ++i) {
        uint64_t n = (uint64_t)ranges[i].NumberOfBytes.QuadPart;
        if (ranges[i].NumberOfBytes.QuadPart < 0 || n > (uint64_t)INT64_MAX - physical) {
            ExFreePool(ranges); m->status = STATUS_INTEGER_OVERFLOW; return;
        }
        physical += n;
    }
    ExFreePool(ranges); m->physical = physical;
    InitializeObjectAttributes(&attributes, registry_path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    m->status = ZwOpenKey(&key, KEY_QUERY_VALUE, &attributes);
    if (!NT_SUCCESS(m->status)) return;
    InitializeObjectAttributes(&attributes, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, key, NULL);
    m->status = ZwOpenKey(&parameters, KEY_QUERY_VALUE, &attributes);
    ZwClose(key);
    if (NT_SUCCESS(m->status)) {
        m->status = ZwQueryValueKey(parameters, &value, KeyValuePartialInformation, &data, sizeof(data), &used);
        ZwClose(parameters);
        if (NT_SUCCESS(m->status)) {
            m->has_override = TRUE;
            if (data.info.Type != REG_QWORD || data.info.DataLength != sizeof(uint64_t)) { m->status = STATUS_INVALID_PARAMETER; return; }
            RtlCopyMemory(&m->configured, data.info.Data, sizeof(m->configured));
        }
    }
    if (!NT_SUCCESS(m->status) && m->status != STATUS_OBJECT_NAME_NOT_FOUND && m->status != STATUS_OBJECT_PATH_NOT_FOUND) return;
    m->status = vhd_ram_policy(physical, m->has_override, m->configured, &m->budget.limit) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    DbgPrint("VhdAccess RAM budget: physical=%I64u configured=%I64u effective=%I64u status=%08X\n",
        m->physical, m->configured, m->budget.limit, (ULONG)m->status);
}

NTSTATUS vhd_ram_open(vhd_ram_manager *m, vhd_kernel_storage *leaf, vhd_kernel_storage *source,
    BOOLEAN writing, uint64_t virtual_limit, vhd_ram_instance **owner)
{
    UNICODE_STRING lower = RTL_CONSTANT_STRING(L"\\Device\\AWEAlloc");
    vhd_ram_instance *s = NULL;
    OBJECT_ATTRIBUTES attributes; IO_STATUS_BLOCK io = {0};
    uint64_t length, rounded; void *buffer = NULL; NTSTATUS status;
    { KIRQL old; KeAcquireSpinLock(&m->lock, &old); status = m->status; KeReleaseSpinLock(&m->lock, old); }
    if (!NT_SUCCESS(status)) return status;
    if (owner == NULL || *owner != NULL || source == NULL || source->handle == NULL ||
        source->storage.flags != 0) return STATUS_INVALID_PARAMETER;
    /* The budget lock raises IRQL to DISPATCH_LEVEL while accessing this instance. */
    s = ExAllocatePoolZero(NonPagedPoolNx, sizeof(*s), VHD_POOL_TAG);
    if (s != NULL) { s->manager = m; s->leaf = leaf; }
    if (s == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
    {
        vhd_status result = vhd_storage_get_length(&source->storage, &length);
        if (result != VHD_OK) { status = vhd_kernel_status(result, source); goto done; }
    }
    if (length > VHD_DYNAMIC_IMAGE_MAX_PHYSICAL) { status = STATUS_FILE_TOO_LARGE; goto done; }
    if (length < 512 || !vhd_ram_round(length, &rounded)) { status = STATUS_FILE_CORRUPT_ERROR; goto done; }
    {
        vhd_footer footer;
        vhd_status decoded = vhd_read_footer_at(&source->storage, length - 512, &footer);
        if (decoded != VHD_OK) { status = vhd_kernel_status(decoded, source); goto done; }
        if (footer.disk_type != 2 && footer.disk_type != 3 && footer.disk_type != 4) { status = STATUS_NOT_SUPPORTED; goto done; }
        if (footer.current_size == 0 || footer.current_size > virtual_limit) { status = STATUS_FILE_TOO_LARGE; goto done; }
        s->writable_dynamic = (BOOLEAN)(writing && footer.disk_type == 3);
        /* Type/capacity precheck only. The copied image's selected RO/RW engine
         * performs full admission; do not impose the RO parser's memory cap on RW. */
    }
    s->source_eof = length;
    if (!reserve(s, rounded)) { status = STATUS_QUOTA_EXCEEDED; goto done; }
    InitializeObjectAttributes(&attributes, &lower, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_FORCE_ACCESS_CHECK, NULL, NULL);
    status = ZwCreateFile(&leaf->handle, FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(status)) goto done;
    status = ObReferenceObjectByHandle(leaf->handle, FILE_READ_DATA | FILE_WRITE_DATA, *IoFileObjectType,
        KernelMode, (void **)&leaf->object, NULL);
    if (!NT_SUCCESS(status)) goto done;
    {
        uint64_t eof, allocated;
        status = sizes(s, &eof, &allocated);
        if (!NT_SUCCESS(status)) goto done;
        if (eof != 0 || allocated != 0) { status = STATUS_FILE_CORRUPT_ERROR; goto done; }
    }
    leaf->storage = (vhd_storage){sizeof(vhd_storage), VHD_STORAGE_ABI_VERSION,
        VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE, VHD_FLUSH_VOLATILE, VHD_MAX_REQUEST,
        s, read_at, write_at, flush_at, length_at, NULL};
    buffer = ExAllocatePoolZero(PagedPool, VHD_MAX_REQUEST, VHD_POOL_TAG);
    if (buffer == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
    for (uint64_t offset = 0; offset < length;) {
        size_t n = length - offset > VHD_MAX_REQUEST ? VHD_MAX_REQUEST : (size_t)(length - offset);
        vhd_io_result r = vhd_storage_read_exact(&source->storage, offset, buffer, n);
        if (r.status != VHD_OK) { status = vhd_kernel_status(r.status, source); goto done; }
        r = vhd_storage_write_exact(&leaf->storage, offset, buffer, n);
        if (r.status != VHD_OK) { status = vhd_kernel_status(r.status, leaf); goto done; }
        offset += n;
    }
    status = observe(s);
    if (!NT_SUCCESS(status) || s->eof != length || s->allocated != rounded) {
        if (NT_SUCCESS(status)) status = STATUS_FILE_CORRUPT_ERROR;
        goto done;
    }
    if (!writing) { leaf->storage.flags = 0; leaf->storage.flush_scope = VHD_FLUSH_NONE; leaf->storage.write_at = NULL; leaf->storage.flush = NULL; }
    { KIRQL old; KeAcquireSpinLock(&m->lock, &old); if (m->created != UINT64_MAX) ++m->created; KeReleaseSpinLock(&m->lock, old); }
    *owner = s; s = NULL;
done:
    if (buffer != NULL) ExFreePoolWithTag(buffer, VHD_POOL_TAG);
    if (s != NULL) vhd_ram_close(&s);
    return status;
}
NTSTATUS vhd_ram_begin(vhd_ram_instance *s, uint64_t append)
{
    uint64_t wanted;
    if (!NT_SUCCESS(observe(s))) return s->leaf->last_status;
    if (append > UINT64_MAX - s->eof || !vhd_ram_round(s->eof + append, &wanted)) return STATUS_INTEGER_OVERFLOW;
    /* The existing rounded allocation covers reusable slack. Keep reservations
     * from an unsuccessful prior operation until a successful reconciliation. */
    if (wanted < s->charge) wanted = s->charge;
    return reserve(s, wanted) ? STATUS_SUCCESS : STATUS_QUOTA_EXCEEDED;
}
NTSTATUS vhd_ram_end(vhd_ram_instance *s, BOOLEAN success)
{
    NTSTATUS status = observe(s);
    if (!NT_SUCCESS(status)) return status;
    if (!success) return STATUS_SUCCESS; /* Keep reservation; engine owns terminal/error precedence. */
    return reserve(s, s->allocated) ? STATUS_SUCCESS : STATUS_INTERNAL_ERROR;
}
BOOLEAN vhd_ram_failed(const vhd_ram_instance *s) { return (BOOLEAN)(s->failure != STATUS_SUCCESS); }
void vhd_ram_close(vhd_ram_instance **owner)
{
    vhd_ram_instance *s; BOOLEAN released = FALSE; KIRQL old;
    if (owner == NULL || *owner == NULL) return;
    s = *owner;
    if (s->leaf->handle == NULL) released = TRUE; /* No lower allocation ever attempted. */
    else {
        IO_STATUS_BLOCK io = {0}; FILE_END_OF_FILE_INFORMATION zero = {0}; uint64_t eof, allocated;
        NTSTATUS status = ZwSetInformationFile(s->leaf->handle, &io, &zero, sizeof(zero), FileEndOfFileInformation);
        status = finish_io(s->leaf->handle, status, &io);
        if (NT_SUCCESS(status) && NT_SUCCESS(sizes(s, &eof, &allocated)) && eof == 0 && allocated == 0) released = TRUE;
    }
    /* Discard/query is extra release evidence. Always perform normal CLOSE,
     * including failure, and never substitute a leaked file object for quota. */
    vhd_kernel_storage_close(s->leaf);
    KeAcquireSpinLock(&s->manager->lock, &old);
    if (released) { (void)vhd_ram_reserve(&s->manager->budget, &s->charge, 0); if (s->manager->released != UINT64_MAX) ++s->manager->released; }
    else {
        if (!vhd_ram_abandon(&s->manager->budget, &s->charge)) s->manager->status = STATUS_INTEGER_OVERFLOW;
        if (s->manager->unconfirmed != UINT64_MAX) ++s->manager->unconfirmed;
    }
    KeReleaseSpinLock(&s->manager->lock, old);
    if (!released) DbgPrint("VhdAccess: AWEAlloc release unconfirmed; normal CLOSE issued, budget retained until reload\n");
    ExFreePoolWithTag(s, VHD_POOL_TAG); *owner = NULL;
}
NTSTATUS vhd_ram_query(vhd_ram_manager *m, vhd_ram_instance *s, vhd_ram_report *r)
{
    KIRQL old; NTSTATUS status = STATUS_SUCCESS;
    RtlZeroMemory(r, sizeof(*r)); r->size = sizeof(*r); r->version = VHD_RAM_REPORT_VERSION;
    if (s != NULL) {
        status = observe(s); r->flags |= VHD_RAM_INSTANCE;
        r->source_eof = s->source_eof; r->container_eof = s->eof; r->allocation_bytes = s->allocated;
        if (s->failure != STATUS_SUCCESS) r->flags |= VHD_RAM_FAILED;
    }
    KeAcquireSpinLock(&m->lock, &old);
    if (m->has_override) r->flags |= VHD_RAM_CONFIGURED;
    r->configuration_status = m->status; r->physical_bytes = m->physical; r->configured_bytes = m->configured;
    r->effective_bytes = m->budget.limit; r->charged_bytes = m->budget.used; r->uncertain_bytes = m->budget.uncertain;
    r->created_instances = m->created; r->released_instances = m->released; r->unconfirmed_releases = m->unconfirmed;
    if (s != NULL) r->instance_charge = s->charge;
    KeReleaseSpinLock(&m->lock, old);
    return status;
}
