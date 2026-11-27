static unsigned snapshot_hits;
static int vk_mem_reuse_clean_texture_snapshot(uint64_t address, uint64_t size, uint32_t epoch,
                                               const TextureSourceStamp *clean, TextureSourceStamp *out) {
    assert(epoch == submit_epoch && address == 100 && size == 16);
    if (change_during_observation || clean->generation != guest_generation) return 0;
    *out = *clean;
    ++snapshot_hits;
    return 1;
}

#include "retained-sample-functions.h"

static int read_after_effects(Tex *entry, RcRegistry *r, VkCpuSampleRead *read) {
    return vk_exec_effects_read_allowed(read->address, read->size) && cpu_sample_read_retained(entry, r, read);
}
