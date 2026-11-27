from pathlib import Path
import hashlib,json
build=Path('build')
scene=build/'resource-core-hybrid-12g'
out=build/'resource-core-hybrid-inline-on-12g'
base=out/'baseline-72c6b93d/runtime'
pins=json.loads((scene/'input-manifest.json').read_text())['effective_source_inputs']
lane=out/'lane/runtime'
lane.mkdir(parents=True,exist_ok=True)
def get(name):
    raw=(base/name).read_bytes()
    assert hashlib.sha256(raw).hexdigest()==pins[f'runtime/{name}'],name
    return raw.decode('utf8').replace('\r\n','\n')
def put(name,s):
    (lane/name).write_text(s,encoding='utf8',newline='\n')
def once(s,anchor,replacement):
    assert s.count(anchor)==1,anchor
    return s.replace(anchor,replacement)
h=get('vk_regular_device_buffer.h')
h+='''

// An inline sub-range update can retain the exact synchronized mirror that the following
// original uniform binding already names. The receipt does not project that mirror to raw bytes.
typedef struct {
    VkRegularDeviceRead carrier;
    RcRegistryPosition output;
    uint64_t mapping_cutoff, command, part;
    int memory_class;
} VkRegularInlineUpdate;

uint64_t vk_regular_buffer_current_part(uint64_t fence);
int vk_regular_inline_uniform_read(const VkRegularInlineUpdate *, uint64_t address, uint64_t bytes,
                                   uint64_t alignment, RcRegistryPosition, VkRegularDeviceRead *);
'''
put('vk_regular_device_buffer.h',h)
uses=get('vk_texture_uses.h')
a='uint64_t vk_regular_buffer_execute_use(void *storage, VkRegularBufferStorage kind, VkBuffer buffer) {'
uses=once(uses,a,'''uint64_t vk_regular_buffer_current_part(uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence()) return 0;
    lock();
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    const uint64_t part = batch ? batch->id : 0;
    unlock();
    return part;
}

'''+a)
put('vk_texture_uses.h',uses)
mem=get('vk_regular_device_memory.inc')
mem+='''
int vk_regular_inline_uniform_read(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes,
                                   uint64_t alignment, RcRegistryPosition at, VkRegularDeviceRead *out) {
    const VkRegularDeviceRead *prior = &write->carrier;
    *out = (VkRegularDeviceRead){0};
    if (!address || !bytes || !alignment || address > UINT64_MAX - bytes || !write->mapping_cutoff ||
        !rc_registry_position_valid(at) || (at.ordinal & 1) || write->output.scene != at.scene ||
        rc_registry_position_compare(write->output, at) >= 0 || !prior->owner ||
        prior->storage_kind != REGULAR_STORAGE_NATIVE_MIRROR || !prior->descriptor.range ||
        prior->address < address || prior->address - address >= bytes ||
        prior->descriptor.range > bytes - (prior->address - address) ||
        !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff))
        return 0;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    PoolRec *pool = entry ? entry->buf : NULL;
    if (pool && pool == prior->owner && pool->kind == POOL_IMPORT && !pool->smap && pool->mstate == MS_ON &&
        pool->acc_sub == msub && pool->native_publication == prior->allocation &&
        pool->mirror_incarnation == prior->incarnation && pool->mbuf == prior->descriptor.buffer &&
        address >= pool->import_lo && address < pool->import_hi && bytes <= pool->import_hi - address &&
        (address - pool->import_lo) % alignment == 0 &&
        prior->descriptor.offset == prior->address - pool->import_lo) {
        vk_regular_device_owner_retain(pool, REGULAR_STORAGE_NATIVE_MIRROR);
        *out = (VkRegularDeviceRead){.owner = pool, .storage_kind = REGULAR_STORAGE_NATIVE_MIRROR,
            .descriptor = {pool->mbuf, address - pool->import_lo, bytes}, .at = at, .address = address,
            .allocation = pool->native_publication, .incarnation = pool->mirror_incarnation};
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (out->owner && !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff)) {
        vk_regular_device_owner_release(out->owner, out->storage_kind);
        *out = (VkRegularDeviceRead){0};
    }
    return out->owner != NULL;
}
'''
put('vk_regular_device_memory.inc',mem)
draw=get('vk_exec_draw.c')
a='    unsigned regular_count;'
draw=once(draw,a,a+'''
    struct {
        VkDescriptorBufferInfo descriptor;
        RcRegistryPosition read, write;
        uint64_t part, allocation, incarnation, changed_offset, changed_bytes;
        uint32_t member;
    } inline_uniform[8];
    unsigned inline_uniform_count, inline_uniform_binding;''')
a='static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {'
draw=once(draw,a,'''static int inline_uniform_input(VkExec *, unsigned member, uint64_t address, uint64_t bytes,
                                uint64_t alignment, VkDescriptorBufferInfo *);

'''+a)
a='        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, member, &bi)) return bi;'
draw=once(draw,a,'''        if (extent && inline_uniform_input(ex, member, b->addr, extent, align, &bi)) return bi;
'''+a)
a='    struct { uint64_t lo, hi; const uint8_t *data; } u[UPD_N];'
draw=once(draw,a,'    struct { uint64_t lo, hi; const uint8_t *data; VkRegularInlineUpdate native; } u[UPD_N];')
a='''static void upd_note(const VkExec *ex, const p_update_ub *u) {
    if (UPD.fence != ex->fence) UPD.fence = ex->fence, UPD.n = 0;
    UPD.u[UPD.n++ % UPD_N] = (typeof(UPD.u[0])){u->dst, u->dst + u->size, u->data};
}'''
draw=once(draw,a,'''static void upd_note(const VkExec *ex, const p_update_ub *u, VkRegularInlineUpdate native) {
    if (UPD.fence != ex->fence) UPD.fence = ex->fence, UPD.n = 0;
    UPD.u[UPD.n++ % UPD_N] = (typeof(UPD.u[0])){u->dst, u->dst + u->size, u->data, native};
}

#include "vk_inline_uniform_draw.inc"''')
a='''    regular_begin(ex);
    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;'''
draw=once(draw,a,'''    regular_begin(ex);
    cx->inline_uniform_count = cx->inline_uniform_binding = 0;
    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;''')
a='choose_binding_route:\n    observe_route = VN_BIND_LIVE;'
draw=once(draw,a,a+'\n    cx->inline_uniform_count = 0;')
a='                o[k].buffer = ubo_info(ex, st, r->slot + (int)k);'
draw=once(draw,a,'''                cx->inline_uniform_binding = 1;
                o[k].buffer = ubo_info(ex, st, r->slot + (int)k);
                cx->inline_uniform_binding = 0;''')
a='    const int exact_inputs = other_exact_inputs || native_content || native_output_read || plane_sample;'
draw=once(draw,a,'''    const int exact_inputs = other_exact_inputs || native_content || native_output_read || plane_sample ||
        (info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && inline_uniform_bind_needed(ex, info));''')
a='''    VK_MEM_PICK(sp);
    VkBufferCopy cp = {o, sp.offset, u->size};
    note_written(ex, u->dst, u->size, &sp);
    vkCmdCopyBuffer(ex->cb, b, sp.buffer, 1, &cp);'''
draw=once(draw,a,'''    VK_MEM_PICK(sp);
    VkRegularInlineUpdate native = inline_uniform_update_begin(ex, u, &sp);
    VkBufferCopy cp = {o, sp.offset, u->size};
    note_written(ex, u->dst, u->size, &sp);
    vkCmdCopyBuffer(ex->cb, b, sp.buffer, 1, &cp);''')
draw=once(draw,'    upd_note(ex, u);','    upd_note(ex, u, inline_uniform_update_issued(ex, native));')
a='cpu_sample_draw_issued(ex); regular_buffer_issued(ex);'
assert draw.count(a)==8
draw=draw.replace(a,a+' inline_uniform_issued(ex);')
put('vk_exec_draw.c',draw)
put('vk_inline_uniform_draw.inc','''static VkRegularInlineUpdate inline_uniform_update_begin(const VkExec *ex, const p_update_ub *u,
                                                         const VkMemSpan *span) {
    VkRegularInlineUpdate write = {0};
    const RcRegistryPosition read = vk_exec_resource_position();
    if (read.scene != ex->fence || read.ordinal == UINT64_MAX || (read.ordinal & 1) ||
        !span->pool || span->alloc || !vk_exec_recording_command()) return write;
    const uint64_t mapping = mem_mapping_serial();
    if (!mapping || !mem_mapping_range_unchanged(u->dst, u->size, mapping) ||
        !vk_regular_device_read(u->dst, u->size, span, read, &write.carrier))
        return write;
    if (write.carrier.storage_kind != REGULAR_STORAGE_NATIVE_MIRROR) {
        vk_regular_device_owner_release(write.carrier.owner, write.carrier.storage_kind);
        return (VkRegularInlineUpdate){0};
    }
    write.output = (RcRegistryPosition){read.scene, read.ordinal + 1};
    write.command = vk_exec_recording_command();
    write.mapping_cutoff = mapping;
    write.memory_class = span->cls;
    return write;
}

static VkRegularInlineUpdate inline_uniform_update_issued(const VkExec *ex, VkRegularInlineUpdate write) {
    if (!write.carrier.owner) return write;
    // The GPU mirror was already synchronized by VK_MEM_PICK. The emitted write and untouched
    // bytes are visible through this slot's original in-order commands and the existing barriers.
    if (ex->fence == write.output.scene && write.command == vk_exec_recording_command())
        write.part = vk_regular_buffer_execute_use(write.carrier.owner, write.carrier.storage_kind,
                                                   write.carrier.descriptor.buffer);
    vk_regular_device_owner_release(write.carrier.owner, write.carrier.storage_kind);
    return write.part ? write : (VkRegularInlineUpdate){0};
}

static const VkRegularInlineUpdate *inline_uniform_update(const VkExec *ex) {
    // Workers inherit the old byte journal but have different native command ordering.
    if (vk_exec_in_chunk() || UPD.fence != ex->fence || !UPD.n) return NULL;
    const VkRegularInlineUpdate *write = &UPD.u[(UPD.n - 1) % UPD_N].native;
    return write->part && write->command == vk_exec_recording_command() ? write : NULL;
}

static int inline_uniform_overlap(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes) {
    const uint64_t start = write->carrier.address;
    return address && bytes && start >= address && start - address < bytes &&
        write->carrier.descriptor.range <= bytes - (start - address);
}

static int inline_uniform_bind_needed(const VkExec *ex, const VkPipeInfo *info) {
    const VkRegularInlineUpdate *write = inline_uniform_update(ex);
    if (!write) return 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        const int stage = nvn_stage_of(binding->stage);
        if (binding->kind != GFX_RES_UBO || stage < 0 || stage >= 8) continue;
        for (uint32_t k = 0; k < binding->count; k++) {
            const int slot = binding->res->slot + (int)k;
            if (slot < 3 || slot - 3 >= 18) continue;
            const p_bind_buf *ubo = &ex->ubo[stage][slot - 3];
            if (inline_uniform_overlap(write, ubo->addr, ubo->size)) return 1;
        }
    }
    return 0;
}

static int inline_uniform_input(VkExec *ex, unsigned member, uint64_t address, uint64_t bytes,
                                uint64_t alignment, VkDescriptorBufferInfo *out) {
    DrawCtx *cx = ex->dc;
    if (!cx->regular_graphics || !cx->inline_uniform_binding || cx->inline_uniform_count == sizeof cx->inline_uniform / sizeof cx->inline_uniform[0])
        return 0;
    const VkRegularInlineUpdate *write = inline_uniform_update(ex);
    if (!write || !inline_uniform_overlap(write, address, bytes) ||
        write->part != vk_regular_buffer_current_part(ex->fence)) return 0;
    VkRegularDeviceRead read;
    if (!vk_regular_inline_uniform_read(write, address, bytes, alignment, vk_exec_resource_position(), &read)) return 0;
    const uint64_t part = vk_regular_buffer_execute_use(read.owner, read.storage_kind, read.descriptor.buffer);
    vk_regular_device_owner_release(read.owner, read.storage_kind);
    if (part != write->part) return 0;
    cx->inline_uniform[cx->inline_uniform_count++] = (typeof(cx->inline_uniform[0])){
        .descriptor = read.descriptor, .read = read.at, .write = write->output, .part = part,
        .allocation = read.allocation, .incarnation = read.incarnation,
        .changed_offset = write->carrier.address - address, .changed_bytes = write->carrier.descriptor.range,
        .member = member};
    // The mirror lease now belongs to the recording, including worker completion or abandon.
    count_use(cx, write->memory_class, VK_MUSE_UBO, read.descriptor.range);
    if (rt_trace & RT_TRACE_PERF) vk_mem_bound_note(read.owner);
    *out = read.descriptor;
    return 1;
}

static void inline_uniform_issued(const VkExec *ex) {
    DrawCtx *cx = ex->dc;
    if (!cx->inline_uniform_count) return;
    const RcRegistryPosition read = vk_exec_resource_position();
    const unsigned world = frame_step_world_us() >= 0;
    static unsigned reports[2];
    for (unsigned i = 0; i < cx->inline_uniform_count; ++i) {
        const typeof(cx->inline_uniform[0]) *row = &cx->inline_uniform[i];
        if (rc_registry_position_compare(row->read, read) ||
            __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) >= 16)
            continue;
        rt_log("resource-core inline-uniform issued world=%u scene=%llu ordinal=%llu writer_ordinal=%llu "
               "part=%llu allocation=%llu incarnation=%llu slot=%u buffer=%p offset=%llu bytes=%llu "
               "updated_offset=%llu updated_bytes=%llu provider=ordered-mirror",
               world, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)row->write.ordinal, (unsigned long long)row->part,
               (unsigned long long)row->allocation, (unsigned long long)row->incarnation, row->member,
               (void *)row->descriptor.buffer, (unsigned long long)row->descriptor.offset,
               (unsigned long long)row->descriptor.range, (unsigned long long)row->changed_offset,
               (unsigned long long)row->changed_bytes);
    }
    cx->inline_uniform_count = 0;
}
''')
manifest={'parent_exe_sha256':'72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795','layout_changes':False,
          'files':{f'runtime/{p.name}':{'sha256':hashlib.sha256(p.read_bytes()).hexdigest()} for p in sorted(lane.glob('*'))}}
(out/'lane.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(out.as_posix(),len(manifest['files']))

