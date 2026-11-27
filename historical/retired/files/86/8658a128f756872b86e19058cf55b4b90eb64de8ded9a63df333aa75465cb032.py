"""Stage the common resolved graphics buffer inputs on accepted finite-mirror source."""
from hashlib import sha256
from json import loads
from os import environ
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-finite-mirror-ordered"
PIN = "56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98"
SOURCE = Path(environ["TEMP"]) / "nx2-gameplay-audit/sampled-corpus/archived-input"
RECIPE = HERE.parent / "resource-core-hybrid-12g/build_candidate.py"
UNITS = ("vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_sync.c", "vk_texture.c", "vk_usnap.c")
OUT = HERE / "bound-source"

def digest(data):
    return sha256(data).hexdigest()


def stage():
    pin = loads((PARENT / "verified-build.json").read_bytes())
    assert pin["sha256"] == PIN
    manifest_data = (PARENT / "input-manifest.json").read_bytes()
    assert digest(manifest_data) == pin["input_manifest_sha256"]
    manifest = loads(manifest_data)
    bundle = PARENT / "source-overlay.zip"
    assert digest(bundle.read_bytes()) == pin["archive_sha256"]
    with ZipFile(bundle) as archive:
        inherited = {name: archive.read(name) for name in manifest["source_overlay"]}
    assert {name: digest(raw) for name, raw in inherited.items()} == manifest["source_overlay"]
    changes = {}

    def read(name):
        name = "runtime/" + name
        raw = inherited[name] if name in inherited else (SOURCE / name).read_bytes()
        assert digest(raw) == manifest["effective_source_inputs"][name], name
        return raw.decode().replace("\r\n", "\n")

    def edit(name, before, after):
        key = "runtime/" + name
        text = changes[key] if key in changes else read(name)
        assert text.count(before) == 1, (name, before)
        changes[key] = text.replace(before, after, 1)

    edit("vk_regular_buffer.h", "    REGULAR_STORAGE_NATIVE_MIRROR\n", "    REGULAR_STORAGE_NATIVE_MIRROR,\n    REGULAR_STORAGE_NATIVE_IMPORT\n")
    edit("vk_regular_device_buffer.h", "    REGULAR_DEVICE_SHADER_STORAGE,\n", """    REGULAR_DEVICE_SHADER_STORAGE,
    REGULAR_DEVICE_UNIFORM,
    REGULAR_DEVICE_INDEX,
    REGULAR_DEVICE_MESH_COUNT,
    REGULAR_DEVICE_ROLE_COUNT,
""")
    edit("vk_regular_device_memory.inc", """            kind = REGULAR_STORAGE_NATIVE_MIRROR;
        }
    } else if (window && selected->alloc)""", """            kind = REGULAR_STORAGE_NATIVE_MIRROR;
        } else if (window == selected->pool && !window->smap && !selected->alloc && window->mem &&
                   window->buf == selected->buffer && address >= window->import_lo &&
                   selected->offset == address - window->import_lo && address < window->import_hi &&
                   bytes <= window->import_hi - address) {
            owner = window;
            kind = REGULAR_STORAGE_NATIVE_IMPORT;
        }
    } else if (window && selected->alloc)""")
    edit("vk_regular_device_draw.inc", "static void regular_device_bound(", """static const char *regular_device_role_name(VkRegularDeviceRole role) {
    static const char *const names[] = {"vertex", "dispatch-indirect", "draw-indirect", "readonly-storage",
        "copy-source", "copy-destination", "fill", "shader-storage", "uniform", "index", "mesh-count"};
    return names[role];
}

static const char *regular_device_carrier(VkRegularBufferStorage kind) {
    return kind == REGULAR_STORAGE_NATIVE_MIRROR ? "mirror" :
           kind == REGULAR_STORAGE_NATIVE_IMPORT ? "import" : "pool";
}

static void regular_device_bound(""")
    edit("vk_regular_device_draw.inc", "world_traced[REGULAR_DEVICE_SHADER_STORAGE + 1][2]",
        "world_traced[REGULAR_DEVICE_ROLE_COUNT][2]")
    edit("vk_regular_device_draw.inc", """            static const char *const names[] = {"vertex", "dispatch-indirect", "draw-indirect", "readonly-storage",
                                               "copy-source", "copy-destination", "fill", "shader-storage"};
            const char *name = names[role];""", "            const char *name = regular_device_role_name(role);")
    edit("vk_regular_device_draw.inc", 'read->storage_kind == REGULAR_STORAGE_NATIVE_MIRROR ? "mirror" : "pool", world,',
        "regular_device_carrier(read->storage_kind), world,")
    edit("vk_regular_device_draw.inc", """static void regular_device_bound(VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot) {
    if (!read->owner) return;
    uint64_t part = vk_regular_buffer_execute_use(read->owner, read->storage_kind, read->descriptor.buffer);""",
        """static void regular_device_note_bound(const VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot,
                                      uint64_t part) {""")
    edit("vk_regular_device_draw.inc", """    vk_regular_device_owner_release(read->owner, read->storage_kind);
    read->owner = NULL;
}""", """}

static void regular_device_bound(VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot) {
    if (!read->owner) return;
    const uint64_t part = vk_regular_buffer_execute_use(read->owner, read->storage_kind, read->descriptor.buffer);
    regular_device_note_bound(read, role, slot, part);
    vk_regular_device_owner_release(read->owner, read->storage_kind);
    read->owner = NULL;
}""")
    draw = "vk_exec_draw.c"
    edit(draw, "typedef struct { int st; const GfxShaderRes *res; } RsPtr;", """typedef struct { int st; const GfxShaderRes *res; } RsPtr;
enum { BUFFER_SELECTOR_NONE, BUFFER_SELECTOR_INLINE, BUFFER_SELECTOR_HOST, BUFFER_SELECTOR_CAPTURED,
       BUFFER_SELECTOR_VERIFIED_HOST };
typedef struct { uint64_t value, address, offset, mapping, authority; uint8_t kind; } BufferPointerRead;
typedef struct { RsPtr key; BufferPointerRead read; } BufferPointerMemo;
typedef struct {
    VkRegularDeviceRead read;
    BufferPointerRead source;
    VkMemSpan span;
    uint64_t requested, alignment, maximum, part;
    VkRegularDeviceRole role;
    uint32_t set, binding;
} ResolvedBufferInput;""")
    edit(draw, "#define PB_G 18", "#define PB_G 19")
    edit(draw, "    VkUsnapLease *prep_capture;", """    BufferPointerRead resolved_pointer_source;
    uint32_t resolved_descriptor_set, resolved_descriptor_binding;
    ResolvedBufferInput resolved_trace_packet[24];
    uint64_t resolved_trace_part;
    uint32_t resolved_trace_count;
    VkUsnapLease *prep_capture;""")
    edit(draw, "static int bind_range(VkExec *ex,", """static int resolved_input_reuse(VkExec *, uint64_t, uint64_t, uint64_t, uint64_t,
                                VkRegularDeviceRole, VkDescriptorBufferInfo *);
static void resolved_input_capture(VkExec *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    const VkMemSpan *, VkRegularDeviceRole);

static int bind_range(VkExec *ex,""")
    edit(draw, """                      uint32_t regular_member, VkDescriptorBufferInfo *out) {
    VkRegularBufferRole""", """                      uint32_t regular_member, VkRegularDeviceRole native_role, VkDescriptorBufferInfo *out) {
    if (!written && resolved_input_reuse(ex, addr, size, align, max, native_role, out)) return 1;
    VkRegularBufferRole""")
    edit(draw, """        *out = (VkDescriptorBufferInfo){sp.buffer, sp.offset, n};
        if (written) {""", """        *out = (VkDescriptorBufferInfo){sp.buffer, sp.offset, n};
        if (!written) resolved_input_capture(ex, addr, size, align, max, n, &sp, native_role);
        if (written) {""")
    edit(draw, "VK_MUSE_UBO, 0, UINT32_MAX, &bi)", "VK_MUSE_UBO, 0, UINT32_MAX, REGULAR_DEVICE_UNIFORM, &bi)")
    edit(draw, "VK_MUSE_UBO, 0, member, &bi)", "VK_MUSE_UBO, 0, member, REGULAR_DEVICE_UNIFORM, &bi)")
    edit(draw, """        uint32_t member = (uint32_t)(st * 32 + slot);
        VkRegularBufferRead *acquired""", """        uint32_t member = (uint32_t)(st * 32 + slot);
        if (resolved_input_reuse(ex, b->addr, b->size, align, max, REGULAR_DEVICE_UNIFORM, &bi)) return bi;
        VkRegularBufferRead *acquired""")
    edit(draw, "    ResourceCommandEffects *commands;\n    VkNativeEffectSet *native_effects;", """    ResourceCommandEffects *commands;
    ResolvedBufferInput *resolved;
    uint32_t resolved_count, resolved_capacity;
    BufferPointerMemo *buffer_pointers;
    uint32_t buffer_pointer_count, buffer_pointer_capacity;
    uint8_t reused_resolved_packet, reused_buffer_sets;
    VkNativeEffectSet *native_effects;""")
    edit(draw, '#include "vk_shader_buffer.inc"', '#include "vk_shader_buffer.inc"\n#include "vk_resolved_buffer_draw.inc"')
    edit(draw, "    ResourceCommandEffects *commands = d->commands;\n    for(int st=0;", """    ResourceCommandEffects *commands = d->commands;
    resolved_inputs_release(d);
    for(int st=0;""")
    edit(draw, "    commit_recorded_writes(ex);\n    vk_exec_targets_written(ex, plane_targets_issued", """    commit_recorded_writes(ex);
    resolved_inputs_issued(ex);
    vk_exec_targets_written(ex, plane_targets_issued""")
    changes["runtime/vk_resolved_buffer_draw.inc"] = (HERE / "vk_resolved_buffer_draw.inc").read_text(encoding="utf8")
    finish_sources(changes, edit)
    return pin, manifest, inherited, {name: raw.encode() for name, raw in changes.items()}


def finish_sources(changes, edit):
    draw = "vk_exec_draw.c"
    edit(draw, """    uint32_t set,binding;
    uint64_t addr,size,authority_size;""", """    uint32_t set,binding;
    BufferPointerRead pointer_source;
    uint64_t addr,size,authority_size;""")
    edit(draw, "static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out) {",
        "static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out, BufferPointerRead *source) {")
    edit(draw, "        *out=(p_bind_buf){0};memcpy(&out->addr,c->uniform_bytes[cs]+off,8);",
        """        *out=(p_bind_buf){0};memcpy(&out->addr,c->uniform_bytes[cs]+off,8);
        *source = (BufferPointerRead){.value=out->addr,.address=c->ex->ubo[c->stage][cs - 3].addr,
            .offset=off,.kind=BUFFER_SELECTOR_CAPTURED};""")
    edit(draw, "        memcpy(&addr,vk_usnap_map()+bi.offset+off,8);",
        """        memcpy(&addr,vk_usnap_map()+bi.offset+off,8);
        *source = (BufferPointerRead){.value=addr,.address=out->addr,.offset=off,.kind=BUFFER_SELECTOR_CAPTURED};""")
    edit(draw, """    p_bind_buf b={0};VkMemSpan sp;
    if(!effect_binding_address(c,r,&b)) return NULL;""", """    p_bind_buf b={0};VkMemSpan sp;
    BufferPointerRead source = {0};
    if(!effect_binding_address(c,r,&b,&source)) return NULL;""")
    edit(draw, """    *v=(EffectStorageCapture){.set=r->set,.binding=r->binding,.addr=addr,.size=n,.authority_size=n,""",
        """    *v=(EffectStorageCapture){.set=r->set,.binding=r->binding,.pointer_source=source,.addr=addr,.size=n,.authority_size=n,""")
    storage = """    if (!written && v->immutable) regular_retain_packed(ex, REGULAR_BUFFER_SSBO,
        (uint32_t)(st * 32 + v->binding), v->addr, v->descriptor.range, v->descriptor, VK_INDEX_TYPE_MAX_ENUM, 0, v->regular_owner, v->regular_storage);"""
    edit(draw, storage, storage + """
    else if (!written) {
        ex->dc->resolved_pointer_source = v->pointer_source;
        ResolvedBufferInput *input = resolved_input_find(ex, v->addr, v->size, 1, v->size, REGULAR_DEVICE_READONLY_STORAGE);
        if (input) resolved_input_bind(input);
        else
        resolved_input_capture(ex, v->addr, v->size, 1, v->size, v->descriptor.range, &v->span,
                               REGULAR_DEVICE_READONLY_STORAGE);
    }""")
    data = changes["runtime/" + draw]
    begin = data.index("static void regular_device_storage_bound(")
    end = data.index("static void bind_resources(", begin)
    edit(draw, data[begin:end], "")
    edit(draw, "    regular_device_storage_bound(ex, info, d, nd);\n", "")
    edit(draw, "    pool_domain_begin(ex, info);\n    regular_begin(ex);", """    pool_domain_begin(ex, info);
    if (effect_current) {
        effect_current->reused_resolved_packet = 0;
        effect_current->reused_buffer_sets = 0;
    }
    regular_begin(ex);""")
    edit(draw, "            BS.bind_skip++;\n            if (observe_output)", """            BS.bind_skip++;
            if (effect_current) effect_current->reused_resolved_packet = 1;
            if (observe_output)""")
    edit(draw, """        cx->B.res_valid = valid;
    }
    vk_exec_frame.bind_push_ns""", """        cx->B.res_valid = valid;
        if (valid) resolved_trace_store(ex);
    }
    vk_exec_frame.bind_push_ns""")
    edit(draw, """        VkDescSlot *o = &d[nd];
        int st = nvn_stage_of(b->stage), kind = 0;""", """        VkDescSlot *o = &d[nd];
        cx->resolved_descriptor_set = b->set;
        int st = nvn_stage_of(b->stage), kind = 0;""")
    edit(draw, """            if (equal) {
                BS.push_skip++;
                continue;""", """            if (equal) {
                BS.push_skip++;
                if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)(1u << s);
                continue;""")
    edit(draw, "            } else BS.set_reuse++;", """            } else {
                BS.set_reuse++;
                if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)(1u << s);
            }""")
    edit("vk_bind_prepared.h", "        out->buffer = ubo_info(ex, op->stage, in->slot);",
        "        ex->dc->resolved_descriptor_set = op->binding->set;\n        out->buffer = ubo_info(ex, op->stage, in->slot);")
    edit("vk_bind_prepared.h", "        out->buffer = ssbo_info(ex, op->stage, op->binding->res, op->binding->res->flags & 1);",
        """        ex->dc->resolved_descriptor_set = op->binding->set;
        out->buffer = ssbo_info(ex, op->stage, op->binding->res, op->binding->res->flags & 1);""")
    edit(draw, "    g[17] = rc_registry_authority_epoch(rc_registry_runtime());",
        "    g[17] = rc_registry_authority_epoch(rc_registry_runtime());\n    g[18] = ex->dc->prep_incarnation;")
    edit(draw, """    if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))
        return warn_once""", """    ResolvedBufferInput *native = !pinned_indices && d->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE ?
        resolved_input_find(ex, d->ibuf, bytes, isize[d->itype], bytes, REGULAR_DEVICE_INDEX) : NULL;
    if (native) sp = native->span;
    else if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))
        return warn_once""")
    edit(draw, """        VK_MEM_USE(sp);
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset,""", """        if (native) resolved_input_bind(native);
        else {
            VK_MEM_USE(sp);
            if (!pinned_indices)
                resolved_input_capture(ex, d->ibuf, bytes, isize[d->itype], bytes, bytes, &sp, REGULAR_DEVICE_INDEX);
        }
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset,""")
    pointers = (HERE / "vk_resolved_pointer_draw.inc").read_text(encoding="utf8")
    edit(draw, "static uint64_t ptr_addr(const VkExec *ex, int st, const GfxShaderRes *r) {",
        "static BufferPointerRead storage_pointer_read(const VkExec *ex, int st, const GfxShaderRes *r, int verify) {")
    edit(draw, """    uint64_t off = r->ptr - 1u, a = 0;
    VkMemSpan sp;
    if (!b || !b->addr || (b->size && b->size < off + 8) || upd_read(ex, b->addr + off, &a, 8)) return a;
    if (vk_mem_lookup(b->addr + off, 8, &sp)) memcpy(&a, (const void *)(uintptr_t)(b->addr + off), 8);
    return a;
}""", """    const uint64_t off = r->ptr - 1u;
    return !b || !b->addr || (b->size && b->size < off + 8) ? (BufferPointerRead){0} :
        buffer_pointer_word(ex, b->addr, off, verify && !ubo_ptr_res(r));
}

static uint64_t ptr_addr(const VkExec *ex, int st, const GfxShaderRes *r) {
    return storage_pointer_read(ex, st, r, 0).value;
}
""" + pointers)
    edit(draw, """static uint64_t ubo_ptr(const VkExec *ex, int st, const GfxShaderRes *r) {
    const p_bind_buf *u = &ex->ubo[st][r->cbuf_slot - 3];
    uint64_t off = (uint64_t)r->handle * 4, a = 0;
    VkMemSpan sp;
    if (!u->addr || u->size < off + 8 || upd_read(ex, u->addr + off, &a, 8)) return a;
    if (vk_mem_lookup(u->addr + off, 8, &sp)) memcpy(&a, (const void *)(uintptr_t)(u->addr + off), 8);
    return a;
}""", """static BufferPointerRead buffer_pointer_word(const VkExec *ex, uint64_t address, uint64_t offset, int verify) {
    BufferPointerRead read = {.address = address, .offset = offset};
    if (!address || address > UINT64_MAX - offset || address + offset > UINT64_MAX - 8) return read;
    if (upd_read(ex, address + offset, &read.value, 8)) read.kind = BUFFER_SELECTOR_INLINE;
    else {
        VkMemSpan span;
        if (vk_mem_lookup(address + offset, 8, &span)) {
            const uint8_t *visible = NULL;
            VkRegularBufferRead source = {.position = vk_exec_resource_position(), .address = address + offset, .bytes = 8};
            if (verify) {
                const char *reason;
                if (regular_cpu_read_select(&source, &span, &reason))
                    visible = regular_cpu_read_hold(&source, &reason);
            }
            if (visible) {
                memcpy(&read.value, visible, 8);
                mem_regular_read_release();
                read.mapping = source.mapping;
                read.authority = source.authority;
                read.kind = BUFFER_SELECTOR_VERIFIED_HOST;
            } else {
                memcpy(&read.value, (const void *)(uintptr_t)(address + offset), 8);
                read.kind = BUFFER_SELECTOR_HOST;
            }
        }
    }
    return read;
}

static BufferPointerRead uniform_pointer_read(const VkExec *ex, int st, const GfxShaderRes *r, int verify) {
    const p_bind_buf *u = &ex->ubo[st][r->cbuf_slot - 3];
    const uint64_t off = (uint64_t)r->handle * 4;
    return u->size < off + 8 ? (BufferPointerRead){0} : buffer_pointer_word(ex, u->addr, off, verify);
}

static uint64_t ubo_ptr(const VkExec *ex, int st, const GfxShaderRes *r) {
    return uniform_pointer_read(ex, st, r, 0).value;
}""")
    edit(draw, """static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    VkDescriptorBufferInfo captured;""", """static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    ex->dc->resolved_pointer_source = (BufferPointerRead){0};
    ex->dc->resolved_descriptor_binding = r->binding;
    VkDescriptorBufferInfo captured;""")
    edit(draw, """    if (r->ptr) up.addr = ptr_addr(ex, st, r), b = &up;   // size 0: up to the end of the backing
    else b = ssbo_direct(ex, st, r, &ubo, &up);""", """    if (r->ptr || ubo_ptr_res(r)) {
        ex->dc->resolved_pointer_source = original_buffer_pointer(ex, st, r);
        up.addr = ex->dc->resolved_pointer_source.value;
        b = &up;
    } else b = ssbo_direct(ex, st, r, &ubo, &up);""")
    edit(draw, "                       written, member, &bi)) {",
        "                       written, member, REGULAR_DEVICE_READONLY_STORAGE, &bi)) {")
    edit(draw, "        PUT(l->p[i].res->ptr ? ptr_addr(ex, l->p[i].st, l->p[i].res) : ubo_ptr(ex, l->p[i].st, l->p[i].res));",
        "        PUT(original_buffer_pointer(ex, l->p[i].st, l->p[i].res).value);")
    edit(draw, """static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {
    DrawCtx *const cx = ex->dc;""", """static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {
    DrawCtx *const cx = ex->dc;
    cx->resolved_descriptor_binding = (uint32_t)slot;""")


def main():
    pin, manifest, inherited, changes = stage()
    recipe = run_path(str(RECIPE), run_name="resolved_buffer_syntax")
    OUT.mkdir(exist_ok=True)
    build_pin = OUT / "composition-manifest.json"
    recipe["write_json"](build_pin, {"parent_exe_sha256": PIN, "layout_changes": False,
        "files": {name: {"sha256": digest(raw)} for name, raw in sorted(changes.items())}})
    for name, raw in changes.items():
        recipe["materialize"](OUT / name, raw)
    local = OUT / "syntax"
    local.mkdir(exist_ok=True)
    roots = []
    for name, raw in sorted({**inherited, **changes}.items()):
        path = local / "inputs" / name
        recipe["materialize"](path, raw)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": path.as_posix()})
    mapping = local / "overlay.json"
    recipe["write_json"](mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    controls = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](PARENT / "link.rsp")
    recipe["stage_compile_templates"](controls, list(UNITS), ordered)
    for name in UNITS:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        compile = controls["compile"][name]
        compile[compile.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = local
    commands, _ = recipe["compile_units"](controls, list(UNITS), mapping, ordered, recipe["link_environment"](controls), True)
    recipe["write_json"](OUT / "source-check.json", {"parent": pin["sha256"], "syntax": commands,
        "composition": digest(build_pin.read_bytes())})


if __name__ == "__main__":
    main()

