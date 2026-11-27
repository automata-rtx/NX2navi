#include "vk_bind_recipe.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

const VkTexImage *vk_dlaa_swap_img;
static int read_possible;
static int vk_native_output_read_possible(void) { return read_possible; }
#include "native-output-select-under-test.h"

static unsigned legacy_gate(const VkExec *ex, const VkPipeInfo *info) {
    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return VN_READ_LAYOUT;
    if (ex->nfbl) return VN_READ_FEEDBACK;
    if (ex->tonemap_extent.width) return VN_READ_TONEMAP;
    if (vk_dlaa_swap_img) return VN_READ_SUBSTITUTION;
    if (!read_possible) return VN_READ_NO_OUTPUT;
    for (uint32_t i = 0; i < info->n_bindings; ++i)
        if (vk_bind_recipe_native_output_binding(&info->bindings[i])) return VN_READ_READY;
    return VN_READ_LAYOUT;
}

static void check(const VkPipeInfo *info, const VkBindRecipe *recipe) {
    VkExec ex = {0};
    for (unsigned mask = 0; mask < 16; ++mask) {
        ex.nfbl = mask & 1;
        ex.tonemap_extent.width = mask & 2;
        static const VkTexImage alternate;
        vk_dlaa_swap_img = mask & 4 ? &alternate : NULL;
        read_possible = mask & 8;
        assert(native_output_read_path(&ex, info, recipe) == legacy_gate(&ex, info));
        assert(native_output_read_path(&ex, info, NULL) == legacy_gate(&ex, info));
    }
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        assert(native_output_read_matches(info, recipe, b) == vk_bind_recipe_native_output_binding(b));
        assert(native_output_read_matches(info, NULL, b) == vk_bind_recipe_native_output_binding(b));
    }
}

int main(void) {
    GfxShaderRes res = {.type = 3, .slot = 8};
    VkPipeBinding bindings[] = {
        {.stage = GFX_STAGE_VS, .binding = 2, .kind = GFX_RES_TEX,
         .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .res = &res},
        {.stage = GFX_STAGE_FS, .set = 1, .binding = 5, .kind = GFX_RES_TEX,
         .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .res = &res},
    };
    VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_bindings = 2, .n_sets = 2, .bindings = bindings};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->native_output_op == 2);
    check(&info, recipe);
    VkPipeBinding variant_bindings[] = {bindings[0], bindings[1]};
    VkPipeInfo variant = info;
    variant.bindings = variant_bindings;
    check(&variant, recipe);
    free(recipe);

    for (unsigned changed = 0; changed < 7; ++changed) {
        res = (GfxShaderRes){.type = 3, .slot = 8};
        bindings[1] = variant_bindings[1];
        switch (changed) {
            case 0: bindings[1].count = 2; break;
            case 1: bindings[1].stage = GFX_STAGE_VS; break;
            case 2: bindings[1].binding = 6; break;
            case 3: res.slot = 128; break;
            case 4: res.pool = 1; break;
            case 5: res.type = 0x103; break;
            case 6: bindings[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; break;
        }
        recipe = vk_bind_recipe_create(&info, 0);
        assert(recipe && !recipe->native_output_op);
        check(&info, recipe);
        free(recipe);
    }
    res = (GfxShaderRes){.type = 3, .slot = 8};
    bindings[1] = variant_bindings[1];
    bindings[0] = bindings[1];
    assert(!vk_bind_recipe_create(&info, 0));
    check(&info, NULL);
    puts("Native output member matched the production reference gate and descriptor selection.");
}
