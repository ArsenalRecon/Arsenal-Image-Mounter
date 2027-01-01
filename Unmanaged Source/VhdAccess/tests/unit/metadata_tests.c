#include <stdlib.h>
#include <string.h>
#include "../test_check.h"
#include "format.h"
#include "layout.h"

/* Frozen bytes; neither the production checksum nor a production encoder made
 * these fixtures. Manifest and separate Python verifier record their oracle.
 */
static const unsigned char fixed_footer[] = {
#include "../fixtures/metadata/fixed_footer.inc"
};
static const unsigned char dynamic_footer[] = {
#include "../fixtures/metadata/dynamic_footer.inc"
};
static const unsigned char differencing_header[] = {
#include "../fixtures/metadata/differencing_header.inc"
};

_Static_assert(sizeof(fixed_footer) == 512, "fixture length");
_Static_assert(sizeof(dynamic_footer) == 512, "fixture length");
_Static_assert(sizeof(differencing_header) == 1024, "fixture length");

static void put_be32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)(value >> 24);
    p[1] = (unsigned char)(value >> 16);
    p[2] = (unsigned char)(value >> 8);
    p[3] = (unsigned char)value;
}

/* Test-only checksum oracle for deliberately altered records. Golden checksum
 * expectations below are literals independently verified before decoding.
 */
static void reseal(unsigned char *bytes, size_t size, size_t offset)
{
    uint64_t total = 0;
    memset(bytes + offset, 0, 4);
    for (size_t i = 0; i < size; ++i) {
        total += bytes[i];
    }
    put_be32(bytes + offset, UINT32_MAX - (uint32_t)total);
}

static int test_footer(void)
{
    vhd_footer footer;
    uint32_t checksum;
    const unsigned char id[] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    unsigned char unaligned[514];
    memset(unaligned, 0xa5, sizeof(unaligned));
    memcpy(unaligned + 1, fixed_footer, sizeof(fixed_footer));
    CHECK(vhd_footer_checksum(unaligned + 1, 513, &checksum) == VHD_OK);
    CHECK(checksum == 0xffffe59bu);
    CHECK(vhd_decode_footer(unaligned + 1, 513, &footer) == VHD_OK);
    CHECK(footer.features == 2 && footer.format_version == 0x00010000);
    CHECK(footer.data_offset == UINT64_MAX && footer.timestamp == 0x89abcdefu);
    CHECK(memcmp(footer.creator_application, "Tst!", 4) == 0);
    CHECK(footer.creator_version == 0x01020304);
    CHECK(memcmp(footer.creator_host_os, "Wi2k", 4) == 0);
    CHECK(footer.original_size == UINT64_C(0x0000000102340000));
    CHECK(footer.current_size == UINT64_C(0x0000000204680000));
    CHECK(footer.cylinders == 0x1357 && footer.heads == 16 &&
          footer.sectors_per_track == 63);
    CHECK(footer.disk_type == 2 && footer.checksum == 0xffffe59bu);
    CHECK(memcmp(footer.unique_id, id, sizeof(id)) == 0 && footer.saved_state == 1);
    for (size_t i = 0; i < sizeof(footer.reserved); ++i) {
        CHECK(footer.reserved[i] == 0);
    }
    CHECK(unaligned[0] == 0xa5 && unaligned[513] == 0xa5);
    CHECK(memcmp(unaligned + 1, fixed_footer, 512) == 0);

    CHECK(vhd_decode_footer(dynamic_footer, sizeof(dynamic_footer), &footer) == VHD_OK);
    CHECK(footer.data_offset == UINT64_C(0x0000000100000200));
    CHECK(footer.original_size == 67109376 && footer.current_size == 67109376);
    CHECK(footer.disk_type == 3 && footer.saved_state == 0);
    CHECK(footer.checksum == 0xffffee29u);

    /* These are raw observations, not acceptance policies for image opens. */
    memcpy(unaligned, dynamic_footer, 512);
    put_be32(unaligned + 60, 4);
    put_be32(unaligned + 8, 0); /* FMT08: no feature-zero decision. */
    memset(unaligned + 16, 0, 4); /* FMT01: zero-extended sentinel. */
    memset(unaligned + 20, 0xff, 4);
    unaligned[84] = 0xfe;
    unaligned[85] = 0x19;
    unaligned[511] = 0x73;
    reseal(unaligned, 512, 64);
    CHECK(vhd_decode_footer(unaligned, 512, &footer) == VHD_OK);
    CHECK(footer.disk_type == 4 && footer.features == 0);
    CHECK(footer.data_offset == UINT64_C(0xffffffff) && footer.saved_state == 0xfe);
    CHECK(footer.reserved[0] == 0x19 && footer.reserved[426] == 0x73);
    put_be32(unaligned + 60, 0x87654321u);
    put_be32(unaligned + 8, 0xffffffffu);
    reseal(unaligned, 512, 64);
    CHECK(vhd_decode_footer(unaligned, 512, &footer) == VHD_OK);
    CHECK(footer.disk_type == 0x87654321u && footer.features == UINT32_MAX);
    return 0;
}

static int test_header(void)
{
    vhd_dynamic_header header;
    uint32_t checksum;
    unsigned char unaligned[1026];
    const unsigned char id[] = {
        0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88,
        0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00
    };
    const unsigned char name_prefix[] = {
        0x00, 0x50, 0x00, 0xe4, 0x4e, 0x2d, 0xd8, 0x00, 0xdc, 0x00
    };
    const char codes[8][4] = {
        { 'W', '2', 'r', 'u' }, { 'W', '2', 'k', 'u' },
        { 'M', 'a', 'c', 'X' }, { 'M', 'a', 'c', ' ' },
        { 'W', 'i', '2', 'r' }, { 'W', 'i', '2', 'k' },
        { 0, 0, 0, 0 }, { 'T', 's', 't', '!' }
    };
    const uint32_t spaces[] = { 1, 512, 0x10203040, 0, 2, 3, 4, UINT32_MAX };
    const uint32_t lengths[] = { 22, 44, 0x50607080, 0, 2, 3, 4, UINT32_MAX };
    memset(unaligned, 0xa5, sizeof(unaligned));
    memcpy(unaligned + 1, differencing_header, 1024);
    CHECK(vhd_dynamic_header_checksum(unaligned + 1, 1025, &checksum) == VHD_OK);
    CHECK(checksum == 0xffffd17fu);
    CHECK(vhd_decode_dynamic_header(unaligned + 1, 1025, &header) == VHD_OK);
    CHECK(header.data_offset == UINT64_C(0xffffffff));
    CHECK(header.table_offset == UINT64_C(0x0000000200000600));
    CHECK(header.header_version == 0x00010000 && header.max_table_entries == 129);
    CHECK(header.block_size == 524288 && header.checksum == 0xffffd17fu);
    CHECK(memcmp(header.parent_unique_id, id, sizeof(id)) == 0);
    CHECK(header.parent_timestamp == 0x10203040 && header.reserved == 0);
    CHECK(memcmp(header.parent_name_raw, name_prefix, sizeof(name_prefix)) == 0);
    for (size_t i = 10; i < 510; ++i) {
        CHECK(header.parent_name_raw[i] == 0);
    }
    CHECK(header.parent_name_raw[510] == 0xab && header.parent_name_raw[511] == 0xcd);
    for (size_t i = 0; i < 8; ++i) {
        const vhd_parent_locator *locator = &header.locators[i];
        CHECK(memcmp(locator->platform_code, codes[i], 4) == 0);
        CHECK(locator->data_space_raw == spaces[i] && locator->data_length == lengths[i]);
        CHECK(locator->reserved == (i == 7 ? 0x90abcdefu : 0));
        CHECK(locator->data_offset == UINT64_C(0x0102030405060708) +
              i * UINT64_C(0x0101010101010101));
    }
    for (size_t i = 0; i < sizeof(header.reserved_tail); ++i) {
        CHECK(header.reserved_tail[i] == 0);
    }
    CHECK(unaligned[0] == 0xa5 && unaligned[1025] == 0xa5);
    CHECK(memcmp(unaligned + 1, differencing_header, 1024) == 0);

    memcpy(unaligned, differencing_header, 1024);
    memset(unaligned + 8, 0xff, 8);
    put_be32(unaligned + 28, UINT32_MAX);
    put_be32(unaligned + 32, 1536); /* Layout validator, not decoder, rejects it. */
    put_be32(unaligned + 60, 0x12345678);
    unaligned[768] = 0x9a;
    unaligned[1023] = 0xbc;
    reseal(unaligned, 1024, 36);
    CHECK(vhd_decode_dynamic_header(unaligned, 1024, &header) == VHD_OK);
    CHECK(header.data_offset == UINT64_MAX && header.max_table_entries == UINT32_MAX);
    CHECK(header.block_size == 1536 && header.reserved == 0x12345678);
    CHECK(header.reserved_tail[0] == 0x9a && header.reserved_tail[255] == 0xbc);
    return 0;
}

static int test_malformed(void)
{
    vhd_footer footer;
    vhd_dynamic_header header;
    unsigned char saved_footer[sizeof(footer)], saved_header[sizeof(header)];
    unsigned char bytes[1024];
    uint32_t checksum = 123;
    memset(&footer, 0xa5, sizeof(footer));
    memset(&header, 0xa5, sizeof(header));
    memcpy(saved_footer, &footer, sizeof(footer));
    memcpy(saved_header, &header, sizeof(header));
    CHECK(vhd_decode_footer(NULL, 512, &footer) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_decode_footer(fixed_footer, 512, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_decode_dynamic_header(NULL, 1024, &header) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_decode_dynamic_header(differencing_header, 1024, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_footer_checksum(NULL, 512, &checksum) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_footer_checksum(fixed_footer, 512, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_dynamic_header_checksum(NULL, 1024, &checksum) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_dynamic_header_checksum(differencing_header, 1024, NULL) == VHD_INVALID_ARGUMENT);

    /* Allocate exactly the available prefix so ASan also checks short inputs. */
    for (size_t length = 0; length < 1024; ++length) {
        unsigned char *prefix = (unsigned char *)malloc(length == 0 ? 1 : length);
        CHECK(prefix != NULL);
        memcpy(prefix, differencing_header, length);
        CHECK(vhd_decode_dynamic_header(prefix, length, &header) == VHD_TRUNCATED_METADATA);
        CHECK(vhd_dynamic_header_checksum(prefix, length, &checksum) == VHD_TRUNCATED_METADATA);
        if (length < 512) {
            memcpy(prefix, fixed_footer, length);
            CHECK(vhd_decode_footer(prefix, length, &footer) == VHD_TRUNCATED_METADATA);
            CHECK(vhd_footer_checksum(prefix, length, &checksum) == VHD_TRUNCATED_METADATA);
        }
        free(prefix);
        CHECK(checksum == 123);
        CHECK(memcmp(&footer, saved_footer, sizeof(footer)) == 0);
        CHECK(memcmp(&header, saved_header, sizeof(header)) == 0);
    }

    /* Mutate every byte independently, including padding and checksum fields. */
    for (size_t i = 0; i < 1024; ++i) {
        memcpy(bytes, differencing_header, 1024);
        bytes[i] ^= 1;
        CHECK(vhd_decode_dynamic_header(bytes, 1024, &header) == VHD_INVALID_METADATA);
        CHECK(memcmp(&header, saved_header, sizeof(header)) == 0);
        if (i < 512) {
            memcpy(bytes, fixed_footer, 512);
            bytes[i] ^= 1;
            CHECK(vhd_decode_footer(bytes, 512, &footer) == VHD_INVALID_METADATA);
            CHECK(memcmp(&footer, saved_footer, sizeof(footer)) == 0);
        }
    }
    memcpy(bytes, fixed_footer, 512);
    memset(bytes + 64, 0, 4);
    CHECK(vhd_footer_checksum(bytes, 512, &checksum) == VHD_OK && checksum == 0xffffe59bu);
    memset(bytes + 64, 0xff, 4);
    CHECK(vhd_footer_checksum(bytes, 512, &checksum) == VHD_OK && checksum == 0xffffe59bu);
    bytes[0] = 'C';
    reseal(bytes, 512, 64);
    CHECK(vhd_decode_footer(bytes, 512, &footer) == VHD_INVALID_METADATA);
    memcpy(bytes, differencing_header, 1024);
    memset(bytes + 36, 0, 4);
    CHECK(vhd_dynamic_header_checksum(bytes, 1024, &checksum) == VHD_OK && checksum == 0xffffd17fu);
    memset(bytes + 36, 0xff, 4);
    CHECK(vhd_dynamic_header_checksum(bytes, 1024, &checksum) == VHD_OK && checksum == 0xffffd17fu);
    bytes[0] = 'C';
    reseal(bytes, 1024, 36);
    CHECK(vhd_decode_dynamic_header(bytes, 1024, &header) == VHD_INVALID_METADATA);

    const uint32_t versions[] = { 0, 1, 0x00010001, 0x00020000, UINT32_MAX };
    for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i) {
        memcpy(bytes, fixed_footer, 512);
        put_be32(bytes + 12, versions[i]);
        reseal(bytes, 512, 64);
        CHECK(vhd_decode_footer(bytes, 512, &footer) == VHD_NOT_SUPPORTED);
        memcpy(bytes, differencing_header, 1024);
        put_be32(bytes + 24, versions[i]);
        reseal(bytes, 1024, 36);
        CHECK(vhd_decode_dynamic_header(bytes, 1024, &header) == VHD_NOT_SUPPORTED);
    }
    CHECK(memcmp(&footer, saved_footer, sizeof(footer)) == 0);
    CHECK(memcmp(&header, saved_header, sizeof(header)) == 0);
    return 0;
}

static int test_arithmetic(void)
{
    uint64_t out = 91;
    CHECK(vhd_checked_add_u64(1, 2, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_checked_mul_u64(1, 2, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_ceil_div_u64(1, 2, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_round_up_u64(1, 2, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_checked_add_u64(UINT64_MAX, 1, &out) == VHD_OUT_OF_RANGE && out == 91);
    CHECK(vhd_checked_mul_u64(UINT64_MAX, 2, &out) == VHD_OUT_OF_RANGE && out == 91);
    CHECK(vhd_ceil_div_u64(1, 0, &out) == VHD_INVALID_ARGUMENT && out == 91);
    CHECK(vhd_round_up_u64(1, 0, &out) == VHD_INVALID_ARGUMENT && out == 91);
    CHECK(vhd_round_up_u64(UINT64_MAX, 512, &out) == VHD_OUT_OF_RANGE && out == 91);
    CHECK(vhd_checked_add_u64(UINT64_MAX - 1, 1, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_checked_add_u64(UINT64_MAX, 0, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_checked_mul_u64(0, UINT64_MAX, &out) == VHD_OK && out == 0);
    CHECK(vhd_checked_mul_u64(UINT64_MAX, 0, &out) == VHD_OK && out == 0);
    CHECK(vhd_checked_mul_u64(UINT64_MAX, 1, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_checked_mul_u64(UINT32_MAX, 512, &out) == VHD_OK && out == UINT64_C(2199023255040));
    CHECK(vhd_ceil_div_u64(UINT64_MAX, 1, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_ceil_div_u64(UINT64_MAX, 2, &out) == VHD_OK && out == UINT64_C(0x8000000000000000));
    CHECK(vhd_ceil_div_u64(UINT64_MAX, UINT64_MAX, &out) == VHD_OK && out == 1);
    CHECK(vhd_round_up_u64(UINT64_MAX, 1, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_round_up_u64(UINT64_MAX, UINT64_MAX, &out) == VHD_OK && out == UINT64_MAX);
    CHECK(vhd_round_up_u64(UINT64_MAX - 511, 512, &out) == VHD_OK && out == UINT64_MAX - 511);

    /* Independent small-number oracle uses repeated addition, not division. */
    for (uint64_t divisor = 1; divisor <= 33; ++divisor) {
        for (uint64_t input = 0; input <= 513; ++input) {
            uint64_t count = 0, rounded = 0;
            while (rounded < input) {
                rounded += divisor;
                ++count;
            }
            CHECK(vhd_ceil_div_u64(input, divisor, &out) == VHD_OK && out == count);
            CHECK(vhd_round_up_u64(input, divisor, &out) == VHD_OK && out == rounded);
        }
    }
    return 0;
}

static int test_layouts(void)
{
    const struct { uint32_t entries; uint64_t raw, stored; } bats[] = {
        { 0, 0, 0 }, { 1, 4, 512 }, { 127, 508, 512 },
        { 128, 512, 512 }, { 129, 516, 1024 }, { 256, 1024, 1024 },
        { UINT32_MAX, UINT64_C(17179869180), UINT64_C(17179869184) }
    };
    const struct { uint32_t bytes; uint64_t sectors, raw, stored, extent; } blocks[] = {
        { 512, 1, 1, 512, 1024 }, { 4096, 8, 1, 512, 4608 },
        { 524288, 1024, 128, 512, 524800 },
        { 2097152, 4096, 512, 512, 2097664 },
        { 4194304, 8192, 1024, 1024, 4195328 },
        { 0x80000000u, 4194304, 524288, 524288, UINT64_C(2148007936) }
    };
    const uint32_t invalid[] = { 0, 1, 511, 513, 1023, 1536, 524287, 524289, UINT32_MAX };
    vhd_bat_size bat;
    vhd_block_size block;
    unsigned char saved[sizeof(block)];
    uint64_t entries = 57;
    CHECK(vhd_calc_bat_size(129, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_calc_block_size(512, NULL) == VHD_INVALID_ARGUMENT);
    CHECK(vhd_calc_required_bat_entries(512, 512, NULL) == VHD_INVALID_ARGUMENT);
    for (size_t i = 0; i < sizeof(bats) / sizeof(bats[0]); ++i) {
        CHECK(vhd_calc_bat_size(bats[i].entries, &bat) == VHD_OK);
        CHECK(bat.raw_bytes == bats[i].raw && bat.stored_bytes == bats[i].stored);
    }
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); ++i) {
        CHECK(vhd_calc_block_size(blocks[i].bytes, &block) == VHD_OK);
        CHECK(block.sectors == blocks[i].sectors && block.bitmap_raw_bytes == blocks[i].raw);
        CHECK(block.bitmap_stored_bytes == blocks[i].stored && block.extent_bytes == blocks[i].extent);
    }
    memset(&block, 0xa5, sizeof(block));
    memcpy(saved, &block, sizeof(block));
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(vhd_calc_block_size(invalid[i], &block) == VHD_INVALID_METADATA);
        CHECK(memcmp(&block, saved, sizeof(block)) == 0);
        CHECK(vhd_calc_required_bat_entries(512, invalid[i], &entries) == VHD_INVALID_METADATA);
        CHECK(entries == 57);
    }
    CHECK(vhd_calc_required_bat_entries(0, 512, &entries) == VHD_OK && entries == 0);
    CHECK(vhd_calc_required_bat_entries(1, 512, &entries) == VHD_OK && entries == 1);
    CHECK(vhd_calc_required_bat_entries(67108864, 524288, &entries) == VHD_OK && entries == 128);
    CHECK(vhd_calc_required_bat_entries(67109376, 524288, &entries) == VHD_OK && entries == 129);
    CHECK(vhd_calc_required_bat_entries(UINT64_MAX, 512, &entries) == VHD_OK);
    CHECK(entries == UINT64_C(36028797018963968)); /* No narrowing to a BAT field. */
    /* A 129-entry table starting at 1536 protects bytes through 2559. */
    CHECK(vhd_calc_bat_size(129, &bat) == VHD_OK);
    CHECK(vhd_checked_add_u64(1536, bat.stored_bytes, &entries) == VHD_OK && entries == 2560);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    if (strcmp(argv[1], "footer") == 0) return test_footer();
    if (strcmp(argv[1], "header") == 0) return test_header();
    if (strcmp(argv[1], "malformed") == 0) return test_malformed();
    if (strcmp(argv[1], "arithmetic") == 0) return test_arithmetic();
    if (strcmp(argv[1], "layouts") == 0) return test_layouts();
    return 2;
}
