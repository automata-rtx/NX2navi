"""Compare expanded physical peer discovery to the original ordered list walk."""

import ctypes
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "address-index/tests"))
from check_selection import definition, generated


def main():
    candidate = HERE.parent / "source/runtime"
    actual = MATCH / "attachment-span/source/runtime"
    memory = (actual / "vk_memory.c").read_text()
    custody = (actual / "vk_native_custody_memory.inc").read_text()
    plane = (candidate / "vk_native_image_plane_memory.inc").read_text()
    original = (MATCH / "writer-growth/source/runtime/vk_native_image_plane_memory.inc").read_text()
    assert "*link = d->native->pool_next;\n            placed_peers_changed(pool);" in memory
    assert "pool->bound_images = hold;\n    placed_peers_changed(pool);" in custody
    assert "placed_peers_changed(hold->pool_placement);" in definition(custody, "native_image_place")
    declarations = re.search(r"enum \{ PLACED_PEER_CACHE_SLOTS .*?placed_peer_cache\[.*?\];", plane, re.S).group()
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    generated(out / "placed_peers_impl.h", "\n".join((
        definition(custody, "placed_peers_changed"),
        definition(plane, "placed_overlap"),
        definition(original, "placed_overlap_written").replace("placed_overlap_written", "original_overlap_written", 1)
            .replace("placed_overlap(", "measured_overlap("),
        definition(plane, "placed_peer_invalidate"),
        declarations,
        definition(plane, "placed_peer_append").replace("realloc(", "tested_realloc("),
        definition(plane, "placed_peer_report"),
        definition(plane, "placed_overlap_written").replace("placed_overlap(", "measured_overlap("),
    )))
    parent_dir = MATCH / "ordered-successor"
    parent_builder = runpy.run_path(str(parent_dir / "build_candidate.py"))
    inherited = parent_builder["PREV"]["PREV"]
    _, manifests, _, _, _, _, _, _ = inherited["inputs"]()
    clang = Path(manifests["flags"]["compile"]["vk_exec_draw.c"][0])
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"], "TEMP": str(out), "TMP": str(out)}
    exe = out / "check_placed_peers.exe"
    subprocess.run([str(clang), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=undefined",
                    "-fsanitize-trap=all", "-I", str(out), str(HERE / "placed_peers.c"), "-o", str(exe)],
                   check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)

    # Compile the enclosing translation unit against the exact WIP26 overlay.
    args = list((manifests["partial"]["compile"] | manifests["flags"]["compile"])["vk_memory.c"])
    source_root = Path(args[-1]).parents[1]
    receipt = json.loads((parent_dir / "build.json").read_bytes())
    overlay_path = parent_dir / "objects/overlay.json"
    parent_builder["pinned"](overlay_path, receipt["overlay_sha256"])
    overlay = json.loads(overlay_path.read_bytes())
    arrivals = set(path.name for path in candidate.iterdir())
    for entry in overlay["roots"]:
        name = Path(entry["name"]).name
        if name in arrivals:
            assert Path(entry["name"]).parent == source_root / "runtime"
            entry["external-contents"] = (candidate / name).as_posix()
            arrivals.remove(name)
    assert not arrivals
    vfs = out / "attachment-overlay.json"
    vfs.write_text(json.dumps(overlay), encoding="utf-8")
    dep = out / "vk_memory.d"
    for flag, value in (("-ivfsoverlay", vfs), ("-MF", dep), ("-o", out / "vk_memory.o")):
        args[args.index(flag) + 1] = str(value)
    subprocess.run(args, check=True, env=env)
    found = dep.read_text().replace("\\ ", " ").replace("\\", "/")
    assert all((source_root / "runtime" / name).as_posix() in found for name in ("vk_memory.c",
               "vk_native_custody_memory.inc", "vk_native_image_plane_memory.inc"))
    print("The full WIP26 memory translation unit compiled with the isolated attachment changes.")


if __name__ == "__main__":
    main()
