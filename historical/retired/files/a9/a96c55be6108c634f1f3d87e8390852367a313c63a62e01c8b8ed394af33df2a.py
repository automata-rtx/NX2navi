from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
stage=Path('build/private-descriptor-grant')
draw='runtime/vk_exec_draw.c'
changes={}
def edit(file, a, b): changes.setdefault(file,[]).append((a,b))
edit(draw,'''struct CbRes {
    Chunk *chunks;''','''typedef struct DrawDescriptorCell {
    VkDescriptorSetLayout layout;
    VkDescriptorSet set;
    struct DrawDescriptorCell *unused_next;
} DrawDescriptorCell;

enum { DRAW_DESCRIPTOR_SETS_PER_POOL = 256 };
typedef struct DrawDescriptorPool {
    VkDescriptorPool pool;
    RcBudgetTicket budget;
    struct DrawDescriptorPool *next, *active_next;
    uint64_t scene;
    uint32_t allocated;
    DrawDescriptorCell cells[DRAW_DESCRIPTOR_SETS_PER_POOL];
} DrawDescriptorPool;

typedef struct {
    CbRes *owner;
    const VkPipeInfo *info;
    uint64_t ordinal;
    DrawDescriptorCell *set[2];
} DrawDescriptorGrant;

static _Thread_local DrawDescriptorGrant *descriptor_binding_grant;
static void draw_descriptor_pools_complete(CbRes *);

struct CbRes {
    Chunk *chunks;''')
edit(draw,'''    VkDescriptorPool *pools;
    int npools, cpools;''','''    DrawDescriptorPool *pools;
    DrawDescriptorCell *unused_descriptors;''')
edit(draw,'''static VkDescriptorPool spare_pool[SPARE_POOLS];''','''static DrawDescriptorPool *spare_pool[SPARE_POOLS];
static PlatOnce descriptor_reclaimer_once = PLAT_ONCE_INIT;
static int descriptor_stopped;
static unsigned descriptor_destroying;
static DrawDescriptorPool *active_descriptor_pools;''')
edit(draw,'''    for (int i = 0; i < r->npools; i++) {
        vkResetDescriptorPool(c->device, r->pools[i], 0);
        plat_mutex_lock(&spare_lock);
        int kept = nspare_pool < SPARE_POOLS;
        if (kept) spare_pool[nspare_pool++] = r->pools[i];
        plat_mutex_unlock(&spare_lock);
        if (!kept) vkDestroyDescriptorPool(c->device, r->pools[i], NULL);
    }''','''    draw_descriptor_pools_complete(r);''')
edit(draw,'''    free(r->written), free(r->pools), free(r->chunks), free(r);''','''    free(r->written), free(r->chunks), free(r);''')
edit(draw,'''    RWT_CHAIN(work_cleanup,RWT_REGION_COMPLETION);
    VkCtx *c = vk_ctx();
    if (r->gpa_writes) {''','''    RWT_CHAIN(work_cleanup,RWT_REGION_COMPLETION);
    if (r->gpa_writes) {''')
edit(draw,'''    for (int i = 0; i < nspare_pool; i++) vkDestroyDescriptorPool(c->device, spare_pool[i], NULL);
    nspare_pool = 0;''','''    vk_exec_draw_descriptor_shutdown();''')
source=Path(draw).read_text(encoding='utf-8'); begin=source.index('static VkDescriptorSet alloc_set(')
end=source.index('static void support_in(',begin)
edit(draw,source[begin:end],(stage/'allocator.txt').read_text(encoding='utf-8-sig'))
edit(draw,'''            if (set1_first) {
                VkDescriptorSet set = alloc_set(ex, info->set_layout1);''','''            if (set1_first && !info->push1) {
                VkDescriptorSet set = draw_descriptor_bind_set(ex, info, 1);
                if (!set) {
                    vk_exec_required_graphics_unavailable(ex, 0, "prepared empty descriptor set is unavailable");
                    return;
                }''')
edit(draw,'''                set = alloc_set(ex, sl);
                write_set(info, s, set, ds, w, i0, i1);''','''                set = draw_descriptor_bind_set(ex, info, s);
                if (!set) {
                    vk_exec_required_graphics_unavailable(ex, 0, "prepared descriptor set is unavailable");
                    return;
                }
                write_set(info, s, set, ds, w, i0, i1);''')
edit(draw,'''    VkGraphicsPipelineUse use;
    VkExecPoolGrant *pool_grant;''','''    VkGraphicsPipelineUse use;
    DrawDescriptorGrant descriptors;
    VkExecPoolGrant *pool_grant;''')
edit(draw,'''    graphics_device_pointers_release(draw);
    vk_exec_pool_index_inputs_commit(draw, 0);
    vk_exec_storage_phase_cancel(&draw->storage);''','''    graphics_device_pointers_release(draw);
    vk_exec_pool_index_inputs_commit(draw, 0);
    draw_descriptor_grant_release(&draw->descriptors);
    vk_exec_storage_phase_cancel(&draw->storage);''')
edit(draw,'''    vk_pipeline_graphics_cancel(&draw->wait);
    vk_pipeline_graphics_release(&draw->use);
    draw->feedback_selected = 0;''','''    draw_descriptor_grant_release(&draw->descriptors);
    vk_pipeline_graphics_cancel(&draw->wait);
    vk_pipeline_graphics_release(&draw->use);
    draw->feedback_selected = 0;''')
anchor='static VkExecGraphicsResult graphics_draw_select(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,'
edit(draw,anchor,(stage/'prepare.txt').read_text(encoding='utf-8-sig')+anchor)
edit(draw,'''    result = graphics_vertices_select(ex, draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY || draw->storage) return result;
    VkExecStoragePhaseInput storage = {.info = draw->use.info};
    return vk_exec_storage_phase_prepare(ex, draw->opcode, &storage, 1, ordered, &draw->storage);''','''    result = graphics_vertices_select(ex, draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (!draw->storage) {
        VkExecStoragePhaseInput storage = {.info = draw->use.info};
        result = vk_exec_storage_phase_prepare(ex, draw->opcode, &storage, 1, ordered, &draw->storage);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    return graphics_descriptors_ready(ex, draw, ordered);''')
edit(draw,'''        if (scoped_pool) old_pool = vk_exec_pool_bind_enter((VkExecPoolBindScope){info, draw->pool_grant, draw->opcode});
        bind_resources(ex, info);
        if (scoped_pool) vk_exec_pool_bind_enter(old_pool);''','''        if (scoped_pool) old_pool = vk_exec_pool_bind_enter((VkExecPoolBindScope){info, draw->pool_grant, draw->opcode});
        DrawDescriptorGrant *previous = descriptor_binding_grant;
        descriptor_binding_grant = draw && !draw->fallback && !draw->compatibility ? &draw->descriptors : NULL;
        bind_resources(ex, info);
        descriptor_binding_grant = previous;
        if (scoped_pool) vk_exec_pool_bind_enter(old_pool);''')
edit(draw,'''    if (vk_exec_recording_failed()) return;
    VkExecBufferScratchReceipt *buffer_scratch = buffer_scratch_recording(ex);''','''    if (vk_exec_recording_failed()) return;
    if (descriptor_binding_grant && descriptor_binding_grant->info != info) {
        vk_exec_required_graphics_unavailable(ex, 0, "prepared graphics descriptor layout changed");
        return;
    }
    VkExecBufferScratchReceipt *buffer_scratch = buffer_scratch_recording(ex);''')
edit(draw,'''    if (draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    int index_current''','''    if (!draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors)) return 0;
    if (draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    int index_current''')
edit('runtime/vk_exec.h','''void vk_exec_draw_scratch_shutdown(void);''','''void vk_exec_draw_scratch_shutdown(void);
void vk_exec_draw_descriptor_shutdown(void);''')
edit('runtime/vk_backend.c','''    vk_exec_draw_scratch_shutdown();
    vk_exec_draw_fallback_shutdown();''','''    vk_exec_draw_scratch_shutdown();
    vk_exec_draw_descriptor_shutdown();
    vk_exec_draw_fallback_shutdown();''')
patch=[];digests={}
for name,replacements in changes.items():
    data=Path(name).read_bytes();orig=data.decode().replace('\r\n','\n'); text=orig
    for a,b in replacements:
        assert text.count(a)==1,(name,a[:180],text.count(a))
        text=text.replace(a,b,1)
    final=(text.replace('\n','\r\n') if b'\r\n' in data else text).encode()
    dst=stage/'edit'/name;dst.parent.mkdir(parents=True,exist_ok=True);dst.write_bytes(final)
    patch.extend(unified_diff(data.decode().splitlines(keepends=True),final.decode().splitlines(keepends=True),'a/'+name,'b/'+name))
    digests[name]=[sha256(data).hexdigest(),sha256(final).hexdigest()]
p=stage/'reviewed.patch';p.write_bytes(''.join(patch).encode());digests['patch']=sha256(p.read_bytes()).hexdigest()
(stage/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n');print(json.dumps(digests,indent=2))
