// Synthetic layout and source-address checks. No Vulkan device, shaders or game data are used.
#include "vk_bind_plan.h"
#include "vk_exec.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, message) do { if (!(c)) { fprintf(stderr, "bind_plan: %s\n", message); failures++; } } while (0)

static VkPipeBinding binding(uint16_t index, int kind, int stage, uint32_t set, uint16_t count, GfxShaderRes *r) {
    VkDescriptorType type = kind == GFX_RES_SSBO ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                          : kind == GFX_RES_TEX ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                          : kind == GFX_RES_IMG ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    return (VkPipeBinding){.binding=index, .stage=(uint8_t)stage, .kind=(uint8_t)kind, .type=type,
                           .count=count, .res=r, .set=(uint8_t)set};
}

static void compare(const VkPipeInfo *info, const VkBindPlan *p) {
    CHECK(p != NULL, "supported layout rejected");
    if (!p) return;
    CHECK(p->info == info && p->n_bindings == info->n_bindings, "owner or binding count changed");
    uint32_t nsets = info->n_sets ? info->n_sets : 1, i = 0, nd = 0;
    int need_w = 0, simple = 1;
    VkExec state = {0};
    CHECK(p->n_sets == nsets, "set count");
    for (uint32_t s = 0; s < nsets; s++) {
        const VkBindPlanSet *set = &p->sets[s];
        CHECK(set->binding_first == i && set->descriptor_first == nd, "set starts");
        uint32_t first = i, dfirst = nd;
        while (i < info->n_bindings && info->bindings[i].set == s) {
            const VkPipeBinding *b = &info->bindings[i];
            const VkBindPlanEntry *e = &p->entries[i];
            uint32_t count = b->count ? b->count : 1;
            int stage = b->stage == GFX_STAGE_FS ? 1 : 0;
            CHECK(e->binding == b && e->first_descriptor == nd && e->count == count, "descriptor span");
            CHECK(e->nvn_stage == stage, "NVN stage mapping");
            if (count != 1 || (b->kind != VK_PIPE_SUPPORT &&
                !(b->kind == GFX_RES_UBO && b->res->slot >= 3 && b->res->slot < 21))) simple = 0;
            for (uint32_t k = 0; k < count; k++) {
                const void *expected = NULL;
                int slot = b->res ? b->res->slot + (int)k : 0;
                if (b->kind == GFX_RES_UBO && slot >= 3 && slot < 21) expected = &state.ubo[stage][slot-3];
                if (b->kind == GFX_RES_TEX && slot >= 0 && slot < 128 &&
                    b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) expected = &state.tex[stage][slot];
                if (b->kind == GFX_RES_IMG && slot >= 0 && slot < 32 &&
                    b->type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) expected = &state.img[stage][slot];
                if (expected) CHECK((const char *)&state + e->source_offset + k * e->source_stride == expected,
                                    "precompiled source differs from direct indexing");
                else CHECK(e->source_offset == VK_BP_NO_SOURCE && !e->source_stride, "unexpected direct source");
            }
            i++;
            nd += count;
        }
        CHECK(set->binding_end == i && set->descriptor_count == nd - dfirst &&
              set->bytes == (nd-dfirst) * sizeof(VkDescSlot), "set ends or byte span");
        if (i != first && !info->tpl[s]) need_w = 1;
    }
    CHECK(p->n_desc == nd && p->need_w == need_w && p->simple_uniforms == simple, "plan summary");
}

static void check_layout(VkPipeInfo *info) {
    VkBindPlan *p = vk_bind_plan_create(info);
    compare(info, p);
    vk_bind_plan_destroy(p);
}

static void basic(void) {
    GfxShaderRes r[5] = {{.slot=3}, {.slot=20}, {.slot=7}, {.slot=31}, {.slot=0}};
    VkPipeBinding b[6] = {
        binding(0,VK_PIPE_SUPPORT,GFX_STAGE_VS,0,1,NULL),
        binding(1,GFX_RES_UBO,GFX_STAGE_VS,0,0,&r[0]),
        binding(5,GFX_RES_UBO,GFX_STAGE_VS,0,1,&r[1]),
        binding(0,VK_PIPE_SUPPORT,GFX_STAGE_FS,1,1,NULL),
        binding(3,GFX_RES_TEX,GFX_STAGE_FS,1,4,&r[2]),
        binding(9,GFX_RES_IMG,GFX_STAGE_FS,1,1,&r[3])
    };
    VkPipeInfo info = {.bind_point=VK_PIPELINE_BIND_POINT_GRAPHICS, .n_sets=2, .n_bindings=6, .bindings=b};
    check_layout(&info);
    info.tpl[0] = (VkDescriptorUpdateTemplate)(uintptr_t)1;
    check_layout(&info);
    info.tpl[1] = (VkDescriptorUpdateTemplate)(uintptr_t)2;
    check_layout(&info);
    info.n_bindings = 3;                 // empty set 1 must begin after the final set 0 descriptor
    check_layout(&info);
    VkBindPlan *p = vk_bind_plan_create(&info);
    CHECK(p && p->simple_uniforms && p->sets[1].descriptor_first == 3 && p->sets[1].bytes == 0, "empty fragment set");
    vk_bind_plan_destroy(p);
    info.bindings = b + 3;
    info.n_bindings = 3;                 // empty set 0, nonempty fragment set
    check_layout(&info);
    info.bindings = b;
    info.n_bindings = 3;
    info.n_sets = 0;                     // original default of one ordinary set
    check_layout(&info);
    info.n_bindings = 0;
    info.bindings = NULL;
    check_layout(&info);
    vk_bind_plan_destroy(NULL);
}

static void classify(void) {
    const int slots[] = {0,1,2,-1,3,20,21};
    const int classes[] = {VK_BP_C0,VK_BP_C1,VK_BP_ZERO_UBO,VK_BP_ZERO_UBO,VK_BP_USER_UBO,VK_BP_USER_UBO,VK_BP_ZERO_UBO};
    GfxShaderRes r = {0};
    VkPipeBinding b = binding(1,GFX_RES_UBO,GFX_STAGE_FS,0,1,&r);
    VkPipeInfo info = {.bind_point=VK_PIPELINE_BIND_POINT_GRAPHICS,.n_bindings=1,.bindings=&b};
    for (unsigned i=0; i<sizeof slots/sizeof *slots; i++) {
        r.slot = (int16_t)slots[i];
        VkBindPlan *p = vk_bind_plan_create(&info);
        compare(&info,p);
        CHECK(p && p->entries[0].resolve_class == classes[i], "uniform classification");
        vk_bind_plan_destroy(p);
    }
    b = binding(1,GFX_RES_SSBO,GFX_STAGE_VS,0,3,&r);
    r.ptr = 7; r.flags = 1;               // pointer/written storage retains its original resolver
    VkBindPlan *p = vk_bind_plan_create(&info);
    CHECK(p && p->entries[0].resolve_class == VK_BP_SSBO && p->entries[0].source_offset == VK_BP_NO_SOURCE,
          "storage must keep original address semantics");
    vk_bind_plan_destroy(p);
    for (int image=0; image<2; image++) {
        b = binding(1,image ? GFX_RES_IMG : GFX_RES_TEX,GFX_STAGE_FS,0,1,&r);
        b.type = image ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        p = vk_bind_plan_create(&info);
        compare(&info,p);
        CHECK(p && p->entries[0].resolve_class == VK_BP_TEXEL_ZERO, "texel zero classification");
        vk_bind_plan_destroy(p);
    }
}

static void rejected(void) {
    GfxShaderRes r = {.slot=3};
    VkPipeBinding b[2] = {binding(1,GFX_RES_UBO,GFX_STAGE_VS,0,1,&r),binding(2,GFX_RES_UBO,GFX_STAGE_FS,1,1,&r)};
    VkPipeInfo good = {.bind_point=VK_PIPELINE_BIND_POINT_GRAPHICS,.n_sets=2,.n_bindings=2,.bindings=b}, info;
#define REJECT(change, message) do { info=good; change; VkBindPlan *p=vk_bind_plan_create(&info); CHECK(!p,message); vk_bind_plan_destroy(p); } while(0)
    CHECK(!vk_bind_plan_create(NULL), "NULL info accepted");
    REJECT(info.bind_point=VK_PIPELINE_BIND_POINT_COMPUTE,"compute accepted");
    REJECT(info.n_sets=3,"three ordinary sets accepted");
    REJECT(info.n_bindings=129,"too many bindings accepted");
    REJECT(info.bindings=NULL,"missing bindings accepted");
    b[0].stage=GFX_STAGE_CS; REJECT((void)0,"compute stage accepted"); b[0].stage=GFX_STAGE_VS;
    b[0].stage=GFX_STAGE_MS; REJECT((void)0,"mesh stage accepted"); b[0].stage=GFX_STAGE_VS;
    b[0].set=1; b[1].set=0; REJECT((void)0,"set order accepted"); b[0].set=0; b[1].set=1;
    b[1].set=2; REJECT((void)0,"pool set in ordinary list accepted"); b[1].set=1;
    b[0].res=NULL; REJECT((void)0,"missing reflection accepted"); b[0].res=&r;
    r.pool=1; REJECT((void)0,"pooled reflection accepted"); r.pool=0;
    b[0].type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; REJECT((void)0,"mismatched type accepted"); b[0].type=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    b[0].count=2; r.slot=20; REJECT((void)0,"uniform array crosses slot boundary"); r.slot=3;
    b[0].count=UINT16_MAX; REJECT((void)0,"descriptor overflow accepted"); b[0].count=1;
    b[0].kind=GFX_RES_TEX; b[0].type=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; r.slot=127; b[0].count=2;
    REJECT((void)0,"texture array crosses slot boundary");
    b[0].kind=GFX_RES_IMG; b[0].type=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; r.slot=31;
    REJECT((void)0,"image array crosses slot boundary");
    b[0]=binding(1,GFX_RES_UBO,GFX_STAGE_VS,0,1,&r); r.slot=3;
    b[1].set=0; b[1].binding=1; REJECT((void)0,"duplicate bindings accepted");
    b[1].binding=0; REJECT((void)0,"unordered bindings accepted");
#undef REJECT
}

static uint32_t seed=19;
static uint32_t random_word(void) { seed=seed*1664525u+1013904223u; return seed; }
static void layouts(void) {
    GfxShaderRes r[64];
    VkPipeBinding b[64];
    for (int trial=0; trial<300; trial++) {
        memset(r,0,sizeof r);
        uint32_t n0=random_word()%32, n1=random_word()%32, n=n0+n1;
        for (uint32_t i=0; i<n; i++) {
            int kind=(int)(random_word()%4), stage=i<n0 ? GFX_STAGE_VS : GFX_STAGE_FS;
            uint32_t count=1+random_word()%4;
            r[i].slot=kind==GFX_RES_UBO ? 3+(int16_t)(random_word()%15) : (int16_t)(random_word()%25);
            b[i]=binding((uint16_t)(i*3),kind,stage,i<n0 ? 0 : 1,(uint16_t)count,&r[i]);
        }
        VkPipeInfo info={.bind_point=VK_PIPELINE_BIND_POINT_GRAPHICS,.n_sets=2,.n_bindings=n,.bindings=b,
                         .tpl={(VkDescriptorUpdateTemplate)(uintptr_t)(trial&1),
                               (VkDescriptorUpdateTemplate)(uintptr_t)(trial&2)}};
        check_layout(&info);
    }
    // The largest supported descriptor count, then an otherwise valid array exceeding the total by one.
    for (uint32_t i=0; i<64; i++) { r[i]=(GfxShaderRes){.slot=0}; b[i]=binding((uint16_t)i,GFX_RES_TEX,GFX_STAGE_VS,0,16,&r[i]); }
    VkPipeInfo info={.bind_point=VK_PIPELINE_BIND_POINT_GRAPHICS,.n_bindings=64,.bindings=b};
    check_layout(&info);
    b[63].count=17;
    VkBindPlan *p=vk_bind_plan_create(&info);
    CHECK(!p,"total descriptor cap exceeded");
    vk_bind_plan_destroy(p);
}

int main(void) {
    basic(); classify(); rejected(); layouts();
    printf("bind_plan: %d failures\n",failures);
    return failures != 0;
}
