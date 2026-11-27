#pragma once

typedef struct {
    VkImage image;
    const VkTextureTableViewHold *hold;
} TextureTableDirectViews;

static inline TextureTableDirectViews texture_table_direct_views(uint32_t id, uint32_t kinds,
        const VkImage *images, VkTextureTableViewHold *const *holds) {
    TextureTableDirectViews selected = {0};
    for (; kinds; kinds &= kinds - 1) {
        const uint32_t kind = (uint32_t)__builtin_ctz(kinds);
        const uint32_t entry = kind * VK_POOL_TEX + id;
        const VkImage image = images[entry];
        const VkTextureTableViewHold *hold = holds[entry];
        if (!image) continue;
        if (!hold || (selected.image && (selected.image != image || selected.hold != hold)))
            return (TextureTableDirectViews){0};
        selected = (TextureTableDirectViews){image, hold};
    }
    return selected;
}
