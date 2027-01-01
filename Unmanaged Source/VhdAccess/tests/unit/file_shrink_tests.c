/* Execute the complete production adapter and real DR admission with controlled
 * native calls. This is not Windows/NTFS runtime qualification. */
#include "differencing_fixture.h"
#include "writer_test.h"
#define CHECK WT_CHECK
#include <wchar.h>
#include <stddef.h>

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef int64_t LONGLONG;
typedef uint16_t USHORT;
typedef unsigned char UCHAR, BOOLEAN;
typedef void *HANDLE;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { NTSTATUS Status; size_t Information; } IO_STATUS_BLOCK;
typedef struct { LARGE_INTEGER AllocationSize, EndOfFile; ULONG NumberOfLinks; BOOLEAN DeletePending, Directory; } FILE_STANDARD_INFORMATION;
typedef struct { LARGE_INTEGER EndOfFile; } FILE_END_OF_FILE_INFORMATION;
typedef struct { LARGE_INTEGER AllocationSize; } FILE_ALLOCATION_INFORMATION;
typedef struct { ULONG DeviceType, Characteristics; } FILE_FS_DEVICE_INFORMATION;
typedef struct { ULONG FileSystemAttributes; int32_t MaximumComponentNameLength; int32_t FileSystemNameLength; wchar_t FileSystemName[1]; } FILE_FS_ATTRIBUTE_INFORMATION;
typedef struct { ULONG FileAttributes, ReparseTag; } FILE_ATTRIBUTE_TAG_INFORMATION;
typedef struct { USHORT Length, MaximumLength; wchar_t *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { HANDLE RootDirectory; PUNICODE_STRING Name; ULONG Attributes; } OBJECT_ATTRIBUTES;
typedef struct { void *SectionObjectPointer; } FILE_OBJECT, *PFILE_OBJECT;
typedef void *PACCESS_TOKEN;
typedef int SECURITY_IMPERSONATION_LEVEL;
typedef struct { ULONG LowPart; int32_t HighPart; } LUID;
typedef struct { LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime; ULONG FileAttributes; } FILE_BASIC_INFORMATION;
#define SecurityAnonymous 0
#define SecurityImpersonation 2
#define STATUS_BAD_IMPERSONATION_LEVEL ((NTSTATUS)0xc00000a5u)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xc0000003u)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)UINT32_C(0xc0000010))
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xc0000002u)
#define FileBasicInformation 4
#define OBJ_DONT_REPARSE 8u
#define FILE_LIST_DIRECTORY FILE_READ_DATA
static int remote_impersonating = 1;
static ULONG remote_logon = 1000;
static int remote_level = SecurityImpersonation;
static NTSTATUS remote_tag_status, remote_basic_status;
static size_t basic_queries, volume_queries;
static NTSTATUS remote_read_error;
static void *PsGetCurrentThread(void) { return &remote_level; }
static void *PsGetCurrentProcess(void) { return &remote_logon; }
static PACCESS_TOKEN PsReferenceImpersonationToken(void *thread, BOOLEAN *copy, BOOLEAN *effective,
    SECURITY_IMPERSONATION_LEVEL *level)
{
    CHECK(thread == &remote_level);
    *copy = *effective = 0;
    *level = remote_level;
    return remote_impersonating ? &remote_level : NULL;
}
static void PsDereferenceImpersonationToken(PACCESS_TOKEN token) { CHECK(token == &remote_level); }
static PACCESS_TOKEN PsReferencePrimaryToken(void *process) { CHECK(process == &remote_logon); return process; }
static void PsDereferencePrimaryToken(PACCESS_TOKEN token) { CHECK(token == &remote_logon); }
static NTSTATUS SeQueryAuthenticationIdToken(void *token, LUID *id)
{
    CHECK(token);
    *id = (LUID){remote_logon, 0};
    return 0;
}
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_END_OF_FILE ((NTSTATUS)0xc0000011u)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xc000000fu)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034u)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xc000003au)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000du)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bbu)
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xc0000043u)
#define STATUS_FILE_CORRUPT_ERROR ((NTSTATUS)0xc0000102u)
#define STATUS_FILE_INVALID ((NTSTATUS)0xc0000098u)
#define STATUS_FILE_TOO_LARGE ((NTSTATUS)0xc0000904u)
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)0xc00000a2u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009au)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185u)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022u)
#define MAXULONG UINT32_MAX
#define FILE_READ_ATTRIBUTES 1u
#define SYNCHRONIZE 2u
#define FILE_READ_DATA 4u
#define FILE_WRITE_DATA 8u
#define OBJ_KERNEL_HANDLE 1u
#define OBJ_CASE_INSENSITIVE 2u
#define OBJ_FORCE_ACCESS_CHECK 4u
#define FILE_ATTRIBUTE_NORMAL 0u
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400u
#define FILE_ATTRIBUTE_SPARSE_FILE 0x200u
#define FILE_ATTRIBUTE_COMPRESSED 0x800u
#define FILE_ATTRIBUTE_OFFLINE 0x1000u
#define FILE_ATTRIBUTE_ENCRYPTED 0x4000u
#define FILE_SHARE_READ 1u
#define FILE_OPEN 1u
#define FILE_DIRECTORY_FILE 1u
#define FILE_NON_DIRECTORY_FILE 2u
#define FILE_SYNCHRONOUS_IO_NONALERT 4u
#define FILE_OPEN_REPARSE_POINT 8u
#define FILE_REMOTE_DEVICE 0x10u
#define FILE_REMOVABLE_MEDIA 1u
#define PagedPool 1u
#define KernelMode 0
#define FileStandardInformation 5
#define FileAttributeTagInformation 35
#define FileFsDeviceInformation 4
#define FileFsAttributeInformation 5
#define FileEndOfFileInformation 20
#define FileAllocationInformation 19
#define FIELD_OFFSET(t, f) ((ULONG)offsetof(t, f))
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RTL_CONSTANT_STRING(s) {(USHORT)(sizeof(s)-sizeof(wchar_t)), (USHORT)sizeof(s), (wchar_t *)(s)}

#ifndef FILE_SHRINK_TEST_CAPACITY
#define FILE_SHRINK_TEST_CAPACITY 65536
#endif
static unsigned char bytes[FILE_SHRINK_TEST_CAPACITY];
static uint64_t eof, fixture_allocation;
static ULONG characteristics, fixture_attributes;
static int not_ntfs, fs_name_short, mapped, deleted, fixture_directory, query_bad, set_effect, pending;
static NTSTATUS create_status, query_status, set_status, flush_status, write_status;
static size_t calls, reads, writes, sets, queries, flushes, waits, handles, references, pools;
static size_t allocation_sets, tag_queries, create_calls;
static int allocation_effect, allocation_query_bad, allocation_eof_bad, tag_bad, trace_enabled;
static NTSTATUS allocation_status, allocation_query_status, tag_status;
static ULONG tag_second_attributes;
static char native_trace[32];
static size_t native_trace_length;
static ULONG requested_access, requested_share, requested_options, requested_attributes;
static FILE_OBJECT fixture_object;
static void *object_type, **IoFileObjectType = &object_type;
static NTSTATUS ZwWaitForSingleObject(HANDLE, BOOLEAN, void *);
static NTSTATUS ZwReadFile(HANDLE, void *, void *, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, void *);
static NTSTATUS ZwWriteFile(HANDLE, void *, void *, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, void *);
static NTSTATUS ZwFlushBuffersFile(HANDLE, IO_STATUS_BLOCK *);
static NTSTATUS ZwQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, int);
static NTSTATUS ZwSetInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, int);
static NTSTATUS ZwQueryVolumeInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, int);
static NTSTATUS ZwCreateFile(HANDLE *, ULONG, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, void *, ULONG, ULONG, ULONG, ULONG, void *, ULONG);
static NTSTATUS ObReferenceObjectByHandle(HANDLE, ULONG, void *, int, void **, void *);
static void ObDereferenceObject(void *);
static NTSTATUS ZwClose(HANDLE);
static BOOLEAN MmDoesFileHaveUserWritableReferences(void *);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static BOOLEAN MmCanFileBeTruncated(void *, LARGE_INTEGER *);
#endif
static BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING *, const UNICODE_STRING *, BOOLEAN);
static void InitializeObjectAttributes(OBJECT_ATTRIBUTES *, PUNICODE_STRING, ULONG, HANDLE, void *);
static void *ExAllocatePoolZero(ULONG, size_t, ULONG);
static void ExFreePoolWithTag(void *, ULONG);

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmultichar" /* Native pool-tag constant. */
#endif
#include "file_shrink_body.inc"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static void native_event(char event)
{ if (trace_enabled) { CHECK(native_trace_length < sizeof(native_trace)); native_trace[native_trace_length++] = event; } }
static void InitializeObjectAttributes(OBJECT_ATTRIBUTES *a, PUNICODE_STRING name, ULONG flags, HANDLE root, void *security)
{ (void)security; *a = (OBJECT_ATTRIBUTES){root, name, flags}; }
static BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING *a, const UNICODE_STRING *b, BOOLEAN insensitive)
{ (void)insensitive; return (BOOLEAN)(a->Length == b->Length && !memcmp(a->Buffer, b->Buffer, a->Length)); }
static BOOLEAN MmDoesFileHaveUserWritableReferences(void *p) { (void)p; return (BOOLEAN)(mapped == 1); }
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static BOOLEAN MmCanFileBeTruncated(void *p, LARGE_INTEGER *n)
{ CHECK(p == &fixture_object && n == NULL); return (BOOLEAN)(mapped != 2); }
#endif
#if VHD_KERNEL_DEFERRED_MAINTENANCE
static int fail_pool_allocation;
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static size_t fault_write_at;
static ULONG fault_write_prefix;
static NTSTATUS fault_write_status;
#endif
static void *ExAllocatePoolZero(ULONG pool, size_t n, ULONG tag)
{
    (void)tag;
    if (pool != PagedPool) return NULL;
#if VHD_KERNEL_DEFERRED_MAINTENANCE
    if (fail_pool_allocation) return NULL;
#endif
    void *p = calloc(1, n); if (p) ++pools; return p;
}
static void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; CHECK(pools && p); --pools; free(p); }
static NTSTATUS ZwCreateFile(HANDLE *h, ULONG access, OBJECT_ATTRIBUTES *a, IO_STATUS_BLOCK *io,
    void *size, ULONG attr, ULONG share, ULONG disposition, ULONG options, void *ea, ULONG ea_size)
{
    (void)size; (void)attr; (void)ea; (void)ea_size; ++calls; ++create_calls;
    CHECK(disposition == FILE_OPEN);
    requested_access = access; requested_share = share; requested_options = options; requested_attributes = a->Attributes;
    if (!NT_SUCCESS(create_status)) return create_status;
    CHECK(!handles); ++handles; *h = bytes; io->Status = STATUS_SUCCESS; return STATUS_SUCCESS;
}
static NTSTATUS ObReferenceObjectByHandle(HANDLE h, ULONG access, void *type, int mode, void **out, void *info)
{ (void)access; (void)type; (void)mode; (void)info; CHECK(h == bytes); ++references; *out = &fixture_object; return STATUS_SUCCESS; }
static void ObDereferenceObject(void *p) { CHECK(p == &fixture_object && references); --references; }
static NTSTATUS ZwClose(HANDLE h) { CHECK(h == bytes && handles); --handles; return STATUS_SUCCESS; }
static NTSTATUS ZwWaitForSingleObject(HANDLE h, BOOLEAN alert, void *timeout)
{ (void)alert; (void)timeout; CHECK(h == bytes); ++waits; return STATUS_SUCCESS; }
static NTSTATUS ZwReadFile(HANDLE h, void *event, void *apc, void *context, IO_STATUS_BLOCK *io,
    void *buffer, ULONG n, LARGE_INTEGER *position, void *key)
{
    (void)event; (void)apc; (void)context; (void)key; CHECK(h == bytes); ++calls; ++reads;
    if (remote_read_error) { io->Information = 0; return remote_read_error; }
    uint64_t off = (uint64_t)position->QuadPart;
    if (off > eof || n > eof - off) { io->Information = 0; return STATUS_END_OF_FILE; }
    memcpy(buffer, bytes + (size_t)off, n); io->Information = n; io->Status = STATUS_SUCCESS; return STATUS_SUCCESS;
}
static NTSTATUS ZwWriteFile(HANDLE h, void *event, void *apc, void *context, IO_STATUS_BLOCK *io,
    void *buffer, ULONG n, LARGE_INTEGER *position, void *key)
{
    (void)event; (void)apc; (void)context; (void)key; CHECK(h == bytes); ++calls; ++writes;
    uint64_t off = (uint64_t)position->QuadPart; CHECK(off <= eof && off + n <= sizeof(bytes));
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (fault_write_at == writes) { CHECK(fault_write_prefix < n); n = fault_write_prefix; }
#endif
    memcpy(bytes + (size_t)off, buffer, n); if (eof < off + n) eof = off + n;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (fixture_allocation < eof) fixture_allocation = eof;
    if (fault_write_at == writes) {
        io->Information = n;
        io->Status = fault_write_status;
        return fault_write_status;
    }
#endif
    io->Information = n; io->Status = write_status; return write_status;
}
static NTSTATUS ZwFlushBuffersFile(HANDLE h, IO_STATUS_BLOCK *io)
{ CHECK(h == bytes); ++calls; ++flushes; io->Status = flush_status; return flush_status; }
static NTSTATUS ZwQueryInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *out, ULONG n, int cls)
{
    CHECK(h == bytes); ++calls;
    if (cls == FileBasicInformation) {
        FILE_BASIC_INFORMATION *basic = out;
        CHECK(n == sizeof(*basic));
        ++basic_queries;
        memset(basic, 0, n);
        basic->FileAttributes = fixture_attributes;
        io->Information = n;
        return remote_basic_status;
    }
    if (cls == FileAttributeTagInformation) {
        ++tag_queries;
        if (remote_tag_status != STATUS_SUCCESS) return remote_tag_status;
        CHECK(n == sizeof(FILE_ATTRIBUTE_TAG_INFORMATION));
        *(FILE_ATTRIBUTE_TAG_INFORMATION *)out = (FILE_ATTRIBUTE_TAG_INFORMATION){
            fixture_attributes | (tag_queries == 2 ? tag_second_attributes : 0u), 0};
        io->Information = tag_queries == 2 && tag_bad ? n - 1u : n;
        io->Status = tag_queries == 2 ? tag_status : STATUS_SUCCESS;
        return tag_queries == 2 && (pending & 8) ? STATUS_PENDING : io->Status;
    }
    CHECK(cls == FileStandardInformation && n == sizeof(FILE_STANDARD_INFORMATION)); ++queries;
    native_event('Q');
    NTSTATUS observed_status = allocation_sets ? allocation_query_status : query_status;
    int observed_bad = allocation_sets ? allocation_query_bad : query_bad;
    if (!NT_SUCCESS(observed_status)) { io->Status = observed_status; return (pending & 2) ? STATUS_PENDING : observed_status; }
    FILE_STANDARD_INFORMATION *s = out; memset(s, 0, n);
    s->EndOfFile.QuadPart = observed_bad == 2 ? -1 : (LONGLONG)eof;
    s->AllocationSize.QuadPart = observed_bad == 3 ? -1 : (LONGLONG)fixture_allocation;
    s->Directory = (BOOLEAN)(fixture_directory || observed_bad == 4);
    s->DeletePending = (BOOLEAN)(deleted || observed_bad == 5);
    io->Information = observed_bad == 1 ? n - 1u : n;
    io->Status = STATUS_SUCCESS; return (pending & 2) ? STATUS_PENDING : STATUS_SUCCESS;
}
static NTSTATUS ZwQueryVolumeInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *out, ULONG n, int cls)
{
    CHECK(h == bytes); ++calls; ++volume_queries; memset(out, 0, n); io->Information = n;
    if (cls == FileFsDeviceInformation) {
        FILE_FS_DEVICE_INFORMATION *d = out; d->Characteristics = characteristics;
    } else {
        CHECK(cls == FileFsAttributeInformation);
        FILE_FS_ATTRIBUTE_INFORMATION *s = out; const wchar_t *name = not_ntfs ? L"ReFS" : L"NTFS";
        s->FileSystemNameLength = (int32_t)(4 * sizeof(wchar_t)); memcpy(s->FileSystemName, name, (size_t)s->FileSystemNameLength);
        io->Information = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + (size_t)s->FileSystemNameLength;
        if (fs_name_short) --io->Information;
    }
    io->Status = STATUS_SUCCESS; return STATUS_SUCCESS;
}
static NTSTATUS ZwSetInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *input, ULONG n, int cls)
{
    CHECK(h == bytes);
    if (cls == FileAllocationInformation) {
        CHECK(n == sizeof(FILE_ALLOCATION_INFORMATION));
        ++calls; ++sets; ++allocation_sets; native_event('A');
        uint64_t target = (uint64_t)((FILE_ALLOCATION_INFORMATION *)input)->AllocationSize.QuadPart;
        /* The real adapter must never undercut EOF or request expansion. */
        CHECK(target == eof && target < fixture_allocation);
        if (allocation_effect == 1) fixture_allocation = target + 512;
        if (allocation_effect == 2) fixture_allocation = target;
        if (allocation_eof_bad) eof += 512;
        io->Status = allocation_status; io->Information = 0;
        return (pending & 4) ? STATUS_PENDING : allocation_status;
    }
    CHECK(n == sizeof(FILE_END_OF_FILE_INFORMATION) && cls == FileEndOfFileInformation);
    native_event('E');
    ++calls; ++sets; uint64_t target = (uint64_t)((FILE_END_OF_FILE_INFORMATION *)input)->EndOfFile.QuadPart;
    CHECK(target <= eof);
    if (set_effect == 2) eof = target;
    if (set_effect == 1) eof = target + 512;
    io->Status = set_status; io->Information = 0;
    return (pending & 1) ? STATUS_PENDING : set_status;
}
static void reset(uint32_t type)
{
    CHECK(!handles && !references && !pools);
    diff_image image; CHECK(diff_init(&image, type, 8192, 4096)); CHECK(image.size <= sizeof(bytes));
    memcpy(bytes, image.bytes, image.size); eof = image.size; fixture_allocation = sizeof(bytes); free(image.bytes);
    /* The shared frozen footer deliberately has Saved State 1. Admit an
     * ordinary writable image here; admission() tests Saved State 1 separately. */
    if (type != 2) { bytes[84] = 0; test_seal_footer(bytes); memcpy(bytes + eof - 512, bytes, 512); }
    characteristics = fixture_attributes = 0; not_ntfs = fs_name_short = mapped = deleted = fixture_directory = query_bad = pending = 0;
    create_status = query_status = set_status = flush_status = write_status = STATUS_SUCCESS;
    calls = reads = writes = sets = queries = flushes = waits = 0; set_effect = 2;
    allocation_sets = tag_queries = native_trace_length = create_calls = 0;
    allocation_effect = 2;
    allocation_query_bad = allocation_eof_bad = tag_bad = trace_enabled = 0;
    allocation_status = allocation_query_status = tag_status = STATUS_SUCCESS;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    fault_write_at = fault_write_prefix = 0;
    fault_write_status = STATUS_SUCCESS;
#endif
    tag_second_attributes = 0;
    fixture_object.SectionObjectPointer = &fixture_object;
}
static UNICODE_STRING path = RTL_CONSTANT_STRING(L"image.vhd");
static void open_shrink(vhd_kernel_storage *file)
{
    NTSTATUS opened = vhd_kernel_storage_open_dynamic_shrink_at(file, NULL, &path, UINT64_C(2040000000000),
        VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1);
    CHECK(opened == STATUS_SUCCESS);
    CHECK(file->shrink_enabled && file->allocation_valid && file->write_limit == eof &&
          file->storage.set_length && file->storage.flush_scope == VHD_FLUSH_HOST &&
          (file->storage.flags & VHD_STORAGE_RESIZABLE) && !sets && !writes && !flushes && !pools);
    CHECK(requested_share == 0 && (requested_access & FILE_WRITE_DATA) &&
          (requested_options & FILE_SYNCHRONOUS_IO_NONALERT) && (requested_options & FILE_OPEN_REPARSE_POINT) &&
          (requested_attributes & OBJ_FORCE_ACCESS_CHECK));
}
static void admission(void)
{
    for (unsigned mode = 0; mode < 10; ++mode) {
        reset(mode == 0 ? 2u : mode == 1 ? 4u : 3u); vhd_kernel_storage file = {0};
        if (mode == 2) not_ntfs = 1;
        if (mode == 3) characteristics = FILE_REMOTE_DEVICE;
        if (mode == 4) characteristics = FILE_REMOVABLE_MEDIA;
        if (mode == 5) fixture_attributes = FILE_ATTRIBUTE_REPARSE_POINT;
        if (mode == 6) mapped = 1;
        if (mode == 7) deleted = 1;
        if (mode == 8) create_status = STATUS_ACCESS_DENIED;
        if (mode == 9) { bytes[84] = 1; test_seal_footer(bytes); memcpy(bytes + eof - 512, bytes, 512); }
        CHECK(!NT_SUCCESS(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path,
            UINT64_C(2040000000000), VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1)));
        CHECK(!file.storage.set_length && !(file.storage.flags & VHD_STORAGE_RESIZABLE) &&
              !handles && !references && !pools && !sets && !writes && !flushes);
    }
    reset(3); vhd_kernel_storage file = {0};
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192, 0) == STATUS_NOT_SUPPORTED && !calls);
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 0, 1) == STATUS_INVALID_PARAMETER && !calls);
    CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
    CHECK(!file.shrink_enabled && !file.storage.set_length && !(file.storage.flags & VHD_STORAGE_RESIZABLE));
    size_t before = calls;
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192, 1) == STATUS_INVALID_PARAMETER && calls == before);
    vhd_kernel_storage_close(&file);
    reset(3); file = (vhd_kernel_storage){0};
    CHECK(vhd_kernel_storage_open(&file, &path, FILE_SHARE_READ) == STATUS_SUCCESS);
    CHECK(!file.storage.flags && !file.storage.write_at && !file.storage.set_length);
    vhd_kernel_storage_close(&file);
    reset(3); file = (vhd_kernel_storage){0}; bytes[512] ^= 1;
    CHECK(!NT_SUCCESS(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192, 1)) && !handles && !pools);
}
static void success(void)
{
    for (unsigned sparse = 0; sparse < 2; ++sparse) {
        reset(3); if (sparse) fixture_allocation = 512;
        vhd_kernel_storage file = {0}; open_shrink(&file);
        uint64_t old = eof, target = old - 512, ceiling = file.append_ceiling, observed_allocation = fixture_allocation;
        unsigned char footer[512], prefix[65536]; memcpy(footer, bytes, 512);
        CHECK(vhd_storage_write_at(&file.storage, target - 512, footer, 512).status == VHD_OK);
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK && flushes == 1);
        memcpy(prefix, bytes, (size_t)target);
        size_t q = queries;
        CHECK(vhd_storage_set_length(&file.storage, target) == VHD_OK && sets == 1 && queries == q + 1);
        CHECK(file.write_limit == target && file.append_ceiling == ceiling &&
              file.allocation_valid && file.allocation_size == observed_allocation && fixture_allocation == observed_allocation);
        CHECK(!memcmp(prefix, bytes, (size_t)target));
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK && flushes == 2);
        dynamic_allocator a = {0}; vhd_dynamic_options opts = dynamic_options(&a); vhd_dynamic_reader *reader = NULL;
        CHECK(vhd_dynamic_reader_open(&file.storage, &opts, &reader).status == VHD_OK);
        CHECK(vhd_dynamic_reader_close(&reader) == VHD_OK && !a.used);
        size_t w = writes;
        CHECK(vhd_storage_write_at(&file.storage, old, footer, 512).status == VHD_OUT_OF_RANGE && writes == w);
        CHECK(vhd_storage_write_at(&file.storage, target, footer, 512).status == VHD_OK && file.write_limit == target + 512 && !file.allocation_valid);
        uint64_t length = 0;
        CHECK(vhd_storage_get_length(&file.storage, &length) == VHD_OK && length == target + 512 && file.allocation_valid);
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK && flushes == 3);
        CHECK(vhd_dynamic_reader_open(&file.storage, &opts, &reader).status == VHD_OK);
        CHECK(vhd_dynamic_reader_close(&reader) == VHD_OK && !a.used);
        vhd_kernel_storage_close(&file);
    }
}
static void bounds(void)
{
    reset(3); vhd_kernel_storage file = {0}; open_shrink(&file); size_t before = calls;
    const uint64_t invalid[] = {0, 1, 511, 513, UINT64_MAX, (uint64_t)INT64_MAX, (uint64_t)INT64_MAX + 1};
    for (size_t i = 0; i < sizeof(invalid)/sizeof(invalid[0]); ++i)
        CHECK(vhd_storage_set_length(&file.storage, invalid[i]) == VHD_OUT_OF_RANGE && calls == before);
    CHECK(vhd_storage_set_length(&file.storage, eof + 512) == VHD_OUT_OF_RANGE && calls == before);
    CHECK(vhd_storage_set_length(&file.storage, eof) == VHD_OK && calls == before);
    CHECK(!file.shrink_failure && file.write_limit == eof); vhd_kernel_storage_close(&file);
}
static void blocked(vhd_kernel_storage *file, NTSTATUS cause)
{
    size_t before = calls; uint64_t length = UINT64_MAX; unsigned char b = 0;
    CHECK(file->shrink_failure == cause && !file->allocation_valid);
    file->last_status = STATUS_SUCCESS;
    CHECK(vhd_storage_set_length(&file->storage, file->write_limit) == VHD_IO_ERROR);
    CHECK(vhd_storage_get_length(&file->storage, &length) == VHD_IO_ERROR && length == UINT64_MAX);
    CHECK(vhd_storage_read_at(&file->storage, 0, &b, 1).status == VHD_IO_ERROR);
    CHECK(vhd_storage_write_at(&file->storage, 0, &b, 1).status == VHD_IO_ERROR);
    CHECK(vhd_storage_flush(&file->storage) == VHD_IO_ERROR && calls == before &&
          file->last_status == cause && file->shrink_failure == cause);
}
static void failures(void)
{
    for (int effect = 0; effect < 3; ++effect) {
        reset(3); vhd_kernel_storage file = {0}; open_shrink(&file);
        uint64_t old = eof; size_t q = queries; NTSTATUS sink = STATUS_SUCCESS; file.error_sink = &sink;
        set_status = STATUS_IO_DEVICE_ERROR; set_effect = effect;
        CHECK(vhd_storage_set_length(&file.storage, old - 1024) == VHD_IO_ERROR && sets == 1 && queries == q);
        CHECK(file.write_limit == old && sink == STATUS_IO_DEVICE_ERROR);
        blocked(&file, STATUS_IO_DEVICE_ERROR); vhd_kernel_storage_close(&file);
    }
    for (int bad = 0; bad < 7; ++bad) {
        reset(3); vhd_kernel_storage file = {0}; open_shrink(&file); uint64_t old = eof;
        if (bad == 0) query_status = STATUS_IO_DEVICE_ERROR;
        else if (bad == 6) set_effect = 1;
        else query_bad = bad;
        CHECK(vhd_storage_set_length(&file.storage, old - 1024) == (bad == 0 ? VHD_IO_ERROR : VHD_INVALID_BACKEND));
        CHECK(file.write_limit == old && sets == 1);
        blocked(&file, bad == 0 ? STATUS_IO_DEVICE_ERROR : STATUS_FILE_CORRUPT_ERROR);
        vhd_kernel_storage_close(&file);
    }
    reset(3); vhd_kernel_storage file = {0}; open_shrink(&file);
    CHECK(vhd_storage_set_length(&file.storage, eof - 512) == VHD_OK);
    flush_status = STATUS_IO_DEVICE_ERROR;
    CHECK(vhd_storage_flush(&file.storage) == VHD_IO_ERROR); blocked(&file, STATUS_IO_DEVICE_ERROR);
    vhd_kernel_storage_close(&file);
    reset(3); file = (vhd_kernel_storage){0}; open_shrink(&file); write_status = STATUS_IO_DEVICE_ERROR;
    unsigned char b = 0;
    vhd_io_result wr = vhd_storage_write_at(&file.storage, 0, &b, 1);
    CHECK(wr.status == VHD_IO_ERROR && wr.transferred == 1); blocked(&file, STATUS_IO_DEVICE_ERROR);
    vhd_kernel_storage_close(&file);
}
static void pending_case(void)
{
    for (int fail = 0; fail < 3; ++fail) {
        reset(3); vhd_kernel_storage file = {0}; open_shrink(&file); pending = 3;
        if (fail == 1) set_status = STATUS_IO_DEVICE_ERROR;
        if (fail == 2) query_status = STATUS_IO_DEVICE_ERROR;
        CHECK(vhd_storage_set_length(&file.storage, eof - 512) == (fail ? VHD_IO_ERROR : VHD_OK));
        CHECK(waits == (fail == 1 ? 1u : 2u));
        if (fail) blocked(&file, STATUS_IO_DEVICE_ERROR);
        vhd_kernel_storage_close(&file);
    }
}
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
static void open_allocation(vhd_kernel_storage *file)
{
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(file, NULL, &path,
        UINT64_C(2040000000000), VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2) == STATUS_SUCCESS);
    CHECK(file->release_allocation && file->shrink_enabled && file->allocation_valid &&
        tag_queries == 2 && !sets && !writes && !flushes && !pools);
}
static void allocation_admission(void)
{
    const ULONG unsafe[] = {FILE_ATTRIBUTE_SPARSE_FILE, FILE_ATTRIBUTE_COMPRESSED,
                           FILE_ATTRIBUTE_REPARSE_POINT};
    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        reset(3); vhd_kernel_storage file = {0};
        /* Change the independently queried attributes only after open_at. */
        tag_second_attributes = unsafe[i];
        CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192,
            VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2) == STATUS_NOT_SUPPORTED);
        CHECK(tag_queries == 2 && !file.storage.set_length && !sets && !writes &&
              !handles && !references && !pools);
        if (unsafe[i] != FILE_ATTRIBUTE_REPARSE_POINT) {
            reset(3); file = (vhd_kernel_storage){0}; fixture_attributes = unsafe[i];
            open_shrink(&file); CHECK(!file.release_allocation);
            vhd_kernel_storage_close(&file);
        }
    }
    for (int bad = 0; bad < 2; ++bad) {
        reset(3); vhd_kernel_storage file = {0};
        if (bad) tag_bad = 1; else tag_status = STATUS_IO_DEVICE_ERROR;
        CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192,
            VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2) ==
            (bad ? STATUS_FILE_CORRUPT_ERROR : STATUS_IO_DEVICE_ERROR));
        CHECK(!handles && !references && !pools && !sets && !writes);
    }
    reset(3); vhd_kernel_storage file = {0}; pending = 8;
    open_allocation(&file); CHECK(waits == 1); vhd_kernel_storage_close(&file);
    reset(3); file = (vhd_kernel_storage){0};
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192, 3) == STATUS_NOT_SUPPORTED && !calls);
}
static void allocation_success(void)
{
    for (int effect = 0; effect < 3; ++effect) {
        reset(3); vhd_kernel_storage file = {0}; open_allocation(&file);
        uint64_t old = eof, target = old - 512, ceiling = file.append_ceiling;
        unsigned char footer[512], prefix[65536]; memcpy(footer, bytes, 512);
        CHECK(vhd_storage_write_at(&file.storage, target - 512, footer, 512).status == VHD_OK);
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK);
        memcpy(prefix, bytes, (size_t)target);
        allocation_effect = effect; size_t q = queries; trace_enabled = 1;
        CHECK(vhd_storage_set_length(&file.storage, target) == VHD_OK);
        CHECK(sets == 2 && allocation_sets == 1 && queries == q + 2 &&
              native_trace_length == 4 && !memcmp(native_trace, "EQAQ", 4));
        uint64_t expected = effect == 0 ? sizeof(bytes) : target + (effect == 1 ? 512u : 0u);
        CHECK(eof == target && file.write_limit == target && file.append_ceiling == ceiling &&
              file.allocation_valid && file.allocation_size == expected && fixture_allocation == expected);
        CHECK(!memcmp(prefix, bytes, (size_t)target));
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK);
        dynamic_allocator a = {0}; vhd_dynamic_options opts = dynamic_options(&a); vhd_dynamic_reader *reader = NULL;
        trace_enabled = 0;
        CHECK(vhd_dynamic_reader_open(&file.storage, &opts, &reader).status == VHD_OK);
        CHECK(vhd_dynamic_reader_close(&reader) == VHD_OK && !a.used);
        size_t w = writes;
        CHECK(vhd_storage_write_at(&file.storage, old, footer, 512).status == VHD_OUT_OF_RANGE && writes == w);
        CHECK(vhd_storage_write_at(&file.storage, target, footer, 512).status == VHD_OK &&
              file.write_limit == old && !file.allocation_valid && file.append_ceiling == ceiling);
        uint64_t length = 0;
        CHECK(vhd_storage_get_length(&file.storage, &length) == VHD_OK && length == old);
        CHECK(vhd_storage_flush(&file.storage) == VHD_OK);
        CHECK(vhd_dynamic_reader_open(&file.storage, &opts, &reader).status == VHD_OK);
        CHECK(vhd_dynamic_reader_close(&reader) == VHD_OK && !a.used);
        CHECK(sets == 2 && allocation_sets == 1); vhd_kernel_storage_close(&file);
    }
}
static void allocation_skips(void)
{
    for (int smaller = 0; smaller < 2; ++smaller) {
        reset(3); uint64_t target = eof - 512;
        fixture_allocation = target - (smaller ? 512u : 0u);
        vhd_kernel_storage file = {0}; open_allocation(&file); size_t before = calls;
        CHECK(vhd_storage_set_length(&file.storage, eof) == VHD_OK && calls == before);
        trace_enabled = 1;
        CHECK(vhd_storage_set_length(&file.storage, target) == VHD_OK && sets == 1 && !allocation_sets);
        CHECK(native_trace_length == 2 && !memcmp(native_trace, "EQ", 2));
        CHECK(file.write_limit == target && file.allocation_valid && file.allocation_size == fixture_allocation);
        before = calls;
        CHECK(vhd_storage_set_length(&file.storage, target) == VHD_OK && calls == before);
        CHECK(vhd_storage_set_length(&file.storage, target + 512) == VHD_OUT_OF_RANGE && calls == before);
        CHECK(vhd_storage_set_length(&file.storage, target - 1) == VHD_OUT_OF_RANGE && calls == before);
        vhd_kernel_storage_close(&file);
    }
}
static void allocation_failures(void)
{
    for (int effect = 0; effect < 3; ++effect) {
        reset(3); vhd_kernel_storage file = {0}; open_allocation(&file);
        uint64_t old = eof; size_t q = queries; NTSTATUS sink = STATUS_SUCCESS; file.error_sink = &sink;
        allocation_status = STATUS_IO_DEVICE_ERROR; allocation_effect = effect; trace_enabled = 1;
        CHECK(vhd_storage_set_length(&file.storage, old - 512) == VHD_IO_ERROR);
        CHECK(file.write_limit == old && eof == old - 512 && sets == 2 && allocation_sets == 1 &&
              queries == q + 1 && sink == STATUS_IO_DEVICE_ERROR &&
              native_trace_length == 3 && !memcmp(native_trace, "EQA", 3));
        blocked(&file, STATUS_IO_DEVICE_ERROR); vhd_kernel_storage_close(&file);
    }
    for (int bad = 0; bad < 7; ++bad) {
        reset(3); vhd_kernel_storage file = {0}; open_allocation(&file); uint64_t old = eof;
        if (bad == 0) allocation_query_status = STATUS_IO_DEVICE_ERROR;
        else if (bad == 6) allocation_eof_bad = 1;
        else allocation_query_bad = bad;
        CHECK(vhd_storage_set_length(&file.storage, old - 512) == (bad ? VHD_INVALID_BACKEND : VHD_IO_ERROR));
        CHECK(file.write_limit == old && sets == 2 && allocation_sets == 1);
        blocked(&file, bad ? STATUS_FILE_CORRUPT_ERROR : STATUS_IO_DEVICE_ERROR);
        vhd_kernel_storage_close(&file);
    }
    for (int stage = 0; stage < 2; ++stage) {
        reset(3); vhd_kernel_storage file = {0}; open_allocation(&file); uint64_t old = eof;
        size_t q = queries;
        if (stage) query_status = STATUS_IO_DEVICE_ERROR; else set_status = STATUS_IO_DEVICE_ERROR;
        CHECK(vhd_storage_set_length(&file.storage, old - 512) == VHD_IO_ERROR && sets == 1 && !allocation_sets);
        CHECK(queries == q + (stage ? 1u : 0u) && file.write_limit == old);
        blocked(&file, STATUS_IO_DEVICE_ERROR); vhd_kernel_storage_close(&file);
    }
}
static void allocation_pending(void)
{
    for (int stage = 0; stage < 5; ++stage) {
        reset(3); vhd_kernel_storage file = {0}; open_allocation(&file); uint64_t old = eof;
        pending = 7;
        if (stage == 1) set_status = STATUS_IO_DEVICE_ERROR;
        if (stage == 2) query_status = STATUS_IO_DEVICE_ERROR;
        if (stage == 3) allocation_status = STATUS_IO_DEVICE_ERROR;
        if (stage == 4) allocation_query_status = STATUS_IO_DEVICE_ERROR;
        CHECK(vhd_storage_set_length(&file.storage, old - 512) == (stage ? VHD_IO_ERROR : VHD_OK));
        CHECK(waits == (stage == 0 ? 4u : (size_t)stage));
        CHECK(file.write_limit == (stage ? old : old - 512));
        if (stage) blocked(&file, STATUS_IO_DEVICE_ERROR);
        vhd_kernel_storage_close(&file);
    }
}
#else
static void allocation_disabled(void)
{
    reset(3); vhd_kernel_storage file = {0};
    CHECK(vhd_kernel_storage_open_dynamic_shrink_at(&file, NULL, &path, 8192,
        VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2) == STATUS_NOT_SUPPORTED && !calls);
    CHECK(!file.release_allocation && !file.storage.set_length && !handles);
}
#endif

static void ordinary(void)
{
    reset(3);
    vhd_kernel_storage file = {0};
    CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
    HANDLE original_handle = file.handle;
    PFILE_OBJECT original_object = file.object;
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    pending = 8 | 2;
    CHECK(vhd_kernel_storage_enable_ordinary_tail(&file, 8192));
    CHECK(file.shrink_enabled && file.release_allocation && file.allocation_valid &&
          file.allocation_size == fixture_allocation && file.write_limit == eof &&
          file.storage.context == &file && file.storage.set_length &&
          (file.storage.flags & VHD_STORAGE_RESIZABLE) && waits >= 2 && !pools);
    CHECK(!sets && !writes && !flushes);
    size_t before = calls;
    CHECK(!vhd_kernel_storage_enable_ordinary_tail(&file, 8192) && calls == before);

    /* The same allocation-release sequence uses the original ordinary handle. */
    pending = 0;
    uint64_t target = eof - 512;
    unsigned char footer[512];
    memcpy(footer, bytes, sizeof(footer));
    CHECK(vhd_storage_write_at(&file.storage, target - sizeof(footer), footer, sizeof(footer)).status == VHD_OK);
    CHECK(vhd_storage_flush(&file.storage) == VHD_OK);
    trace_enabled = 1;
    CHECK(vhd_storage_set_length(&file.storage, target) == VHD_OK &&
          file.write_limit == target && file.allocation_size == target &&
          allocation_sets == 1 && native_trace_length == 4 &&
          !memcmp(native_trace, "EQAQ", 4));
    allocation_status = STATUS_IO_DEVICE_ERROR;
    CHECK(vhd_storage_set_length(&file.storage, target - 512) == VHD_IO_ERROR);
    CHECK(file.write_limit == target);
    blocked(&file, STATUS_IO_DEVICE_ERROR);
#else
    size_t before = calls;
    CHECK(!vhd_kernel_storage_enable_ordinary_tail(&file, 8192) && calls == before);
    CHECK(!file.storage.set_length && !(file.storage.flags & VHD_STORAGE_RESIZABLE));
#endif
    CHECK(file.handle == original_handle && file.object == original_object && create_calls == 1 &&
          handles == 1 && references == 1);
    vhd_kernel_storage_close(&file);

#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    for (unsigned mode = 0; mode < 12; ++mode) {
        reset(mode == 0 ? 2u : mode == 1 ? 4u : 3u);
        if (mode == 2) characteristics = FILE_REMOVABLE_MEDIA;
        if (mode == 3) fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
        if (mode == 4) fixture_attributes = FILE_ATTRIBUTE_COMPRESSED;
        if (mode == 5) {
            bytes[84] = 1;
            test_seal_footer(bytes);
            memcpy(bytes + eof - 512, bytes, 512);
        }
        if (mode == 6) {
            test_be64(bytes + 40, 7680);
            test_be64(bytes + 48, 7680);
            test_seal_footer(bytes);
            memcpy(bytes + eof - 512, bytes, 512);
        }
        CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
        if (mode == 7) { tag_status = STATUS_IO_DEVICE_ERROR; pending = 8; }
        if (mode == 8) { query_status = STATUS_IO_DEVICE_ERROR; pending = 2; }
        if (mode == 9) { tag_bad = 1; pending = 8; }
        if (mode == 10) tag_second_attributes = FILE_ATTRIBUTE_REPARSE_POINT;
        if (mode == 11) mapped = 1;
        NTSTATUS sink = STATUS_SHARING_VIOLATION;
        file.error_sink = &sink;
        file.last_status = STATUS_ACCESS_DENIED;
        unsigned char original[sizeof(file)];
        memcpy(original, &file, sizeof(file));
        CHECK(!vhd_kernel_storage_enable_ordinary_tail(&file, 8192));
        CHECK(!memcmp(&file, original, sizeof(file)) && sink == STATUS_SHARING_VIOLATION &&
              create_calls == 1 && handles == 1 && references == 1 && !pools && !sets && !writes && !flushes);
        if (mode >= 7 && mode <= 9) CHECK(waits == 1);
        vhd_kernel_storage_close(&file);
    }

    /* Ordinary admission has no private 8-MiB capacity restriction. */
    reset(3);
    const uint64_t capacity = 16u * 1024u * 1024u;
    test_be64(bytes + 40, capacity);
    test_be64(bytes + 48, capacity);
    test_be32(bytes + 540, 16);
    test_be32(bytes + 544, 1024u * 1024u);
    memset(bytes + 4096, 0xff, 512);
    test_seal_header(bytes + 512);
    test_seal_footer(bytes);
    memcpy(bytes + eof - 512, bytes, 512);
    CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
    CHECK(vhd_kernel_storage_enable_ordinary_tail(&file, capacity));
    CHECK(create_calls == 1 && file.shrink_enabled && !sets && !writes && !flushes && !pools);
    vhd_kernel_storage_close(&file);

    /* A 2-MiB block cannot be removed by a single existing 1-MiB ZERO. */
    test_be32(bytes + 540, 8);
    test_be32(bytes + 544, 2u * 1024u * 1024u);
    test_seal_header(bytes + 512);
    CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
    CHECK(!vhd_kernel_storage_enable_ordinary_tail(&file, capacity) && !file.storage.set_length &&
          create_calls == 2 && handles == 1 && !sets && !writes && !flushes && !pools);
    vhd_kernel_storage_close(&file);
#endif
}

static void remote_admission(void)
{
    vhd_kernel_storage file = {0};
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"parent.vhd");
    NTSTATUS sink = STATUS_SUCCESS;
    unsigned char data[16];
    characteristics = FILE_REMOTE_DEVICE;
    eof = 512;
    create_status = query_status = STATUS_SUCCESS;
    fixture_attributes = 0;
    remote_logon = 999; /* SYSTEM cannot cause any open. */
    remote_impersonating = 0;
    size_t before = create_calls;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_ACCESS_DENIED);
    remote_impersonating = 1;
    remote_logon = 1000;
    remote_level = 1;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_BAD_IMPERSONATION_LEVEL);
    CHECK(create_calls == before);
    remote_level = SecurityImpersonation;
    not_ntfs = 1;
    remote_tag_status = STATUS_ACCESS_DENIED;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_ACCESS_DENIED);
    CHECK(basic_queries == 0);
    remote_tag_status = STATUS_INVALID_INFO_CLASS;
    remote_basic_status = STATUS_NOT_SUPPORTED;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_NOT_SUPPORTED);
    remote_basic_status = STATUS_SUCCESS;
    fixture_attributes = FILE_ATTRIBUTE_REPARSE_POINT;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_NOT_SUPPORTED);
    fixture_attributes = 0;
    CHECK(basic_queries == 2 && volume_queries == 0);
    fixture_object.SectionObjectPointer = &fixture_object;
    mapped = 1;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_SHARING_VIOLATION);
    mapped = 0;
    CHECK(vhd_kernel_storage_open_remote_at(&file, NULL, &name, FALSE) == STATUS_SUCCESS);
    CHECK(file.remote && file.storage.flags == 0 && file.storage.write_at == NULL &&
          file.storage.flush == NULL && file.storage.set_length == NULL &&
          requested_share == FILE_SHARE_READ && (requested_attributes & OBJ_DONT_REPARSE) &&
          (requested_attributes & OBJ_FORCE_ACCESS_CHECK));
    CHECK(basic_queries == 3 && volume_queries == 0);
    file.error_sink = &sink;
    remote_read_error = STATUS_IO_DEVICE_ERROR;
    CHECK(file.storage.read_at(&file, 0, data, sizeof(data)).status == VHD_IO_ERROR);
    CHECK(sink == STATUS_IO_DEVICE_ERROR);
    remote_read_error = 0;
    sink = STATUS_SUCCESS;
    before = create_calls;
    size_t previous_reads = reads;
    CHECK(file.storage.read_at(&file, 0, data, sizeof(data)).status == VHD_IO_ERROR);
    CHECK(sink == STATUS_IO_DEVICE_ERROR && reads == previous_reads && create_calls == before);
    vhd_kernel_storage_close(&file);
    CHECK(handles == 0 && references == 0);
    characteristics = 0;
}

int main(int argc, char **argv)
{
    const char *names[] = {"admission", "success", "bounds", "failures", "pending", "ordinary",
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
        "allocation_admission", "allocation_success", "allocation_skips", "allocation_failures", "allocation_pending"};
    void (*const cases[])(void) = {admission, success, bounds, failures, pending_case, ordinary,
        allocation_admission, allocation_success, allocation_skips, allocation_failures, allocation_pending};
#else
        "allocation_disabled"};
    void (*const cases[])(void) = {admission, success, bounds, failures, pending_case, ordinary, allocation_disabled};
#endif
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "remote")) {
        remote_admission();
        puts("file_shrink.remote passed");
        return 0;
    }
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); ++i) if (!strcmp(argv[1], names[i])) {
        cases[i](); CHECK(!handles && !references && !pools); printf("file_shrink.%s passed\n", names[i]); return 0;
    }
    return 2;
}
