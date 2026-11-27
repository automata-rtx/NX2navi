#pragma once
#include "nvn_tex.h"
#include "texture_source.h"
#include <stdlib.h>

typedef struct {
    TextureSourceSpan source;
    uint32_t level, layer;
    unsigned tile_h, tile_d;
} TextureSegment;

typedef struct {
    uint32_t levels, layers;
    size_t count;
    uint64_t size;
    TextureSegment segments[];
} TextureSegmentLayout;

typedef struct {
    uint32_t first_level, level_count, first_layer, layer_count;
} TextureSegmentView;

static TextureSegmentLayout *texture_segment_layout(const nvn_texdesc *d, const nvn_texlayout *layout) {
    if (d->target != NVN_TEXTURE_TARGET_2D_ARRAY || nvn_tex_is_linear(d) || d->samples > 1 || d->depth < 2 ||
        !d->width || !d->height || layout->layers != d->depth || !d->levels || d->levels > 32 || !layout->layer_size ||
        layout->layer_size > UINT64_MAX / layout->layers || layout->size != layout->layer_size * layout->layers)
        return NULL;
    const size_t available = (SIZE_MAX - sizeof(TextureSegmentLayout)) / sizeof(TextureSegment);
    if (d->levels > available / d->depth) return NULL;
    size_t count = (size_t)d->levels * d->depth;
    TextureSegmentLayout *result = malloc(sizeof *result + count * sizeof *result->segments);
    if (!result) return NULL;
    *result = (TextureSegmentLayout){.levels = d->levels, .layers = d->depth, .count = count, .size = layout->size};
    unsigned tile_h, tile_d;
    uint64_t first = nvn_tex_level_geometry(d, layout, 0, &tile_h, &tile_d);
    for (uint32_t level = 0; level < d->levels; ++level) {
        unsigned next_h = 0, next_d = 0;
        uint64_t end = level + 1 < d->levels ?
            nvn_tex_level_geometry(d, layout, level + 1, &next_h, &next_d) : layout->layer_size;
        if (first >= end || end > layout->layer_size || tile_h > 5 || tile_d > 5) {
            free(result);
            return NULL;
        }
        for (uint32_t layer = 0; layer < d->depth; ++layer) {
            TextureSegment *segment = &result->segments[(size_t)layer * d->levels + level];
            *segment = (TextureSegment){.source = {(uint64_t)layer * layout->layer_size + first, end - first},
                                        .level = level, .layer = layer, .tile_h = tile_h, .tile_d = tile_d};
        }
        first = end;
        tile_h = next_h;
        tile_d = next_d;
    }
    return result;
}

// The Vulkan view and the demanded spans use the same mip/layer bounds, including a single 2D layer slice.
// A zero authored count names the remaining planes. Both axes are clipped to the original image geometry.
static int texture_segment_view(const TextureSegmentLayout *layout, uint32_t level, uint32_t levels,
                               uint32_t layer, uint32_t layers, int one_layer, TextureSegmentView *view) {
    if (level >= layout->levels || layer >= layout->layers) return 0;
    uint32_t level_range = layout->levels - level, layer_range = layout->layers - layer;
    if (levels && levels < level_range) level_range = levels;
    if (one_layer) layer_range = 1;
    else if (layers && layers < layer_range) layer_range = layers;
    *view = (TextureSegmentView){level, level_range, layer, layer_range};
    return 1;
}

static size_t texture_segment_first_overlap(const TextureSegmentLayout *layout, uint64_t offset) {
    size_t lo = 0, hi = layout->count;
    while (lo < hi) {
        size_t middle = lo + (hi - lo) / 2;
        TextureSourceSpan span = layout->segments[middle].source;
        if (span.offset + span.size <= offset) lo = middle + 1;
        else hi = middle;
    }
    return lo;
}
