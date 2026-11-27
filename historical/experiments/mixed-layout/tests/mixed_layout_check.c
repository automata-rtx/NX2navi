#include "vk_bind_recipe.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_DESC = 1024, MAX_BINDINGS = 128, PB_DESC = 192, TM_N = 512, SUPPORT_BYTES = 1456 };
enum { NVN_STAGE_VS = 0 };
enum { VN_BIND_LIVE, VN_BIND_RETAINED, VN_BIND_DESCRIPTOR_MEMO, VN_BIND_TEXTURE_MEMO };
#define ROUTE_CALL(route, call) (call)

typedef struct {
    uint64_t h, tok, authority;
    uint32_t gen, ep, sg;
    uint16_t type;
    uint8_t separate, valid;
    VkImage image;
    VkDescriptorImageInfo out;
} TexMemo;

typedef struct {
    uint64_t began, ubo_ns, lookup_ns[4], lookups[4];
} MixedBindingTiming;
typedef struct { unsigned outcome; uint64_t ns; } MixedLookupTiming;
typedef struct { int unused; } VkMixedUniformGroup;
typedef struct DrawCtx {
    struct {
        int sup_valid;
        float sup_in[3];
        uint8_t support[SUPPORT_BYTES];
        VkBuffer sup_buf;
        VkDeviceSize sup_off;
    } B;
    unsigned resolved_descriptor_set, inline_uniform_binding, cpu_sample_canceled;
    VkWriteDescriptorSet bind_w[MAX_BINDINGS], mixed_w[MAX_BINDINGS];
    const VkBindRecipe *mixed_layout_writes;
    VkDescSlot bind_d[MAX_DESC];
    VkImage bind_images[MAX_DESC];
    VkBufferView bind_bv[MAX_DESC];
    VkDescriptorBufferInfo storage_buffers[MAX_BINDINGS];
    uint32_t mixed_uniform_region[8][18];
    struct { uint8_t ok[PB_DESC]; } *pb_e;
    TexMemo TM[TM_N];
} DrawCtx;

VkExecFrame vk_exec_frame;
const VkTexImage *vk_dlaa_swap_img;
static int twin_dispatch, held, cpu_disposition;
static unsigned events[128], n_events;
static const struct { VkBufferView zview; } Z = {(VkBufferView)(uintptr_t)41};

static void event(unsigned operation) {
    assert(n_events < sizeof events / sizeof events[0]);
    events[n_events++] = operation;
}

void rt_fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    abort();
}
static void support_in(VkExec *ex, float input[3]) { input[0] = ex->pass_w; input[1] = ex->pass_h; input[2] = 1; }
static void support_fill(uint8_t *data, float width, float height, float size) {
    (void)width; (void)height; (void)size;
    memset(data, 0x77, SUPPORT_BYTES);
}
static void *scratch(VkExec *ex, unsigned bytes, VkBuffer *buffer, VkDeviceSize *offset) {
    static uint8_t storage[SUPPORT_BYTES];
    assert(bytes == sizeof storage);
    event(10);
    *buffer = (VkBuffer)(uintptr_t)2;
    *offset = ex->pass_w;
    return storage;
}
static int nvn_stage_of(int stage) { return stage == GFX_STAGE_FS ? NVN_STAGE_FS : NVN_STAGE_VS; }
static int pb_take(const VkExec *ex, const VkPipeBinding *b, unsigned j, unsigned k, VkDescSlot *o) {
    (void)ex; (void)b; (void)j; (void)k; (void)o;
    return 0;
}
static void pb_keep(DrawCtx *cx, unsigned j, const VkDescSlot *o) { (void)cx; (void)j; (void)o; }
static VkDescriptorBufferInfo ubo_info_with_hint(VkExec *ex, int stage, int slot, uint32_t *hint,
    VkMixedUniformGroup *group, MixedLookupTiming *timing) {
    (void)group; (void)timing;
    assert(ex->dc->inline_uniform_binding && slot >= 0);
    event(100u + stage * 32u + slot);
    const p_bind_buf *bound = slot >= 3 ? &ex->ubo[stage][slot - 3] : NULL;
    if (hint) *hint = (unsigned)slot;
    return (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)(3 + stage), bound ? bound->addr : 0,
        bound ? bound->size : 64};
}
static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int stage, const GfxShaderRes *res, int written) {
    (void)ex; (void)stage; (void)res;
    assert(!written);
    event(200);
    return (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)5, 4, 128};
}
static uint64_t bt_now(void) { return 0; }
uint64_t kern_now_ns(void) { return 0; }
void vk_texture_lock(void) { assert(!held); held = 1; }
void vk_texture_unlock(void) { assert(held); held = 0; }
static int td_mode(void) { return 0; }
int vk_exec_shared(void) { return 0; }
uint32_t vk_texture_slots_gen(void) { return 1; }
uint32_t vk_texture_epoch(void) { return 1; }
uint32_t vk_sampler_gen(void) { return 1; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
uint64_t rc_registry_authority_epoch(RcRegistry *r) { (void)r; return 1; }
static int slot_still(uint32_t *gen, uint64_t tok, uint64_t h, uint32_t now) {
    (void)gen; (void)tok; (void)h; (void)now;
    return 1;
}
static uint64_t token_of(uint64_t handle) { return handle; }
static int in_fbl(const VkExec *ex, VkImage image) { (void)ex; (void)image; return 0; }
static int direct_native_memo_current(VkExec *ex, uint64_t handle, VkImage image, VkImageView view) {
    (void)ex; (void)handle; (void)image; (void)view;
    return 1;
}
static void depth_audit_note(VkExec *ex, const VkPipeBinding *b, uint32_t k, uint64_t h, VkImage image,
                             const VkDescriptorImageInfo *out) {
    (void)ex; (void)b; (void)k; (void)h; (void)image; (void)out;
}
static void depth_audit_note_locked(VkExec *ex, const VkPipeBinding *b, uint32_t k, uint64_t h, VkImage image,
                                    const VkDescriptorImageInfo *out) {
    assert(held);
    depth_audit_note(ex, b, k, h, image, out);
}
static int native_output_read_matches(const VkPipeInfo *info, const VkBindRecipe *plan, const VkPipeBinding *b) {
    (void)info; (void)plan;
    return b->binding == 5;
}
static int plane_sample_binding(const VkPipeBinding *b) { return b->binding == 4; }
static int native_dispatch_binding(const VkPipeBinding *b, int opcode) { (void)b; (void)opcode; return 0; }
static int native_content_bind(VkExec *ex, const VkPipeBinding *b, uint64_t h, uint32_t j, VkDescriptorImageInfo *out) {
    (void)ex; (void)b; (void)h; (void)j; (void)out;
    abort();
}
static void tex_info(VkExec *ex, const GfxShaderRes *r, uint64_t h, int image, int separate,
                     VkDescriptorImageInfo *out, VkImage *image_out) {
    (void)ex; (void)r; (void)image; (void)separate;
    assert(held);
    event(400u + h);
    *image_out = (VkImage)(uintptr_t)h;
    *out = (VkDescriptorImageInfo){(VkSampler)(uintptr_t)2, (VkImageView)(uintptr_t)h, VK_IMAGE_LAYOUT_GENERAL};
}
static int plane_sample_bind(VkExec *ex, const VkPipeBinding *b, uint64_t h, uint32_t j, VkDescriptorImageInfo *out) {
    event(300);
    tex_info(ex, b->res, h, 0, 0, out, &ex->dc->bind_images[j]);
    return 1;
}
static int native_output_read_bind(VkExec *ex, const VkPipeBinding *b, uint64_t h, uint32_t j, VkDescriptorImageInfo *out) {
    event(310);
    tex_info(ex, b->res, h, 0, 0, out, &ex->dc->bind_images[j]);
    return 1;
}
static int cpu_sample_bind_locked(VkExec *ex, const VkPipeBinding *b, uint64_t h, int slot, uint32_t j, VkDescSlot *out) {
    assert(held && slot >= 0);
    event(500u + h);
    if (h == 8 && cpu_disposition != VK_TEXTURE_SAMPLE_READY) return cpu_disposition;
    tex_info(ex, b->res, h, 0, 0, &out->image, &ex->dc->bind_images[j]);
    out->w[2] = (uint32_t)out->image.imageLayout;
    return VK_TEXTURE_SAMPLE_READY;
}
static void cpu_sample_draw_release(DrawCtx *cx) { (void)cx; event(601); }
static void cancel_unrecorded_writes(VkExec *ex) { (void)ex; event(602); }

#include "live_bindings_under_test.h"

static void compare_writes(DrawCtx *scalar, DrawCtx *indexed, const VkBindRecipe *recipe) {
    for (unsigned s = 0; s < recipe->n_sets; s++) {
        if (recipe->info->tpl[s]) continue;
        const VkBindRecipeSet *set = &recipe->sets[s];
        for (unsigned i = set->lo; i < set->hi; i++) {
            VkWriteDescriptorSet a = scalar->bind_w[i], b = indexed->mixed_w[i];
            const unsigned j = recipe->op[i].first;
            if (a.pBufferInfo) {
                assert(a.pBufferInfo == &scalar->bind_d[j].buffer && b.pBufferInfo == &indexed->bind_d[j].buffer);
                a.pBufferInfo = b.pBufferInfo = NULL;
            }
            if (a.pImageInfo) {
                assert(a.pImageInfo == &scalar->bind_d[j].image && b.pImageInfo == &indexed->bind_d[j].image);
                a.pImageInfo = b.pImageInfo = NULL;
            }
            if (a.pTexelBufferView) {
                assert(a.pTexelBufferView == &scalar->bind_bv[j] && b.pTexelBufferView == &indexed->bind_bv[j]);
                a.pTexelBufferView = b.pTexelBufferView = NULL;
            }
            assert(a.sType == b.sType && a.dstBinding == b.dstBinding && a.descriptorCount == b.descriptorCount &&
                   a.descriptorType == b.descriptorType && a.pBufferInfo == b.pBufferInfo &&
                   a.pImageInfo == b.pImageInfo && a.pTexelBufferView == b.pTexelBufferView);
        }
    }
}

static void compare(const VkBindRecipe *recipe, int disposition, int plane, int native) {
    DrawCtx *states[2] = {calloc(1, sizeof(DrawCtx)), calloc(1, sizeof(DrawCtx))};
    assert(states[0] && states[1]);
    unsigned expected_events[128], expected_count = 0, expected_route = 0;
    for (int indexed = 0; indexed != 2; indexed++) {
        DrawCtx *cx = states[indexed];
        VkExec ex = {.dc = cx, .pass_w = 1024, .pass_h = 768};
        ex.ubo[NVN_STAGE_VS][0] = (p_bind_buf){.addr = 128, .size = 32};
        ex.ubo[NVN_STAGE_VS][1] = (p_bind_buf){.addr = 192, .size = 48};
        ex.tex[NVN_STAGE_FS][4] = 7;
        ex.tex[NVN_STAGE_FS][5] = 8;
        ex.tex[NVN_STAGE_FS][6] = 9;
        cx->storage_buffers[2] = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)40, 4, 16};
        uint32_t start_second = indexed ? recipe->sets[1].first : UINT32_MAX;
        unsigned route = VN_BIND_LIVE;
        if (indexed) {
            memset(cx->bind_images, 0, recipe->n_desc * sizeof cx->bind_images[0]);
            if (recipe->need_w) {
                assert(mixed_layout_write_shapes(cx, recipe));
                assert(!mixed_layout_write_shapes(cx, recipe));
            }
        }
        n_events = 0;
        cpu_disposition = disposition;
        MixedBindingTiming timing = {0};
        uint32_t nd = resolve_live_bindings(&ex, recipe->info, recipe, indexed, recipe->need_w,
            recipe->sets[1].lo, &start_second, 1, NULL, &timing, plane, native, 0, 1, 1, &route);
        assert(!held && start_second == recipe->sets[1].first);
        assert(nd == (disposition == VK_CPU_SAMPLE_CANCELED || disposition == VK_TEXTURE_SAMPLE_DEFERRED
                      ? UINT32_MAX : recipe->n_desc));
        assert(cx->cpu_sample_canceled == (disposition == VK_CPU_SAMPLE_CANCELED));
        if (!indexed) {
            memcpy(expected_events, events, n_events * sizeof *events);
            expected_count = n_events;
            expected_route = route;
        } else {
            assert(expected_count == n_events && !memcmp(expected_events, events, n_events * sizeof *events));
            assert(route == expected_route);
            assert(!memcmp(states[0]->bind_d, cx->bind_d, recipe->n_desc * sizeof cx->bind_d[0]));
            assert(!memcmp(states[0]->bind_images, cx->bind_images, recipe->n_desc * sizeof cx->bind_images[0]));
            if (nd != UINT32_MAX) compare_writes(states[0], cx, recipe);
        }
    }
    free(states[0]); free(states[1]);
}

int main(void) {
    GfxShaderRes ubo = {.slot = 3}, storage = {.flags = 1}, tex = {.slot = 4, .type = 3};
    GfxShaderRes native_tex = {.slot = 6, .type = 3}, texel = {.slot = 2};
    VkPipeBinding b[] = {
        {.binding = 0, .stage = GFX_STAGE_VS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.binding = 1, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .count = 2, .res = &ubo},
        {.binding = 2, .stage = GFX_STAGE_VS, .kind = GFX_RES_SSBO, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .res = &storage},
        {.binding = 1, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .set = 1, .count = 2, .res = &tex},
        {.binding = 4, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .set = 1, .res = &native_tex},
        {.binding = 5, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .set = 1, .res = &native_tex},
        {.binding = 6, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .set = 1, .res = &texel},
    };
    VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_sets = 2, .n_bindings = 7, .bindings = b};
    for (unsigned templates = 0; templates <= 1; templates++) {
        info.tpl[1] = templates ? (VkDescriptorUpdateTemplate)(uintptr_t)1 : VK_NULL_HANDLE;
        VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
        assert(recipe && recipe->mixed_layout && recipe->n_desc == 9);
        for (int mode = 0; mode < 4; mode++) {
            static const int cases[] = {VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_FALLBACK,
                VK_TEXTURE_SAMPLE_DEFERRED, VK_CPU_SAMPLE_CANCELED};
            compare(recipe, cases[mode], 0, 0);
            compare(recipe, cases[mode], 1, 1);
        }
        free(recipe);
    }
    puts("mixed layout: descriptor bytes, set writes, resource call order, exact substitutes, and canceled/deferred paths match");
}
