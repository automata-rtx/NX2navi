// Compile the fixed decisions made by vk_exec_draw.c bind_resources. Dynamic addresses, memory generations,
// texture freshness, descriptor reuse and resolver side effects are deliberately absent from this plan.
#include "vk_bind_plan.h"
#include "vk_exec.h"
#include <stddef.h>
#include <stdlib.h>

_Static_assert(sizeof(VkExec) < UINT32_MAX, "binding source offsets fit in 32 bits");

static int ubo_class(int32_t slot) {
    if (slot == 0) return VK_BP_C0;
    if (slot == 1) return VK_BP_C1;
    return slot >= 3 && slot < 21 ? VK_BP_USER_UBO : VK_BP_ZERO_UBO;
}

static int entry_init(VkBindPlanEntry *e, const VkPipeBinding *b) {
    // vk_exec_draw.c nvn_stage_of maps vertex to NVN stage 0 and fragment to stage 1. Compute can be remapped
    // dynamically by the mesh fallback, so it and task/mesh stages use the original executor.
    if (b->stage != GFX_STAGE_VS && b->stage != GFX_STAGE_FS) return 0;
    e->binding = b;
    e->count = b->count ? b->count : 1;
    e->nvn_stage = b->stage == GFX_STAGE_VS ? 0 : 1;
    e->source_offset = VK_BP_NO_SOURCE;
    e->source_stride = 0;
    e->slot = 0;
    if (b->kind == VK_PIPE_SUPPORT) {
        if (e->count != 1 || b->res || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) return 0;
        e->resolve_class = VK_BP_SUPPORT;
        return 1;
    }
    const GfxShaderRes *r = b->res;
    if (!r || r->pool) return 0;
    e->slot = r->slot;
    if (b->kind == GFX_RES_UBO) {
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) return 0;
        e->resolve_class = (uint8_t)ubo_class(e->slot);
        // A single class describes the whole binding; crossing c0/c1/user/zero boundaries falls back.
        for (uint32_t k = 1; k < e->count; k++)
            if (ubo_class(e->slot + (int32_t)k) != e->resolve_class) return 0;
        if (e->resolve_class == VK_BP_USER_UBO) {
            e->source_offset = (uint32_t)(offsetof(VkExec, ubo) + e->nvn_stage * sizeof(((VkExec *)0)->ubo[0]) +
                                         (uint32_t)(e->slot - 3) * sizeof(p_bind_buf));
            e->source_stride = sizeof(p_bind_buf);
        }
        return 1;
    }
    if (b->kind == GFX_RES_SSBO) {
        if (b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) return 0;
        e->resolve_class = VK_BP_SSBO;
        return 1;                      // ssbo_info owns all direct, indirect and writable address semantics
    }
    if (b->kind != GFX_RES_TEX && b->kind != GFX_RES_IMG) return 0;
    if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
        if ((b->kind == GFX_RES_TEX) != (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER)) return 0;
        e->resolve_class = VK_BP_TEXEL_ZERO;
        return 1;
    }
    int image = b->kind == GFX_RES_IMG;
    if (image ? b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
              : b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && b->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
        return 0;
    e->resolve_class = image ? VK_BP_IMAGE : VK_BP_TEXTURE;
    int32_t cap = image ? 32 : 128;
    int32_t end = e->slot + (int32_t)e->count;
    if (e->slot >= 0 && e->slot < cap) {
        if (end > cap) return 0;
        e->source_offset = (uint32_t)((image ? offsetof(VkExec, img) : offsetof(VkExec, tex)) +
                                     e->nvn_stage * (image ? sizeof(((VkExec *)0)->img[0]) : sizeof(((VkExec *)0)->tex[0])) +
                                     (uint32_t)e->slot * sizeof(uint64_t));
        e->source_stride = sizeof(uint64_t);
    } else if (e->slot < 0 && end > 0) return 0;
    // Entirely out-of-range handle arrays keep the original zero-handle resolution, without a source pointer.
    return 1;
}

VkBindPlan *vk_bind_plan_create(const VkPipeInfo *info) {
    if (!info || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || info->n_sets > 2 ||
        info->n_bindings > VK_BP_MAX_BINDINGS || (info->n_bindings && !info->bindings)) return NULL;
    uint32_t n_sets = info->n_sets ? info->n_sets : 1;
    VkBindPlan *p = calloc(1, sizeof *p + (size_t)info->n_bindings * sizeof *p->entries);
    if (!p) return NULL;
    p->info = info;
    p->n_sets = n_sets;
    p->n_bindings = info->n_bindings;
    p->simple_uniforms = 1;
    uint32_t next = 0;
    for (uint32_t s = 0; s < n_sets; s++) {
        VkBindPlanSet *set = &p->sets[s];
        set->binding_first = next;
        set->descriptor_first = p->n_desc;
        while (next < info->n_bindings && info->bindings[next].set == s) {
            const VkPipeBinding *b = &info->bindings[next];
            VkBindPlanEntry *e = &p->entries[next];
            if (next > set->binding_first && b->binding <= info->bindings[next - 1].binding) goto invalid;
            uint32_t count = b->count ? b->count : 1;
            if (count > VK_BP_MAX_DESCRIPTORS - p->n_desc || !entry_init(e, b)) goto invalid;
            e->first_descriptor = p->n_desc;
            p->n_desc += e->count;
            if (e->count != 1 || (e->resolve_class != VK_BP_SUPPORT && e->resolve_class != VK_BP_USER_UBO))
                p->simple_uniforms = 0;
            next++;
        }
        set->binding_end = next;
        set->descriptor_count = p->n_desc - set->descriptor_first;
        set->bytes = set->descriptor_count * (uint32_t)sizeof(VkDescSlot);
        if (next > set->binding_first && !info->tpl[s]) p->need_w = 1;
    }
    if (next != info->n_bindings) goto invalid;   // a set was absent, out of order or outside the ordinary interface
    return p;
invalid:
    free(p);
    return NULL;
}

void vk_bind_plan_destroy(VkBindPlan *plan) {
    free(plan);
}
