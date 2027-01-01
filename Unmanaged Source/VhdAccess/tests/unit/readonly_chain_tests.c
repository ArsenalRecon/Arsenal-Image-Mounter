#include "../test_check.h"
#include "chain_fixture.h"
#include "parent_path.h"
#include "readonly_chain.h"

typedef struct host {
    test_chain *fixture;
    diff_image clone;
    size_t opens[2], live, closed;
    int missing, denied, ambiguous, cycle;
} host;
static vhd_status open_parent(void *context, const vhd_ro_member *referrer, int absolute, const uint16_t *path,
                              size_t chars, vhd_ro_member *out)
{
    host *h = context;
    size_t index;
    ++h->opens[absolute];
    if (h->denied && !absolute) return VHD_IO_ERROR;
    if ((h->missing == 1 && !absolute) || (h->missing == 2 && absolute)) return VHD_END_OF_FILE;
    if (chars < 6 || path[chars - 5] < '0' || path[chars - 5] > '9') return VHD_NOT_SUPPORTED;
    index = (size_t)(path[chars - 5] - '0');
    if (index >= h->fixture->depth) return VHD_END_OF_FILE;
    if (referrer->identity != &h->fixture->images[index + 1]) return VHD_INVALID_BINDING;
    ++h->live;
    *out = (vhd_ro_member){&h->fixture->images[index].f.storage, &h->fixture->images[index], h};
    if (h->cycle) out->identity = &h->fixture->images[h->fixture->depth];
    if (absolute && h->ambiguous) { out->storage = &h->clone.storage; out->identity = &h->clone; }
    return VHD_OK;
}
static int same_test_anchor(const vhd_ro_member *a, const vhd_ro_member *b)
{
    return a->handle == b->handle;
}
static void close_parent(void *context, vhd_ro_member *member)
{
    host *h = context;
    if (member->handle == h && h->live != 0) { --h->live; ++h->closed; }
    else h->fixture->ca.bad = 1;
    *member = (vhd_ro_member){0};
}
static void locator_text(diff_image *f, size_t slot, const char *text)
{
    size_t off = slot == 0 ? 1536 : 8192;
    size_t chars = strlen(text);
    for (size_t i = 0; i < chars; ++i) {
        f->bytes[off + i * 2] = (unsigned char)text[i]; f->bytes[off + i * 2 + 1] = 0;
    }
    test_be32(diff_locator(f, slot) + 8, (uint32_t)(chars * 2));
}
static int setup(test_chain *t, size_t depth, uint32_t base)
{
    CHECK(chain_init(t, depth, 16384 * 3 + 512, base, 8192, 16384, 32768));
    for (size_t i = 1; i <= depth; ++i) {
        char relative[] = "p0.vhd", absolute[] = "C:\\p0.vhd";
        relative[1] = (char)('0' + i - 1); absolute[4] = relative[1];
        locator_text(&t->images[i].f, 0, absolute);
        locator_text(&t->images[i].f, 1, relative);
        diff_seal(&t->images[i].f);
        t->images[i].f.data_phase = 1;
    }
    t->images[0].f.data_phase = 1;
    chain_capture(t);
    return 0;
}
static vhd_status open_chain(test_chain *t, host *h, vhd_ro_chain **reader, vhd_fixed_info *info)
{
    vhd_ro_member leaf = {&t->images[t->depth].f.storage, &t->images[t->depth], NULL};
    vhd_ro_chain_host callbacks = {h, open_parent, close_parent, same_test_anchor, NULL};
    vhd_allocator allocator = {&t->ca, chain_allocate, chain_deallocate};
    return vhd_ro_chain_open(&leaf, &callbacks, &allocator, t->capacity, reader, info);
}
static int reads(void)
{
    for (uint32_t base = 2; base <= 3; ++base) {
        for (size_t depth = 1; depth <= 3; ++depth) {
            test_chain t;
            vhd_ro_chain *reader = NULL;
            vhd_fixed_info info;
            unsigned char got[1027];
            CHECK(setup(&t, depth, base) == 0);
            host h = {0}; h.fixture = &t;
            CHECK(open_chain(&t, &h, &reader, &info) == VHD_OK);
            CHECK(info.disk_type == 4 && info.virtual_size == t.capacity && h.live == depth);
            for (uint64_t offset = 0; offset < t.capacity; offset += sizeof(got)) {
                vhd_io_result io = vhd_ro_chain_read(reader, offset, got, sizeof(got));
                size_t expected = t.capacity - offset < sizeof(got) ? (size_t)(t.capacity - offset) : sizeof(got);
                CHECK(io.status == VHD_OK && io.transferred == expected);
                for (size_t i = 0; i < expected; ++i) CHECK(got[i] == chain_expected(&t, offset + i));
            }
            CHECK(vhd_ro_chain_read(reader, t.capacity, got, sizeof(got)).transferred == 0);
            CHECK(vhd_ro_chain_read(reader, UINT64_MAX, got, 2).status == VHD_OUT_OF_RANGE);
            size_t allocations = t.ca.calls;
            t.images[0].f.fail_at = t.images[0].f.reads + 1;
            CHECK(vhd_ro_chain_read(reader, 1024, got, 512).status == VHD_IO_ERROR);
            CHECK(t.ca.calls == allocations); /* No read-time allocation. */
            vhd_ro_chain_close(&reader); vhd_ro_chain_close(&reader);
            CHECK(reader == NULL && h.live == 0 && chain_preserved(&t));
            chain_dispose(&t);
        }
    }
    return 0;
}
static int failures(void)
{
    test_chain t;
    vhd_ro_chain *reader = NULL;
    vhd_fixed_info info = {0}, saved = {0};
    CHECK(setup(&t, 1, 2) == 0);
    host h = {0}; h.fixture = &t;
    h.denied = 1;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_IO_ERROR && h.opens[1] == 0);
    CHECK(reader == NULL && h.live == 0 && memcmp(&saved, &info, sizeof(info)) == 0);
    h.denied = 0;
    for (int missing = 1; missing <= 2; ++missing) {
        h.missing = missing;
        CHECK(open_chain(&t, &h, &reader, &info) == VHD_OK);
        vhd_ro_chain_close(&reader); CHECK(h.live == 0);
    }
    h.missing = 0; h.cycle = 1;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_INVALID_BINDING);
    CHECK(reader == NULL && h.live == 0);
    h.cycle = 0;
    CHECK(diff_init(&h.clone, 2, t.capacity, 8192));
    h.ambiguous = 1;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_NOT_SUPPORTED);
    CHECK(reader == NULL && h.live == 0); free(h.clone.bytes); h.ambiguous = 0;
    test_be32(t.images[1].f.bytes + 568, UINT32_MAX);
    t.images[1].f.bytes[552] ^= 1; diff_seal(&t.images[1].f);
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_PARENT_MISMATCH && h.live == 0);
    t.images[1].f.bytes[552] ^= 1; diff_seal(&t.images[1].f);
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_OK);
    vhd_ro_chain_close(&reader);
    CHECK(h.live == 0);
    /* Bad UTF-16 is terminal even when the other candidate would resolve. */
    t.images[1].f.bytes[8192] = 0; t.images[1].f.bytes[8193] = 0xd8;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_NOT_SUPPORTED && h.live == 0);
    memcpy(t.images[1].f.bytes, t.images[1].before, t.images[1].f.size);
    CHECK(chain_preserved(&t)); chain_dispose(&t);
    CHECK(setup(&t, 9, 2) == 0); h = (host){0}; h.fixture = &t;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_OUT_OF_RANGE);
    CHECK(h.live == 0 && reader == NULL && chain_preserved(&t)); chain_dispose(&t);
    return 0;
}
static int allocation_failures(void)
{
    test_chain t;
    vhd_ro_chain *reader = NULL;
    vhd_fixed_info info;
    CHECK(setup(&t, 2, 3) == 0);
    host h = {0}; h.fixture = &t;
    CHECK(open_chain(&t, &h, &reader, &info) == VHD_OK);
    size_t calls = t.ca.calls;
    vhd_ro_chain_close(&reader);
    for (size_t fail = 1; fail <= calls; ++fail) {
        t.ca.calls = 0; t.ca.fail_at = fail;
        CHECK(open_chain(&t, &h, &reader, &info) == VHD_NO_MEMORY);
        CHECK(reader == NULL && h.live == 0 && t.ca.used == 0 && !t.ca.bad);
    }
    CHECK(chain_preserved(&t)); chain_dispose(&t);
    return 0;
}
static int paths(void)
{
    const char *invalid[] = {"", ".", "..", "parent\\x", "../x", "x:stream", "x?", "x*",
        "x<", "x>", "x|", "x\"", "x.", "x ", "x\x01"};
    uint16_t path[VHD_RO_MAX_PATH + 1] = {0};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        size_t n = strlen(invalid[i]);
        for (size_t j = 0; j < n; ++j) path[j] = (uint16_t)(unsigned char)invalid[i][j];
        CHECK(!vhd_ro_component_valid(path, n));
    }
    const char *valid = "parent-1.vhd";
    for (size_t i = 0; i < strlen(valid); ++i) path[i] = (uint16_t)(unsigned char)valid[i];
    CHECK(vhd_ro_component_valid(path, strlen(valid)));
    CHECK(!vhd_ro_component_valid(path, VHD_RO_MAX_PATH + 1) && !vhd_ro_component_valid(NULL, 1));
    path[0] = 'C'; path[1] = ':'; path[2] = '\\'; path[3] = 'x';
    CHECK(vhd_path_drive_absolute(path, 4) && vhd_path_drive_absolute(path, 3) &&
          !vhd_path_drive_absolute(path, 2));
    path[2] = '/'; CHECK(vhd_path_drive_absolute(path, 4));
    path[0] = '\\'; path[1] = '\\'; CHECK(!vhd_path_drive_absolute(path, 4));
    CHECK(!vhd_path_drive_absolute(NULL, 4));
    return 0;
}
int main(void)
{
    CHECK(reads() == 0);
    CHECK(failures() == 0);
    CHECK(allocation_failures() == 0);
    CHECK(paths() == 0);
    return 0;
}
