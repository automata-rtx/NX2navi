#define NVN_STAGE_CS 5
// Real placed D32 draw, one bounded GPA store, and the ordinary transfer selector.

#include "joint_writer_spv.h"

static const GfxShader *focused_joint_shader(void) {
    return gfx_shader_own(focused_joint_writer_spv, sizeof focused_joint_writer_spv / sizeof(uint32_t),
        "{\"key\":\"focused-joint-physical-writers\",\"stage\":\"cs\",\"cbufs\":[],\"textures\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":1,\"slot\":0,\"cb_slot\":64,\"cb_offset\":0,\"flags\":1,\"ptr\":-1},"
        "{\"binding\":2,\"slot\":1,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1,\"ptr\":-1},"
        "{\"binding\":3,\"slot\":2,\"cb_slot\":0,\"cb_offset\":200,\"flags\":1,\"ptr\":-1}]}");
}

static uintptr_t gp_blocked_source;
static unsigned gp_blocked_probe;

int focused_gpa_placed_before_copy(const tex_t *source, int admitted) {
    if (!gp_blocked_source || (uintptr_t)source->mem != gp_blocked_source) return 0;
    ++gp_blocked_probe;
    if (admitted) rt_fatal("focused GPA: aliased optimal-layout read was incorrectly admitted");
    // The decision is real. Never ask the driver to consume the now-invalid optimal layout.
    return 1;
}

static int focused_gpa_placed_test(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    enum { PAGE_SIZE = 65536 };
    const int overlaps = mode == 2 || mode == 3, canceled = mode == 3, unknown = mode == 4;
    pool_t device = {.magic=NVN_POOL_MAGIC, .flags=0x18c, .mem=guest+0xa00000,
                     .game_mem=guest+0xa00000, .size=0x100000};
    pool_t window = {.magic=NVN_POOL_MAGIC, .flags=0x2a1,
                     .mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+0x200000), .size=0x100000};
    pool_t compat = {.magic=NVN_POOL_MAGIC, .flags=0x221,
                     .mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+PAGE_SIZE), .size=PAGE_SIZE};
    pool_t host = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0x800000,
                   .game_mem=guest+0x800000, .size=0x100000};
    CHECK(b->pool_init(&device) && b->pool_init(&window) && b->pool_init(&compat) &&
          b->pool_init(&host) && c0_map(b, &window, &device),
          "placed texture window and a compatibility VA expose a real device buffer");

    uint8_t *external = host.mem + 0x2000;
    memset(external, 0xa5, 64);
    b->guest_written((uintptr_t)external, 64);
    FpProgram depth = {0};
    if (fp_program(&depth)) return 1;
    tex_t input, output;
    xi_init_texture(&input, &window, 0x10000, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&output, &window, 0x40000, NVN_FORMAT_DEPTH32F);
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = ft_clear(end, &input, 0.25f);
    end = ft_clear(end, &output, 0.125f);
    end = fp_draw(end, &depth, &input, 1);
    const uint64_t seed = xi_submit(b, stream, end);
    CHECK(seed, "actual bound D32 seed and scissored draw completed");

    VkImage input_image, output_image;
    VkNativeImageFact input_fact, output_fact;
    if (fp_snapshot(&input, 1, &input_image, &input_fact) || fp_snapshot(&output, 1, &output_image, &output_fact))
        return 1;
    const VkNativePlacement *actual = &input_fact.placement;
    CHECK(actual->memory == output_fact.placement.memory && !vk_native_placed_overlap(input_image, output_image),
          "input and output actual native placements are disjoint");
    CHECK(actual->offset >= actual->original.pool_offset && actual->size >= 4, "actual native extent");
    const uint64_t relative = actual->offset - actual->original.pool_offset;
    CHECK(!(relative & (PAGE_SIZE - 1)), "source has page-exact native physical offset");
    const uint64_t page = 0x80000;
    const uint64_t native_write = actual->original.pool_offset + page + 32;
    const uint64_t granularity = vk_ctx()->props.limits.bufferImageGranularity;
    CHECK(granularity && !(granularity & (granularity - 1)), "known VkBuffer-image granularity");
    const uint64_t padded_lo = actual->offset & ~(granularity - 1);
    const uint64_t padded_end = ((actual->offset + actual->size - 1) | (granularity - 1)) + 1;
    CHECK(native_write >= padded_end, "the actual GPA constituent is physically disjoint");
    const uint64_t second = unknown ? 0 : (uintptr_t)device.mem + (overlaps ? relative : 0xa0000);
    const uint64_t second_native = actual->original.pool_offset + (overlaps ? relative : 0xa0000);
    CHECK(!overlaps || (second_native >= padded_lo && second_native + 24 <= padded_end),
          "the reflected ordinary buffer, by itself, overlaps the actual depth placement");
    const nvn_mapping_t gpa_mapping = {(const NVNmemoryPool *)(const void *)&device, page, 0, PAGE_SIZE};
    CHECK(b->pool_map_virtual(&compat, 1, &gpa_mapping), "original GPA window maps the exact native page");

    const GfxShader *shader = focused_joint_shader();
    CHECK(shader && gfx_shader_write_inventory_complete(shader) &&
          gfx_shader_guest_writes(shader) == (RC_EFFECT_WRITES_GPA | RC_EFFECT_WRITES_BUFFER),
          "real selected shader writes its GPA table and two direct writable bindings");
    uint8_t control[0x880] = {0}, code[0x80] = {0};
    const uint32_t magic = 0x98761234, length = sizeof code, stage = GFX_STAGE_CS << 16, local[] = {1,1,1};
    memcpy(control, &magic, sizeof magic);
    memcpy(control+0x38, &length, sizeof length);
    memcpy(control+0x54, &stage, sizeof stage);
    memcpy(control+0x58, local, sizeof local);
    prog_t program = {.magic=NVN_PROG_MAGIC, .serial=nvn_new_serial(), .nstage=1,
        .sd={{.data=(uintptr_t)code,.control=control}}};
    vk_exec_probe_shader(control, shader);
    gpa_probe_backend = b;
    gpa_probe_issued = gpa_probe_dropped = gpa_probe_remap = 0;
    gpa_probe_cancel = canceled;
    const p_bind_program bind = {&program, 1 << GFX_STAGE_CS};
    const p_bind_buf first_out = {NVN_STAGE_CS, 0, (uintptr_t)external, 64};
    const p_bind_buf second_out = {NVN_STAGE_CS, 1, second, 64};
    const p_dispatch groups = {1, 1, 1, 0};
    end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    end = put(end, OP_BIND_SSBO, &first_out, sizeof first_out);
    end = put(end, OP_BIND_SSBO, &second_out, sizeof second_out);
    end = put(end, OP_DISPATCH, &groups, sizeof groups);
    CHECK(xf_submit(b, stream, end) && gpa_probe_issued == 1 &&
          !!gpa_probe_dropped == canceled, "actual complete mixed command and intended recording disposition");
    gpa_probe_backend = NULL;
    b->finish();

    const int invalid_layout = (overlaps && !canceled) || unknown;
    gp_blocked_source = invalid_layout ? (uintptr_t)input.mem : 0;
    gp_blocked_probe = 0;
    uint8_t *report = host.mem + 0x40000;
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = ft_copy(end, &input, &output, 0);
    if (!invalid_layout) {
        const int64_t pitch = XI_PITCH;
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, &output, report);
    }
    const uint64_t reader = xi_submit(b, stream, end);
    CHECK(reader > seed && gp_blocked_probe == (unsigned)invalid_layout,
          "actual copy selector checked without emitting a physically invalid native read");
    gp_blocked_source = 0;
    if (!invalid_layout) {
        b->guest_read((uintptr_t)report, XI_BYTES);
        if (ft_check(report, 0, 0)) return 1;
    }
    b->guest_read((uintptr_t)external, 64);
    for (unsigned i = 0; i < 16; ++i) {
        const uint32_t expected = i == 2 && !canceled ? 0x1368a27d : 0xa5a5a5a5;
        CHECK(((const uint32_t *)external)[i] == expected, "first direct storage word and guards, index %u", i);
    }
    if (!canceled && !unknown) {
        uint8_t *words = host.mem + 0x800;
        const p_copy_b2b raw_one = {(uintptr_t)device.mem + page + 32, (uintptr_t)words, 4};
        const p_copy_b2b raw_two = {second + 20, (uintptr_t)words + 4, 4};
        end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_COPY_B2B, &raw_one, sizeof raw_one);
        end = put(end, OP_COPY_B2B, &raw_two, sizeof raw_two);
        CHECK(xf_submit(b, stream, end), "genuine GPA and second storage native buffer readback completes");
        b->guest_read((uintptr_t)words, 8);
        CHECK(((uint32_t *)words)[0] == 0x4c494e4b && ((uint32_t *)words)[1] == 0x9257e04f,
              "the actual selected GPA page and actual direct native storage buffer changed");
    }
    b->program_release(&program);
    printf("focused-joint-placed: mode=%u seed=%llu reader=%llu overlap=%d canceled=%d copy_suppressed=%u "
           "source_birth=%llu physical_offset=%llu pixels=%u guards=%u\n", mode,
           (unsigned long long)seed, (unsigned long long)reader, overlaps, canceled, gp_blocked_probe,
           (unsigned long long)input_fact.generation, (unsigned long long)native_write,
           invalid_layout ? 0 : XI_WIDTH*XI_HEIGHT,
           invalid_layout ? 0 : 2*XI_GUARD+XI_HEIGHT*(XI_PITCH-4*XI_WIDTH));
    b->pool_fini(&compat);
    b->pool_fini(&window);
    b->pool_fini(&device);
    b->pool_fini(&host);
    return 0;
}

#undef NVN_STAGE_CS
