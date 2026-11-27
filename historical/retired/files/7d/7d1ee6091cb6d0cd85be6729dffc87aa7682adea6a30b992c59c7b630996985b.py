from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
import sys
base=Path(sys.argv[1]) if len(sys.argv)>1 else Path('.')
stage=Path(sys.argv[2]) if len(sys.argv)>2 else Path('build/private-ubo-gpa')
changes={
'runtime/vk_gpa.h':[
    ('''typedef struct {
    RcRegistryWrite guard;
    RcRegistryPosition producer, read;''',
'''typedef struct VkGpaPrefixRequest {
    RcRegistryWrite guard;
    RcRegistryPosition producer, read;''')],
'runtime/vk.h':[
    ('''VkUsnapResolveResult vk_usnap_resolve_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition,
                                         VkDescriptorBufferInfo *, VkUsnapLease *);''',
'''VkUsnapResolveResult vk_usnap_resolve_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition,
                                         VkDescriptorBufferInfo *, VkUsnapLease *);
struct VkGpaPrefixRequest;
// Only an earlier GPA projection that blocks this exact retained uniform capture can supply a dependency.
int vk_usnap_gpa_blocker(uint64_t address, uint64_t bytes, uint64_t align, RcRegistryPosition read,
                        struct VkGpaPrefixRequest *);''')],
'runtime/vk_usnap.c':[
    ('''#include "vk_exec.h"''','''#include "vk_exec.h"
#include "vk_gpa.h"'''),
    ('''int vk_usnap_find_lease_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition read,''',
'''int vk_usnap_gpa_blocker(uint64_t address, uint64_t bytes, uint64_t align, RcRegistryPosition read,
                        VkGpaPrefixRequest *request) {
    if (!request || !U.expected || !U.arena || !U.producer.read.id || U.fence != read.scene ||
        !address || !bytes || !align ||
        bytes > UINT64_MAX - address || !rc_registry_position_valid(read)) return 0;
    uint64_t end = address + bytes;
    int index = first_above(U.overlapping ? end - 1 : address);
    if (U.overlapping && (index >= U.nreg || address < U.reg[index].lo)) index = first_above(address);
    if (index >= U.nreg) return 0;
    const Reg *region = &U.reg[index];
    if (region->unavailable || !region->mapping || address < region->lo || end > region->hi ||
        (region->off + (address - region->lo)) % align ||
        region_permission(region, address, bytes, read, NULL) != RC_REGISTRY_BLOCKED) return 0;

    uint32_t count;
    const RcInterval *mapping = mem_backing_intervals(region->mapping, &count);
    RcRegistry *registry = rc_registry_runtime();
    for (uint32_t i = 0; i < count; ++i) {
        const RcInterval *extent = &mapping[i];
        uint64_t begin = extent->address > address ? extent->address : address;
        uint64_t limit = extent->address + extent->range.size;
        if (limit > end) limit = end;
        if (begin >= limit) continue;
        RcInterval source = {begin, extent->mapping,
            {extent->range.backing, extent->range.offset + (begin - extent->address), limit - begin}};
        RcRegistryReadBlocker blocker;
        if (!source.mapping || !rc_registry_diagnose_read_blocker(registry, source.range, read, &blocker) ||
            blocker.guard_reason != RC_REGISTRY_GUARD_GPA_PROJECTION ||
            blocker.reason != RC_REGISTRY_DIAG_SOURCE_PENDING_BUFFER || blocker.sample.position.scene != read.scene ||
            rc_registry_position_compare(blocker.sample.position, read) >= 0) continue;
        if (vk_mem_canonical_source_qualify_expected(region->mapping, region->import) != RC_REGISTRY_OK ||
            !mem_backing_current_range(region->mapping, address, bytes)) return 0;
        *request = (VkGpaPrefixRequest){.guard = blocker.sample.writer, .producer = blocker.sample.position,
                                        .read = read, .source = source};
        return 1;
    }
    return 0;
}

int vk_usnap_find_lease_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition read,''')],
'runtime/vk_exec.h':[
    ('''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,''',
'''struct VkGpaPrefixRequest;
int vk_exec_dispatch_uniform_gpa_blocker(VkExec *, const VkExecDispatch *, struct VkGpaPrefixRequest *);
VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,''')],
'runtime/vk_exec_draw.c':[
    ('''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,''',
'''int vk_exec_dispatch_uniform_gpa_blocker(VkExec *ex, const VkExecDispatch *dispatch, VkGpaPrefixRequest *request) {
    if (!dispatch || !dispatch->selection || !dispatch->info ||
        dispatch->info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE || !dispatch_read_current(ex, dispatch) ||
        shader_skipped(dispatch->shader) || (dispatch->info->pool && !pool_on())) return 0;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    for (uint32_t i = 0; i < dispatch->info->n_bindings; ++i) {
        const VkPipeBinding *binding = &dispatch->info->bindings[i];
        if (binding->kind != GFX_RES_UBO || binding->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            binding->stage != GFX_STAGE_CS || !binding->res) continue;
        for (uint32_t j = 0; j < (binding->count ? binding->count : 1); ++j) {
            int slot = binding->res->slot + (int)j;
            if (slot < 3 || slot - 3 >= 18) continue;
            const p_bind_buf *bound = &ex->ubo[NVN_STAGE_CS][slot - 3];
            uint64_t bytes = bound->size < LIM.ubo_max ? bound->size : LIM.ubo_max;
            if (vk_usnap_gpa_blocker(bound->addr, bytes, LIM.ubo_align, dispatch->read_position, request)) return 1;
        }
    }
    return 0;
}

VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,''')],
'runtime/vk_exec.c':[
    ('''    int compute, binding_checked;
    RcRegistryPosition provisional_read;''',
'''    int compute, binding_checked, uniform;
    RcRegistryPosition provisional_read;'''),
    ('''            rt_log("vk: ordered GPA prefix completed through %llu/%llu for sampled input %llu/%llu",
                   (unsigned long long)request->producer.scene, (unsigned long long)request->producer.ordinal,
                   (unsigned long long)request->read.scene, (unsigned long long)request->read.ordinal);''',
'''            rt_log("vk: ordered GPA prefix completed through %llu/%llu for %s input %llu/%llu",
                   (unsigned long long)request->producer.scene, (unsigned long long)request->producer.ordinal,
                   prepare->uniform ? "uniform" : "sampled",
                   (unsigned long long)request->read.scene, (unsigned long long)request->read.ordinal);'''),
    ('''        prepare->registration == vk_texture_registration_publication() && gpa_source_current(request->source) &&''',
'''        (prepare->uniform || prepare->registration == vk_texture_registration_publication()) &&
        gpa_source_current(request->source) &&'''),
    ('''    rt_log("vk: required sampled source %#llx+%#llx could not recover ordered GPA producer %llu/%llu",
           (unsigned long long)request->source.address,''',
'''    rt_log("vk: required %s source %#llx+%#llx could not recover ordered GPA producer %llu/%llu",
           prepare->uniform ? "uniform" : "sampled", (unsigned long long)request->source.address,'''),
    ('''static VkExecDispatchResult prepare_dispatch_inputs(VkExec *ex, const op_hdr *h, VkExecDispatch *dispatch,''',
'''static VkExecGpaSampleScope *prepare_dispatch_uniform_gpa(VkExec *ex, const VkExecDispatch *dispatch,
                                                            RcRegistryPosition read, RcRegistryPosition attempted) {
    if (!rc_registry_position_compare(read, attempted) ||
        (!vk_exec_shared() && !vk_gpa_write_scene_may_need_prefix(read.scene))) return NULL;
    VkGpaPrefixRequest request;
    if (!vk_exec_dispatch_uniform_gpa_blocker(ex, dispatch, &request)) return NULL;
    if (Q.drained != Q.out) {
        group_drain(ex, PW_OP);
        if (vk_exec_recording_failed() || !vk_exec_dispatch_uniform_gpa_blocker(ex, dispatch, &request)) return NULL;
    }
    VkExecGpaSampleScope *scope = vk_exec_gpa_sample_enter(ex, attempted);
    if (!scope) return NULL;
    scope->prepare.uniform = 1;
    if (!vk_exec_request_gpa_prefix(ex, request.guard, request.producer, request.read, request.source) ||
        !vk_exec_gpa_sample_leave(scope)) {
        vk_exec_gpa_sample_cancel(scope);
        vk_gpa_report_write_blocker(request.guard, request.source.range);
        return NULL;
    }
    return scope;
}

static VkExecDispatchResult prepare_dispatch_inputs(VkExec *ex, const op_hdr *h, VkExecDispatch *dispatch,'''),
    ('''        VkExecGpaSampleScope *pending = NULL;
        VkExecGraphicsResult result = vk_exec_dispatch_prepare_native_inputs(ex, dispatch, *attempted, &pending);''',
'''        VkExecGpaSampleScope *pending = prepare_dispatch_uniform_gpa(ex, dispatch, input, *attempted);
        VkExecGraphicsResult result = pending ? VK_EXEC_GRAPHICS_NEEDS_ORDERED :
            vk_exec_dispatch_prepare_native_inputs(ex, dispatch, *attempted, &pending);''')]
}
digests={}
patch=[]
for name,edits in changes.items():
    data=(base/name).read_bytes()
    orig=data.decode().replace("\r\n", "\n")
    text=orig
    for anchor,edit in edits:
        assert text.count(anchor)==1,(name,anchor)
        text=text.replace(anchor,edit,1)
    dest=stage/'edit'/name
    dest.parent.mkdir(parents=True,exist_ok=True)
    dest.write_bytes(text.replace("\n", "\r\n").encode() if b"\r\n" in data else text.encode())
    digests[name]=[sha256(data).hexdigest(),sha256(dest.read_bytes()).hexdigest()]
    patch.extend(unified_diff(data.decode().splitlines(keepends=True),dest.read_bytes().decode().splitlines(keepends=True),'a/'+name,'b/'+name))
(stage/'reviewed.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((stage/'reviewed.patch').read_bytes()).hexdigest()
(stage/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
