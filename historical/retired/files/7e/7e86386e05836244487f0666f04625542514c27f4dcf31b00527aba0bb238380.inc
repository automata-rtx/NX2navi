#include "focused_compute_issue.h"
#include "focused_compute_reader.inc"

static const GfxShader *focused_compute_writer_program(int following) {
    const uint32_t *words = following ? focused_atomic_following_spv : focused_atomic_first_spv;
    const size_t bytes = following ? sizeof focused_atomic_following_spv : sizeof focused_atomic_first_spv;
    char reflection[256];
    snprintf(reflection, sizeof reflection,
        "{\"key\":\"held-atomic-%d\",\"stage\":\"cs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],"
        "\"images\":[{\"binding\":3,\"cbuf_slot\":2,\"handle\":74,\"type\":3,\"format\":\"R32Uint\",\"flags\":4}]}",
        following);
    return gfx_shader_own(words, bytes / sizeof *words, reflection);
}

static uint8_t *focused_compute_writer_ops(uint8_t *end, const prog_t *writer, uint64_t argument) {
    const p_bind_program program = {writer, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_handles destination = {.stage = GFX_STAGE_CS, .first = 1, .n = 1, .h = {IMAGE_RMW_WRITER_SLOT}};
    end = put(end, OP_BIND_IMG, &destination, sizeof destination);
    const p_dispatch_ind indirect = {.ind = argument};
    return put(end, OP_DISPATCH_IND, &indirect, sizeof indirect);
}

static RcRegistryPosition focused_compute_output(FocusedComputeIssue issue) {
    return (RcRegistryPosition){issue.read.scene, issue.read.ordinal + 1};
}

static int focused_compute_issue_check(const FocusedComputeIssue *v, VkImage image, int writer, uint64_t program,
                                       VkImageView view) {
    CHECK(v->program == program && v->image == image && v->view && (!view || v->view == view) &&
          v->format == (writer ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM) &&
          v->layout == VK_IMAGE_LAYOUT_GENERAL && v->opcode == (writer ? OP_DISPATCH_IND : OP_DISPATCH) &&
          v->binding == (writer ? 3 : 1) && v->slot == (writer ? 1 : 5) &&
          NVN_HANDLE_TEX(v->handle) == (writer ? IMAGE_RMW_WRITER_SLOT : IMAGE_RMW_READER_SLOT) &&
          v->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !v->level && v->levels == 1 && !v->layer && v->layers == 1 &&
          rc_registry_position_valid(v->read) && !(v->read.ordinal & 1),
          "issued %s is missing the actual original binding or one-plane view", writer ? "writer" : "reader");
    printf("held-rgba8: issue %u at %llu/%llu program=%llu set=0 binding=%u slot=%u image=%p view=%p VkFormat=%u\n",
           v->opcode, (unsigned long long)v->read.scene, (unsigned long long)v->read.ordinal,
           (unsigned long long)v->program, v->binding, v->slot, (void *)v->image, (void *)v->view, v->format);
    return 0;
}

static int focused_compute_test(const GfxBackend *b, uint8_t *guest, int cancel) {
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x189, .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(vk_fix_zero() && b->pool_init(&physical, &physical) && b->pool_init(&host, &host),
          "private native producer and independent readback storage");
    VkFormatProperties3 caps = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &caps};
    vkGetPhysicalDeviceFormatProperties2(vk_ctx()->phys, VK_FORMAT_R32_UINT, &props);
    CHECK(caps.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT, "R32_UINT image atomics available");

    tex_t texture;
    init_tex(&texture, &physical, 0x10000, NVN_FORMAT_RGBA8);
    texture.serial = nvn_new_serial();
    texture.d.width = IMAGE_RMW_W;
    texture.d.height = IMAGE_RMW_H;
    texture.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    nvn_tex_layout(&texture.d, &texture.L);
    const VkTexImage *selected = vk_texture_get_alias_transfer_write(&texture);
    const VkImage native = selected ? selected->image : VK_NULL_HANDLE;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    CHECK(native && selected->format == VK_FORMAT_R8G8B8A8_UNORM && (selected->usage & usage) == usage &&
          !selected->bound && !selected->mirrored && !selected->skip && selected->samples == 1 &&
          selected->levels == 1 && selected->layers == 1, "independent resident RGBA8 carrier");
    VkTexturePresentSource *hold = vk_texture_present_retain_image(selected, native);
    CHECK(hold, "retain the exact native carrier throughout the writer/reader sequence");
    const view_t word_view = {.set_format = 1, .format = NVN_FORMAT_R32UI, .set_levels = 1, .nlevels = 1};
    vk_texture_register(IMAGE_RMW_WRITER_SLOT, &texture, &word_view);
    vk_texture_register(IMAGE_RMW_READER_SLOT, &texture, NULL);
    const samp_par sampler = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 1};
    vk_sampler_register(IMAGE_RMW_SAMPLER, &sampler);

    uint32_t original[IMAGE_RMW_WORDS], first[IMAGE_RMW_WORDS], later[IMAGE_RMW_WORDS];
    unsigned changed = 0, equal = 0, skipped = 0, outside = 0, superseded = 0;
    for (unsigned y = 0; y < IMAGE_RMW_H; ++y)
        for (unsigned x = 0; x < IMAGE_RMW_W; ++x) {
            const unsigned i = y * IMAGE_RMW_W + x;
            later[i] = first[i] = original[i] = indirect_image_seed(x, y, 0);
            if (x >= 23 || y >= 11) ++outside;
            else if (!((x + 3 * y) & 3)) ++skipped;
            else {
                first[i] |= UINT32_C(0x00800040);
                later[i] = first[i] | UINT32_C(0x00000420);
                changed += first[i] != original[i];
                equal += first[i] == original[i];
                superseded += later[i] != first[i];
            }
        }
    CHECK(changed == 63 && equal == 126 && skipped == 64 && outside == 259 && superseded,
          "oracle distinguishes prior bytes, executed-equal, skipped, outside and superseded words");
    uint8_t *seed = host.mem + 0x10000, *raw_report = host.mem + 0x30000, *cpu_args = host.mem + 0x40000;
    uint8_t *cancel_guard = host.mem + 0x50000, *compute[3] = {
        host.mem + 0x60000, host.mem + 0x62000, host.mem + 0x64000,
    };
    const uint64_t argument = (uintptr_t)physical.mem + 0x40000;
    const VkDispatchIndirectCommand groups = {3, 3, 1};
    memcpy(seed, original, sizeof original);
    memcpy(cpu_args, &groups, sizeof groups);
    b->guest_written((uintptr_t)seed, sizeof original);
    b->guest_written((uintptr_t)cpu_args, sizeof groups);
    for (unsigned i = 0; i < 3; ++i) focused_compute_report_seed(b, compute[i]);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_copy_b2b args = {(uintptr_t)cpu_args, argument, sizeof groups};
    end = put(end, OP_COPY_B2B, &args, sizeof args);
    const p_copy_b2t initialize = {.src = (uintptr_t)seed, .tex = &texture,
                                  .r = {0, 0, 0, IMAGE_RMW_W, IMAGE_RMW_H, 1}};
    end = put(end, OP_COPY_B2T, &initialize, sizeof initialize);
    IndirectImageProbeIssue initial = {0};
    vk_exec_probe_pass_arm(indirect_image_probe_observe, &initial);
    CHECK(xf_submit(b, stream, end) && initial.recorded && rc_registry_position_valid(initial.cut),
          "earlier whole native upload recorded and completed");
    const RcRegistryPosition predecessor = {initial.cut.scene, initial.cut.ordinal + 1};
    IndirectImageProbePlane plane = {0};
    uint64_t meaningful;
    if (indirect_image_probe_plane(&texture, &plane) ||
        indirect_image_probe_projection(&plane, native, predecessor, &meaningful) ||
        indirect_image_probe_texture_read(b, &texture, raw_report, original)) return 1;
    VkMemSpan native_argument;
    VkMemSpanCapture *argument_hold = NULL;
    CHECK(vk_mem_span_native_input(argument, sizeof groups, 0, &native_argument, &argument_hold) == RC_REGISTRY_OK &&
          argument_hold && !(native_argument.offset % 4) && vk_mem_span_capture_current(argument_hold, &native_argument),
          "indirect groups come from the original GPU buffer and are pinned at the aligned location");
    vk_mem_span_capture_release(&argument_hold);

    const GfxShader *shader = focused_compute_reader_program();
    const GfxShader *writers[2] = {focused_compute_writer_program(0), focused_compute_writer_program(1)};
    CHECK(shader && writers[0] && writers[1] && gfx_shader_write_inventory_complete(writers[0]) &&
          gfx_shader_write_inventory_complete(writers[1]) && gfx_shader_guest_writes(writers[0]) == RC_EFFECT_WRITES_IMAGE &&
          gfx_shader_guest_writes(writers[1]) == RC_EFFECT_WRITES_IMAGE, "actual reflected conditional native writers and reader");
    ProbeSampleProgram reader = {0}, writer[2] = {0};
    sparse_buffer_probe_program(&reader, shader);
    sparse_buffer_probe_program(&writer[0], writers[0]);
    sparse_buffer_probe_program(&writer[1], writers[1]);
    focused_compute_issue_arm(native, reader.program.serial, writer[0].program.serial, writer[1].program.serial);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_compute_report_ops(end, &reader.program, compute[0]);
    CHECK(xf_submit(b, stream, end), "ordinary earlier direct sampled compute completed");

    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_compute_writer_ops(end, &writer[0].program, argument);
    if (cancel) {
        memset(cancel_guard, 0xe6, 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)cancel_guard, 2 * IMAGE_RMW_GUARD);
        const p_clear_buf tail = {.addr = (uintptr_t)cancel_guard, .size = 2 * IMAGE_RMW_GUARD, .value = 0x12345678};
        end = put(end, OP_CLEAR_BUF, &tail, sizeof tail);
    } else {
        end = focused_compute_report_ops(end, &reader.program, compute[1]);
        end = focused_compute_writer_ops(end, &writer[1].program, argument);
        end = focused_compute_report_ops(end, &reader.program, compute[2]);
    }
    const uint64_t handed_before = vk_sync_issued();
    IndirectImageProbeIssue issue = {.plane = &plane, .image = native, .cancel = cancel};
    vk_exec_probe_pass_arm(indirect_image_probe_observe, &issue);
    put(end, OP_END, NULL, 0);
    const uint64_t command = (uintptr_t)stream;
    const uint64_t fence = b->submit(&command, 1);
    if (cancel) b->finish();
    else CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "both native writer/read pairs completed");
    CHECK(issue.recorded >= 2 && issue.resident, "exact held native plane still supplies the ordered read");

    RcRegistry *registry = rc_registry_runtime();
    unsigned count;
    const FocusedComputeIssue *receipts = focused_compute_issue_get(&count);
    CHECK(count == (cancel ? 2 : 5), "unexpected number of actual issued writer/reader bindings: %u", count);
    if (focused_compute_issue_check(&receipts[0], native, 0, reader.program.serial, VK_NULL_HANDLE) ||
        focused_compute_issue_check(&receipts[1], native, 1, writer[0].program.serial, VK_NULL_HANDLE)) return 1;
    const RcRegistryPosition first_output = focused_compute_output(receipts[1]);
    CHECK(receipts[0].view != receipts[1].view && rc_registry_position_compare(predecessor, receipts[0].read) < 0 &&
          rc_registry_position_compare(receipts[0].read, receipts[1].read) < 0,
          "old direct read uses the sampled view before either writer");
    if (cancel) {
        CHECK(vk_sync_issued() == handed_before && !rc_registry_position_handed(registry, first_output) &&
              sparse_buffer_probe_guard(cancel_guard, 2 * IMAGE_RMW_GUARD, 0xe6) &&
              !indirect_image_probe_projection(&plane, native, predecessor, &meaningful),
              "known-unhanded output preserved the predecessor and cancellation guard");
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_compute_report_ops(end, &reader.program, compute[1]);
        CHECK(xf_submit(b, stream, end), "direct sampled read after cancellation completed");
        focused_compute_issue_get(&count);
        CHECK(count == 3 && rc_registry_position_compare(first_output, receipts[2].read) < 0,
              "canceled writer's later direct reader recorded once");
        if (focused_compute_issue_check(&receipts[2], native, 0, reader.program.serial, receipts[0].view) ||
            focused_compute_report_check(b, "after cancel", compute[1], original)) return 1;
    } else {
        if (focused_compute_issue_check(&receipts[2], native, 0, reader.program.serial, receipts[0].view) ||
            focused_compute_issue_check(&receipts[3], native, 1, writer[1].program.serial, receipts[1].view) ||
            focused_compute_issue_check(&receipts[4], native, 0, reader.program.serial, receipts[0].view)) return 1;
        const RcRegistryPosition following_output = focused_compute_output(receipts[3]);
        CHECK(rc_registry_position_compare(first_output, receipts[2].read) < 0 &&
              rc_registry_position_compare(receipts[2].read, receipts[3].read) < 0 &&
              rc_registry_position_compare(following_output, receipts[4].read) < 0 &&
              rc_registry_position_handed(registry, first_output) && rc_registry_position_handed(registry, following_output) &&
              vk_texture_alias_probe_receiver_image(&texture) == native, "two actual writers bracket the first original read");
        RcRegistryNativeImageSnapshotFragment fragments[IMAGE_RMW_WORDS];
        uint32_t fragment_count = 0;
        CHECK(rc_registry_native_image_snapshot_handed(registry, plane.demand, plane.count, NULL, 0,
              rc_registry_handed_cutoff(registry), fragments, IMAGE_RMW_WORDS, &fragment_count, NULL) == RC_REGISTRY_BLOCKED,
              "resident sampled authority does not certify raw reassembly");
        if (focused_compute_report_check(b, "first result retained after second writer", compute[1], first) ||
            focused_compute_report_check(b, "superseding result", compute[2], later)) return 1;
    }
    if (focused_compute_report_check(b, "prior result retained", compute[0], original)) return 1;
    printf("held-rgba8: mode=%s passed hold=%llu/%u normalized-map=%llu backing=%llu meaningful=%llu changed=%u "
           "equal=%u skipped=%u outside=%u superseded=%u\n", cancel ? "cancel" : "ordered",
           (unsigned long long)plane.hold.id, (unsigned)plane.hold.index, (unsigned long long)plane.mapping.mapping,
           (unsigned long long)plane.mapping.range.backing, (unsigned long long)meaningful,
           changed, equal, skipped, outside, superseded);
    focused_compute_issue_arm(VK_NULL_HANDLE, 0, 0, 0);
    vk_texture_present_release(hold);
    b->texture_release(&texture);
    b->pool_fini(&host);
    b->pool_fini(&physical);
    return 0;
}
