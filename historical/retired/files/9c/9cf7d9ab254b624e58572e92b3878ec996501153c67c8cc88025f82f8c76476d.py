"""Freeze the editable 18-file 98111164 delta and compact paired results."""
from pathlib import Path
from shutil import copyfile
from zipfile import ZIP_DEFLATED, ZipFile
from hashlib import sha256
import json

from handoff import HERE, SHA, STAGE, digest, json_read, json_write, require


SOURCE = STAGE.parent / "resource-core-hybrid-player-fourfold-production"
COMPARE = HERE / "98111164-paired-results"
DELTA = HERE / "98111164-delta.zip"
receipt = json_read(SOURCE / "verified-build.json")
snapshot = json_read(SOURCE / "input-manifest.json")
parent = json_read(STAGE / "input-manifest.json")
composition = json_read(SOURCE / "source-provenance.json")
require(receipt["parent_exe_sha256"] == composition["parent"] == SHA, "Wrong candidate parent")
require(receipt["sha256"] == snapshot["sha256"] == digest(SOURCE / "ocarina.exe"), "Wrong experimental executable")
require(receipt["input_manifest_sha256"] == digest(SOURCE / "input-manifest.json"), "Wrong experimental manifest")
require(receipt["archive_sha256"] == digest(SOURCE / "source-overlay.zip"), "Wrong original experimental source overlay")
files = snapshot["lane_inputs"]
require(len(files) == 18 and {f"runtime/{key}":value for key,value in composition["merged"].items()} == files,
        "Experimental source closure does not contain all 18 changes")
deps = {Path(name):value for unit in snapshot["compile_dependencies"].values() for name,value in unit.items()}
with ZipFile(SOURCE / "source-overlay.zip") as original, ZipFile(DELTA,"x",compression=ZIP_DEFLATED,compresslevel=5) as out:
    for path, expected in sorted(files.items()):
        data = original.read(path)
        require(sha256(data).hexdigest() == expected == deps[SOURCE / "inputs" / path] == digest(SOURCE / "lane" / path), path)
        out.writestr(path,data)
    out.writestr("delta.json",json.dumps({"base_sha256":SHA,"candidate_sha256":receipt["sha256"],
        "base_source_sha256":{name:parent["effective_source_inputs"].get(name) for name in files},
        "files":files,"defaults":composition["defaults"],"original_overlay_sha256":receipt["archive_sha256"]},indent=2)+"\n")
    for name in ("verified-build.json","input-manifest.json","source-provenance.json","lane.json"):
        out.write(SOURCE / name, f"receipts/{name}")

COMPARE.mkdir()
for name in ("ACCEPTANCE.md","verified-build.json","verification/offline-validation.json","verification/desktop-verification.json"):
    target = COMPARE / name
    target.parent.mkdir(parents=True,exist_ok=True)
    copyfile(SOURCE / name,target)
for scene in ("kokiri","field"):
    relative = Path(f"gameplay/basics/{scene}-foreground-table-delta-1-full-cadence-clean-stack")
    target = COMPARE / relative
    target.mkdir(parents=True)
    for name in ("basics.json","production-work.json","fourfold-comparison.json","clean-cadence-summary.md"):
        copyfile(SOURCE / relative / name,target / name)
json_write(HERE / "98111164-preservation.json", {"candidate_sha256":receipt["sha256"],"source_files":len(files),
        "verified_delta_sha256":digest(DELTA),"delta_bytes":DELTA.stat().st_size,
        "verified_original_source_archive_sha256":receipt["archive_sha256"],"results":COMPARE.name})
print(f"Verified all {len(files)} experimental sources against archive, receipt and TU dependencies. Delta {DELTA.stat().st_size:,} bytes.")
