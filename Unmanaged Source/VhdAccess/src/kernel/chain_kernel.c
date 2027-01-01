#include "chain_kernel.h"
#include "metadata_io.h"
#include "parent_path.h"

#define MAX_PATH_COMPONENTS (2u * VHD_KERNEL_MAX_DIRECTORIES)
#define MAX_HELD_DIRECTORIES (VHD_KERNEL_MAX_DIRECTORIES + (VHD_RO_MAX_LINKS + 1u) * MAX_PATH_COMPONENTS)
#define MAX_IDENTITIES (VHD_RO_MAX_LINKS + 3u)
#define MAX_UNC_COMPONENT_CHARS 255u
#define MAX_UNC_ROOT_CHARS (2u * MAX_UNC_COMPONENT_CHARS + 3u)
static const WCHAR mup_prefix[] = {'\\', 'D', 'e', 'v', 'i', 'c', 'e', '\\', 'M', 'u', 'p'};

typedef struct held_identity {
    PDEVICE_OBJECT volume; /* Local bottom volume-device identity, referenced. */
    FILE_ID_INFORMATION id;
    UCHAR width; /* Zero when a remote directory has no usable identity. */
} held_identity;
/* A path shares a retained prefix with its reference file. Each new
 * component protects the directory entry reached from its held predecessor. */
typedef struct held_directory {
    HANDLE handle;
    held_identity identity;
    struct held_directory *parent;
    USHORT depth, root_bytes; /* The remote root name, if any, follows this node. */
    ULONG references;
} held_directory;
typedef struct held_path {
    held_directory *directory;
    held_directory *popped[MAX_PATH_COMPONENTS];
    size_t popped_count;
} held_path;
typedef struct parent_file {
    vhd_kernel_storage backing;
    held_path path;
} parent_file;
struct vhd_kernel_chain {
    vhd_kernel_storage *leaf;
    vhd_kernel_storage source; /* Owned RAM template; never moved after open. */
    const void *source_identity;
    held_path leaf_path;
    size_t directory_count, identity_count;
    held_identity identities[MAX_IDENTITIES];
    held_directory *identity_roots[MAX_IDENTITIES];
    parent_file parents[VHD_RO_MAX_LINKS + 1];
    vhd_ro_chain *reader;
    NTSTATUS last_status;
};
_Static_assert(sizeof(vhd_kernel_chain) + sizeof(held_directory) * MAX_HELD_DIRECTORIES +
               (MAX_IDENTITIES + 1u) * MAX_UNC_ROOT_CHARS * sizeof(WCHAR) <= VHD_KERNEL_CHAIN_HOST_BYTES,
               "Bound persistent and temporary resolver host inventory together");

static int lookup_missing(NTSTATUS status)
{
    return status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND ||
        status == STATUS_NO_SUCH_FILE;
}

/* FileIdInformation is preferred. A provider may expose only the standard
 * 64-bit reference and volume serial. Keep the two identity forms distinct. */
static NTSTATUS remote_identity(HANDLE handle, held_identity *result)
{
    IO_STATUS_BLOCK io = {0};
    const UCHAR zero[16] = {0};
    NTSTATUS status = ZwQueryInformationFile(handle, &io, &result->id, sizeof(result->id), FileIdInformation);
    if (status == STATUS_SUCCESS) {
        if (io.Information != sizeof(result->id)) return STATUS_FILE_CORRUPT_ERROR;
        if (RtlCompareMemory(result->id.FileId.Identifier, zero, sizeof(zero)) != sizeof(zero)) {
            result->width = 16;
            return STATUS_SUCCESS;
        }
    } else if (!vhd_kernel_metadata_unsupported(status)) {
        return NT_SUCCESS(status) ? STATUS_FILE_CORRUPT_ERROR : status;
    }

    FILE_INTERNAL_INFORMATION index = {0};
    io.Information = 0;
    status = ZwQueryInformationFile(handle, &io, &index, sizeof(index), FileInternalInformation);
    if (!NT_SUCCESS(status)) return status;
    if (status != STATUS_SUCCESS || io.Information != sizeof(index)) return STATUS_FILE_CORRUPT_ERROR;
    if (index.IndexNumber.QuadPart == 0) return STATUS_NOT_SUPPORTED;

    union { FILE_FS_VOLUME_INFORMATION info; UCHAR bytes[1024]; } volume = {0};
    io.Information = 0;
    status = ZwQueryVolumeInformationFile(handle, &io, &volume, sizeof(volume), FileFsVolumeInformation);
    result->id.VolumeSerialNumber = 0;
    if (!vhd_kernel_metadata_unsupported(status)) {
        if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) return status;
        if ((status != STATUS_SUCCESS && status != STATUS_BUFFER_OVERFLOW) ||
            io.Information < FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) ||
            io.Information > sizeof(volume)) return STATUS_FILE_CORRUPT_ERROR;
        result->id.VolumeSerialNumber = volume.info.VolumeSerialNumber;
    }
    RtlCopyMemory(result->id.FileId.Identifier, &index.IndexNumber.QuadPart, sizeof(index.IndexNumber.QuadPart));
    result->width = 8;
    return STATUS_SUCCESS;
}

static NTSTATUS identity(vhd_kernel_storage *file, held_identity *result)
{
    NTSTATUS status;
    if (file->remote) {
        status = remote_identity(file->handle, result);
        if (lookup_missing(status)) return STATUS_FILE_CORRUPT_ERROR;
        return vhd_kernel_metadata_unsupported(status) ? STATUS_NOT_SUPPORTED : status;
    }
    IO_STATUS_BLOCK io = {0};
    status = ZwQueryInformationFile(file->handle, &io, &result->id, sizeof(result->id), FileIdInformation);
    if (lookup_missing(status)) return STATUS_FILE_CORRUPT_ERROR;
    if (!NT_SUCCESS(status)) return status;
    if (status != STATUS_SUCCESS || io.Information != sizeof(result->id))
        return STATUS_FILE_CORRUPT_ERROR;
    result->width = 16;
    result->volume = IoGetDeviceAttachmentBaseRef(IoGetRelatedDeviceObject(file->object));
    return result->volume == NULL ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
}
static BOOLEAN same_local_volume(const held_identity *a, const held_identity *b)
{
    return a->volume != NULL && a->volume == b->volume && a->id.VolumeSerialNumber == b->id.VolumeSerialNumber;
}
static BOOLEAN same_id(const held_identity *a, const held_identity *b)
{
    return a->width != 0 && a->width == b->width && a->id.VolumeSerialNumber == b->id.VolumeSerialNumber &&
        RtlCompareMemory(a->id.FileId.Identifier, b->id.FileId.Identifier, a->width) == a->width;
}
static BOOLEAN same(const held_identity *a, const held_identity *b)
{
    /* A shorter or unscoped remote reference is useful for rejecting a
     * possible duplicate. It does not prove two separate opens are aliases. */
    return a->volume == b->volume &&
        (a->volume != NULL || (a->width == 16 && a->id.VolumeSerialNumber != 0)) && same_id(a, b);
}
static held_directory *remote_root(held_directory *directory)
{
    if (directory == NULL || directory->identity.volume != NULL) return NULL;
    while (directory->parent != NULL) directory = directory->parent;
    return directory;
}

static BOOLEAN same_root(const held_directory *a, const held_directory *b)
{
    if (a == b) return TRUE;
    if (a == NULL || b == NULL) return FALSE;
    UNICODE_STRING first = {a->root_bytes, a->root_bytes, (PWCHAR)(a + 1)};
    UNICODE_STRING second = {b->root_bytes, b->root_bytes, (PWCHAR)(b + 1)};
    return RtlEqualUnicodeString(&first, &second, TRUE);
}

static NTSTATUS intern(vhd_kernel_chain *s, vhd_kernel_storage *file,
    held_directory *directory, const void **token)
{
    held_identity candidate = {0};
    held_directory *root = remote_root(directory);
    NTSTATUS status = identity(file, &candidate);
    if (!NT_SUCCESS(status)) return status;
    if (root == NULL && !same_local_volume(&candidate, &directory->identity)) {
        status = STATUS_NOT_SUPPORTED;
        goto release;
    }
    for (size_t i = 0; i < s->identity_count; ++i) {
        const held_identity *previous = &s->identities[i];
        if (same(previous, &candidate) && same_root(s->identity_roots[i], root)) {
            *token = previous;
            goto release;
        }
        /* IDs establish equality on one volume within a verified scope. Equal
         * reported IDs across scopes could be aliases or colliding volumes.
         * Reject either possibility instead of deduplicating unrelated files
         * or admitting a possible ancestor of itself. */
        if ((root != NULL || s->identity_roots[i] != NULL) &&
            same_id(previous, &candidate)) {
            status = STATUS_NOT_SUPPORTED;
            goto release;
        }
    }
    if (s->identity_count == MAX_IDENTITIES) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto release;
    }
    if (root != NULL) ++root->references;
    s->identity_roots[s->identity_count] = root;
    s->identities[s->identity_count] = candidate;
    *token = &s->identities[s->identity_count++];
    return STATUS_SUCCESS;
release:
    if (candidate.volume != NULL) ObDereferenceObject(candidate.volume);
    return status;
}
static NTSTATUS check_volume_root(vhd_kernel_storage *file)
{
    IO_STATUS_BLOCK io = {0};
    FILE_NAME_INFORMATION name = {0};
    NTSTATUS status = ZwQueryInformationFile(file->handle, &io, &name, sizeof(name), FileNameInformation);
    if (status == STATUS_BUFFER_OVERFLOW || status == STATUS_BUFFER_TOO_SMALL) return STATUS_NOT_SUPPORTED;
    if (lookup_missing(status)) return STATUS_FILE_CORRUPT_ERROR;
    if (!NT_SUCCESS(status)) return status;
    /* A drive mapping to a subdirectory (for example SUBST) cannot define
     * the root of a retained volume ancestry. */
    return status == STATUS_SUCCESS && io.Information >= FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + sizeof(WCHAR) &&
        io.Information <= sizeof(name) && name.FileNameLength == sizeof(WCHAR) && name.FileName[0] == '\\'
        ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static void release_directory(vhd_kernel_chain *s, held_directory *directory)
{
    while (directory != NULL && --directory->references == 0) {
        held_directory *parent = directory->parent;
        (void)ZwClose(directory->handle);
        if (directory->identity.volume != NULL) ObDereferenceObject(directory->identity.volume);
        ExFreePoolWithTag(directory, VHD_POOL_TAG);
        --s->directory_count;
        directory = parent;
    }
}

static void release_path(vhd_kernel_chain *s, held_path *path)
{
    release_directory(s, path->directory);
    path->directory = NULL;
    while (path->popped_count != 0)
        release_directory(s, path->popped[--path->popped_count]);
}

/* Transfer the caller's prefix reference to the newly opened node on
 * success. The original prefix stays with the caller on failure. */
static NTSTATUS push_directory(vhd_kernel_chain *s, held_directory **path, PUNICODE_STRING name, BOOLEAN remote)
{
    held_directory *parent = *path;
    HANDLE root = parent != NULL ? parent->handle : NULL;
    USHORT root_bytes = remote && parent == NULL
        ? (USHORT)(name->Length - sizeof(mup_prefix) - sizeof(WCHAR)) : 0;
    vhd_kernel_storage backing = {0};
    if (s->directory_count == MAX_HELD_DIRECTORIES) return STATUS_INSUFFICIENT_RESOURCES;
    held_directory *directory = ExAllocatePoolZero(PagedPool, sizeof(*directory) + root_bytes, VHD_POOL_TAG);
    if (directory == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = remote ? vhd_kernel_storage_open_remote_at(&backing, root, name, TRUE) :
        vhd_kernel_storage_open_at(&backing, root, name, FILE_SHARE_READ, TRUE);
    if (NT_SUCCESS(status) && !remote && parent == NULL) status = check_volume_root(&backing);
    if (NT_SUCCESS(status)) {
        status = identity(&backing, &directory->identity);
        /* A retained directory handle suffices for traversal. Missing directory
         * IDs only prevent deduplicating separately opened type-4 anchors. */
        if (remote && status == STATUS_NOT_SUPPORTED) status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(status) && !remote && parent != NULL &&
        !same_local_volume(&directory->identity, &parent->identity))
        status = STATUS_NOT_SUPPORTED;
    if (NT_SUCCESS(status)) {
        /* The retained kernel handle owns the directory FILE_OBJECT. */
        directory->handle = backing.handle;
        backing.handle = NULL;
        directory->parent = parent;
        directory->depth = (USHORT)(parent != NULL ? parent->depth + 1u : 1u);
        directory->references = 1;
        directory->root_bytes = root_bytes;
        if (root_bytes != 0)
            RtlCopyMemory(directory + 1, name->Buffer + sizeof(mup_prefix) / sizeof(WCHAR), root_bytes);
        ++s->directory_count;
        *path = directory;
    } else {
        if (directory->identity.volume != NULL) ObDereferenceObject(directory->identity.volume);
        ExFreePoolWithTag(directory, VHD_POOL_TAG);
    }
    vhd_kernel_storage_close(&backing);
    return status;
}

/* Check the entire locator before touching the filesystem. A malformed
 * suffix or a root escape is terminal even if an earlier component is absent. */
static NTSTATUS check_path(const uint16_t *path, size_t chars, size_t pos, size_t depth, int locator, BOOLEAN remote)
{
    size_t start, length, components = 0;
    if (chars <= pos || chars > VHD_RO_MAX_PATH || vhd_path_separator(path[pos]) ||
        vhd_path_separator(path[chars - 1]))
        return STATUS_NOT_SUPPORTED;
    const WCHAR timewarp[] = {'@', 'G', 'M', 'T', '-'};
    UNICODE_STRING timewarp_prefix = {sizeof(timewarp), sizeof(timewarp), (PWCHAR)timewarp};
    while (vhd_path_next_component(path, chars, &pos, &start, &length)) {
        if (remote && length >= sizeof(timewarp) / sizeof(WCHAR)) {
            UNICODE_STRING prefix = {sizeof(timewarp), sizeof(timewarp), (PWCHAR)(path + start)};
            if (RtlEqualUnicodeString(&prefix, &timewarp_prefix, TRUE)) return STATUS_NOT_SUPPORTED;
        }
        size_t dots = vhd_path_dot_component(path + start, length);
        if (++components > MAX_PATH_COMPONENTS) return STATUS_INSUFFICIENT_RESOURCES;
        if (pos == chars)
            return vhd_ro_component_valid(path + start, length) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
        if (!locator && (dots != 0 || vhd_path_separator(path[pos + 1]))) return STATUS_NOT_SUPPORTED;
        if (dots == 2) {
            if (depth == 1) return STATUS_NOT_SUPPORTED;
            --depth;
        } else if (dots == 0) {
            if (!vhd_ro_component_valid(path + start, length)) return STATUS_NOT_SUPPORTED;
            if (++depth > VHD_KERNEL_MAX_DIRECTORIES) return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return STATUS_NOT_SUPPORTED;
}

/* Return the offset of the first component below a UNC root. MUP owns
 * provider selection and interpretation of ordinary server/export names. */
static size_t unc_root_length(const uint16_t *path, size_t chars, size_t server)
{
    size_t pos = server;
    while (pos < chars && !vhd_path_separator(path[pos])) ++pos;
    if (pos == chars || pos - server > MAX_UNC_COMPONENT_CHARS ||
        !vhd_ro_component_valid(path + server, pos - server)) return 0;
    size_t share = ++pos;
    while (pos < chars && !vhd_path_separator(path[pos])) ++pos;
    if (pos == chars || pos - share > MAX_UNC_COMPONENT_CHARS ||
        !vhd_ro_component_valid(path + share, pos - share)) return 0;
    const WCHAR ipc_chars[] = {'I', 'P', 'C', '$'};
    UNICODE_STRING ipc = {sizeof(ipc_chars), sizeof(ipc_chars), (PWCHAR)ipc_chars};
    USHORT bytes = (USHORT)((pos - share) * sizeof(WCHAR));
    UNICODE_STRING share_name = {bytes, bytes, (PWCHAR)(path + share)};
    return RtlEqualUnicodeString(&ipc, &share_name, TRUE) ? 0 : pos + 1;
}

/* Reuse the Win32 resolver's held-directory walk. A relative path begins at
 * the referencing member's directory; an absolute path opens its own root.
 * Keep every traversed component of the chosen path protected by its handle. */
static NTSTATUS walk(vhd_kernel_chain *s, held_directory *base, const uint16_t *path, size_t chars,
    int locator, BOOLEAN unc_leaf, held_path *output, UNICODE_STRING *filename)
{
    size_t pos = 0, start, length;
    size_t unc_server = unc_leaf ? 0 : 2;
    held_directory *directory = base;
    BOOLEAN remote = base != NULL && base->identity.volume == NULL;
    NTSTATUS status;
    if (base == NULL) {
        if (unc_leaf || (locator && vhd_path_unc_prefix(path, chars))) {
            pos = unc_root_length(path, chars, unc_server);
            if (pos == 0) return STATUS_NOT_SUPPORTED;
            remote = TRUE;
        } else if (vhd_path_drive_absolute(path, chars)) pos = 3;
        else return STATUS_NOT_SUPPORTED;
    }
    status = check_path(path, chars, pos, base != NULL ? base->depth : 1, locator, remote);
    if (!NT_SUCCESS(status)) return status;
    if (base != NULL) {
        ++base->references;
    } else if (remote) {
        WCHAR root[sizeof(mup_prefix) / sizeof(WCHAR) + MAX_UNC_ROOT_CHARS];
        size_t prefix = sizeof(mup_prefix) / sizeof(WCHAR);
        RtlCopyMemory(root, mup_prefix, sizeof(mup_prefix));
        root[prefix++] = '\\';
        for (size_t i = unc_server; i < pos; ++i)
            root[prefix++] = vhd_path_separator(path[i]) ? '\\' : path[i];
        USHORT bytes = (USHORT)(prefix * sizeof(WCHAR));
        UNICODE_STRING name = {bytes, bytes, root};
        status = push_directory(s, &directory, &name, TRUE);
        if (!NT_SUCCESS(status)) return status;
    } else {
        WCHAR root[] = {'\\', '?', '?', '\\', (WCHAR)path[0], ':', '\\'};
        UNICODE_STRING name = {sizeof(root), sizeof(root), root};
        status = push_directory(s, &directory, &name, FALSE);
        if (!NT_SUCCESS(status)) return status;
    }
    while (vhd_path_next_component(path, chars, &pos, &start, &length)) {
        USHORT bytes = (USHORT)(length * sizeof(WCHAR));
        UNICODE_STRING name = {bytes, bytes, (PWCHAR)(path + start)};
        if (pos == chars) {
            *filename = name;
            output->directory = directory;
            return STATUS_SUCCESS;
        }
        size_t dots = vhd_path_dot_component(path + start, length);
        if (dots == 2) {
            held_directory *parent = directory->parent;
            ++parent->references;
            /* Keep components skipped by '..' pinned as part of the selected
             * locator. They still have to exist to reacquire that pathname. */
            output->popped[output->popped_count++] = directory;
            directory = parent;
        } else if (dots == 0) {
            status = push_directory(s, &directory, &name, remote);
            if (!NT_SUCCESS(status)) goto failed;
        }
    }
    status = STATUS_NOT_SUPPORTED;
failed:
    release_directory(s, directory);
    release_path(s, output);
    return status;
}

static BOOLEAN leaf_path_supported(PUNICODE_STRING name)
{
    if (name == NULL || name->Buffer == NULL || name->Length < 8 * sizeof(WCHAR) ||
        name->Length > (VHD_RO_MAX_PATH + 4) * sizeof(WCHAR) ||
        name->Length % sizeof(WCHAR) != 0)
        return FALSE;
    const WCHAR *path = name->Buffer;
    return path[0] == '\\' && path[1] == '?' && path[2] == '?' && path[3] == '\\' && path[6] == '\\';
}

static NTSTATUS walk_leaf(vhd_kernel_chain *s, PUNICODE_STRING name, UNICODE_STRING *filename)
{
    const uint16_t *path = (const uint16_t *)(name->Buffer + 4);
    size_t chars = name->Length / sizeof(WCHAR) - 4;
    for (size_t i = 0; i < chars; ++i) if (path[i] == '/') return STATUS_NOT_SUPPORTED;
    return walk(s, NULL, path, chars, 0, FALSE, &s->leaf_path, filename);
}

static int host_is_remote(void *context, const vhd_ro_member *referrer,
    int absolute, const uint16_t *path, size_t chars)
{
    const vhd_kernel_chain *s = context;
    const parent_file *child = referrer->handle;
    const held_directory *directory = child != NULL ? child->path.directory : s->leaf_path.directory;
    return absolute ? vhd_path_unc_prefix(path, chars) :
        directory != NULL && directory->identity.volume == NULL;
}

static vhd_status host_open(void *context, const vhd_ro_member *referrer, int absolute,
    const uint16_t *path, size_t chars, vhd_ro_member *output)
{
    vhd_kernel_chain *s = context;
    parent_file *child = referrer->handle;
    held_directory *base = absolute ? NULL :
        child != NULL ? child->path.directory : s->leaf_path.directory;
    UNICODE_STRING filename;
    parent_file *file = NULL;
    NTSTATUS status;
    const void *token = NULL;
    if (!absolute && base == NULL) return VHD_INVALID_BINDING;
    for (size_t i = 0; i < VHD_RO_MAX_LINKS + 1; ++i)
        if (s->parents[i].path.directory == NULL) { file = &s->parents[i]; break; }
    if (file == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
    status = walk(s, base, path, chars, 1, FALSE, &file->path, &filename);
    if (!NT_SUCCESS(status)) goto done;
    held_directory *directory = file->path.directory;
    status = directory->identity.volume == NULL ?
        vhd_kernel_storage_open_remote_at(&file->backing, directory->handle, &filename, FALSE) :
        vhd_kernel_storage_open_at(&file->backing, directory->handle, &filename, FILE_SHARE_READ, FALSE);
    if (NT_SUCCESS(status)) status = intern(s, &file->backing, directory, &token);
    if (NT_SUCCESS(status)) {
        file->backing.error_sink = &s->last_status;
        *output = (vhd_ro_member){&file->backing.storage, token, file};
    } else {
        vhd_kernel_storage_close(&file->backing);
        release_path(s, &file->path);
    }
done:
    s->last_status = status;
    if (lookup_missing(status)) return VHD_END_OF_FILE;
    if (status == STATUS_NOT_SUPPORTED) return VHD_NOT_SUPPORTED;
    return NT_SUCCESS(status) ? VHD_OK : VHD_IO_ERROR;
}

static int same_anchor(const vhd_ro_member *a, const vhd_ro_member *b)
{
    const parent_file *first = a->handle, *second = b->handle;
    const held_directory *da = first->path.directory, *db = second->path.directory;
    while (da != db) {
        if (da == NULL || db == NULL || !same(&da->identity, &db->identity)) return 0;
        if (da->parent == NULL && db->parent == NULL && da->identity.volume == NULL)
            return same_root(da, db);
        da = da->parent; db = db->parent;
    }
    return 1;
}

static void close_parent(vhd_kernel_chain *s, parent_file *file)
{
    vhd_kernel_storage_close(&file->backing);
    release_path(s, &file->path);
}

static void host_close(void *context, vhd_ro_member *member)
{
    parent_file *file = member->handle;
    if (file != NULL) close_parent(context, file);
    *member = (vhd_ro_member){0};
}

static vhd_ro_chain_host parent_host(vhd_kernel_chain *s)
{
    return (vhd_ro_chain_host){s, host_open, host_close, same_anchor, host_is_remote};
}

static NTSTATUS bind_leaf(vhd_kernel_chain *s, const vhd_allocator *allocator,
    uint64_t limit, vhd_fixed_info *info)
{
    vhd_ro_member member = {&s->leaf->storage, NULL, NULL};
    NTSTATUS status = intern(s, s->leaf, s->leaf_path.directory, &member.identity);
    if (!NT_SUCCESS(status)) return status;
    s->leaf->error_sink = &s->last_status;
    vhd_ro_chain_host host = parent_host(s);
    return vhd_kernel_chain_status(s, vhd_ro_chain_open(&member, &host, allocator, limit, &s->reader, info));
}

NTSTATUS vhd_kernel_chain_open(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    ULONG share_access, uint64_t limit, vhd_kernel_chain **owner, vhd_fixed_info *info)
{
    vhd_kernel_chain *s;
    UNICODE_STRING filename;
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    uint64_t length;
    vhd_footer footer;
    vhd_status result = vhd_storage_get_length(&leaf->storage, &length);
    NTSTATUS status;
    if (result != VHD_OK) return vhd_kernel_status(result, leaf);
    if (length < 512) return STATUS_FILE_CORRUPT_ERROR;
    result = vhd_read_footer_at(&leaf->storage, length - 512, &footer);
    if (result != VHD_OK) return vhd_kernel_status(result, leaf);
    if (footer.disk_type != 4) return STATUS_NOT_SUPPORTED;
    if (!leaf_path_supported(name)) return STATUS_NOT_SUPPORTED;
    s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
    status = walk_leaf(s, name, &filename);
    if (!NT_SUCCESS(status)) goto failed;
    /* The initial full-path probe published nothing. Reacquire the leaf through
     * the protected anchor, with the caller's sharing, and admit this new held
     * object from scratch. Never reuse the probe's identity or metadata. */
    vhd_kernel_storage_close(leaf);
    status = vhd_kernel_storage_open_at(leaf, s->leaf_path.directory->handle,
                                        &filename, share_access, FALSE);
    if (!NT_SUCCESS(status)) goto failed;
    status = bind_leaf(s, &allocator, limit, info);
    if (!NT_SUCCESS(status)) goto failed;
    *owner = s;
    return STATUS_SUCCESS;
failed:
    vhd_kernel_chain_close(&s);
    return status;
}
static NTSTATUS open_remote_leaf(vhd_kernel_storage *leaf, const uint16_t *path, size_t chars,
    uint64_t limit, vhd_kernel_chain **owner, vhd_ro_image *image)
{
    UNICODE_STRING filename;
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    if (chars == 0 || chars > VHD_RO_MAX_PATH) return STATUS_NOT_SUPPORTED;
    for (size_t i = 0; i < chars; ++i) if (path[i] == '/') return STATUS_NOT_SUPPORTED;
    vhd_kernel_chain *s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
    NTSTATUS status = walk(s, NULL, path, chars, 0, TRUE, &s->leaf_path, &filename);
    if (NT_SUCCESS(status))
        status = vhd_kernel_storage_open_remote_at(leaf, s->leaf_path.directory->handle, &filename, FALSE);
    if (NT_SUCCESS(status)) {
        vhd_status result = vhd_ro_image_open(image, &leaf->storage, &allocator, limit);
        if (result == VHD_NOT_SUPPORTED) {
            status = bind_leaf(s, &allocator, limit, &image->info);
            if (NT_SUCCESS(status)) {
                *owner = s;
                return STATUS_SUCCESS;
            }
        } else {
            status = vhd_kernel_status(result, leaf);
        }
    }
    /* A standalone read-only image needs only its already-open backing. */
    vhd_kernel_chain_close(&s);
    return status;
}

NTSTATUS vhd_kernel_open_readonly(vhd_kernel_storage *leaf, PUNICODE_STRING name, ULONG share_access,
    uint64_t limit, vhd_kernel_chain **owner, vhd_ro_image *image)
{
    const WCHAR unc_chars[] = {'\\', '?', '?', '\\', 'U', 'N', 'C', '\\'};
    UNICODE_STRING unc = {sizeof(unc_chars), sizeof(unc_chars), (PWCHAR)unc_chars};
    if (name->Length >= unc.Length) {
        UNICODE_STRING prefix = {unc.Length, unc.Length, name->Buffer};
        if (RtlEqualUnicodeString(&prefix, &unc, TRUE))
            return open_remote_leaf(leaf, (const uint16_t *)name->Buffer + unc.Length / sizeof(WCHAR),
                (name->Length - unc.Length) / sizeof(WCHAR), limit, owner, image);
    }
    NTSTATUS status = vhd_kernel_storage_open(leaf, name, share_access);
    if (!NT_SUCCESS(status)) return status;
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_status result = vhd_ro_image_open(image, &leaf->storage, &allocator, limit);
    return result == VHD_NOT_SUPPORTED ?
        vhd_kernel_chain_open(leaf, name, share_access, limit, owner, &image->info) :
        vhd_kernel_status(result, leaf);
}

static NTSTATUS acquire_write(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host,
    uint64_t shrink_limit)
{
    UNICODE_STRING filename;
    vhd_kernel_chain *s;
    NTSTATUS status;
    if (owner == NULL || *owner != NULL || member == NULL || host == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!leaf_path_supported(name)) return STATUS_NOT_SUPPORTED;
    s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
    status = walk_leaf(s, name, &filename);
    if (!NT_SUCCESS(status)) goto failed;
    /* First and only leaf data acquisition. Parent discovery borrows this same
     * exclusive, caller-authorized file object through completion and rundown. */
    status = shrink_limit != 0 ?
        vhd_kernel_storage_open_dynamic_shrink_at(leaf,
            s->leaf_path.directory->handle, &filename, shrink_limit,
            VHD_KERNEL_NTFS_ALLOCATION_RELEASE ? VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2 :
                VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1) :
        vhd_kernel_storage_open_write_at(leaf, s->leaf_path.directory->handle, &filename);
    if (!NT_SUCCESS(status)) goto failed;
    status = intern(s, leaf, s->leaf_path.directory, &member->identity);
    if (!NT_SUCCESS(status)) goto failed;
    member->storage = &leaf->storage; member->handle = NULL;
    leaf->error_sink = &s->last_status;
    *host = parent_host(s);
    *owner = s;
    return STATUS_SUCCESS;
failed:
    vhd_kernel_chain_close(&s);
    return status;
}
NTSTATUS vhd_kernel_chain_acquire_write(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host)
{
    return acquire_write(leaf, name, owner, member, host, 0);
}
NTSTATUS vhd_kernel_chain_acquire_tail(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    uint64_t limit, vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host)
{
#if VHD_KERNEL_TAIL_MAINTENANCE
    if (leaf == NULL || name == NULL || limit == 0 || leaf->handle != NULL ||
        leaf->object != NULL || leaf->storage.struct_size != 0)
        return STATUS_INVALID_PARAMETER;
    return acquire_write(leaf, name, owner, member, host, limit);
#else
    UNREFERENCED_PARAMETER(leaf); UNREFERENCED_PARAMETER(name); UNREFERENCED_PARAMETER(limit);
    UNREFERENCED_PARAMETER(owner); UNREFERENCED_PARAMETER(member); UNREFERENCED_PARAMETER(host);
    return STATUS_NOT_SUPPORTED;
#endif
}
NTSTATUS vhd_kernel_chain_acquire_source(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    vhd_kernel_chain **owner, vhd_kernel_storage **source,
    vhd_ro_member *member, vhd_ro_chain_host *host)
{
    UNICODE_STRING filename;
    vhd_kernel_chain *s;
    NTSTATUS status;
    if (leaf == NULL || owner == NULL || *owner != NULL || source == NULL ||
        member == NULL || host == NULL || !leaf_path_supported(name))
        return STATUS_INVALID_PARAMETER;
    *source = NULL; *member = (vhd_ro_member){0}; *host = (vhd_ro_chain_host){0};
    s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
    status = walk_leaf(s, name, &filename);
    if (!NT_SUCCESS(status)) goto failed;
    status = vhd_kernel_storage_open_at(&s->source, s->leaf_path.directory->handle,
                                        &filename, FILE_SHARE_READ, FALSE);
    if (!NT_SUCCESS(status)) goto failed;
    status = intern(s, &s->source, s->leaf_path.directory, &s->source_identity);
    if (!NT_SUCCESS(status)) goto failed;
    s->source.error_sink = leaf->error_sink = &s->last_status;
    *member = (vhd_ro_member){&s->source.storage, s->source_identity, NULL};
    *host = parent_host(s);
    *source = &s->source; *owner = s;
    return STATUS_SUCCESS;
failed:
    vhd_kernel_chain_close(&s);
    return status;
}
NTSTATUS vhd_kernel_chain_bind_read(vhd_kernel_chain *s, const vhd_ro_member *leaf,
    uint64_t limit, vhd_fixed_info *info)
{
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_ro_chain_host host = parent_host(s);
    if (s == NULL || leaf == NULL || leaf->storage != &s->leaf->storage ||
        leaf->identity == NULL || leaf->identity != s->source_identity || leaf->handle != NULL || info == NULL)
        return STATUS_INVALID_PARAMETER;
    return vhd_kernel_chain_status(s,
        vhd_ro_chain_open(leaf, &host, &allocator, limit, &s->reader, info));
}
void vhd_kernel_chain_reset(vhd_kernel_chain *s)
{
    s->last_status = STATUS_SUCCESS; s->leaf->last_status = STATUS_SUCCESS;
    s->source.last_status = STATUS_SUCCESS;
    for (size_t i = 0; i < VHD_RO_MAX_LINKS + 1; ++i) s->parents[i].backing.last_status = STATUS_SUCCESS;
}
vhd_io_result vhd_kernel_chain_read(vhd_kernel_chain *s, uint64_t offset, void *buffer, size_t bytes)
{
    vhd_kernel_chain_reset(s);
    return vhd_ro_chain_read(s->reader, offset, buffer, bytes);
}
NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *s, vhd_status status)
{
    if (status == VHD_END_OF_FILE && lookup_missing(s->last_status))
        return s->last_status;
    if (status == VHD_IO_ERROR) {
        if (!NT_SUCCESS(s->last_status)) return s->last_status;
        if (!NT_SUCCESS(s->leaf->last_status)) return s->leaf->last_status;
        for (size_t i = 0; i < VHD_RO_MAX_LINKS + 1; ++i)
            if (s->parents[i].path.directory != NULL && !NT_SUCCESS(s->parents[i].backing.last_status))
                return s->parents[i].backing.last_status;
    }
    if (status == VHD_PARENT_MISMATCH || status == VHD_INVALID_BINDING) return STATUS_FILE_CORRUPT_ERROR;
    return vhd_kernel_status(status, NULL);
}
void vhd_kernel_chain_close(vhd_kernel_chain **owner)
{
    vhd_kernel_chain *s;
    if (owner == NULL || *owner == NULL) return;
    s = *owner;
    s->leaf->error_sink = NULL;
    vhd_ro_chain_close(&s->reader); /* Engine/base before any borrowed handles. */
    for (size_t i = 0; i < VHD_RO_MAX_LINKS + 1; ++i)
        if (s->parents[i].path.directory != NULL) close_parent(s, &s->parents[i]);
    vhd_kernel_storage_close(&s->source);
    release_path(s, &s->leaf_path);
    for (size_t i = 0; i < s->identity_count; ++i) {
        if (s->identities[i].volume != NULL) ObDereferenceObject(s->identities[i].volume);
        release_directory(s, s->identity_roots[i]);
    }
    ExFreePoolWithTag(s, VHD_POOL_TAG);
    *owner = NULL;
}
