static void pinned_texel_bytes(void *context, uint64_t offset, uint64_t size) {
    (void)offset;
    *(uint64_t *)context += size;
}

// Real recorded descriptors provide the same pin identity to the clear and its later read after address replacement.
static int test_pinned_clear(const GfxBackend *b, uint8_t *guest) {
    enum { SIDE = 32, LAYERS = 2, LEVELS = 2, OUT_STRIDE = SIDE * SIDE * 4, PASSES = 6 };
    static _Alignas(16) NVNcommandBuffer command;
    static _Alignas(8) uint8_t control[PASSES][4096];
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xA00000,
                   .size = 0x100000, .game_mem = guest + 0xA00000};
    CHECK(b->pool_init(&pool, &pool), "pool_init of the pinned clear fixture");
    tex_t old, replacement;
    init_tex(&old, &pool, 0, NVN_FORMAT_RGBA8);
    old.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    old.d.width = old.d.height = SIDE;
    old.d.depth = LAYERS;
    old.d.levels = LEVELS;
    old.serial = nvn_new_serial();
    nvn_tex_layout(&old.d, &old.L);
    uint32_t input[SIDE * SIDE];
    for (unsigned lv = 0; lv < LEVELS; lv++) {
        unsigned side = SIDE >> lv;
        for (unsigned ly = 0; ly < LAYERS; ly++) {
            uint32_t value = 0xff403010u + lv * LAYERS + ly;
            for (unsigned i = 0; i < side * side; i++) input[i] = value;
            CHECK(!nvn_swizzle(&old.d, lv, ly, input, side * 4, old.mem), "swizzling pinned clear inputs");
        }
    }
    b->guest_written((uintptr_t)old.mem, old.L.size);
    uint8_t *output = pool.mem + 0x10000;
    const float red[4] = {1, 0, 0, 1};
    const float blue[4] = {0, 0, 1, 1}, yellow[4] = {1, 1, 0, 1};
    const view_t selected = {.set_levels = 1, .base_level = 1, .nlevels = 1,
                             .set_layers = 1, .min_layer = 1, .nlayers = 1};
    NVNcopyRegion region = {0, 0, 0, SIDE / 2, SIDE / 2, 1};
#define PC(proc, ...) pinned_clear_proc(nvnp_##proc, (const uint64_t[8]){(uintptr_t)&command, __VA_ARGS__})
    CHECK(PC(nvnCommandBufferInitialize, 0), "pinned clear command buffer initialization");
    PC(nvnCommandBufferAddCommandMemory, (uintptr_t)&pool, 0x20000, 0x4000);
    const tex_t *pin = NULL;
    VkImage original = VK_NULL_HANDLE;
    for (unsigned pass = 0; pass < PASSES; pass++) {
        PC(nvnCommandBufferAddControlMemory, (uintptr_t)control[pass], sizeof control[pass]);
        PC(nvnCommandBufferBeginRecording, 0);
        if (pass == 1 || pass == 2)
            PC(nvnCommandBufferClearTexture, (uintptr_t)&old, (uintptr_t)&selected, (uintptr_t)&region,
               (uintptr_t)red, pass == 1 ? 7 : 15);
        else if (pass == 3 || pass == 4) {
            if (pass == 3) {
                const tex_t *targets[] = {&old};
                const view_t *views[] = {&selected};
                PC(nvnCommandBufferSetRenderTargets, 1, (uintptr_t)targets, (uintptr_t)views, 0, 0);
            }
            // With no SetRenderTargets in pass 4, its command uses the exact target inherited across submissions.
            PC(nvnCommandBufferSetScissor, pass == 3 ? 4 : 6, pass == 3 ? 4 : 6, pass == 3 ? 8 : 4, pass == 3 ? 8 : 4);
            PC(nvnCommandBufferClearColor, 0, (uintptr_t)(pass == 3 ? blue : yellow), 15);
        }
        else for (unsigned lv = 0; lv < LEVELS; lv++) {
            for (unsigned ly = 0; ly < LAYERS; ly++) {
                view_t view = selected;
                view.base_level = lv;
                view.min_layer = ly;
                NVNcopyRegion all = {0, 0, 0, SIDE >> lv, SIDE >> lv, 1};
                PC(nvnCommandBufferCopyTextureToBuffer, (uintptr_t)&old, (uintptr_t)&view, (uintptr_t)&all,
                   (uintptr_t)(output + OUT_STRIDE * (lv * LAYERS + ly)), 0);
            }
        }
        if (pass == PASSES - 1) {
            PC(nvnCommandBufferSetScissor, 0, 0, 1 << 20, 1 << 20);
            PC(nvnCommandBufferSetRenderTargets, 0, 0, 0, 0, 0);
        }
        uint64_t handle = PC(nvnCommandBufferEndRecording, 0);
        CHECK(handle, "pinned clear pass %u recording", pass);
        if (pass == 1 || pass == 2) {
            const op_hdr *op = nvn_op_next(nvn_op_first(handle));
            CHECK(op->op == OP_CLEAR_TEX, "pinned clear operation kind");
            const tex_t *identity = ((const p_clear_tex *)nvn_op_payload(op))->tex;
            if (!pin) pin = identity;
            CHECK(identity == pin, "clear recordings share the actual texture pin");
        }
        uint64_t fence = b->submit(&handle, 1);
        CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "pinned clear pass %u completion", pass);
        if (pass == 0) {
            const VkTexImage *image = vk_texture_get(&old);
            CHECK(image && image->image, "pinned clear initial source residency");
            original = image->image;
        } else if (pass == 1) {
            const VkTexImage *image = vk_texture_get(&old);
            CHECK(image && image->image == original && !nvn_texture_pin_attachment(pin),
                  "unsupported mask must leave the immutable image and pin untouched");
        } else if (pass == 2) {
            CHECK(nvn_texture_pin_attachment(pin), "ordinary immutable clear actually took the pinned COW route");
            const VkTexImage *version = vk_texture_get(pin);
            CHECK(version && version->image != original, "clear published a distinct captured native image");
            VkImage image = version->image;
            replacement = old;
            replacement.serial = nvn_new_serial();
            for (unsigned i = 0; i < (SIDE / 2) * (SIDE / 2); i++) input[i] = 0xff00ff00u;
            b->write_texels(&replacement, &selected, &region, (const uint8_t *)input, SIDE * 2, SIDE * SIDE);
            const VkTexImage *retained = vk_texture_get(pin);
            CHECK(retained && retained->image == image, "old serial %llu lost its retained native image %#llx (now %#llx)",
                  (unsigned long long)old.serial, (unsigned long long)(uintptr_t)image,
                  (unsigned long long)(uintptr_t)(retained ? retained->image : VK_NULL_HANDLE));
            uint64_t texel_bytes = 0;
            for (unsigned lv = 0; lv < LEVELS; lv++) {
                unsigned side = SIDE >> lv;
                for (unsigned ly = 0; ly < LAYERS; ly++) {
                    view_t view = selected;
                    view.base_level = lv;
                    view.min_layer = ly;
                    NVNcopyRegion all = {0, 0, 0, side, side, 1};
                    CHECK(!nvn_texels_box_ranges(&old.d, lv, ly, 0, 0, 0, side * 4, side,
                                                pinned_texel_bytes, &texel_bytes), "enumerate actual texture bytes");
                    memset(input, 0, sizeof input);
                    b->read_texels(&replacement, &view, &all, (uint8_t *)input, side * 4, side * side * 4);
                    uint32_t expected = lv == 1 && ly == 1 ? 0xff00ff00u : 0xff403010u + lv * LAYERS + ly;
                    for (unsigned i = 0; i < side * side; i++)
                        CHECK(input[i] == expected, "partial replacement level %u layer %u pixel %u read %#x expected %#x",
                              lv, ly, i, input[i], expected);
                }
            }
            const VkTexImage *partial = vk_texture_get(&replacement);
            CHECK(texel_bytes <= old.L.size, "layout texels exceed total backing");
            printf("probe-vkexec: partial replacement public texels passed, native projection %s, %llu layout padding bytes\n",
                   partial && partial->image ? "ready" : "blocked", (unsigned long long)(old.L.size - texel_bytes));
            // Initialize the entire replacement backing, including padding, for the independent native image test.
            memset(replacement.mem, 0x5a, replacement.L.size);
            for (unsigned lv = 0; lv < LEVELS; lv++) {
                unsigned side = SIDE >> lv;
                for (unsigned ly = 0; ly < LAYERS; ly++) {
                    uint32_t value = lv == 1 && ly == 1 ? 0xff00ff00u : 0xff604020u + lv * LAYERS + ly;
                    for (unsigned i = 0; i < side * side; i++) input[i] = value;
                    CHECK(!nvn_swizzle(&replacement.d, lv, ly, input, side * 4, replacement.mem),
                          "swizzle fully initialized replacement level %u layer %u", lv, ly);
                }
            }
            b->guest_written((uintptr_t)replacement.mem, replacement.L.size);
            const VkTexImage *next = vk_texture_get(&replacement);
            CHECK(next && next->image, "fully initialized replacement serial %llu did not resolve a native image",
                  (unsigned long long)replacement.serial);
            CHECK(next->image != image, "replacement serial %llu reused still-held native image %#llx",
                  (unsigned long long)replacement.serial, (unsigned long long)(uintptr_t)image);
        }
    }
    for (unsigned lv = 0; lv < LEVELS; lv++) {
        unsigned side = SIDE >> lv;
        for (unsigned ly = 0; ly < LAYERS; ly++) {
            const uint32_t *pixels = (const void *)(output + OUT_STRIDE * (lv * LAYERS + ly));
            for (unsigned i = 0; i < side * side; i++) {
                uint32_t value = 0xff403010u + lv * LAYERS + ly;
                if (lv == 1 && ly == 1) {
                    unsigned x = i % side, y = i / side;
                    value = 0xff0000ffu;
                    if (x >= 4 && x < 12 && y >= 4 && y < 12) value = 0xffff0000u;
                    if (x >= 6 && x < 10 && y >= 6 && y < 10) value = 0xff00ffffu;
                }
                CHECK(pixels[i] == value, "pinned clear level %u layer %u pixel %u read %#x expected %#x",
                      lv, ly, i, pixels[i], value);
            }
        }
    }
    for (unsigned lv = 0; lv < LEVELS; lv++) {
        unsigned side = SIDE >> lv;
        for (unsigned ly = 0; ly < LAYERS; ly++) {
            view_t view = selected;
            view.base_level = lv;
            view.min_layer = ly;
            NVNcopyRegion all = {0, 0, 0, side, side, 1};
            memset(input, 0, sizeof input);
            CHECK(vk_texture_read_image(&replacement, &view, &all, (uint8_t *)input, side * 4, side * side * 4),
                  "native transfer from replacement level %u layer %u", lv, ly);
            uint32_t expected = lv == 1 && ly == 1 ? 0xff00ff00u : 0xff604020u + lv * LAYERS + ly;
            for (unsigned i = 0; i < side * side; i++)
                CHECK(input[i] == expected, "replacement level %u layer %u native pixel %u read %#x expected %#x",
                      lv, ly, i, input[i], expected);
        }
    }
    for (unsigned p = 0; p < PASSES; p++) PC(nvnCommandBufferAddControlMemory, (uintptr_t)control[p], sizeof control[p]);
    PC(nvnCommandBufferFinalize, 0);
#undef PC
    b->pool_fini(&pool);
    printf("probe-vkexec: pinned clear and inherited render target preserved old native pixels through same-address replacement\n");
    return 0;
}

