from hashlib import sha256
from json import loads
from pathlib import Path
from zipfile import ZipFile
from runpy import run_path

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-12g"
UNITS = ("memory.c", "resource_command_effects.c", "vk_exec_draw.c", "vk_exec_xfer.c",
         "vk_memory.c", "vk_sync.c", "vk_texture.c")
def digest(data):
    return sha256(data).hexdigest()
def main():
    m = loads((PARENT / "input-manifest.json").read_bytes())
    p = loads((PARENT / "verified-build.json").read_bytes())
    assert p["sha256"].startswith("72c6b93d")
    assert p["input_manifest_sha256"] == digest((PARENT / "input-manifest.json").read_bytes())
    a = PARENT / "source-overlay.zip"
    assert p["archive_sha256"] == digest(a.read_bytes())
    recipe = run_path(str(PARENT / "build_candidate.py"), run_name="binding_buffer_syntax")
    out = HERE / "combined-source-check"
    root = out / "runtime"
    root.mkdir(exist_ok=True, parents=True)
    with ZipFile(a) as archive:
        payload = {name: archive.read(name) for name in m["source_overlay"]}
    assert {name: digest(raw) for name, raw in payload.items()} == m["source_overlay"]
    names = set()
    for selected in ("review-on-72c", "mirror-source"):
        for source in (HERE / selected / "runtime").iterdir():
            if not source.is_file():
                continue
            name = "runtime/" + source.name
            payload[name] = source.read_bytes()
            names.add(name)
    roots = []
    for name, raw in sorted(payload.items()):
        local = out / name
        recipe["materialize"](local, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(),
                      "external-contents": local.as_posix()})
    overlay = out / "overlay.json"
    recipe["write_json"](overlay, {"version": 0, "use-external-names": False,
                                   "case-sensitive": False, "roots": roots})
    h = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](PARENT / "link.rsp")
    recipe["stage_compile_templates"](h, list(UNITS), ordered)
    for name in UNITS:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        cmd = h["compile"][name]
        cmd[cmd.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = out
    commands, _ = recipe["compile_units"](h, list(UNITS), overlay, ordered,
                                          recipe["link_environment"](h), True)
    recipe["write_json"](out / "source-check.json", {"parent": p["sha256"], "syntax": commands,
                                                    "inputs": {name: digest(payload[name]) for name in sorted(names)}})
if __name__ == "__main__":
    main()

