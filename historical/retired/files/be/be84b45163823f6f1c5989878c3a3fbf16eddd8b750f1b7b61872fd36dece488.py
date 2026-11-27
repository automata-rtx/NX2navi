"""Build the offscreen mesh projection comparison from the exact current source and objects."""
import argparse
from hashlib import sha256
from json import loads
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def once(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--syntax", action="store_true")
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    recipe = run_path(str(parent / "build_candidate.py"), run_name="mesh_native_recipe")
    proof = loads((parent / "verified-build.json").read_bytes())
    recipe["check_hash"](parent / "input-manifest.json", proof["input_manifest_sha256"])
    recipe["check_hash"](parent / "source-overlay.zip", proof["archive_sha256"])
    recipe["check_hash"](parent / "ocarina.exe", proof["sha256"])
    manifest = loads((parent / "input-manifest.json").read_bytes())
    recipe["check_hash"](parent / "link.rsp", manifest["link_response_sha256"])
    with ZipFile(parent / "source-overlay.zip") as bundle:
        sources = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in sources.items()} == manifest["source_overlay"]
    source = args.source.resolve(strict=True)
    spec = loads((source / "composition-manifest.json").read_bytes())
    for name, pins in spec["files"].items():
        assert manifest["effective_source_inputs"].get(name) == pins.get("parent"), name
        recipe["check_hash"](source / name, pins["candidate"])
        sources[name] = (source / name).read_bytes()

    def original(name):
        if name in sources:
            return sources[name].decode()
        path = recipe["SOURCE"] / name
        recipe["check_hash"](path, manifest["effective_source_inputs"][name])
        return path.read_text(encoding="utf-8")

    name = "runtime/vk_exec.c"
    sources[name] = once(original(name), "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_mesh_argument_finish(int);\n"
        "    return focused_mesh_argument_finish(ex->recorded - part_start);").encode()
    name = "runtime/mesh_fb_probe.c"
    text = once(original(name), "static int draw_part(const GfxBackend *b, uint8_t *guest) {",
                '#include "focused_mesh_argument_probe.inc"\n\nstatic int draw_part(const GfxBackend *b, uint8_t *guest) {')
    sources[name] = once(text, "    const GfxShader *fs = gfx_shader_own(meshfb_probe_f_spv,",
        "    if (rt_knob(\"PROBE_MESH_ARGUMENT\", \"0\")) {\n"
        "        int status = focused_mesh_argument_cases(b, guest, &pool, &color);\n"
        "        b->texture_release(&color);\n        b->pool_fini(&pool);\n        return status;\n    }\n\n"
        "    const GfxShader *fs = gfx_shader_own(meshfb_probe_f_spv,").encode()
    sources["runtime/focused_mesh_argument_probe.inc"] = (HERE / "probe.inc").read_bytes()
    generate = run_path(str(HERE / "shaders.py"))["generate"]
    sources["runtime/focused_mesh_argument_spv.h"] = generate(HERE.parents[2]).encode()
    roots = []
    for name, bytes_ in sorted(sources.items()):
        path = out / "inputs" / name
        recipe["materialize"](path, bytes_)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(),
                      "external-contents": path.as_posix()})
    mapping = out / "overlay.json"
    recipe["write_json"](mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    units = ["vk_exec_draw.c", "vk_memory.c", "vk_exec.c", "mesh_fb_probe.c"]
    base = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](parent / "link.rsp")
    recipe["stage_compile_templates"](base, units, ordered)
    for name in units:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        template = base["compile"][name]
        template[template.index("-o") + 1] = str(obj)
    env = recipe["link_environment"](base)
    recipe["compile_units"].__globals__["OUT"] = out
    commands, replacements = recipe["compile_units"](base, units, mapping, ordered, env, args.syntax)
    receipt = {"parent": proof["sha256"], "source": sha256((source / "composition-manifest.json").read_bytes()).hexdigest(),
               "compile": commands, "inputs": {name: sha256(raw).hexdigest() for name, raw in sorted(sources.items())}}
    if not args.syntax:
        inherited = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
        recipe["check_hashes"]({str(path): inherited[str(path)] for path in ordered})
        recipe["link_candidate"].__globals__["OUT"] = out
        link = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
        exe, _, _, response, libraries = recipe["link_candidate"]({**manifest, "link": link}, ordered, replacements, env)
        assert libraries == manifest["additional_link_inputs"]
        final = out / "ocarina.exe"
        exe.replace(final)
        receipt.update(executable=recipe["file_hash"](final), response=recipe["file_hash"](response))
    recipe["write_json"](out / ("source-check.json" if args.syntax else "verified-probe.json"), receipt)


if __name__ == "__main__":
    main()
