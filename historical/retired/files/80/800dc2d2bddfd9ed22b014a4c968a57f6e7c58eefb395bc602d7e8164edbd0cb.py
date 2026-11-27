from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

OUT = Path(__file__).resolve().parent
PARENT = OUT.parents[1] / "resource-core-hybrid-native-physical-guards-on-segments"
EXPECTED = "cd640c645d8354be1535a5b135c77ca2d54cdbf387c2b7a645a17216f73b9e83"
ARCHIVE = "206399f4bf6441b9627e483eb9cbfd1619e4345079a637e55a1db9371f21cd46"
FILES = ("resource_command_effects.c", "resource_command_effects.h", "vk_exec.h",
         "vk_exec_draw.c", "vk_exec_xfer.c")


def digest(data):
    return sha256(data).hexdigest()


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected a single source anchor: {old[:180]}")
    return source.replace(old, new)


receipt = json.loads((PARENT / "verified-build.json").read_text())
assert receipt["sha256"] == EXPECTED and receipt["archive_sha256"] == ARCHIVE
zip_path = PARENT / "source-overlay.zip"
assert digest(zip_path.read_bytes()) == ARCHIVE
with ZipFile(zip_path) as archive:
    before = {name: archive.read(f"runtime/{name}") for name in FILES}
sources = {name: data.decode() for name, data in before.items()}

c = sources["resource_command_effects.c"]
marker = "int resource_effects_is_opaque(const ResourceCommandEffects *e) {"
c = replace(c, marker, """static int contained_buffer_write(RcInterval interval, uint64_t start, uint64_t bytes) {
    return interval.range.size && interval.address >= start && interval.address - start < bytes &&
        interval.range.size <= bytes - (interval.address - start);
}

RcRegistryResult resource_effects_attach_explicit_buffer(uint64_t address, uint64_t bytes,
                                                         RcRegistryPhysicalWriter proof) {
    if (!current || !current->emitted || !resource_effects_is_opaque(current) || !address || !bytes ||
        bytes > UINT64_MAX - address || current->native.emissions != 1 ||
        current->native.untracked || current->native.mixed || !current->native.recording.part)
        return RC_REGISTRY_UNSUPPORTED;

    const uint64_t end = address + bytes;
    int first = 0, last = 0;
    for (const EffectClaim *c = current->claims; c; c = c->next) {
        if (c->opaque || c->kind != RC_REGISTRY_BUFFER || !c->ticket.id ||
            !contained_buffer_write(c->descriptor, address, bytes) ||
            !contained_buffer_write(c->effect, address, bytes))
            return RC_REGISTRY_UNSUPPORTED;
        // The raw rows describe this authored write. Mapped projections may cover the same rows independently.
        if (c->effect.mapping) continue;
        if (c->effect.range.backing != RC_GUEST_COMPATIBILITY_BACKING) return RC_REGISTRY_UNSUPPORTED;
        int recorded = 0;
        for (const EffectActual *a = c->actual; a; a = a->next) if (a->recorded) {
            if (a->image || !contained_buffer_write(a->interval, address, bytes))
                return RC_REGISTRY_UNSUPPORTED;
            if (a->interval.address == c->effect.address && rc_range_equal(a->interval.range, c->effect.range))
                recorded = 1;
        }
        if (!recorded) return RC_REGISTRY_UNSUPPORTED;
        first |= c->effect.address == address;
        last |= c->effect.address + c->effect.range.size == end;
    }
    if (!first || !last) return RC_REGISTRY_UNSUPPORTED;
    return rc_registry_write_guard_physical(rc_registry_runtime(), current->opaque.ticket, current->position,
                                             current->native.recording, proof);
}

""" + marker)
sources["resource_command_effects.c"] = c
h = sources["resource_command_effects.h"]
marker = "RcRegistryResult resource_effects_attach_physical(RcRegistryPhysicalWriter);"
h = replace(h, marker, marker + """
// The sole emitted command writes a selected buffer. The range must cover its original recorded raw rows.
RcRegistryResult resource_effects_attach_explicit_buffer(uint64_t address, uint64_t bytes, RcRegistryPhysicalWriter);""")
sources["resource_command_effects.h"] = h

h = sources["vk_exec.h"]
marker = "void vk_exec_graphics_effect_emitted(VkExec *);"
h = replace(h, marker, marker + """
void vk_exec_graphics_buffer_effect_emitted(VkExec *, uint64_t address, const VkMemSpan *, uint64_t bytes);""")
sources["vk_exec.h"] = h

c = sources["vk_exec_draw.c"]
marker = "    int opaque_gpa_only, companion_writes, possible_linear_writes;\n"
c = replace(c, marker, marker + """    VkGpaNativeRange explicit_buffer;
    uint64_t explicit_buffer_address;
""")
marker = "static void storage_images_written(VkExec *ex, int ordinary_native) {"
c = replace(c, marker, """void vk_exec_graphics_buffer_effect_emitted(VkExec *ex, uint64_t address, const VkMemSpan *span, uint64_t bytes) {
    vk_exec_graphics_effect_emitted(ex);
    EffectDeclaration *d = effect_current;
    // This opcode emits a single native destination buffer. Mirrored or unproved destinations retain the broad guard.
    if (!d || d->opcode != OP_COPY_T2B || !resource_effects_is_opaque(d->commands) ||
        !vk_mem_physical_buffer_write(span, bytes, &d->explicit_buffer)) return;
    d->explicit_buffer_address = address;
}

""" + marker)
marker = "void vk_exec_effects_recorded(void *declaration, int emitted) {"
c = replace(c, marker, """static void attach_explicit_buffer_scope(const EffectDeclaration *d, uint64_t part) {
    const VkGpaNativeRange range = d->explicit_buffer;
    const VkGpaNativeFootprint *scope = vk_gpa_footprint_from_buffer(range);
    RcRegistryResult status = RC_REGISTRY_CAPACITY;
    if (scope) {
        status = resource_effects_attach_explicit_buffer(d->explicit_buffer_address, range.size,
            (RcRegistryPhysicalWriter){.owner = (void *)scope, .disjoint = gpa_effect_disjoint,
                .release = gpa_effect_proof_release, .count = gpa_effect_proof_count, .range = gpa_effect_proof_range});
        if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);
    }
    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {
        static unsigned sampled[2][2];
        const unsigned world = frame_step_world_us() >= 0;
        const int attached = status == RC_REGISTRY_OK;
        if (__atomic_fetch_add(&sampled[world][attached], 1, __ATOMIC_RELAXED) < 12)
            rt_log("resource-core opaque-origin explicit-buffer world=%u scene=%llu ordinal=%llu part=%llu "
                   "opcode=%u memory=%p offset=%llu bytes=%llu external=%d attached=%d result=%d",
                   world, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                   (unsigned long long)part, d->opcode, (void *)range.memory, (unsigned long long)range.offset,
                   (unsigned long long)range.size, range.external, attached, status);
    }
}

""" + marker)
marker = "            if (d->opaque_gpa_only && d->gpa_recorded && d->gpa_binding_part == part) {"
c = replace(c, marker, """            if (d->explicit_buffer.memory && emitted_native.emissions == 1)
                attach_explicit_buffer_scope(d, part);
""" + marker)
sources["vk_exec_draw.c"] = c

c = sources["vk_exec_xfer.c"]
marker = """static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {
    Sub s;
    if (!sub_resolve(p->tex, &p->view, p->has_view, &p->r, 1, to_image, &s)) return;"""
c = replace(c, marker, """static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {
    const int before_resolve = ex->recorded;
    Sub s;
    if (!sub_resolve(p->tex, &p->view, p->has_view, &p->r, 1, to_image, &s)) return;
    int other_commands = ex->recorded != before_resolve || vk_dump_armed;""")
marker = """    vk_mem_count(m.cls, to_image ? VK_MUSE_COPY_SRC : VK_MUSE_GPU_WRITE, pitch.row_bytes * pitch.rows);
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);"""
c = replace(c, marker, """    vk_mem_count(m.cls, to_image ? VK_MUSE_COPY_SRC : VK_MUSE_GPU_WRITE, pitch.row_bytes * pitch.rows);
    // EndRendering alone adds one command. Stand-in or tone-map copies add their own writes.
    const int pass_end = ex->recorded + !!ex->in_pass;
    vk_exec_pass_end(ex);
    other_commands |= ex->recorded != pass_end || ex->nfbl != 0;
    vk_exec_barrier(ex);""")
marker = "        vkCmdCopyImageToBuffer(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);"
c = replace(c, marker, marker + """
        if (other_commands) resource_effects_emitted();
        vk_exec_graphics_buffer_effect_emitted(ex, p->src, &m, pitch.size);""")
marker = """    vk_exec_graphics_effect_emitted(ex);
    ex->recorded++;
    if (to_image) {"""
c = replace(c, marker, """    if (to_image) vk_exec_graphics_effect_emitted(ex);
    ex->recorded++;
    if (to_image) {""")
marker = "    if (op != OP_RENDER_ENABLE && op != OP_SIGNAL_EVENT) vk_contact_flush(ex);"
c = replace(c, marker, """    if (op != OP_RENDER_ENABLE && op != OP_SIGNAL_EVENT) {
        const int before_contact = ex->recorded;
        vk_contact_flush(ex);
        if (op == OP_COPY_T2B && before_contact != ex->recorded) resource_effects_emitted();
    }""")
sources["vk_exec_xfer.c"] = c

output = OUT / "runtime"
output.mkdir(exist_ok=True)
pins = {}
for name, source in sources.items():
    data = source.encode()
    (output / name).write_bytes(data)
    pins[f"runtime/{name}"] = {"parent": digest(before[name]), "candidate": digest(data)}
manifest = {"parent_exe_sha256": EXPECTED, "layout_changes": False, "files": pins}
(OUT / "composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print(json.dumps(manifest, indent=2))
