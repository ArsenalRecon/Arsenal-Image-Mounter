#include "readonly_chain.h"
#include "metadata_io.h"
#include "parent_path.h"
#include "sparse_overlay.h"

typedef struct ro_allocation { size_t bytes; uint64_t alignment; } ro_allocation;
struct vhd_ro_chain {
    vhd_allocator underlying, allocator;
    vhd_ro_chain_host host;
    size_t allocated, count;
    int limit_hit;
    uint64_t limit;
    vhd_ro_member members[VHD_RO_MAX_LINKS + 1]; /* Leaf first; leaf is borrowed. */
    unsigned remote_members;
    unsigned char ancestor_uuid[VHD_RO_MAX_LINKS + 1][16];
    vhd_chain_overlay overlays[VHD_RO_MAX_LINKS];
    vhd_chain_binding binding;
    vhd_ro_image base;
    vhd_chain_reader *reader;
    uint16_t path[VHD_RO_MAX_PATH + 1];
};

int vhd_ro_component_valid(const uint16_t *path, size_t n)
{
    if (path == NULL || n == 0 || n > VHD_RO_MAX_PATH || path[n - 1] == '.' ||
        path[n - 1] == ' ' || !vhd_path_valid_utf16(path, n))
        return 0;
    for (size_t i = 0; i < n; ++i) {
        uint16_t c = path[i];
        if (c < 32 || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') return 0;
    }
    return 1;
}
static void *allocate(void *context, size_t bytes)
{
    vhd_ro_chain *s = context;
    ro_allocation *p;
    if (bytes > VHD_RO_CHAIN_BYTES - sizeof(*p) ||
        s->allocated > VHD_RO_CHAIN_BYTES - sizeof(*p) - bytes) {
        s->limit_hit = 1; return NULL;
    }
    p = s->underlying.allocate(s->underlying.context, sizeof(*p) + bytes);
    if (p == NULL) return NULL;
    p->bytes = bytes + sizeof(*p);
    s->allocated += p->bytes;
    return p + 1;
}
static void deallocate(void *context, void *pointer)
{
    vhd_ro_chain *s = context;
    ro_allocation *p;
    if (pointer == NULL) return;
    p = (ro_allocation *)pointer - 1;
    s->allocated -= p->bytes;
    s->underlying.deallocate(s->underlying.context, p);
}
static vhd_differencing_options probe_options(vhd_ro_chain *s)
{
    return (vhd_differencing_options){s->limit, 4194304, VHD_IMAGE_MAX_BAT_ENTRIES, VHD_IMAGE_MAX_EXTENTS,
        VHD_RO_MAX_LOCATOR_BYTES, VHD_RO_CHAIN_BYTES, s->allocator};
}
static int equal_id(const unsigned char *a, const unsigned char *b)
{
    for (size_t i = 0; i < 16; ++i) if (a[i] != b[i]) return 0;
    return 1;
}
static vhd_status probe(vhd_ro_chain *s, const vhd_storage *storage, vhd_dynamic_info *info)
{
    uint64_t length;
    vhd_footer footer;
    vhd_status status = vhd_storage_get_length(storage, &length);
    if (status != VHD_OK) return status;
    if (length < 512) return VHD_TRUNCATED_METADATA;
    status = vhd_read_footer_at(storage, length - 512, &footer);
    if (status != VHD_OK) return status;
    if (footer.disk_type == 4) {
        vhd_sparse_prepared prepared = {0};
        vhd_differencing_options options = probe_options(s);
        status = vhd_sparse_prepare_unbound(storage, &options, 0, 0, &prepared).status;
        if (status == VHD_OK) *info = prepared.info;
        vhd_sparse_dispose(&options.allocator, &prepared);
    } else {
        vhd_ro_image image = {0};
        status = vhd_ro_image_open(&image, storage, &s->allocator, s->limit);
        if (status == VHD_OK) {
            *info = (vhd_dynamic_info){0};
            if (image.dynamic != NULL) status = vhd_dynamic_reader_get_info(image.dynamic, info);
            else info->footer = image.info;
        }
        vhd_ro_image_close(&image);
    }
    return status;
}
static int code(const vhd_parent_locator *p, const char *name)
{
    for (size_t i = 0; i < 4; ++i)
        if (p->platform_code[i] != (unsigned char)name[i]) return 0;
    return 1;
}
static vhd_status decode(vhd_ro_chain *s, const vhd_storage *storage,
                         const vhd_parent_locator *p, size_t *chars)
{
    unsigned char *raw = (unsigned char *)s->path;
    size_t units = p->data_length / 2;
    vhd_io_result io;
    if (p->data_length == 0 || p->data_length % 2 != 0) return VHD_NOT_SUPPORTED;
    if (units > VHD_RO_MAX_PATH) return VHD_OUT_OF_RANGE;
    io = vhd_storage_read_exact(storage, p->data_offset, raw, p->data_length);
    if (io.status != VHD_OK) return io.status;
    if (io.transferred != p->data_length) return VHD_END_OF_FILE;
    vhd_path_decode_utf16le(s->path, raw, units);
    if (s->path[units - 1] == 0) --units;
    if (units == 0 || !vhd_path_valid_utf16(s->path, units)) return VHD_NOT_SUPPORTED;
    s->path[units] = 0; *chars = units;
    return VHD_OK;
}

static vhd_status decode_parent_name(vhd_ro_chain *s, const vhd_dynamic_header *header, size_t *chars)
{
    const unsigned char *raw = header->parent_name_raw;
    const size_t units = sizeof(header->parent_name_raw) / 2;
    size_t length = 0;
    for (size_t i = 0; i < units; ++i) {
        uint16_t ch = (uint16_t)((uint16_t)raw[i * 2] << 8 | raw[i * 2 + 1]);
        if (ch == 0) continue;
        if (i != length) return VHD_NOT_SUPPORTED;
        s->path[length++] = ch;
    }
    if (length == 0) return VHD_END_OF_FILE;
    if (!vhd_ro_component_valid(s->path, length)) return VHD_NOT_SUPPORTED;
    *chars = length;
    return VHD_OK;
}

static vhd_status select_candidate(vhd_ro_chain *s, const vhd_ro_member *child,
    const vhd_sparse_prepared *p, int absolute, size_t chars, vhd_ro_member *selected,
    vhd_dynamic_info *selected_info)
{
    vhd_ro_member candidate = {0};
    vhd_dynamic_info info = {0};
    vhd_status status = s->host.open(s->host.context, child, absolute, s->path, chars, &candidate);
    if (status != VHD_OK) return status;
    if (candidate.storage == NULL || candidate.identity == NULL || candidate.handle == NULL)
        status = VHD_INVALID_BINDING;
    else status = probe(s, candidate.storage, &info);
    if (status == VHD_END_OF_FILE) status = VHD_TRUNCATED_METADATA;
    if (status == VHD_OK && (!equal_id(info.footer.unique_id, p->work->header.parent_unique_id) ||
                            info.footer.virtual_size != p->info.footer.virtual_size))
        status = VHD_PARENT_MISMATCH;
    if (status == VHD_OK) {
        int remote = s->host.is_remote != NULL &&
            s->host.is_remote(s->host.context, child, absolute, s->path, chars);
        for (size_t i = 0; i < s->count; ++i) {
            /* Different provider scopes can describe the same immutable file
             * differently. Reject a repeated UUID across remote ancestry as
             * an extra cycle guard. Only actual IDs establish alias equality. */
            if (candidate.identity == s->members[i].identity ||
                ((remote || (s->remote_members & (1u << i))) &&
                 equal_id(info.footer.unique_id, s->ancestor_uuid[i])))
                status = VHD_INVALID_BINDING;
        }
    }
    if (status == VHD_OK && selected->handle != NULL) {
        if (selected->identity != candidate.identity ||
            (info.footer.disk_type == 4 && (s->host.same_anchor == NULL ||
                !s->host.same_anchor(selected, &candidate))))
            status = VHD_NOT_SUPPORTED;
    }
    if (status == VHD_OK && selected->handle == NULL) {
        *selected = candidate;
        *selected_info = info;
    }
    else s->host.close(s->host.context, &candidate);
    return status;
}

static vhd_status parent(vhd_ro_chain *s, const vhd_ro_member *child, vhd_ro_member *selected,
                         vhd_dynamic_info *selected_info)
{
    vhd_sparse_prepared p = {0};
    vhd_differencing_options options = probe_options(s);
    int declared = 0;
    unsigned remote_slots = 0;
    size_t chars;
    vhd_status status = vhd_sparse_prepare_unbound(child->storage, &options, 0, 0, &p).status;
    if (status != VHD_OK) goto done;
    size_t member = s->count - 1u;
    if (s->host.is_remote != NULL) {
        if (s->host.is_remote(s->host.context, child, 0, NULL, 0))
            s->remote_members |= 1u << member;
        for (size_t i = 0; i < sizeof(s->ancestor_uuid[member]); ++i)
            s->ancestor_uuid[member][i] = p.info.footer.unique_id[i];
    }
    /* Within a tier inspect relative then absolute locators in slot order.
     * A local match suppresses network access only after the complete local
     * tier passes ambiguity, identity and error checks. */
    for (int network = 0; network < 2; ++network) {
        if (network && (remote_slots == 0 || selected->handle != NULL)) break;
        for (int absolute = 0; absolute <= 1; ++absolute) {
            for (size_t i = 0; i < VHD_PARENT_LOCATOR_COUNT; ++i) {
                const vhd_parent_locator *locator = &p.work->header.locators[i];
                if (!code(locator, absolute ? "W2ku" : "W2ru")) continue;
                if (network && !(remote_slots & (1u << i))) continue;
                declared = 1;
                status = decode(s, child->storage, locator, &chars);
                if (status != VHD_OK) goto done;
                if (!network && s->host.is_remote != NULL &&
                    s->host.is_remote(s->host.context, child, absolute, s->path, chars)) {
                    remote_slots |= 1u << i;
                    continue;
                }
                status = select_candidate(s, child, &p, absolute, chars, selected, selected_info);
                if (status != VHD_OK && status != VHD_END_OF_FILE) goto done;
            }
        }
    }
    if (!declared) {
        status = decode_parent_name(s, &p.work->header, &chars);
        if (status != VHD_OK) goto done;
        status = select_candidate(s, child, &p, 0, chars, selected, selected_info);
        if (status != VHD_OK) goto done;
    }
    status = selected->handle == NULL ? VHD_END_OF_FILE : VHD_OK;
done:
    vhd_sparse_dispose(&options.allocator, &p);
    if (status != VHD_OK && selected->handle != NULL) s->host.close(s->host.context, selected);
    return status;
}

static vhd_status open_members(const vhd_ro_member *leaf, const vhd_ro_chain_host *host,
    const vhd_allocator *allocator, uint64_t limit, const void *domain,
    vhd_ro_chain **output, vhd_ro_ancestry *ancestors)
{
    vhd_ro_chain *s;
    vhd_dynamic_info current = {0};
    vhd_ro_ancestry usage = {0};
    const vhd_parent_view *base = NULL;
    vhd_status status;
    if (leaf == NULL || leaf->storage == NULL || leaf->identity == NULL || host == NULL ||
        host->open == NULL || host->close == NULL || allocator == NULL ||
        allocator->allocate == NULL || allocator->deallocate == NULL ||
        output == NULL || *output != NULL) return VHD_INVALID_ARGUMENT;
    s = allocator->allocate(allocator->context, sizeof(*s));
    if (s == NULL) return VHD_NO_MEMORY;
    *s = (vhd_ro_chain){0}; s->underlying = *allocator; s->host = *host;
    s->allocator = (vhd_allocator){s, allocate, deallocate};
    s->allocated = sizeof(*s); s->limit = limit; s->members[0] = *leaf; s->count = 1;
    /* Writable callers reached this route after the standalone/fixed writer
     * probes. parent() validates the first type-4 image before any path open. */
    if (ancestors == NULL) {
        status = probe(s, leaf->storage, &current);
        if (status != VHD_OK) goto failed;
        if (current.footer.disk_type != 4) { status = VHD_NOT_SUPPORTED; goto failed; }
    }
    do {
        vhd_ro_member next = {0};
        if (s->count == VHD_RO_MAX_LINKS + 1) { status = VHD_OUT_OF_RANGE; goto failed; }
        status = parent(s, &s->members[s->count - 1], &next, &current);
        if (status != VHD_OK) goto failed;
        s->members[s->count++] = next;
        if (ancestors != NULL) {
            if (current.bat_entries > VHD_IMAGE_MAX_BAT_ENTRIES - usage.bat_entries ||
                current.allocated_extents > VHD_IMAGE_MAX_EXTENTS - usage.allocated_extents) {
                status = VHD_OUT_OF_RANGE;
                goto failed;
            }
            usage.bat_entries += current.bat_entries;
            usage.allocated_extents += current.allocated_extents;
        }
    } while (current.footer.disk_type == 4);
    status = vhd_ro_image_open(&s->base, s->members[s->count - 1].storage, &s->allocator, limit);
    if (status != VHD_OK) goto failed;
    status = s->base.fixed != NULL ? vhd_parent_view_from_fixed(s->base.fixed, &base) :
                                   vhd_parent_view_from_dynamic(s->base.dynamic, &base);
    if (status != VHD_OK) goto failed;
    size_t links = ancestors == NULL ? s->count - 1 : s->count - 2;
    for (size_t i = 0; i < links; ++i) {
        vhd_ro_member *m = &s->members[s->count - 2 - i];
        s->overlays[i] = (vhd_chain_overlay){m->storage, m->identity};
    }
    s->binding = (vhd_chain_binding){base, links ? s->overlays : NULL, links, domain ? domain : s,
        s->members[s->count - 1].identity, 1, VHD_BINDING_STABLE};
    if (ancestors != NULL) {
        usage.binding = &s->binding;
        usage.overlay_bat_entries = usage.bat_entries - current.bat_entries;
        usage.overlay_allocated_extents = usage.allocated_extents - current.allocated_extents;
        *ancestors = usage;
    }
    *output = s;
    return VHD_OK;
failed:
    if (s->limit_hit && status == VHD_NO_MEMORY) status = VHD_OUT_OF_RANGE;
    vhd_ro_chain_close(&s);
    return status;
}

vhd_status vhd_ro_chain_open(const vhd_ro_member *leaf, const vhd_ro_chain_host *host,
    const vhd_allocator *allocator, uint64_t limit, vhd_ro_chain **output, vhd_fixed_info *info)
{
    vhd_ro_chain *s = NULL;
    if (output == NULL || *output != NULL || info == NULL) return VHD_INVALID_ARGUMENT;
    vhd_status status = open_members(leaf, host, allocator, limit, NULL, &s, NULL);
    if (status != VHD_OK) return status;
    {
        vhd_chain_options options = {VHD_RO_MAX_LINKS, VHD_RO_CHAIN_BYTES, limit,
            4194304, VHD_IMAGE_MAX_BAT_ENTRIES, VHD_IMAGE_MAX_EXTENTS, VHD_RO_MAX_LOCATOR_BYTES,
            VHD_IMAGE_MAX_BAT_ENTRIES, VHD_IMAGE_MAX_EXTENTS,
            VHD_RO_MAX_LOCATOR_BYTES * VHD_RO_MAX_LINKS, s->allocator};
        vhd_chain_info chain_info;
        status = vhd_chain_reader_open(s->binding.base, s->overlays, s->binding.parent_links, &s->binding,
                                        &options, &s->reader).status;
        if (status != VHD_OK) goto failed;
        status = vhd_chain_reader_get_info(s->reader, &chain_info);
        if (status != VHD_OK) goto failed;
        *info = chain_info.leaf;
    }
    *output = s;
    return VHD_OK;
failed:
    if (s->limit_hit && status == VHD_NO_MEMORY) status = VHD_OUT_OF_RANGE;
    vhd_ro_chain_close(&s);
    return status;
}
vhd_status vhd_ro_ancestry_open(const vhd_ro_member *leaf, const vhd_ro_chain_host *host,
    const vhd_allocator *allocator, uint64_t limit, const void *domain,
    vhd_ro_chain **output, vhd_ro_ancestry *ancestry)
{
    if (domain == NULL || ancestry == NULL) return VHD_INVALID_ARGUMENT;
    return open_members(leaf, host, allocator, limit, domain, output, ancestry);
}
vhd_io_result vhd_ro_chain_read(vhd_ro_chain *s, uint64_t offset, void *buffer, size_t length)
{
    if (s == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    return vhd_chain_reader_read_at(s->reader, offset, buffer, length);
}
void vhd_ro_chain_close(vhd_ro_chain **owner)
{
    vhd_ro_chain *s;
    vhd_allocator allocator;
    if (owner == NULL || *owner == NULL) return;
    s = *owner; allocator = s->underlying;
    s->binding.state = VHD_BINDING_REVOKED;
    (void)vhd_chain_reader_close(&s->reader);
    vhd_ro_image_close(&s->base);
    for (size_t i = s->count; i > 1; --i) s->host.close(s->host.context, &s->members[i - 1]);
    allocator.deallocate(allocator.context, s);
    *owner = NULL;
}
