static int task_pointer_draw_part(const GfxBackend *b, uint8_t *guest, pool_t *pool, tex_t *color) {
    const GfxShader *ts=gfx_shader_own(meshfb_task_pointer_probe_task_spv,sizeof meshfb_task_pointer_probe_task_spv/4,
        "{\"key\":\"probe-task-pointer-write\",\"stage\":\"ts\",\"cbufs\":[{\"binding\":1,\"slot\":3}],"
        "\"sbufs\":[{\"binding\":2,\"slot\":0,\"cb_slot\":0,\"cb_offset\":416,\"flags\":1}]}");
    const GfxShader *ms=gfx_shader_own(meshfb_task_pointer_probe_mesh_spv,sizeof meshfb_task_pointer_probe_mesh_spv/4,
        "{\"key\":\"probe-task-pointer-read\",\"stage\":\"ms\",\"cbufs\":[{\"binding\":1,\"slot\":3}],"
        "\"sbufs\":[{\"binding\":2,\"slot\":0,\"cb_slot\":0,\"cb_offset\":480,\"flags\":0,\"ptr\":0}]}");
    const GfxShader *fs=gfx_shader_own(meshfb_probe_f_spv,sizeof meshfb_probe_f_spv/4,RES_FS);
    CHECK(ts && ms && fs && gfx_shader_write_inventory_complete(ts) && gfx_shader_write_inventory_complete(ms),
          "own actual transformed pointer writer and reader shaders");
    const MeshDraw draw={make_prog(ms,ts,fs),10,0,{8,5},{1,1,1,1}};
    pool_t device={.magic=NVN_POOL_MAGIC,.flags=0x189,.mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE,
                   .game_mem=guest+0xa00000,.size=0x30000};
    CHECK(b->pool_init(&device,&device),"create device pointer table and two device color sources");
    const uint64_t table=(uintptr_t)device.mem, target[2]={table+0x10000,table+0x20000};
    const uint32_t expected[2]={0xff0000ff,0xff00ff00};
    uint8_t *stage=pool->mem+0xb0000;
    uint64_t address=(uintptr_t)stage;
    uint32_t colors[2][4]={{expected[0],0,0,0},{expected[1],0,0,0}};
    memcpy(stage+0x10,colors,sizeof colors);
    b->guest_written(address+0x10,sizeof colors);
    static uint32_t picture[TEX_W*TEX_H];
    const uint32_t before=vk_exec_probe_mfb_pointer_phases();
    uint32_t rendered=0;
    for (unsigned i=0;i<2;++i) {
        uint64_t seed[2]={target[1-i],0};
        memcpy(stage,seed,sizeof seed);
        b->guest_written(address,sizeof seed);
        const MeshPointerProbe pointer={.table=table,.selected=target[i],.verify=address+0x40,
            .seed={{address,table,sizeof seed},{address+0x10,target[0],16},{address+0x20,target[1],16}}};
        const MeshStorageProbe inputs={.pointer=&pointer};
        if (draw_picture(b,pool,color,&draw,1,picture,0,&inputs)) return 1;
        uint64_t actual;
        memcpy(&actual,stage+0x40,sizeof actual);
        CHECK(actual==target[i],"round %u transformed task wrote device table %#llx expected %#llx",i,
              (unsigned long long)actual,(unsigned long long)target[i]);
        CHECK(vk_exec_probe_mfb_pointer_phases()==before+i+1,"round %u used one actual task-prefix pointer readback",i);
        unsigned pixels=0;
        for (unsigned j=0;j<TEX_W*TEX_H;++j) if (picture[j]!=picture[0]) {
            CHECK(picture[j]==expected[i],"round %u transformed mesh pixel %u is %08x, expected %08x",i,j,picture[j],expected[i]);
            ++pixels;
        }
        CHECK(pixels>TEX_W*TEX_H/20,"round %u drew only %u pixels",i,pixels);
        rendered+=pixels;
    }
    printf("probe-meshfb: two actual task-written device pointers selected %u exact mesh pixels through two completed private phases\n",rendered);
    b->pool_fini(&device);
    return 0;
}

