// The source and destination cross different mapping boundaries. Stop at a real source hole without touching the tail.
static int test_segmented_buffer_transfer(const GfxBackend *b, uint8_t *guest) {
    enum { PAGE = 0x10000 };
    const uint64_t a = RT_GPU_VA_BASE, c = a + 4*PAGE, sv = c + 4*PAGE, dv = sv + 3*PAGE;
    pool_t physical[2] = {
        {.magic=NVN_POOL_MAGIC, .flags=0x189, .mem=(uint8_t *)(uintptr_t)a, .size=4*PAGE, .game_mem=guest+0xA00000},
        {.magic=NVN_POOL_MAGIC, .flags=0x189, .mem=(uint8_t *)(uintptr_t)c, .size=4*PAGE, .game_mem=guest+0xB00000},
    };
    pool_t windows[2] = {
        {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .mem=(uint8_t *)(uintptr_t)sv, .size=3*PAGE, .span=3*PAGE},
        {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .mem=(uint8_t *)(uintptr_t)dv, .size=3*PAGE, .span=3*PAGE},
    };
    pool_t cpu = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0xC00000, .size=0x100000, .game_mem=guest+0xC00000};
    CHECK(b->pool_init(&cpu,&cpu), "imported transfer result pool");
    for (int i=0;i<2;i++) {
        CHECK(b->pool_init(&physical[i],&physical[i]), "physical transfer pool %d", i);
        CHECK(b->pool_init(&windows[i],&windows[i]), "virtual transfer window %d", i);
    }
    if (vk_mirror_on) CHECK(vk_mem_mirror_probe((uintptr_t)cpu.mem), "installed transfer result mirror");
    const NVNmemoryPool *pa = (const NVNmemoryPool *)(const void *)&physical[0];
    const NVNmemoryPool *pc = (const NVNmemoryPool *)(const void *)&physical[1];
    const nvn_mapping_t source[] = {{pa,0,0,PAGE},{pc,0,PAGE,PAGE}};
    const nvn_mapping_t destination[] = {{pa,2*PAGE,0,PAGE},{pc,2*PAGE,PAGE,PAGE},{pa,3*PAGE,2*PAGE,PAGE}};
    CHECK(b->pool_map_virtual(&windows[0],2,source) && b->pool_map_virtual(&windows[1],3,destination),
          "segmented source and destination virtual mappings");

    _Alignas(8) uint8_t stream[4096];
    uint8_t *p = put(stream,OP_BEGIN,NULL,0);
    const p_clear_buf initial[] = {{a,PAGE,0x11111111,0},{c,PAGE,0x22222222,0},
        {a+2*PAGE,2*PAGE,0xa5a5a5a5,0},{c+2*PAGE,2*PAGE,0xa5a5a5a5,0}};
    for (unsigned i=0;i<sizeof initial/sizeof initial[0];i++) p=put(p,OP_CLEAR_BUF,&initial[i],sizeof initial[i]);
    CHECK(xf_submit(b,stream,p), "seed exact physical transfer bytes");

    vk_exec_buffer_transfer_probe_arm(1);
    p = put(stream,OP_BEGIN,NULL,0);
    const p_copy_b2b segmented = {sv+PAGE-32,dv+PAGE-16,PAGE+80};
    p = put(p,OP_COPY_B2B,&segmented,sizeof segmented);
    CHECK(xf_submit(b,stream,p), "segmented copy and bounded hole tail");
    VkBufferTransferProbeStats stats=vk_exec_buffer_transfer_probe_stats();
    CHECK(stats.copies==1 && stats.clears==0 && stats.legs==4 && stats.bytes==PAGE+32 && stats.partial==1,
          "segmented copy recorded %llu copies and %llu legs across %llu bytes with %llu partial tails",
          (unsigned long long)stats.copies,(unsigned long long)stats.legs,(unsigned long long)stats.bytes,
          (unsigned long long)stats.partial);

    uint8_t *out=cpu.mem;
    uint64_t result=(uintptr_t)out;
    const p_copy_b2b observe[] = {{a+3*PAGE-20,result,20},{c+2*PAGE,result+20,PAGE},
        {a+3*PAGE,result+PAGE+20,64}};
    p=put(stream,OP_BEGIN,NULL,0);
    for (unsigned i=0;i<sizeof observe/sizeof observe[0];i++) p=put(p,OP_COPY_B2B,&observe[i],sizeof observe[i]);
    CHECK(xf_submit(b,stream,p), "read segmented output by its physical aliases");
    b->guest_read(result,PAGE+84);
    for (unsigned i=0;i<PAGE+84;i++) {
        uint8_t expected=i<4 || i>=PAGE+36 ? 0xa5 : i<36 ? 0x11 : 0x22;
        CHECK(out[i]==expected,"segmented output byte %#x was %#x, expected %#x",i,out[i],expected);
    }

    // The next clear reaches the replacement physical page, while its former provider and neighbors remain intact.
    const nvn_mapping_t remap = {pc,3*PAGE,PAGE,PAGE};
    CHECK(b->pool_map_virtual(&windows[1],1,&remap), "replace one virtual destination mapping");
    vk_exec_buffer_transfer_probe_arm(1);
    p=put(stream,OP_BEGIN,NULL,0);
    const p_clear_buf split={dv+PAGE-16,32,0x33333333,0};
    const p_clear_buf mirror={result+2*PAGE,32,0x44444444,0};
    p=put(p,OP_CLEAR_BUF,&split,sizeof split);
    p=put(p,OP_CLEAR_BUF,&mirror,sizeof mirror);
    CHECK(xf_submit(b,stream,p), "clear across remapped pages and into the CPU-visible destination");
    stats=vk_exec_buffer_transfer_probe_stats();
    CHECK(stats.clears==2 && stats.legs==3 && stats.bytes==64 && stats.partial==0 &&
          stats.mirror_twin==(uint64_t)(vk_mirror_on!=0), "typed clear vectors and mirror twin emission");
    p=put(stream,OP_BEGIN,NULL,0);
    const p_copy_b2b replaced[]={{a+3*PAGE-20,result,20},{c+2*PAGE,result+20,32},
        {c+3*PAGE,result+52,32}};
    for (unsigned i=0;i<sizeof replaced/sizeof replaced[0];i++) p=put(p,OP_COPY_B2B,&replaced[i],sizeof replaced[i]);
    CHECK(xf_submit(b,stream,p), "read previous and replacement physical destinations");
    b->guest_read(result,84);
    b->guest_read(result+2*PAGE,32);
    for (unsigned i=0;i<84;i++) {
        uint8_t expected=i<4 || i>=68 ? 0xa5 : i<20 || i>=52 ? 0x33 : i<36 ? 0x11 : 0x22;
        CHECK(out[i]==expected,"remapped output byte %#x was %#x, expected %#x",i,out[i],expected);
    }
    for (unsigned i=0;i<32;i++) CHECK(out[2*PAGE+i]==0x44,"CPU-visible clear byte %u",i);
    vk_exec_buffer_transfer_probe_arm(0);
    for (int i=0;i<2;i++) b->pool_fini(&windows[i]);
    for (int i=0;i<2;i++) b->pool_fini(&physical[i]);
    b->pool_fini(&cpu);
    printf("probe-vkexec: retained copy legs 4, exact bytes %u, untouched hole tail 48, remapped clear legs 2, mirror twin %llu\n",
           (unsigned)(PAGE+32),(unsigned long long)stats.mirror_twin);
    return 0;
}

