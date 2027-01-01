#ifndef DYNAMIC_WRITE_ORACLE_H
#define DYNAMIC_WRITE_ORACLE_H
/* Independent byte oracle for disposable synthetic images. No production VHD
 * decoder, mapper or writer is used. Python authors the separate CI golden. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define DW_STEPS 12u
typedef struct dw_oracle {
    const unsigned char *original;
    size_t original_length, capacity, block, bitmap, table, count;
    unsigned applied;
    unsigned char *logical, *presence;
} dw_oracle;
static inline uint32_t dw_u32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t dw_u64(const unsigned char *p)
{ return (uint64_t)dw_u32(p) << 32 | dw_u32(p + 4); }
static inline int dw_bound(size_t off, size_t n, size_t total)
{ return off <= total && n <= total - off; }
static inline int dw_zero(const unsigned char *p, size_t n)
{ for (size_t i = 0; i < n; ++i) if (p[i] != 0) return 0; return 1; }
static inline void dw_range(const dw_oracle *o, unsigned i, size_t *off, size_t *n)
{
    const size_t offsets[DW_STEPS] = {7, 511, 513, o->block + 3, 2 * o->block - 513,
        2 * o->block + 31, 3 * o->block + 512, o->capacity - 17,
        (o->block / 8) & ~(size_t)511, o->block - 3, 4 * o->block - 513, o->block + 3};
    const size_t lengths[DW_STEPS] = {17, 1027, 21, 509, 1031, 7, 513, 17, 4096, 1027, 1025, 7};
    *off = offsets[i]; *n = lengths[i];
}
static inline unsigned char dw_payload(unsigned i, size_t j)
{ return i == 6 ? 0 : (unsigned char)(0x93u ^ (i * 19u) ^ ((j * 37u + j / 251u) & 255u)); }
static inline int dw_init_parent(dw_oracle *o, const unsigned char *raw, size_t n,
                                 const unsigned char *parent, size_t parent_length)
{
    if (n < 2048 || n > 64u * 1024u * 1024u || n % 512 != 0 ||
        memcmp(raw, "conectix", 8) || dw_u32(raw + 60) != (parent == NULL ? 3u : 4u) || raw[84] != 0 ||
        memcmp(raw, raw + n - 512, 512) || dw_u64(raw + 16) != 512 ||
        memcmp(raw + 512, "cxsparse", 8)) return 0;
    uint64_t cap = dw_u64(raw + 48), table = dw_u64(raw + 528);
    uint32_t block = dw_u32(raw + 544), count = dw_u32(raw + 540);
    if (cap < 4 * UINT64_C(4096) + 512 || cap > 64u * 1024u * 1024u ||
        block < 4096 || block > 4194304 || (block & (block - 1)) ||
        cap != 4 * (uint64_t)block + 512 || count != 5 || table > n ||
        !dw_bound((size_t)table, (size_t)count * 4, n - 512) ||
        (parent != NULL && parent_length != cap)) return 0;
    o->original = raw; o->original_length = n; o->capacity = (size_t)cap;
    o->block = block; o->bitmap = ((block / 512 + 4095u) / 4096u) * 512u;
    o->table = (size_t)table; o->count = count; o->applied = 0;
    o->logical = calloc(1, o->capacity);
    o->presence = calloc(o->count, o->block / 512);
    if (o->logical == NULL || o->presence == NULL) return 0;
    if (parent != NULL) memcpy(o->logical, parent, o->capacity);
    for (size_t b = 0; b < count; ++b) {
        uint32_t e = dw_u32(raw + o->table + b * 4);
        if (e == UINT32_MAX) continue;
        uint64_t start = (uint64_t)e * 512;
        if (start > n || !dw_bound((size_t)start, o->bitmap + block, n - 512)) return 0;
        for (size_t s = 0; s < block / 512; ++s) {
            int has = !!(raw[(size_t)start + s / 8] & (128u >> (s % 8)));
            o->presence[b * (block / 512) + s] = (unsigned char)has;
            const unsigned char *data = raw + (size_t)start + o->bitmap + s * 512;
            if (!has && !dw_zero(data, 512)) return 0;
            size_t logical = b * block + s * 512;
            if (has && logical < cap) memcpy(o->logical + logical, data, 512);
        }
    }
    return 1;
}
static inline int dw_init(dw_oracle *o, const unsigned char *raw, size_t n)
{ return dw_init_parent(o, raw, n, NULL, 0); }
static inline void dw_apply(dw_oracle *o, unsigned i)
{
    size_t off, n; dw_range(o, i, &off, &n);
    for (size_t j = 0; j < n; ++j) o->logical[off + j] = dw_payload(i, j);
    for (size_t s = off / 512; s <= (off + n - 1) / 512; ++s) o->presence[s] = 1;
    o->applied = i + 1;
}
static inline void dw_destroy(dw_oracle *o)
{ free(o->logical); free(o->presence); o->logical = o->presence = NULL; }
static inline int dw_backing(const dw_oracle *o, const unsigned char *raw, size_t n)
{
    size_t extent = o->bitmap + o->block, charge = extent + 512;
    if (n < o->original_length || (n - o->original_length) % charge ||
        memcmp(raw, o->original, 512) || memcmp(raw + n - 512, o->original, 512)) return 0;
    unsigned char *allowed = calloc(1, o->original_length);
    if (allowed == NULL) return 0;
    /* Only requested bytes of originally present sectors and affected BAT
     * words may change in the original prefix. All other metadata, original
     * bitmaps, clear-sector bytes, padding, gaps and old footer are immutable. */
    for (unsigned i = 0; i < o->applied; ++i) {
        size_t off, len; dw_range(o, i, &off, &len);
        for (size_t b = off / o->block; b <= (off + len - 1) / o->block; ++b)
            memset(allowed + o->table + b * 4, 1, 4);
        for (size_t j = 0; j < len; ++j) {
            size_t logical = off + j, b = logical / o->block, within = logical % o->block;
            uint32_t e = dw_u32(o->original + o->table + b * 4);
            if (e != UINT32_MAX && (o->original[(size_t)e * 512 + within / 4096] &
                (128u >> ((within / 512) % 8))))
                allowed[(size_t)e * 512 + o->bitmap + within] = 1;
        }
    }
    int good = 1;
    for (size_t j = 0; j < o->original_length; ++j)
        if (!allowed[j] && raw[j] != o->original[j]) good = 0;
    free(allowed);
    if (!good) return 0;
    for (size_t at = o->original_length; at < n; at += charge) {
        if (memcmp(raw + at + extent, o->original, 512)) return 0;
        for (size_t s = 0; s < o->block / 512; ++s)
            if (!(raw[at + s / 8] & (128u >> (s % 8))) &&
                !dw_zero(raw + at + o->bitmap + s * 512, 512)) return 0;
        size_t used = (o->block / 512 + 7) / 8;
        if (!dw_zero(raw + at + used, o->bitmap - used)) return 0;
    }
    for (size_t b = 0; b < o->count; ++b) {
        uint32_t e = dw_u32(raw + o->table + b * 4);
        size_t first = b * (o->block / 512);
        int any = !dw_zero(o->presence + first, o->block / 512);
        if (e == UINT32_MAX) { if (any) return 0; continue; }
        uint64_t off = (uint64_t)e * 512;
        uint32_t old = dw_u32(o->original + o->table + b * 4);
        if (!any || off > n || !dw_bound((size_t)off, extent, n - 512)) return 0;
        if (e != old && (off < o->original_length || (off - o->original_length) % charge)) return 0;
        for (size_t j = 0; j < b; ++j) if (dw_u32(raw + o->table + j * 4) == e) return 0;
        for (size_t s = 0; s < o->block / 512; ++s) {
            int has = !!(raw[(size_t)off + s / 8] & (128u >> (s % 8)));
            if (has != o->presence[first + s]) return 0;
            size_t logical = b * o->block + s * 512;
            const unsigned char *data = raw + (size_t)off + o->bitmap + s * 512;
            if (!has) {
                if (!dw_zero(data, 512)) return 0; /* Child clear bytes stay physical zero. */
            } else if (logical < o->capacity) {
                if (memcmp(data, o->logical + logical, 512)) return 0;
            } else if (!dw_zero(data, 512)) return 0;
        }
    }
    return 1;
}
#endif
