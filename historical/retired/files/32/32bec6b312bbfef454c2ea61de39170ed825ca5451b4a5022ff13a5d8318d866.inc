#include "gpa_writer_spv.h"
#include "gpa_long_writer_spv.h"
#include "vk_gpa.h"
#include "resource_core_effects.h"

static const GfxBackend *gpa_probe_backend;
static pool_t *gpa_probe_virtual, *gpa_probe_physical;
static unsigned gpa_probe_issued, gpa_probe_remap, gpa_probe_cancel, gpa_probe_dropped;
void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);

void focused_gpa_after_dispatch(void) {
    if (!gpa_probe_backend) return;
    gpa_probe_issued++;
    if (!gpa_probe_remap) return;
    // Runs after the actual first store command is recorded and before its scene is handed to Vulkan.
    const nvn_mapping_t map = {(const NVNmemoryPool *)(const void *)gpa_probe_physical, 0x10000, 0, 0x10000};
    if (!gpa_probe_backend->pool_map_virtual(gpa_probe_virtual, 1, &map))
        rt_fatal("focused GPA: B remap could not publish before queue handoff");
    gpa_probe_remap = 0;
}

int focused_gpa_finish_recording(int operations) {
    if (!gpa_probe_cancel || !operations || !gpa_probe_issued) return operations;
    gpa_probe_cancel = 0;
    gpa_probe_dropped = (unsigned)operations;
    return 0;
}

static int focused_gpa_record(const GfxBackend *b, const prog_t *program, unsigned dispatches) {
    _Alignas(8) uint8_t stream[1024];
    const p_bind_program bind = {program, 1 << GFX_STAGE_CS};
    const p_dispatch groups = {1, 1, 1, 0};
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    for (unsigned i = 0; i < dispatches; ++i) end = put(end, OP_DISPATCH, &groups, sizeof groups);
    return xf_submit(b, stream, end);
}

static const GfxShader *focused_gpa_program(uint64_t address) {
    uint32_t words[sizeof focused_gpa_writer_spv / sizeof(uint32_t)];
    memcpy(words, focused_gpa_writer_spv, sizeof words);
    unsigned patched = 0;
    for (size_t at = 5; at < sizeof words / sizeof *words; at += words[at] >> 16) {
        if (words[at] != (4u << 16 | 43)) continue;
        if (words[at + 3] == 0x10020) words[at + 3] = (uint32_t)address, patched++;
        else if (words[at + 3] == 128) words[at + 3] = (uint32_t)(address >> 32), patched++;
    }
    if (patched != 2) return NULL;
    return gfx_shader_own(words, sizeof words / sizeof *words,
        "{\"key\":\"focused-gpa-immutable-writer\",\"stage\":\"cs\",\"cbufs\":[],\"textures\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":1,\"slot\":0,\"cb_slot\":64,\"cb_offset\":0,\"flags\":1,\"ptr\":0}]}");
}

static int focused_gpa_test(const GfxBackend *b, uint8_t *guest) {
    enum { PAGE = 65536, GUARDS = 64, EXPECTED = 0x4c494e4b, BEFORE = 0xa5a5a5a5 };
    const GfxShader *shader = focused_gpa_program(UINT64_C(0x8000010020));
    CHECK(shader && gfx_shader_write_inventory_complete(shader) && gfx_shader_guest_writes(shader) == RC_EFFECT_WRITES_GPA,
          "this actual Vulkan shader has a complete reflected table footprint");
    uint8_t controls[0x880] = {0}, code[0x80] = {0};
    const uint32_t magic = 0x98761234, length = sizeof code, stage = GFX_STAGE_CS << 16;
    const uint32_t local[] = {1, 1, 1};
    memcpy(controls, &magic, sizeof magic);
    memcpy(controls + 0x38, &length, sizeof length);
    memcpy(controls + 0x54, &stage, sizeof stage);
    memcpy(controls + 0x58, local, sizeof local);
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1,
        .sd = {{.data = (uintptr_t)code, .control = controls}}};
    vk_exec_probe_shader(controls, shader);

    pool_t host = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0xc00000,.game_mem=guest+0xc00000,.size=PAGE};
    pool_t physical = {.magic=NVN_POOL_MAGIC,.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE | NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS,.mem=guest+0xa00000,
                       .game_mem=guest+0xa00000,.size=2*PAGE};
    pool_t virtual = {.magic=NVN_POOL_MAGIC,.flags=NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED,.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+PAGE),
                      .size=PAGE,.span=PAGE};
    CHECK((uintptr_t)virtual.mem == UINT64_C(0x8000010000), "fixture's actual original GVA matches the SPIR-V");
    CHECK(b->pool_init(&host) && b->pool_init(&physical) && b->pool_init(&virtual),
          "actual GPA fixture pools initialize");
    const uint64_t ph = (uintptr_t)physical.mem;
    const nvn_mapping_t map_a = {(const NVNmemoryPool *)(const void *)&physical, 0, 0, PAGE};
    const nvn_mapping_t hole = {NULL, 0, 0, PAGE};

    for (unsigned cancel = 0; cancel < 2; ++cancel) {
        if (cancel) CHECK(b->pool_init(&virtual), "replace the original virtual pool registration at the same address");
        _Alignas(8) uint8_t stream[1024];
        const p_clear_buf first = {ph, GUARDS, BEFORE, 0};
        const p_clear_buf second = {ph + PAGE, GUARDS, BEFORE, 0};
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_CLEAR_BUF, &first, sizeof first);
        end = put(end, OP_CLEAR_BUF, &second, sizeof second);
        CHECK(xf_submit(b, stream, end), "both physical page guards are initialized before recording");
        CHECK(b->pool_map_virtual(&virtual, 1, &hole) && b->pool_map_virtual(&virtual, 1, &map_a),
              "authored virtual hole then A uses the same logical GPU address");
        gpa_probe_backend = b;
        gpa_probe_virtual = &virtual;
        gpa_probe_physical = &physical;
        gpa_probe_issued = 0;
        gpa_probe_remap = 1;
        gpa_probe_cancel = cancel;
        CHECK(focused_gpa_record(b, &program, cancel ? 1 : 2), "real original GPA dispatch recording settled");
        CHECK(gpa_probe_issued == (cancel ? 1u : 2u) && !gpa_probe_remap && (!cancel || gpa_probe_dropped),
              "exact old recording and intended successor/cancel reached driver hooks");
        gpa_probe_backend = NULL;

        memset(host.mem, 0x77, 2*GUARDS);
        b->guest_written((uintptr_t)host.mem, 2*GUARDS);
        const p_copy_b2b read_a = {ph, (uintptr_t)host.mem, GUARDS};
        const p_copy_b2b read_b = {ph + PAGE, (uintptr_t)(host.mem + GUARDS), GUARDS};
        end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_COPY_B2B, &read_a, sizeof read_a);
        end = put(end, OP_COPY_B2B, &read_b, sizeof read_b);
        CHECK(xf_submit(b, stream, end), "real ordered readback of both separate native page offsets completed");
        const uint32_t *actual = (const uint32_t *)host.mem;
        for (unsigned i = 0; i < 2*GUARDS/4; ++i)
            CHECK(actual[i] == (!cancel && i % (GUARDS/4) == 8 ? EXPECTED : BEFORE),
                  "GPA %s pair lane %u actual #%x", cancel ? "canceled" : "handed", i, actual[i]);
        printf("focused-gpa: result=passed case=%s writes=%u guard_bytes=%u\n",
               cancel ? "canceled-after-remap" : "one-recording-remap-prior-and-later", cancel ? 0 : 2,
               2*GUARDS-(cancel ? 0 : 8));
    }
    // This CPU-visible pool uses an actual VRAM mirror and a distinct imported host twin.
    // The GPA store bypasses normal device-buffer writeback. The next ordered native copy
    // and direct CPU read therefore independently check the two stores.
    pool_t mirrored = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0xd00000,.game_mem=guest+0xd00000,.size=PAGE};
    CHECK(b->pool_init(&mirrored), "actual mirrored GPA provider initialized");
    memset(mirrored.mem, 0xa5, GUARDS);
    b->guest_written((uintptr_t)mirrored.mem, GUARDS);
    CHECK(vk_mem_mirror_probe((uintptr_t)mirrored.mem), "obtain actual paired VRAM and imported carriers");
    shader = focused_gpa_program((uintptr_t)mirrored.mem + 32);
    CHECK(shader && gfx_shader_write_inventory_complete(shader), "authored GPA twin writer has known effect");
    b->program_release(&program);
    program.serial = nvn_new_serial();
    uint8_t twin_controls[sizeof controls];
    memcpy(twin_controls, controls, sizeof twin_controls);
    program.sd[0].control = twin_controls;
    vk_exec_probe_shader(twin_controls, shader);
    CHECK(focused_gpa_record(b, &program, 1), "actual twin dispatch completed");
    const uint32_t *host_twin = (const uint32_t *)mirrored.mem;
    for (unsigned i = 0; i < GUARDS/4; ++i)
        CHECK(host_twin[i] == (i == 8 ? EXPECTED : BEFORE), "actual imported twin lane %u", i);
    _Alignas(8) uint8_t stream[1024];
    const p_copy_b2b mirror_readback = {(uintptr_t)mirrored.mem, (uintptr_t)host.mem, GUARDS};
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_COPY_B2B, &mirror_readback, sizeof mirror_readback);
    CHECK(xf_submit(b, stream, end), "ordinary GPU copy from the selected mirror completed");
    const uint32_t *actual_mirror = (const uint32_t *)host.mem;
    for (unsigned i = 0; i < GUARDS/4; ++i)
        CHECK(actual_mirror[i] == (i == 8 ? EXPECTED : BEFORE), "actual mirror lane %u", i);
    printf("focused-gpa: result=passed case=dual-carrier-primary-and-imported-twin writes=2 guard_bytes=120\n");
    b->pool_fini(&mirrored);
    b->program_release(&program);
    enum { LONG_BYTES = 512, LONG_STORES = 57 };
    CHECK(b->pool_map_virtual(&virtual, 1, &map_a), "bind the full finite scattered writer to the exact earlier A bytes");
    const p_clear_buf big_seed = {ph, LONG_BYTES, BEFORE, 0};
    end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_CLEAR_BUF, &big_seed, sizeof big_seed);
    CHECK(xf_submit(b, stream, end), "native guards for all separated stores are seeded");

    shader = gfx_shader_own(focused_gpa_long_writer_spv, sizeof focused_gpa_long_writer_spv / sizeof(uint32_t),
        "{\"key\":\"focused-gpa-scattered\",\"stage\":\"cs\",\"cbufs\":[],\"textures\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":1,\"slot\":0,\"cb_slot\":64,\"cb_offset\":0,\"flags\":1,\"ptr\":0}]}");
    CHECK(shader && gfx_shader_write_inventory_complete(shader), "the wide disjoint Vulkan store inventory is authentic");
    uint8_t long_controls[sizeof controls];
    memcpy(long_controls, controls, sizeof long_controls);
    program.serial = nvn_new_serial();
    program.sd[0].control = long_controls;
    vk_exec_probe_shader(long_controls, shader);
    CHECK(focused_gpa_record(b, &program, 1), "native >32-range dispatched output was handed");
    const p_copy_b2b read_many = {ph, (uintptr_t)host.mem, LONG_BYTES};
    end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_COPY_B2B, &read_many, sizeof read_many);
    CHECK(xf_submit(b, stream, end), "read all scattered store and separating guard bytes");
    const uint32_t *many = (const uint32_t *)host.mem;
    for (unsigned i = 0; i < LONG_BYTES/4; ++i) {
        const int written = i >= 8 && i < 8 + 2*LONG_STORES && !(i & 1);
        CHECK(many[i] == (written ? EXPECTED : BEFORE), "actual 57-range GPA store or guard lane %u", i);
    }
    printf("focused-gpa: result=passed case=complete-separated-footprint writes=%u guard_bytes=%u\n",
           LONG_STORES, LONG_BYTES - 4*LONG_STORES);
    b->program_release(&program);
    b->pool_fini(&virtual);
    b->pool_fini(&physical);
    b->pool_fini(&host);
    return 0;
}

