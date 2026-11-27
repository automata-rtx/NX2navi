"""Attach only native fixture instrumentation to the exact area progress candidate."""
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
                '#include "focused_writer_probe.inc"\n\nint probe_vkexec(void) {')
    probe = one(probe, "    uint64_t first = 0, last = 0;", """    if (getenv("NX2NAVI_PROBE_FOCUSED_WRITER_PREFIX")) {
        const int bad = focused_writer_probe(b, guest, rt_knob("PROBE_FOCUSED_WRITER_CANCEL", "0"));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    replay = original("vk_exec.c")
    replay = one(replay, "static void vk_exec_writer_prefix(VkExec *ex) {",
                 "static _Thread_local uint64_t focused_writer_automatic_point;\n\n"
                 "static void vk_exec_writer_prefix(VkExec *ex) {")
    replay = one(replay, '    if (!exec_earlier_prefix(ex, through, &point)) prefix_refusal(ex, through, "writer-queue-marker");',
                 """    if (!exec_earlier_prefix(ex, through, &point)) prefix_refusal(ex, through, "writer-queue-marker");
    else focused_writer_automatic_point = point;""")
    replay = one(replay, """            vk_exec_effects_release(effect);
            ex->resource_op = 0;
            break;""", """            vk_exec_effects_release(effect);
            ex->resource_op = 0;
            extern int focused_writer_before_tail(uint32_t);
            if (h->op == OP_CLEAR_BUF && focused_writer_before_tail(((const p_clear_buf *)a)->value)) {
                uint64_t point = 0;
                const RcRegistryPosition through = {ex->fence, ex->resource_next * 2 + 1};
                if (!exec_earlier_prefix(ex, through, &point)) rt_fatal("focused writer prefix rejected");
                extern void focused_writer_record_progress(uint64_t, uint64_t, uint64_t);
                focused_writer_record_progress(ex->fence, focused_writer_automatic_point, point);
            }
            break;""")
    return_value = "    return ex->recorded - part_start;   // what the last part holds"
    replay = one(replay, return_value, "    extern int focused_writer_abandon_tail(int);\n"
                 "    return focused_writer_abandon_tail(ex->recorded - part_start);")
    files = {"vk_exec_probe.c":probe, "vk_exec.c":replay,
             "focused_writer_probe.inc":(HERE / "probe.inc").read_text(encoding="utf8")}
    dest.mkdir(parents=True, exist_ok=True)
    for name, value in files.items():
        (dest / name).write_text(value, encoding="utf8", newline="")
    manifest = {name:sha256((dest/name).read_bytes()).hexdigest() for name in files}
    (dest.parent / "probe-inputs.json").write_text(json.dumps({"files":manifest, "modules":{}},indent=2)+"\n")
