#ifndef VK_MIXED_UNIFORM_SNAPSHOT_H
#define VK_MIXED_UNIFORM_SNAPSHOT_H

// The hint is an index plus one, never an arena pointer or a lease. Every lookup checks the current capture.
int vk_usnap_find_lease_hinted(uint64_t addr, uint64_t bytes, uint64_t alignment, VkDescriptorBufferInfo *out,
                              VkUsnapLease *lease, uint32_t *region_hint);

#endif
