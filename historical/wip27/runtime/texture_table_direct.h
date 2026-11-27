#pragma once

typedef struct {
    VkImage image;
    const VkTextureTableViewHold *hold;
} TextureTableDirectViews;

static inline int texture_table_direct_view_append(TextureTableDirectViews *selected, VkImage image,
        const VkTextureTableViewHold *hold) {
    if (!image) return 1;
    if (!hold || (selected->image && (selected->image != image || selected->hold != hold))) return 0;
    *selected = (TextureTableDirectViews){image, hold};
    return 1;
}

static inline TextureTableDirectViews texture_table_direct_views(uint32_t id, uint32_t kinds,
        const VkImage *images, VkTextureTableViewHold *const *holds) {
    TextureTableDirectViews selected = {0};
    for (; kinds; kinds &= kinds - 1) {
        const uint32_t kind = (uint32_t)__builtin_ctz(kinds);
        const uint32_t entry = kind * VK_POOL_TEX + id;
        if (!texture_table_direct_view_append(&selected, images[entry], holds[entry])) return (TextureTableDirectViews){0};
    }
    return selected;
}
