"""Compile one save-free derivative from the verified normal device-buffer checkpoint."""
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
REFERENCE = BUILD / "resource-core-hybrid-11d/focused-native"
DEVICE = BUILD / "resource-core-hybrid-device-buffer/focused-native"
CUT = BUILD / "resource-core-hybrid-11d/final-cut"


def one(source, old, new):
    if source.count(old) != 1:
        raise RuntimeError(f"Expected one native fixture anchor: {old[:110]}")
    return source.replace(old, new, 1)


def augment(out, original, put, replace, payloads):
    cut = runpy.run_path(str(CUT / "fixture.py"))
    put("vk_exec.c", cut["vk_exec"](original("vk_exec.c")))
    put("focused_attachment_order.inc", cut["attachment_order"](original("focused_attachment_order.inc")))
    device = runpy.run_path(str(DEVICE / "build.py"))
    return device["augment"](out, original, put, replace, payloads)


def main():
    path = REFERENCE / "stage.py"
    src = path.read_text(encoding="utf-8")
    src = one(src, "STAGE = FOCUS.parent", "REFERENCE = FOCUS\nFOCUS, STAGE = HERE, CANDIDATE")
    src = one(src, 'str(FOCUS / "image_regressions.py")',
        'str(REFERENCE / "image_regressions.py")')
    src = one(src, 'IMAGE_REGRESSIONS = runpy.run_path(str(REFERENCE / "image_regressions.py"))',
        'IMAGE_REGRESSIONS = load_image_fixture(REFERENCE)')
    src = one(src, '    vertex_bind = "    vkCmdBindVertexBuffers2', '    vertex_bind = "    if (!same_bind) vkCmdBindVertexBuffers2')
    src = one(src, '    focused_regular_vertex_bound(ex->fence,', '    if (!same_bind) focused_regular_vertex_bound(ex->fence,')
    anchor = '    regressions.update(IMAGE_REGRESSIONS["augment"](out, original, source, one, payloads))'
    src = one(src, anchor, anchor + '\n    regressions.update(augment(out, original, source, one, payloads))')
    anchor = '        for item in ("stage.py", "image_regressions.py", "attachment.inc", "attachment_order.inc"):'
    src = one(src, anchor, '''        for path in (HERE / "build.py", HERE / "run.py", DEVICE / "build.py",
                     DEVICE / "prepare.py", DEVICE / "verify.py", CUT / "fixture.py", CUT / "final-cut-probe.inc"):
            bundle.write(path, "device-build/" + path.parent.parent.name + "/" + path.name)
''' + anchor)
    src = one(src, "            path = FOCUS / item", "            path = REFERENCE / item")
    env = {"__name__": "replay_device_native", "__file__": str(path), "CANDIDATE": STAGE,
           "HERE": HERE, "DEVICE": DEVICE, "CUT": CUT, "augment": augment, "load_image_fixture": load_image_fixture}
    exec(compile(src, str(path), "exec"), env)
    env["stage"](HERE / "driver", False, STAGE)


def load_image_fixture(reference):
    path = reference / "image_regressions.py"
    src = path.read_text(encoding="utf-8")
    assert src.count("opaque_control != 3 && opaque_control != 4") == 2
    src = src.replace("opaque_control != 3 && opaque_control != 4",
                      "opaque_control != 3 && opaque_control != 4 && opaque_control != 5")
    env = {"__name__": "device_image_fixture", "__file__": str(path)}
    exec(compile(src, str(path), "exec"), env)
    return env


if __name__ == "__main__":
    main()
