#include <assert.h>
#include <stdio.h>
#include "cfg.h"
#include "texture_segment_layout.h"

const char *cfg_get(const char *name) {
    (void)name;
    return NULL;
}

static void check_layout(unsigned format) {
    nvn_texdesc desc = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = format,
                       .width = 1365, .height = 1365, .depth = 90, .levels = 11};
    nvn_texlayout native;
    nvn_tex_layout(&desc, &native);
    TextureSegmentLayout *layout = texture_segment_layout(&desc, &native);
    fprintf(stderr, "authored format=%u bytes=%llu layer=%llu planes=%zu\n", format, (unsigned long long)native.size,
            (unsigned long long)native.layer_size, layout ? layout->count : 0);
    assert(layout && layout->count == 990 && layout->size == UINT64_C(59212800));
    uint64_t end = 0;
    for (size_t i = 0; i < layout->count; ++i) {
        const TextureSegment *plane = &layout->segments[i];
        unsigned tile_h, tile_d;
        uint64_t expected = nvn_tex_level_geometry(&desc, &native, plane->level, &tile_h, &tile_d) +
                            native.layer_size * plane->layer;
        assert(plane->level == i % desc.levels && plane->layer == i / desc.levels);
        assert(plane->source.offset == expected && plane->source.offset >= end && plane->source.size);
        assert(plane->tile_h == tile_h && plane->tile_d == tile_d);
        end = plane->source.offset + plane->source.size;
        assert(texture_segment_first_overlap(layout, expected) == i);
        assert(texture_segment_first_overlap(layout, end - 1) == i);
    }
    assert(end == layout->size && texture_segment_first_overlap(layout, end) == layout->count);
    TextureSegmentView view;
    assert(texture_segment_view(layout, 0, 0, 0, 0, 0, &view));
    assert(view.level_count == 11 && view.layer_count == 90);
    assert(texture_segment_view(layout, 5, 8, 46, 0, 1, &view));
    assert(view.first_level == 5 && view.level_count == 6 && view.first_layer == 46 && view.layer_count == 1);
    assert(texture_segment_view(layout, 10, 1, 89, 4, 0, &view));
    assert(view.level_count == 1 && view.layer_count == 1);
    assert(!texture_segment_view(layout, 11, 1, 0, 0, 0, &view));
    assert(!texture_segment_view(layout, 0, 0, 90, 1, 0, &view));
    printf("segmented ASTC layout format=%u bytes=%llu planes=%zu and bounded views matched\n",
           format, (unsigned long long)end, layout->count);
    free(layout);
}

int main(void) {
    check_layout(NVN_FORMAT_RGBA_ASTC_8x8);
    check_layout(NVN_FORMAT_RGBA_ASTC_8x8_SRGB);
}
