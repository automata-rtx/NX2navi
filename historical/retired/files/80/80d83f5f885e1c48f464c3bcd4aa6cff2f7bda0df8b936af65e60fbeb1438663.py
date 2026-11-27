"""Stage save-free typed storage writes and guarded native samples."""
from pathlib import Path
from hashlib import sha256
import json

HERE = Path(__file__).resolve().parent

def one(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise RuntimeError(f"Expected one fixture hook at {anchor[:90]}")
    return source.replace(anchor, replacement, 1)

def stage(dest, original):
    probe = one(original("vk_exec_probe.c"), "int probe_vkexec(void) {",
                '#include "focused_compute_storage_probe.inc"\n\nint probe_vkexec(void) {')
    probe = one(probe, "    uint64_t first = 0, last = 0;", """    const char *mode = getenv("NX2NAVI_PROBE_DIRECT_STORAGE");
    if (mode) {
        const int bad = storage_probe_test(b, guest, (unsigned)atoi(mode));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    ret = "    return ex->recorded - part_start;   // what the last part holds"
    replay = one(original("vk_exec.c"), ret, "    extern int focused_storage_finish_recording(int);\n"
                 "    return focused_storage_finish_recording(ex->recorded - part_start);")
    files = {"vk_exec_probe.c":probe, "vk_exec.c":replay,
             "focused_compute_storage_probe.inc":(HERE / "fixture/probe.inc").read_text(encoding="utf8"),
             "compute_store_spv.h":(HERE / "fixture/compute_store_spv.h").read_text(encoding="utf8")}
    dest.mkdir(parents=True, exist_ok=True)
    for name, value in files.items():
        (dest / name).write_text(value, encoding="utf8", newline="")
    manifest = {name:sha256((dest/name).read_bytes()).hexdigest() for name in files}
    modules = {file.stem:sha256(file.read_bytes()).hexdigest() for file in sorted((HERE/"fixture").glob("*.spv"))}
    (dest.parent / "probe-inputs.json").write_text(json.dumps({"files":manifest, "modules":modules},indent=2)+"\n")
