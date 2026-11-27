
from pathlib import Path
p=Path("build/resource-core-hybrid-12e")
original=p.parent/"resource-core-hybrid-12d/inputs/runtime"
dest=p/"part-source/runtime"
dest.mkdir(parents=True,exist_ok=True)
def src(name):
    return (original/name).read_text(encoding="utf8")
def write(name, body):
    (dest/name).write_text(body,encoding="utf8",newline="\n")
def edit(body, old, new, count=1):
    assert body.count(old)==count, (old,body.count(old))
    return body.replace(old,new)

name="vk_texture_uses.h"
body=src(name)
body=edit(body,"uint32_t handover;\n    TextureEffectPart", "uint32_t handover, material_nodes;\n    TextureEffectPart")
body=edit(body,"    uint64_t last_batch;\n", "    uint64_t last_batch, required_upload;\n    int upload_max_dirty;\n")
body=edit(body,"uint32_t nodes, batches, publications, native_nodes, output_nodes;", """uint32_t nodes, batches, publications, native_nodes, output_nodes;
    uint32_t open_material_nodes, sealed_material_nodes, present_material_nodes;
    uint32_t peak_open_material, peak_sealed_material, peak_publication_material;
    uint32_t peak_single_part, peak_batches, peak_native, peak_output;
    uint32_t prefix_reports;
    uint64_t prefixes, retired_parts, retired_material_nodes;""")
body=edit(body,'    if (texture_uses.nodes == TEXTURE_USE_LIMIT) rt_fatal("vk: recorded material-use capacity exhausted");',"""    if (texture_uses.nodes == TEXTURE_USE_LIMIT)
        rt_fatal("vk: recorded material-use capacity exhausted (open=%u sealed=%u publications=%u batches=%u)",
                 texture_uses.open_material_nodes, texture_uses.sealed_material_nodes,
                 texture_uses.nodes - texture_uses.open_material_nodes - texture_uses.sealed_material_nodes - texture_uses.present_material_nodes,
                 texture_uses.batches);""")
anchor="static void texture_use_unlink(TextureUseNode *node) {"
body=edit(body,anchor,"""static void texture_batch_insert(TextureUseBatch *batch, TextureMaterialInstance *instance, const TextureMaterialUse *previous) {
    const uint32_t before = texture_uses.nodes;
    texture_use_insert(&batch->head, batch->buckets, instance, previous);
    const uint32_t added = texture_uses.nodes - before;
    batch->material_nodes += added;
    texture_uses.open_material_nodes += added;
    if (batch->material_nodes > texture_uses.peak_single_part)
        texture_uses.peak_single_part = batch->material_nodes;
    if (texture_uses.open_material_nodes > texture_uses.peak_open_material)
        texture_uses.peak_open_material = texture_uses.open_material_nodes;
}

"""+anchor)
stop=body.index("static void texture_use_unlink(")
import re
body=body[:stop]+re.sub(r"texture_use_insert\(&batch->head, batch->buckets, ([^;\n]+)\);",r"texture_batch_insert(batch, \1);",body[stop:])
body=edit(body,"    texture_uses.batches++;\n    return batch;", """    texture_uses.batches++;
    if (texture_uses.batches > texture_uses.peak_batches) texture_uses.peak_batches = texture_uses.batches;
    return batch;""")
body=edit(body,"    *link = batch->active_next; batch->active_next = NULL;", """    *link = batch->active_next; batch->active_next = NULL;
    texture_uses.open_material_nodes -= batch->material_nodes;""")
body=edit(body,"        texture_uses.native_nodes++;\n", """        texture_uses.native_nodes++;
        if (texture_uses.native_nodes > texture_uses.peak_native) texture_uses.peak_native = texture_uses.native_nodes;
""")
start=body.index("void vk_texture_sampler_prefix_complete(")
body=body[:start]+body[body.index("static void texture_native_uses_release",start):]
anchor="static void texture_publication_native_updates(TextureImagePublication *publication) {"
body=edit(body,anchor,'#include "texture_table_view_hold.inc"\n\n'+anchor)
body=edit(body,'    if (node->publication_refs) rt_fatal("vk: removing a referenced material publication");',"""    if (node->publication_refs) rt_fatal("vk: removing a referenced material publication");
    if (node->use.instance->upload_sequence && node->use.instance->upload_sequence == publication->required_upload)
        publication->upload_max_dirty = 1;""")
body=edit(body,"            replacement->publication_refs++;","""            replacement->publication_refs++;
            if (instance->upload_sequence > publication->required_upload)
                publication->required_upload = instance->upload_sequence;""")
body=edit(body,"""        if (!node->publication_refs) texture_publication_use_remove(publication, node);
    }
    unlock();
}""","""        if (!node->publication_refs) texture_publication_use_remove(publication, node);
    }
    if (publication->upload_max_dirty) {
        uint64_t latest = 0;
        for (const TextureUseNode *node = publication->head; node; node = node->next) {
            const uint64_t sequence = node->use.instance->upload_sequence;
            if (sequence > latest) latest = sequence;
        }
        publication->required_upload = latest;
        publication->upload_max_dirty = 0;
    }
    unlock();
}""")
body=edit(body,"""        for (const TextureSamplerUse *set = batch->samplers; set; set = set->next) {
            for (const TextureUseNode *p = set->sealed_images ? set->sealed_images->head : NULL; p; p = p->next)
                if (p->use.instance->upload_sequence > upload_submitted)
                    rt_fatal("vk: pooled material upload was not submitted before its consumer");
        }
        batch->upload_submitted = upload_submitted;""","""        for (const TextureSamplerUse *set = batch->samplers; set; set = set->next) {
            const TextureImagePublication *manifest = set->sealed_images;
            if (manifest && (manifest->upload_max_dirty || manifest->required_upload > upload_submitted))
                rt_fatal("vk: pooled material upload was not submitted before its consumer");
        }
        texture_uses.sealed_material_nodes += batch->material_nodes;
        if (texture_uses.sealed_material_nodes > texture_uses.peak_sealed_material)
            texture_uses.peak_sealed_material = texture_uses.sealed_material_nodes;
        batch->upload_submitted = upload_submitted;""")
# No users follow a terminal batch state to mutate its storage.
for state in ("HANDED","ABANDONED"):
    old=f"""    uint32_t expected = TEXTURE_BATCH_SEALED;
    if (!__atomic_compare_exchange_n(&batch->handover, &expected, TEXTURE_BATCH_{state}, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();
    if (batch->effect_part)
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_{state}, __ATOMIC_RELEASE);
    if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_{state});"""
    new=f"""    if (__atomic_load_n(&batch->handover, __ATOMIC_RELAXED) != TEXTURE_BATCH_SEALED) abort();
    if (batch->effect_part)
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_{state}, __ATOMIC_RELEASE);
    if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_{state});
    __atomic_store_n(&batch->handover, TEXTURE_BATCH_{state}, __ATOMIC_RELEASE);"""
    body=edit(body,old,new)
start=body.index("static void texture_use_completed_locked(void)")
end=body.index("void vk_texture_uses_complete(",start)
body=body[:start]+"""static void texture_use_batch_settle(TextureUseBatch *batch, uint32_t state) {
    if (state == TEXTURE_BATCH_ABANDONED) texture_use_nodes_cancel(batch->head);
    else {
        // This proof belongs to this exact handed part. It must not advance the guest scene fence or run its
        // deferred writeback, report, event or visibility callbacks.
        if (batch->effect_part) __atomic_store_n(&batch->effect_part->completed, 1, __ATOMIC_RELEASE);
        RcLifetimeCompletion done = {0};
        texture_material_require(rc_lifetime_completion_add(&done, TEXTURE_MATERIAL_GRAPHICS_DOMAIN, batch->queue_point));
        for (TextureUseNode *p = batch->head; p;) {
            TextureUseNode *next = p->next;
            texture_use_unlink(p);
            texture_material_require(texture_material_use_submit(&p->use, batch->upload_submitted, &done));
            texture_material_require(texture_material_use_complete(&p->use, texture_uses.upload_completed, &done));
            free(p);
            texture_uses.nodes--;
            p = next;
        }
    }
    texture_uses.sealed_material_nodes -= batch->material_nodes;
    texture_native_uses_release(batch);
    free(batch);
    texture_uses.batches--;
}

static void texture_use_completed_locked(void) {
    while (texture_uses.sealed_head) {
        TextureUseBatch *batch = texture_uses.sealed_head;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_ABANDONED &&
            (state != TEXTURE_BATCH_HANDED || batch->fence > texture_uses.completed)) break;
        texture_uses.sealed_head = batch->next;
        texture_use_batch_settle(batch, state);
    }
    if (!texture_uses.sealed_head) texture_uses.sealed_tail = NULL;
}
"""+body[end:]
start=body.index("void vk_texture_effect_parts_complete_before(")
end=body.index("void vk_texture_effect_parts_idle(",start)
body=body[:start]+"""void vk_texture_uses_prefix_complete(uint64_t queue_point, uint64_t upload_completed) {
    if (!queue_point) return;
    lock();
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    const uint32_t open = texture_uses.open_material_nodes;
    const uint32_t sealed = texture_uses.sealed_material_nodes;
    const uint32_t publications = texture_uses.nodes - open - sealed - texture_uses.present_material_nodes;
    const uint32_t native = texture_uses.native_nodes, output = texture_uses.output_nodes;
    if (publications > texture_uses.peak_publication_material) texture_uses.peak_publication_material = publications;
    TextureUseBatch **link = &texture_uses.sealed_head, *last = NULL;
    uint32_t parts = 0;
    while (*link) {
        TextureUseBatch *batch = *link;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_HANDED || !batch->queue_point || batch->queue_point > queue_point) {
            last = batch;
            link = &batch->next;
            continue;
        }
        *link = batch->next;
        texture_use_batch_settle(batch, state);
        parts++;
    }
    texture_uses.sealed_tail = last;
    const uint64_t prefix = ++texture_uses.prefixes;
    const uint32_t retired = sealed - texture_uses.sealed_material_nodes;
    texture_uses.retired_parts += parts;
    texture_uses.retired_material_nodes += retired;
    if ((prefix <= 8 || !(prefix % 64)) && texture_uses.prefix_reports < 192) {
        const char *trace = cfg_get("NX2NAVI_RECORDING_PART_TRACE");
        if (trace && *trace == '1') {
            texture_uses.prefix_reports++;
            rt_log("resource-core recording-part retired prefix=%llu queue_point=%llu upload_completed=%llu "
                   "parts=%u parts_total=%llu material=%u material_total=%llu native=%u output=%u "
                   "open_material=%u sealed_material=%u publication_material=%u present_material=%u remaining_sealed_material=%u "
                   "peak_single=%u peak_open=%u peak_sealed=%u peak_publication=%u peak_batches=%u peak_native=%u peak_output=%u",
                   (unsigned long long)prefix, (unsigned long long)queue_point, (unsigned long long)upload_completed,
                   parts, (unsigned long long)texture_uses.retired_parts, retired,
                   (unsigned long long)texture_uses.retired_material_nodes, native - texture_uses.native_nodes,
                   output - texture_uses.output_nodes, open, sealed, publications, texture_uses.present_material_nodes, texture_uses.sealed_material_nodes,
                   texture_uses.peak_single_part, texture_uses.peak_open_material, texture_uses.peak_sealed_material,
                   texture_uses.peak_publication_material, texture_uses.peak_batches, texture_uses.peak_native,
                   texture_uses.peak_output);
        }
    }
    content_collect(64);
    unlock();
}

"""+body[end:]
body=edit(body,"""            *link = batch->active_next;
            if (vk_gpu_output""", """            *link = batch->active_next;
            texture_uses.open_material_nodes -= batch->material_nodes;
            if (vk_gpu_output""")
body=edit(body,"""        *link = batch->next;
        texture_use_nodes_cancel(batch->head);
        texture_native_uses_release(batch); free(batch); texture_uses.batches--;
""","""        *link = batch->next;
        texture_use_batch_settle(batch, TEXTURE_BATCH_ABANDONED);
""")
body=edit(body,"""            TextureUseBatch *next = batch->active_next;
            texture_use_nodes_cancel""","""            TextureUseBatch *next = batch->active_next;
            texture_uses.open_material_nodes -= batch->material_nodes;
            texture_use_nodes_cancel""")
write(name,body)
name="vk_native_output_texture.inc"
body=edit(src(name),"    texture_uses.output_nodes++;","""    texture_uses.output_nodes++;
    if (texture_uses.output_nodes > texture_uses.peak_output) texture_uses.peak_output = texture_uses.output_nodes;""")
write(name,body)
name="vk_present_source_texture.inc"
body=edit(src(name),"    texture_uses.nodes++;","    texture_uses.nodes++;\n    texture_uses.present_material_nodes++;")
body=edit(body,"        texture_uses.nodes--;","        texture_uses.nodes--;\n        texture_uses.present_material_nodes--;")
write(name,body)
name="vk_texture_lifetime.h"
body=edit(src(name),"""void vk_texture_effect_parts_complete_before(uint64_t queue_point);
void vk_texture_sampler_prefix_complete(uint64_t queue_point);""","""void vk_texture_uses_prefix_complete(uint64_t queue_point, uint64_t upload_completed);""")
write(name,body)
name="vk_sync.c"
body=edit(src(name),"""    vk_texture_effect_parts_complete_before(point);
    vk_texture_sampler_prefix_complete(point);""","""    const uint64_t upload_completed = vk_upload_collect_completed();
    vk_texture_uses_prefix_complete(point, upload_completed);""")
body=edit(body,"typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;", """typedef struct {
    VkCommandBuffer cb;
    uint64_t fence;
    int split_sealed;
} CmdSlot;""")
body=edit(body,"            slots[i].fence = fence;\n", "            slots[i].fence = fence;\n            slots[i].split_sealed = 0;\n")
body=edit(body,"    s->fence = fence;\n    return nslots++;", "    s->fence = fence;\n    s->split_sealed = 0;\n    return nslots++;")
a=body.index("typedef struct {\n    VkCommandBuffer commands[PART_CBS + 2];")
b=body.index("    VkCtx *c = vk_ctx();",a)
body=body[:a]+"""static VkCommandBuffer split_part(int exec, RcRegistryPosition through);
VkCommandBuffer vk_sync_split(void) { return split_part(0, (RcRegistryPosition){0}); }
// The part that ends here is the last with the submission's own commands: it signals the executed timeline.
VkCommandBuffer vk_sync_split_exec(void) { return split_part(1, (RcRegistryPosition){0}); }

static VkCommandBuffer split_part(int exec, RcRegistryPosition through) {
"""+body[b:]
body=edit(body,"""    if (prefix) {
        prefix->count = si.commandBufferInfoCount;
        for (uint32_t i = 0; i < prefix->count; i++) prefix->commands[i] = cbi[i].commandBuffer;
    }""","""    // Resolve main-pool command buffers by the actual sealed submission list. Worker command
    // pools have their own owner; they retire from the normal scene timeline.
    for (int slot = 0; slot < nslots; ++slot) {
        if (slots[slot].fence != cur_fence || slots[slot].split_sealed) continue;
        for (uint32_t i = 0; i < si.commandBufferInfoCount; ++i) {
            if (cbi[i].commandBuffer == slots[slot].cb) {
                slots[slot].split_sealed = 1;
                break;
            }
        }
    }""")
a=body.index("static void descriptor_prefix_recycle(")
b=body.index("int vk_sync_descriptor_prefix(",a)
body=body[:a]+"""static void descriptor_prefix_recycle(uint64_t scene) {
    // All earlier split submission lists crossed this graphics marker. The unfinished current
    // tail stays owned even if it shares the same original scene and logical fence.
    for (int slot = 0; slot < nslots; ++slot) {
        if (slot != cur_slot && slots[slot].fence == scene && slots[slot].split_sealed) {
            slots[slot].fence = 0;
            slots[slot].split_sealed = 0;
        }
    }
}

"""+body[b:]
body=edit(body,"""    DescriptorPrefixCommands prefix = {0};
    if (has_commands) *tail = split_part(0, through, &prefix);""", """    if (has_commands || npart_cbs) *tail = split_part(0, through);""")
body=edit(body,"    descriptor_prefix_recycle(&prefix, through.scene);","    descriptor_prefix_recycle(through.scene);")
write(name,body)
name="vk_memory.c"
anchor="void vk_upload_progress(uint64_t *submitted, uint64_t *completed) {"
body=edit(src(name),anchor,"""uint64_t vk_upload_collect_completed(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    VkCtx *c = vk_ctx();
    if (c && !vk_device_is_lost()) retire(c, 0);
    const uint64_t completed = done_seq;
    plat_rmutex_unlock(&cmd_lock);
    return completed;
}

"""+anchor)
write(name,body)
name="vk.h"
body=edit(src(name),"void vk_upload_progress(uint64_t *submitted, uint64_t *completed);","""void vk_upload_progress(uint64_t *submitted, uint64_t *completed);
uint64_t vk_upload_collect_completed(void);""")
write(name,body)

# Retire only the ordered draw resources whose commands already crossed the marker. The normal scene still owns
# their host-visible reconciliation. This is applied after the independent table source has been staged.
def draw(body):
    start=body.index("static void cb_finish(")
    gpu=body.index("    for (int i = 0; i < r->npools; i++) {",start)
    end=body.index("static void cb_done(",gpu)
    completed=body[start:gpu].replace("    VkCtx *c = vk_ctx();\n","")
    resources=body[gpu:end]
    resources=edit(resources,"    free(r->written), free(r->pools), free(r->chunks), free(r);\n}", """    free(r->pools);
    free(r->chunks);
    r->pools = NULL;
    r->chunks = NULL;
    r->packets = NULL;
    r->images = NULL;
    r->regular_arena = NULL;
    r->npools = 0;
    r->nchunks = 0;
}""")
    body=body[:start]+"""static void cb_release_gpu_resources(CbRes *r) {
    VkCtx *c = vk_ctx();
"""+resources+completed+"""    cb_release_gpu_resources(r);
    free(r->written);
    free(r);
}

"""+body[end:]
    anchor="// Backend helper dispatches record their own layouts and descriptors outside bind_resources."
    return edit(body,anchor,"""void vk_exec_draw_prefix_complete(VkExec *ex) {
    DrawCtx *d = ex->dc;
    CbRes *r = d->res;
    if (!r || d->res_fence != ex->fence) return;
    // A later original operation needs its own recording owner. Older prepared packets fail their owner check.
    // The scene callback keeps the old owner and its CPU reconciliation data until the original fence.
    d->res = NULL;
    d->res_fence = 0;
    cb_release_gpu_resources(r);
}

"""+anchor)
write("vk_exec_draw.c",draw(src("vk_exec_draw.c")))
name="vk_exec.h"
body=edit(src(name),"void vk_exec_draw_new_cb(void);","""void vk_exec_draw_new_cb(void);
void vk_exec_draw_prefix_complete(VkExec *);""")
write(name,body)
name="vk_exec.c"
body=edit(src(name),"""    const int ready = vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, point);
    if (tail) {""","""    const int ready = vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, point);
    if (ready && tail) {
        vk_exec_draw_prefix_complete(ex);
        // These exact temporary views came from begin-rendering arguments in the retired prefix.
        // Current authored targets retain their image; a new pass resolves a new view if needed.
        ViewEnt *views = ex->views;
        for (int i = 0; i < ex->nviews; ++i) vkDestroyImageView(vk_ctx()->device, views[i].view, NULL);
        ex->nviews = 0;
    }
    if (tail) {""")
body=edit(body,"""                if (progressed) op_again(ex, h);
                if (vk_exec_draw_prefix_requested(ex))""","""                if (progressed) {
                    op_again(ex, h);
                    if (vk_texture_deferred_take() && !vk_exec_draw_prefix_requested(ex) &&
                        vk_exec_effects_prefix_unrecorded())
                        op_again(ex, h);
                }
                if (vk_exec_draw_prefix_requested(ex))""")
write(name,body)

