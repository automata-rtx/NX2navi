#ifndef VK_MIXED_UNIFORM_SNAPSHOT_H
#define VK_MIXED_UNIFORM_SNAPSHOT_H

// The hint is an index plus one, never an arena pointer or a lease. Every lookup checks the current capture.
int vk_usnap_find_lease_hinted(uint64_t addr, uint64_t bytes, uint64_t alignment, VkDescriptorBufferInfo *out,
                              VkUsnapLease *lease, uint32_t *region_hint);

enum { VK_MIXED_UNIFORM_SLOTS = 36, VK_MIXED_UNIFORM_RETAINED = 2 };
typedef struct {
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
} VkMixedUniformMember;
typedef struct {
    uint64_t capture, publication, members;
    VkMixedUniformMember slot[VK_MIXED_UNIFORM_SLOTS];
} VkMixedUniformGroup;

// Only submit-snapshot positives can populate this group. Ordered authority and arena adoption remain at issue.
int vk_usnap_find_lease_grouped(uint64_t addr, uint64_t bytes, uint64_t alignment, VkDescriptorBufferInfo *out,
    VkUsnapLease *lease, uint32_t *region_hint, VkMixedUniformGroup *group, unsigned member);

// The caller must pass the unmodified result of this operation's successful UBO lookup.
// A saved prepared descriptor still has to use the full lease validator.
int vk_usnap_selected_lease_current(const VkUsnapLease *lease);

#endif
