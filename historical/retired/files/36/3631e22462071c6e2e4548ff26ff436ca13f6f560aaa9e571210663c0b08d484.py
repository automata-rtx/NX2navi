from pathlib import Path
import json

root = Path(__file__).resolve().parent
base = root / "baseline" / "runtime"
lane = root / "lane" / "runtime"


def edit(name, replacements):
    source = (base / name).read_text(encoding="utf-8")
    for old, new, count in replacements:
        assert source.count(old) == count, (name, old, source.count(old), count)
        source = source.replace(old, new)
    (lane / name).write_text(source, encoding="utf-8", newline="\n")


inc = ('#include "vk_exec.h"', '#include "vk_exec.h"\n#include "vk_native_custody.h"', 1)

edit("vk_memory.c", [
    inc,
    ("#include <stdio.h>", "#include <limits.h>\n#include <stdio.h>", 1),
    ('    void *context;\n} Dead;', '    void *context;\n    VkNativeImageHold *native;\n} Dead;', 1),
    ('static void grow(void **arr, int *cap, size_t elem) {',
     '#include "vk_native_custody_memory.inc"\n\nstatic void grow(void **arr, int *cap, size_t elem) {', 1),
    ('static void destroy_dead(VkCtx *c, const Dead *d) {', '''static void destroy_dead(VkCtx *c, const Dead *d) {
    if (d->native) {
        VkNativeRetiredView *view = d->native->views;
        while (view) {
            VkNativeRetiredView *next = view->next;
            rec_check_handle(REC_VIEW, (uint64_t)(uintptr_t)view->view, 1, d->tl, vk_sync_fence_done());
            vkDestroyImageView(c->device, view->view, NULL);
            free(view);
            view = next;
        }
        free(d->native);
    }''', 1),
    ('        if (d->seq > done_seq || d->tl > tl) { dead[k++] = *d; continue; }',
     '        if (d->seq > done_seq || d->tl > tl || (d->native && d->native->uses)) { dead[k++] = *d; continue; }', 1),
    ('    dead[ndead++] = (Dead){kind, handle, alloc, open_active ? open_b.seq : next_seq, tl, reclaim_bytes,\n'
     '                          destroyed, context};', '''    VkNativeImageHold *native = (kind == DEAD_IMAGE || kind == DEAD_IMAGE_VMA) ?
        native_image_detach((VkImage)(uintptr_t)handle) : NULL;
    if (native) {
        for (VkNativeRetiredView *view = native->views; view; view = view->next)
            rec_check_handle(REC_VIEW, (uint64_t)(uintptr_t)view->view, 0, tl, vk_sync_fence_done());
    }
    dead[ndead++] = (Dead){kind, handle, alloc, open_active ? open_b.seq : next_seq, tl, reclaim_bytes,
                          destroyed, context, native};''', 1),
])

edit("vk_texture.c", [
    inc,
    ('static void init_image(Tex *e, VkCommandBuffer cb) {', '''static int native_custody_shape(const Tex *e) {
    const VkTexImage *image = &e->pub;
    return e->alloc && !e->bound_to && !image->mirrored && nvn_gpu_only(image->addr) &&
        image->format == VK_FORMAT_R8G8B8A8_UNORM && image->type == VK_IMAGE_TYPE_2D &&
        image->aspect == VK_IMAGE_ASPECT_COLOR_BIT && image->scale <= 1 && !image->skip &&
        image->levels == 1 && image->layers == 1 && image->samples == 1;
}

static void init_image(Tex *e, VkCommandBuffer cb) {
    int custody = native_custody_shape(e);
    if (custody) vk_native_image_begin(e->pub.image);''', 1),
    ('        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);\n'
     '        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);',
     '''        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        if (custody) vk_native_image_init(e->pub.image, VK_NATIVE_INIT_ZERO_CLEAR, vk_exec_resource_position(),
                                         vk_exec_recording_fence(), vk_upload_recording_sequence(cb));
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);''', 1),
    ('            if (q->rel_epoch == submit_epoch || now - q->rel_frame < 2 || q->key.addr == k->addr) continue;',
     '''            if (q->rel_epoch == submit_epoch || now - q->rel_frame < 2 || q->key.addr == k->addr) continue;
            if (native_custody_shape(q) && vk_native_image_busy(q->pub.image)) continue;''', 1),
    ('    resource_image_written((uint64_t)(uintptr_t)e->pub.image, e->pub.addr);\n    vk_exec_frame_written(&e->t);',
     '''    resource_image_written((uint64_t)(uintptr_t)e->pub.image, e->pub.addr);
    if (native_custody_shape(e)) vk_native_image_effect(e->pub.image, vk_exec_resource_position());
    vk_exec_frame_written(&e->t);''', 1),
])

edit("vk_texture_uses.h", [
    ('struct TextureUseBatch {', '''typedef struct TextureNativeUse {
    VkNativeImageHold *hold;
    struct TextureNativeUse *next;
} TextureNativeUse;

struct TextureUseBatch {''', 1),
    ('    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];\n    struct TextureUseBatch *next, *active_next;',
     '''    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];
    TextureNativeUse *native;
    struct TextureUseBatch *next, *active_next;''', 1),
    ('    uint32_t nodes, batches, publications;', '    uint32_t nodes, batches, publications, native_nodes;', 1),
    ('static void content_use(Tex *e) {', '''VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch_id) {
    if (id < 0 || id >= ntslots || !tslots[id].used || !vk_exec_recording_fence()) return NULL;
    const TexSlot *slot = &tslots[id];
    if (slot->t.d.target != NVN_TEXTURE_TARGET_2D || !nvn_gpu_only((uintptr_t)slot->t.mem)) return NULL;
    VkNativeImageHold *hold = vk_native_image_acquire(image);
    if (!hold) return NULL;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    TextureNativeUse *use = batch->native;
    while (use && use->hold != hold) use = use->next;
    if (use) vk_native_image_release(hold);
    else {
        if (texture_uses.native_nodes == TEXTURE_USE_LIMIT)
            rt_fatal("vk: recorded native image use capacity exhausted");
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: allocating recorded native image use");
        *use = (TextureNativeUse){hold, batch->native};
        batch->native = use;
        texture_uses.native_nodes++;
    }
    *registration = sinfo[id] >> 16;
    *serial = slot->t.serial;
    *batch_id = batch->id;
    return hold;
}

static void texture_native_uses_release(TextureUseBatch *batch) {
    for (TextureNativeUse *use = batch->native; use;) {
        TextureNativeUse *next = use->next;
        vk_native_image_release(use->hold);
        free(use);
        texture_uses.native_nodes--;
        use = next;
    }
}

static void content_use(Tex *e) {''', 1),
    ('            texture_use_nodes_cancel(batch->head); free(batch);',
     '            texture_use_nodes_cancel(batch->head);\n            texture_native_uses_release(batch); free(batch);', 2),
    ('        texture_use_nodes_cancel(batch->head); free(batch);',
     '        texture_use_nodes_cancel(batch->head);\n        texture_native_uses_release(batch); free(batch);', 2),
    ('        *link = batch->next; free(batch);', '        *link = batch->next;\n'
     '        texture_native_uses_release(batch); free(batch);', 1),
])

edit("vk_exec_draw.c", [
    inc,
    ('typedef struct DrawCtx {', '''typedef struct {
    VkNativeImageHold *owner;
    VkImage image;
    VkImageView view;
    uint64_t registration, serial, batch;
    uint32_t slot, binding, set;
    VkFormat format;
} NativeDispatchImage;

typedef struct DrawCtx {''', 1),
    ('    uint32_t n_storage_writes;', '    NativeDispatchImage custody[8];\n    uint32_t n_custody;\n'
     '    uint32_t n_storage_writes;', 1),
    ('        vk_defer_view(n->view);\n        free(n);', '        vk_defer_image_owned_view(image, n->view);\n'
     '        free(n);', 1),
    ('        vk_texture_storage_written(cx->storage_writes[i].image, cx->storage_writes[i].addr);',
     '''        if (nvn_gpu_only(cx->storage_writes[i].addr))
            vk_native_image_effect(cx->storage_writes[i].image, vk_exec_resource_position());
        vk_texture_storage_written(cx->storage_writes[i].image, cx->storage_writes[i].addr);''', 1),
    ('#include "vk_cpu_sample_draw.inc"', '#include "vk_cpu_sample_draw.inc"\n#include "vk_native_custody_draw.inc"', 1),
    ('static void bind_resources(VkExec *ex, const VkPipeInfo *info) {',
     'static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {', 1),
    ('    cpu_sample_draw_release(cx);\n    int cpu_sample =', '    cpu_sample_draw_release(cx);\n'
     '    cx->n_custody = 0;\n    int cpu_sample =', 1),
    ('    binding_images_publish(ex, nd);\n    cx->prepared_last', '    binding_images_publish(ex, nd);\n'
     '    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);\n    cx->prepared_last', 1),
    ('        bind_resources(ex, info);\n        vk_exec_frame.bind_ns',
     '        bind_resources(ex, info, OP_DISPATCH_PLACEHOLDER);\n        vk_exec_frame.bind_ns', 3),
    ('    bind_resources(ex, info);\n', '    bind_resources(ex, info, 0);\n', 1),
    ('    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);\n    storage_images_written(ex);',
     '''    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    native_dispatch_issued(ex, OP_DISPATCH);
    storage_images_written(ex);''', 1),
    ('    vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);\n    storage_images_written(ex);',
     '''    vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);
    native_dispatch_issued(ex, OP_DISPATCH_IND);
    storage_images_written(ex);''', 1),
])
draw = lane / "vk_exec_draw.c"
sections = draw.read_text(encoding="utf-8").split("OP_DISPATCH_PLACEHOLDER")
assert len(sections) == 4 and "static void op_dispatch_ind" in sections[2]
draw.write_text(sections[0] + "0" + sections[1] + "OP_DISPATCH" + sections[2] +
                "OP_DISPATCH_IND" + sections[3], encoding="utf-8", newline="\n")

edit("vk_exec_xfer.c", [
    inc,
    ('static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {', '''static void native_copy_destination(VkExec *ex, const Sub *s, VkNativeImageInit kind) {
    if (s->img->format != VK_FORMAT_R8G8B8A8_UNORM || s->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        s->level || s->layer0 || s->x || s->y || s->z || s->nz != 1 ||
        s->w != s->img->width || s->h != s->img->height) return;
    // This describes a recorded full destination. The copy's source lineage is still the compatibility path.
    vk_native_image_init(s->img->image, kind, vk_exec_resource_position(), ex->fence, 0);
}

static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {''', 1),
    ('    if (to_image) {\n        resource_image_written((uint64_t)(uintptr_t)s.img->image, s.img->addr);',
     '''    if (to_image) {
        native_copy_destination(ex, &s, VK_NATIVE_INIT_BUFFER_COPY);
        resource_image_written((uint64_t)(uintptr_t)s.img->image, s.img->addr);''', 1),
    ('    ex->recorded++;\n    resource_image_written((uint64_t)(uintptr_t)d.img->image, d.img->addr);',
     '''    ex->recorded++;
    native_copy_destination(ex, &d, VK_NATIVE_INIT_IMAGE_COPY);
    resource_image_written((uint64_t)(uintptr_t)d.img->image, d.img->addr);''', 1),
])

edit("vk_cpu_sample_source.inc", [
    ('''    static uint8_t reported[2]; // Metadata only, under the texture lock.
    if (reported[retained] >= 4) return;
    reported[retained]++;''',
     '''    // Startup and later route windows have separate bounded budgets.
    uint64_t frame = frames_now();
    static uint8_t reported[16][2]; // Metadata only, under the texture lock.
    unsigned window = frame / 300 < 15 ? (unsigned)(frame / 300) : 15;
    if (reported[window][retained] >= 4) return;
    reported[window][retained]++;''', 1),
])

files = sorted("runtime/" + p.name for p in lane.iterdir() if p.is_file())
(root / "lane.json").write_text(json.dumps({"files": files, "layout_changes": False}, indent=2) + "\n",
                                encoding="utf-8")
