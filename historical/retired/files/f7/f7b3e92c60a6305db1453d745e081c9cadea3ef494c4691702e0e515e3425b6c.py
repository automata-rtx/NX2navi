"""Use the existing real frontier and depth fixtures for an opaque partial clear."""
from argparse import ArgumentParser
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
FRONTIER = BUILD / "resource-core-hybrid-canonical-frontier-on-12g/focused-native"
SUBSTRATE = BUILD / "resource-core-hybrid-placed-opaque/focused-native/stage.py"
CONTROLS = runpy.run_path(str(FRONTIER / "compose_controls.py"))
ONE = CONTROLS["one"]


def augment(original, payloads, put):
    CONTROLS["augment"](original, payloads, put)
    member = "runtime/focused_placed_attachment.inc"
    source = payloads[member].decode()
    source = ONE(source, "    if (fp_frontier_case == 2) {", "    if (fp_frontier_case == 2 || fp_frontier_case == 5) {")
    source = ONE(source, "    end = fp_draw(end, &program, &source, 1);\n    put(end, OP_END, NULL, 0);",
        "    if (fp_frontier_case == 5)\n"
        "        end = ft_depth_patch(end, &source, (p_scissor){XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H}, 0.75f);\n"
        "    else end = fp_draw(end, &program, &source, 1);\n    put(end, OP_END, NULL, 0);")
    put(Path(member).name, source)


def build(parent, manifest, label, syntax):
    assert manifest.name == "composition-manifest.json"
    proposal = json.loads(manifest.read_bytes())
    receipt = json.loads((parent / "verified-build.json").read_bytes())
    assert proposal["parent_exe_sha256"] == receipt["sha256"]
    raw = SUBSTRATE.read_text(encoding="utf-8")
    raw = ONE(raw, 'UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}',
        'UNITS = {"resource_command_effects.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_exec_xfer.c", "vk_texture.c"}')
    raw = ONE(raw, '    assert out.parent == HERE and not (out / "verified-build.json").exists()',
        '    assert out.parent == SCISSOR_PATH and not (out / "verified-build.json").exists()')
    raw = ONE(raw, '    fixture_parent, shaders = fixture(out, original, payloads)', '''    fixture_parent, shaders = fixture(out, original, payloads)
    def put(name, text):
        payloads["runtime/" + name] = text.encode()
    scissored_probe(original, payloads, put)''')
    raw = ONE(raw, '        bundle.write(source_path, "composition-manifest.json")',
        '        bundle.write(source_path, "composition-manifest.json")\n'
        '        bundle.write(SCISSOR_PATH / "scissored.py", "scissored.py")\n'
        '        for member in ("compose_controls.py", "frontier_effect.inc"):\n'
        '            bundle.write(FRONTIER / member, "frontier-fixture/" + member)')
    scope = {"__name__": "scissored_placed_probe", "__file__": str(SUBSTRATE), "SCISSOR_PATH": HERE,
             "FRONTIER": FRONTIER, "scissored_probe": augment}
    exec(compile(raw, str(SUBSTRATE), "exec"), scope)
    scope["CHECK"]["PINS"]["PARENTS"][parent.name.removeprefix("resource-core-hybrid-")] = receipt["sha256"]
    out = (HERE / label).resolve()
    assert out.parent == HERE
    scope["build"](parent, manifest.parent, out, syntax)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("proposal", type=Path)
    parser.add_argument("output")
    parser.add_argument("--syntax", action="store_true")
    args = parser.parse_args()
    build(args.parent.resolve(strict=True), args.proposal.resolve(strict=True), args.output, args.syntax)
