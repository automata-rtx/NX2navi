"""Compose and source-check the finite shader + ordinary mirror packet on the accepted inline parent."""
from hashlib import sha256
from json import loads
from os import environ
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
rebase = run_path(str(HERE / "rebase.py"), run_name="finite_rebase")
stage, transplant = rebase["stage"], rebase["transplant"]
OLD = HERE.parent / "resource-core-hybrid-12g"
PARENT = HERE.parent / "resource-core-hybrid-inline-on-12g"
PARENT_SHA = "ef94128e180f40d989fec9babddf94ec9d88fe3a31ab100839a4fa762438718f"
UNITS = ("memory.c", "resource_command_effects.c", "vk_exec_draw.c", "vk_exec_xfer.c",
         "vk_memory.c", "vk_sync.c", "vk_texture.c")
SOURCE = Path(environ["TEMP"]) / "nx2-gameplay-audit/sampled-corpus/archived-input"
OUT = HERE / "combined-on-ef94-guarded"

def digest(data):
    return sha256(data).hexdigest()

def load(leaf, prefix):
    m_raw = (leaf / "input-manifest.json").read_bytes()
    p = loads((leaf / "verified-build.json").read_bytes())
    assert p["sha256"].startswith(prefix)
    a = leaf / "source-overlay.zip"
    assert p["input_manifest_sha256"] == digest(m_raw)
    assert p["archive_sha256"] == digest(a.read_bytes())
    m = loads(m_raw)
    with ZipFile(a) as archive:
        payload = {name: archive.read(name) for name in m["source_overlay"]}
    assert {name: digest(data) for name, data in payload.items()} == m["source_overlay"]
    return m, payload

def original(name, manifest, payload):
    if name in payload:
        return payload[name]
    raw = (SOURCE / name).read_bytes()
    assert digest(raw) == manifest["effective_source_inputs"][name], name
    return raw

def replace_once(data, old, new):
    a = old.encode()
    assert data.count(a) == 1, old
    return data.replace(a, new.encode(), 1)

def main():
    m, payload = load(PARENT, PARENT_SHA)
    old, old_payload = load(OLD, "72c6b93d")
    stage(PARENT, HERE / "finite-on-ef94")
    base = HERE / "review-on-72c/runtime"
    finite = HERE / "finite-on-ef94/runtime"
    additions = {f"runtime/{p.name}": p.read_bytes() for p in finite.iterdir()}
    for p in (HERE / "mirror-source/runtime").iterdir():
        name = f"runtime/{p.name}"
        data = p.read_bytes()
        if name in old["effective_source_inputs"] or (base / p.name).is_file():
            compare = (base / p.name).read_bytes() if (base / p.name).is_file() else original(name, old, old_payload)
            target = additions[name] if name in additions else original(name, m, payload)
            data = transplant(compare.replace(b"\r\n", b"\n"), data.replace(b"\r\n", b"\n"),
                              target.replace(b"\r\n", b"\n"), name)
        else:
            assert name not in m["effective_source_inputs"], name
        additions[name] = data

    inline = "runtime/vk_inline_uniform_draw.inc"
    additions[inline] = replace_once(original(inline, m, payload),
        "    write.output = (RcRegistryPosition){read.scene, read.ordinal + 1};",
        """    // The copy will overwrite this exact patch. Its normalized result does not claim the rest of the UBO.
    if (write.carrier.interval.mapping) {
        const RcRegistryBufferLocation location = regular_buffer_location(&write.carrier);
        resource_effects_buffer_prepare_native(&write.carrier.interval, 1, u->dst, location);
        resource_effects_buffer_access_native(&write.carrier.interval, 1, u->dst, location);
    }
    write.output = (RcRegistryPosition){read.scene, read.ordinal + 1};""")
    source = "runtime/vk_regular_device_memory.inc"
    additions[source] = replace_once(additions[source],
        "    return out->owner != NULL;\n}",
        "    if (out->owner) regular_device_mirror_source(out->owner, out);\n    return out->owner != NULL;\n}")
    transfer = "runtime/vk_exec_xfer.c"
    data = original(transfer, m, payload)
    data = replace_once(data,
        """    if (!span->alloc || !vk_regular_device_read(address, bytes, span, vk_exec_resource_position(), write)) return;
    if (!resource_effects_buffer_prepare_intervals(&write->interval, 1, 0)) {""",
        """    if (!vk_regular_device_read(address, bytes, span, vk_exec_resource_position(), write)) return;
    if (!write->interval.mapping || !resource_effects_buffer_prepare_intervals(&write->interval, 1, 0)) {""")
    data = replace_once(data,
        "if (s.alloc && regular_device_prepare_input(src, n, &s, vk_exec_resource_position(), &source_read) &&",
        "if (regular_device_prepare_input(src, n, &s, vk_exec_resource_position(), &source_read) &&")
    additions[transfer] = data
    draw = "runtime/vk_exec_draw.c"
    data = replace_once(additions[draw], '#include "vk_shader_buffer.inc"',
        '#include "vk_shader_buffer.inc"\n#include "vk_finite_buffer_trace.inc"')
    data = replace_once(data,
        """        if (b->kind == GFX_RES_SSBO && (b->res->flags & 1))
            cx->storage_buffers[i] = ssbo_info(ex, nvn_stage_of(b->stage), b->res, 1);""",
        """        if (b->kind == GFX_RES_SSBO && (b->res->flags & 1)) {
            const int stage = nvn_stage_of(b->stage);
            cx->storage_buffers[i] = ssbo_info(ex, stage, b->res, 1);
            shader_buffer_trace_packed(ex, stage, b->res, cx->storage_buffers[i]);
        }""")
    data = replace_once(data,
        """        if (regular_device_prepare_input(address, bytes, &selected, vk_exec_resource_position(), &read))
            regular_device_bound(&read, REGULAR_DEVICE_READONLY_STORAGE, binding->binding);""",
        """        if (regular_device_prepare_input(address, bytes, &selected, vk_exec_resource_position(), &read)) {
            read.program = ex->prog ? ex->prog->serial : 0;
            regular_device_bound(&read, REGULAR_DEVICE_READONLY_STORAGE, binding->binding);
        }""")
    data = replace_once(data,
        "    regular_device_bound(&indirect, REGULAR_DEVICE_DISPATCH_INDIRECT, 0);",
        """    indirect.program = ex->prog ? ex->prog->serial : 0;
    regular_device_bound(&indirect, REGULAR_DEVICE_DISPATCH_INDIRECT, 0);""")
    data = replace_once(data,
        """            vk_native_effect_unordered(vk_exec_resource_position());
            if (!resources->gpa_writes) resources->gpa_writes = vk_gpa_write_begin();""",
        """            vk_native_effect_unordered(vk_exec_resource_position());
            // An eventual GPA writer missed by original declaration can reach imported mirrors too.
            // The command's opaque guard owns its ordered exclusion until actual disposition.
            if (effect_current) resource_effects_opaque(effect_current->commands);
            if (!resources->gpa_writes) resources->gpa_writes = vk_gpa_write_begin();""")
    additions[draw] = data
    recipe = run_path(str(OLD / "build_candidate.py"), run_name="binding_buffer_syntax")
    OUT.mkdir(exist_ok=True)
    for name, raw in sorted(additions.items()):
        recipe["materialize"](OUT / name, raw)
    manifest = {"parent_exe_sha256": PARENT_SHA, "layout_changes": False,
                "files": {name: {"sha256": digest(data)} for name, data in sorted(additions.items())}}
    recipe["write_json"](OUT / "composition-manifest.json", manifest)
    roots = []
    local = OUT / "syntax"
    local.mkdir(exist_ok=True)
    for name, raw in sorted({**payload, **additions}.items()):
        staged = local / "inputs" / name
        recipe["materialize"](staged, raw)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": staged.as_posix()})
    overlay = local / "overlay.json"
    recipe["write_json"](overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    h = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](PARENT / "link.rsp")
    recipe["stage_compile_templates"](h, list(UNITS), ordered)
    for name in UNITS:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        cmd = h["compile"][name]
        cmd[cmd.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = local
    commands, _ = recipe["compile_units"](h, list(UNITS), overlay, ordered, recipe["link_environment"](h), True)
    recipe["write_json"](OUT / "source-check.json", {"parent": PARENT_SHA, "syntax": commands,
                                                 "composition": digest((OUT / "composition-manifest.json").read_bytes())})

if __name__ == "__main__":
    main()

