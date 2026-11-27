#include "compute_store_spv.h"
#include "resource_core_effects.h"
#include "resource_core_budget.h"
#include "vk_native_custody.h"

enum { CS_W = 32, CS_H = 16, CS_BYTES = CS_W * CS_H * 4, CS_GUARD = 32,
       CS_WRITER_REG = 17, CS_READER_REG = 18, CS_SAMPLER_REG = 3 };

typedef struct {
    prog_t program;
    uint8_t control[0x880], code[0x80];
} StorageProbeProgram;

static int storage_probe_cancel, storage_probe_discarded;

int focused_storage_finish_recording(int recorded) {
    if (recorded && storage_probe_cancel) {
        storage_probe_cancel = 0;
        storage_probe_discarded = recorded;
        return 0;
    }
    return recorded;
}

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);

static void storage_probe_program(StorageProbeProgram *probe, const GfxShader *shader) {
    const uint32_t magic = 0x98761234, length = sizeof probe->code, stage = GFX_STAGE_CS << 16;
    const uint32_t local[] = {8, 4, 1};
    memcpy(probe->control, &magic, sizeof magic);
    memcpy(probe->control + 0x38, &length, sizeof length);
    memcpy(probe->control + 0x54, &stage, sizeof stage);
    memcpy(probe->control + 0x58, local, sizeof local);
    probe->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1,
        .sd = {{.data = (uintptr_t)probe->code, .control = probe->control}}};
    vk_exec_probe_shader(probe->control, shader);
}

static const GfxShader *storage_probe_writer(int scalar, int replacement) {
    const uint32_t *module;
    size_t words;
    if (scalar) {
        module = replacement ? fixture_r8_replacement : fixture_r8_store;
        words = sizeof fixture_r8_store / sizeof *module;
    } else {
        module = replacement ? fixture_rgba8_replacement : fixture_rgba8_store;
        words = sizeof fixture_rgba8_store / sizeof *module;
    }
    char metadata[640];
    snprintf(metadata, sizeof metadata, "{\"key\":\"shared-compute-storage-%d-%d\",\"stage\":\"cs\",\"cbufs\":[],"
        "\"sbufs\":[],\"textures\":[],\"images\":[{\"binding\":2,\"cbuf_slot\":-1,\"handle\":76,\"type\":3,"
        "\"format\":\"%s\",\"flags\":4}]}", scalar, replacement, scalar ? "R8Unorm" : "R8G8B8A8Unorm");
    return gfx_shader_own(module, words, metadata);
}

static uint8_t *storage_probe_write(uint8_t *end, const StorageProbeProgram *writer) {
    const p_bind_program program = {&writer->program, 1 << GFX_STAGE_CS};
    const p_bind_handles image = {.stage=GFX_STAGE_CS,.first=2,.n=1,.h={CS_WRITER_REG}};
    const p_dispatch grid = {CS_W/8, CS_H/4, 1, 0};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    end = put(end, OP_BIND_IMG, &image, sizeof image);
    return put(end, OP_DISPATCH, &grid, sizeof grid);
}

static uint8_t *storage_probe_read(uint8_t *end, const StorageProbeProgram *reader, uint8_t *report) {
    const p_bind_program program = {&reader->program, 1 << GFX_STAGE_CS};
    const p_bind_handles texture = {.stage=GFX_STAGE_CS,.first=5,.n=1,
        .h={CS_READER_REG | ((uint64_t)CS_SAMPLER_REG << 20)}};
    const p_bind_buf result = {.stage=GFX_STAGE_CS,.index=0,.addr=(uintptr_t)report,.size=CS_BYTES};
    const p_dispatch grid = {CS_W/8, CS_H/4, 1, 0};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    end = put(end, OP_BIND_TEX, &texture, sizeof texture);
    end = put(end, OP_BIND_SSBO, &result, sizeof result);
    return put(end, OP_DISPATCH, &grid, sizeof grid);
}

static int storage_probe_map(const GfxBackend *b, pool_t *window, const pool_t *backing) {
    const nvn_mapping_t map = {(const NVNmemoryPool *)(const void *)backing, 0, 0, window->size};
    return b->pool_map_virtual(window, 1, &map);
}

static int storage_probe_commit_pressure(const char *phase) {
    RcAdmissionVector byte = {{0}};
    byte.amount[RC_BUDGET_COMMIT] = 1;
    RcBudgetTicket test = {0};
    RcBudgetRefusal refusal = {0};
    const RcAdmissionStatus status = resource_core_budget_reserve_report(RC_BUDGET_TEXTURE, 0, &byte, &test, &refusal);
    if (status == RC_ADMISSION_OK) resource_core_budget_cancel(&test);
    rt_log("focused-compute-storage: optional pressure phase=%s status=%d capacity=%#x available=%llu",
           phase,status,refusal.capacity_mask,(unsigned long long)refusal.available.amount[RC_BUDGET_COMMIT]);
    return status == RC_ADMISSION_REFUSED && (refusal.capacity_mask & (1u << RC_BUDGET_COMMIT));
}

static int storage_probe_test(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    const int scalar = mode == 2, remap = mode == 4, same_part = mode == 5;
    const int guest_format = scalar ? NVN_FORMAT_R8 : NVN_FORMAT_RGBA8;
    const GfxShader *first = storage_probe_writer(scalar, 0);
    const GfxShader *second = storage_probe_writer(scalar, 1);
    const GfxShader *sample = gfx_shader_own(fixture_compute_reader,
        sizeof fixture_compute_reader / sizeof *fixture_compute_reader,
        "{\"key\":\"shared-compute-storage-reader\",\"stage\":\"cs\",\"cbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":18,\"type\":3}],"
        "\"sbufs\":[{\"binding\":2,\"slot\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}]}");
    CHECK(first && second && sample && gfx_shader_write_inventory_complete(first) &&
          gfx_shader_guest_writes(first) == RC_EFFECT_WRITES_IMAGE, "authored direct native compute interfaces");
    StorageProbeProgram writer = {0}, replacement = {0}, reader = {0};
    storage_probe_program(&writer, first);
    storage_probe_program(&replacement, second);
    storage_probe_program(&reader, sample);

    pool_t original = {.magic=NVN_POOL_MAGIC,.flags=0x18c,.mem=guest+0xa00000,
        .game_mem=guest+0xa00000,.size=0x100000};
    pool_t alternate = {.magic=NVN_POOL_MAGIC,.flags=0x18c,.mem=guest+0xb00000,
        .game_mem=guest+0xb00000,.size=0x100000};
    pool_t window = {.magic=NVN_POOL_MAGIC,.flags=0x2a1,.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+0x200000),
        .size=0x100000};
    pool_t host = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0x800000,.game_mem=guest+0x800000,
        .size=0x100000};
    CHECK(b->pool_init(&original) && b->pool_init(&alternate) && b->pool_init(&window) && b->pool_init(&host) &&
          storage_probe_map(b,&window,&original),"actual original mapped texture window and distinct report pool");
    tex_t writer_registration;
    init_tex(&writer_registration,&window,0x10200,guest_format);
    writer_registration.serial = nvn_new_serial();
    writer_registration.d.width = CS_W;
    writer_registration.d.height = CS_H;
    writer_registration.d.flags |= NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE;
    nvn_tex_layout(&writer_registration.d,&writer_registration.L);
    tex_t reader_registration = writer_registration;
    reader_registration.serial = nvn_new_serial();
    const view_t selected = {.set_levels=1,.base_level=0,.nlevels=1};
    vk_texture_register(CS_WRITER_REG,&writer_registration,NULL);
    vk_texture_register(CS_READER_REG,&reader_registration,&selected);
    const samp_par sampler = {.minf=NVN_MIN_FILTER_NEAREST,.magf=NVN_MAG_FILTER_NEAREST,
        .ws=NVN_WRAP_MODE_CLAMP_TO_EDGE,.wt=NVN_WRAP_MODE_CLAMP_TO_EDGE,.wr=NVN_WRAP_MODE_CLAMP_TO_EDGE,.lod_max=1};
    vk_sampler_register(CS_SAMPLER_REG,&sampler);

    _Alignas(8) uint8_t commands[8192];
    uint8_t *report = host.mem + 0x1000;
    memset(report - CS_GUARD,0xa5,CS_BYTES + 2*CS_GUARD);
    b->guest_written((uintptr_t)report - CS_GUARD,CS_BYTES + 2*CS_GUARD);
    uint8_t *end = put(commands,OP_BEGIN,NULL,0);
    end = storage_probe_read(end,&reader,report);
    CHECK(xf_submit(b,commands,end),"ordinary first read materializes the mapped original");
    b->finish();
    b->guest_read((uintptr_t)report - CS_GUARD,CS_BYTES+2*CS_GUARD);
    for (unsigned i=0; i < CS_W*CS_H; ++i) {
        uint32_t pixel;
        memcpy(&pixel,report+4*i,sizeof pixel);
        CHECK(pixel == (scalar ? 0xff000000 : 0),"original zero initialization pixel %u: %#x",i,pixel);
    }
    RcBudgetTicket pressure = {0};
    if (mode == 6) {
        // Compile the same dispatch on a different carrier before closing the optional ledger.
        end = put(commands,OP_BEGIN,NULL,0);
        end = storage_probe_write(end,&writer);
        CHECK(xf_submit(b,commands,end),"the first carrier warms the existing writer pipeline");
        b->finish();

        writer_registration.off = 0x12200;
        writer_registration.mem = window.mem + writer_registration.off;
        writer_registration.serial = nvn_new_serial();
        reader_registration = writer_registration;
        reader_registration.serial = nvn_new_serial();
        vk_texture_register(CS_WRITER_REG,&writer_registration,NULL);
        vk_texture_register(CS_READER_REG,&reader_registration,&selected);
        memset(report - CS_GUARD,0xa5,CS_BYTES + 2*CS_GUARD);
        b->guest_written((uintptr_t)report - CS_GUARD,CS_BYTES + 2*CS_GUARD);
        end = put(commands,OP_BEGIN,NULL,0);
        end = storage_probe_read(end,&reader,report);
        CHECK(xf_submit(b,commands,end),"ordinary first read admits and initializes the new representation");
        b->finish();
        b->guest_read((uintptr_t)report - CS_GUARD,CS_BYTES+2*CS_GUARD);
        for (unsigned i=0; i < CS_W*CS_H; ++i) {
            uint32_t pixel;
            memcpy(&pixel,report+4*i,sizeof pixel);
            CHECK(pixel == 0,"prepaid representation retained its own zero seed at pixel %u",i);
        }

        // Reserve allowance in the real ledger without committing additional host memory.
        RcBudgetReadiness budget;
        resource_core_budget_readiness(0,&budget);
        RcAdmissionVector hold = {{0}};
        hold.amount[RC_BUDGET_COMMIT] = budget.available.amount[RC_BUDGET_COMMIT] + 256 * UINT64_C(1024) * 1024;
        CHECK(resource_core_budget_reserve(RC_BUDGET_SNAPSHOT,1,&hold,&pressure) == RC_ADMISSION_OK,
              "holding optional commit room in the real budget ledger");
    }
    memset(report - CS_GUARD,0xa5,CS_BYTES + 2*CS_GUARD);
    b->guest_written((uintptr_t)report - CS_GUARD,CS_BYTES + 2*CS_GUARD);
    end = put(commands,OP_BEGIN,NULL,0);
    end = storage_probe_write(end,&writer);
    if (same_part) end = storage_probe_read(end,&reader,report);
    const int pressure_before = mode != 6 || storage_probe_commit_pressure("before");
    const int submitted = xf_submit(b,commands,end);
    b->finish();
    if (mode == 6) {
        const int pressure_after = storage_probe_commit_pressure("after");
        CHECK(resource_core_budget_cancel(&pressure) == RC_ADMISSION_OK,"return the exact held budget allowance");
        CHECK(pressure_before && pressure_after,"optional commit reserve refused before and after recording");
    }
    CHECK(submitted,"first partial store records through the ordinary opcode");
    if (mode == 3) {
        storage_probe_cancel = 1;
        end = put(commands,OP_BEGIN,NULL,0);
        end = storage_probe_write(end,&replacement);
        CHECK(xf_submit(b,commands,end) && storage_probe_discarded && !storage_probe_cancel,
              "the actual replacement dispatch is canceled before handoff");
        b->finish();
    }
    VkImage previous_image = VK_NULL_HANDLE;
    VkNativeImageHold *previous_hold = NULL;
    if (remap) {
        const VkTexImage *previous = vk_texture_by_id(CS_WRITER_REG,NULL,NULL);
        CHECK(previous && previous->image && previous->addr == (uintptr_t)writer_registration.mem,
              "the prior selected image is live at the original address");
        previous_image = previous->image;
        previous_hold = vk_native_image_acquire(previous_image);
        CHECK(previous_hold,"retain the old Vulkan image long enough to prove replacement identity");
        CHECK(storage_probe_map(b,&window,&alternate),"new native mapping replaces actual held provider");
        tex_t fresh = writer_registration;
        fresh.serial = nvn_new_serial();
        p_clear_tex clear = {.tex=&fresh,.r={0,0,0,CS_W,CS_H,1},.mask=15,
            .c.f={32.0f/255.0f,96.0f/255.0f,160.0f/255.0f,1.0f}};
        end = put(commands,OP_BEGIN,NULL,0);
        end = put(end,OP_CLEAR_TEX,&clear,sizeof clear);
        CHECK(xf_submit(b,commands,end),"new carrier has a distinct real whole initialization");
        b->finish();
    }
    if (!same_part) {
        end = put(commands,OP_BEGIN,NULL,0);
        end = storage_probe_read(end,&reader,report);
        CHECK(xf_submit(b,commands,end),"ordinary sampled consumer executes across physical submission parts");
    }
    b->finish();
    if (remap) {
        const VkTexImage *replacement_view = vk_texture_by_id(CS_READER_REG,NULL,NULL);
        CHECK(replacement_view && replacement_view->addr == (uintptr_t)reader_registration.mem &&
              replacement_view->image && replacement_view->image != previous_image,
              "same-address replacement selected different live Vulkan images");
        printf("focused-compute-storage: replacement address=%#llx previous=%p selected=%p\n",
               (unsigned long long)replacement_view->addr, (void *)previous_image, (void *)replacement_view->image);
        vk_native_image_release(previous_hold);
    }
    b->guest_read((uintptr_t)report - CS_GUARD,CS_BYTES+2*CS_GUARD);
    for (unsigned i=0; i < CS_W*CS_H; ++i) {
        const int changed = !remap && i%CS_W < 11 && i/CS_W < 9;
        const uint32_t expected = scalar ? (changed ? 0xff0000c0 : 0xff000000) :
                                         (changed ? 0xff4060c0 : (remap ? 0xffa06020 : 0));
        uint32_t pixel;
        memcpy(&pixel,report+4*i,sizeof pixel);
        CHECK(pixel == expected,"actual typed partial storage and held read pixel %u got %#x expected %#x",i,pixel,expected);
    }
    for (unsigned i=0; i<CS_GUARD; ++i)
        CHECK(report[-CS_GUARD+(int)i]==0xa5 && report[CS_BYTES+i]==0xa5,"original report guard %u",i);
    printf("focused-compute-storage: pass mode=%u format=%d same_part=%d canceled=%d remapped=%d pixels=%d guards=%d\n",
           mode,guest_format,same_part,mode==3,remap,CS_W*CS_H,2*CS_GUARD);
    b->program_release(&writer.program);
    b->program_release(&replacement.program);
    b->program_release(&reader.program);
    b->pool_fini(&window);
    b->pool_fini(&alternate);
    b->pool_fini(&original);
    b->pool_fini(&host);
    return 0;
}
