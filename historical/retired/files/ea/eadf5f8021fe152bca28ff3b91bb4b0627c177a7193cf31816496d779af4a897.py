from pathlib import Path
import difflib
base=Path('build/private-native-storage-pointer')
p=Path('runtime/vk_exec_probe.c');s=p.read_text();a=s
start=s.index('static int test_pool_dispatch(');end=s.index('\nvoid nvnp_nvnCommandBufferBindProgram',start)
x=s[start:end]
def once(src,old,new):
 assert src.count(old)==1,(src.count(old),old[:130]);return src.replace(old,new,1)
x=once(x,'static int test_pool_dispatch(const GfxBackend *b, uint8_t *guest) {','static int test_pool_dispatch(const GfxBackend *b, uint8_t *guest, int pointer_table) {')
begin=x.index('    const GfxShader *cs ='); finish=x.index('    CHECK(cs,',begin)
x=x[:begin]+'''    char reflection[640];
    snprintf(reflection, sizeof reflection,
        "{\\"key\\":\\"pool-dispatch-cs\\",\\"stage\\":\\"cs\\",\\"cbufs\\":[],\\"images\\":[],"
        "\\"sbufs\\":[{\\"binding\\":3,\\"slot\\":0,\\"cb_slot\\":0,\\"cb_offset\\":196,\\"flags\\":1%s}],\\"textures\\":["
        "{\\"binding\\":1,\\"type\\":3,\\"array\\":32768,\\"pool\\":1,\\"separate\\":true},"
        "{\\"binding\\":2,\\"array\\":4096,\\"pool\\":2,\\"separate\\":true}]}", pointer_table ? ",\\"ptr\\":0" : "");
    const GfxShader *cs = gfx_shader_own(pool_dispatch_probe_spv,
        sizeof pool_dispatch_probe_spv / sizeof *pool_dispatch_probe_spv, reflection);
'''+x[finish:]
x=once(x,'    CHECK(b->pool_init(&pool, &pool), "imported texture, indirect-argument and output backing");','''    CHECK(b->pool_init(&pool, &pool), "imported texture, indirect-argument and output backing");
    enum { TABLE_PAGE = 0x10000 };
    pool_t physical = {.magic=NVN_POOL_MAGIC, .flags=0x189, .size=TABLE_PAGE*2,
                       .mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .game_mem=guest+0xA00000};
    pool_t virtual = {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .size=TABLE_PAGE, .span=TABLE_PAGE,
                      .mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+TABLE_PAGE*2)};
    if (pointer_table) CHECK(b->pool_init(&physical,&physical) && b->pool_init(&virtual,&virtual),
                             "CPU-invisible physical allocation and virtual pointer table");''')
begin=x.index('    float samples[SAMPLES][4];');finish=x.index('    for (unsigned i = 0; i < 2; i++) b->texture_release',begin)
x=x[:begin]+'''    float samples[SAMPLES][4];
    for (unsigned phase = 0; phase < (pointer_table ? 2u : 1u); phase++) {
        uint64_t target = (uintptr_t)(destination + phase*TABLE_PAGE);
        memset((void *)(uintptr_t)target, 0xa5, sizeof samples);
        b->guest_written(target, sizeof samples);
        _Alignas(8) uint8_t stream[4096];
        uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
        if (pointer_table) {
            const nvn_mapping_t mapping = { (const NVNmemoryPool *)(const void *)&physical,
                (int64_t)phase*TABLE_PAGE, 0, TABLE_PAGE };
            CHECK(b->pool_map_virtual(&virtual,1,&mapping), "publish pointer-table mapping %u", phase);
            uint8_t *staging = argument + 64;
            memcpy(staging, &target, sizeof target);
            b->guest_written((uintptr_t)staging, sizeof target);
            const p_copy_b2b seed = {(uintptr_t)staging, (uintptr_t)virtual.mem, sizeof target};
            next = put(next, OP_COPY_B2B, &seed, sizeof seed);
        }
        const p_bind_program bind = {&definition.program, 1 << COMPUTE};
        next = put(next, OP_BIND_PROGRAM, &bind, sizeof bind);
        const p_bind_buf output = {.stage = COMPUTE, .index = 0,
            .addr = pointer_table ? (uintptr_t)virtual.mem : target,
            .size = pointer_table ? sizeof target : sizeof samples};
        next = put(next, OP_BIND_SSBO, &output, sizeof output);
        const p_dispatch_ind indirect = {.ind = (uintptr_t)argument};
        next = put(next, OP_DISPATCH_IND, &indirect, sizeof indirect);
        put(next, OP_END, NULL, 0);
        uint64_t handle = (uint64_t)(uintptr_t)stream;
        uint64_t exact_before, exact_after;
        uint64_t before = vk_exec_pool_probe_generation(&exact_before);
        CHECK(b->fence_wait(b->submit(&handle, 1), UINT64_C(5000000000)), "ordered pooled indirect compute completed");
        b->guest_read(target, sizeof samples);
        memcpy(samples, (void *)(uintptr_t)target, sizeof samples);
        for (unsigned i = 0; i < SAMPLES; i++) {
            int red = i < SAMPLES / 2;
            CHECK(samples[i][0] == red && samples[i][1] == !red && samples[i][2] == 0 && samples[i][3] == 1,
                  "compute sample %u read %.3f/%.3f/%.3f/%.3f", i, samples[i][0], samples[i][1], samples[i][2], samples[i][3]);
        }
        uint64_t after = vk_exec_pool_probe_generation(&exact_after);
        CHECK(exact_after == exact_before + 1, "the real selected indirect dispatch emitted with its prepared grant");
        CHECK(after == before + 1, "the exact indirect dispatch bound its prepared set with one publication");
        if (pointer_table && !phase) {
            memset(destination, 0x5a, sizeof samples);
            b->guest_written((uintptr_t)destination, sizeof samples);
        }
    }
    if (pointer_table) {
        b->guest_read((uintptr_t)destination, sizeof samples);
        for (unsigned i = 0; i < sizeof samples; i++)
            CHECK(destination[i] == 0x5a, "remapped pointer reused original output byte %u", i);
        b->pool_fini(&virtual);
        b->pool_fini(&physical);
        puts("probe-vkexec: actual CPU-invisible pointer table and new virtual mapping selected different output buffers");
    }
'''+x[finish:]
s=s[:start]+x+s[end:]
s=once(s,'    int dispatch_only = dispatch_probe && !strcmp(dispatch_probe, "1");','''    int dispatch_only = dispatch_probe && !strcmp(dispatch_probe, "1");
    const char *pointer_probe = cfg_get("NX2NAVI_PROBE_DEVICE_POINTER_TABLE");
    int pointer_only = pointer_probe && !strcmp(pointer_probe, "1");''')
s=once(s,'    } else if (dispatch_only) {\n        bad = test_pool_dispatch(b, guest);','    } else if (dispatch_only || pointer_only) {\n        bad = test_pool_dispatch(b, guest, pointer_only);')
s=once(s,'    if (dispatch_only) {\n        printf("probe-vkexec: ordered pooled compute %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);','''    if (dispatch_only || pointer_only) {
        printf("probe-vkexec: ordered %s %s (%ld validation errors)\\n",
               pointer_only ? "device pointer table" : "pooled compute", bad || errors ? "FAILED" : "passed", errors);''')
(base/p).write_text(s)
(base/'native-probe.patch').write_bytes(''.join(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),'a/'+p.as_posix(),'b/'+p.as_posix())).encode())
