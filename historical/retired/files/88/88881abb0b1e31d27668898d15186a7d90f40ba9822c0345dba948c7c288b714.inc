// Insert with the existing focused replay shaders/helpers in the save-free Vulkan driver.
static int focused_inline_uniform(const GfxBackend *b, pool_t *input, pool_t *output) {
    FocusedReplayProgram program = {0};
    if (focused_replay_program(&program)) return 1;
    tex_t target;
    init_tex(&target, output, 0, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = FOCUS_W;
    target.d.height = FOCUS_H;
    nvn_tex_layout(&target.d, &target.L);
    uint8_t *const original = input->mem + FOCUS_UBO_OLD;
    uint8_t *const before = output->mem + 0x30000;
    uint8_t *const after = output->mem + 0x40000;
    memset(original, 0, FOCUS_UBO_BYTES);
    // The selected shader reads red at 32, green at the untouched last dword, and blue from an independent SSBO.
    const uint32_t one = 1;
    memcpy(original + FOCUS_UBO_BYTES - sizeof(one), &one, sizeof(one));
    memset(input->mem + FOCUS_STORAGE, 0, 16);
    memcpy(input->mem + FOCUS_STORAGE, &one, sizeof(one));
    memset(before, 0xd4, FOCUS_REPORT);
    memset(after, 0xd4, FOCUS_REPORT);
    b->guest_written((uintptr_t)original, FOCUS_UBO_BYTES);
    b->guest_written((uintptr_t)(input->mem + FOCUS_STORAGE), 16);
    b->guest_written((uintptr_t)before, FOCUS_REPORT);
    b->guest_written((uintptr_t)after, FOCUS_REPORT);
    CHECK(vk_mem_mirror_probe((uintptr_t)original), "exact original uniform mirror exists");
    unsigned queue = 0;
    FocusedReplayRecording recording = {0};
    if (focused_replay_record_begin(&recording, input, 0)) return 1;
    focused_replay_bind(&recording, &program.program, &target, input->mem, FOCUS_UBO_OLD);
    focused_replay_draw(&recording, &target, before);
    uint32_t bytes[16] = {1};
    Cpu cpu = {.x = {(uintptr_t)&recording.cmd, (uintptr_t)original, FOCUS_UBO_BYTES, 32, sizeof(bytes), (uintptr_t)bytes}};
    nvnp_nvnCommandBufferUpdateUniformBuffer(&cpu);
    bytes[0] = 0; // The command keeps its authored update, regardless of later caller storage.
    focused_replay_draw(&recording, &target, after);
    const uint64_t handle = focused_replay_record_end(&recording);
    const uint64_t fence = focused_replay_submit(b, handle, (uintptr_t)&queue);
    CHECK(handle && fence && b->fence_wait(fence, UINT64_C(5000000000)), "real update then original UBO read completed");
    b->guest_read((uintptr_t)before, FOCUS_REPORT);
    b->guest_read((uintptr_t)after, FOCUS_REPORT);
    if (focused_replay_report(before, FOCUS_CYAN, 0) || focused_replay_report(after, UINT32_C(0xffffffff), 0)) return 1;
    printf("focused-inline-uniform: completed scene=%llu update_offset=32 update_bytes=64 guarded_bytes=%u\n",
           (unsigned long long)fence, 2 * FOCUS_REPORT);
    focused_replay_record_finish(&recording);
    return 0;
}
