// Real placed D32 draw, one bounded GPA store, and the ordinary transfer selector.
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
    const int overlaps = mode != 1, canceled = mode == 3;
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
    const uint64_t page = overlaps ? relative : 0x80000;
    const uint64_t native_write = actual->original.pool_offset + page + 32;
    const uint64_t granularity = vk_ctx()->props.limits.bufferImageGranularity;
    CHECK(granularity && !(granularity & (granularity - 1)), "known VkBuffer-image granularity");
    const uint64_t padded_lo = actual->offset & ~(granularity - 1);
    const uint64_t padded_end = ((actual->offset + actual->size - 1) | (granularity - 1)) + 1;
    CHECK((native_write >= padded_lo && native_write + 4 <= padded_end) == overlaps,
          "GPA store has the requested physical relationship to the source");
    const nvn_mapping_t gpa_mapping = {(const NVNmemoryPool *)(const void *)&device, page, 0, PAGE_SIZE};
    CHECK(b->pool_map_virtual(&compat, 1, &gpa_mapping), "original GPA window maps the exact native page");

    const GfxShader *shader = focused_gpa_program((uintptr_t)compat.mem + 32);
    CHECK(shader && gfx_shader_write_inventory_complete(shader) && gfx_shader_guest_writes(shader) == RC_EFFECT_WRITES_GPA,
          "actual selected compute shader has only one bounded GPA output");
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
    CHECK(focused_gpa_record(b, &program, 1) && gpa_probe_issued == 1 &&
          !!gpa_probe_dropped == canceled, "actual GPA command with intended recording disposition");
    gpa_probe_backend = NULL;
    b->finish();

    const int invalid_layout = overlaps && !canceled;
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
    printf("focused-gpa-placed: mode=%u seed=%llu reader=%llu overlap=%d canceled=%d copy_suppressed=%u "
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
