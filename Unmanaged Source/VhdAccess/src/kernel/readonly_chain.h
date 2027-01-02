#ifndef VHD_KERNEL_READONLY_CHAIN_H
#define VHD_KERNEL_READONLY_CHAIN_H
#include "readonly_image.h"
#include "vhd/chain.h"

#define VHD_RO_MAX_LINKS 8u
#define VHD_RO_MAX_PATH 1024u
#define VHD_RO_MAX_LOCATOR_BYTES (VHD_RO_MAX_PATH * 4u)
#define VHD_RO_CHAIN_BYTES VHD_IMAGE_CHAIN_BYTES

/* Private, Windows-free resolver/engine bridge. Host opens run synchronously
 * in the original caller context. A successful open transfers one owned handle;
 * storage and interned object identity remain stable until close. Only genuine
 * name/path-not-found returns VHD_END_OF_FILE. Every other failure is terminal.
 * An owned member's handle also identifies its held path to the file. A
 * borrowed leaf uses the host's original leaf/source path. */
typedef struct vhd_ro_member {
    const vhd_storage *storage;
    const void *identity;
    void *handle;
} vhd_ro_member;
typedef struct vhd_ro_chain_host {
    void *context;
    vhd_status (*open)(void *, const vhd_ro_member *referrer, int absolute,
        const uint16_t *, size_t, vhd_ro_member *);
    void (*close)(void *, vhd_ro_member *);
    /* A type-4 hard-link alias must have the same directory context before
     * either path may be used to discover the next parent. */
    int (*same_anchor)(const vhd_ro_member *, const vhd_ro_member *);
    /* Pure classification. A NULL path asks about the referrer itself. */
    int (*is_remote)(void *, const vhd_ro_member *, int absolute, const uint16_t *, size_t chars);
} vhd_ro_chain_host;
typedef struct vhd_ro_chain vhd_ro_chain;

/* Pure syntax gates; neither establishes containment or backing identity. */
int vhd_ro_component_valid(const uint16_t *, size_t);

vhd_status vhd_ro_chain_open(const vhd_ro_member *leaf,
    const vhd_ro_chain_host *, const vhd_allocator *, uint64_t max_virtual_size,
    vhd_ro_chain **output, vhd_fixed_info *info);
typedef struct vhd_ro_ancestry {
    const vhd_chain_binding *binding;
    uint32_t bat_entries, allocated_extents; /* Includes the base once. */
    uint32_t overlay_bat_entries, overlay_allocated_extents;
} vhd_ro_ancestry;

/* Discover the same protected chain, with the target excluded from the binding.
 * The returned base view and overlay descriptors belong to output and must
 * outlive its writer. The common writer builds the sole ancestor CH reader. */
vhd_status vhd_ro_ancestry_open(const vhd_ro_member *leaf,
    const vhd_ro_chain_host *, const vhd_allocator *, uint64_t max_virtual_size,
    const void *identity_domain, vhd_ro_chain **output,
    vhd_ro_ancestry *ancestry);
vhd_io_result vhd_ro_chain_read(vhd_ro_chain *, uint64_t, void *, size_t);
void vhd_ro_chain_close(vhd_ro_chain **);
#endif
