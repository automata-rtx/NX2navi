"""Build only the offscreen controls on the exact verified placed-frontier candidate."""
from argparse import ArgumentParser
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PARENT = BUILD / "resource-core-hybrid-canonical-frontier-on-inline"
SUBSTRATE = BUILD / "resource-core-hybrid-placed-opaque/focused-native/stage.py"
CONTROLS = runpy.run_path(str(HERE / "compose_controls.py"))


def main(name, syntax):
    out = (HERE / name).resolve()
    assert out.parent == HERE
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    assert proof["parent_exe_sha256"] == "ef94128e180f40d989fec9babddf94ec9d88fe3a31ab100839a4fa762438718f"
    source = HERE / ("verified-" + proof["sha256"][:16])
    source.mkdir(exist_ok=True)
    frozen = source / "composition-manifest.json"
    data = (json.dumps({"parent_exe_sha256": proof["sha256"], "source_overlay_sha256": proof["archive_sha256"],
                        "files": {}}, indent=2) + "\n").encode()
    if frozen.exists():
        assert frozen.read_bytes() == data
    else:
        frozen.write_bytes(data)
    graft = SUBSTRATE.read_text(encoding="utf-8")
    one = CONTROLS["one"]
    graft = one(graft, 'UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}',
        'UNITS = {"resource_command_effects.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_exec_xfer.c", "vk_texture.c"}')
    graft = one(graft, '    assert out.parent == HERE and not (out / "verified-build.json").exists()',
        '    assert out.parent == FRONTIER and not (out / "verified-build.json").exists()')
    graft = one(graft, '    fixture_parent, shaders = fixture(out, original, payloads)', '''    fixture_parent, shaders = fixture(out, original, payloads)
    def put(name, text):
        payloads["runtime/" + name] = text.encode()
    CONTROLS["augment"](original, payloads, put)''')
    graft = one(graft, '        bundle.write(source_path, "composition-manifest.json")', '''        bundle.write(source_path, "composition-manifest.json")
        for local_name in ("driver.py", "compose_controls.py", "frontier_effect.inc", "plan.json"):
            bundle.write(FRONTIER / local_name, "frontier-fixture/" + local_name)''')
    scope = {"__name__": "held_frontier_probe", "__file__": str(SUBSTRATE), "FRONTIER": HERE, "CONTROLS": CONTROLS}
    exec(compile(graft, str(SUBSTRATE), "exec"), scope)
    scoped_pin = scope["CHECK"]["PINS"]
    scoped_pin["PARENTS"][PARENT.name.removeprefix("resource-core-hybrid-")] = proof["sha256"]
    assert scope["CHECK"]["sha"](PARENT / "ocarina.exe") == proof["sha256"]
    scope["build"](PARENT, source, out, syntax)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("name")
    parser.add_argument("--syntax", action="store_true")
    args = parser.parse_args()
    main(args.name, args.syntax)
