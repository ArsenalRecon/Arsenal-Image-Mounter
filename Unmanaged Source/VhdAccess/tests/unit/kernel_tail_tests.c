/* Actual native storage + writable owners + common P8 engine. Only NT and the
 * anchored chain host are controlled; no driver is installed or executed. */
#include "compaction_test.h"
#define main file_shrink_model_main
#include "file_shrink_tests.c"
#undef main

typedef void *PKTHREAD;
#define PASSIVE_LEVEL 0u
#include "writable_kernel.h"
static int worker_token;
#if VHD_KERNEL_TAIL_MAINTENANCE
static int other_worker_token;
#endif
static PKTHREAD current_thread = &worker_token;
static unsigned current_irql;
static inline PKTHREAD KeGetCurrentThread(void) { return current_thread; }
static inline unsigned KeGetCurrentIrql(void) { return current_irql; }

struct vhd_kernel_chain { vhd_kernel_storage *leaf; NTSTATUS last_status; };
static size_t acquire_normal, acquire_tail, model_transfer, native_flush_count, fail_flush_at;
static size_t resize_query_count, native_read_count, fail_read_at;
static uint64_t allocation_after_set;
static int bad_query_after_set;
static char trace[16384];
static size_t trace_count;
static void (*tail_model_observer)(char);
static vhd_storage native_descriptor;
static void event(char kind) { CHECK(trace_count < sizeof(trace)); trace[trace_count++] = kind;
    if (tail_model_observer) tail_model_observer(kind); }
static vhd_io_result model_read(void *ctx, uint64_t off, void *p, size_t n)
{
    event('R'); ++native_read_count;
    if (fail_read_at && native_read_count == fail_read_at) {
        vhd_kernel_storage *f = ctx; f->last_status = STATUS_IO_DEVICE_ERROR;
        return (vhd_io_result){VHD_IO_ERROR, 0};
    }
    return native_descriptor.read_at(ctx, off, p, n);
}
static vhd_io_result model_write(void *ctx, uint64_t off, const void *p, size_t n)
{ event('W'); return native_descriptor.write_at(ctx, off, p, n); }
static vhd_status model_length(void *ctx, uint64_t *n)
{ event('L'); return native_descriptor.get_length(ctx, n); }
static vhd_status model_flush(void *ctx)
{
    event('F'); ++native_flush_count;
    if (fail_flush_at && native_flush_count == fail_flush_at) flush_status = STATUS_IO_DEVICE_ERROR;
    return native_descriptor.flush(ctx);
}
static vhd_status model_set_length(void *ctx, uint64_t n)
{
    event('S'); resize_query_count = queries;
    if (allocation_after_set) fixture_allocation = allocation_after_set;
    if (bad_query_after_set) query_bad = 1;
    return native_descriptor.set_length(ctx, n);
}
static NTSTATUS model_acquire(vhd_kernel_storage *leaf, uint64_t limit, int tail,
    vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host)
{
    vhd_kernel_chain *s = ExAllocatePoolZero(PagedPool, sizeof(*s), 0u);
    CHECK(s != NULL && *owner == NULL);
    NTSTATUS status = tail ? vhd_kernel_storage_open_dynamic_shrink_at(leaf, NULL, &path, limit,
        VHD_KERNEL_NTFS_ALLOCATION_RELEASE ? VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2 :
            VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1) : vhd_kernel_storage_open_write_at(leaf, NULL, &path);
    if (!NT_SUCCESS(status)) { ExFreePoolWithTag(s, 0u); return status; }
    native_descriptor = leaf->storage;
    leaf->storage.read_at = model_read; leaf->storage.write_at = model_write;
    leaf->storage.get_length = model_length; leaf->storage.flush = model_flush;
    if (leaf->storage.set_length) leaf->storage.set_length = model_set_length;
    if (model_transfer) leaf->storage.max_transfer = model_transfer;
    s->leaf = leaf; leaf->error_sink = &s->last_status;
    *member = (vhd_ro_member){&leaf->storage, s, NULL};
    *host = (vhd_ro_chain_host){s, NULL, NULL, NULL, NULL}; *owner = s;
    return STATUS_SUCCESS;
}
NTSTATUS vhd_kernel_chain_acquire_write(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host)
{ (void)name; ++acquire_normal; return model_acquire(leaf, 8192, 0, owner, member, host); }
NTSTATUS vhd_kernel_chain_acquire_tail(vhd_kernel_storage *leaf, PUNICODE_STRING name, uint64_t limit,
    vhd_kernel_chain **owner, vhd_ro_member *member, vhd_ro_chain_host *host)
{ (void)name; ++acquire_tail; return model_acquire(leaf, limit, 1, owner, member, host); }
void vhd_kernel_chain_reset(vhd_kernel_chain *s)
{ s->last_status = s->leaf->last_status = STATUS_SUCCESS; }
NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *s, vhd_status status)
{ return vhd_kernel_status(status, s->leaf); }
void vhd_kernel_chain_close(vhd_kernel_chain **owner)
{
    if (*owner) {
        CHECK((*owner)->leaf->handle && (*owner)->leaf->object);
        (*owner)->leaf->error_sink = NULL;
        ExFreePoolWithTag(*owner, 0u); *owner = NULL;
    }
}
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmultichar"
#endif
#include "../../src/kernel/writable_kernel.c"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static void tail_reset(uint64_t capacity)
{
    reset(3);
    diff_image fixture; CHECK(diff_init(&fixture, 3, capacity, 4096)); sw_pattern(&fixture, 2);
    CHECK(fixture.size < sizeof(bytes)); memcpy(bytes, fixture.bytes, fixture.size);
    eof = fixture.size; free(fixture.bytes);
    acquire_normal = acquire_tail = model_transfer = native_flush_count = fail_flush_at = 0;
    resize_query_count = native_read_count = fail_read_at = trace_count = 0;
    allocation_after_set = 0; bad_query_after_set = 0;
    current_thread = &worker_token; current_irql = PASSIVE_LEVEL; tail_model_observer = NULL;
}
#if VHD_KERNEL_TAIL_MAINTENANCE
static vhd_kernel_writable *tail_open(vhd_kernel_storage *file)
{
    size_t prior_acquire = acquire_tail, prior_sets = sets, prior_writes = writes, prior_flushes = flushes;
    vhd_kernel_writable *owner = NULL; vhd_fixed_info opened = {0};
    CHECK(vhd_kernel_writable_open_tail(file, &path, 8192, &worker_token, &owner, &opened) == STATUS_SUCCESS);
    CHECK(owner && owner->dynamic.writer && !owner->dynamic.zero_aware_write &&
          owner->tail_worker == &worker_token && file->handle && file->object &&
          file->shrink_enabled && file->exclusive_ntfs && acquire_tail == prior_acquire + 1 && !acquire_normal);
    CHECK(sets == prior_sets && writes == prior_writes && flushes == prior_flushes); trace_count = 0; return owner;
}
#endif
static void tail_close(vhd_kernel_writable **owner, vhd_kernel_storage *file)
{
    size_t before = calls;
    vhd_kernel_writable_close(owner);
    CHECK(!*owner && file->handle && file->object && !file->error_sink && calls == before && !pools);
    vhd_kernel_storage_close(file); CHECK(!handles && !references);
}
#if VHD_KERNEL_TAIL_MAINTENANCE
static void retire(vhd_kernel_writable *s)
{
    uint64_t old = eof;
    vhd_io_result r = vhd_kernel_writable_zero(s, 0, 4096, NULL);
    CHECK(r.status == VHD_OK && r.transferred == 4096 && sw_u32(bytes + 4096) == UINT32_MAX);
    CHECK(eof == old && !sets); trace_count = native_flush_count = native_read_count = 0;
}
#endif
static NTSTATUS tail_trim(vhd_kernel_writable *s, vhd_kernel_tail_result *r)
{ return vhd_kernel_writable_trim_tail(s, VHD_COMPACTION_NONE_AFFIRMED, NULL, 0, r); }
static void test_admission(void)
{
    tail_reset(8192); vhd_kernel_storage file = {0};
    vhd_kernel_writable *s = NULL; vhd_fixed_info info = {0}; vhd_kernel_tail_result result;
#if !VHD_KERNEL_TAIL_MAINTENANCE
        CHECK(vhd_kernel_writable_open_tail(&file, &path, 8192, &worker_token, &s, &info) == STATUS_NOT_SUPPORTED);
        CHECK(vhd_kernel_writable_trim_tail(NULL, VHD_COMPACTION_NONE_AFFIRMED, NULL, 0, &result) == STATUS_NOT_SUPPORTED);
        vhd_allocator a = {0}; vhd_dynamic_image image = {0};
        CHECK(vhd_tail_maintenance_trim(&image, &a, VHD_COMPACTION_NONE_AFFIRMED, NULL, 0).status == VHD_NOT_SUPPORTED);
        CHECK(!calls && !pools && !acquire_tail);
#else
        current_thread = &other_worker_token; /* CREATE remains in caller context. */
        s = tail_open(&file); current_thread = &worker_token; tail_close(&s, &file);
        for (unsigned mode = 0; mode < 12; ++mode) {
            tail_reset(mode == 0 ? 7680u : 8192u); file = (vhd_kernel_storage){0};
            if (mode == 1) not_ntfs = 1;
            if (mode == 2) characteristics = FILE_REMOTE_DEVICE;
            if (mode == 3) characteristics = FILE_REMOVABLE_MEDIA;
            if (mode == 4) mapped = 1;
            if (mode == 5) fixture_attributes = FILE_ATTRIBUTE_REPARSE_POINT;
            if (mode == 6) { test_be32(bytes + 60, 4); test_seal_footer(bytes); memcpy(bytes + eof - 512, bytes, 512); }
            if (mode == 7) { bytes[84] = 1; test_seal_footer(bytes); memcpy(bytes + eof - 512, bytes, 512); }
            if (mode == 8) { file.storage.struct_size = sizeof(file.storage); file.storage.flush_scope = VHD_FLUSH_VOLATILE; }
            if (mode == 9) reset(2);
            if (mode == 10) { file.storage.struct_size = sizeof(file.storage); file.storage.flags = VHD_STORAGE_RESIZABLE; }
            if (mode == 11) CHECK(vhd_kernel_storage_open_write_at(&file, NULL, &path) == STATUS_SUCCESS);
            CHECK(!NT_SUCCESS(vhd_kernel_writable_open_tail(&file, &path, 8192, &worker_token, &s, &info)) && !s);
            CHECK(!writes && !sets && !flushes); vhd_kernel_storage_close(&file);
            CHECK(!handles && !references && !pools);
        }
#endif
    /* Enabling the build capability never changes the existing opener. */
    tail_reset(8192); file = (vhd_kernel_storage){0};
    CHECK(vhd_kernel_writable_open(&file, &path, 8192, FALSE, NULL, &s, &info) == STATUS_SUCCESS);
    CHECK(!s->tail_worker && !file.shrink_enabled && !file.storage.set_length && acquire_normal == 1 && !acquire_tail);
    size_t before = calls;
    CHECK(tail_trim(s, &result) == STATUS_NOT_SUPPORTED && calls == before);
    tail_close(&s, &file);
}
#if VHD_KERNEL_TAIL_MAINTENANCE
static void test_success(void)
{
    for (unsigned allocation_drops = 0; allocation_drops < 2; ++allocation_drops) {
        tail_reset(8192); vhd_kernel_storage file = {0}; vhd_kernel_writable *s = tail_open(&file);
        unsigned char expected[8192], got[8192], bat[8];
        CHECK(vhd_kernel_writable_read(s, 0, expected, sizeof(expected)).status == VHD_OK);
        retire(s); memset(expected, 0, 4096); memcpy(bat, bytes + 4096, sizeof(bat));
        uint64_t old = eof, ceiling = file.append_ceiling;
        if (allocation_drops) allocation_after_set = 32768;
        vhd_kernel_tail_result r;
        CHECK(tail_trim(s, &r) == STATUS_SUCCESS && r.engine.file_length_reduced_bytes > 4096);
        CHECK(r.eof_before == old && r.eof_after_valid && r.eof_after == eof && eof == file.write_limit &&
              file.append_ceiling == ceiling && s->dynamic.info.backing_length == eof);
        CHECK(r.engine.observation_valid && r.engine.establishment_valid && r.engine.barriers == 7 &&
              !r.engine.completed_units && !r.engine.logical_transferred && !r.engine.publication_issued &&
              !r.engine.relocation.attempted && r.engine.allocation_savings == CP(SPACE_UNKNOWN));
        CHECK(!memcmp(bytes + 4096, bat, sizeof(bat)) && sets == 1 && !memcmp(bytes, bytes + eof - 512, 512));
        CHECK(trace_count >= 6 && !memcmp(trace + trace_count - 6, "FWFSLF", 6));
        CHECK(r.allocation_before_valid && r.allocation_after_valid &&
              r.allocation_reduced_bytes == (allocation_drops ? 32768u : 0u));
        CHECK(vhd_kernel_writable_read(s, 0, got, sizeof(got)).status == VHD_OK && !memcmp(got, expected, sizeof(got)));
        size_t old_sets = sets; trace_count = 0;
        CHECK(tail_trim(s, &r) == STATUS_SUCCESS && !r.engine.effect_attempted && !r.engine.file_length_reduced_bytes);
        CHECK(sets == old_sets && !memchr(trace, 'W', trace_count) && !memchr(trace, 'F', trace_count));
        /* Reallocation appends from confirmed new EOF, with unchanged WRITE completion. */
        memset(got, 0x69, 512); uint64_t shorter = eof;
        vhd_io_result wr = vhd_kernel_writable_write(s, 0, got, 512, NULL);
        CHECK(wr.status == VHD_OK && wr.transferred == 512 && eof > shorter && file.write_limit == eof && sets == old_sets);
        memcpy(expected, got, 512); tail_close(&s, &file);
        file = (vhd_kernel_storage){0}; s = tail_open(&file);
        CHECK(vhd_kernel_writable_read(s, 0, got, sizeof(got)).status == VHD_OK && !memcmp(got, expected, sizeof(got)));
        tail_close(&s, &file);
    }
}
static void test_protection(void)
{
    tail_reset(8192); vhd_kernel_storage file = {0}; vhd_kernel_writable *s = tail_open(&file);
    retire(s); uint64_t old = eof; vhd_kernel_tail_result r;
    vhd_compaction_range range = {old - 512, 512};
    CHECK(vhd_kernel_writable_trim_tail(s, CP(RANGES_AFFIRMED), &range, 1, &r) == STATUS_SUCCESS);
    CHECK(eof == old && r.engine.condition == CP(RECOVERY_PINNED) && !r.engine.effect_attempted);
    size_t before = calls;
    CHECK(vhd_kernel_writable_trim_tail(s, CP(RECOVERY_UNKNOWN), NULL, 0, &r) == STATUS_NOT_SUPPORTED && calls == before);
    current_thread = &other_worker_token;
    CHECK(tail_trim(s, &r) == STATUS_FILE_INVALID && calls == before);
    unsigned char b = 0;
    CHECK(vhd_kernel_writable_write(s, 0, &b, 1, NULL).transferred == 0 && calls == before);
    current_thread = &worker_token; current_irql = 1;
    CHECK(tail_trim(s, &r) == STATUS_FILE_INVALID && calls == before); current_irql = PASSIVE_LEVEL;
    /* Existing borrower/pin/deferred ownership must never be bypassed. */
    cp_fixture *t = cp_new(3, 8192, 4096, 2);
    vhd_compaction_options options = cp_options(t); options.accepted_flush_scope = VHD_FLUSH_HOST;
    vhd_compaction *borrowed = NULL; vhd_compaction_pin pin = {0};
    CHECK(vhd_compaction_open(s->dynamic.writer, &options, &borrowed).status == VHD_OK);
    CHECK(vhd_compaction_pin_acquire(borrowed, 4096, 512, &pin).status == VHD_OK);
    size_t old_sets = sets;
    CHECK(!NT_SUCCESS(tail_trim(s, &r)) && sets == old_sets && eof == old);
    CHECK(vhd_compaction_pin_read(&pin, 4096, &b, 1).status == VHD_OK);
    CHECK(vhd_compaction_pin_release(&pin).status == VHD_OK);
    CHECK(vhd_compaction_close(&borrowed).status == VHD_OK && !borrowed);
    cp_destroy(t);
    CHECK(tail_trim(s, &r) == STATUS_SUCCESS && eof < old);
    tail_close(&s, &file);
}
static void assert_failed(vhd_kernel_writable *s)
{
    size_t before = calls; unsigned char b = 0; vhd_kernel_tail_result r;
    CHECK(!NT_SUCCESS(tail_trim(s, &r)));
    CHECK(vhd_kernel_writable_read(s, 0, &b, 1).status != VHD_OK);
    CHECK(vhd_kernel_writable_write(s, 0, &b, 1, NULL).transferred == 0);
    CHECK(vhd_kernel_writable_zero(s, 0, 512, NULL).transferred == 0);
    CHECK(!NT_SUCCESS(vhd_kernel_writable_flush(s)) && calls == before);
}
static void test_failures(void)
{
    for (unsigned mode = 0; mode < 11; ++mode) {
        tail_reset(8192); vhd_kernel_storage file = {0};
        if (mode == 8) model_transfer = 128;
        vhd_kernel_writable *s = tail_open(&file); retire(s); uint64_t old = eof;
        if (mode < 3) { set_status = STATUS_IO_DEVICE_ERROR; set_effect = (int)mode; }
        if (mode == 3) set_effect = 1; /* Success status, wrong exact EOF. */
        if (mode == 4) bad_query_after_set = 1;
        if (mode == 5) fail_flush_at = 3; /* After exact EOF observation. */
        if (mode == 6) fail_read_at = 1; /* P8 admission metadata failure. */
        if (mode == 7) query_status = STATUS_IO_DEVICE_ERROR; /* Before P8 admission. */
        if (mode == 8) write_status = STATUS_IO_DEVICE_ERROR; /* Partial footer effect. */
        if (mode == 9) fail_flush_at = 1; /* Baseline barrier. */
        if (mode == 10) fail_flush_at = 2; /* Footer barrier, before truncation. */
        vhd_kernel_tail_result r; CHECK(!NT_SUCCESS(tail_trim(s, &r)));
        CHECK(!r.eof_after_valid && !r.allocation_after_valid && !r.allocation_reduced_bytes);
        if (mode < 3) CHECK(sets == 1 && queries == resize_query_count && file.write_limit == old);
        if (mode == 3 || mode == 4) CHECK(sets == 1 && file.write_limit == old && file.shrink_failure != STATUS_SUCCESS);
        if (mode == 5) CHECK(sets == 1 && file.write_limit == eof && file.shrink_failure != STATUS_SUCCESS);
        if (mode >= 6) CHECK(!sets);
        if (mode != 6) assert_failed(s); /* Read-only admission errors retain a usable writer. */
        else { fail_read_at = 0; CHECK(tail_trim(s, &r) == STATUS_SUCCESS); }
        tail_close(&s, &file);
    }
}
static void test_writes(void)
{
    for (unsigned mode = 0; mode < 3; ++mode) {
        tail_reset(8192); vhd_kernel_storage file = {0};
        if (mode == 1) model_transfer = 128;
        vhd_kernel_writable *s = tail_open(&file);
        unsigned char buffer[512]; memset(buffer, 0x73, sizeof(buffer));
        if (mode == 1) write_status = STATUS_IO_DEVICE_ERROR;
        if (mode == 2) fail_flush_at = 1;
        vhd_io_result r = vhd_kernel_writable_write(s, 0, buffer, sizeof(buffer), NULL);
        CHECK(r.transferred == (mode == 1 ? 128u : 512u) && !sets);
        CHECK((mode == 0) == (r.status == VHD_OK));
        if (mode == 0) CHECK(trace_count && trace[trace_count - 1] == 'F');
        else assert_failed(s);
        tail_close(&s, &file);
    }
}
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
static void test_allocation(void)
{
    for (int effect = 0; effect < 3; ++effect) {
        tail_reset(8192); vhd_kernel_storage file = {0}; vhd_kernel_writable *s = tail_open(&file);
        CHECK(file.release_allocation);
        unsigned char expected[8192], got[8192], bat[8];
        CHECK(vhd_kernel_writable_read(s, 0, expected, sizeof(expected)).status == VHD_OK);
        retire(s); memset(expected, 0, 4096); memcpy(bat, bytes + 4096, sizeof(bat));
        uint64_t old = eof, ceiling = file.append_ceiling, allocated = fixture_allocation;
        allocation_effect = effect; vhd_kernel_tail_result r;
        CHECK(tail_trim(s, &r) == STATUS_SUCCESS && r.engine.file_length_reduced_bytes > 4096);
        CHECK(sets == 2 && allocation_sets == 1 && eof < old && eof == file.write_limit &&
              file.append_ceiling == ceiling && s->dynamic.info.backing_length == eof);
        CHECK(r.allocation_before_valid && r.allocation_after_valid && r.eof_after_valid &&
              r.allocation_reduced_bytes == allocated - fixture_allocation &&
              r.engine.allocation_savings == CP(SPACE_UNKNOWN));
        CHECK(!memcmp(bytes + 4096, bat, sizeof(bat)) && !memcmp(bytes, bytes + eof - 512, 512));
        CHECK(trace_count >= 6 && !memcmp(trace + trace_count - 6, "FWFSLF", 6));
        CHECK(vhd_kernel_writable_read(s, 0, got, sizeof(got)).status == VHD_OK &&
              !memcmp(got, expected, sizeof(got)));
        size_t before = sets;
        CHECK(tail_trim(s, &r) == STATUS_SUCCESS && !r.engine.effect_attempted && sets == before);
        memset(got, 0x69, 512); uint64_t shorter = eof;
        vhd_io_result wr = vhd_kernel_writable_write(s, 0, got, 512, NULL);
        CHECK(wr.status == VHD_OK && wr.transferred == 512 && eof > shorter &&
              file.write_limit == eof && file.append_ceiling == ceiling && sets == before);
        memcpy(expected, got, 512);
        CHECK(vhd_kernel_writable_read(s, 0, got, sizeof(got)).status == VHD_OK &&
              !memcmp(got, expected, sizeof(got)));
        tail_close(&s, &file); file = (vhd_kernel_storage){0}; s = tail_open(&file);
        CHECK(vhd_kernel_writable_read(s, 0, got, sizeof(got)).status == VHD_OK &&
              !memcmp(got, expected, sizeof(got)));
        tail_close(&s, &file);
    }
    for (int after_query = 0; after_query < 2; ++after_query) {
        tail_reset(8192); vhd_kernel_storage file = {0}; vhd_kernel_writable *s = tail_open(&file);
        retire(s); uint64_t old = eof;
        if (after_query) allocation_query_status = STATUS_IO_DEVICE_ERROR;
        else allocation_status = STATUS_IO_DEVICE_ERROR;
        vhd_kernel_tail_result r;
        CHECK(tail_trim(s, &r) == STATUS_IO_DEVICE_ERROR && sets == 2 && allocation_sets == 1);
        CHECK(file.write_limit == old && !r.eof_after_valid && !r.allocation_after_valid &&
              !r.allocation_reduced_bytes && !file.allocation_valid);
        assert_failed(s); tail_close(&s, &file);
    }
}
#endif
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
static vhd_kernel_writable *ordinary_open_capacity(vhd_kernel_storage *file, BOOLEAN explicit_writable,
    BOOLEAN eligible, uint64_t capacity)
{
    vhd_kernel_writable *s = NULL;
    vhd_fixed_info info = {0};
    size_t prior_acquire = acquire_normal, prior_writes = writes, prior_sets = sets, prior_flushes = flushes;
    current_thread = &other_worker_token; /* Ordinary CREATE also runs in caller context. */
    NTSTATUS opened = vhd_kernel_writable_open(file, &path, capacity, explicit_writable,
                                               &worker_token, &s, &info);
    current_thread = &worker_token;
    CHECK(opened == STATUS_SUCCESS);
    CHECK(s && file->handle && file->object && handles == 1 && references == 1);
    CHECK(acquire_normal == prior_acquire + 1 && !acquire_tail && requested_share == 0);
    CHECK(writes == prior_writes && sets == prior_sets && flushes == prior_flushes);
    CHECK(file->shrink_enabled == eligible && file->release_allocation == eligible);
    CHECK((file->storage.set_length != NULL) == (eligible != FALSE));
    return s;
}
static vhd_kernel_writable *ordinary_open(vhd_kernel_storage *file, BOOLEAN explicit_writable, BOOLEAN eligible)
{ return ordinary_open_capacity(file, explicit_writable, eligible, 8192); }
static void test_ordinary_admission(void)
{
    for (unsigned mode = 0; mode < 6; ++mode) {
        tail_reset(8192);
        if (mode == 1) characteristics = FILE_REMOVABLE_MEDIA;
        if (mode == 2) fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
        if (mode == 3) fixture_attributes = FILE_ATTRIBUTE_COMPRESSED;
        if (mode == 4) {
            reset(2);
            bytes[eof - 512 + 84] = 0;
            test_seal_footer(bytes + eof - 512);
        }
        vhd_kernel_storage file = {0};
        vhd_kernel_writable *s = ordinary_open(&file, (BOOLEAN)(mode == 5), (BOOLEAN)(mode == 0));
        CHECK((s->dynamic.writer != NULL) == (mode != 4));
        CHECK(!s->dynamic.zero_aware_write);
        if (mode != 0) {
            BOOLEAN removed = TRUE;
            vhd_io_result zero = vhd_kernel_writable_zero(s, 0, 4096, &removed);
            CHECK(zero.status == VHD_OK && zero.transferred == 4096 && !removed);
            size_t before = calls;
            CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_SUCCESS && calls == before);
        }
        tail_close(&s, &file);
    }
}
static void ordinary_append(vhd_kernel_writable *s, const unsigned char *data)
{
    uint64_t old = eof;
    vhd_io_result result = vhd_kernel_writable_write(s, 4096, data, 512, NULL);
    CHECK(result.status == VHD_OK && result.transferred == 512 && eof > old);
    CHECK((uint64_t)sw_u32(bytes + 4100) * 512 >= old && !sets);
}
static void ordinary_retire(vhd_kernel_writable *s, uint64_t offset)
{
    uint64_t old = eof;
    BOOLEAN removed = FALSE;
    vhd_io_result zero = vhd_kernel_writable_zero(s, offset, 4096, &removed);
    CHECK(zero.status == VHD_OK && zero.transferred == 4096 && removed && eof == old);
    CHECK(sw_u32(bytes + 4096 + (offset / 4096) * 4) == UINT32_MAX);
    trace_count = native_flush_count = native_read_count = 0;
}
static void test_ordinary_zero(void)
{
    tail_reset(8192);
    test_be32(bytes + 4100, UINT32_MAX);
    uint64_t original = eof;
    vhd_kernel_storage file = {0};
    vhd_kernel_writable *s = ordinary_open(&file, FALSE, TRUE);
    unsigned char expected[8192], observed[8192], data[512], prefix[sizeof(bytes)];
    memset(data, 0x69, sizeof(data));
    CHECK(vhd_kernel_writable_read(s, 0, expected, sizeof(expected)).status == VHD_OK);
    BOOLEAN removed = TRUE;
    vhd_io_result zero = vhd_kernel_writable_zero(s, 4096, 4096, &removed);
    CHECK(zero.status == VHD_OK && zero.transferred == 4096 && !removed && eof == original && !sets);
    ordinary_append(s, data);
    ordinary_retire(s, 4096);
    uint64_t grown = eof, ceiling = file.append_ceiling;
    CHECK(!sets && original < sizeof(prefix));
    memcpy(prefix, bytes, (size_t)original);
    trace_enabled = 1;
    CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_SUCCESS);
    trace_enabled = 0;
    CHECK(eof == original + 512 && eof < grown && eof == file.write_limit &&
          eof == s->dynamic.info.backing_length && file.append_ceiling == ceiling);
    CHECK(sets == 2 && allocation_sets == 1 && fixture_allocation == eof);
    CHECK(!memcmp(prefix, bytes, (size_t)original) && !memcmp(bytes, bytes + eof - 512, 512));
    CHECK(trace_count >= 5 && !memcmp(trace + trace_count - 5, "FWFLF", 5));
    char *setter = memchr(native_trace, 'E', native_trace_length);
    CHECK(setter && native_trace_length - (size_t)(setter - native_trace) >= 4 &&
          !memcmp(setter, "EQAQ", 4));
    CHECK(vhd_kernel_writable_read(s, 0, observed, sizeof(observed)).status == VHD_OK &&
          !memcmp(expected, observed, sizeof(expected)));
    vhd_io_result rewrite = vhd_kernel_writable_write(s, 4096, data, sizeof(data), NULL);
    CHECK(rewrite.status == VHD_OK && rewrite.transferred == sizeof(data) &&
          eof > original + 512 && sets == 2);
    memcpy(expected + 4096, data, sizeof(data));
    tail_close(&s, &file);
    file = (vhd_kernel_storage){0};
    s = ordinary_open(&file, FALSE, TRUE);
    CHECK(vhd_kernel_writable_read(s, 0, observed, sizeof(observed)).status == VHD_OK &&
          !memcmp(expected, observed, sizeof(expected)));
    tail_close(&s, &file);
}
static void test_ordinary_protection(void)
{
    tail_reset(8192);
    uint64_t original = eof;
    vhd_kernel_storage file = {0};
    vhd_kernel_writable *s = ordinary_open(&file, FALSE, TRUE);
    ordinary_retire(s, 0);
    size_t before = calls;
    current_thread = &other_worker_token;
    CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_FILE_INVALID && calls == before);
    current_thread = &worker_token;
    current_irql = 1;
    CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_FILE_INVALID && calls == before);
    current_irql = PASSIVE_LEVEL;
    CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_SUCCESS);
    CHECK(eof == original && !sets && !memchr(trace, 'W', trace_count) && !memchr(trace, 'F', trace_count));
    /* A partial ZERO can replace a live mapping without removing a BAT entry. */
    BOOLEAN removed = TRUE;
    vhd_io_result zero = vhd_kernel_writable_zero(s, 4096, 512, &removed);
    CHECK(zero.status == VHD_OK && zero.transferred == 512 && !removed && eof > original && !sets);
    tail_close(&s, &file);
}
static void test_ordinary_failure(void)
{
    for (unsigned mode = 0; mode < 3; ++mode) {
        tail_reset(8192);
        test_be32(bytes + 4100, UINT32_MAX);
        vhd_kernel_storage file = {0};
        vhd_kernel_writable *s = ordinary_open(&file, FALSE, TRUE);
        unsigned char data[512];
        memset(data, 0x69, sizeof(data));
        ordinary_append(s, data);
        ordinary_retire(s, 4096);
        uint64_t grown = eof;
        if (mode == 0) set_status = STATUS_IO_DEVICE_ERROR;
        if (mode == 1) allocation_status = STATUS_IO_DEVICE_ERROR;
        if (mode == 2) fail_flush_at = 3;
        CHECK(vhd_kernel_writable_trim_after_zero(s) == STATUS_IO_DEVICE_ERROR);
        CHECK(sets == (mode == 0 ? 1u : 2u) && allocation_sets == (mode == 0 ? 0u : 1u));
        CHECK(file.write_limit == (mode == 2 ? eof : grown));
        size_t before = calls;
        CHECK(!NT_SUCCESS(vhd_kernel_writable_trim_after_zero(s)) && calls == before);
        assert_failed(s);
        tail_close(&s, &file);
    }
}
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
static void test_deferred_results(void)
{
    unsigned char data[512], expected[8192], observed[8192], prefix[sizeof(bytes)];
    memset(data, 0x69, sizeof(data));
    tail_reset(8192);
    test_be32(bytes + 4100, UINT32_MAX);
    uint64_t original = eof;
    vhd_kernel_storage file = {0};
    vhd_kernel_writable *s = ordinary_open(&file, FALSE, TRUE);
    CHECK(vhd_kernel_writable_read(s, 0, expected, sizeof(expected)).status == VHD_OK);
    ordinary_append(s, data);
    ordinary_retire(s, 4096);
    uint64_t grown = eof, allocation = fixture_allocation;
    memcpy(prefix, bytes, (size_t)original);

    /* Only the temporary P8 arena allocation can request a delayed retry. */
    fail_pool_allocation = 1;
    size_t before = tag_queries;
    vhd_kernel_deferred_tail_result r = vhd_kernel_writable_deferred_tail(s);
    fail_pool_allocation = 0;
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_RETRYABLE && !r.effect_attempted &&
          r.status == STATUS_INSUFFICIENT_RESOURCES && r.check == VHD_COMPACTION_CHECK_ALLOCATION);
    CHECK(tag_queries == before + 1 && !sets && eof == grown && file.handle && !s->tail_failed);

    /* Eligibility changed after ZERO: no reopen, remap, or mutation. */
    fixture_attributes = FILE_ATTRIBUTE_SPARSE_FILE;
    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_LIMIT && !r.effect_attempted &&
          r.status == STATUS_NOT_SUPPORTED && r.check == VHD_COMPACTION_CHECK_STORAGE);
    fixture_attributes = 0;
    mapped = 1;
    before = calls;
    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_LIMIT && !r.effect_attempted &&
          calls == before && !sets && eof == grown && !s->tail_failed);
    mapped = 0;
    CHECK(create_calls == 1);

    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_REDUCED && r.status == STATUS_SUCCESS &&
          r.effect_attempted && r.eof_reduced_bytes == grown - eof &&
          r.allocation_reduced_bytes == allocation - fixture_allocation &&
          eof == original + 512 && fixture_allocation == eof && sets == 2);
    CHECK(!memcmp(prefix, bytes, (size_t)original) && !memcmp(bytes, bytes + eof - 512, 512));
    CHECK(vhd_kernel_writable_read(s, 0, observed, sizeof(observed)).status == VHD_OK &&
          !memcmp(expected, observed, sizeof(expected)));
    before = calls;
    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT && r.status == STATUS_SUCCESS &&
          !r.effect_attempted && !r.eof_reduced_bytes && !r.allocation_reduced_bytes && calls == before);
    tail_close(&s, &file);

    /* Re-querying a changed BAT must retain a new live extent. Allocation
     * remaining high despite a confirmed EOF decrease is a valid no-benefit. */
    tail_reset(8192);
    test_be32(bytes + 4100, UINT32_MAX);
    file = (vhd_kernel_storage){0};
    s = ordinary_open(&file, FALSE, TRUE);
    ordinary_append(s, data);
    ordinary_retire(s, 4096);
    ordinary_append(s, data);
    grown = eof;
    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT && !r.effect_attempted &&
          r.status == STATUS_SUCCESS && eof == grown && !sets);
    ordinary_retire(s, 4096);
    allocation_effect = 0;
    allocation = fixture_allocation;
    r = vhd_kernel_writable_deferred_tail(s);
    CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT && r.status == STATUS_SUCCESS &&
          r.effect_attempted && r.eof_reduced_bytes && !r.allocation_reduced_bytes &&
          fixture_allocation == allocation && sets == 2);
    tail_close(&s, &file);

    /* A lower error is never a deferral, even if its native status resembles
     * memory exhaustion. The original error and attempted-effect bit survive. */
    for (unsigned mode = 0; mode < 3; ++mode) {
        tail_reset(8192);
        test_be32(bytes + 4100, UINT32_MAX);
        file = (vhd_kernel_storage){0};
        s = ordinary_open(&file, FALSE, TRUE);
        ordinary_append(s, data);
        ordinary_retire(s, 4096);
        NTSTATUS failure = STATUS_INSUFFICIENT_RESOURCES;
        if (mode == 0) query_status = failure;
        if (mode == 1) allocation_status = failure;
        if (mode == 2) {
            /* The attribute shim injects its independent observation on
             * its second query, normally used by CREATE. */
            tag_queries = 1;
            tag_status = failure = STATUS_NOT_SUPPORTED;
        }
        r = vhd_kernel_writable_deferred_tail(s);
        CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED && r.status == failure &&
              r.effect_attempted == (mode == 1) && !r.eof_reduced_bytes && !r.allocation_reduced_bytes);
        CHECK(sets == (mode == 1 ? 2u : 0u) && s->tail_failed);
        before = calls;
        r = vhd_kernel_writable_deferred_tail(s);
        CHECK(r.outcome == VHD_KERNEL_DEFERRED_TAIL_FAILED && calls == before);
        assert_failed(s);
        tail_close(&s, &file);
    }
}
#endif
#ifndef KERNEL_TAIL_TEST_MAIN
#define KERNEL_TAIL_TEST_MAIN main
#endif
int KERNEL_TAIL_TEST_MAIN(int argc, char **argv)
{
    const char *names[] = {"admission",
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
        "ordinary_admission", "ordinary_zero", "ordinary_protection", "ordinary_failure",
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
        "deferred_results",
#endif
#if VHD_KERNEL_TAIL_MAINTENANCE
        "success", "protection", "failures", "writes",
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
        "allocation",
#endif
#endif
    };
    void (*const cases[])(void) = {test_admission,
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
        test_ordinary_admission, test_ordinary_zero, test_ordinary_protection, test_ordinary_failure,
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
        test_deferred_results,
#endif
#if VHD_KERNEL_TAIL_MAINTENANCE
        test_success, test_protection, test_failures, test_writes,
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
        test_allocation,
#endif
#endif
    };
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); ++i) if (!strcmp(argv[1], names[i])) {
        cases[i](); CHECK(!handles && !references && !pools); printf("kernel_tail.%s passed\n", names[i]); return 0;
    }
    return 2;
}
