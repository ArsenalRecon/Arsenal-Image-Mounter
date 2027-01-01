#include "differencing_image.h"

/* Includes both wrapper headers, discovery/probe scratch, the retained base,
 * common writer records/BAT/plan and replacement scratch at their actual
 * simultaneous peak. Common accounting additionally counts its base once. */
typedef struct image_allocation { uint64_t bytes, alignment; } image_allocation;
static void *allocate(void *context, size_t bytes)
{
    vhd_differencing_image *s = context;
    image_allocation *p;
    if (bytes > VHD_DIFFERENCING_IMAGE_BYTES - sizeof(*p) ||
        s->live > VHD_DIFFERENCING_IMAGE_BYTES - sizeof(*p) - bytes) {
        s->limit_hit = 1; return NULL;
    }
    p = s->underlying.allocate(s->underlying.context, bytes + sizeof(*p));
    if (p == NULL) return NULL;
    p->bytes = bytes + sizeof(*p); s->live += (size_t)p->bytes;
    if (s->live > s->peak) s->peak = s->live;
    return p + 1;
}
static void deallocate(void *context, void *pointer)
{
    vhd_differencing_image *s = context;
    image_allocation *p;
    if (pointer == NULL) return;
    p = (image_allocation *)pointer - 1;
    s->live -= (size_t)p->bytes;
    s->underlying.deallocate(s->underlying.context, p);
}
static vhd_status open_profile(vhd_differencing_image *s, const vhd_ro_member *leaf,
    const vhd_ro_chain_host *host, const vhd_allocator *allocator, uint64_t limit, const void *domain,
    const void *target_identity, vhd_flush_scope scope, uint64_t physical_limit)
{
    vhd_ro_ancestry ancestry = {0};
    vhd_status status;
    if (s == NULL || leaf == NULL || target_identity == NULL ||
        s->target.writer != NULL || s->parent != NULL || s->live != 0 ||
        allocator == NULL || allocator->allocate == NULL || allocator->deallocate == NULL)
        return VHD_INVALID_ARGUMENT;
    s->underlying = *allocator; s->allocator = (vhd_allocator){s, allocate, deallocate};
    s->peak = 0; s->limit_hit = 0;
    status = vhd_ro_ancestry_open(leaf, host, &s->allocator, limit, domain, &s->parent, &ancestry);
    if (status == VHD_OK)
        status = vhd_dynamic_image_open_child(&s->target, leaf->storage, &s->allocator,
            limit, target_identity, domain, &ancestry, scope, physical_limit);
    if (status != VHD_OK) {
        if (s->limit_hit && status == VHD_NO_MEMORY) status = VHD_OUT_OF_RANGE;
        vhd_differencing_image_close(s);
    }
    return status;
}
vhd_status vhd_differencing_image_open(vhd_differencing_image *s, const vhd_ro_member *leaf,
    const vhd_ro_chain_host *host, const vhd_allocator *allocator, uint64_t limit, const void *domain)
{
    return open_profile(s, leaf, host, allocator, limit, domain,
        leaf == NULL ? NULL : leaf->identity, VHD_FLUSH_HOST, VHD_DYNAMIC_IMAGE_MAX_PHYSICAL);
}
vhd_status vhd_differencing_image_open_volatile(vhd_differencing_image *s, const vhd_ro_member *leaf,
    const vhd_ro_chain_host *host, const vhd_allocator *allocator, uint64_t limit, const void *domain,
    const void *target_identity, uint64_t physical_limit)
{
    return open_profile(s, leaf, host, allocator, limit, domain,
                        target_identity, VHD_FLUSH_VOLATILE, physical_limit);
}
void vhd_differencing_image_close(vhd_differencing_image *s)
{
    if (s == NULL) return;
    vhd_dynamic_image_close(&s->target); /* Writer releases borrowed ancestry first. */
    vhd_ro_chain_close(&s->parent); /* Base engine before parent handles. */
}
