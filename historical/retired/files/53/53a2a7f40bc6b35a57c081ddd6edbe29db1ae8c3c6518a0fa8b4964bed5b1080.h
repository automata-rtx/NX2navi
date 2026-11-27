#pragma once

#include <stdlib.h>
#include "resource_core_registry.h"
#include "resource_core_vma.h"

static inline void regular_payload_free(void *bytes, RcBudgetTicket *charge) {
    if (charge->token.ledger && resource_core_budget_retire(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot retire original buffer capture storage");
    free(bytes);
    if (charge->token.ledger && resource_core_budget_destroyed(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot release original buffer capture storage");
}

typedef enum {
    REGULAR_BUFFER_UBO,
    REGULAR_BUFFER_SSBO,
    REGULAR_BUFFER_INDEX
} VkRegularBufferRole;

typedef enum {
    REGULAR_BUFFER_SUBMIT_SNAPSHOT,
    REGULAR_BUFFER_PACKED_CAPTURE,
    REGULAR_BUFFER_RAW_CAPTURE
} VkRegularBufferProvider;

typedef enum {
    REGULAR_STORAGE_ARENA,
    REGULAR_STORAGE_SCRATCH
} VkRegularBufferStorage;

typedef struct {
    RcRegistryPosition position;
    uint64_t address, bytes, mapping, protection, authority, topology;
    uint64_t snapshot, native_owner;
    VkDescriptorBufferInfo descriptor;
    void *storage;
    VkRegularBufferStorage storage_kind;
    VkRegularBufferRole role;
    VkRegularBufferProvider provider;
    VkIndexType index_type;
    uint32_t slot, restart;
} VkRegularBufferRead;

void *vk_regular_snapshot_hold(const VkUsnapLease *lease, VkDescriptorBufferInfo descriptor);
void vk_regular_snapshot_release(void *owner);
int vk_regular_raw_origin(uint64_t address, uint64_t size, const VkMemSpan *span);
int vk_regular_buffer_progress(const RcVmaDependency *dependency, uint64_t original,
                               uint64_t earlier, int (*spare_ready)(void *), void *context);

uint64_t vk_sync_handed_final_fence(void);

void vk_regular_snapshot_retain(void *owner);
void vk_regular_buffer_storage_retain(void *owner, VkRegularBufferStorage kind);
void vk_regular_buffer_storage_release(void *owner, VkRegularBufferStorage kind);
uint64_t vk_regular_buffer_execute_use(void *owner, VkRegularBufferStorage kind, VkBuffer buffer);
int vk_regular_buffer_trace(void);
