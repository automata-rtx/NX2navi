"""Compose the verified resolved-buffer packet over the accepted finite GPA table owner."""
from hashlib import sha256
from json import loads
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
DRAFT = run_path(str(HERE / "compose.py"), run_name="resolved_bound_parent")
REBASE = run_path(str(HERE.parent / "resource-core-hybrid-binding-buffers/rebase.py"), run_name="resolved_transplant")
RECIPE, SOURCE = DRAFT["RECIPE"], DRAFT["SOURCE"]
PARENT = HERE.parent / "resource-core-hybrid-finite-gpa-on-mirror"
PIN = "68f69401bc053ed05a8f4792f415accae5c5281c18ee1ab573e092eee26ef462"
OUT = HERE / "bound-on-68f"
UNITS = (*DRAFT["UNITS"], "vk_gpa.c")


def digest(raw):
    return sha256(raw).hexdigest()


def exact(name, manifest, payload):
    raw = payload[name] if name in payload else (SOURCE / name).read_bytes()
    assert digest(raw) == manifest["effective_source_inputs"][name], name
    return raw.replace(b"\r\n", b"\n")


def stage():
    old_pin, old_manifest, old_payload, authored = DRAFT["stage"]()
    native = loads((HERE / "focused-native-v2/verified-build.json").read_bytes())
    assert native["parent"] == old_pin["sha256"]
    assert {name: digest(raw) for name, raw in authored.items()} == native["sources"]
    for mode in ("import", "mirror"):
        proof = loads((HERE / f"focused-native-v2/run-{mode}/run.json").read_bytes())
        assert proof["exe"] == native["sha256"]

    proof = loads((PARENT / "verified-build.json").read_bytes())
    assert proof["sha256"] == PIN and proof["parent_exe_sha256"] == old_pin["sha256"]
    raw_manifest = (PARENT / "input-manifest.json").read_bytes()
    assert digest(raw_manifest) == proof["input_manifest_sha256"]
    manifest = loads(raw_manifest)
    archive = PARENT / "source-overlay.zip"
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    with ZipFile(archive) as bundle:
        payload = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: digest(raw) for name, raw in payload.items()} == manifest["source_overlay"]

    output = {}
    for name, raw in authored.items():
        if name == "runtime/vk_regular_buffer.h":
            base = exact(name, manifest, payload)
            old, new = b"    REGULAR_STORAGE_GPA_TABLE\n", b"    REGULAR_STORAGE_GPA_TABLE,\n    REGULAR_STORAGE_NATIVE_IMPORT\n"
            assert base.count(old) == 1
            raw = base.replace(old, new, 1)
        elif name in old_manifest["effective_source_inputs"]:
            raw = REBASE["transplant"](exact(name, old_manifest, old_payload), raw.replace(b"\r\n", b"\n"),
                                        exact(name, manifest, payload), name)
        else:
            assert name not in manifest["effective_source_inputs"], name
        output[name] = raw

    draw = "runtime/vk_exec_draw.c"
    original = exact(draw, manifest, payload)
    start = original.index(b"static void bind_finite_gpa(")
    end = original.index(b"static void bind_resources(", start)
    assert output[draw].count(original[start:end]) == 1, "Accepted GPA table binder changed"
    for name in ("runtime/vk_gpa.c", "runtime/vk_gpa.h", "runtime/vk_gpa_table_binding.inc", "runtime/vk_memory.c"):
        assert name not in output, "The accepted GPA map/provider source must remain inherited"
    return proof, manifest, payload, output, native["sha256"]


def main():
    proof, manifest, payload, output, native = stage()
    recipe = run_path(str(RECIPE), run_name="resolved_gpa_syntax")
    OUT.mkdir(exist_ok=True)
    spec = OUT / "composition-manifest.json"
    recipe["write_json"](spec, {"parent_exe_sha256": PIN, "layout_changes": False,
        "files": {name: {"sha256": digest(raw)} for name, raw in sorted(output.items())}})
    for name, raw in output.items():
        recipe["materialize"](OUT / name, raw)
    local = OUT / "syntax"
    local.mkdir(exist_ok=True)
    roots = []
    for name, raw in sorted({**payload, **output}.items()):
        path = local / "inputs" / name
        recipe["materialize"](path, raw)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": path.as_posix()})
    mapping = local / "overlay.json"
    recipe["write_json"](mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    base = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](PARENT / "link.rsp")
    recipe["stage_compile_templates"](base, list(UNITS), ordered)
    for name in UNITS:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        template = base["compile"][name]
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = local
    commands, _ = recipe["compile_units"](base, list(UNITS), mapping, ordered, recipe["link_environment"](base), True)
    recipe["write_json"](OUT / "source-check.json", {"parent": proof["sha256"], "syntax": commands,
        "composition": digest(spec.read_bytes()), "native_base_derivative": native})


if __name__ == "__main__":
    main()

