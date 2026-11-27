
#include "focused_compute_issue.h"
#include <vulkan/vulkan.h>

enum { IMAGE_RMW_W = 32, IMAGE_RMW_H = 16, IMAGE_RMW_WORDS = IMAGE_RMW_W * IMAGE_RMW_H,
       IMAGE_RMW_BYTES = IMAGE_RMW_WORDS * 4, IMAGE_RMW_GUARD = 32, IMAGE_RMW_WRITER_SLOT = 17,
       IMAGE_RMW_READER_SLOT = 18, IMAGE_RMW_SAMPLER = 3 };

static int sparse_buffer_probe_guard(const uint8_t *data, size_t size, uint8_t expected) {
    for (size_t i = 0; i < size; ++i)
        if (data[i] != expected) return 0;
    return 1;
}

#include "focused_compute_reader.inc"

void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);

static const tex_t *focused_retire;
static int focused_discard, focused_recorded;

void focused_texture_retire(const tex_t *texture, VkImage image);
static VkImage focused_carrier;
#if FOCUSED_NATIVE_CUSTODY
int focused_native_uses(VkImage image);
int focused_native_retire_pending(VkImage image, int track, uint64_t *timeline);
int focused_native_destroyed(void);
#endif

// The test controls whether the fully recorded last part is emitted. Production sync cancels its use batch.
int focused_compute_finish_recording(int recorded) {
    if (focused_retire && recorded) {
#if FOCUSED_NATIVE_CUSTODY
        if (focused_native_uses(focused_carrier) != 1)
            rt_fatal("held-rgba8 replay lacks the exact single current batch owner");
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

static int focused_playable_test(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x189, .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(vk_fix_zero() && b->pool_init(&physical) && b->pool_init(&host),
          "actual GPU-only texture/indirect pool and independent host report pool");
    VkFormatProperties3 caps = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &caps};
    vkGetPhysicalDeviceFormatProperties2(vk_ctx()->phys, VK_FORMAT_R32_UINT, &props);
    CHECK(caps.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT, "real R32_UINT image atomics");

    tex_t texture;
    init_tex(&texture, &physical, 0x10200, NVN_FORMAT_RGBA8);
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
            seed_pixels[i] = updated[i] = (canary & ~mask) | (((x + y) & 1) ? mask : 0);
            if (x >= 23 || y >= 11) ++outside;
            else if (!((x + 3 * y) & 3)) ++skipped;
            else {
                updated[i] |= mask;
                changed += updated[i] != seed_pixels[i];
                equal += updated[i] == seed_pixels[i];
            }
        }
    CHECK(changed == 63 && equal == 126 && skipped == 64 && outside == 259, "conditional pixel distinctions");

    uint8_t *seed = host.mem + 0x10000;
    uint8_t *args_copy = host.mem + 0x40000;
    uint8_t *prior = host.mem + 0x60000, *result = host.mem + 0x62000;
    uint8_t *canceled = host.mem + 0x64000, *guard = host.mem + 0x66000;
    const uint64_t argument = (uintptr_t)physical.mem + 0x40000;
    const VkDispatchIndirectCommand groups = {3, 3, 1};
    memcpy(seed, seed_pixels, sizeof seed_pixels);
    memcpy(args_copy, &groups, sizeof groups);
    b->guest_written((uintptr_t)seed, sizeof seed_pixels);
    b->guest_written((uintptr_t)args_copy, sizeof groups);
    focused_compute_report_seed(b, prior);
    focused_compute_report_seed(b, result);
    focused_compute_report_seed(b, canceled);
    memset(guard, 0xe6, 2 * IMAGE_RMW_GUARD);
    b->guest_written((uintptr_t)guard, 2 * IMAGE_RMW_GUARD);

    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_copy_b2b args = {(uintptr_t)args_copy, argument, sizeof groups};
    end = put(end, OP_COPY_B2B, &args, sizeof args);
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
    printf("held-rgba8: initialized independent B2T image=%p bytes=%u\n", (void *)carrier, IMAGE_RMW_BYTES);

    const GfxShader *consumer = focused_compute_reader_program();
    const GfxShader *producer = gfx_shader_own(focused_atomic_first_spv,
        sizeof focused_atomic_first_spv / sizeof *focused_atomic_first_spv,
        "{\"key\":\"held-rgba8-atomic\",\"stage\":\"cs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],"
        "\"images\":[{\"binding\":3,\"cbuf_slot\":2,\"handle\":74,\"type\":3,\"format\":\"R32Uint\",\"flags\":4}]}");
    CHECK(consumer && producer, "native conditional writer and ordinary sampled compute probe modules");
    FocusedProgram reader = {0}, writer = {0};
    focused_make_program(&reader, consumer);
    focused_make_program(&writer, producer);
    focused_compute_issue_arm(carrier, reader.program.serial, writer.program.serial, 0);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_compute_report_ops(end, &reader.program, prior);
    CHECK(xf_submit(b, stream, end), "independently submitted seeded native read");

    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_playable_writer(end, &writer.program, argument);
    end = focused_compute_report_ops(end, &reader.program, mode == 3 ? canceled : result);
    if (mode == 3) {
        const p_clear_buf tail = {.addr = (uintptr_t)guard, .size = 2 * IMAGE_RMW_GUARD, .value = 0x12345678};
        end = put(end, OP_CLEAR_BUF, &tail, sizeof tail);
        focused_discard = 1;
    }
    if (mode == 4) focused_retire = &texture;
    CHECK(xf_submit(b, stream, end), "native queue handled the tested last-part disposition");

    unsigned count = 0;
    const FocusedComputeIssue *issued = focused_compute_issue_get(&count);
    CHECK(count == 3 && issued[0].view == issued[2].view && issued[0].view != issued[1].view &&
          rc_registry_position_compare(issued[0].read, issued[1].read) < 0 &&
          rc_registry_position_compare(issued[1].read, issued[2].read) < 0 && issued[1].read.scene == issued[2].read.scene,
          "one earlier read and one ordered two-view pair recorded, receipts=%u", count);
    if (focused_descriptor(&issued[0], carrier, OP_DISPATCH) ||
        focused_descriptor(&issued[1], carrier, OP_DISPATCH_IND) ||
        focused_descriptor(&issued[2], carrier, OP_DISPATCH)) return 1;

    if (mode == 3) {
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
        focused_compute_report_check(b, mode == 3 ? "post-cancel reader" : "original ordered reader", result,
                                     mode == 3 ? seed_pixels : updated)) return 1;
    CHECK(!focused_retire, "explicit retirement ran after recording");
#if FOCUSED_NATIVE_CUSTODY
    if (mode == 4) {
        b->finish();
        vk_mem_collect();
        CHECK(focused_native_destroyed(), "native allocation and its views destroyed after submitted completion");
        printf("held-rgba8: driver completed and deferred allocation plus exact views were destroyed\n");
    }
#endif
    printf("held-rgba8: mode=%s passed seed-bytes=%u changed=%u equal=%u skipped=%u outside=%u\n",
           mode == 3 ? "cancel" : mode == 4 ? "retire" : "ordered", IMAGE_RMW_BYTES, changed, equal, skipped, outside);
    focused_compute_issue_arm(VK_NULL_HANDLE, 0, 0, 0);
    if (mode != 4) b->texture_release(&texture);
    b->pool_fini(&host);
    b->pool_fini(&physical);
    return 0;
}

