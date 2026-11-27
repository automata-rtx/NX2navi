
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned VkImage, VkImageView, VkSampler;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint32_t version, levels, layers, view_base, view_levels, view_layer, view_layers;
    VkImageView view; VkImage image; int astc_policy, replayed, feedback_bypassed, attachments;
    RcRegistryPosition position; } VkCpuSampleRead;
typedef struct { struct { VkSampler sampler; VkImageView imageView; int imageLayout; } image; } VkDescSlot;
typedef struct { int type, separate; } GfxShaderRes;
typedef struct { const GfxShaderRes *res; uint32_t set, binding; int stage; } VkPipeBinding;
typedef struct { VkCpuSampleRead read; VkDescSlot packed; uint64_t handle;
    uint32_t descriptor, set, binding; uint16_t type; uint8_t stage, slot, separate, bound; } CpuDrawSample;
typedef struct { CpuDrawSample *cpu_samples; uint32_t cpu_sample_count, cpu_sample_capacity;
    int cpu_sample_retry; VkImage bind_images[8]; VkDescSlot bind_d[8]; } DrawCtx;
typedef struct { DrawCtx *dc; unsigned in_pass, pass_ncolor, nfbl; struct { VkImage image; } color[4], depth; } VkExec;
typedef struct { VkImage image; int has_view; struct { unsigned set_levels, base_level, nlevels, set_layers, min_layer, nlayers; } view; } VkTextureSample;
enum { NVN_STAGE_FS = 1, VK_NULL_HANDLE = 0, VK_IMAGE_LAYOUT_GENERAL = 1, VK_FEEDBACK_OFF = 0,
    VK_TEXTURE_SAMPLE_READY = 1, VK_TEXTURE_SAMPLE_UNAVAILABLE, VK_TEXTURE_SAMPLE_FALLBACK };
static struct { int feedback; } ctx;
static struct { VkSampler samp; } Z = {1};
static int held, deferred, acquires, releases, live_disjoint = 1;
static unsigned bytes = 41;
static RcRegistryPosition pos = {7, 18};
#define NVN_HANDLE_TEX(handle) ((int)((handle) & 0xfffff))
#define vk_ctx() (&ctx)
static RcRegistryPosition vk_exec_resource_position(void) { return pos; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int nvn_stage_of(int stage) { return stage; }
static void vk_texture_lock(void) { assert(!held); held = 1; }
static void vk_texture_unlock(void) { assert(held); held = 0; }
static int vk_texture_deferred(void) { return deferred; }
static int cpu_sample_binding(const VkPipeBinding *binding) { return binding->res->type == 3; }
static int cpu_sample_binding_disjoint_locked(VkExec *ex, const VkPipeBinding *binding, uint64_t handle) {
    assert(held && ex && binding && handle); return live_disjoint;
}
static int vk_cpu_sample_prepare_locked(int slot, VkTextureSample *sample, VkCpuSampleRead *read) {
    assert(held && slot == 2 && live_disjoint); acquires++;
    *read = (VkCpuSampleRead){.version = bytes, .image = bytes, .position = pos,
        .levels = 1, .layers = 1, .astc_policy = 1};
    *sample = (VkTextureSample){.image = bytes}; return VK_TEXTURE_SAMPLE_READY;
}
static VkImageView get_view_actual(VkExec *ex, VkImage image, const void *view, int has_view, int type,
                                    int storage, VkImage *actual, int required) {
    assert(ex && held && image && view && !has_view && type == 3 && !storage && required);
    *actual = image; return image * 2;
}
static VkSampler vk_sampler_by_id_locked(int slot) { assert(held && !slot); return bytes * 3; }
static int in_fbl(const VkExec *ex, VkImage image) { assert(ex && image); return 0; }
static void vk_cpu_sample_release_locked(VkCpuSampleRead *read) {
    assert(held && read->version); releases++; *read = (VkCpuSampleRead){0};
}
static int vk_cpu_sample_recordable_locked(const VkCpuSampleRead *read) {
    assert(held);
    return read->version && read->image == read->version && !rc_registry_position_compare(pos, read->position);
}
static _Noreturn void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static int cpu_sample_retry_active(const VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    return draw->cpu_sample_retry && draw->cpu_sample_count &&
        !rc_registry_position_compare(draw->cpu_samples[0].read.position, vk_exec_resource_position());
}

static CpuDrawSample *cpu_sample_retry_input(const VkExec *ex, uint64_t handle, uint16_t type,
                                            int stage, int slot, int separate, const VkPipeBinding *binding) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) return NULL;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->handle != handle || sample->type != type || sample->stage != stage ||
            sample->slot != slot || sample->separate != separate) continue;
        if (binding && (sample->binding != binding->binding || sample->set != binding->set)) continue;
        return sample;
    }
    return NULL;
}
static void cpu_sample_draw_release(DrawCtx *draw) {
    draw->cpu_sample_retry = 0;
    if (!draw->cpu_sample_count) return;
    vk_texture_lock();
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++)
        vk_cpu_sample_release_locked(&draw->cpu_samples[i].read);
    vk_texture_unlock();
    draw->cpu_sample_count = 0;
}

void vk_exec_cpu_sample_retry_end(VkExec *ex) {
    if (ex->dc) cpu_sample_draw_release(ex->dc);
}

static void cpu_sample_draw_begin(VkExec *ex) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) cpu_sample_draw_release(draw);
    else for (uint32_t i = 0; i < draw->cpu_sample_count; i++) draw->cpu_samples[i].bound = 0;
}

static void cpu_sample_draw_end_attempt(DrawCtx *draw) {
    if (!draw->cpu_sample_count) return;
    if (!vk_texture_deferred()) {
        cpu_sample_draw_release(draw);
        return;
    }
    // Keep the committed converted reads until the original replay either issues or ends this operation.
    vk_texture_lock();
    uint32_t retained = 0;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->read.astc_policy) draw->cpu_samples[retained++] = *sample;
        else vk_cpu_sample_release_locked(&sample->read);
    }
    vk_texture_unlock();
    draw->cpu_sample_count = retained;
    draw->cpu_sample_retry = retained != 0;
}

static int cpu_sample_bind_locked(VkExec *ex, const VkPipeBinding *binding, uint64_t handle,
    int slot, uint32_t descriptor, VkDescSlot *out) {
    if (!handle || !cpu_sample_binding(binding)) return VK_TEXTURE_SAMPLE_FALLBACK;
    DrawCtx *draw = ex->dc;
    int stage = nvn_stage_of(binding->stage);
    CpuDrawSample *captured = cpu_sample_retry_input(ex, handle, binding->res->type, stage, slot,
                                                  binding->res->separate, binding);
    if (captured) {
        if (!vk_cpu_sample_recordable_locked(&captured->read) || in_fbl(ex, captured->read.image))
            rt_fatal("vk: replay lost its captured converted texture");
        captured->descriptor = descriptor;
        captured->bound = 1;
        captured->read.replayed = 1;
        draw->bind_images[descriptor] = captured->read.image;
        *out = captured->packed;
        return VK_TEXTURE_SAMPLE_READY;
    }
    if (!cpu_sample_binding_disjoint_locked(ex, binding, handle)) return VK_TEXTURE_SAMPLE_FALLBACK;
    VkTextureSample sample;
    VkCpuSampleRead read;
    int status = vk_cpu_sample_prepare_locked(NVN_HANDLE_TEX(handle), &sample, &read);
    if (status != VK_TEXTURE_SAMPLE_READY) return status;
    read.feedback_bypassed = vk_ctx()->feedback != VK_FEEDBACK_OFF && ex->in_pass &&
        nvn_stage_of(binding->stage) == NVN_STAGE_FS;
    read.attachments = ex->depth.image != VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++) read.attachments += ex->color[i].image != VK_NULL_HANDLE;
    read.view_base = sample.has_view && sample.view.set_levels ? sample.view.base_level : 0;
    read.view_levels = read.levels - read.view_base;
    if (sample.has_view && sample.view.set_levels && sample.view.nlevels && sample.view.nlevels < read.view_levels)
        read.view_levels = sample.view.nlevels;
    read.view_layer = sample.has_view && sample.view.set_layers ? sample.view.min_layer : 0;
    read.view_layers = read.layers - read.view_layer;
    if (sample.has_view && sample.view.set_layers && sample.view.nlayers && sample.view.nlayers < read.view_layers)
        read.view_layers = sample.view.nlayers;
    VkImage actual = VK_NULL_HANDLE;
    read.view = get_view_actual(ex, sample.image, &sample.view, sample.has_view, binding->res->type, 0, &actual, 1);
    if (!read.view || actual != read.image || (ex->nfbl && in_fbl(ex, actual))) {
        vk_cpu_sample_release_locked(&read);
        return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    VkSampler sampler = binding->res->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!sampler && !binding->res->separate) sampler = Z.samp;
    *out = (VkDescSlot){.image = {sampler, read.view, VK_IMAGE_LAYOUT_GENERAL}};
    if (draw->cpu_sample_count == draw->cpu_sample_capacity) {
        uint32_t capacity = draw->cpu_sample_capacity ? draw->cpu_sample_capacity * 2 : 4;
        CpuDrawSample *samples = realloc(draw->cpu_samples, capacity * sizeof *samples);
        if (!samples) rt_fatal("vk: allocating direct CPU sample receipts");
        draw->cpu_samples = samples;
        draw->cpu_sample_capacity = capacity;
    }
    draw->cpu_samples[draw->cpu_sample_count++] = (CpuDrawSample){.read = read, .packed = *out,
        .handle = handle, .descriptor = descriptor, .set = binding->set, .binding = binding->binding,
        .type = binding->res->type, .stage = stage, .slot = slot, .separate = binding->res->separate, .bound = 1};
    draw->bind_images[descriptor] = actual;
    return VK_TEXTURE_SAMPLE_READY;
}

static void cpu_sample_before_draw(const VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    if (!draw->cpu_sample_count) return;
    int recordable = 1;
    vk_texture_lock();
    for (uint32_t i = 0; recordable && i < draw->cpu_sample_count; i++) {
        const CpuDrawSample *binding = &draw->cpu_samples[i];
        recordable = binding->bound && draw->bind_images[binding->descriptor] == binding->read.image &&
            draw->bind_d[binding->descriptor].image.imageView == binding->read.view &&
            draw->bind_d[binding->descriptor].image.imageLayout == VK_IMAGE_LAYOUT_GENERAL &&
            vk_cpu_sample_recordable_locked(&binding->read);
    }
    vk_texture_unlock();
    if (!recordable) rt_fatal("vk: recorded descriptor lost its acquired CPU sample version");
}

int main(void) {
    DrawCtx draw = {0};
    VkExec ex = {.dc = &draw};
    GfxShaderRes res = {.type = 3};
    VkPipeBinding binding = {.res = &res, .binding = 1, .stage = NVN_STAGE_FS};
    cpu_sample_draw_begin(&ex);
    vk_texture_lock();
    assert(cpu_sample_bind_locked(&ex, &binding, 2, 4, 0, &draw.bind_d[0]) == VK_TEXTURE_SAMPLE_READY);
    vk_texture_unlock();
    assert(acquires == 1 && draw.cpu_samples[0].read.version == 41);
    deferred = 1; cpu_sample_draw_end_attempt(&draw);
    assert(cpu_sample_retry_active(&ex) && !releases);
    bytes = 70; live_disjoint = 0;
    assert(cpu_sample_retry_input(&ex, 2, 3, NVN_STAGE_FS, 4, 0, NULL));
    assert(!cpu_sample_retry_input(&ex, 2, 3, NVN_STAGE_FS, 5, 0, NULL));
    VkPipeBinding other = binding; other.binding = 2;
    assert(!cpu_sample_retry_input(&ex, 2, 3, NVN_STAGE_FS, 4, 0, &other));
    pos.ordinal++;
    assert(!cpu_sample_retry_active(&ex));
    pos.ordinal--;

    deferred = 0; cpu_sample_draw_begin(&ex);
    assert(!draw.cpu_samples[0].bound);
    vk_texture_lock();
    assert(cpu_sample_bind_locked(&ex, &binding, 2, 4, 3, &draw.bind_d[3]) == VK_TEXTURE_SAMPLE_READY);
    vk_texture_unlock();
    cpu_sample_before_draw(&ex);
    assert(draw.bind_d[3].image.imageView == 82 && draw.bind_d[3].image.sampler == 123);
    assert(acquires == 1 && draw.cpu_samples[0].read.replayed);
    cpu_sample_draw_end_attempt(&draw);
    assert(releases == 1 && !cpu_sample_retry_active(&ex));

    pos.ordinal++; live_disjoint = 1;
    cpu_sample_draw_begin(&ex);
    vk_texture_lock();
    assert(cpu_sample_bind_locked(&ex, &binding, 2, 4, 0, &draw.bind_d[0]) == VK_TEXTURE_SAMPLE_READY);
    vk_texture_unlock();
    assert(draw.bind_d[0].image.imageView == 140 && draw.bind_d[0].image.sampler == 210 && acquires == 2);
    deferred = 1; cpu_sample_draw_end_attempt(&draw);
    vk_exec_cpu_sample_retry_end(&ex);
    assert(releases == 2 && !cpu_sample_retry_active(&ex));
    free(draw.cpu_samples);
    puts("Converted draw replay preserved old bytes, view and sampler at the original operation, then released and observed replacement on the next read");
}
