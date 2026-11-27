// Offline contract fixture. The real recipe compiler and ordered registry supply classification and
// authorization. Descriptor-owner retention and emission are deliberately local to this fixture.
#include "vk_bind_recipe.h"
#include "resource_core_registry.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    RcRegistryHandle resource;
    RcRegistryReadObservation prior;
    VkDescriptorBufferInfo buffer;
    unsigned refs;
} ExactInput;

typedef struct {
    RcRegistryPosition position;
    VkDescriptorBufferInfo buffers[2];
    uint64_t image_owner;
    unsigned acquired, image_checks, publications;
} Packet;

static int assemble(RcRegistry *registry, const VkBindRecipe *recipe, RcRegistryPosition at,
                    ExactInput *inputs, RcRegistryHandle image, uint64_t image_owner, Packet *packet) {
    Packet staged = {.position = at};
    for (uint32_t i = 0; i < recipe->n_ops; ++i) {
        const VkBindRecipeOp *op = &recipe->op[i];
        const VkBindRecipeInput *in = &recipe->input[op->first];
        if (op->stable && (in->reuse == VK_BR_UNIFORM || in->reuse == VK_BR_STORAGE)) {
            ExactInput *input = &inputs[staged.acquired];
            RcRegistryReadObservation actual;
            // Classification alone is insufficient. Keep the captured buffer only if its exact
            // original permission renews to this draw position.
            if (rc_registry_read_renew(registry, &input->prior, 1, at, &actual) != RC_REGISTRY_OK) goto unwind;
            assert(actual.handle.id == input->resource.id && !rc_registry_position_compare(actual.position, at));
            input->refs++;
            staged.buffers[staged.acquired++] = input->buffer;
        } else {
            assert(op->kind == VK_BR_IMAGE && in->reuse == VK_BR_ALWAYS);
            RcRegistryReadObservation actual;
            staged.image_checks++;
            if (rc_registry_observe_at(registry, image, 1, at, &actual) != RC_REGISTRY_OK) goto unwind;
            staged.image_owner = image_owner;
        }
    }
    staged.publications = packet->publications + 1;
    *packet = staged;
    return 1;
unwind:
    while (staged.acquired) inputs[--staged.acquired].refs--;
    return 0;
}

int main(void) {
    const uint64_t ubo = 0x10000, ssbo = 0x12000, image_addr = 0x14000;
    const RcSourceRange image_range = {1, image_addr, 64};
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){32, 32, 4});
    assert(registry);
    ExactInput inputs[2] = {{.buffer = {(VkBuffer)(uintptr_t)111, 16, 64}},
                            {.buffer = {(VkBuffer)(uintptr_t)222, 32, 64}}};
    RcRegistryHandle image;
    assert(rc_registry_register(registry, 1, 101, (RcSourceRange){1, ubo, 64}, 0, &inputs[0].resource) == RC_REGISTRY_OK);
    assert(rc_registry_register(registry, 2, 102, (RcSourceRange){1, ssbo, 64}, 0, &inputs[1].resource) == RC_REGISTRY_OK);
    assert(rc_registry_register(registry, 3, 103, image_range, 0, &image) == RC_REGISTRY_OK);
    GfxShaderRes u = {.slot = 3}, s = {.cbuf_slot = 0, .handle = 0x510 / 4}, i = {.slot = 3, .flags = 1};
    VkPipeBinding bindings[] = {
        {.binding = 0, .set = 0, .stage = GFX_STAGE_FS, .kind = GFX_RES_UBO,
            .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &u},
        {.binding = 1, .set = 0, .stage = GFX_STAGE_FS, .kind = GFX_RES_SSBO,
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .res = &s},
        {.binding = 0, .set = 1, .stage = GFX_STAGE_FS, .kind = GFX_RES_IMG,
            .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .res = &i},
    };
    VkPipeInfo pipe = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_bindings = 3,
        .n_sets = 2, .bindings = bindings};
    VkBindRecipe *recipe = vk_bind_recipe_create(&pipe, 0);
    assert(recipe && recipe->input[0].reuse == VK_BR_UNIFORM && recipe->input[1].reuse == VK_BR_STORAGE);
    assert(!recipe->op[2].stable && recipe->input[2].reuse == VK_BR_ALWAYS);
    RcRegistryPosition original = {1, 2}, later = {1, 6};
    RcRegistryWrite writer;
    assert(rc_registry_write_begin_at(registry, image_range, RC_REGISTRY_IMAGE,
        (RcRegistryPosition){1, 5}, &writer) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, original) == RC_REGISTRY_OK);
    for (uint32_t k = 0; k < 2; ++k)
        assert(rc_registry_observe_at(registry, inputs[k].resource, 1, original, &inputs[k].prior) == RC_REGISTRY_OK);
    Packet first = {0};
    assert(assemble(registry, recipe, original, inputs, image, 30, &first));
    assert(first.publications == 1 && first.image_owner == 30 && first.image_checks == 1);
    assert(inputs[0].refs == 1 && inputs[1].refs == 1);

    assert(rc_registry_declare_through(registry, later) == RC_REGISTRY_OK);
    Packet second = {0};
    assert(!assemble(registry, recipe, later, inputs, image, 41, &second));
    assert(second.publications == 0 && first.image_owner == 30);
    assert(inputs[0].refs == 1 && inputs[1].refs == 1);
    assert(rc_registry_write_cancel(registry, writer) == RC_REGISTRY_OK);
    assert(assemble(registry, recipe, later, inputs, image, 41, &second));
    assert(second.publications == 1 && second.image_owner == 41 && second.image_checks == 1);
    assert(first.buffers[0].buffer == second.buffers[0].buffer && first.buffers[1].buffer == second.buffers[1].buffer);
    assert(!rc_registry_position_compare(second.position, later) && inputs[0].refs == 2 && inputs[1].refs == 2);
    assert(first.image_owner == 30);
    rc_registry_destroy(registry);
    free(recipe);
    puts("PASS: mixed compiled UBO/SSBO and ordered image preserve position, prior owner and all-or-nothing publication");
}
