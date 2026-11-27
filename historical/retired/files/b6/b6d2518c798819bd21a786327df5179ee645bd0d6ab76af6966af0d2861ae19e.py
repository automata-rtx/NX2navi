"""Compose the two frozen source lanes and the named-install patch."""

from hashlib import sha256
import json
from pathlib import Path
import shutil
import subprocess

from patch_named_install import main as patch_named_install


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
PROOF = BUILD / "resource-core-hybrid-player-table-proof/inputs/runtime"
FIELD = BUILD / "resource-core-hybrid-field-replay/inputs/runtime"
BINDING = BUILD / "resource-core-hybrid-field-binding-offline/lane/runtime"
TEXTURE = BUILD / "resource-core-hybrid-player-texture-chain/lane/runtime"

BINDING_FILES = ("vk_texture_uses.h", "vk_native_effect_history.inc", "vk_native_output_order.inc")
TEXTURE_FILES = ("texture_table_draw.inc", "texture_table_sample.inc", "texture_table_members.inc")
INSTALL_FILES = ("texture_table_view_hold.inc", "vk_texture_table.h")


def main():
    out = ROOT / "lane/runtime"
    out.mkdir(parents=True, exist_ok=True)
    shared = "vk_exec_draw.c"
    for name in (*BINDING_FILES, shared):
        if (PROOF / name).read_bytes() != (FIELD / name).read_bytes():
            raise ValueError(f"proof and Field binding source snapshots differ for {name}")
    result = subprocess.run(["git", "merge-file", "-p", str(BINDING / shared),
                             str(PROOF / shared), str(TEXTURE / shared)],
                            check=True, capture_output=True)
    (out / shared).write_bytes(result.stdout)
    for source, files in ((BINDING, BINDING_FILES), (TEXTURE, TEXTURE_FILES), (PROOF, INSTALL_FILES)):
        for name in files:
            shutil.copyfile(source / name, out / name)
    patch_named_install(out)
    names = sorted((shared, *BINDING_FILES, *TEXTURE_FILES, *INSTALL_FILES))
    if sorted(path.name for path in out.iterdir()) != names:
        raise ValueError("unexpected files in combined lane")
    for name in names:
        if (out / name).read_bytes() == (PROOF / name).read_bytes():
            raise ValueError(f"unchanged file in combined lane: {name}")
    lane = {"layout_changes": False, "files": [f"runtime/{name}" for name in names]}
    (ROOT / "lane.json").write_text(json.dumps(lane, indent=2) + "\n", encoding="utf-8")
    snapshots = {
        lane: {name: sha256((source / name).read_bytes()).hexdigest() for name in files}
        for lane, source, files in (("binding", BINDING, (*BINDING_FILES, shared)),
                                    ("texture", TEXTURE, (*TEXTURE_FILES, shared)))
    }
    (ROOT / "offline/lane-snapshots.json").write_text(json.dumps(snapshots, indent=2) + "\n", encoding="utf-8")
    print(f"Combined {len(names)} files from frozen lanes and applied named install patch.")


if __name__ == "__main__":
    main()
