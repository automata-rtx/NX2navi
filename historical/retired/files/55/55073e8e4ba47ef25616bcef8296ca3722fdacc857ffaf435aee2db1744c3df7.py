from pathlib import Path
import shutil

LEAF = Path(__file__).resolve().parent
PARENT = LEAF.with_name("resource-core-hybrid-converted-segments-on-mesh")
OUT = LEAF / "gameplay"
OUT.mkdir(exist_ok=True)
for name in ("preflight.py", "compact_wsi.py", "fg_companion.py", "terminal_report_native_aa.py",
             "resource-path-game-stage.json"):
    shutil.copyfile(PARENT / "gameplay" / name, OUT / name)


def edit(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Ambiguous gameplay source anchor {before!r}")
    return source.replace(before, after)


def source(name):
    return (PARENT / "gameplay" / name).read_text(encoding="utf-8")


def write(name, value):
    (OUT / name).write_text(value, encoding="utf-8")
    compile(value, name, "exec")


launch = source("launch_pair.py")
launch = edit(launch, "24713ae8a49042396cf4741ad8707a72a399240eb3867c05c528c7d0ffb474b1",
              "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955")
launch = edit(launch, "resource-core-hybrid-mesh-indirect-on-readback", PARENT.name)
launch = edit(launch, "Converted 90-layer arrays must descend from verified 24713ae8",
              "Resident source preservation must descend from verified fdd563ad")
write("launch_pair.py", launch)

run = source("run_native_game_aa.py")
run = edit(run, '    settings["CONVERTED_LAYER_OBS"] = "1"',
           '    settings["CONVERTED_LAYER_OBS"] = "1"\n'
           '    settings["STRIPED_RESIDENCY_OBS"] = "1"\n'
           '    settings["VOLUME_SAMPLE_OBS"] = "1"')
run = edit(run, "placed-image|transfer-plane) ", "placed-image|transfer-plane|converted-array|volume-sample) ")
write("run_native_game_aa.py", run)

review = source("route_review.py")
review = edit(review, 'SETTING_DIAGNOSTICS = {', 'SETTING_DIAGNOSTICS = {"STRIPED_RESIDENCY_OBS", "VOLUME_SAMPLE_OBS", ')
review = edit(review, "    buffer_image_emissions = []", "    buffer_image_emissions = []\n"
              "    resident_releases, volume_reads = [], []")
anchor = '        if "resource-core buffer-image emitted" in line:'
review = edit(review, anchor, r'''        if match := re.search(r"resource-core converted-array payload-released (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            resident_releases.append({"log_line": num, "log_after_world_start": bool(world_line), **fields})
        if match := re.search(r"resource-core volume-sample issued (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            volume_reads.append({"log_line": num, "log_after_world_start": bool(world_line), **fields})
''' + anchor)

anchor = '                 "large_converted_arrays": large_converted_observations(issued, layer_preparations),'
review = edit(review, anchor, anchor + '''
                 "resident_source_and_volume": resident_source_observations(resident_releases, issued, volume_reads),''')
anchor = 'def load_run(root):'
review = edit(review, anchor, r'''def resident_source_observations(releases, samples, volumes):
    def image_identity(value):
        return value.lower().removeprefix("0x").lstrip("0")
    by_owner = {}
    for row in releases:
        if row.get("layers") == "90" and row.get("mips") == "11" and int(row.get("released", 0)) > 0:
            key = (row["payload"], image_identity(row["image"]), row["format"])
            by_owner.setdefault(key, []).append(row)
    reuse = []
    striped = [{"log_line": observation["log_line"], **dict(re.findall(r"(\w+)=([^\s]+)", observation["text"]))}
               for observation in samples if "class=converted-astc-stripes " in observation["text"]]
    identity = ("serial", "slot", "registration", "mapping", "version", "image", "view", "upload", "instance")
    for row in striped:
        if row.get("material") != "reuse":
            continue
        key = (row["payload"], image_identity(row["image"]), row["format"])
        for release in by_owner.get(key, []):
            if release["log_line"] < row["log_line"]:
                before = next((earlier for earlier in reversed(striped)
                               if earlier["log_line"] < release["log_line"] and earlier["payload"] == row["payload"] and
                               all(earlier.get(k) == row.get(k) for k in identity)), None)
                if before:
                    reuse.append({"before_release": before, "raw_source_release": release,
                                  "same_resident_view_reused": row})
                break
    emitted = [row for row in volumes if row["log_after_world_start"]]
    return {
        "world_large_raw_payload_release_rows": sum(row["log_after_world_start"] for rows in by_owner.values() for row in rows),
        "observed_large_raw_payload_releases": sum(map(len, by_owner.values())),
        "actual_post_release_original_native_reuse": len(reuse), "first_reuse": reuse[:4],
        "first_release": releases[:4],
        "startup_volume_modes": dict(Counter(row["mode"] for row in volumes if not row["log_after_world_start"])),
        "first_startup_native_volume": next((row for row in volumes if not row["log_after_world_start"] and row["mode"] == "native-3d"), None),
        "in_world_volume_modes": dict(Counter(row["mode"] for row in emitted)),
        "first_actual_native_volume": next((row for row in emitted if row["mode"] == "native-3d"), None),
        "first_flat_derived_volume": next((row for row in emitted if row["mode"] == "flat-derived"), None),
        "first_pooled_3d_shader": next((row for row in emitted if row["mode"] == "pooled-shader"), None),
    }


''' + anchor)
write("route_review.py", review)
