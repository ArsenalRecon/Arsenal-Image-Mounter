/* Compile the production kernel chain walker with controlled NTFS calls. The
 * native resolver/Option B tests exercise Windows sharing and ACLs separately. */
#include "../test_check.h"
#include "chain_fixture.h"
#include "differencing_image.h"
#include "memory_storage.h"
#include "metadata_io.h"
#include "parent_path.h"
#include <uchar.h>

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef int BOOLEAN;
typedef uint16_t WCHAR, USHORT, *PWCHAR;
typedef unsigned char UCHAR;
typedef void *HANDLE, *PDEVICE_OBJECT;
typedef struct { size_t Information; } IO_STATUS_BLOCK;
typedef struct { unsigned char Identifier[16]; } FILE_ID_128;
typedef struct { uint64_t VolumeSerialNumber; FILE_ID_128 FileId; } FILE_ID_INFORMATION;
typedef struct { uint32_t FileNameLength; WCHAR FileName[1]; } FILE_NAME_INFORMATION;
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { struct { int64_t QuadPart; } IndexNumber; } FILE_INTERNAL_INFORMATION;
typedef struct { uint64_t CreationTime; uint32_t VolumeSerialNumber, VolumeLabelLength; WCHAR VolumeLabel[1]; } FILE_FS_VOLUME_INFORMATION;
enum { FileNameInformation, FileIdInformation, FileInternalInformation, FileFsVolumeInformation };
#define FIELD_OFFSET(type, field) offsetof(type, field)
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000du)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009au)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022u)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034u)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xc000003au)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xc000000fu)
#define STATUS_FILE_CORRUPT_ERROR ((NTSTATUS)0xc0000102u)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bbu)
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xc0000043u)
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005u)
#define STATUS_BAD_NETWORK_NAME ((NTSTATUS)0xc00000ccu)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xc0000023u)
#define VHD_KERNEL_MAX_DIRECTORIES 32u
#define VHD_KERNEL_CHAIN_HOST_BYTES (60u * 1024u)
#define VHD_KERNEL_NTFS_ALLOCATION_RELEASE 0
#define VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2 2u
#define VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1 1u
#define VHD_KERNEL_TAIL_MAINTENANCE 0
#define PagedPool 1u
#define VHD_POOL_TAG 1u
#define FILE_SHARE_READ 1u
#define RtlCopyMemory(p,s,n) memcpy((p),(s),(n))
#define UNREFERENCED_PARAMETER(x) ((void)(x))

typedef struct vhd_kernel_storage {
    vhd_storage storage;
    HANDLE handle, object;
    NTSTATUS last_status, *error_sink;
    BOOLEAN remote;
} vhd_kernel_storage;
typedef struct vhd_kernel_chain vhd_kernel_chain;
#define RAM_CHAIN_TYPES
#include "ram_chain_body.inc"
#undef RAM_CHAIN_TYPES

enum { C_ROOT, D_ROOT, WORK, SNAPSHOTS, TEMPLATES, CHILD_DIR, OTHER, FOREIGN, UNICODE_DIR,
       LEVEL, REPARSE, LEAF_FILE, MIDDLE_FILE, BASE_FILE, ALIAS_FILE, EXTRA_DIRECTORY,
       EXTRA_FILE = EXTRA_DIRECTORY + VHD_RO_MAX_LINKS, UNC_ROOT = EXTRA_FILE + VHD_RO_MAX_LINKS,
       UNC_SECOND_ROOT, NODE_COUNT };
enum { ALLOW, DENY, JUNCTION, WRITER, MAPPING, SHORT_ID, MISSING_ID, NO_REMOTE_ID,
       LEGACY_ID, UNSCOPED_ID, NO_VOLUME_INFO };
typedef struct node {
    const WCHAR *name;
    size_t parent, volume, id, live, opens;
    diff_image *image;
    int fault;
} node;
static node entries[NODE_COUNT];
static test_chain fixture;
static vhd_memory_storage *writable_leaf;
static size_t allocations, live_allocations, handles, volumes[2], operations, fail_alloc, fail_operation;
static int bad;
static size_t remote_opens;
static WCHAR leaf_path[] = u"\\??\\C:\\work\\shots\\child.vhd";

static size_t units(const WCHAR *name)
{
    size_t n = 0;
    while (name[n] != 0) ++n;
    return n;
}
static int path_equals(const UNICODE_STRING *name, const WCHAR *text)
{
    return name->Length == units(text) * sizeof(WCHAR) &&
        memcmp(name->Buffer, text, name->Length) == 0;
}
static BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING *a, const UNICODE_STRING *b, BOOLEAN ignore_case)
{
    if (a->Length != b->Length) return FALSE;
    for (size_t i = 0; i < a->Length / sizeof(WCHAR); ++i) {
        WCHAR first = a->Buffer[i], second = b->Buffer[i];
        if (ignore_case && first >= 'A' && first <= 'Z') first = (WCHAR)(first + ('a' - 'A'));
        if (ignore_case && second >= 'A' && second <= 'Z') second = (WCHAR)(second + ('a' - 'A'));
        if (first != second) return FALSE;
    }
    return TRUE;
}

static void *vhd_kernel_allocate(void *ctx, size_t bytes)
{
    (void)ctx;
    if (++allocations == fail_alloc) return NULL;
    void *p = malloc(bytes);
    if (p != NULL) ++live_allocations;
    return p;
}
static void vhd_kernel_deallocate(void *ctx, void *p)
{
    (void)ctx;
    if (p == NULL || live_allocations == 0) { bad = 1; return; }
    --live_allocations;
    free(p);
}
static void *ExAllocatePoolZero(unsigned pool, size_t bytes, unsigned tag)
{
    (void)tag;
    if (pool != PagedPool) { bad = 1; return NULL; }
    void *p = vhd_kernel_allocate(NULL, bytes);
    if (p != NULL) memset(p, 0, bytes);
    return p;
}
static void ExFreePoolWithTag(void *p, unsigned tag)
{
    (void)tag;
    vhd_kernel_deallocate(NULL, p);
}
static size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, n) == 0 ? n : 0;
}
static PDEVICE_OBJECT IoGetRelatedDeviceObject(void *object)
{
    return &volumes[((const node *)object)->volume];
}
static PDEVICE_OBJECT IoGetDeviceAttachmentBaseRef(PDEVICE_OBJECT volume)
{
    ++*(size_t *)volume;
    return volume;
}
static void ObDereferenceObject(void *volume)
{
    if (*(size_t *)volume == 0) bad = 1;
    else --*(size_t *)volume;
}
static NTSTATUS ZwClose(HANDLE handle)
{
    node *entry = handle;
    if (entry->live == 0 || handles == 0) { bad = 1; return STATUS_INVALID_PARAMETER; }
    --entry->live;
    --handles;
    return STATUS_SUCCESS;
}
static BOOLEAN vhd_kernel_metadata_unsupported(NTSTATUS status)
{
    return status == STATUS_NOT_SUPPORTED;
}
static NTSTATUS ZwQueryInformationFile(HANDLE handle, IO_STATUS_BLOCK *io, void *output,
    size_t bytes, int kind)
{
    const node *entry = handle;
    if (++operations == fail_operation) return STATUS_ACCESS_DENIED;
    if (entry->live == 0) { bad = 1; return STATUS_INVALID_PARAMETER; }
    io->Information = bytes;
    if (kind == FileIdInformation && bytes == sizeof(FILE_ID_INFORMATION)) {
        FILE_ID_INFORMATION *id = output;
        if (entry->fault == MISSING_ID) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (entry->fault >= NO_REMOTE_ID) return STATUS_NOT_SUPPORTED;
        if (entry->fault == SHORT_ID) --io->Information;
        /* Same serial deliberately exercises full volume-device identity. */
        id->VolumeSerialNumber = 7;
        id->FileId.Identifier[0] = (unsigned char)entry->id;
        return STATUS_SUCCESS;
    }
    if (kind == FileNameInformation && bytes == sizeof(FILE_NAME_INFORMATION)) {
        if (entry != &entries[C_ROOT] && entry != &entries[D_ROOT]) return STATUS_BUFFER_OVERFLOW;
        FILE_NAME_INFORMATION *name = output;
        name->FileNameLength = sizeof(WCHAR);
        name->FileName[0] = '\\';
        return STATUS_SUCCESS;
    }
    if (kind == FileInternalInformation && bytes == sizeof(FILE_INTERNAL_INFORMATION)) {
        if (entry->fault == NO_REMOTE_ID) return STATUS_NOT_SUPPORTED;
        CHECK(entry->fault >= LEGACY_ID);
        ((FILE_INTERNAL_INFORMATION *)output)->IndexNumber.QuadPart = (int64_t)entry->id;
        return STATUS_SUCCESS;
    }
    bad = 1;
    return STATUS_INVALID_PARAMETER;
}
static NTSTATUS ZwQueryVolumeInformationFile(HANDLE handle, IO_STATUS_BLOCK *io, void *output,
    size_t bytes, int kind)
{
    const node *entry = handle;
    if (++operations == fail_operation) return STATUS_ACCESS_DENIED;
    if (entry->fault == NO_VOLUME_INFO) return STATUS_NOT_SUPPORTED;
    CHECK(entry->live != 0 && kind == FileFsVolumeInformation &&
        bytes >= sizeof(FILE_FS_VOLUME_INFORMATION) && entry->fault >= LEGACY_ID);
    FILE_FS_VOLUME_INFORMATION *info = output;
    info->VolumeSerialNumber = entry->fault == UNSCOPED_ID ? 0 : 17;
    io->Information = offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
    return STATUS_SUCCESS;
}
static NTSTATUS open_mock(vhd_kernel_storage *s, HANDLE root,
    PUNICODE_STRING name, unsigned share, BOOLEAN directory, BOOLEAN remote)
{
    node *entry = NULL;
    memset(s, 0, sizeof(*s));
    if (++operations == fail_operation) return STATUS_ACCESS_DENIED;
    if (share != FILE_SHARE_READ || name->Length != name->MaximumLength) bad = 1;
    if (root == NULL) {
        if (!directory) bad = 1;
        if (remote) {
            if (path_equals(name, u"\\Device\\Mup\\server\\share\\")) entry = &entries[UNC_ROOT];
            else if (path_equals(name, u"\\Device\\Mup\\server\\other\\")) entry = &entries[UNC_SECOND_ROOT];
            else return STATUS_BAD_NETWORK_NAME;
        }
        if (path_equals(name, u"\\??\\C:\\")) entry = &entries[C_ROOT];
        if (path_equals(name, u"\\??\\D:\\")) entry = &entries[D_ROOT];
        if (path_equals(name, u"\\??\\Q:\\")) entry = &entries[WORK]; /* SUBST */
    } else {
        node *parent = root;
        if (parent->live == 0 || parent->image != NULL) bad = 1;
        for (size_t i = 0; i < NODE_COUNT; ++i) {
            if (entries[i].name != NULL && entries[i].parent == (size_t)(parent - entries) &&
                path_equals(name, entries[i].name)) {
                entry = &entries[i];
                break;
            }
        }
    }
    if (entry == NULL) return directory ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
    ++entry->opens;
    if (entry->fault == DENY) return STATUS_ACCESS_DENIED;
    if (entry->fault == JUNCTION || (entry->image == NULL) != !!directory) return STATUS_NOT_SUPPORTED;
    if (entry->fault == WRITER || entry->fault == MAPPING) return STATUS_SHARING_VIOLATION;
    s->handle = s->object = entry;
    s->remote = remote;
    ++handles;
    ++entry->live;
    if (entry->image != NULL) {
        s->storage = entry->image->storage;
        s->storage.flags = 0;
        s->storage.flush_scope = VHD_FLUSH_NONE;
        s->storage.write_at = NULL;
        s->storage.flush = NULL;
        s->storage.set_length = NULL;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS vhd_kernel_storage_open_at(vhd_kernel_storage *s, HANDLE root,
    PUNICODE_STRING name, unsigned share, BOOLEAN directory)
{
    return open_mock(s, root, name, share, directory, FALSE);
}
static NTSTATUS vhd_kernel_storage_open_remote_at(vhd_kernel_storage *s, HANDLE root,
    PUNICODE_STRING name, BOOLEAN directory)
{
    ++remote_opens;
    return open_mock(s, root, name, FILE_SHARE_READ, directory, TRUE);
}
static NTSTATUS vhd_kernel_storage_open(vhd_kernel_storage *s, PUNICODE_STRING name, ULONG share)
{
    (void)s; (void)name; (void)share;
    bad = 1; /* The direct UNC entry point must use the anchored opener. */
    return STATUS_INVALID_PARAMETER;
}
static NTSTATUS vhd_kernel_storage_open_write_at(vhd_kernel_storage *s, HANDLE root, PUNICODE_STRING name)
{
    NTSTATUS status = vhd_kernel_storage_open_at(s, root, name, FILE_SHARE_READ, FALSE);
    if (NT_SUCCESS(status)) {
        if (s->handle != &entries[LEAF_FILE] || writable_leaf == NULL) { bad = 1; return STATUS_INVALID_PARAMETER; }
        s->storage = writable_leaf->storage;
    }
    return status;
}
static NTSTATUS vhd_kernel_storage_open_dynamic_shrink_at(vhd_kernel_storage *s, HANDLE root,
    PUNICODE_STRING name, uint64_t limit, uint32_t profile)
{
    (void)s; (void)root; (void)name; (void)limit; (void)profile;
    bad = 1;
    return STATUS_NOT_SUPPORTED;
}
static void vhd_kernel_storage_close(vhd_kernel_storage *s)
{
    if (s->handle != NULL) (void)ZwClose(s->handle);
    s->object = s->handle = NULL;
}
static NTSTATUS vhd_kernel_status(vhd_status status, const vhd_kernel_storage *s)
{
    if (status == VHD_OK) return STATUS_SUCCESS;
    if (status == VHD_NOT_SUPPORTED) return STATUS_NOT_SUPPORTED;
    if (status == VHD_NO_MEMORY) return STATUS_INSUFFICIENT_RESOURCES;
    if (status == VHD_IO_ERROR && s != NULL && s->last_status < 0) return s->last_status;
    return STATUS_FILE_CORRUPT_ERROR;
}
void vhd_kernel_chain_close(vhd_kernel_chain **);
NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *, vhd_status);
#define RAM_CHAIN_FUNCTIONS
#include "ram_chain_body.inc"
#undef RAM_CHAIN_FUNCTIONS

static void add_entry(size_t index, size_t parent, const WCHAR *name, diff_image *image)
{
    entries[index] = (node){name, parent, entries[parent].volume, index + 1, 0, 0, image, ALLOW};
}
static diff_image *leaf_image(void) { return &fixture.images[fixture.depth].f; }

static void locator(diff_image *image, size_t slot, const char *code, const WCHAR *text)
{
    static const size_t offsets[] = {1536, 8192, 2560};
    memset(diff_locator(image, slot), 0, 24);
    if (text != NULL) {
        size_t n = units(text);
        diff_set_locator(image, slot, code, offsets[slot], 512, (uint32_t)(n * 2));
        for (size_t i = 0; i < n; ++i) {
            image->bytes[offsets[slot] + 2 * i] = (unsigned char)text[i];
            image->bytes[offsets[slot] + 2 * i + 1] = (unsigned char)(text[i] >> 8);
        }
    }
    diff_seal(image);
}
static void parent_name(diff_image *image, const WCHAR *name)
{
    memset(image->bytes + 576, 0, 512);
    for (size_t i = 0; name[i] != 0; ++i) {
        image->bytes[576 + 2 * i] = (unsigned char)(name[i] >> 8);
        image->bytes[577 + 2 * i] = (unsigned char)name[i];
    }
    diff_seal(image);
}
static int setup(uint32_t base, size_t depth)
{
    CHECK(chain_init(&fixture, depth, 3u * 16384 + 512, base, 8192, 16384, 32768));
    allocations = live_allocations = handles = volumes[0] = volumes[1] = operations = 0;
    remote_opens = fail_alloc = fail_operation = 0;
    bad = 0;
    writable_leaf = NULL;
    memset(entries, 0, sizeof(entries));
    entries[C_ROOT].id = entries[D_ROOT].id = 1;
    entries[D_ROOT].volume = 1;
    entries[UNC_ROOT].id = 4;
    entries[UNC_SECOND_ROOT].id = 5;
    add_entry(WORK, C_ROOT, u"work", NULL);
    add_entry(SNAPSHOTS, WORK, u"shots", NULL);
    add_entry(TEMPLATES, WORK, u"templates", NULL);
    add_entry(CHILD_DIR, SNAPSHOTS, u"sub", NULL);
    add_entry(OTHER, C_ROOT, u"other", NULL);
    add_entry(FOREIGN, D_ROOT, u"foreign", NULL);
    add_entry(UNICODE_DIR, TEMPLATES, u"\u00e5\u6a21\U0001f600", NULL);
    add_entry(LEVEL, WORK, u"levels", NULL);
    add_entry(REPARSE, WORK, u"junction", NULL);
    entries[REPARSE].fault = JUNCTION;
    add_entry(LEAF_FILE, SNAPSHOTS, u"child.vhd", leaf_image());
    add_entry(BASE_FILE, TEMPLATES, u"parent.vhd", &fixture.images[0].f);
    locator(leaf_image(), 0, NULL, NULL);
    if (depth == 1) locator(leaf_image(), 1, "W2ru", u"..\\templates\\parent.vhd");
    else {
        add_entry(MIDDLE_FILE, LEVEL, u"mid.vhd", &fixture.images[1].f);
        locator(leaf_image(), 1, "W2ru", u"..\\levels\\mid.vhd");
        locator(&fixture.images[1].f, 0, NULL, NULL);
        /* Resolves differently from the original leaf directory. */
        locator(&fixture.images[1].f, 1, "W2ru", u"base\\..\\..\\templates\\parent.vhd");
        add_entry(CHILD_DIR, LEVEL, u"base", NULL);
        static const WCHAR *const dirs[] = {
            u"levels", u"level2", u"level3", u"level4", u"level5", u"level6", u"level7", u"level8"
        };
        static const WCHAR *const paths[] = {
            u"..\\levels\\mid.vhd", u"..\\level2\\mid.vhd", u"..\\level3\\mid.vhd",
            u"..\\level4\\mid.vhd", u"..\\level5\\mid.vhd", u"..\\level6\\mid.vhd",
            u"..\\level7\\mid.vhd", u"..\\level8\\mid.vhd"
        };
        CHECK(depth <= VHD_RO_MAX_LINKS + 1);
        for (size_t i = 2; i < depth; ++i) {
            add_entry(EXTRA_DIRECTORY + i - 2, WORK, dirs[i - 1], NULL);
            add_entry(EXTRA_FILE + i - 2, EXTRA_DIRECTORY + i - 2, u"mid.vhd", &fixture.images[i].f);
            locator(&fixture.images[i].f, 0, NULL, NULL);
            locator(&fixture.images[i].f, 1, "W2ru", paths[i - 2]);
        }
        locator(leaf_image(), 1, "W2ru", paths[depth - 2]);
    }
    for (size_t i = 0; i <= depth; ++i) fixture.images[i].f.data_phase = 1;
    return 0;
}

static int all_released(void)
{
    CHECK(handles == 0 && volumes[0] == 0 && volumes[1] == 0 && live_allocations == 0 && !bad);
    for (size_t i = 0; i < NODE_COUNT; ++i) CHECK(entries[i].live == 0);
    return 0;
}
static int run_read(int ram, NTSTATUS expected)
{
    chain_capture(&fixture);
    UNICODE_STRING name = {sizeof(leaf_path) - sizeof(WCHAR), sizeof(leaf_path), leaf_path};
    vhd_kernel_storage leaf = {0}, *source = NULL;
    vhd_kernel_chain *owner = NULL;
    vhd_fixed_info info = {0};
    NTSTATUS status;
    if (ram) {
        vhd_ro_member member = {0};
        vhd_ro_chain_host host = {0};
        status = vhd_kernel_chain_acquire_source(&leaf, &name, &owner, &source, &member, &host);
        if (NT_SUCCESS(status)) {
            CHECK(source == &owner->source && member.identity == owner->source_identity &&
                  member.handle == NULL && host.context == owner && leaf.error_sink == &owner->last_status);
            leaf.storage = leaf_image()->storage;
            member.storage = &leaf.storage;
            status = vhd_kernel_chain_bind_read(owner, &member, fixture.capacity, &info);
        }
    } else {
        leaf.storage = leaf_image()->storage; /* Earlier unpublished read-only probe. */
        status = vhd_kernel_chain_open(&leaf, &name, FILE_SHARE_READ, fixture.capacity, &owner, &info);
    }
    if (status != expected)
        fprintf(stderr, "chain returned %08lx, expected %08lx\n",
                (unsigned long)(uint32_t)status, (unsigned long)(uint32_t)expected);
    CHECK(status == expected);
    if (status == STATUS_SUCCESS) {
        CHECK(info.disk_type == 4 && info.virtual_size == fixture.capacity);
        CHECK(entries[BASE_FILE].live == 1 && entries[entries[BASE_FILE].parent].live != 0);
        if (fixture.depth > 1 && !remote_opens) CHECK(entries[CHILD_DIR].live == 1); /* A traversed detour stays pinned. */
        unsigned char data[1031];
        for (uint64_t off = 0; off < fixture.capacity; off += sizeof(data)) {
            size_t n = fixture.capacity - off < sizeof(data) ? (size_t)(fixture.capacity - off) : sizeof(data);
            CHECK_IO(vhd_kernel_chain_read(owner, off, data, n), VHD_OK, n);
            for (size_t i = 0; i < n; ++i) CHECK(data[i] == chain_expected(&fixture, off + i));
        }
    }
    vhd_kernel_chain_close(&owner);
    vhd_kernel_chain_close(&owner);
    vhd_kernel_storage_close(&leaf);
    CHECK(owner == NULL && leaf.error_sink == NULL && all_released() == 0);
    CHECK(chain_preserved(&fixture));
    chain_dispose(&fixture);
    return 0;
}

static int locations(void)
{
    static const struct {
        const WCHAR *relative, *absolute;
        size_t directory;
    } cases[] = {
        {u"parent.vhd", NULL, SNAPSHOTS},
        {u".\\sub\\parent.vhd", NULL, CHILD_DIR},
        {u"..\\parent.vhd", NULL, WORK},
        {u"../templates/./parent.vhd", u"D:\\missing\\parent.vhd", TEMPLATES},
        {NULL, u"C:\\other\\parent.vhd", OTHER},
        {NULL, u"D:\\foreign\\parent.vhd", FOREIGN},
        {u"absent.vhd", u"D:\\foreign\\parent.vhd", FOREIGN},
        {u"..\\templates\\\u00e5\u6a21\U0001f600\\parent.vhd", NULL, UNICODE_DIR},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(setup(2, 1) == 0);
        add_entry(BASE_FILE, cases[i].directory, u"parent.vhd", &fixture.images[0].f);
        locator(leaf_image(), 0, "W2ku", cases[i].absolute);
        locator(leaf_image(), 1, "W2ru", cases[i].relative);
        CHECK(run_read(0, STATUS_SUCCESS) == 0);
    }
    return 0;
}
static int policy(void)
{
    static const struct {
        const WCHAR *relative, *absolute;
        size_t node;
        int fault;
        NTSTATUS status;
    } cases[] = {
        {u"missing\\file:stream", u"C:\\work\\templates\\parent.vhd", 0, ALLOW, STATUS_NOT_SUPPORTED},
        {u"..\\..\\..\\parent.vhd", NULL, 0, ALLOW, STATUS_NOT_SUPPORTED},
        {NULL, u"C:\\..\\other\\parent.vhd", 0, ALLOW, STATUS_NOT_SUPPORTED},
        {NULL, u"\\\\server\\missing\\parent.vhd", 0, ALLOW, STATUS_BAD_NETWORK_NAME},
        {NULL, u"\\Device\\HarddiskVolume2\\parent.vhd", 0, ALLOW, STATUS_NOT_SUPPORTED},
        {NULL, u"\\\\?\\D:\\foreign\\parent.vhd", 0, ALLOW, STATUS_NOT_SUPPORTED},
        {NULL, u"Q:\\templates\\parent.vhd", 0, ALLOW, STATUS_NOT_SUPPORTED},
        {u"C:parent.vhd", NULL, 0, ALLOW, STATUS_NOT_SUPPORTED},
        {u"..\\junction\\parent.vhd", NULL, 0, ALLOW, STATUS_NOT_SUPPORTED},
        {u"..\\templates\\parent.vhd", NULL, BASE_FILE, JUNCTION, STATUS_NOT_SUPPORTED},
        {u"..\\templates\\parent.vhd", NULL, TEMPLATES, DENY, STATUS_ACCESS_DENIED},
        {u"..\\templates\\parent.vhd", NULL, BASE_FILE, DENY, STATUS_ACCESS_DENIED},
        {u"..\\templates\\parent.vhd", NULL, BASE_FILE, WRITER, STATUS_SHARING_VIOLATION},
        {u"..\\templates\\parent.vhd", NULL, BASE_FILE, MAPPING, STATUS_SHARING_VIOLATION},
        {u"..\\templates\\parent.vhd", NULL, BASE_FILE, SHORT_ID, STATUS_FILE_CORRUPT_ERROR},
        {u"..\\templates\\parent.vhd", u"C:\\work\\templates\\parent.vhd", BASE_FILE, MISSING_ID, STATUS_FILE_CORRUPT_ERROR},
        {u"missing.vhd", NULL, 0, ALLOW, STATUS_OBJECT_NAME_NOT_FOUND},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(setup(2, 1) == 0);
        entries[cases[i].node].fault = cases[i].fault;
        locator(leaf_image(), 0, "W2ku", cases[i].absolute);
        locator(leaf_image(), 1, "W2ru", cases[i].relative);
        CHECK(run_read(0, cases[i].status) == 0);
        if (cases[i].fault == MISSING_ID) CHECK(entries[BASE_FILE].opens == 1);
    }
    return 0;
}
static int aliases_and_fallback(void)
{
    for (int test = 0; test < 3; ++test) {
        CHECK(setup(2, 1) == 0);
        add_entry(ALIAS_FILE, test == 2 ? FOREIGN : OTHER, u"alias.vhd", &fixture.images[0].f);
        if (test != 0) entries[ALIAS_FILE].id = entries[BASE_FILE].id;
        locator(leaf_image(), 0, "W2ku", test == 2 ? u"D:\\foreign\\alias.vhd" : u"C:\\other\\alias.vhd");
        locator(leaf_image(), 2, "W2ru", u"..\\templates\\parent.vhd"); /* Duplicate relative locator. */
        CHECK(run_read(0, test == 1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED) == 0);
        CHECK(entries[BASE_FILE].opens == 2 && entries[ALIAS_FILE].opens == 1);
    }
    for (int same_directory = 0; same_directory <= 1; ++same_directory) {
        CHECK(setup(3, 2) == 0);
        add_entry(ALIAS_FILE, same_directory ? LEVEL : OTHER, u"alias.vhd", &fixture.images[1].f);
        entries[ALIAS_FILE].id = entries[MIDDLE_FILE].id;
        locator(leaf_image(), 0, "W2ku",
            same_directory ? u"C:\\work\\levels\\alias.vhd" : u"C:\\other\\alias.vhd");
        CHECK(run_read(0, same_directory ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED) == 0);
    }
    for (int test = 0; test != 8; ++test) {
        CHECK(setup(2, 1) == 0);
        add_entry(BASE_FILE, SNAPSHOTS, u"\u00e5.vhd", &fixture.images[0].f);
        locator(leaf_image(), 1, NULL, NULL);
        parent_name(leaf_image(), test == 3 ? u"..\\unsafe.vhd" : u"\u00e5.vhd");
        NTSTATUS expected = STATUS_SUCCESS;
        if (test == 1) {
            diff_set_locator(leaf_image(), 1, "MacX", 8192, 1, 9);
        } else if (test == 2) {
            locator(leaf_image(), 1, "W2ru", u"missing.vhd");
            expected = STATUS_OBJECT_NAME_NOT_FOUND; /* No name fallback after locators. */
        } else if (test == 3) {
            expected = STATUS_NOT_SUPPORTED;
        } else if (test == 4) {
            leaf_image()->bytes[552] ^= 1;
            expected = STATUS_FILE_CORRUPT_ERROR;
        } else if (test == 5) {
            diff_image *base = &fixture.images[0].f;
            free(base->bytes);
            CHECK(diff_init(base, 2, fixture.capacity - 512, 8192));
            base->data_phase = 1;
            expected = STATUS_FILE_CORRUPT_ERROR;
        } else if (test == 6) {
            diff_set_locator(leaf_image(), 1, "MacX", 8192, 25, 9);
            expected = STATUS_FILE_CORRUPT_ERROR; /* Whole opaque reservation overlaps data. */
        } else if (test == 7) {
            locator(leaf_image(), 1, "W2ru", u"a");
            leaf_image()->bytes[8193] = 0xd8; /* Invalid UTF-16 before path I/O. */
            expected = STATUS_NOT_SUPPORTED;
        }
        diff_seal(leaf_image());
        CHECK(run_read(0, expected) == 0);
        if (test == 2 || test == 3 || test >= 6) CHECK(entries[BASE_FILE].opens == 0);
    }
    return 0;
}

static void unc_chain(int mixed)
{
    add_entry(LEVEL, UNC_ROOT, u"snapshots", NULL);
    add_entry(CHILD_DIR, LEVEL, u"detour", NULL);
    add_entry(MIDDLE_FILE, LEVEL, u"mid.vhd", &fixture.images[1].f);
    locator(leaf_image(), 1, NULL, NULL);
    locator(leaf_image(), 0, "W2ku", u"\\\\server\\share\\snapshots\\mid.vhd");
    diff_image *middle = &fixture.images[1].f;
    if (mixed) {
        locator(middle, 1, "W2ku", u"C:\\work\\templates\\parent.vhd");
    } else {
        add_entry(TEMPLATES, UNC_ROOT, u"templates", NULL);
        add_entry(BASE_FILE, TEMPLATES, u"parent.vhd", &fixture.images[0].f);
        locator(middle, 1, "W2ru", u"detour\\..\\..\\templates\\parent.vhd");
    }
}

static void set_chain_timestamps(void)
{
    static const uint32_t timestamps[] = {631249445, UINT32_MAX, 631249446};
    for (size_t i = 1; i <= fixture.depth; ++i) {
        diff_image *image = &fixture.images[i].f;
        test_be32(image->bytes + 568, timestamps[(i - 1) % (sizeof(timestamps) / sizeof(timestamps[0]))]);
        diff_seal(image);
    }
}

static int unc_resolution(void)
{
    CHECK(setup(2, 1) == 0);
    locator(leaf_image(), 0, "W2ku", u"\\\\server\\share\\parent.vhd");
    locator(leaf_image(), 1, NULL, NULL);
    unsigned char *inactive = diff_locator(leaf_image(), 1);
    test_be32(inactive + 4, 65536);
    test_be64(inactive + 16, 49152);
    diff_seal(leaf_image());
    add_entry(BASE_FILE, UNC_ROOT, u"parent.vhd", &fixture.images[0].f);
    CHECK(run_read(0, STATUS_SUCCESS) == 0 && entries[BASE_FILE].opens == 1);

    CHECK(setup(2, 1) == 0);
    locator(leaf_image(), 0, "W2ku", u"\\\\stale\\server\\image.vhd");
    CHECK(run_read(0, STATUS_SUCCESS) == 0 && remote_opens == 0);
    static const WCHAR *const invalid[] = {
        u"\\\\\\server\\share\\x.vhd", u"\\\\server\\\\x.vhd", u"\\\\server\\share",
        u"\\\\.\\C:\\x.vhd", u"\\\\?\\UNC\\server\\share\\x.vhd",
        u"\\\\server\\IPC$\\x.vhd", u"\\\\server\\share\\..\\x.vhd", u"//server/share/x.vhd",
        u"\\\\server\\share\\@GMT-2025.01.02-03.04.05\\base.vhd"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(setup(2, 1) == 0);
        locator(leaf_image(), 1, "W2ku", invalid[i]);
        CHECK(run_read(0, STATUS_NOT_SUPPORTED) == 0 && remote_opens == 0);
    }
    for (int mixed = 0; mixed <= 1; ++mixed) {
        CHECK(setup(2, 2) == 0);
        unc_chain(mixed);
        /* A local absolute match suppresses the remote relative candidate. */
        if (mixed) {
            locator(&fixture.images[1].f, 1, "W2ru", u"detour\\..\\..\\templates\\absent.vhd");
            locator(&fixture.images[1].f, 2, "W2ku", u"C:\\work\\templates\\parent.vhd");
        }
        set_chain_timestamps();
        CHECK(run_read(0, STATUS_SUCCESS) == 0 && remote_opens != 0);
    }
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    locator(&fixture.images[1].f, 1, "W2ru", u"..\\..\\templates\\parent.vhd");
    CHECK(run_read(0, STATUS_NOT_SUPPORTED) == 0);
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    entries[UNC_ROOT].fault = NO_REMOTE_ID;
    entries[LEVEL].fault = NO_REMOTE_ID;
    entries[BASE_FILE].fault = NO_VOLUME_INFO;
    CHECK(run_read(0, STATUS_SUCCESS) == 0);
    for (int fault = DENY; fault <= NO_REMOTE_ID; ++fault) {
        const NTSTATUS expected[] = {STATUS_ACCESS_DENIED, STATUS_NOT_SUPPORTED, STATUS_SHARING_VIOLATION,
            STATUS_SHARING_VIOLATION, STATUS_FILE_CORRUPT_ERROR, STATUS_FILE_CORRUPT_ERROR, STATUS_NOT_SUPPORTED};
        CHECK(setup(3, 2) == 0);
        unc_chain(0);
        entries[BASE_FILE].fault = fault;
        CHECK(run_read(1, expected[fault - DENY]) == 0);
    }
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    locator(&fixture.images[1].f, 0, "W2ku", u"\\\\server\\other\\parent.vhd");
    locator(&fixture.images[1].f, 1, NULL, NULL);
    add_entry(BASE_FILE, UNC_SECOND_ROOT, u"parent.vhd", &fixture.images[0].f);
    CHECK(run_read(0, STATUS_SUCCESS) == 0);
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    diff_image *middle = &fixture.images[1].f;
    memcpy(middle->bytes + 552, middle->bytes + 68, 16);
    locator(middle, 1, "W2ru", u"mid.vhd");
    CHECK(run_read(0, STATUS_FILE_CORRUPT_ERROR) == 0);
    CHECK(entries[MIDDLE_FILE].opens == 2);

    /* Same bytes exposed by a second provider with a different identity. */
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    middle = &fixture.images[1].f;
    memcpy(middle->bytes + 552, middle->bytes + 68, 16);
    locator(middle, 1, "W2ku", u"\\\\server\\other\\alias.vhd");
    add_entry(ALIAS_FILE, UNC_SECOND_ROOT, u"alias.vhd", middle);
    entries[ALIAS_FILE].fault = UNSCOPED_ID;
    CHECK(run_read(0, STATUS_FILE_CORRUPT_ERROR) == 0 && entries[ALIAS_FILE].opens == 1);

    CHECK(setup(2, 1) == 0);
    locator(leaf_image(), 0, "W2ku", u"\\\\server\\share\\missing.vhd");
    locator(leaf_image(), 1, "W2ku", u"\\\\server\\share\\parent.vhd");
    add_entry(BASE_FILE, UNC_ROOT, u"parent.vhd", &fixture.images[0].f);
    CHECK(run_read(0, STATUS_SUCCESS) == 0 && entries[UNC_ROOT].opens == 2);

    for (int alias = 0; alias <= 4; ++alias) {
        CHECK(setup(2, 1) == 0);
        locator(leaf_image(), 0, "W2ku", u"\\\\server\\share\\base.vhd");
        locator(leaf_image(), 1, "W2ku", alias == 2 ? u"\\\\server\\other\\copy.vhd" : u"\\\\server\\share\\copy.vhd");
        add_entry(BASE_FILE, UNC_ROOT, u"base.vhd", &fixture.images[0].f);
        add_entry(ALIAS_FILE, alias == 2 ? UNC_SECOND_ROOT : UNC_ROOT, u"copy.vhd", &fixture.images[0].f);
        if (alias != 0) entries[ALIAS_FILE].id = entries[BASE_FILE].id;
        if (alias == 3) entries[ALIAS_FILE].fault = entries[BASE_FILE].fault = LEGACY_ID;
        if (alias == 4) entries[ALIAS_FILE].fault = entries[BASE_FILE].fault = UNSCOPED_ID;
        CHECK(run_read(0, alias == 1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED) == 0);
    }
    return 0;
}

static int remote_leaves(void)
{
    static WCHAR path[] = u"\\??\\UnC\\server\\share\\leaf.vhd";
    UNICODE_STRING name = {sizeof(path) - sizeof(WCHAR), sizeof(path), path};
    for (unsigned type = 2; type <= 4; ++type) {
        CHECK(setup(type == 3 ? 3 : 2, 1) == 0);
        diff_image *file = type == 4 ? leaf_image() : &fixture.images[0].f;
        add_entry(LEAF_FILE, UNC_ROOT, u"leaf.vhd", file);
        entries[UNC_ROOT].fault = NO_REMOTE_ID;
        entries[LEAF_FILE].fault = type == 4 ? UNSCOPED_ID : NO_REMOTE_ID;
        if (type == 4) {
            locator(file, 1, "W2ru", u"parent.vhd");
            add_entry(BASE_FILE, UNC_ROOT, u"parent.vhd", &fixture.images[0].f);
            entries[BASE_FILE].fault = UNSCOPED_ID;
        }
        vhd_kernel_storage backing = {0};
        vhd_kernel_chain *owner = NULL;
        vhd_ro_image image = {0};
        CHECK(vhd_kernel_open_readonly(&backing, &name, FILE_SHARE_READ, fixture.capacity, &owner, &image) == STATUS_SUCCESS);
        CHECK(image.info.disk_type == type && (owner != NULL) == (type == 4));
        CHECK(entries[LEAF_FILE].opens == 1 && entries[LEAF_FILE].live == 1 && backing.remote);
        CHECK(entries[UNC_ROOT].live == (type == 4 ? 1u : 0u));
        unsigned char buffer[512];
        vhd_io_result read = owner ? vhd_kernel_chain_read(owner, 1024, buffer, sizeof(buffer)) :
            vhd_ro_image_read(&image, 1024, buffer, sizeof(buffer));
        CHECK_IO(read, VHD_OK, sizeof(buffer));
        if (type == 4)
            for (size_t i = 0; i < sizeof(buffer); ++i)
                CHECK(buffer[i] == chain_expected(&fixture, 1024 + i));
        vhd_kernel_chain_close(&owner);
        vhd_ro_image_close(&image);
        vhd_kernel_storage_close(&backing);
        CHECK(all_released() == 0);
        chain_dispose(&fixture);
    }
    return 0;
}

enum write_fault { WRITE_OK, WRITE_MISSING, WRITE_UUID, WRITE_CAPACITY,
                   WRITE_ALIAS, WRITE_DENIED, WRITE_WRITER, WRITE_MAPPING, WRITE_READ,
                   WRITE_ALLOC, WRITE_DEPTH, WRITE_BUDGET };
static size_t first_writer_allocations;

static int budget_check(const vhd_ro_member *leaf, const vhd_ro_chain_host *host,
                        const vhd_allocator *allocator, const void *target, vhd_flush_scope scope)
{
    vhd_ro_chain *owner = NULL;
    vhd_ro_ancestry usage = {0};
    vhd_dynamic_image image = {0};
    CHECK(vhd_ro_ancestry_open(leaf, host, allocator, fixture.capacity, host->context, &owner, &usage) == VHD_OK);
    size_t base = fixture.images[0].f.count, overlay = fixture.images[1].f.count;
    CHECK(usage.binding->parent_links == 1 && usage.bat_entries == base + overlay &&
        usage.overlay_bat_entries == overlay && usage.overlay_allocated_extents == overlay - (overlay + 1) / 3 &&
        usage.allocated_extents == base - (base + 1) / 3 + overlay - (overlay + 1) / 3);
    vhd_ro_ancestry limited = usage;
    limited.bat_entries = VHD_IMAGE_MAX_BAT_ENTRIES;
    CHECK(vhd_dynamic_image_open_child(&image, leaf->storage, allocator, fixture.capacity,
        target, host->context, &limited, scope, writable_leaf->limit) == VHD_OUT_OF_RANGE);
    limited = usage;
    --limited.overlay_bat_entries;
    CHECK(vhd_dynamic_image_open_child(&image, leaf->storage, allocator, fixture.capacity,
        target, host->context, &limited, scope, writable_leaf->limit) == VHD_OUT_OF_RANGE);
    limited = usage;
    limited.allocated_extents = VHD_IMAGE_MAX_EXTENTS;
    CHECK(vhd_dynamic_image_open_child(&image, leaf->storage, allocator, fixture.capacity,
        target, host->context, &limited, scope, writable_leaf->limit) == VHD_OUT_OF_RANGE);
    CHECK(image.writer == NULL);
    vhd_ro_chain_close(&owner);
    return 0;
}

static int writes(uint32_t base, int ram, size_t depth, enum write_fault fault, size_t fail, int remote)
{
    CHECK(setup(base, depth) == 0);
    if (remote) unc_chain(0);
    set_chain_timestamps();
    diff_image *image = leaf_image();
    diff_image *middle = depth >= 2 ? &fixture.images[1].f : NULL;
    vhd_status expected_status = VHD_OK;
    if (depth >= 3 && fault == WRITE_OK) {
        /* A deeper referrer switches volumes through its absolute locator. */
        add_entry(BASE_FILE, FOREIGN, u"parent.vhd", &fixture.images[0].f);
        locator(middle, 0, "W2ku", u"D:\\foreign\\parent.vhd");
        locator(middle, 1, NULL, NULL);
    }
    switch (fault) {
    case WRITE_OK: break;
    case WRITE_MISSING:
        entries[BASE_FILE].name = NULL; expected_status = VHD_END_OF_FILE; break;
    case WRITE_UUID:
        middle->bytes[552] ^= 0x80;
        diff_seal(middle); expected_status = VHD_PARENT_MISMATCH; break;
    case WRITE_CAPACITY:
        /* The underlying fixed image remains independently valid. */
        free(fixture.images[0].f.bytes);
        CHECK(diff_init(&fixture.images[0].f, 2, fixture.capacity - 512, 8192));
        fixture.images[0].f.data_phase = 1;
        expected_status = VHD_PARENT_MISMATCH; break;
    case WRITE_ALIAS:
        add_entry(ALIAS_FILE, SNAPSHOTS, u"alias.vhd", image);
        entries[ALIAS_FILE].id = entries[LEAF_FILE].id;
        memcpy(middle->bytes + 552, image->bytes + 68, 16);
        locator(middle, 1, "W2ru", u"..\\shots\\alias.vhd");
        expected_status = VHD_INVALID_BINDING; break;
    case WRITE_DENIED:
        entries[BASE_FILE].fault = DENY; expected_status = VHD_IO_ERROR; break;
    case WRITE_WRITER:
        entries[BASE_FILE].fault = WRITER; expected_status = VHD_IO_ERROR; break;
    case WRITE_MAPPING:
        entries[MIDDLE_FILE].fault = MAPPING; expected_status = VHD_IO_ERROR; break;
    case WRITE_READ:
        fixture.images[0].f.fail_at = fixture.images[0].f.reads + 1;
        expected_status = VHD_IO_ERROR; break;
    case WRITE_ALLOC:
        fail_alloc = fail; expected_status = VHD_NO_MEMORY; break;
    case WRITE_DEPTH:
    case WRITE_BUDGET:
        expected_status = VHD_OUT_OF_RANGE; break;
    }
    for (size_t block = 0; block < image->count; ++block) {
        size_t at = diff_block_start(image, block);
        for (size_t sector = 0; sector < image->block / 512; ++sector)
            if (!(image->bytes[at + sector / 8] & (128u >> (sector % 8))))
                memset(image->bytes + at + image->bitmap + sector * 512, 0, 512);
    }
    image->bytes[84] = 0;
    diff_seal(image);
    chain_capture(&fixture);
    vhd_memory_storage memory;
    CHECK(vhd_memory_storage_init(&memory, 4u * 1024u * 1024u) == VHD_OK);
    CHECK_IO(vhd_storage_write_exact(&memory.storage, 0, image->bytes, image->size), VHD_OK, image->size);
    memory.storage.flush_scope = ram ? VHD_FLUSH_VOLATILE : VHD_FLUSH_HOST;
    memory.storage.flags &= ~(uint32_t)VHD_STORAGE_RESIZABLE;
    memory.storage.set_length = NULL;
    writable_leaf = &memory;
    unsigned char *expected = malloc((size_t)fixture.capacity);
    CHECK(expected != NULL);
    if (fault == WRITE_OK)
        for (size_t i = 0; i < (size_t)fixture.capacity; ++i) expected[i] = chain_expected(&fixture, i);
    for (int pass = 0; pass <= (fault == WRITE_OK); ++pass) {
        if (ram && pass == 1) {
            memory.length = 0;
            CHECK_IO(vhd_storage_write_exact(&memory.storage, 0, image->bytes, image->size),
                VHD_OK, image->size);
            for (size_t i = 0; i < (size_t)fixture.capacity; ++i) expected[i] = chain_expected(&fixture, i);
        }
        UNICODE_STRING name = {sizeof(leaf_path) - sizeof(WCHAR), sizeof(leaf_path), leaf_path};
        vhd_kernel_storage leaf = {0}, *source = NULL;
        vhd_kernel_chain *owner = NULL;
        vhd_ro_member member = {0};
        vhd_ro_chain_host host = {0};
        vhd_differencing_image target = {0};
        vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
        NTSTATUS acquired = ram ?
            vhd_kernel_chain_acquire_source(&leaf, &name, &owner, &source, &member, &host) :
            vhd_kernel_chain_acquire_write(&leaf, &name, &owner, &member, &host);
        if (acquired != STATUS_SUCCESS) {
            CHECK(fault == WRITE_ALLOC && acquired == STATUS_INSUFFICIENT_RESOURCES);
            vhd_kernel_storage_close(&leaf);
            CHECK(all_released() == 0 && chain_preserved(&fixture));
            break;
        }
        vhd_status opened = expected_status;
        if (ram) {
            CHECK(member.storage == &source->storage && member.identity == owner->source_identity);
            leaf.storage = memory.storage;
            member.storage = &leaf.storage;
        }
        if (fault == WRITE_BUDGET) {
            CHECK(budget_check(&member, &host, &allocator,
                ram ? (const void *)&leaf : member.identity, memory.storage.flush_scope) == 0);
        } else if (ram) {
            opened = vhd_differencing_image_open_volatile(&target, &member, &host, &allocator, fixture.capacity,
                owner, &leaf, memory.limit);
        } else {
            opened = vhd_differencing_image_open(&target, &member, &host, &allocator, fixture.capacity, owner);
        }
        if (fault == WRITE_ALLOC && opened == VHD_IO_ERROR) {
            CHECK(vhd_kernel_chain_status(owner, opened) == STATUS_INSUFFICIENT_RESOURCES);
            opened = VHD_NO_MEMORY;
        }
        if (opened != expected_status)
            fprintf(stderr, "writer fault %d at depth %zu: got %d expected %d\n",
                (int)fault, depth, (int)opened, (int)expected_status);
        CHECK(opened == expected_status);
        if (opened != VHD_OK) {
            CHECK(target.target.writer == NULL && target.parent == NULL && target.live == 0);
            CHECK(memory.length == image->size && !memcmp(memory.data, image->bytes, image->size));
            vhd_kernel_chain_close(&owner);
            vhd_kernel_storage_close(&leaf);
            CHECK(all_released() == 0 && chain_preserved(&fixture));
            break;
        }
        CHECK(entries[BASE_FILE].live == 1 && entries[entries[BASE_FILE].parent].live == 1);
        CHECK(entries[LEAF_FILE].opens == (size_t)pass + 1 && entries[LEAF_FILE].live == 1);
        const vhd_chain_binding *binding = target.target.binding.ancestors;
        CHECK(binding->parent_links == depth - 1 && binding->identity_domain == owner);
        for (size_t i = 1; i < depth; ++i)
            CHECK(binding->overlays[i - 1].storage->context == &fixture.images[i].f);
        vhd_sparse_writer_info writer_info;
        CHECK(vhd_sparse_writer_get_info(target.target.writer, &writer_info) == VHD_OK &&
              writer_info.parent_links == depth && target.target.zero_aware_write == 0);
        if (pass == 0) {
            first_writer_allocations = allocations;
            if (depth == 2) {
                /* A sector absent from the target and intermediate reaches
                 * the base. Offset zero instead reaches the intermediate. */
                const uint64_t offsets[] = {1024, 0};
                for (size_t level = 0; level < 2; ++level) {
                    diff_image *parent_image = &fixture.images[level].f;
                    unsigned char byte = 0x55;
                    parent_image->fail_at = parent_image->reads + 1;
                    CHECK_IO(vhd_sparse_writer_read_at(target.target.writer, offsets[level], &byte, 1),
                        VHD_IO_ERROR, 0);
                    parent_image->fail_at = parent_image->reads + 1;
                    CHECK_IO(vhd_dynamic_image_write(&target.target, offsets[level] + 1, &byte, 1),
                        VHD_IO_ERROR, 0);
                    parent_image->fail_at = 0;
                }
            }
            const unsigned char data[] = {0x32, 0x66, 0x77, 0x72, 0x44};
            unsigned char sector[512];
            memset(sector, 0x73, sizeof(sector));
            CHECK_IO(vhd_dynamic_image_write(&target.target, 512, sector, sizeof(sector)),
                VHD_OK, sizeof(sector));
            memcpy(expected + 512, sector, sizeof(sector));
            size_t offset = image->block - 2;
            CHECK_IO(vhd_dynamic_image_write(&target.target, offset, data, sizeof(data)), VHD_OK, sizeof(data));
            memcpy(expected + offset, data, sizeof(data));
            unsigned char verified[sizeof(data)];
            CHECK_IO(vhd_sparse_writer_read_at(target.target.writer, offset, verified, sizeof(verified)),
                VHD_OK, sizeof(verified));
            CHECK(memcmp(verified, data, sizeof(data)) == 0);
            const size_t zero_start = image->block - 71, zero_length = 612;
            vhd_sparse_writer_zero_result zero =
                vhd_sparse_writer_zero_at(target.target.writer, zero_start, zero_length);
            CHECK(zero.status == VHD_OK && zero.logical_transferred == zero_length);
            memset(expected + zero_start, 0, zero_length);
            CHECK(vhd_sparse_writer_flush(target.target.writer) == VHD_OK);
        }
        unsigned char buffer[1031];
        for (size_t off = 0; off < (size_t)fixture.capacity; off += sizeof(buffer)) {
            size_t remaining = (size_t)fixture.capacity - off;
            size_t n = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
            CHECK_IO(vhd_sparse_writer_read_at(target.target.writer, off, buffer, n), VHD_OK, n);
            CHECK(memcmp(buffer, expected + off, n) == 0);
        }
        CHECK(memcmp(memory.data + 512, image->bytes + 512, 1024) == 0);
        vhd_differencing_image_close(&target);
        vhd_kernel_chain_close(&owner);
        vhd_kernel_storage_close(&leaf);
        CHECK(all_released() == 0 && chain_preserved(&fixture));
    }
    free(expected);
    vhd_memory_storage_destroy(&memory);
    chain_dispose(&fixture);
    return 0;
}

int main(void)
{
    CHECK(locations() == 0 && policy() == 0 && aliases_and_fallback() == 0 && unc_resolution() == 0 && remote_leaves() == 0);
    for (uint32_t base = 2; base <= 3; ++base) {
        CHECK(setup(base, 2) == 0);
        set_chain_timestamps();
        CHECK(run_read(0, STATUS_SUCCESS) == 0);
        CHECK(setup(base, 2) == 0 && run_read(1, STATUS_SUCCESS) == 0);
        for (int ram = 0; ram <= 1; ++ram) {
            CHECK(writes(base, ram, 1, WRITE_OK, 0, 0) == 0);
            CHECK(writes(base, ram, 2, WRITE_OK, 0, 0) == 0);
            CHECK(writes(base, ram, 2, WRITE_OK, 0, 1) == 0);
            CHECK(writes(base, ram, VHD_RO_MAX_LINKS, WRITE_OK, 0, 0) == 0);
        }
    }
    for (int ram = 0; ram <= 1; ++ram) {
        CHECK(writes(2, ram, 2, WRITE_UUID, 0, 1) == 0);
        CHECK(writes(2, ram, 2, WRITE_CAPACITY, 0, 1) == 0);
        for (enum write_fault fault = WRITE_MISSING; fault <= WRITE_READ; ++fault)
            CHECK(writes(2, ram, 2, fault, 0, 0) == 0);
        CHECK(writes(3, ram, VHD_RO_MAX_LINKS + 1, WRITE_DEPTH, 0, 0) == 0);
        CHECK(writes(3, ram, 2, WRITE_BUDGET, 0, 0) == 0);
        CHECK(writes(3, ram, 2, WRITE_OK, 0, 0) == 0);
        for (size_t fail = 1; fail <= first_writer_allocations; ++fail)
            CHECK(writes(3, ram, 2, WRITE_ALLOC, fail, 0) == 0);
    }
    CHECK(setup(2, 2) == 0 && run_read(1, STATUS_SUCCESS) == 0);
    size_t calls = allocations, lookups = operations;
    for (size_t fail = 1; fail <= calls; ++fail) {
        CHECK(setup(2, 2) == 0);
        fail_alloc = fail;
        CHECK(run_read(1, STATUS_INSUFFICIENT_RESOURCES) == 0);
    }
    for (size_t fail = 1; fail <= lookups; ++fail) {
        CHECK(setup(2, 2) == 0);
        fail_operation = fail;
        CHECK(run_read(1, STATUS_ACCESS_DENIED) == 0);
    }
    CHECK(setup(2, 2) == 0);
    unc_chain(0);
    CHECK(run_read(1, STATUS_SUCCESS) == 0);
    lookups = operations;
    for (size_t fail = 1; fail <= lookups; ++fail) {
        CHECK(setup(2, 2) == 0);
        unc_chain(0);
        fail_operation = fail;
        CHECK(run_read(1, STATUS_ACCESS_DENIED) == 0);
    }
    puts("Kernel local and UNC parent walks, HOST/RAM chains, identity, persistence and cleanup PASS");
    return 0;
}
