from hashlib import sha256
import json
from pathlib import Path
import sys
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) == 2 else HERE.with_name(
    "resource-core-hybrid-native-physical-guards-on-segments-buffer-output")
manifest = json.loads((PARENT / "input-manifest.json").read_text())
proof = json.loads((PARENT / "verified-build.json").read_text())
assert manifest["sha256"] == proof["sha256"]


def digest(data):
    return sha256(data).hexdigest()


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected a single source anchor: {old[:170]}")
    return source.replace(old, new)


archive = PARENT / "source-overlay.zip"
assert digest(archive.read_bytes()) == proof["archive_sha256"]
files = ("resource_command_effects.h", "resource_command_effects.c", "vk_exec_draw.c")
with ZipFile(archive) as z:
    before = {f: z.read(f"runtime/{f}") for f in files}
sources = {name: data.decode() for name, data in before.items()}

h = sources["resource_command_effects.h"]
anchor = "RcRegistryResult resource_effects_attach_explicit_buffer(uint64_t address, uint64_t bytes, RcRegistryPhysicalWriter);"
h = replace(h, anchor, anchor + """
typedef int (*ResourceReflectedWriterMatch)(const void *, RcRegistryWriterKind, RcInterval, uint64_t image);
int resource_effects_match_reflected_writes(ResourceReflectedWriterMatch, const void *);
RcRegistryResult resource_effects_attach_reflected_physical(RcRegistryPhysicalWriter);""")
sources["resource_command_effects.h"] = h

c = sources["resource_command_effects.c"]
anchor = "    int emitted, opaque_resolved;"
c = replace(c, anchor, anchor + " \n    int reflected_writes_matched;")
anchor = "int resource_effects_is_opaque(const ResourceCommandEffects *e) {"
c = replace(c, anchor, """int resource_effects_match_reflected_writes(ResourceReflectedWriterMatch match, const void *binding) {
    if (!current || !current->emitted || current->native.emissions != 1 || current->native.mixed ||
        current->native.untracked || !current->native.recording.part || !resource_effects_is_opaque(current)) return 0;
    current->reflected_writes_matched = 0;
    for (const EffectClaim *claim = current->claims; claim; claim = claim->next) {
        if (claim->opaque || claim->kind == RC_REGISTRY_UNKNOWN) return 0;
        if (!claim->effect.range.size) continue;
        if (!match(binding, claim->kind, claim->effect, claim->pinned_image)) return 0;
        for (const EffectActual *actual = claim->actual; actual; actual = actual->next)
            if (actual->recorded && !match(binding, claim->kind, actual->interval, actual->image)) return 0;
    }
    return current->reflected_writes_matched = 1;
}

RcRegistryResult resource_effects_attach_reflected_physical(RcRegistryPhysicalWriter proof) {
    if (!current || !current->reflected_writes_matched || current->native.emissions != 1 ||
        current->native.untracked || current->native.mixed || !resource_effects_is_opaque(current))
        return RC_REGISTRY_UNSUPPORTED;
    return rc_registry_write_guard_physical(rc_registry_runtime(), current->opaque.ticket, current->position,
                                             current->native.recording, proof);
}

""" + anchor)
sources["resource_command_effects.c"] = c

c = sources["vk_exec_draw.c"]
anchor = "    int opaque_gpa_only, companion_writes, possible_linear_writes;"
c = replace(c, anchor, anchor + """
    const VkGpaNativeFootprint *physical_writes;
    uint32_t physical_buffer_members, physical_image_members;""")
anchor = "static void effect_gpa_commit(void);"
c = replace(c, anchor, anchor + """
static void physical_writer_dispatch_issued(VkExec *, const VkPipeInfo *, const GfxShader *, int other_writes);""")
anchor = """    if (prog_lead_on()) prog_lead(ex->prog, 2);
    vk_contact_flush(ex);"""
c = replace(c, anchor, """    if (prog_lead_on()) prog_lead(ex->prog, 2);
    const int before_contact = ex->recorded;
    vk_contact_flush(ex);
    int other_writes = ex->recorded != before_contact || vk_dump_armed;""")
anchor = """    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));   // ends the pass; earlier writes are visible to the shader
    int flat_stage = NVN_STAGE_CS;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = (uint32_t)d->x"""
c = replace(c, anchor, """    // Remember work outside the reflected compute body before granting its bounded writer union.
    const int pass_end = ex->recorded + !!ex->in_pass;
    vk_exec_pass_end(ex);
    other_writes |= ex->recorded != pass_end || ex->nfbl != 0;
    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));   // earlier writes are visible to the shader
    int flat_stage = NVN_STAGE_CS;
    const int before_flat = ex->recorded;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    other_writes |= before_flat != ex->recorded;
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = (uint32_t)d->x""")
anchor = """    storage_images_written(ex, 1);
    native_output_issued(ex);"""
c = replace(c, anchor, """    storage_images_written(ex, 1);
    physical_writer_dispatch_issued(ex, info, cs, other_writes);
    native_output_issued(ex);""")
anchor = "static void attach_explicit_buffer_scope("
c = replace(c, anchor, '#include "vk_native_writer_set.inc"\n\n' + anchor)
anchor = """            if (d->explicit_buffer.memory && emitted_native.emissions == 1)
                attach_explicit_buffer_scope(d, part);"""
c = replace(c, anchor, anchor + """
            if (d->physical_writes && d->gpa_binding_part == part)
                attach_reflected_writer_scope(d);""")
anchor = """void vk_exec_effects_release(void *declaration) {
    EffectDeclaration *d=declaration;if(!d)return;"""
c = replace(c, anchor, anchor + """
    vk_gpa_footprint_release(d->physical_writes);
    d->physical_writes = NULL;""")
sources["vk_exec_draw.c"] = c
sources["vk_native_writer_set.inc"] = (HERE / "writer.inc").read_text(encoding="utf-8")

output = HERE / "lane/runtime"
output.mkdir(parents=True, exist_ok=True)
pins = {}
for name, source in sources.items():
    data = source.encode()
    (output / name).write_bytes(data)
    pins[f"runtime/{name}"] = {"parent": digest(before[name]) if name in before else None, "sha256": digest(data)}
(HERE / "lane.json").write_text(json.dumps({
    "parent_exe_sha256": proof["sha256"], "layout_changes": False, "files": pins,
}, indent=2) + "\n")
print(proof["sha256"][:8], len(pins), "exact writer-set emitter paths")
