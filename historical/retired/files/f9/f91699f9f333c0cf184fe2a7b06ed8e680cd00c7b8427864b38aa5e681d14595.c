#include <assert.h>
#include <stdio.h>
#include "cfg.h"
#include "resource_core_budget.h"
#include "resource_core_registry.h"
#include "../texture_segment_layout.h"
typedef struct TextureLayerSource TextureLayerSource;
void rt_fatal(const char *format, ...) __attribute__((noreturn));
#include "vk_texture_layer_source.h"

static uint64_t content_drop_providers(uint64_t wanted) { (void)wanted; return 0; }

const char *cfg_get(const char *name) {
    (void)name;
    return NULL;
}

static RcRegistryObservation provenance(RcRegistry *registry, RcRegistrySource source, uint64_t ordinal) {
    RcRegistryReadObservation observed;
    assert(rc_registry_observe_at(registry, source.handle, 1, (RcRegistryPosition){1, ordinal}, &observed) == RC_REGISTRY_OK);
    return (RcRegistryObservation){.handle = observed.handle, .range = observed.range, .guard = observed.guard,
                                  .content_revision = observed.content_revision};
}

static void check_authority(const TextureSourceSpan *spans, uint32_t count, uint64_t size) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){.records = 256, .writers = 16, .scopes = 4});
    assert(registry);
    RcRegistrySource whole = {0}, stripe[TEXTURE_SOURCE_MAX_SPANS] = {{0}};
    RcRegistryObservation prior[TEXTURE_SOURCE_MAX_SPANS];
    const uint64_t base = 65536;
    assert(rc_registry_source_acquire(registry, 1, (RcSourceRange){1, base, size}, &whole) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 1}) == RC_REGISTRY_OK);
    RcRegistryObservation whole_prior = provenance(registry, whole, 1);
    for (uint32_t i = 0; i < count; i++) {
        RcSourceRange range = {1, base + spans[i].offset, spans[i].size};
        assert(rc_registry_source_acquire(registry, 1, range, &stripe[i]) == RC_REGISTRY_OK);
        prior[i] = provenance(registry, stripe[i], 1);
    }
    const RcSourceRange cpu = {1, base + spans[45].offset + 100, 64};
    assert(rc_registry_cpu_changed(registry, cpu) == RC_REGISTRY_OK);
    assert(!rc_registry_content_current(registry, &whole_prior));
    for (uint32_t i = 0; i < count; i++) assert(rc_registry_content_current(registry, &prior[i]) == (i != 45));
    const RcSourceRange gpu = {1, base + spans[89].offset + 100, 64};
    RcRegistryWrite write;
    assert(rc_registry_write_begin_at(registry, gpu, RC_REGISTRY_BUFFER, (RcRegistryPosition){1, 2}, &write) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 3}) == RC_REGISTRY_OK);
    RcRegistryReadObservation blocked;
    assert(rc_registry_observe_at(registry, whole.handle, 1, (RcRegistryPosition){1, 3}, &blocked) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_handoff_through(registry, (RcRegistryPosition){1, 2}) == RC_REGISTRY_OK);
    assert(rc_registry_write_submit(registry, write, 1) == RC_REGISTRY_OK);
    assert(rc_registry_write_complete(registry, write, 1) == RC_REGISTRY_OK);
    provenance(registry, whole, 3);
    for (uint32_t i = 0; i < count; i++)
        assert(rc_registry_content_current(registry, &prior[i]) == (i != 45 && i != 89));
    for (uint32_t i = 0; i < count; i++) assert(rc_registry_source_release(registry, &stripe[i]) == RC_REGISTRY_OK);
    assert(rc_registry_source_release(registry, &whole) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
}

static void check(unsigned format, uint32_t layers) {
    tex_t source = {.d = {
        .target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = format,
        .width = 1365, .height = 1365, .depth = layers, .levels = 11, .pkg_block_h = 1,
    }};
    nvn_tex_layout(&source.d, &source.L);
    TextureLayerPlan plan;
    assert(texture_layer_plan(&source, &plan));
    assert(plan.count <= TEXTURE_SOURCE_MAX_SPANS);
    assert(plan.layer_size == 657920);
    TextureSegmentLayout *planes = texture_segment_layout(&source.d, &source.L);
    assert(planes && planes->count == layers * 11);
    TextureSourceSpan spans[TEXTURE_SOURCE_MAX_SPANS];
    uint64_t end = 0;
    for (uint32_t i = 0; i < plan.count; i++) {
        TextureSourceSpan span = spans[i] = texture_layer_span(&plan, i);
        assert(span.offset == end);
        end = span.offset + span.size;
        size_t begin_plane = (size_t)i * plan.layers_per_stripe * source.d.levels;
        assert(texture_segment_first_overlap(planes, span.offset) == begin_plane);
        assert(planes->segments[begin_plane].source.offset == span.offset);
        size_t end_plane = texture_segment_first_overlap(planes, end - 1);
        assert(planes->segments[end_plane].source.offset + planes->segments[end_plane].source.size == end);
    }
    assert(end == source.L.size);
    if (layers == 90) {
        assert(plan.count == 90 && plan.layers_per_stripe == 1 && end == 59212800);
        TextureSourceObservation observation = {0};
        size_t middle = (size_t)45 * source.d.levels + 5;
        TextureSourceSpan mip = planes->segments[middle].source;
        uint64_t middle_page = mip.offset & ~UINT64_C(4095);
        texture_source_mark_range(&observation, spans, plan.count, middle_page, middle_page + 4096);
        for (uint32_t i = 0; i < plan.count; i++) assert(texture_source_span_dirty(&observation, i) == (i == 45));
        texture_source_mark_range(&observation, spans, plan.count, 0, 4096);
        texture_source_mark_range(&observation, spans, plan.count, end - 16, end);
        for (uint32_t i = 0; i < plan.count; i++)
            assert(texture_source_span_dirty(&observation, i) == (i == 0 || i == 45 || i == 89));
        // A page touching the final mip's padding and the next layer must conservatively invalidate both.
        observation = (TextureSourceObservation){0};
        uint64_t boundary = spans[45].offset & ~UINT64_C(4095);
        assert(boundary != spans[45].offset);
        texture_source_mark_range(&observation, spans, plan.count, boundary, boundary + 4096);
        for (uint32_t i = 0; i < plan.count; i++)
            assert(texture_source_span_dirty(&observation, i) == (i == 44 || i == 45));
        check_authority(spans, plan.count, plan.size);
    }
    printf("NVN%u layers=%u mips=11 bytes=%llu stripes=%u original planes=%zu\n",
           format, layers, (unsigned long long)end, plan.count, planes->count);
    free(planes);
}

int main(void) {
    check(NVN_FORMAT_RGBA_ASTC_8x8, 90);
    check(NVN_FORMAT_RGBA_ASTC_8x8_SRGB, 90);
    check(NVN_FORMAT_RGBA_ASTC_8x8, 513);
    return 0;
}
