"""Compose the immutable finite GPA table path on the accepted graphics frontier."""
from hashlib import sha256
from pathlib import Path
import json

HERE=Path(__file__).resolve().parent
PARENT=HERE.parent/'resource-core-hybrid-finite-mirror-ordered'
BASE=PARENT/'baseline-8ef0d12d/runtime'
CHANGED=PARENT/'inputs/runtime'
DEST=HERE/'lane/runtime'
DEST.mkdir(parents=True,exist_ok=True)
pinned=json.loads((PARENT/'input-manifest.json').read_text())['effective_source_inputs']
files={}
def get(name):
    p=CHANGED/name if (CHANGED/name).is_file() else BASE/name
    data=p.read_bytes()
    assert sha256(data).hexdigest()==pinned[f'runtime/{name}'],name
    return data.decode('utf8').replace('\r\n','\n')
def put(name,body):
    p=DEST/name
    p.write_text(body,encoding='utf8',newline='\n')
    files[f'runtime/{name}']={'sha256':sha256(p.read_bytes()).hexdigest()}
def edit(body,old,new):
    assert body.count(old)==1,(old,body.count(old))
    return body.replace(old,new)

h=get('vk_gpa.h')
h=edit(h,'#include "vk.h"','#include "vk.h"\n#include "vk_regular_buffer.h"')
anchor='#define VK_GPA_CB_SLOT 0x40   // res.json cb_slot of the table (translator ResourceManager.DeviceAddressTableCbSlot)'
h=edit(h,anchor,anchor+'''
typedef struct {
    void *owner;
    VkRegularBufferStorage kind;
    VkDeviceMemory memory;
    uint64_t offset, size;
    int external;
} VkGpaSourceOwner;
typedef struct {
    VkDeviceMemory memory;
    uint64_t offset, size;
    int external;
} VkGpaNativeRange;
#define VK_GPA_NATIVE_RANGES 32u
typedef struct {
    VkGpaNativeRange ranges[VK_GPA_NATIVE_RANGES];
    uint32_t count;
    int complete;
} VkGpaNativeFootprint;
typedef struct VkGpaBinding VkGpaBinding;
typedef struct VkGpaWriteScope VkGpaWriteScope;''')
h=edit(h,'typedef struct VkGpaWriteScope VkGpaWriteScope;\ntypedef struct { uint64_t addr, size; } VkGpaEffectRange;',
    'typedef struct { uint64_t addr, size; } VkGpaEffectRange;')
h=edit(h,'VkDescriptorBufferInfo vk_gpa_info(void);  // the whole table, for a storage descriptor','''VkDescriptorBufferInfo vk_gpa_info(void);  // the compatibility table
// Select the exact current table generation while the pool registry excludes remap and mirror eviction.
VkGpaBinding *vk_gpa_bind_locked(VkGpaWriteScope *, RcRegistryPosition, VkDescriptorBufferInfo *, uint64_t *,
                                 VkGpaNativeFootprint *);
VkGpaBinding *vk_mem_gpa_binding(VkGpaWriteScope *, RcRegistryPosition, uint64_t topology, VkDescriptorBufferInfo *,
                                uint64_t *, VkGpaNativeFootprint *);
void vk_gpa_binding_retain(VkGpaBinding *);
void vk_gpa_binding_release(VkGpaBinding *);
void vk_gpa_binding_confirm(VkGpaWriteScope *, VkGpaBinding *);''')
h=edit(h,'uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence);',
'''uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);''')
h=edit(h,'                          uint64_t canonical_lo, uint64_t canonical_hi);',
'''                          uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner);''')
h=edit(h,'uint32_t vk_gpa_remap(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence);',
'''uint32_t vk_gpa_remap(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);''')
h=edit(h,'uint32_t vk_gpa_remap_plain(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence);',
'''uint32_t vk_gpa_remap_plain(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);''')
put('vk_gpa.h',h)
c=get('vk_gpa.c')
c=edit(c,'#include "vk_gpa.h"','#include "vk_gpa.h"\n#include "vk_regular_device_buffer.h"')
c=edit(c,'#define PAGE_SHIFT 12','#define PAGE_SHIFT 12\n#define GPA_TABLE_PAGE_WORDS 1024u\n#define GPA_TABLE_PAGES ((WORDS + GPA_TABLE_PAGE_WORDS - 1) / GPA_TABLE_PAGE_WORDS)')
c=edit(c,'''    struct { uint64_t lo, hi, canonical_lo, canonical_hi; uint32_t next, prev; int cpu_visible; } authority[RECS];
    uint32_t authority_head;''','''    struct {
        uint64_t lo, hi, canonical_lo, canonical_hi;
        uint32_t next, prev;
        int cpu_visible;
        VkGpaSourceOwner source, twin;
        uint64_t buffer_base, twin_base;
    } authority[RECS];
    uint32_t authority_head;
    uint32_t pages_by_record[RECS];
    uint64_t topology, page_changed[GPA_TABLE_PAGES];''')
c=edit(c,'''    int whole_domain;
    GpaSceneManifest *manifest;''','''    int whole_domain;
    RcRegistryPosition position;
    uint64_t immutable_topology;
    GpaSceneManifest *manifest;''')
c=edit(c,'''static void write_scope_mapping(VkGpaWriteScope *scope, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi) {
    if(scope->manifest)''','''static void write_scope_mapping(VkGpaWriteScope *scope, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi) {
    if (scope->immutable_topology) return;
    if(scope->manifest)''')
c=edit(c,'''static void authority_map_alias(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi) {''','''static void authority_map_alias(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner source) {''')
c=edit(c,'''        .canonical_hi=canonical_hi,.next=G.authority_head,.cpu_visible=cpu_visible};''','''        .canonical_hi=canonical_hi,.next=G.authority_head,.cpu_visible=cpu_visible,.source=source};''')
c=edit(c,'''static void authority_map(uint32_t rec,uint64_t lo,uint64_t hi,int cpu_visible) {
    authority_map_alias(rec,lo,hi,cpu_visible,0,0);''','''static void authority_map(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible, VkGpaSourceOwner source) {
    authority_map_alias(rec,lo,hi,cpu_visible,0,0,source);''')
c=edit(c,'''    scope->whole_domain=whole_domain;''','''    scope->whole_domain=whole_domain;
    scope->position=position;''')
c=edit(c,'''static void put(uint32_t word, uint32_t v) {
    G.cpu[word] = v;
    __atomic_store_n(&G.gpu[word], v, __ATOMIC_RELAXED);
}''','''static void put(uint32_t word, uint32_t v) {
    if (G.cpu[word] == v) return;
    if (!++G.topology) rt_fatal("vk_gpa: topology generation exhausted");
    G.page_changed[word / GPA_TABLE_PAGE_WORDS] = G.topology;
    G.cpu[word] = v;
    __atomic_store_n(&G.gpu[word], v, __ATOMIC_RELAXED);
}

static uint32_t page_word(uint64_t page, int alloc);
#include "vk_gpa_table_binding.inc"''')
c=edit(c,'''static void page_put(uint32_t w, uint32_t r) {
    uint32_t blk = (w - L2_WORD) / L2_N, old = G.cpu[w];''','''static void page_put(uint32_t w, uint32_t r) {
    uint32_t blk = (w - L2_WORD) / L2_N, old = G.cpu[w];
    if (old == r) return;
    if (old && !G.pages_by_record[old]--) rt_fatal("vk_gpa: missing old mapped page");
    if (r) G.pages_by_record[r]++;''')
c=edit(c,'''uint32_t vk_gpa_map_alias(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence,
                          uint64_t canonical_lo, uint64_t canonical_hi) {''',
'''uint32_t vk_gpa_map_alias(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence,
                          uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner source) {''')
c=edit(c,'''    authority_map_alias(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, cpu_visible_after_fence, canonical_lo, canonical_hi);''','''    authority_map_alias(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, cpu_visible_after_fence, canonical_lo, canonical_hi, source);
    G.authority[r].buffer_base = buf_lo;''')
c=edit(c,'''uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence) {
    return vk_gpa_map_alias(lo, hi, buf, buf_lo, cpu_visible_after_fence, 0, 0);''','''uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner source) {
    return vk_gpa_map_alias(lo, hi, buf, buf_lo, cpu_visible_after_fence, 0, 0, source);''')
c=edit(c,'''                      int cpu_visible_after_fence) {''','''                      int cpu_visible_after_fence, VkGpaSourceOwner source) {''')
c=edit(c,'''    authority_map(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, visible);''','''    if (old_rec && twins && keep_twin && (G.authority[old_rec].source.owner != source.owner ||
        G.authority[old_rec].source.kind != REGULAR_STORAGE_NATIVE_POOL))
        source = (VkGpaSourceOwner){0};
    authority_map(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, visible, source);
    G.authority[r].buffer_base = buf_lo;
    if (old_rec && twins && keep_twin && twin != dev - buf_lo) {
        G.authority[r].twin = G.authority[old_rec].source;
        G.authority[r].twin_base = G.authority[old_rec].buffer_base;
    }''')
for name,keep in (('vk_gpa_remap',1),('vk_gpa_remap_plain',0)):
    c=edit(c,f'''uint32_t {name}(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence) {{
    return remap(lo, hi, old_rec, buf, buf_lo, {keep}, cpu_visible_after_fence);''',f'''uint32_t {name}(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner source) {{
    return remap(lo, hi, old_rec, buf, buf_lo, {keep}, cpu_visible_after_fence, source);''')
c=edit(c,'''    destroy_storage(c);
    memset(&G, 0, sizeof G);''','''    gpa_bindings_shutdown(c);
    destroy_storage(c);
    memset(&G, 0, sizeof G);''')
put('vk_gpa.c',c)
header=get('vk_regular_buffer.h')
header=edit(header,'    REGULAR_STORAGE_NATIVE_MIRROR','    REGULAR_STORAGE_NATIVE_MIRROR,\n    REGULAR_STORAGE_GPA_TABLE')
put('vk_regular_buffer.h',header)

mem=get('vk_memory.c')
a='static void pool_fini(pool_t *p);'
mem=edit(mem,a,'''// Carry the memory binding of the actual buffer named in a GPA device-address record.
// The PoolRec owner also keeps the host import used for a mirror's twin.
static VkGpaSourceOwner gpa_source(PoolRec *pool, VkRegularBufferStorage kind) {
    const VmaAllocation allocation = kind == REGULAR_STORAGE_NATIVE_MIRROR ? pool->malloc_ :
        pool->kind == POOL_PHYS ? pool->alloc : pool->salloc;
    const uint64_t bytes = pool->kind == POOL_PHYS ? pool->size : pool->import_hi - pool->import_lo;
    if (allocation) {
        VmaAllocationInfo memory;
        vmaGetAllocationInfo(vk_ctx()->vma, allocation, &memory);
        return (VkGpaSourceOwner){pool, kind, memory.deviceMemory, memory.offset, bytes, 0};
    }
    return (VkGpaSourceOwner){pool, kind, pool->mem, 0, bytes, 1};
}
'''+a)
mem=edit(mem,'''r->gpa_rec = vk_gpa_map(r->import_lo, r->import_hi, r->buf, r->import_lo, !r->smap);''',
'''r->gpa_rec = vk_gpa_map(r->import_lo, r->import_hi, r->buf, r->import_lo, !r->smap,
            gpa_source(r, REGULAR_STORAGE_NATIVE_POOL));''')
mem=edit(mem,'''uint32_t rec = vk_gpa_map_alias(lo, hi, ph->buf, lo - poff, 0, canonical_lo, canonical_hi);''',
'''uint32_t rec = vk_gpa_map_alias(lo, hi, ph->buf, lo - poff, 0, canonical_lo, canonical_hi,
        gpa_source(ph, REGULAR_STORAGE_NATIVE_POOL));''')
mem=edit(mem,'''r->gpa_rec = vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->buf, r->import_lo, !r->smap);''',
'''r->gpa_rec = vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->buf, r->import_lo, !r->smap,
            gpa_source(r, REGULAR_STORAGE_NATIVE_POOL));''')
mem=edit(mem,'''        r->gpa_rec = r->twin ? vk_gpa_remap(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, !r->smap)
                             : vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, 0);''',
'''        r->gpa_rec = r->twin ? vk_gpa_remap(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, !r->smap,
            gpa_source(r, REGULAR_STORAGE_NATIVE_MIRROR))
            : vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, 0,
            gpa_source(r, REGULAR_STORAGE_NATIVE_MIRROR));''')
p='void vk_mem_use(VkMemSpan *sp) {'
mem=edit(mem,p,'''VkGpaBinding *vk_mem_gpa_binding(VkGpaWriteScope *scope, RcRegistryPosition read, uint64_t topology,
                                 VkDescriptorBufferInfo *descriptor, uint64_t *generation, VkGpaNativeFootprint *footprint) {
    plat_mutex_lock_shared(&pool_lock);
    VkGpaBinding *binding = topology == vk_native_effect_topology() ?
        vk_gpa_bind_locked(scope, read, descriptor, generation, footprint) : NULL;
    plat_mutex_unlock_shared(&pool_lock);
    return binding;
}

'''+p)
put('vk_memory.c',mem)
draw=get('vk_exec_draw.c')
draw=edit(draw,'    else vk_regular_device_owner_retain(owner, kind);',
'''    else if (kind == REGULAR_STORAGE_GPA_TABLE) vk_gpa_binding_retain(owner);
    else vk_regular_device_owner_retain(owner, kind);''')
draw=edit(draw,'    else vk_regular_device_owner_release(owner, kind);',
'''    else if (kind == REGULAR_STORAGE_GPA_TABLE) vk_gpa_binding_release(owner);
    else vk_regular_device_owner_release(owner, kind);''')
draw=edit(draw,'''    VkGpaWriteScope *gpa;
    VkGpaEffectRange *gpa_effects;''','''    VkGpaWriteScope *gpa;
    VkGpaBinding *gpa_binding;
    uint64_t gpa_binding_generation, gpa_binding_part, gpa_effect_topology;
    uint32_t gpa_binding_ranges;
    int gpa_binding_complete;
    VkDescriptorBufferInfo gpa_binding_descriptor;
    VkGpaEffectRange *gpa_effects;''')
draw=edit(draw,'''static void effect_gpa_commit(void) {
    if(effect_current && effect_current->gpa_prepared) effect_current->gpa_recorded=1;
}''','''static void effect_gpa_commit(void) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa_prepared || d->gpa_recorded) return;
    d->gpa_recorded = 1;
    if (d->gpa_binding) {
        vk_gpa_binding_confirm(d->gpa, d->gpa_binding);
        if (rt_knob("GPA_BINDING_TRACE", "0")) {
            static unsigned issues[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (__atomic_fetch_add(&issues[world], 1, __ATOMIC_RELAXED) < 24)
                rt_log("resource-core gpa-table issued world=%u scene=%llu ordinal=%llu part=%llu generation=%llu "
                       "descriptor=%p offset=%llu bytes=%llu program=%llu opcode=%u finite_ranges=%u first_address=%#llx first_size=%llu "
                       "physical_complete=%d physical_ranges=%u",
                       world, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                       (unsigned long long)d->gpa_binding_part, (unsigned long long)d->gpa_binding_generation,
                       (void *)d->gpa_binding_descriptor.buffer, (unsigned long long)d->gpa_binding_descriptor.offset,
                       (unsigned long long)d->gpa_binding_descriptor.range, (unsigned long long)d->program_serial,
                       d->opcode, d->gpa_count, (unsigned long long)d->gpa_effects[0].addr,
                       (unsigned long long)d->gpa_effects[0].size, d->gpa_binding_complete, d->gpa_binding_ranges);
        }
    }
}''')
a='static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {'
draw=edit(draw,a,'''// The actual shader can read more GPA addresses than it writes. The retained table manifest owns
// every reachable mapping; the effect capture only certifies this direct dispatch's finite writes.
static void bind_finite_gpa(VkExec *ex, const VkPipeInfo *info, const GfxShader *shader, VkDescSlot *descriptors) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa || d->gpa_unknown || !d->gpa_count || !d->gpa_prepared || d->gpa_recorded ||
        d->opcode != OP_DISPATCH || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE)
        return;
    EffectInputCapture *capture = effect_active_capture(ex, NVN_STAGE_CS);
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!capture || !capture->narrowed || capture->shader != shader ||
        d->gpa_effect_topology != vk_native_effect_topology() ||
        rc_registry_position_compare(capture->read_position, at)) return;
    d->gpa_binding = NULL;
    VkDescSlot *slot = NULL;
    uint32_t offset = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind == GFX_RES_SSBO && b->res->cbuf_slot == VK_GPA_CB_SLOT) {
            if (slot || b->stage != GFX_STAGE_CS || b->count != 1 || b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                !(b->res->flags & 1)) return;
            slot = &descriptors[offset];
        }
        offset += b->count ? b->count : 1;
    }
    if (!slot || slot->buffer.buffer != vk_gpa_info().buffer) return;
    VkDescriptorBufferInfo stable;
    uint64_t generation;
    VkGpaNativeFootprint footprint;
    VkGpaBinding *binding = vk_mem_gpa_binding(d->gpa, at, d->gpa_effect_topology, &stable, &generation, &footprint);
    if (!binding) return;
    const uint64_t part = vk_regular_buffer_execute_use(binding, REGULAR_STORAGE_GPA_TABLE, stable.buffer);
    vk_gpa_binding_release(binding); // The exact native part now owns the table and its mapped carriers.
    d->gpa_binding = binding;
    d->gpa_binding_generation = generation;
    d->gpa_binding_part = part;
    d->gpa_binding_descriptor = stable;
    d->gpa_binding_complete = footprint.complete;
    d->gpa_binding_ranges = footprint.count;
    slot->buffer = stable;
}

'''+a.replace('uint32_t native_opcode', 'uint32_t native_opcode, const GfxShader *compute_shader'))
a='    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);'
draw=edit(draw,a,'''    if (native_opcode == OP_DISPATCH) bind_finite_gpa(ex, info, compute_shader, d);
'''+a)
draw=draw.replace("bind_resources(ex, info, 0);", "bind_resources(ex, info, 0, NULL);")
draw=edit(draw,"bind_resources(ex, info, OP_DISPATCH);","bind_resources(ex, info, OP_DISPATCH, cs);")
draw=edit(draw,"bind_resources(ex, info, OP_DISPATCH_IND);","bind_resources(ex, info, OP_DISPATCH_IND, NULL);")
a='    if(d->gpa_unknown)effect_stats.unknown_gpa_commands++;'
draw=edit(draw,a,'''    d->gpa_effect_topology = native_effects.topology;
'''+a)
put('vk_exec_draw.c',draw)
put('vk_gpa_table_binding.inc',(HERE/'vk_gpa_table_binding.inc').read_text(encoding='utf8'))
manifest={'parent_exe_sha256':'56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98','layout_changes':False,
          'files':dict(sorted(files.items()))}
(HERE/'lane.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(len(files),'exact source overrides')

