"""Check the linked production defaults and execute the relevant offline differentials."""
import json
from hashlib import file_digest
from pathlib import Path
import shutil
import subprocess
import sys


OUT = Path(__file__).resolve().parent
ROOT = OUT.parents[2]
BUILD = ROOT / "build"
STAGE = BUILD / "resource-core-hybrid-player-fourfold-production"
RUNTIME = STAGE / "inputs/runtime"
TOOLS = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin"
STOCK = BUILD / "resource-core-hybrid-player-partial-prefix"


def digest(path):
    with path.open("rb") as source:
        return file_digest(source,"sha256").hexdigest()


def fragment(path, start, stop):
    source = path.read_text(encoding="utf-8")
    first = source.index(start)
    return source[first:source.index(stop,first)]


receipt = json.loads((STAGE / "verified-build.json").read_bytes())
closure = json.loads((STAGE / "source-provenance.json").read_bytes())
assert receipt["parent_exe_sha256"] == closure["parent"] == digest(STOCK / "ocarina.exe")
assert receipt["sha256"] == digest(STAGE / "ocarina.exe")
assert receipt["input_manifest_sha256"] == digest(STAGE / "input-manifest.json")
assert receipt["archive_sha256"] == digest(STAGE / "source-overlay.zip")
assert all(digest(RUNTIME / f) == want for f,want in closure["merged"].items())
assert closure["defaults"] == {"NX2NAVI_TEXTURE_NATIVE_COHORTS": "1"}
assert not any("exec_span" in name for name in closure["merged"])
assert 'rt_knob("TEXTURE_NATIVE_COHORTS", "1") == 1' in (RUNTIME / "texture_table_draw.inc").read_text(encoding="utf-8")
serial = (RUNTIME / "vk_exec.c").read_text(encoding="utf-8")
assert "const int serial_perf = RW.n > 0 && (rt_trace & RT_TRACE_PERF);" in serial
assert "const uint64_t perf_start = serial_perf ? kern_now_ns() : 0;" in serial

mixed = BUILD / "resource-core-hybrid-mixed-draw-packets"
for file, start, stop in (("vk_exec_draw.c", "static int mixed_uniform_descriptor(", "static VkDescriptorBufferInfo ubo_info_with_binding("),
                          ("vk_cpu_sample_source.inc", "static int cpu_sample_read_permitted(", "void vk_cpu_sample_release_locked("),
                          ("vk_cpu_sample_source.inc", "static int cpu_sample_resident_observe(", "static int cpu_sample_prepare_slot_locked(")):
    assert fragment(RUNTIME / file,start,stop) == fragment(mixed / "lane/runtime" / file,start,stop)

same = BUILD / "resource-core-hybrid-same-op-sample"
checks = STAGE / "verification"
checks.mkdir(exist_ok=True)
shutil.copyfile(same / "check.c", checks / "same_op.c")
shutil.copyfile(same / "baseline_feedback.inc", checks / "baseline_feedback.inc")
producer = fragment(RUNTIME / "vk_cpu_sample_source.inc", "static int cpu_sample_attachment_disjoint(",
                    "void vk_cpu_sample_note_converted_locked(")
assert producer.strip() == (same / "production_feedback.inc").read_text(encoding="utf-8").strip()
(checks / "production_feedback.inc").write_text(producer,encoding="utf-8")
binary = checks / "same_op.exe"
subprocess.run([TOOLS / "clang.exe","-std=gnu17","-O2","-Wall","-Werror","-I",ROOT / "runtime",
                checks / "same_op.c","-o",binary],check=True)
subprocess.run([binary],check=True)
subprocess.run([sys.executable,"-B",OUT / "check_complement.py","--runtime",RUNTIME],check=True)
subprocess.run([mixed / "check.exe"], check=True)
cohort = BUILD / "resource-core-hybrid-native-selection-cohorts"
for name in ("check.exe","fresh_deps_check.exe","fresh_deps_poll_check.exe"):
    subprocess.run([cohort / name],check=True)

(checks / "offline-validation.json").write_text(json.dumps({"sha256": receipt["sha256"],
    "input_manifest_sha256": receipt["input_manifest_sha256"],"archive_sha256": receipt["archive_sha256"],
    "defaults": closure["defaults"],"checks":["merged source provenance", "exact combined same-op helper differential",
        "retirement, physical alias and writable-run differential", "exact mixed helper fragments and fixture",
        "native cohorts and two fresh dependency fixtures", "serial timing gate disabled without performance trace"],
    "live_candidate_runs": 0},indent=2)+"\n",encoding="utf-8")
print("Linked production defaults and offline differentials verified.")
