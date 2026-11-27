"""Stage test-only controls that begin on the game's confirmed return."""
from hashlib import sha256
import json
from pathlib import Path
import sys
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) >= 2 else HERE.with_name(
    "resource-core-hybrid-converted-segments-on-mesh")
receipt = json.loads((PARENT / "verified-build.json").read_text())
manifest = json.loads((PARENT / "input-manifest.json").read_text())
archive = PARENT / "source-overlay.zip"
assert sha256(archive.read_bytes()).hexdigest() == receipt["archive_sha256"]
name = "runtime/debug_tools.c"
with ZipFile(archive) as z:
    if name in z.namelist():
        raw = z.read(name)
    else:
        path = PARENT / f"baseline-{manifest['parent_exe_sha256'][:8]}" / name
        raw = path.read_bytes()
assert sha256(raw).hexdigest() == manifest["effective_source_inputs"][name]
code = raw.decode().replace("\r\n", "\n")


def change(before, after):
    global code
    if code.count(before) != 1:
        raise RuntimeError(f"Ambiguous area control anchor {before!r}")
    code = code.replace(before, after)


anchor = "static void warp_tick(Cpu *c, uint64_t tick) {"
change(anchor, """static struct {
    char area[64], entrance[64];
    int configured, armed, used;
    int32_t lx, ly;
    uint32_t milliseconds;
    int64_t began;
} return_control;

static uint64_t return_control_present(void) {
    float page, step;
    uint64_t present;
    frame_step_flight(&page, &step, &present);
    return present;
}

static void return_control_configure(void) {
    if (return_control.configured) return;
    return_control.configured = 1;
    const char *value = cfg_get("NX2NAVI_DBG_RETURN_CONTROL");
    int lx, ly;
    unsigned ms;
    char extra;
    if (!value || sscanf(value, "%63s %63s %u %d %d %c", return_control.area, return_control.entrance,
                         &ms, &lx, &ly, &extra) != 5 || !ms || ms > 20000 ||
        lx < -32767 || lx > 32767 || ly < -32767 || ly > 32767 || (!lx && !ly))
        return;
    return_control.milliseconds = ms;
    return_control.lx = lx;
    return_control.ly = ly;
}

static void return_control_pad(int32_t *lx, int32_t *ly) {
    if (!return_control.armed) return;
    const int64_t now = frame_step_world_us();
    if (now < 0) return;
    char current[64];
    float p[3];
    const int present = text_get("Sequence_CurrentBanc", current) && !strcmp(current, return_control.area) &&
        dbg_player_pos(p);
    if (!present || now - return_control.began >= (int64_t)return_control.milliseconds * 1000) {
        if (present)
            rt_log("debug-area-return: movement-end area=%s world_us=%lld present=%llu player=%.3f,%.3f,%.3f",
                   current, (long long)now, (unsigned long long)return_control_present(), p[0], p[1], p[2]);
        else rt_log("debug-area-return: movement-aborted world_us=%lld", (long long)now);
        return_control.armed = 0;
        return;
    }
    *lx = return_control.lx;
    *ly = return_control.ly;
}

""" + anchor)
anchor = """        if (there || tick >= warp.at) {
            status_set(there ? "Arrived in %s, %s." """
change(anchor, """        if (there || tick >= warp.at) {
            if (there && return_control.milliseconds)
                rt_log("debug-area-return: arrived area=%s entrance=%s world_us=%lld tick=%llu present=%llu player=%.3f,%.3f,%.3f",
                       warp.area, warp.pos, (long long)frame_step_world_us(), (unsigned long long)tick,
                       (unsigned long long)return_control_present(),
                       p[0], p[1], p[2]);
            status_set(there ? "Arrived in %s, %s." """)
anchor = """        } else if (tick >= warp.at) {
            warp.state = W_IDLE;
        }"""
change(anchor, """        } else if (tick >= warp.at) {
            warp.state = W_IDLE;
            char current[64];
            const int64_t now = frame_step_world_us();
            if (return_control.milliseconds && !return_control.used && now >= 0 &&
                !strcmp(warp.area, return_control.area) && !strcmp(warp.pos, return_control.entrance) &&
                text_get("Sequence_CurrentBanc", current) && !strcmp(current, warp.area) && dbg_player_pos(p)) {
                return_control.began = now;
                return_control.used = return_control.armed = 1;
                rt_log("debug-area-return: movement-start area=%s entrance=%s world_us=%lld tick=%llu present=%llu "
                       "player=%.3f,%.3f,%.3f lx=%d ly=%d milliseconds=%u",
                       current, warp.pos, (long long)now, (unsigned long long)tick,
                       (unsigned long long)return_control_present(), p[0], p[1], p[2],
                       return_control.lx, return_control.ly, return_control.milliseconds);
            }
        }""")
change("    route_pad(lx, ly);", "    route_pad(lx, ly);\n    return_control_pad(lx, ly);")
anchor = '            status_set("Teleporting to %s, %s...", warp.area, warp.pos[0] ? warp.pos : "its default start");'
change(anchor, """            if (return_control.milliseconds) {
                char current[64];
                if (text_get("Sequence_CurrentBanc", current))
                    rt_log("debug-area-return: depart area=%s destination=%s entrance=%s world_us=%lld "
                           "tick=%llu present=%llu", current, warp.area, warp.pos, (long long)frame_step_world_us(),
                           (unsigned long long)tick, (unsigned long long)return_control_present());
            }
""" + anchor)
change("    test_script(tick);\n    warp_tick(c, tick);", "    return_control_configure();\n    test_script(tick);\n    warp_tick(c, tick);")

if "--writer-progress" in sys.argv[2:]:
    change('#include "host.h"', '#include "host.h"\n#include "resource_core_registry.h"')
    change("static void return_control_configure(void) {", """static void return_control_writer_cut(const char *phase) {
    RcRegistry *registry = rc_registry_runtime();
    const RcRegistryStats stats = rc_registry_stats(registry);
    const RcRegistryPosition handed = rc_registry_handed_cutoff(registry);
    rt_log("debug-area-return: writer-cut at=%s world_us=%lld present=%llu records=%u active=%u peak=%u "
           "pending=%u submitted=%u foreign=%u held=%u refusals=%llu handed_scene=%llu handed_ordinal=%llu",
           phase, (long long)frame_step_world_us(), (unsigned long long)return_control_present(), stats.records,
           stats.writers, stats.writer_peak, stats.writer_pending, stats.writer_submitted, stats.writer_foreign,
           stats.writer_holds, (unsigned long long)stats.writer_refusals,
           (unsigned long long)handed.scene, (unsigned long long)handed.ordinal);
}

static void return_control_configure(void) {""")
    change('            status_set(there ? "Arrived in %s, %s." ',
           '            if (there && return_control.milliseconds) return_control_writer_cut("arrived");\n'
           '            status_set(there ? "Arrived in %s, %s." ')
    change('                return_control.used = return_control.armed = 1;',
           '                return_control.used = return_control.armed = 1;\n'
           '                return_control_writer_cut("movement-start");')
    change('        return_control.armed = 0;\n        return;',
           '        return_control_writer_cut("movement-finish");\n'
           '        return_control.armed = 0;\n        return;')
    change('            status_set("Teleporting to %s, %s...", warp.area,',
           '            if (return_control.milliseconds) return_control_writer_cut("depart");\n'
           '            status_set("Teleporting to %s, %s...", warp.area,')

path = HERE / "area-controls" / name
path.parent.mkdir(parents=True, exist_ok=True)
path.write_bytes(code.encode())
(output := path.parent.parent / "lane.json").write_text(json.dumps({
    "parent_exe_sha256": receipt["sha256"], "layout_changes": False,
    "files": {name: {"sha256": sha256(path.read_bytes()).hexdigest()}},
}, indent=2) + "\n")
print(output)
