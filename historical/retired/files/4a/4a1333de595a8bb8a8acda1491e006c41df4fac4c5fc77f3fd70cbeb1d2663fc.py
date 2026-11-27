from pathlib import Path
import difflib
stage=Path('build/private-graphics-device-pointer')
name='runtime/vk_exec_probe.c'
p=Path(name)
a=p.read_text()
s=a
def once(a,b):
 global s
 assert s.count(a)==1,(s.count(a),a)
 s=s.replace(a,b,1)
once('#include "pool_dispatch_probe_spv.h"', '#include "pool_dispatch_probe_spv.h"\n#include "device_pointer_draw_spv.h"')
once('static int probe_sample_draw(const GfxBackend *b, const prog_t *program, tex_t *target, uint64_t bound_handle,\n                             uint64_t pool_indices) {',
"""static int probe_sample_draw(const GfxBackend *b, const prog_t *program, tex_t *target, uint64_t bound_handle,
                             uint64_t pool_indices, const p_copy_b2b *seed, const p_bind_buf *storage) {""")
once('''    uint32_t side = target->d.width;
    uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    const p_set_rt attachments''','''    uint32_t side = target->d.width;
    uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    if (seed) next = put(next, OP_COPY_B2B, seed, sizeof *seed);
    const p_set_rt attachments''')
once('''    if (bound_handle) {
        const p_bind_handles sample''','''    if (storage) next = put(next, OP_BIND_SSBO, storage, sizeof *storage);
    if (bound_handle) {
        const p_bind_handles sample''')
s=s.replace('&textures[2], 0, uniform_addr)', '&textures[2], 0, uniform_addr, NULL, NULL)')
s=s.replace('&textures[2], right_handle, 0)', '&textures[2], right_handle, 0, NULL, NULL)')
once('static int test_pool_restore(const GfxBackend *b, uint8_t *guest, int finite) {','''static int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {
    enum { SIDE=32, PAGE=0x10000 };
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\\"key\\":\\"device-pointer-vs\\",\\"stage\\":\\"vs\\",\\"cbufs\\":[],\\"sbufs\\":[],\\"textures\\":[],\\"images\\":[]}");
    const GfxShader *fs = gfx_shader_own(device_pointer_draw_spv, sizeof device_pointer_draw_spv / sizeof *device_pointer_draw_spv,
        "{\\"key\\":\\"device-pointer-fs\\",\\"stage\\":\\"ps\\",\\"cbufs\\":[],\\"textures\\":[],\\"images\\":[],"
        "\\"sbufs\\":[{\\"binding\\":1,\\"slot\\":0,\\"cb_slot\\":0,\\"cb_offset\\":328,\\"flags\\":0,\\"ptr\\":0}]}");
    CHECK(vs && fs, "own fullscreen and readonly pointer-selected shader");
    ProbeSampleProgram program = {0};
    probe_sample_program(&program, vs, fs);

    pool_t host={.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0xc00000,.game_mem=guest+0xc00000,.size=0x100000};
    pool_t physical={.magic=NVN_POOL_MAGIC,.flags=0x189,.mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE,
                     .game_mem=guest+0xa00000,.size=2*PAGE};
    pool_t virtual={.magic=NVN_POOL_MAGIC,.flags=0x2a1,.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+2*PAGE),
                    .size=PAGE,.span=PAGE};
    CHECK(b->pool_init(&host,&host) && b->pool_init(&physical,&physical) && b->pool_init(&virtual,&virtual),
          "make host result and CPU-invisible graphics pointer table");
    tex_t target;
    init_tex(&target, &host, 0, NVN_FORMAT_RGBA8);
    target.serial=nvn_new_serial();
    target.d.width=target.d.height=SIDE;
    nvn_tex_layout(&target.d, &target.L);
    const NVNcopyRegion full={0,0,0,SIDE,SIDE,1};
    const float colors[2][4]={{1,0,0,1},{0,1,0,1}};
    const uint32_t expected[2]={0xff0000ff,0xff00ff00};
    const p_bind_buf table={.stage=NVN_STAGE_FS,.index=1,.addr=(uintptr_t)virtual.mem,.size=8};
    uint32_t pixels[SIDE*SIDE];
    for (unsigned phase=0; phase<2; phase++) {
        const nvn_mapping_t map={(const NVNmemoryPool *)(const void *)&physical, (int64_t)phase*PAGE, 0, PAGE};
        CHECK(b->pool_map_virtual(&virtual, 1, &map), "set graphics pointer mapping %u", phase);
        uint8_t *payload=host.mem+0x20000+phase*PAGE;
        uint64_t selected=(uintptr_t)payload;
        memcpy(payload, colors[phase], sizeof colors[phase]);
        memcpy(host.mem+0x50000, &selected, sizeof selected);
        b->guest_written(selected, sizeof colors[phase]);
        b->guest_written((uintptr_t)(host.mem+0x50000), sizeof selected);
        const p_copy_b2b seed={(uintptr_t)(host.mem+0x50000), (uintptr_t)virtual.mem, sizeof selected};
        CHECK(probe_sample_draw(b,&program.program,&target,0,0,&seed,&table), "ordered graphics pointer draw %u completed", phase);
        b->read_texels(&target,NULL,&full,(uint8_t *)pixels,SIDE*sizeof *pixels,sizeof pixels);
        for (unsigned i=0; i<SIDE*SIDE; i++)
            CHECK(pixels[i]==expected[phase], "native fragment pointer %u pixel %u was %08x, expected %08x",
                  phase,i,pixels[i],expected[phase]);
    }
    b->texture_release(&target);
    b->pool_fini(&virtual);
    b->pool_fini(&physical);
    b->pool_fini(&host);
    puts("probe-vkexec: actual fragment pointer table remap produced 1024 exact pixels per mapping");
    return 0;
}

static int test_pool_restore(const GfxBackend *b, uint8_t *guest, int finite) {''')
once('    int pointer_only = pointer_probe && !strcmp(pointer_probe, "1");',
'''    int pointer_only = pointer_probe && !strcmp(pointer_probe, "1");
    const char *graphics_pointer_probe = cfg_get("NX2NAVI_PROBE_GRAPHICS_DEVICE_POINTER");
    int graphics_pointer_only = graphics_pointer_probe && !strcmp(graphics_pointer_probe, "1");''')
once('    } else if (dispatch_only || pointer_only) {',
'''    } else if (graphics_pointer_only) {
        bad = test_graphics_device_pointer(b, guest);
    } else if (dispatch_only || pointer_only) {''')
once('    if (dispatch_only || pointer_only) {',
'''    if (graphics_pointer_only) {
        printf("probe-vkexec: ordered graphics device pointer %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);
        return bad || errors;
    }
    if (dispatch_only || pointer_only) {''')
(stage/p.name).write_text(s,newline="\n")
patch=list(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),'a/'+name,'b/'+name))
frag=(stage/'device_pointer_draw.frag').read_text()
patch.extend(difflib.unified_diff([],frag.splitlines(keepends=True),'/dev/null','b/runtime/shaders/device_pointer_draw.frag'))
(stage/'probe.patch').write_bytes(''.join(patch).encode())
