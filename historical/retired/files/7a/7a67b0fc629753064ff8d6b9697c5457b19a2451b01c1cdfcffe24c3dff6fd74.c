static void release(DeviceStoragePointer **p,uint32_t *count){
    for (uint32_t i=0;i<*count;i++){
        vk_mem_span_capture_release(&(*p)[i].capture);
        vk_mem_span_capture_release(&(*p)[i].output.native);
        free((*p)[i].ranges);
    }
    free(*p);*p=NULL;*count=0;
}
int main(void) {
    VkExec ex={0};
    const GfxShaderRes vs={1,1,0,3}, fs={9,1,1,3};
    const GfxShader selected_vs={&vs,1},selected_fs={&fs,1};
    RcRegistryPosition read={3,8};
    DeviceStoragePointer *inputs=NULL;
    uint32_t count=0;
    ex.ssbo[NVN_STAGE_VS][3]=(p_bind_buf){guest_gpu_window+0x100,16};
    ex.ssbo[NVN_STAGE_FS][3]=(p_bind_buf){guest_gpu_window+0x200,24};
    assert(device_shader_pointers_prepare(&ex,&selected_vs,NVN_STAGE_VS,read,&inputs,&count,0,1)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(!inputs&&!count&&!sources&&!copies);
    assert(device_shader_pointers_prepare(&ex,&selected_vs,NVN_STAGE_VS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_READY);
    assert(device_shader_pointers_prepare(&ex,&selected_fs,NVN_STAGE_FS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_READY);
    assert(count==2&&sources==2&&copies==2&&targets==2);
    assert(inputs[0].value==0x4100&&inputs[1].value==0x4208&&inputs[0].output.span.address!=inputs[1].output.span.address);
    assert(device_shader_pointers_prepare(&ex,&selected_fs,NVN_STAGE_FS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_READY);
    assert(copies==2);
    ex.ssbo[NVN_STAGE_FS][3].addr+=16;
    assert(device_shader_pointers_prepare(&ex,&selected_fs,NVN_STAGE_FS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_INVALIDATED);
    assert(copies==2);
    release(&inputs,&count);
    assert(releases==4);
    output_supported=0;
    assert(device_shader_pointers_prepare(&ex,&selected_fs,NVN_STAGE_FS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_UNAVAILABLE);
    assert(count==0&&releases==5&&copies==3);
    release(&inputs,&count);
    lost=1;
    assert(device_shader_pointers_prepare(&ex,&selected_vs,NVN_STAGE_VS,read,&inputs,&count,1,1)==VK_EXEC_GRAPHICS_STOPPED);
    assert(count==0&&releases==6&&copies==4);
    release(&inputs,&count);
    puts("graphics device pointer preparation: worker park, exact distinct stage receipts, reuse, remap, output refusal and stop passed");
}
