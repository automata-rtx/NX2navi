"""Prepare the evidence-only device trace and isolated protected route harness."""
from pathlib import Path
import shutil

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / "resource-core-hybrid-11d"
PIN = "8fd8b16a942ef04ad98d94c2df649526a02370f36ecde70b00c2ebdf1a902391"


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one device observation anchor: {old!r}")
    return source.replace(old, new, 1)


def draw(source):
    return one(source, """    if (vk_regular_buffer_trace()) {
        static unsigned traced;
        const unsigned row = __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED);
        if (row < 512) {""", """    static int observation;
    int mode = __atomic_load_n(&observation, __ATOMIC_RELAXED);
    if (!mode) {
        mode = rt_knob("REGULAR_DEVICE_WORLD_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&observation, mode, __ATOMIC_RELAXED);
    }
    const int trace = vk_regular_buffer_trace();
    const int world = mode == 2 && frame_step_world_us() >= 0;
    if (trace || world) {
        static unsigned traced, world_traced[REGULAR_DEVICE_FILL + 1];
        const int keep_world = world && __atomic_fetch_add(&world_traced[role], 1, __ATOMIC_RELAXED) < 24;
        if (keep_world || (trace && __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 512)) {""").replace(
            '"slot=%u authority=%s address=%#llx', '"slot=%u authority=%s carrier=%s world=%d address=%#llx').replace(
            'part, slot, authority, (unsigned long long)read->address', '''part, slot, authority,
                   read->storage_kind == REGULAR_STORAGE_NATIVE_MIRROR ? "mirror" : "pool", world,
                   (unsigned long long)read->address''')


def harness():
    source = PARENT / "gameplay"
    dest = HERE / "gameplay"
    dest.mkdir(exist_ok=True)
    for name in ("launch_pair.py", "run_native_game_aa.py", "preflight.py", "route_review.py",
                 "terminal_report_native_aa.py", "fg_companion.py", "compact_wsi.py", "resource-path-game-stage.json"):
        shutil.copyfile(source / name, dest / name)
    path = dest / "launch_pair.py"
    data = path.read_text()
    old = "a6aaf771d833f150c706642cb13c05eaf32e3983ded5907339cdcda5a72b12d0"
    data = one(data, old, PIN)
    data = one(data, 'with_name("resource-core-hybrid-11c")', 'with_name("resource-core-hybrid-11d")')
    data = one(data, "Native attachment candidate must descend from verified a6aaf771",
        "Device-buffer candidate must descend from verified 8fd8b16a")
    path.write_text(data, encoding="utf-8")
    path = dest / "run_native_game_aa.py"
    data = path.read_text()
    data = one(data, '    settings["IMAGE_PLANE_WATCH"] = "1"\n',
        '    settings["IMAGE_PLANE_WATCH"] = "1"\n    settings["REGULAR_DEVICE_WORLD_TRACE"] = "1"\n'
        '    settings["TRANSFER_CENSUS"] = "1"\n')
    path.write_text(data, encoding="utf-8")
    path = dest / "route_review.py"
    data = path.read_text()
    attachment_knob = '"PRESENT_SOURCE_TRACE", "IMAGE_PLANE_WATCH"'
    data = one(data, attachment_knob, attachment_knob + ', "REGULAR_DEVICE_WORLD_TRACE", "TRANSFER_CENSUS"')
    data = one(data, "def accepted_native_attachment(", '''def device_buffer_observations(rows):
    physical = Counter()
    ordered = Counter()
    examples = {}
    for row in rows:
        try:
            n = {key: int(row[key], 0) for key in ("scene", "ordinal", "part", "address", "mapping", "backing",
                                                     "backing_offset", "allocation", "incarnation", "offset", "range")}
            buffer = int(row["buffer"], 16)
        except (KeyError, ValueError):
            continue
        if min(n[key] for key in ("scene", "part", "address", "allocation", "incarnation", "range")) <= 0 or not buffer:
            continue
        role = row["role"]
        if role in ("vertex", "readonly-storage") and row.get("authority") == "physical" and row.get("carrier") == "mirror":
            if n["mapping"] or n["backing"]:
                continue
            physical[role] += 1
        elif role in ("dispatch-indirect", "draw-indirect") and row.get("authority") == "ordered-result":
            if row.get("carrier") != "pool" or not n["mapping"] or not n["backing"] or n["range"] != (
                    12 if role == "dispatch-indirect" else 20):
                continue
            ordered[role] += 1
        else:
            continue
        examples.setdefault(role, row)
    return {"mirrored_native_binds": dict(physical), "proved_normalized_indirect_binds": dict(ordered),
            "examples": examples}


def accepted_native_attachment(''')
    data = one(data, "    world, world_line = None, 0\n",
        "    world, world_line = None, 0\n    device_rows, transfer_rows = [], []\n")
    data = one(data, '        if world_line and (match := re.search(r"resource-core native-attachment load-issued (.*)", line)):', r'''
        if match := re.search(r"resource-core regular-device bound (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            if fields.get("world") == "1":
                device_rows.append(fields)
        if match := re.search(r"resource-core transfer-census (total|emitted) (.*)", line):
            transfer_rows.append({"phase": match[1], **dict(re.findall(r"(\w+)=([^\s]+)", match[2]))})
        if world_line and (match := re.search(r"resource-core native-attachment load-issued (.*)", line)):''')
    data = one(data, '    return run, {"native_only_attachment": native_only,',
        '''    return run, {"native_only_attachment": native_only,
                 "retained_device_buffers": device_buffer_observations(device_rows),
                 "recorded_transfer_census": transfer_rows,''')
    data = one(data, '                          ordinary_buffer_migration_checks=ordinary_buffer_gates(observed),',
        '''                          ordinary_buffer_migration_checks=ordinary_buffer_gates(observed),
                          retained_device_buffer_migration_checks={
                              "actual_world_mirrored_vertex_or_ordered_indirect": observed["retained_device_buffers"]["mirrored_native_binds"].get("vertex", 0) > 0
                              or observed["retained_device_buffers"]["proved_normalized_indirect_binds"] != {},
                          },''')
    path.write_text(data, encoding="utf-8")
    for path in dest.glob("*.py"):
        compile(path.read_bytes(), str(path), "exec")


if __name__ == "__main__":
    harness()
