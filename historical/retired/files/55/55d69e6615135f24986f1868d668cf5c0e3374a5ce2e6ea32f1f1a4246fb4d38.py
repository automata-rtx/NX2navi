"""Build the two-mode finite writer probe from exact 72c objects and the six-file source graft."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
STAGE = runpy.run_path(str(HERE / "stage.py"))
PARENT = STAGE["PARENT"]
BASE_PROBE = runpy.run_path(str(HERE / "compose.py"))["BASE"]
UNITS = ("resource_command_effects.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_memory.c", "vk_texture.c")


def read(path):
    return json.loads(path.read_bytes())


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Exact focused command seam changed: {old[:96]}")
    return source.replace(old, new, 1)


def focused(original, put, mirrored):
    base = read(BASE_PROBE / "verified-build.json")
    archive_path = BASE_PROBE / "probe-sources.zip"
    assert digest(archive_path) == base["source_archive_sha256"]
    fixture = HERE / ("composed-mirror" if mirrored else "composed")
    extensions = read(fixture / "fixture-source.json")
    assert extensions["fixture_base"] == base["sha256"]
    for name, expected in extensions["files"].items():
        raw = (fixture / name).read_bytes()
        assert sha256(raw).hexdigest() == expected
        put(Path(name).name, raw.decode())
    with ZipFile(archive_path) as bundle:
        for name in ("focused_compute_reader.inc", "focused_compute_reader_spv.h", "focused_compute_issue.inc", "focused_compute_issue.h"):
            put(name, bundle.read("runtime/" + name).decode())
        old_texture = bundle.read("runtime/vk_texture.c").decode()
        old_memory = bundle.read("runtime/vk_memory.c").decode()
    # Keep the original fixture's retained-owner checks, without unrelated regular-render or sampler probes.
    a = old_texture.index("\nvoid focused_texture_retire(")
    z = old_texture.index("\n}", a) + 2
    put("vk_texture.c", original("vk_texture.c") + old_texture[a:z] + "\n")
    memory = original("vk_memory.c")
    hook = "static void destroy_dead(VkCtx *c, const Dead *d) {"
    memory = once(memory, hook, "static VkImage focused_retired_image;\nstatic int focused_retired_views, focused_destroyed;\n" + hook)
    hook = "    if (d->destroyed) d->destroyed(d->context);"
    memory = once(memory, hook, "    if (d->handle == (uint64_t)(uintptr_t)focused_retired_image && d->kind == DEAD_IMAGE_VMA)\n"
                  "        __atomic_store_n(&focused_destroyed, 1, __ATOMIC_RELEASE);\n" + hook)
    start = old_memory.index("\nint focused_native_snapshot(")
    put("vk_memory.c", memory + old_memory[start:])
    execute = original("vk_exec.c")
    hook = "    return ex->recorded - part_start;   // what the last part holds"
    put("vk_exec.c", once(execute, hook, "    extern int focused_compute_finish_recording(int);\n"
                          "    return focused_compute_finish_recording(ex->recorded - part_start);"))
    draw = original("vk_exec_draw.c")
    hook = "static void op_dispatch(VkExec *ex, const p_dispatch *d) {"
    draw = once(draw, hook, '#include "focused_compute_issue.inc"\n\n' + hook)
    for command, opcode in (("vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);", "OP_DISPATCH"),
                            ("vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);", "OP_DISPATCH_IND")):
        draw = once(draw, "    " + command, f"    focused_compute_issue_record(ex, info, {opcode}, 0);\n    {command}")
    put("vk_exec_draw.c", draw)
    probe = original("vk_exec_probe.c")
    hook = "int probe_vkexec(void) {"
    probe = once(probe, hook, '#define FOCUSED_NATIVE_CUSTODY 1\n#define FOCUSED_NATIVE_EFFECTS 1\n'
                 '#include "focused_compute_probe.inc"\n#include "focused_finite_alias.inc"\n\n' + hook)
    put("focused_finite_alias.inc", (HERE / "alias_args.inc").read_text(encoding="utf-8"))
    hook = "    uint8_t *guest = (uint8_t *)(uintptr_t)heap;"
    put("vk_exec_probe.c", once(probe, hook, hook + '''
    const char *finite = getenv("NX2NAVI_PROBE_FINITE_BUFFER");
    if (finite) {
        const unsigned mode = !strcmp(finite, "mirror") ? 19 : !strcmp(finite, "aba") ? 7 :
            !strcmp(finite, "cancel") ? FOCUSED_FINITE_CANCEL : FOCUSED_FINITE_WRITE;
        const int bad = !strcmp(finite, "overlap") ? focused_finite_alias(b, guest) : focused_playable_test(b, guest, mode);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
'''))
    return extensions


def build(out, syntax, candidate=None):
    parent = PARENT if candidate is None else candidate
    proof = read(parent / "verified-build.json")
    m = read(parent / "input-manifest.json")
    assert digest(parent / "ocarina.exe") == proof["sha256"] == m["sha256"]
    assert digest(parent / "input-manifest.json") == proof["input_manifest_sha256"]
    assert digest(parent / "source-overlay.zip") == proof["archive_sha256"]
    assembly = STAGE["pin"](STAGE["FINITE"]) if candidate is None else None
    spec_path = assembly / "composed.json" if assembly else parent / "input-manifest.json"
    spec = read(spec_path)
    if candidate is None:
        assert proof["sha256"] == STAGE["PARENT_SHA"]
    else:
        assert "runtime/vk_mirror_origin.inc" in m["source_overlay"] and "runtime/vk_shader_buffer.inc" in m["source_overlay"]
    assert not (out / "verified-build.json").exists()
    out.mkdir(parents=True, exist_ok=True)
    recipe = runpy.run_path(str(parent / "build_candidate.py"))
    check = recipe["check_hash"]
    check(parent / "link.rsp", m["link_response_sha256"])
    ordered = recipe["read_response"](parent / "link.rsp")
    inherited = {**m["baseline_link_inputs"], **m["recompiled_objects"]}
    recipe["check_hashes"]({str(path): inherited[str(path)] for path in ordered})
    recipe["check_hashes"](m["generated_or_external_inputs"])
    recipe["check_hashes"](m["additional_link_inputs"])
    with ZipFile(parent / "source-overlay.zip") as archive:
        payload = {name: archive.read(name) for name in m["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payload.items()} == m["source_overlay"]
    if assembly:
        for name, expected in spec["output_sha256"].items():
            path = assembly / "lane" / name
            check(path, expected)
            payload[name] = path.read_bytes()

    def original(name):
        relative = "runtime/" + name
        if relative in payload:
            return payload[relative].decode().replace("\r\n", "\n")
        path = recipe["SOURCE"] / relative
        check(path, m["effective_source_inputs"][relative])
        return path.read_text(encoding="utf-8")

    def put(name, source):
        payload["runtime/" + name] = source.encode()

    fixture = focused(original, put, candidate is not None)
    overlay = out / "overlay.json"
    roots = []
    for name, raw in sorted(payload.items()):
        local = out / "inputs" / name
        recipe["materialize"](local, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(), "external-contents": local.as_posix()})
    write = recipe["write_json"]
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = read(recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](hybrid, list(UNITS), ordered)
    for name in UNITS:
        template = hybrid["compile"][name]
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = out
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, list(UNITS), overlay, ordered, env, syntax)
    if syntax:
        write(out / "source-check.json", {"parent": proof["sha256"], "composition": digest(spec_path), "fixture": fixture, "units": UNITS})
        return
    argv = [arg for arg in m["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    binary, command, _, rsp, libraries = recipe["link_candidate"]({**m, "link": argv}, ordered, replacements, env)
    assert libraries == m["additional_link_inputs"]
    exe = out / "ocarina.exe"
    binary.rename(exe)
    archive = out / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED) as bundle:
        for name, raw in sorted(payload.items()):
            bundle.writestr(name, raw)
        for name in ("compose.py", "stage.py", "driver.py", "shaders.py", "finite_args.inc", "mirror.py", "alias_args.inc"):
            bundle.write(HERE / name, "probe/" + name)
        bundle.write(spec_path, "finite-composition.json")
    result = {"sha256": digest(exe), "candidate_sha256": proof["sha256"], "functional_graft_sha256": digest(spec_path),
              "source_archive_sha256": digest(archive), "fixture": fixture, "compile": commands, "link": command,
              "link_response_sha256": digest(rsp), "changed_objects": {str(p): digest(p) for p in replacements.values()}}
    write(out / "verified-build.json", result)
    print(result["sha256"])


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("name")
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--candidate", type=Path, help="verified finite and mirror production candidate")
    args = parser.parse_args()
    out = (HERE / args.name).resolve()
    assert out.parent == HERE
    build(out, args.syntax, args.candidate.resolve(strict=True) if args.candidate else None)
