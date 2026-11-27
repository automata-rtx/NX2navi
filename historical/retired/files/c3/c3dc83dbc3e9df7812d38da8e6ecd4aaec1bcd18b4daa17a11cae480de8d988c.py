"""Preserve shared prefix settlement when a transfer-only scene has no draw context."""
from hashlib import sha256
import json
from pathlib import Path
from shutil import copyfile
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
OUT = HERE.with_name("resource-core-hybrid-area-part-transfer-safe")
proof = json.loads((HERE / "verified-build.json").read_bytes())
assert proof["sha256"] == "844976a80e8d9fba1486133dae0afe4666e5491a474afc48807126a9640d6127"
source = HERE / "source-overlay.zip"
assert sha256(source.read_bytes()).hexdigest() == proof["archive_sha256"]
reviewed = json.loads((HERE / "lane.json").read_bytes())
assert reviewed["parent_exe_sha256"] == proof["parent_exe_sha256"]
runtime = OUT / "lane/runtime"
runtime.mkdir(parents=True, exist_ok=True)
with ZipFile(source) as bundle:
    for name, expected in reviewed["files"].items():
        original = bundle.read(name)
        assert sha256(original).hexdigest() == expected["sha256"]
        (OUT / "lane" / name).write_bytes(original)
    name = "runtime/vk_exec_draw.c"
    old = bundle.read(name)
    before = b"void vk_exec_draw_prefix_complete(VkExec *ex) {\n    DrawCtx *d = ex->dc;\n    CbRes *r = d->res;"
    after = b"void vk_exec_draw_prefix_complete(VkExec *ex) {\n    DrawCtx *d = ex->dc;\n    if (!d) return;\n    CbRes *r = d->res;"
    assert old.count(before) == 1
    updated = old.replace(before, after)
    (OUT / "lane" / name).write_bytes(updated)
    reviewed["files"][name] = {"sha256": sha256(updated).hexdigest()}

fixture = OUT / "focused-native"
fixture.mkdir(exist_ok=True)
for name in ("build_driver.py", "patch_probe.py", "probe.inc", "run.py"):
    copyfile(HERE / "focused-native" / name, fixture / name)
(OUT / "lane.json").write_text(json.dumps(reviewed, indent=2) + "\n", encoding="utf8")
