"""Stage exact native pool/mirror custody over the selected verified runtime."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
PACKET = HERE / "packet"


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one native input anchor in the pinned runtime: {old[:110]}")
    return source.replace(old, new, 1)


def memory(source):
    source = replace(source, "    const pool_t *key;\n    int kind;",
        """    const pool_t *key;
    uint64_t native_publication, mirror_incarnation;
    uint32_t native_refs, mirror_use_refs;
    int kind;""")
    marker = "static void destroy_rec(VkCtx *c, PoolRec *r) {"
    source = replace(source, marker, """static uint64_t next_pool_publication, next_mirror_incarnation;

""" + marker + """
    if (__atomic_sub_fetch(&r->native_refs, 1, __ATOMIC_ACQ_REL)) return;""")
    marker = '    if (!r) rt_fatal("vk: out of memory for a pool record");'
    source = replace(source, marker, marker + """
    r->native_refs = 1;
    r->native_publication = __atomic_add_fetch(&next_pool_publication, 1, __ATOMIC_RELAXED);
    if (!r->native_publication) rt_fatal("vk: native pool publication exhausted");""")
    marker = "        if (__atomic_load_n(&r->wb_kept, __ATOMIC_ACQUIRE)) continue;"
    source = replace(source, marker, """        if (__atomic_load_n(&r->mirror_use_refs, __ATOMIC_ACQUIRE)) continue;
""" + marker)
    marker = "    int ready = mirror_create_backing(r);"
    source = replace(source, marker, marker + """
    if (ready) {
        r->mirror_incarnation = __atomic_add_fetch(&next_mirror_incarnation, 1, __ATOMIC_RELAXED);
        if (!r->mirror_incarnation) rt_fatal("vk: native mirror incarnation exhausted");
    }""")
    marker = '#include "vk_regular_buffer.h"'
    source = replace(source, marker, marker + '\n#include "resource_command_effects.h"\n#include "vk_regular_device_buffer.h"'
        '\n#include "vk_regular_device_memory.inc"')
    marker = "// This is the import view the ordinary host consumer actually reads."
    return replace(source, marker, '#include "vk_regular_device_readback.inc"\n\n' + marker)


def regular_header(source):
    return replace(source, "    REGULAR_STORAGE_SCRATCH\n",
                   "    REGULAR_STORAGE_SCRATCH,\n    REGULAR_STORAGE_NATIVE_POOL,\n    REGULAR_STORAGE_NATIVE_MIRROR\n")


def batch(source):
    source = replace(source, "    while (use && use->storage != storage) use = use->next;",
        "    while (use && (use->storage != storage || use->kind != kind || use->buffer != buffer)) use = use->next;")
    marker = "static void effect_part_dispose(void *part, void *owner, int known_unhanded) {"
    source = replace(source, marker, """static int effect_part_known_handed(const void *opaque) {
    const TextureEffectPart *part = opaque;
    return __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
}

""" + marker)
    return replace(source, "part, effect_part_known_unhanded, part, effect_part_dispose",
        "part, effect_part_known_unhanded, effect_part_known_handed, part, effect_part_dispose")


def vertex(source):
    begin = source.index("static void bind_vertex_buffers(VkExec *ex) {")
    end = source.index("\n}\n", begin) + 3
    code = source[begin:end]
    code = replace(code, "    void *vpool[17] = {0};",
                   "    void *vpool[17] = {0};\n    VkRegularDeviceRead leases[16] = {0};")
    marker = "        vb[b] = sp.buffer, vo[b] = sp.offset, vsz[b] = n, vcls[b] = sp.cls, vpool[b] = sp.pool;"
    code = replace(code, marker, marker + """
        if (r->size && r->size <= sp.avail &&
            regular_device_prepare_input(r->address, n, &sp, vk_exec_resource_position(), &leases[b])) {
            vb[b] = leases[b].descriptor.buffer;
            vo[b] = leases[b].descriptor.offset;
            vsz[b] = leases[b].descriptor.range;
        }""")
    marker = """    if (held->vb_valid && !memcmp(held->vb, vb, sizeof vb) && !memcmp(held->vo, vo, sizeof vo) &&
        !memcmp(held->vsz, vsz, sizeof vsz) &&
        (dyn || !memcmp(held->vstr, vstr, sizeof vstr)))
        return;
    vkCmdBindVertexBuffers2(ex->cb, 0, 17, vb, vo, vsz, dyn ? NULL : vstr);"""
    code = replace(code, marker, """    int same_bind = held->vb_valid && !memcmp(held->vb, vb, sizeof vb) && !memcmp(held->vo, vo, sizeof vo) &&
        !memcmp(held->vsz, vsz, sizeof vsz) && (dyn || !memcmp(held->vstr, vstr, sizeof vstr));
    if (!same_bind) vkCmdBindVertexBuffers2(ex->cb, 0, 17, vb, vo, vsz, dyn ? NULL : vstr);
    for (unsigned b = 0; b < 16; ++b) regular_device_bound(&leases[b], REGULAR_DEVICE_VERTEX, b);
    if (same_bind) return;""")
    return source[:begin] + code + source[end:]


def issue(source, function, first, command, command_type, role):
    begin = source.index(f"static void {function}(")
    end = source.index("\n}\n", begin) + 3
    code = source[begin:end]
    code = replace(code, first, """    VkRegularDeviceRead indirect;
    if (regular_device_prepare_input(d->ind, sizeof(""" + command_type + """), &ip,
                               vk_exec_resource_position(), &indirect)) {
        ip.buffer = indirect.descriptor.buffer;
        ip.offset = indirect.descriptor.offset;
    }
""" + first)
    code = replace(code, command, command + f"\n    regular_device_bound(&indirect, {role}, 0);")
    return source[:begin] + code + source[end:]


def draw(source):
    source = replace(source, '#include "vk_regular_buffer.h"',
        '#include "vk_regular_buffer.h"\n#include "vk_regular_device_buffer.h"')
    marker = "#include \"vk_regular_buffer_draw.inc\""
    source = replace(source, marker, marker + '\n#include "vk_regular_device_result.inc"\n#include "vk_regular_device_draw.inc"')
    marker = "    else __atomic_add_fetch(&((ScratchUse *)owner)->refs, 1, __ATOMIC_RELAXED);"
    source = replace(source, marker, marker.replace("    else ", "    else if (kind == REGULAR_STORAGE_SCRATCH) ") +
        "\n    else vk_regular_device_owner_retain(owner, kind);")
    source = replace(source, "    else scratch_release(owner);",
        "    else if (kind == REGULAR_STORAGE_SCRATCH) scratch_release(owner);\n    else vk_regular_device_owner_release(owner, kind);")
    marker = "static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {"
    source = replace(source, marker, """static void regular_device_storage_bound(VkExec *ex, const VkPipeInfo *info,
                                         const VkDescSlot *packed, uint32_t count) {
    uint32_t at = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        const GfxShaderRes *r = binding->res;
        uint32_t n = binding->count ? binding->count : 1;
        if (at >= count || n > count - at) return;
        const uint32_t first = at;
        at += n;
        if (binding->kind != GFX_RES_SSBO || !r || (r->flags & 1) || r->ptr ||
            r->cbuf_slot == VK_GPA_CB_SLOT || r->cbuf_slot >= MESHFB_CB_TASK) continue;
        const int stage = nvn_stage_of(binding->stage);
        int uniform = 0;
        const int slot = ssbo_slot(r, stage, &uniform);
        if (slot < 0 || slot >= 16 || uniform) continue;
        const p_bind_buf *input = &ex->ssbo[stage][slot];
        if (!input->addr || !input->size) continue;
        const uint64_t lead = vk_caps.sbuf_align ? input->addr & (vk_caps.sbuf_align - 1) : 0;
        if (input->size > UINT64_MAX - lead) continue;
        const uint64_t address = input->addr - lead;
        const uint64_t bytes = input->size + lead;
        const VkDescriptorBufferInfo actual = packed[first].buffer;
        if (bytes != actual.range || !actual.buffer || actual.buffer == Z.zbuf || actual.buffer == Z.sink) continue;
        VkMemSpan selected;
        if (!vk_mem_lookup(address, bytes, &selected) || selected.offset != actual.offset) continue;
        // The packed descriptor already made the stock native selection. Retain that exact result
        // without a second mirror sync, allocation, shader address lookup or buffer copy.
        selected.buffer = actual.buffer;
        VkRegularDeviceRead read;
        if (regular_device_prepare_input(address, bytes, &selected, vk_exec_resource_position(), &read))
            regular_device_bound(&read, REGULAR_DEVICE_READONLY_STORAGE, binding->binding);
    }
}

""" + marker)
    marker = "    vk_exec_frame.bind_push_ns += (uint64_t)(bt_now() - push_t0);"
    source = replace(source, marker, "    regular_device_storage_bound(ex, info, d, nd);\n" + marker)
    source = vertex(source)
    source = issue(source, "op_draw_idx_ind", "    VK_MEM_USE(ib);",
        "    vkCmdDrawIndexedIndirect(ex->cb, ip.buffer, ip.offset, 1, sizeof(VkDrawIndexedIndirectCommand));",
        "VkDrawIndexedIndirectCommand", "REGULAR_DEVICE_DRAW_INDIRECT")
    return issue(source, "op_dispatch_ind", "    if (cx->B.c0_valid[2]) {   // the shader binds c0",
        "    vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);",
        "VkDispatchIndirectCommand", "REGULAR_DEVICE_DISPATCH_INDIRECT")


def host_memory(source):
    marker = "static int readable_locked(uint64_t a, uint64_t n) {"
    return replace(source, marker, """// Heap and committed physical pages are direct host storage outside moved stacks.
int mem_raw_readback_hold(uint64_t address, uint64_t bytes, uint64_t mapping) {
    if (!mapping || !bytes || address >= RT_ADDRESS_LIMIT || bytes > RT_ADDRESS_LIMIT - address) return 0;
    plat_mutex_lock_shared(&lock);
    int direct = (inside(address, bytes, (RtRange){L.heap.base, heap_size}) ||
                  (inside(address, bytes, L.alias) && alias_all_mapped(address, bytes))) &&
        mem_mapping_range_unchanged(address, bytes, mapping);
    for (unsigned i = 0; direct && i < nstack_maps; ++i) {
        const StackMap *stack = &stack_maps[i];
        direct = !overlaps(address, bytes, stack->src, stack->size) &&
                 !overlaps(address, bytes, stack->dst, stack->size);
    }
    if (!direct) plat_mutex_unlock_shared(&lock);
    return direct;
}

""" + marker)


def effects_header(source):
    marker = "void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),"
    return replace(source, marker, """typedef struct ResourceRawReadback {
    void *owner;
    uint64_t mapping;
    int (*current)(void *owner, uint64_t address, uint64_t bytes, uint64_t mapping);
    void (*drop)(void); // releases the short publication hold acquired by current
    void (*release)(void *owner);
} ResourceRawReadback;

int resource_effects_buffer_prepare_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *);
void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),
    int (*known_handed)(const void *),""")


def effects(source):
    source = replace(source, "static uint64_t cpu_results_transferred;",
        "static uint64_t cpu_results_transferred;\n\nint vk_regular_buffer_trace(void);")
    source = replace(source, "    int native_access_conflict;\n} EffectActual;",
        "    int native_access_conflict;\n    ResourceRawReadback raw_readback;\n} EffectActual;")
    source = replace(source, "    int (*known_unhanded)(const void *);",
        "    int (*known_unhanded)(const void *);\n    int (*known_handed)(const void *);")
    marker = "void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),"
    source = replace(source, marker, marker + "\n    int (*known_handed)(const void *),")
    source = replace(source, "|| !known_unhanded || !owner || !release ||",
        "|| !known_unhanded || !known_handed || !owner || !release ||")
    source = replace(source, "part, owner, known_unhanded, release};", "part, owner, known_unhanded, known_handed, release};")
    marker = """    for (const EffectClaim *claim = e->claims; claim; claim = claim->next)
        if (claim->descriptor.mapping && (claim->ticket.id || (claim->shared && claim->shared->ticket.id)))
            return 1;
    return 0;
}"""
    source = replace(source, marker, """    for (const EffectClaim *claim = e->claims; claim; claim = claim->next) {
        if (claim->descriptor.mapping && (claim->ticket.id || (claim->shared && claim->shared->ticket.id)))
            return 1;
        for (const EffectActual *a = claim->actual; a; a = a->next)
            if (a->recorded && a->raw_readback.owner) return 1;
    }
    return 0;
}""")
    marker = "int resource_effects_buffer_result_take(uint64_t address, uint64_t size, const RcInterval *intervals,"
    source = replace(source, marker, """int resource_effects_buffer_prepare_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *readback) {
    if (!current || !address || !bytes || bytes > UINT64_MAX - address || !readback->owner) return 0;
    RcInterval interval = guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, address, bytes});
    EffectClaim *claim = result_claim(interval);
    if (!claim) return 0;
    EffectActual *a = actual(claim, 0, interval, 0);
    if (!a) return 0;
    a->raw_readback = *readback;
    *readback = (ResourceRawReadback){0};
    return 1;
}

""" + marker)
    marker = "static void dispose(ResourceCommandEffects *e,int completed,int may_have_executed) {"
    source = replace(source, marker, """static int raw_readback_visible(const ResourceRawReadback *raw, RcInterval interval,
                                const EffectPartDisposition *part, int recorded, int completed) {
    return completed && recorded && part && part->known_handed(part->part) &&
           raw->current(raw->owner, interval.address, interval.range.size, raw->mapping);
}

""" + marker)
    source = replace(source, "            recorded |= a->recorded;\n",
        """            recorded |= a->recorded;
            if (a->raw_readback.owner)
                a->visible = raw_readback_visible(&a->raw_readback, a->interval, e->dispositions, a->recorded, completed);
""")
    marker = "        if (c->ticket.id && !c->descriptor.mapping) {"
    source = replace(source, marker, """        int published_raw = 0;
""" + marker)
    old = """                if(rc_registry_write_complete_effects(rc_registry_runtime(),c->ticket,written,m,uncertain,n)!=RC_REGISTRY_OK)
                    rc_registry_write_complete(rc_registry_runtime(),c->ticket,0);"""
    source = replace(source, old, """                published_raw = rc_registry_write_complete_effects(rc_registry_runtime(),
                    c->ticket, written, m, uncertain, n) == RC_REGISTRY_OK;
                if (!published_raw) rc_registry_write_complete(rc_registry_runtime(), c->ticket, 0);""")
    old = "        while(c->actual) {EffectActual *a=c->actual;c->actual=a->next;if(a!=&c->inline_actual)free(a);}"
    return replace(source, old, """        while (c->actual) {
            EffectActual *a = c->actual;
            c->actual = a->next;
            if (a->raw_readback.owner) {
                if (a->visible) a->raw_readback.drop();
                if (vk_regular_buffer_trace()) {
                    static uint32_t traced;
                    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 128)
                        rt_log("resource-core regular-device projection scene=%llu ordinal=%llu address=%#llx range=%llu disposition=%s",
                               (unsigned long long)e->position.scene, (unsigned long long)e->position.ordinal,
                               (unsigned long long)a->interval.address, (unsigned long long)a->interval.range.size,
                               published_raw && a->visible ? "completed" : unhanded ? "canceled" : "unresolved");
                }
                a->raw_readback.release(a->raw_readback.owner);
            }
            if (a != &c->inline_actual) free(a);
        }""")


def transfers(source):
    marker = '#include "resource_command_effects.h"'
    source = replace(source, marker, marker + """
#include "vk_regular_buffer.h"
#include "vk_regular_device_buffer.h"
#include "vk_regular_device_result.inc"
#include "vk_regular_device_draw.inc"
""")
    source = replace(source,
        "static Range *begin_gpu_write(uint64_t addr, uint64_t size, const VkMemSpan *span) {",
        """static Range *begin_gpu_write_qualified(uint64_t addr, uint64_t size, const VkMemSpan *span,
                                        ResourceRawReadback *readback) {""")
    marker = "    if (!resource_effects_buffer_prepare(addr,size,r->cpu_visible))"
    source = replace(source, marker, """    if (readback) {
        r->cpu_visible = 0;
        if (readback->owner) {
            if (resource_effects_buffer_prepare_readback(addr, size, readback)) return r;
            readback->release(readback->owner);
            *readback = (ResourceRawReadback){0};
        }
    }
""" + marker)
    marker = "static void end_gpu_write(VkExec *ex, Range *r) {"
    source = replace(source, marker, """static Range *begin_gpu_write(uint64_t addr, uint64_t size, const VkMemSpan *span) {
    return begin_gpu_write_qualified(addr, size, span, NULL);
}

""" + marker)
    marker = "static void copy_b2b(VkExec *ex, const p_copy_b2b *p) {"
    source = replace(source, marker, """static void regular_device_destination(uint64_t address, uint64_t bytes, const VkMemSpan *span,
                                       VkRegularDeviceRead *write) {
    *write = (VkRegularDeviceRead){0};
    if (!span->alloc || !vk_regular_device_read(address, bytes, span, vk_exec_resource_position(), write)) return;
    if (!resource_effects_buffer_prepare_intervals(&write->interval, 1, 0)) {
        vk_regular_device_owner_release(write->owner, write->storage_kind);
        *write = (VkRegularDeviceRead){0};
        return;
    }
    resource_effects_buffer_prepare_native(&write->interval, 1, address, regular_buffer_location(write));
}

""" + marker)
    start = source.index("static void copy_b2b(")
    end = source.index("\n}\n", start) + 3
    body = source[start:end]
    marker = "        VkBufferCopy bc = {s.offset, d.offset, n};"
    body = replace(body, marker, marker + """
        VkRegularDeviceRead source_read = {0}, destination = {0};
        ResourceRawReadback readback = {0};
        int raw_destination = 0;
        if (s.alloc && regular_device_prepare_input(src, n, &s, vk_exec_resource_position(), &source_read) &&
            source_read.ordered_result) {
            regular_device_destination(dst, n, &d, &destination);
            raw_destination = n == p->size && !d.alloc && !nvn_gpu_only(dst);
            if (raw_destination) vk_regular_raw_readback(dst, n, &d, &readback);
        }""")
    marker = "        Range *write = begin_gpu_write(dst, n, &d);"
    body = replace(body, marker, """        const int requested_readback = readback.owner != NULL;
        Range *write = begin_gpu_write_qualified(dst, n, &d, raw_destination ? &readback : NULL);""")
    marker = "        vkCmdCopyBuffer(ex->cb, s.buffer, d.buffer, 1, &bc);"
    body = replace(body, marker, marker + """
        if (requested_readback) {
            VkBufferMemoryBarrier2 barrier = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = d.buffer, .offset = d.offset, .size = n,
            };
            VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier};
            vkCmdPipelineBarrier2(ex->cb, &dependency);
            ex->recorded++;
        }
        regular_device_bound(&source_read, REGULAR_DEVICE_COPY_SOURCE, 0);""")
    marker = "        end_gpu_write(ex, write);"
    body = replace(body, marker, marker + """
        regular_device_bound(&destination, REGULAR_DEVICE_COPY_DESTINATION, 0);""")
    source = source[:start] + body + source[end:]
    start = source.index("static void clear_buf(")
    end = source.index("\n}\n", start) + 3
    body = source[start:end]
    marker = "        Range *write = begin_gpu_write(dst, n, &d);"
    body = replace(body, marker, marker + """
        VkRegularDeviceRead fill;
        regular_device_destination(dst, n, &d, &fill);""")
    body = replace(body, "        end_gpu_write(ex, write);", """        end_gpu_write(ex, write);
        regular_device_bound(&fill, REGULAR_DEVICE_FILL, 0);""")
    return source[:start] + body + source[end:]


def compose(baseline, output, overlay):
    transforms = {"vk_memory.c": memory, "vk_exec_draw.c": draw, "vk_exec_xfer.c": transfers,
                  "vk_regular_buffer.h": regular_header, "vk_texture_uses.h": batch,
                  "memory.c": host_memory, "resource_command_effects.h": effects_header,
                  "resource_command_effects.c": effects}
    original = {}
    result = {}
    for name, callback in transforms.items():
        path = baseline / name
        if overlay and (overlay / name).is_file(): path = overlay / name
        key = "runtime/" + name
        raw = path.read_bytes()
        original[key] = sha256(raw).hexdigest()
        result[key] = callback(raw.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
    for path in sorted(PACKET.iterdir()):
        result["runtime/" + path.name] = path.read_bytes()
    for name, contents in result.items():
        path = output / "lane" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(contents)
    (output / "lane.json").write_text(json.dumps({"files": sorted(result), "layout_changes": False}, indent=2) + "\n")
    (output / "composed.json").write_text(json.dumps({"input_sha256": original,
        "output_sha256": {name: sha256(data).hexdigest() for name, data in result.items()}}, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("--output", type=Path, default=HERE)
    parser.add_argument("--overlay", type=Path)
    args = parser.parse_args()
    compose(args.baseline, args.output, args.overlay)

