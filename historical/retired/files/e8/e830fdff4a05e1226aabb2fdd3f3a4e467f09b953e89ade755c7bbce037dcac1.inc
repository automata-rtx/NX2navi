
#include "focused_compute_issue.h"
#include "vk_native_custody.h"
#if FOCUSED_NATIVE_EFFECTS
#include "vk_native_effects.h"
#endif
#include <vulkan/vulkan.h>

enum { IMAGE_RMW_W = 32, IMAGE_RMW_H = 16, IMAGE_RMW_WORDS = IMAGE_RMW_W * IMAGE_RMW_H,
       IMAGE_RMW_BYTES = IMAGE_RMW_WORDS * 4, IMAGE_RMW_GUARD = 32, IMAGE_RMW_WRITER_SLOT = 17,
       IMAGE_RMW_READER_SLOT = 18, IMAGE_RMW_SAMPLER = 3 };
enum {
    CONTENT_FOREIGN_BEFORE = 8, CONTENT_FOREIGN_BETWEEN, CONTENT_FOREIGN_AFTER, CONTENT_DISJOINT,
    CONTENT_PARTIAL_CLEAR, CONTENT_HANDED_CLEAR, CONTENT_CANCEL_CLEAR, CONTENT_FOREIGN_OVERWRITTEN, CONTENT_OPAQUE,
};

static int sparse_buffer_probe_guard(const uint8_t *data, size_t size, uint8_t expected) {
    for (size_t i = 0; i < size; ++i)
        if (data[i] != expected) return 0;
    return 1;
}

#include "focused_compute_reader.inc"

void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);

static const tex_t *focused_retire;
static int focused_discard, focused_recorded;
static const GfxBackend *focused_backend;
static pool_t *focused_virtual, *focused_physical, *focused_alternate;
static tex_t focused_successor;
static int focused_remap;
static uint64_t opaque_alias;
static int opaque_notes;
int focused_compute_opaque_request(uint64_t address) {
    return opaque_alias && address == opaque_alias;
}


#if FOCUSED_NATIVE_EFFECTS
void focused_compute_mark_opaque(uint64_t address) {
    if (!opaque_alias || address != opaque_alias) return;
    RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at)) rt_fatal("opaque-control clear lost actual issued position");
    vk_native_effect_unordered(at);
    ++opaque_notes;
    printf("held-rgba8: opaque-control scene=%llu ordinal=%llu after actual buffer write\n",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal);
}
#endif
void nvnp_nvnMemoryPoolInitialize(Cpu *cpu);
void nvnp_nvnMemoryPoolFinalize(Cpu *cpu);

static int focused_window_initialize(pool_t *window, void *memory) {
    const pool_builder_t setup = {.mem = memory, .size = 0x100000, .flags = 0x2a1};
    Cpu cpu = {.x = {(uintptr_t)window, (uintptr_t)&setup}};
    nvnp_nvnMemoryPoolInitialize(&cpu);
    return cpu.x[0] != 0;
}

static void focused_window_finalize(pool_t *window) {
    Cpu cpu = {.x = {(uintptr_t)window}};
    nvnp_nvnMemoryPoolFinalize(&cpu);
}

void focused_texture_retire(const tex_t *texture, VkImage image);
static VkImage focused_carrier;
#if FOCUSED_NATIVE_CUSTODY
int focused_native_uses(VkImage image);
int focused_native_retire_pending(VkImage image, int track, uint64_t *timeline);
int focused_native_destroyed(void);
int focused_native_snapshot(VkImage image, VkNativeImageFact *fact);

static int focused_map(pool_t *window, const pool_t *backing, const GfxBackend *b) {
    const nvn_mapping_t request = {(const NVNmemoryPool *)(const void *)backing, 0, 0, 0x100000, 0, 0};
    return b->pool_map_virtual(window, 1, &request);
}

static int distinct_placement(const VkNativePlacement *a, const VkNativePlacement *b) {
    if (a->memory != b->memory) return 1;
    if (a->offset < b->offset) return a->size <= b->offset - a->offset;
    return b->size <= a->offset - b->offset;
}

static void focused_replace_placement(const tex_t *texture, VkImage original_image) {
    VkNativeImageFact original, same, next;
    VkNativeMapping unused;
    if (!focused_native_snapshot(original_image, &original) ||
        !focused_map(focused_virtual, focused_physical, focused_backend) ||
        !vk_native_mapping_capture(texture, &unused) ||
        vk_native_mapping_equal(&original.placement.original, &unused))
        rt_fatal("placement ABA: same-affine MapVirtual did not invalidate the previous original texture");
    tex_t copy = *texture;
    copy.serial = nvn_new_serial();
    const VkTexImage *image = vk_texture_get(&copy);
    if (!image || !image->image || image->image == original_image ||
        !focused_native_snapshot(image->image, &same) || !same.generation ||
        focused_native_uses(original_image) != 1)
        rt_fatal("placement ABA: same-affine replacement failed to create a distinct native owner while original was recorded");
    if (!focused_map(focused_virtual, focused_alternate, focused_backend) ||
        !vk_native_mapping_capture(&copy, &unused) ||
        vk_native_mapping_equal(&same.placement.original, &unused))
        rt_fatal("placement ABA: changed-provider MapVirtual did not invalidate the same-affine original texture");
    copy.serial = nvn_new_serial();
    image = vk_texture_get(&copy);
    if (!image || !image->image || image->image == original_image ||
        !focused_native_snapshot(image->image, &next) || !next.generation ||
        focused_native_uses(original_image) != 1)
        rt_fatal("placement ABA: changed-provider replacement failed to create a distinct native owner while original was recorded");
    const VkNativeMapping *a = &original.placement.original, *b = &same.placement.original, *c = &next.placement.original;
    if (!a->interval.mapping || !b->interval.mapping || !c->interval.mapping ||
        a->interval.mapping == b->interval.mapping || a->interval.mapping == c->interval.mapping ||
        b->interval.mapping == c->interval.mapping || a->window != b->window || a->window != c->window ||
        !rc_range_equal(a->interval.range, b->interval.range) || !c->interval.range.backing ||
        c->interval.range.backing == a->interval.range.backing || c->interval.range.offset != a->interval.range.offset ||
        c->interval.range.size != a->interval.range.size || a->interval.address != b->interval.address ||
        a->interval.address != c->interval.address || a->physical_pool != focused_physical ||
        b->physical_pool != focused_physical || c->physical_pool != focused_alternate ||
        original.generation == same.generation || original.generation == next.generation ||
        same.generation == next.generation || !distinct_placement(&original.placement, &same.placement) ||
        !distinct_placement(&original.placement, &next.placement))
        rt_fatal("placement ABA: mapping, canonical backing, or native allocation identity changed incorrectly");
    printf("held-rgba8: map-aba window=%llu mapping=%llu,%llu,%llu backing=%llu,%llu,%llu native_owner=%llu,%llu,%llu retained=1\n",
           (unsigned long long)a->window, (unsigned long long)a->interval.mapping, (unsigned long long)b->interval.mapping,
           (unsigned long long)c->interval.mapping, (unsigned long long)a->interval.range.backing,
           (unsigned long long)b->interval.range.backing, (unsigned long long)c->interval.range.backing,
           (unsigned long long)original.generation, (unsigned long long)same.generation, (unsigned long long)next.generation);
    if (focused_remap == 7) {
        uint8_t *const old_address = focused_virtual->mem;
        const tex_t stale = copy;
        VkNativeMapping current;
        if (focused_window_initialize(focused_virtual, focused_alternate->mem) ||
            focused_virtual->mem != old_address || !vk_native_mapping_capture(&stale, &current) ||
            !vk_native_mapping_equal(&next.placement.original, &current))
            rt_fatal("live pool setup: rejected reinitialize did not preserve original window and mapping");
        if (!focused_window_initialize(focused_virtual, NULL) || focused_virtual->mem == old_address ||
            vk_native_mapping_capture(&stale, &unused) ||
            !focused_map(focused_virtual, focused_alternate, focused_backend))
            rt_fatal("live pool setup: successful reinitialize did not replace virtual window and remap separate backing");
        init_tex(&copy, focused_virtual, texture->off, texture->d.format);
        copy.serial = nvn_new_serial();
        copy.d = texture->d;
        nvn_tex_layout(&copy.d, &copy.L);
        image = vk_texture_get(&copy);
        VkNativeImageFact replaced;
        if (!image || !image->image || image->image == original_image ||
            !focused_native_snapshot(image->image, &replaced) || !replaced.generation ||
            !vk_native_mapping_capture(&copy, &current) ||
            !vk_native_mapping_equal(&current, &replaced.placement.original) ||
            current.window == c->window || current.interval.mapping == c->interval.mapping ||
            !rc_range_equal(current.interval.range, c->interval.range) ||
            replaced.generation == next.generation || replaced.generation == original.generation ||
            focused_native_uses(original_image) != 1 || !distinct_placement(&original.placement, &replaced.placement))
            rt_fatal("live pool setup: replacement did not retain recorded owner while publishing new native instance");
        printf("held-rgba8: live-window old=%llu new=%llu rejected_preserved=1 recorded_retained=1\n",
               (unsigned long long)c->window, (unsigned long long)current.window);
    }
    focused_successor = copy;
}
#endif

// The test controls whether the fully recorded last part is emitted. Production sync cancels its use batch.
int focused_compute_finish_recording(int recorded) {
    if (focused_retire && recorded) {
#if FOCUSED_NATIVE_CUSTODY
        if (focused_native_uses(focused_carrier) != 1)
            rt_fatal("held-rgba8 replay lacks the exact single current batch owner");
#endif
#if FOCUSED_NATIVE_CUSTODY
        if (focused_remap) focused_replace_placement(focused_retire, focused_carrier);
        else
#endif
            focused_texture_retire(focused_retire, focused_carrier);
        focused_retire = NULL;
#if FOCUSED_NATIVE_CUSTODY
        uint64_t due = 0;
        int views = focused_native_retire_pending(focused_carrier, 1, &due);
        vk_mem_collect();
        if (views < 2 || due <= vk_sync_fence_done() ||
            focused_native_retire_pending(focused_carrier, 0, &due) != views || focused_native_destroyed())
            rt_fatal("held-rgba8 retired allocation and views were not held before handoff");
        printf("held-rgba8: retained allocation uses=1 deferred-views=%d before handoff fence=%llu\n",
               views, (unsigned long long)due);
#endif
    }
    if (!focused_discard || !recorded) return recorded;
#if FOCUSED_NATIVE_CUSTODY
    if (focused_native_uses(focused_carrier) != 1)
        rt_fatal("held-rgba8 canceled pair did not acquire one batch hold");
#endif
    focused_recorded = recorded;
    focused_discard = 0;
    return 0;
}

typedef struct {
    prog_t program;
    uint8_t control[0x880], code[0x80];
} FocusedProgram;

static void focused_make_program(FocusedProgram *p, const GfxShader *shader) {
    const uint32_t stage = GFX_STAGE_CS, size = sizeof p->code;
    memcpy(p->control + 0x704, &size, sizeof size);
    memcpy(p->control + 0x714, &stage, sizeof stage);
    p->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1,
        .sd = {{.data = (uintptr_t)p->code, .control = p->control}}};
    vk_exec_probe_shader(p->control, shader);
}

#include "focused_finite_args.inc"

static uint8_t *focused_playable_writer(uint8_t *end, const prog_t *writer, uint64_t argument) {
    const p_bind_program program = {writer, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_handles destination = {.stage = GFX_STAGE_CS, .first = 1, .n = 1, .h = {IMAGE_RMW_WRITER_SLOT}};
    end = put(end, OP_BIND_IMG, &destination, sizeof destination);
    const p_dispatch_ind indirect = {.ind = argument};
    return put(end, OP_DISPATCH_IND, &indirect, sizeof indirect);
}

static int focused_descriptor(const FocusedComputeIssue *issue, VkImage image, unsigned op) {
    const int writer = op == OP_DISPATCH_IND;
    CHECK(issue->image == image && issue->view && issue->opcode == op &&
          issue->format == (writer ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM) &&
          issue->layout == VK_IMAGE_LAYOUT_GENERAL && issue->binding == (writer ? 3 : 1) &&
          issue->slot == (writer ? 1 : 5) && issue->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
          !issue->level && issue->levels == 1 && !issue->layer && issue->layers == 1 &&
          rc_registry_position_valid(issue->read) && !(issue->read.ordinal & 1),
          "actual descriptor missing for op=%u image=%p view=%p VkFormat=%u", op, (void *)issue->image,
          (void *)issue->view, issue->format);
    printf("held-rgba8: op=%u read=%llu/%llu set=0 binding=%u slot=%u image=%p view=%p VkFormat=%u\n",
           op, (unsigned long long)issue->read.scene, (unsigned long long)issue->read.ordinal, issue->binding,
           issue->slot, (void *)issue->image, (void *)issue->view, issue->format);
    return 0;
}

static const char *content_mode(unsigned mode) {
    switch (mode) {
    case CONTENT_FOREIGN_BEFORE: return "foreign-before";
    case CONTENT_FOREIGN_BETWEEN: return "foreign-between";
    case CONTENT_FOREIGN_AFTER: return "foreign-after";
    case CONTENT_DISJOINT: return "disjoint";
    case CONTENT_PARTIAL_CLEAR: return "partial-clear";
    case CONTENT_HANDED_CLEAR: return "handed-clear";
    case CONTENT_CANCEL_CLEAR: return "cancel-clear";
    case CONTENT_FOREIGN_OVERWRITTEN: return "foreign-overwritten";
    case CONTENT_OPAQUE: return "opaque";
    default: return NULL;
    }
}

static uint8_t *focused_clear(uint8_t *end, const tex_t *texture, int partial, uint32_t word) {
    p_clear_tex request = {.tex = texture, .r = {0, 0, 0, partial ? IMAGE_RMW_W - 1 : IMAGE_RMW_W,
                          IMAGE_RMW_H, 1}, .mask = 15};
    for (unsigned c = 0; c < 4; ++c) request.c.f[c] = ((word >> (c * 8)) & 0xff) / 255.0f;
    return put(end, OP_CLEAR_TEX, &request, sizeof request);
}

static uint8_t *focused_alias_write(uint8_t *end, uint64_t address, uint32_t value) {
    const p_clear_buf request = {.addr = address, .size = 4, .value = value};
    return put(end, OP_CLEAR_BUF, &request, sizeof request);
}

static int focused_playable_test(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    const int aliased = (mode >= CONTENT_FOREIGN_BEFORE && mode <= CONTENT_DISJOINT) ||
                        mode == CONTENT_FOREIGN_OVERWRITTEN || mode == CONTENT_OPAQUE;
    const int disjoint_alias = mode == CONTENT_DISJOINT || mode == CONTENT_OPAQUE;
    const int full_clear = mode == 2 || aliased || mode == CONTENT_HANDED_CLEAR || mode == CONTENT_CANCEL_CLEAR;
    const uint32_t clear_word = mode == CONTENT_FOREIGN_OVERWRITTEN ? UINT32_C(0x6a153205) : 0;
    const int mirror = mode == 19;
    const int finite = mirror || mode == FOCUSED_FINITE_WRITE || mode == FOCUSED_FINITE_CANCEL;
    const int abandon = mode == 3 || mode == CONTENT_CANCEL_CLEAR || mode == FOCUSED_FINITE_CANCEL;
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t alternate = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xb00000,
        .game_mem = guest + 0xb00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE,
        .size = 0x100000};
    pool_t alias_window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
        .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x200000), .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    pool_t raw_input = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xc00000,
        .game_mem = guest + 0xc00000, .size = 0x100000};
    CHECK(!mirror || b->pool_init(&raw_input), "separate coherent raw source pool without report GPU writes");
    const int mapped = mode != 6;
    if (!mapped) {
        physical.mem = window.mem;
        physical.flags = 0x189;
    }
    if (mode == 7) window = (pool_t){0};
    CHECK(vk_fix_zero() && b->pool_init(&physical) && b->pool_init(&host) &&
          (!mapped || (b->pool_init(&alternate) &&
                       (mode == 7 ? focused_window_initialize(&window, NULL) : b->pool_init(&window)) &&
                       focused_map(&window, &physical, b))),
          "actual MapVirtual GPU-only texture/indirect pool over a separate physical pool and independent host report pool");
    CHECK(!aliased || (b->pool_init(&alias_window) &&
                        focused_map(&alias_window, disjoint_alias ? &alternate : &physical, b)),
          "actual second virtual window maps the tested canonical backing");
    focused_backend = b;
    focused_virtual = &window;
    focused_physical = &physical;
    focused_alternate = &alternate;
    VkFormatProperties3 caps = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &caps};
    vkGetPhysicalDeviceFormatProperties2(vk_ctx()->phys, VK_FORMAT_R32_UINT, &props);
    CHECK(caps.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT, "real R32_UINT image atomics");

    tex_t texture;
    init_tex(&texture, mapped ? &window : &physical, 0x10200, NVN_FORMAT_RGBA8);
    texture.serial = nvn_new_serial();
    texture.d.width = IMAGE_RMW_W;
    texture.d.height = IMAGE_RMW_H;
    texture.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    nvn_tex_layout(&texture.d, &texture.L);
    const view_t word = {.set_format = 1, .format = NVN_FORMAT_R32UI, .set_levels = 1, .nlevels = 1};
    vk_texture_register(IMAGE_RMW_WRITER_SLOT, &texture, &word);
    vk_texture_register(IMAGE_RMW_READER_SLOT, &texture, NULL);
    const samp_par sampler = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE,
        .lod_max = 1};
    vk_sampler_register(IMAGE_RMW_SAMPLER, &sampler);

    uint32_t seed_pixels[IMAGE_RMW_WORDS], updated[IMAGE_RMW_WORDS];
    unsigned changed = 0, equal = 0, skipped = 0, outside = 0;
    const uint32_t mask = UINT32_C(0x00800040);
    for (unsigned y = 0; y < IMAGE_RMW_H; ++y)
        for (unsigned x = 0; x < IMAGE_RMW_W; ++x) {
            const unsigned i = y * IMAGE_RMW_W + x;
            const uint32_t canary = UINT32_C(0x6a153205) ^ ((x * 13 + y * 7) & 63) ^
                                   (((x * 5 + y * 11) & 63) << 16);
            seed_pixels[i] = (canary & ~mask) | (((x + y) & 1) ? mask : 0);
            const uint32_t expected_predecessor = full_clear ? clear_word : seed_pixels[i];
            updated[i] = expected_predecessor;
            if (x >= 23 || y >= 11) ++outside;
            else if (!((x + 3 * y) & 3)) ++skipped;
            else {
                updated[i] |= mask;
                changed += updated[i] != expected_predecessor;
                equal += updated[i] == expected_predecessor;
            }
        }
    CHECK(changed == (full_clear ? 189 : 63) && equal == (full_clear ? 0 : 126) &&
          skipped == 64 && outside == 259, "conditional pixel distinctions");

    uint8_t *seed = host.mem + 0x10000;
    uint8_t *args_copy = host.mem + 0x40000;
    uint8_t *prior = host.mem + 0x60000, *result = host.mem + 0x62000;
    uint8_t *canceled = host.mem + 0x64000, *guard = host.mem + 0x66000;
    uint8_t *after = host.mem + 0x68000, *raw = host.mem + 0x6a000 + IMAGE_RMW_GUARD;
    const uint32_t raw_canary = UINT32_C(0x7b3c5926);
    uint64_t alias_address = 0;
    if (aliased) {
        tex_t alias_texture;
        init_tex(&alias_texture, &alias_window, texture.off, texture.d.format);
        alias_texture.serial = nvn_new_serial();
        alias_texture.d = texture.d;
        nvn_tex_layout(&alias_texture.d, &alias_texture.L);
        VkNativeMapping original, alias;
        CHECK(vk_native_mapping_capture(&texture, &original) && vk_native_mapping_capture(&alias_texture, &alias) &&
              alias.window != original.window && alias.interval.mapping != original.interval.mapping &&
              ((alias.interval.range.backing == original.interval.range.backing) == !disjoint_alias) &&
              alias.interval.range.offset == original.interval.range.offset && alias.interval.range.size == original.interval.range.size,
              "guest-disjoint virtual aliases have the expected canonical overlap/disjointness");
        alias_address = alias.interval.address;
        if (mode == CONTENT_OPAQUE) {
            CHECK(FOCUSED_NATIVE_EFFECTS, "opaque effect control requires production effect history");
            opaque_alias = alias_address;
        }
        printf("held-rgba8: foreign-range image_window=%llu alias_window=%llu image_mapping=%llu alias_mapping=%llu "
               "image_backing=%llu alias_backing=%llu alias_guest=%#llx backing_offset=%#llx bytes=4\n",
               (unsigned long long)original.window, (unsigned long long)alias.window,
               (unsigned long long)original.interval.mapping, (unsigned long long)alias.interval.mapping,
               (unsigned long long)original.interval.range.backing, (unsigned long long)alias.interval.range.backing,
               (unsigned long long)alias_address, (unsigned long long)alias.interval.range.offset);
        memset(raw - IMAGE_RMW_GUARD, 0x6d, 4 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)raw - IMAGE_RMW_GUARD, 4 + 2 * IMAGE_RMW_GUARD);
        if (mode == CONTENT_FOREIGN_AFTER) focused_compute_report_seed(b, after);
    }
    const uint64_t argument = mirror ? (uintptr_t)raw_input.mem + 0x40000 : (uintptr_t)window.mem + 0x40000;
    const uint64_t other_page = (uintptr_t)raw_input.mem + 0x41010;
    pool_t report_pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x900000,
        .game_mem = guest + 0x900000, .size = 0x100000};
    CHECK(b->pool_init(&report_pool), "independent coherent host report import");
    uint8_t *arg_report[7] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x15000 + IMAGE_RMW_GUARD, report_pool.mem + 0x16000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x17000 + IMAGE_RMW_GUARD, report_pool.mem + 0x18000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x19000 + IMAGE_RMW_GUARD, report_pool.mem + 0x1a000 + IMAGE_RMW_GUARD};
    const uint64_t observed = mirror ? (uintptr_t)window.mem + 0x50000 : argument + 0x100;
    if (mirror) {
        for (unsigned i = 4; i < 7; ++i) {
            const unsigned bytes = i == 6 ? 4 : 12;
            memset(arg_report[i] - IMAGE_RMW_GUARD, 0x54, bytes + 2 * IMAGE_RMW_GUARD);
            b->guest_written((uintptr_t)arg_report[i] - IMAGE_RMW_GUARD, bytes + 2 * IMAGE_RMW_GUARD);
        }
    }
    if (finite) {
        memset(arg_report[2] - IMAGE_RMW_GUARD, 0x54, 12 + 2 * IMAGE_RMW_GUARD);
        memset(arg_report[3] - IMAGE_RMW_GUARD, 0x54, 20 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[2] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[3] - IMAGE_RMW_GUARD, 20 + 2 * IMAGE_RMW_GUARD);
    }
    for (unsigned i = 0; i < 2; ++i) {
        VkMemSpan report;
        CHECK(vk_mem_resolve((uintptr_t)arg_report[i], 12, &report) &&
              vk_mem_cpu_visible_span(&report, (uintptr_t)arg_report[i], 12),
              "actual coherent host report destination");
        memset(arg_report[i] - IMAGE_RMW_GUARD, 0x54, 12 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[i] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD);
    }

    const VkDispatchIndirectCommand groups = {3, 3, 1};
    memcpy(seed, seed_pixels, sizeof seed_pixels);
    memcpy(args_copy, &groups, sizeof groups);
    if (mirror) {
        const uint32_t authored[] = {FOCUSED_ARG_GUARD, 4, 3, 1, FOCUSED_ARG_GUARD};
        const uint32_t old_canary = UINT32_C(0x4eac9167);
        memcpy((void *)(uintptr_t)(argument - 4), authored, sizeof authored);
        memcpy((void *)(uintptr_t)other_page, &old_canary, sizeof old_canary);
        b->guest_written(argument - 4, sizeof authored);
        b->guest_written(other_page, sizeof old_canary);
    }

    b->guest_written((uintptr_t)seed, sizeof seed_pixels);
    b->guest_written((uintptr_t)args_copy, sizeof groups);
    focused_compute_report_seed(b, prior);
    focused_compute_report_seed(b, result);
    focused_compute_report_seed(b, canceled);
    memset(guard, 0xe6, 2 * IMAGE_RMW_GUARD);
    b->guest_written((uintptr_t)guard, 2 * IMAGE_RMW_GUARD);

    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const uint32_t arg_words[] = {mode == FOCUSED_FINITE_WRITE || mirror ? 1 : groups.x, groups.y, groups.z};
    if (finite && !mirror) {
        const p_clear_buf guards_before_arguments = {argument - 4, 20, FOCUSED_ARG_GUARD, 0};
        const p_clear_buf initialize_observer = {observed, 12, UINT32_C(0x6f6f6f6f), 0};
        end = put(end, OP_CLEAR_BUF, &guards_before_arguments, sizeof guards_before_arguments);
        end = put(end, OP_CLEAR_BUF, &initialize_observer, sizeof initialize_observer);
    }
    if (mirror) {
        const p_clear_buf initialize_observer = {observed, 12, 0, 0};
        end = put(end, OP_CLEAR_BUF, &initialize_observer, sizeof initialize_observer);
    }
    for (unsigned field = 0; !mirror && field < 3; ++field) {
        const p_clear_buf init = {argument + 4 * field, 4, arg_words[field], 0};
        end = put(end, OP_CLEAR_BUF, &init, sizeof init);
    }
    const p_copy_b2t initialize = {.src = (uintptr_t)seed, .tex = &texture,
                                  .r = {0, 0, 0, IMAGE_RMW_W, IMAGE_RMW_H, 1}};
    end = put(end, OP_COPY_B2T, &initialize, sizeof initialize);
    CHECK(xf_submit(b, stream, end), "actual full B2T initialization completed");

    const VkTexImage *image = vk_texture_get(&texture);
    if (image) printf("held-rgba8: carrier image=%p format=%u usage=%#x bound=%u mirrored=%u skip=%u levels=%u layers=%u samples=%u\n",
        (void *)image->image, image->format, image->usage, image->bound, image->mirrored,
        image->skip, image->levels, image->layers, image->samples);
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    CHECK(image && image->image && image->format == VK_FORMAT_R8G8B8A8_UNORM &&
          (image->usage & usage) == usage && !image->bound && !image->mirrored && !image->skip &&
          image->levels == 1 && image->layers == 1 && image->samples == 1, "independent native RGBA8 carrier");
    const VkImage carrier = focused_carrier = image->image;
    VkNativeImageFact initial;
    VkNativeMapping mapping;
    CHECK(!mapped || (vk_native_mapping_capture(&texture, &mapping) && focused_native_snapshot(carrier, &initial) &&
          initial.generation && vk_native_mapping_equal(&mapping, &initial.placement.original) &&
          mapping.interval.range.size == texture.L.size && mapping.physical_pool == &physical &&
          mapping.virtual_pool == &window && mapping.virtual_offset == 0x10200 &&
          initial.placement.size && initial.placement.alignment &&
          initial.placement.offset % initial.placement.alignment == 0),
          "native allocated image has the exact normalized MapVirtual placement");
    printf("held-rgba8: initialized independent B2T image=%p bytes=%u\n", (void *)carrier, IMAGE_RMW_BYTES);

    const GfxShader *consumer = focused_compute_reader_program();
    const GfxShader *producer = gfx_shader_own(focused_atomic_first_spv,
        sizeof focused_atomic_first_spv / sizeof *focused_atomic_first_spv,
        "{\"key\":\"held-rgba8-atomic\",\"stage\":\"cs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],"
        "\"images\":[{\"binding\":3,\"cbuf_slot\":2,\"handle\":74,\"type\":3,\"format\":\"R32Uint\",\"flags\":4}]}");
    CHECK(consumer && producer, "native conditional writer and ordinary sampled compute probe modules");
    FocusedProgram reader = {0}, writer = {0}, arg_writer = {0}, arg_reader = {0};
    if (finite && focused_finite_programs(&arg_writer, &arg_reader, abandon)) return 1;
    if (mirror) {
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b initial = {observed, (uintptr_t)arg_report[4], 12};
        end = put(end, OP_COPY_B2B, &initial, sizeof initial);
        CHECK(xf_submit(b, stream, end), "actual uploaded initial raw import and authored mirror consumer");
        const uint32_t before[] = {4 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
        if (focused_finite_report(b, arg_report[4], before, 3, "fresh full raw CPU mirror upload")) return 1;

        const uint32_t new_x = 1;
        memcpy((void *)(uintptr_t)argument, &new_x, sizeof new_x);
        b->guest_written(argument, sizeof new_x);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b partial = {observed, (uintptr_t)arg_report[5], 12};
        const p_copy_b2b sibling = {other_page, (uintptr_t)arg_report[6], 4};
        end = put(end, OP_COPY_B2B, &partial, sizeof partial);
        end = put(end, OP_COPY_B2B, &sibling, sizeof sibling);
        CHECK(xf_submit(b, stream, end), "actual later partial host source upload completed before finite writer");
        const uint32_t updated[] = {1 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
        const uint32_t canary[] = {UINT32_C(0x4eac9167)};
        if (focused_finite_report(b, arg_report[5], updated, 3, "partial CPU source bytes seen by actual GPU") ||
            focused_finite_report(b, arg_report[6], canary, 1, "adjacent page unchanged through mirror reupload")) return 1;
        printf("finite-mirror: raw=%#llx changed_bytes=4 before=4 after=1 untouched_peer=%#llx\n",
               (unsigned long long)argument, (unsigned long long)other_page);
    }

    focused_make_program(&reader, consumer);
    focused_make_program(&writer, producer);
    focused_compute_issue_arm(carrier, reader.program.serial, writer.program.serial, 0);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_compute_report_ops(end, &reader.program, prior);
    CHECK(xf_submit(b, stream, end), "independently submitted seeded native read");

    if (mode == CONTENT_HANDED_CLEAR) {
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_clear(end, &texture, 0, clear_word);
        CHECK(xf_submit(b, stream, end), "completed earlier OP38 clear in a separate handed batch");
        printf("held-rgba8: completed separately handed clear before writer\n");
    }
    end = put(stream, OP_BEGIN, NULL, 0);
    if (mode == CONTENT_FOREIGN_OVERWRITTEN) end = focused_alias_write(end, alias_address, raw_canary);
    if (mode != CONTENT_HANDED_CLEAR && (full_clear || mode == CONTENT_PARTIAL_CLEAR))
        end = focused_clear(end, &texture, mode == CONTENT_PARTIAL_CLEAR, clear_word);
    if (mode == CONTENT_FOREIGN_BEFORE) end = focused_alias_write(end, alias_address, raw_canary);
    if (finite) {
        end = focused_finite_args(end, &arg_writer, argument, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b gpu_observer = {observed, (uintptr_t)arg_report[2], 12};
        const p_copy_b2b guarded_arguments = {argument - 4, (uintptr_t)arg_report[3], 20};
        end = put(end, OP_COPY_B2B, &gpu_observer, sizeof gpu_observer);
        end = put(end, OP_COPY_B2B, &guarded_arguments, sizeof guarded_arguments);
    }
    end = focused_playable_writer(end, &writer.program, argument);
    const p_copy_b2b old_args = {argument, (uintptr_t)arg_report[0], 12};
    const p_clear_buf next_args = {argument, 12, UINT32_C(0x07060504), 0};
    const p_copy_b2b new_args = {argument, (uintptr_t)arg_report[1], 12};
    end = put(end, OP_COPY_B2B, &old_args, sizeof old_args);
    end = put(end, OP_CLEAR_BUF, &next_args, sizeof next_args);
    end = put(end, OP_COPY_B2B, &new_args, sizeof new_args);

    if (mode == CONTENT_FOREIGN_BETWEEN || disjoint_alias)
        end = focused_alias_write(end, alias_address, raw_canary);
    end = focused_compute_report_ops(end, &reader.program, abandon ? canceled : result);
    if (mode == CONTENT_FOREIGN_AFTER) {
        end = focused_alias_write(end, alias_address, raw_canary);
        end = focused_compute_report_ops(end, &reader.program, after);
    }
    if (aliased) {
        const p_copy_b2b witness = {alias_address, (uintptr_t)raw, 4};
        end = put(end, OP_COPY_B2B, &witness, sizeof witness);
    }
    if (abandon) {
        const p_clear_buf tail = {.addr = (uintptr_t)guard, .size = 2 * IMAGE_RMW_GUARD, .value = 0x12345678};
        end = put(end, OP_CLEAR_BUF, &tail, sizeof tail);
        focused_discard = 1;
    }
    if (mode == 4 || mode == 5 || mode == 7) focused_retire = &texture;
    focused_remap = mode == 5 || mode == 7 ? mode : 0;
    CHECK(xf_submit(b, stream, end), "native queue handled the tested last-part disposition");

    CHECK(mode != CONTENT_OPAQUE || opaque_notes == 1, "one actual raw command had a forced opaque scope");
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *cpu = arg_report[i];
        b->guest_read((uintptr_t)cpu, 12);
        for (unsigned word = 0; word < 3; ++word) {
            uint32_t got;
            memcpy(&got, cpu + 4 * word, 4);
            const uint32_t expected = abandon ? UINT32_C(0x54545454) : i ? next_args.value :
                finite && word == 0 ? groups.x : arg_words[word];
            CHECK(got == expected, "actual GPU-to-guest transfer report=%u index=%u got=%#x expected=%#x",
                  i, word, got, expected);
        }
        CHECK(sparse_buffer_probe_guard(cpu - IMAGE_RMW_GUARD, IMAGE_RMW_GUARD, 0x54) &&
              sparse_buffer_probe_guard(cpu + 12, IMAGE_RMW_GUARD, 0x54), "exact report boundary guards");
    }
    printf("device-buffer: native-groups=3,3,1 successor=%#x canceled=%u cpu-report-bytes=24 guards=128 first=%#llx second=%#llx\n",
           next_args.value, abandon, (unsigned long long)(uintptr_t)arg_report[0], (unsigned long long)(uintptr_t)arg_report[1]);
    if (finite) {
        if (abandon) {
            CHECK(sparse_buffer_probe_guard(arg_report[2] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD, 0x54) &&
                  sparse_buffer_probe_guard(arg_report[3] - IMAGE_RMW_GUARD, 20 + 2 * IMAGE_RMW_GUARD, 0x54),
                  "known-unhanded observer and copy never change either report");
            end = put(stream, OP_BEGIN, NULL, 0);
            end = focused_finite_args(end, &arg_reader, argument, observed);
            const p_copy_b2b old_observer = {observed, (uintptr_t)arg_report[2], 12};
            const p_copy_b2b old_arguments = {argument - 4, (uintptr_t)arg_report[3], 20};
            end = put(end, OP_COPY_B2B, &old_observer, sizeof old_observer);
            end = put(end, OP_COPY_B2B, &old_arguments, sizeof old_arguments);
            CHECK(xf_submit(b, stream, end), "fresh handed reader of arguments after canceled writer part");
        }
        const uint32_t observed_words[] = {groups.x ^ FOCUSED_ARG_XOR, groups.y ^ FOCUSED_ARG_XOR, groups.z ^ FOCUSED_ARG_XOR};
        const uint32_t guarded_words[] = {FOCUSED_ARG_GUARD, groups.x, groups.y, groups.z, FOCUSED_ARG_GUARD};
        if (focused_finite_report(b, arg_report[2], observed_words, 3, "actual GPU readonly storage consumer") ||
            focused_finite_report(b, arg_report[3], guarded_words, 5, "bounded raw projection and GPU source guards")) return 1;
        printf("finite-buffer: mode=%s argument=%#llx writer_program=%llu readonly_program=%llu "
               "source=%u,3,1 gpu-observer=3,3,1 projection=5 guard=128\n", abandon ? "cancel" : mirror ? "mirror" : "write",
               (unsigned long long)argument, (unsigned long long)arg_writer.program.serial,
               (unsigned long long)arg_reader.program.serial, arg_words[0]);
    }
    b->pool_fini(&report_pool);
    if (mirror) b->pool_fini(&raw_input);


    unsigned count = 0;
    const FocusedComputeIssue *issued = focused_compute_issue_get(&count);
    CHECK(count == (mode == CONTENT_FOREIGN_AFTER ? 4 : 3) &&
          issued[0].view == issued[2].view && issued[0].view != issued[1].view &&
          rc_registry_position_compare(issued[0].read, issued[1].read) < 0 &&
          rc_registry_position_compare(issued[1].read, issued[2].read) < 0 && issued[1].read.scene == issued[2].read.scene,
          "one earlier read and one ordered two-view pair recorded, receipts=%u", count);
    if (focused_descriptor(&issued[0], carrier, OP_DISPATCH) ||
        focused_descriptor(&issued[1], carrier, OP_DISPATCH_IND) ||
        focused_descriptor(&issued[2], carrier, OP_DISPATCH)) return 1;

    if (mode == CONTENT_FOREIGN_AFTER) {
        CHECK(issued[3].view == issued[2].view && issued[3].read.scene == issued[2].read.scene &&
              rc_registry_position_compare(issued[2].read, issued[3].read) < 0,
              "both samples straddled the later foreign write on the selected image");
        if (focused_descriptor(&issued[3], carrier, OP_DISPATCH) ||
            focused_compute_report_check(b, "reader after later foreign writer", after, updated)) return 1;
    }
    if (aliased) {
        uint32_t word;
        b->guest_read((uintptr_t)raw - IMAGE_RMW_GUARD, 4 + 2 * IMAGE_RMW_GUARD);
        memcpy(&word, raw, sizeof word);
        CHECK(word == raw_canary && sparse_buffer_probe_guard(raw - IMAGE_RMW_GUARD, IMAGE_RMW_GUARD, 0x6d) &&
              sparse_buffer_probe_guard(raw + 4, IMAGE_RMW_GUARD, 0x6d),
              "actual foreign alias write reached its selected physical backing and all 64 guards held");
        printf("held-rgba8: foreign-write value=%#x bytes=4 guard=64 exact\n", word);
    }
    if (abandon) {
#if FOCUSED_NATIVE_CUSTODY
        CHECK(focused_native_uses(carrier) == 0, "known-unhanded disposition released the sole recorded owner");
        printf("held-rgba8: known-unhanded batch released native use count=0\n");
#endif
        b->guest_read((uintptr_t)canceled - IMAGE_RMW_GUARD, IMAGE_RMW_BYTES + 2 * IMAGE_RMW_GUARD);
        b->guest_read((uintptr_t)guard, 2 * IMAGE_RMW_GUARD);
        CHECK(focused_recorded >= 3 && !focused_discard &&
              sparse_buffer_probe_guard(canceled - IMAGE_RMW_GUARD, IMAGE_RMW_BYTES + 2 * IMAGE_RMW_GUARD, 0xd3) &&
              sparse_buffer_probe_guard(guard, 2 * IMAGE_RMW_GUARD, 0xe6),
              "both canceled dispatches and buffer tail were recorded but never handed");
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_compute_report_ops(end, &reader.program, result);
        CHECK(xf_submit(b, stream, end), "ordinary sampled compute after the canceled recording");
        focused_compute_issue_get(&count);
        CHECK(count == 4 && issued[3].view == issued[0].view, "old native view still visible after cancellation");
        if (focused_descriptor(&issued[3], carrier, OP_DISPATCH)) return 1;
    }
    if (focused_compute_report_check(b, "old recorded reader", prior, seed_pixels) ||
        focused_compute_report_check(b, abandon ? "post-cancel reader" : "original ordered reader", result,
                                     abandon ? seed_pixels : updated)) return 1;
    CHECK(!focused_retire, "explicit retirement ran after recording");
#if FOCUSED_NATIVE_CUSTODY
    if (mode == 4 || mode == 5 || mode == 7) {
        b->finish();
        vk_mem_collect();
        CHECK(focused_native_destroyed(), "native allocation and its views destroyed after submitted completion");
        printf("held-rgba8: driver completed and deferred allocation plus exact views were destroyed\n");
    }
#endif
    printf("held-rgba8: mode=%s passed seed-bytes=%u changed=%u equal=%u skipped=%u outside=%u\n",
           mode == 2 ? "clear" : mode == 3 ? "cancel" : mode == 4 ? "retire" : mode == 5 ? "remap" :
           mode == 6 ? "excluded" : mode == 7 ? "live-window" : content_mode(mode) ? content_mode(mode) : "ordered",
           IMAGE_RMW_BYTES, changed, equal, skipped, outside);
    focused_compute_issue_arm(VK_NULL_HANDLE, 0, 0, 0);
    if (mode == 5 || mode == 7) b->texture_release(&focused_successor);
    else if (mode != 4) b->texture_release(&texture);
    if (mapped) {
        if (mode == 7) focused_window_finalize(&window);
        else b->pool_fini(&window);
        b->pool_fini(&alternate);
    }
    if (aliased) b->pool_fini(&alias_window);
    b->pool_fini(&host);
    b->pool_fini(&physical);
    return 0;
}

