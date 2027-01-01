#include "storage_kernel.h"
#include "vhd/dynamic.h"
#include "image_limits.h"

static int shrink_blocked(vhd_kernel_storage *file)
{
    if (file->shrink_failure == STATUS_SUCCESS) return 0;
    file->last_status = file->shrink_failure;
    if (file->error_sink != NULL) *file->error_sink = file->last_status;
    return 1;
}
static vhd_status shrink_failed(vhd_kernel_storage *file, NTSTATUS status, vhd_status result)
{
    if (file->shrink_failure == STATUS_SUCCESS) file->shrink_failure = status;
    file->allocation_valid = FALSE;
    (void)shrink_blocked(file);
    return result;
}
static NTSTATUS shrink_finish(vhd_kernel_storage *file, NTSTATUS status, IO_STATUS_BLOCK *io)
{
    if (status == STATUS_PENDING) {
        NTSTATUS waited = ZwWaitForSingleObject(file->handle, FALSE, NULL);
        if (waited != STATUS_SUCCESS) return STATUS_FILE_INVALID;
        status = io->Status;
    }
    return status == STATUS_PENDING ? STATUS_FILE_CORRUPT_ERROR : status;
}
static vhd_status shrink_sizes(vhd_kernel_storage *file, uint64_t expected)
{
    IO_STATUS_BLOCK io = {0};
    FILE_STANDARD_INFORMATION info = {0};
    NTSTATUS status = ZwQueryInformationFile(file->handle, &io, &info, sizeof(info),
                                             FileStandardInformation);
    status = shrink_finish(file, status, &io);
    if (!NT_SUCCESS(status)) return shrink_failed(file, status, VHD_IO_ERROR);
    if (io.Information != sizeof(info) || info.Directory || info.DeletePending ||
        info.EndOfFile.QuadPart < 0 || info.AllocationSize.QuadPart < 0 ||
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        (file->automatic_reclaim && info.AllocationSize.QuadPart < info.EndOfFile.QuadPart) ||
#endif
        (uint64_t)info.EndOfFile.QuadPart != expected)
        return shrink_failed(file, STATUS_FILE_CORRUPT_ERROR, VHD_INVALID_BACKEND);
    /* Sparse/compressed allocation may be below EOF, or retained above it.
     * A smaller EOF alone establishes no physical allocation saving. */
    file->allocation_size = (uint64_t)info.AllocationSize.QuadPart;
    file->allocation_valid = TRUE;
    file->last_status = STATUS_SUCCESS;
    if (file->error_sink != NULL) *file->error_sink = STATUS_SUCCESS;
    return VHD_OK;
}
static vhd_status set_length(void *context, uint64_t length)
{
    vhd_kernel_storage *file = context;
    IO_STATUS_BLOCK io = {0};
    FILE_END_OF_FILE_INFORMATION info;
    NTSTATUS status;
    if (shrink_blocked(file)) return VHD_IO_ERROR;
    if (!file->shrink_enabled) return VHD_NOT_SUPPORTED;
    if (length < 512 || length % 512 || length > file->write_limit || length > INT64_MAX)
        return VHD_OUT_OF_RANGE;
    if (length == file->write_limit) return VHD_OK;
    info.EndOfFile.QuadPart = (LONGLONG)length;
    file->allocation_valid = FALSE;
    /* Exactly one shortening attempt. No query, retry or repair after failure. */
    status = ZwSetInformationFile(file->handle, &io, &info, sizeof(info), FileEndOfFileInformation);
    status = shrink_finish(file, status, &io);
    if (!NT_SUCCESS(status)) return shrink_failed(file, status, VHD_IO_ERROR);
    /* Success may be observed, never assumed from a requested length. A failed
     * verification keeps the old cursor and disables every operational callback. */
    vhd_status verified = shrink_sizes(file, length);
    if (verified != VHD_OK) return verified;
    if (file->release_allocation && file->allocation_size > length) {
        FILE_ALLOCATION_INFORMATION allocation;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        uint64_t before = file->allocation_size;
#endif
        allocation.AllocationSize.QuadPart = (LONGLONG)length;
        RtlZeroMemory(&io, sizeof(io));
        file->allocation_valid = FALSE;
        /* Never request allocation below the independently confirmed EOF, or
         * request expansion. A failed request is terminal: no after-error query. */
        status = ZwSetInformationFile(file->handle, &io, &allocation,
                                      sizeof(allocation), FileAllocationInformation);
        status = shrink_finish(file, status, &io);
        if (!NT_SUCCESS(status)) return shrink_failed(file, status, VHD_IO_ERROR);
        verified = shrink_sizes(file, length);
        if (verified != VHD_OK) return verified;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
        if (file->automatic_reclaim && file->allocation_size > before)
            return shrink_failed(file, STATUS_FILE_CORRUPT_ERROR, VHD_INVALID_BACKEND);
#endif
    }
    file->write_limit = length; /* New append start; retain the physical ceiling. */
    return VHD_OK;
}

static BOOLEAN remote_io_failed(vhd_kernel_storage *file, NTSTATUS status)
{
    if (!file->remote) return FALSE;
    if (file->remote_failure == STATUS_SUCCESS && status != STATUS_SUCCESS)
        file->remote_failure = status;
    if (file->remote_failure == STATUS_SUCCESS) return FALSE;
    file->last_status = file->remote_failure;
    if (file->error_sink != NULL) *file->error_sink = file->remote_failure;
    return TRUE;
}

static vhd_io_result read_at(void *context, uint64_t offset, void *buffer, size_t length)
{
    vhd_kernel_storage *file = context;
    IO_STATUS_BLOCK io = {0};
    LARGE_INTEGER position;
    NTSTATUS status;
    if (shrink_blocked(file) || remote_io_failed(file, STATUS_SUCCESS))
        return (vhd_io_result){VHD_IO_ERROR, 0};
    if (offset > INT64_MAX || length > MAXULONG || (uint64_t)length > INT64_MAX - offset)
        return (vhd_io_result){VHD_OUT_OF_RANGE, 0};
    position.QuadPart = (LONGLONG)offset;
    status = ZwReadFile(file->handle, NULL, NULL, NULL, &io, buffer,
                        (ULONG)length, &position, NULL);
    /* No stack/buffer can leave the callback while a lower request is pending. */
    if (file->shrink_enabled) status = shrink_finish(file, status, &io);
    else if (status == STATUS_PENDING) {
        (void)ZwWaitForSingleObject(file->handle, FALSE, NULL);
        status = io.Status;
    }
    if (remote_io_failed(file, status))
        return (vhd_io_result){VHD_IO_ERROR, io.Information <= length ? (size_t)io.Information : 0};
    file->last_status = status;
    if (file->error_sink != NULL) *file->error_sink = status;
    if (status == STATUS_END_OF_FILE) return (vhd_io_result){VHD_OK, 0};
    if (io.Information > length) return (vhd_io_result){VHD_INVALID_BACKEND, 0};
    return (vhd_io_result){NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR, (size_t)io.Information};
}

static vhd_status get_length(void *context, uint64_t *length)
{
    vhd_kernel_storage *file = context;
    IO_STATUS_BLOCK io = {0};
    FILE_STANDARD_INFORMATION info = {0};
    if (shrink_blocked(file) || remote_io_failed(file, STATUS_SUCCESS)) return VHD_IO_ERROR;
    if (file->shrink_enabled) {
        vhd_status checked = shrink_sizes(file, file->write_limit);
        if (checked == VHD_OK) *length = file->write_limit;
        return checked;
    }
    NTSTATUS status = ZwQueryInformationFile(file->handle, &io, &info, sizeof(info),
                                             FileStandardInformation);
    if (file->remote && status == STATUS_SUCCESS &&
        (io.Information != sizeof(info) || info.Directory || info.DeletePending ||
         info.EndOfFile.QuadPart < 0 || (uint64_t)info.EndOfFile.QuadPart != file->write_limit))
        status = STATUS_FILE_CORRUPT_ERROR;
    if (remote_io_failed(file, status)) return VHD_IO_ERROR;
    file->last_status = status;
    if (file->error_sink != NULL) *file->error_sink = status;
    if (!NT_SUCCESS(status)) return VHD_IO_ERROR;
    if (info.EndOfFile.QuadPart < 0) return VHD_INVALID_BACKEND;
    *length = (uint64_t)info.EndOfFile.QuadPart;
    return VHD_OK;
}

static vhd_io_result write_at(void *context, uint64_t offset, const void *buffer, size_t length)
{
    vhd_kernel_storage *file = context;
    IO_STATUS_BLOCK io = {0};
    LARGE_INTEGER position;
    NTSTATUS status;
    BOOLEAN appending = (BOOLEAN)(offset == file->write_limit && file->append_ceiling != 0);
    uint64_t ceiling = appending ? file->append_ceiling : file->write_limit;
    if (shrink_blocked(file)) return (vhd_io_result){VHD_IO_ERROR, 0};
    if (offset > ceiling || (uint64_t)length > ceiling - offset ||
        offset > INT64_MAX || length > MAXULONG || (uint64_t)length > INT64_MAX - offset ||
        (offset > file->write_limit))
        return (vhd_io_result){VHD_OUT_OF_RANGE, 0};
    position.QuadPart = (LONGLONG)offset;
    if (file->shrink_enabled) file->allocation_valid = FALSE;
    status = ZwWriteFile(file->handle, NULL, NULL, NULL, &io, (void *)buffer,
                         (ULONG)length, &position, NULL);
    if (status == STATUS_PENDING) {
        (void)ZwWaitForSingleObject(file->handle, FALSE, NULL);
        status = io.Status;
    }
    file->last_status = status;
    if (io.Information > length) {
        if (file->shrink_enabled) (void)shrink_failed(file, STATUS_FILE_CORRUPT_ERROR, VHD_INVALID_BACKEND);
        return (vhd_io_result){VHD_INVALID_BACKEND, 0};
    }
    if (file->shrink_enabled && !NT_SUCCESS(status))
        (void)shrink_failed(file, status, VHD_IO_ERROR);
    if (appending && NT_SUCCESS(status)) file->write_limit += (uint64_t)io.Information;
    return (vhd_io_result){NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR, (size_t)io.Information};
}

static vhd_status flush(void *context)
{
    vhd_kernel_storage *file = context;
    IO_STATUS_BLOCK io = {0};
    if (shrink_blocked(file)) return VHD_IO_ERROR;
    /* Synchronous HOST barrier. No inferred hardware atomicity or rollback. */
    NTSTATUS status = ZwFlushBuffersFile(file->handle, &io);
    if (status == STATUS_PENDING) {
        (void)ZwWaitForSingleObject(file->handle, FALSE, NULL);
        status = io.Status;
    }
    file->last_status = status;
    if (file->shrink_enabled && !NT_SUCCESS(status))
        return shrink_failed(file, status, VHD_IO_ERROR);
    return NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR;
}

static NTSTATUS remote_caller(void)
{
    LUID logon = {0};
    BOOLEAN copy_on_open, effective_only;
    SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
    NTSTATUS status;
    PACCESS_TOKEN token = PsReferenceImpersonationToken(PsGetCurrentThread(),
        &copy_on_open, &effective_only, &level);
    if (token != NULL) {
        status = level < SecurityImpersonation ? STATUS_BAD_IMPERSONATION_LEVEL :
            SeQueryAuthenticationIdToken(token, &logon);
        PsDereferenceImpersonationToken(token);
    } else {
        token = PsReferencePrimaryToken(PsGetCurrentProcess());
        status = SeQueryAuthenticationIdToken(token, &logon);
        PsDereferencePrimaryToken(token);
    }
    if (!NT_SUCCESS(status)) return status;
    /* LSA reserves the first 1000 logon IDs, including the built-in
     * SYSTEM, service and anonymous sessions. AIM may reach us from its
     * system thread if impersonation failed. Never open a UNC there. */
    return logon.HighPart == 0 && logon.LowPart < 1000 ? STATUS_ACCESS_DENIED : STATUS_SUCCESS;
}

static NTSTATUS remote_attributes(HANDLE handle, ULONG *attributes)
{
    IO_STATUS_BLOCK io = {0};
    FILE_ATTRIBUTE_TAG_INFORMATION tag = {0};
    NTSTATUS status = ZwQueryInformationFile(handle, &io, &tag, sizeof(tag), FileAttributeTagInformation);
    if (vhd_kernel_metadata_unsupported(status)) {
        FILE_BASIC_INFORMATION basic = {0};
        io.Information = 0;
        status = ZwQueryInformationFile(handle, &io, &basic, sizeof(basic), FileBasicInformation);
        if (!NT_SUCCESS(status)) return status;
        if (status != STATUS_SUCCESS || io.Information != sizeof(basic)) return STATUS_FILE_CORRUPT_ERROR;
        *attributes = basic.FileAttributes;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) return status;
    if (status != STATUS_SUCCESS || io.Information != sizeof(tag)) return STATUS_FILE_CORRUPT_ERROR;
    *attributes = tag.FileAttributes;
    return STATUS_SUCCESS;
}

static NTSTATUS open_at(vhd_kernel_storage *file, HANDLE root,
    PUNICODE_STRING path, ULONG share_access, BOOLEAN directory, BOOLEAN writing, BOOLEAN remote)
{
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io = {0};
    FILE_STANDARD_INFORMATION standard = {0};
    FILE_FS_DEVICE_INFORMATION device = {0};
    union { FILE_FS_ATTRIBUTE_INFORMATION info; UCHAR bytes[128]; } fs = {0};
    UNICODE_STRING ntfs = RTL_CONSTANT_STRING(L"NTFS"), actual;
    BOOLEAN plain;
    const size_t fs_name_offset = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
    size_t fs_name_bytes = 0;
    NTSTATUS status;
    RtlZeroMemory(file, sizeof(*file));
    if (remote) {
        status = remote_caller();
        if (!NT_SUCCESS(status)) return status;
    }
    InitializeObjectAttributes(&attributes, path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE |
        OBJ_FORCE_ACCESS_CHECK | (remote ? OBJ_DONT_REPARSE : 0), root, NULL);
    /* Include list access on remote directories so the open participates
     * in read/delete sharing wherever the filesystem enforces it. */
    status = ZwCreateFile(&file->handle, FILE_READ_ATTRIBUTES | SYNCHRONIZE |
        (directory ? (remote ? FILE_LIST_DIRECTORY : 0) : FILE_READ_DATA) |
        (writing ? FILE_WRITE_DATA : 0),
        &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, writing ? 0 : share_access & FILE_SHARE_READ, FILE_OPEN,
        (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT,
        NULL, 0);
    if (!NT_SUCCESS(status)) return status;
    status = ObReferenceObjectByHandle(file->handle, FILE_READ_ATTRIBUTES, *IoFileObjectType,
                                       KernelMode, (void **)&file->object, NULL);
    if (!NT_SUCCESS(status)) goto failed;
    if (file->object->SectionObjectPointer != NULL &&
        MmDoesFileHaveUserWritableReferences(file->object->SectionObjectPointer)) {
        status = STATUS_SHARING_VIOLATION;
        goto failed;
    }
    io.Information = 0;
    status = ZwQueryInformationFile(file->handle, &io, &standard, sizeof(standard),
                                     FileStandardInformation);
    if (!NT_SUCCESS(status)) goto failed;
    if ((remote && (status != STATUS_SUCCESS || io.Information != sizeof(standard))) ||
        !!standard.Directory != !!directory || standard.DeletePending) {
        status = STATUS_NOT_SUPPORTED; goto failed;
    }
    if (standard.EndOfFile.QuadPart < 0) { status = STATUS_FILE_CORRUPT_ERROR; goto failed; }
    file->write_limit = (uint64_t)standard.EndOfFile.QuadPart;
    plain = (BOOLEAN)(status == STATUS_SUCCESS && io.Information == sizeof(standard) &&
        standard.AllocationSize.QuadPart >= 0);
    if (remote) {
        ULONG file_attributes = 0;
        status = remote_attributes(file->handle, &file_attributes);
        if (!NT_SUCCESS(status)) goto failed;
        if (file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) { status = STATUS_NOT_SUPPORTED; goto failed; }
    } else {
        FILE_ATTRIBUTE_TAG_INFORMATION tag = {0};
        io.Information = 0;
        status = ZwQueryInformationFile(file->handle, &io, &tag, sizeof(tag), FileAttributeTagInformation);
        if (!NT_SUCCESS(status)) goto failed;
        if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            status = STATUS_NOT_SUPPORTED; goto failed;
        }
        plain = (BOOLEAN)(plain && status == STATUS_SUCCESS && io.Information == sizeof(tag) &&
            !(tag.FileAttributes & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)));
    }
    if (!remote) {
        io.Information = 0;
        status = ZwQueryVolumeInformationFile(file->handle, &io, &device, sizeof(device),
                                               FileFsDeviceInformation);
        if (!NT_SUCCESS(status)) goto failed;
        if (device.Characteristics & FILE_REMOTE_DEVICE) {
            status = STATUS_NOT_SUPPORTED; goto failed;
        }
        plain = (BOOLEAN)(plain && status == STATUS_SUCCESS && io.Information == sizeof(device));
        io.Information = 0;
        status = ZwQueryVolumeInformationFile(file->handle, &io, &fs, sizeof(fs), FileFsAttributeInformation);
        if (!NT_SUCCESS(status)) goto failed;
        fs_name_bytes = (size_t)fs.info.FileSystemNameLength;
        if (fs_name_bytes > sizeof(fs) - fs_name_offset) {
            status = STATUS_NOT_SUPPORTED; goto failed;
        }
        actual.Buffer = fs.info.FileSystemName;
        actual.Length = actual.MaximumLength = (USHORT)fs_name_bytes;
        if (!RtlEqualUnicodeString(&actual, &ntfs, TRUE)) { status = STATUS_NOT_SUPPORTED; goto failed; }
    }
    file->remote = remote;
    file->storage.struct_size = sizeof(file->storage);
    file->storage.abi_version = VHD_STORAGE_ABI_VERSION;
    file->storage.max_transfer = VHD_MAX_REQUEST;
    file->storage.context = file;
    file->storage.read_at = read_at;
    file->storage.get_length = get_length;
    if (writing) {
        file->storage.flags = VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE;
        file->storage.flush_scope = VHD_FLUSH_HOST;
        file->storage.write_at = write_at;
        file->storage.flush = flush;
        file->exclusive_ntfs = (BOOLEAN)(!directory &&
            !(device.Characteristics & (FILE_REMOTE_DEVICE | FILE_REMOVABLE_MEDIA)));
        file->plain_file = (BOOLEAN)(file->exclusive_ntfs && plain && status == STATUS_SUCCESS &&
            io.Information <= sizeof(fs) && io.Information >= fs_name_offset + fs_name_bytes);
    }
    /* No length-change capability; read-only descriptors retain no mutators. */
    return STATUS_SUCCESS;
failed:
    vhd_kernel_storage_close(file);
    /* Only failure to acquire a pathname is absence. A query or reference
     * failure on the acquired file must not trigger locator fallback. */
    if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND ||
        status == STATUS_NO_SUCH_FILE) return STATUS_FILE_CORRUPT_ERROR;
    return status;
}

NTSTATUS vhd_kernel_storage_open_at(vhd_kernel_storage *file, HANDLE root,
    PUNICODE_STRING path, ULONG share_access, BOOLEAN directory)
{
    return open_at(file, root, path, share_access, directory, FALSE, FALSE);
}

NTSTATUS vhd_kernel_storage_open_remote_at(vhd_kernel_storage *file, HANDLE root,
    PUNICODE_STRING path, BOOLEAN directory)
{
    return open_at(file, root, path, FILE_SHARE_READ, directory, FALSE, TRUE);
}

NTSTATUS vhd_kernel_storage_open_write_at(vhd_kernel_storage *file, HANDLE root, PUNICODE_STRING path)
{
    return open_at(file, root, path, 0, FALSE, TRUE, FALSE);
}

static NTSTATUS query_plain_allocation_file(vhd_kernel_storage *file, BOOLEAN *plain)
{
    IO_STATUS_BLOCK io = {0};
    FILE_ATTRIBUTE_TAG_INFORMATION tag = {0};
    NTSTATUS status = ZwQueryInformationFile(file->handle, &io, &tag, sizeof(tag),
                                             FileAttributeTagInformation);
    status = shrink_finish(file, status, &io);
    if (!NT_SUCCESS(status)) return status;
    if (io.Information != sizeof(tag)) return STATUS_FILE_CORRUPT_ERROR;
    ULONG excluded = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (file->automatic_reclaim) excluded |= FILE_ATTRIBUTE_ENCRYPTED | FILE_ATTRIBUTE_OFFLINE;
#endif
    *plain = (BOOLEAN)!(tag.FileAttributes & excluded);
    return STATUS_SUCCESS;
}

static NTSTATUS check_plain_allocation_file(vhd_kernel_storage *file)
{
    BOOLEAN plain;
    NTSTATUS status = query_plain_allocation_file(file, &plain);
    return status == STATUS_SUCCESS && !plain ? STATUS_NOT_SUPPORTED : status;
}

#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
NTSTATUS vhd_kernel_storage_check_deferred_tail(vhd_kernel_storage *file, BOOLEAN *eligible)
{
    *eligible = FALSE;
    if (!file->handle || !file->object || !file->exclusive_ntfs ||
        !file->shrink_enabled || !file->release_allocation ||
        file->storage.context != file || file->storage.set_length != set_length ||
        file->storage.flags != (VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE | VHD_STORAGE_RESIZABLE) ||
        file->storage.flush_scope != VHD_FLUSH_HOST)
        return STATUS_FILE_INVALID;
    if (file->shrink_failure != STATUS_SUCCESS) return file->shrink_failure;
    if (file->object->SectionObjectPointer != NULL &&
        MmDoesFileHaveUserWritableReferences(file->object->SectionObjectPointer)) return STATUS_SUCCESS;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    /* A read-only file view can outlive the handle that created it. The
     * exclusive writer excludes new data handles, and a zero-length probe
     * excludes surviving sections anywhere in the stream. */
    if (file->automatic_reclaim && file->object->SectionObjectPointer != NULL &&
        !MmCanFileBeTruncated(file->object->SectionObjectPointer, NULL)) return STATUS_SUCCESS;
#endif
    /* A failed query, including STATUS_NOT_SUPPORTED, is not positive proof
     * of an ineligible file. The retained exclusive object is never reopened. */
    return query_plain_allocation_file(file, eligible);
}
#endif

static NTSTATUS check_dynamic_shrink(vhd_kernel_storage *file, uint64_t max_virtual_size,
    BOOLEAN ordinary)
{
    vhd_dynamic_reader *reader = NULL;
    vhd_dynamic_info info = {0};
    vhd_status admitted;
    vhd_dynamic_options options = {max_virtual_size, 4194304, VHD_IMAGE_MAX_BAT_ENTRIES,
        VHD_IMAGE_MAX_EXTENTS, VHD_IMAGE_WRITER_BYTES,
        {NULL, vhd_kernel_allocate, vhd_kernel_deallocate}};
    admitted = vhd_dynamic_reader_open(&file->storage, &options, &reader).status;
    if (admitted == VHD_OK) admitted = vhd_dynamic_reader_get_info(reader, &info);
    (void)vhd_dynamic_reader_close(&reader);
    if (admitted != VHD_OK) return vhd_kernel_status(admitted, file);
    if (info.footer.disk_type != 3 || info.footer.saved_state != 0 ||
        info.footer.backing_length != file->write_limit ||
        (ordinary && (!info.block_size || info.block_size > VHD_MAX_REQUEST ||
                      info.footer.virtual_size % info.block_size)))
        return STATUS_NOT_SUPPORTED;
    return vhd_kernel_status(shrink_sizes(file, info.footer.backing_length), file);
}

static void enable_dynamic_shrink(vhd_kernel_storage *file, BOOLEAN release_allocation)
{
    file->append_ceiling = VHD_IMAGE_MAX_PHYSICAL;
    file->shrink_enabled = TRUE;
    file->release_allocation = release_allocation;
    file->storage.set_length = set_length;
    file->storage.flags |= VHD_STORAGE_RESIZABLE;
}

#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
BOOLEAN vhd_kernel_storage_prepare_host_reclaim(vhd_kernel_storage *file)
{
    if (!file->plain_file || !file->handle || !file->object ||
        file->write_limit > VHD_IMAGE_MAX_PHYSICAL || file->storage.context != file ||
        file->storage.flags != (VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE) ||
        file->storage.flush_scope != VHD_FLUSH_HOST || file->storage.set_length != NULL)
        return FALSE;
    file->automatic_reclaim = TRUE;
    file->release_allocation = TRUE;
    file->storage.set_length = set_length;
    file->storage.flags |= VHD_STORAGE_RESIZABLE;
    return TRUE;
}

void vhd_kernel_storage_cancel_host_reclaim(vhd_kernel_storage *file)
{
    file->automatic_reclaim = FALSE;
    file->release_allocation = FALSE;
    file->storage.set_length = NULL;
    file->storage.flags &= ~VHD_STORAGE_RESIZABLE;
}
#endif

BOOLEAN vhd_kernel_storage_enable_ordinary_tail(vhd_kernel_storage *file, uint64_t max_virtual_size)
{
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    if (file == NULL || max_virtual_size == 0 || !file->handle || !file->object ||
        !file->exclusive_ntfs || file->write_limit > VHD_IMAGE_MAX_PHYSICAL ||
        file->storage.context != file || file->storage.flags != (VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE) ||
        file->storage.flush_scope != VHD_FLUSH_HOST || file->storage.set_length != NULL ||
        file->shrink_enabled || file->shrink_failure != STATUS_SUCCESS)
        return FALSE;
    if (file->object->SectionObjectPointer != NULL &&
        MmDoesFileHaveUserWritableReferences(file->object->SectionObjectPointer)) return FALSE;

    /* Borrow the already owned synchronous, nonalertable handle for admission.
     * The probe uses checked size completions and cannot publish its status,
     * allocation cache or descriptor changes into the ordinary owner. */
    vhd_kernel_storage probe = *file;
    probe.storage.context = &probe;
    probe.error_sink = NULL;
    probe.shrink_enabled = TRUE;
    if (!NT_SUCCESS(check_plain_allocation_file(&probe)) ||
        !NT_SUCCESS(check_dynamic_shrink(&probe, max_virtual_size, TRUE))) return FALSE;

    file->allocation_size = probe.allocation_size;
    file->allocation_valid = probe.allocation_valid;
    enable_dynamic_shrink(file, TRUE);
    return TRUE;
#else
    UNREFERENCED_PARAMETER(file);
    UNREFERENCED_PARAMETER(max_virtual_size);
    return FALSE;
#endif
}

NTSTATUS vhd_kernel_storage_open_dynamic_shrink_at(vhd_kernel_storage *file, HANDLE root,
    PUNICODE_STRING path, uint64_t max_virtual_size, uint32_t qualified_shrink)
{
    NTSTATUS status;
    if (file == NULL || path == NULL || max_virtual_size == 0) return STATUS_INVALID_PARAMETER;
    if (file->handle != NULL || file->object != NULL) return STATUS_INVALID_PARAMETER;
    if (qualified_shrink != VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1 &&
        !(VHD_KERNEL_NTFS_ALLOCATION_RELEASE &&
          qualified_shrink == VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2)) return STATUS_NOT_SUPPORTED;
    status = open_at(file, root, path, 0, FALSE, TRUE, FALSE);
    if (!NT_SUCCESS(status)) return status;
    if (!file->exclusive_ntfs || file->write_limit > VHD_IMAGE_MAX_PHYSICAL) {
        status = STATUS_NOT_SUPPORTED; goto failed;
    }
    if (qualified_shrink == VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2) {
        status = check_plain_allocation_file(file);
        if (!NT_SUCCESS(status)) goto failed;
    }
    status = check_dynamic_shrink(file, max_virtual_size, FALSE);
    if (!NT_SUCCESS(status)) goto failed;
    enable_dynamic_shrink(file, (BOOLEAN)(qualified_shrink == VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2));
    return STATUS_SUCCESS;
failed:
    vhd_kernel_storage_close(file);
    return status;
}

NTSTATUS vhd_kernel_storage_open(vhd_kernel_storage *file, PUNICODE_STRING path, ULONG share_access)
{
    return vhd_kernel_storage_open_at(file, NULL, path, share_access, FALSE);
}

void vhd_kernel_storage_close(vhd_kernel_storage *file)
{
    if (file->object != NULL) { ObDereferenceObject(file->object); file->object = NULL; }
    if (file->handle != NULL) { (void)ZwClose(file->handle); file->handle = NULL; }
}

NTSTATUS vhd_kernel_status(vhd_status status, const vhd_kernel_storage *file)
{
    switch (status) {
    case VHD_OK: return STATUS_SUCCESS;
    case VHD_INVALID_ARGUMENT: return STATUS_INVALID_PARAMETER;
    case VHD_OUT_OF_RANGE: return STATUS_FILE_TOO_LARGE;
    case VHD_READ_ONLY: return STATUS_MEDIA_WRITE_PROTECTED;
    case VHD_NOT_SUPPORTED: return STATUS_NOT_SUPPORTED;
    case VHD_NO_MEMORY: return STATUS_INSUFFICIENT_RESOURCES;
    case VHD_IO_ERROR:
        return file != NULL && !NT_SUCCESS(file->last_status) ? file->last_status : STATUS_IO_DEVICE_ERROR;
    case VHD_END_OF_FILE: /* Inside an admitted extent: premature backing EOF. */
    case VHD_NO_PROGRESS:
    case VHD_INVALID_BACKEND:
    case VHD_TRUNCATED_METADATA:
    case VHD_INVALID_METADATA: return STATUS_FILE_CORRUPT_ERROR;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

void *vhd_kernel_allocate(void *context, size_t size)
{
    UNREFERENCED_PARAMETER(context);
    return ExAllocatePoolZero(PagedPool, size, VHD_POOL_TAG);
}

void vhd_kernel_deallocate(void *context, void *allocation)
{
    UNREFERENCED_PARAMETER(context);
    ExFreePoolWithTag(allocation, VHD_POOL_TAG);
}
