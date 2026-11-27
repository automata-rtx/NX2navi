"""Build an offscreen derivative from one verified parent and private functional graft."""

from hashlib import sha256
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
REFERENCE = BUILD / "resource-core-hybrid-11c/focused-native"


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one pinned fixture builder anchor: {old[:100]}")
    return source.replace(old, new, 1)


def build(parent, assembly, output, module):
    parent = parent.resolve(strict=True)
    assembly = assembly.resolve(strict=True)
    output = output.resolve()
    graft = json.loads((assembly / "composed.json").read_bytes())
    stage_path = REFERENCE / "stage.py"
    source = stage_path.read_text(encoding="utf-8")
    source = one(source, '    parent = RECIPE["PREVIOUS"] if syntax else STAGE',
                 '    parent = FUNCTIONAL_PARENT')
    patch = """
    for name, expected in GRAFT["input_sha256"].items():
        require(manifest["effective_source_inputs"][name] == expected, f"Functional graft has a different base: {name}")
    for name, expected in GRAFT["output_sha256"].items():
        path = FUNCTIONAL_ASSEMBLY / "lane" / name
        check(path, expected)
        payloads[name] = path.read_bytes()
"""
    source = one(source, '    if syntax:\n        for name in read(syntax_lane',
                 patch + '    if syntax:\n        for name in read(syntax_lane')
    anchor = '    regressions.update(IMAGE_REGRESSIONS["augment"](out, original, source, one, payloads))'
    source = one(source, anchor, anchor + '\n    regressions.update(EXTRA["augment"](out, original, source, one, payloads))')
    anchor = '        for item in ("stage.py", "image_regressions.py", "attachment.inc", "attachment_order.inc"):'
    source = one(source, anchor, '        bundle.write(EXTRA_FILE, "functional-probe-build.py")\n'
        '        bundle.write(FUNCTIONAL_ASSEMBLY / "composed.json", "functional-graft.json")\n' + anchor)
    source = one(source, '        "compile": commands, "link": command,',
                 '        "compile": commands, "link": command, "functional_graft": GRAFT,\n'
                 '        "functional_graft_sha256": RECIPE["file_hash"](FUNCTIONAL_ASSEMBLY / "composed.json"),')
    names = {Path(name).name for name in graft["output_sha256"] if name.endswith(".c")}
    entry = {"__file__": str(stage_path), "__name__": "functional_native_stage",
             "FUNCTIONAL_PARENT": parent, "FUNCTIONAL_ASSEMBLY": assembly, "GRAFT": graft,
             "EXTRA": runpy.run_path(str(module)), "EXTRA_FILE": module}
    if entry["EXTRA"].get("VERTEX_BIND_WITH_CONDITION"):
        source = one(source, '    vertex_bind = "    vkCmdBindVertexBuffers2',
            '    vertex_bind = "    if (!same_bind) vkCmdBindVertexBuffers2')
        source = one(source, '    focused_regular_vertex_bound(ex->fence,',
            '    if (!same_bind) focused_regular_vertex_bound(ex->fence,')
    exec(compile(source, str(stage_path), "exec"), entry)
    entry["UNITS"].update(names | set(entry["EXTRA"].get("EXTRA_UNITS", ())))
    output.mkdir(parents=True, exist_ok=False)
    entry["stage"](output, False, assembly)

