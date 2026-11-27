"""Run guarded real pool-bound image checks on the verified private Vulkan driver."""
from argparse import ArgumentParser
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PARENT = BUILD / "resource-core-hybrid-transfer-resolved"
REFERENCE = BUILD / "resource-core-hybrid-11d/focused-native/run.py"
MODES = {"bound": 4, "overlap": 5, "remap": 6}
PIXELS, GUARDS = 16_384, 2_112


def verify(lines, rows, require, mode):
    evidence = rows(lines, "focused-placement: ")
    sites = {int(item["operand"]): item for item in evidence if item["phase"] == "location"}
    phase = {item["phase"]: item for item in rows(lines, "focused-transfer: ")}
    issues = rows(lines, "resource-core transfer-plane issued ")
    native_writes = rows(lines, "resource-core placed-image written ")
    first, second, full = [sites[i] for i in range(3)]
    require(first["bound"] == "1" and second["bound"] == full["bound"] == str(int(mode != "overlap")),
            "source and target must have the exact asserted physical placement families")
    require(len({x["birth"] for x in sites.values()}) == len({x["image"] for x in sites.values()}) == 3,
            "distinct retained physical birth and image instances")
    if mode != "overlap":
        require(first["memory"] == second["memory"] == full["memory"] and
                int(first["offset"]) + int(first["size"]) <= int(second["offset"]) and
                int(second["offset"]) + int(second["size"]) <= int(full["offset"]),
                "distinct real intervals inside one actual VkDeviceMemory")
    start = phase["full-and-partial"]
    copies = [row for row in issues if row["scene"] == start["scene"]]
    require(len(copies) == 2 and all(row["domain"] == "pool-native" and row["format"] == "126" and row["aspect"] == "2"
                and row["source_birth"] == first["birth"] and row["source_image"] == first["image"]
                and int(row["source_version"]) and int(row["source_ordinal"]) < int(row["ordinal"]) for row in copies),
            "both expected same-format original depth copies selected the exact real pool-native predecessor")
    partial, = [row for row in copies if row["full"] == "0"]
    whole, = [row for row in copies if row["full"] == "1"]
    require(partial["destination_birth"] == second["birth"] and whole["destination_birth"] == full["birth"] and
            (partial["sx"], partial["sy"], partial["dx"], partial["dy"], partial["w"], partial["h"]) ==
            ("3", "5", "1", "1", "22", "14") and
            (int(start["pixels"]), int(start["guards"])) == (2 * PIXELS, 2 * GUARDS),
            "original full/windowed writes and their contiguous data and row guards")
    require(any(row["birth"] == first["birth"] and row["whole"] == "1" and row["memory"] == first["memory"]
                and row["mapping"] == first["mapping"] and int(row["ordinal"]) <= int(whole["source_ordinal"])
                for row in native_writes), "actual initialized native copy input and native pool memory join")
    load = phase["later-load"]
    loads = rows(lines, "resource-core native-attachment load-issued ")
    later_typed = any(row["scene"] == load["scene"] and row["prior_scene"] == partial["scene"] and
        row["prior_ordinal"] == partial["ordinal"] and row["owner"] == partial["destination_owner"] and
        row["prior_completed"] == "1" for row in loads)
    if mode == "overlap":
        require(not later_typed, "the canceled compatibility successor conservatively revoked its independent target version")
    else:
        require(later_typed, "later LOAD supplied by the exact completed native transfer")
    require((int(load["pixels"]), int(load["guards"])) == (PIXELS, GUARDS), "later depth LOAD has guarded pixels")
    canceled, observed = phase["recording"], phase["after-cancel"]
    require(canceled["handed"] == "0" and any(copy["scene"] == canceled["scene"] for copy in issues) and
            observed["prior"] == canceled["scene"] and int(observed["scene"]) > int(canceled["scene"]) and
            (int(observed["pixels"]), int(observed["guards"])) == (PIXELS, GUARDS),
            "an issued but unhanded copy leaves prior actual bytes and guards")
    if mode == "overlap":
        alias, = [item for item in evidence if item["phase"] == "alias-cancel"]
        physical_fill = rows(lines, "focused-placement-fill: ")
        declines = rows(lines, "resource-core transfer-plane qualification ")
        require(alias["source_mapping"] != alias["alias_mapping"] and alias["backing"] == first["backing"] and
                not any(copy["scene"] == alias["scene"] for copy in issues) and
                any(row["scene"] == alias["scene"] and row["result"] == "source-unproved" for row in declines) and
                any(row["scene"] == alias["scene"] and row["bytes"] == alias["written_bytes"] and row["actual"] == "1"
                    for row in physical_fill) and
                (int(alias["pixels"]), int(alias["guards"])) == (PIXELS, GUARDS),
                "actual raw writer through a second physical alias blocks prior native depth and canceled prefix leaves data")
        reverse, = [item for item in evidence if item["phase"] == "reverse"]
        require(any(row["scene"] == reverse["scene"] and row["domain"] == "pool-native" and row["full"] == "1" and
                    row["source_birth"] == full["birth"] and row["source_image"] == full["image"] and
                    row["destination_birth"] == first["birth"] and row["destination_image"] == first["image"] for row in issues) and
                (int(reverse["pixels"]), int(reverse["guards"])) == (PIXELS, GUARDS),
                "independent native source supplied the exact reverse copy to the physically placed depth image")
    if mode == "remap":
        moved, = [item for item in evidence if item["phase"] == "remap"]
        require(all(moved["old_" + key] != moved["new_" + key] for key in ("birth", "mapping", "backing")) and
                (int(moved["pixels"]), int(moved["guards"])) == (PIXELS, GUARDS),
                "actual retired allocation survived remap while detached successor owns independent pixels")
    return {"placement": evidence, "copies": issues, "native_writes": native_writes, "phases": phase, "loads": loads}


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("mode", choices=tuple(MODES))
    parser.add_argument("--driver", type=Path, default=HERE / "driver")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if driver.parent != HERE:
        parser.error("Use an exact driver inside the placed-image fixture folder")
    source = REFERENCE.read_text(encoding="utf-8")
    source = source.replace("from stage import FOCUS, STAGE, RECIPE", "FOCUS, STAGE, RECIPE = SETTINGS")
    source = source.replace('    driver = FOCUS / "driver"', '    driver = DRIVER')
    anchor = '    env = {key: value for key, value in os.environ.items()'
    assert source.count(anchor) == 1
    source = source.replace(anchor, '''    settings.pop("PROBE_FOCUSED_REGULAR", None)
    settings.pop("PROBE_CUSTODY", None)
    settings.update(PROBE_FOCUSED_TRANSFER=str(MODES[mode]), NATIVE_TRANSFER_TRACE="1", PLACED_IMAGE_TRACE="1",
                    TRANSFER_CENSUS="1", NATIVE_CUSTODY_LOG="1", NATIVE_ATTACHMENT_TRACE="1", DEPTH_INIT_INLINE="1",
                    MEMORY="mirror", RESOURCE_PREP="0", BARRIER_GAME="0")
''' + anchor)
    source = source.replace('"focused-native-attachment:", "FATAL:"',
        '"focused-native-attachment:", "focused-placement:", "focused-placement-fill:", "focused-transfer:", '
        '"placed-image ", "transfer-plane ", "transfer-census ", "FATAL:"')
    a = source.index('        if mode in {"c0", "sampler"}:\n            measured = verify_regression')
    b = source.index("    except (KeyError, ValueError)", a)
    source = source[:a] + '        measured = verify(lines=evidence, rows=rows, require=require, mode=mode)\n' + source[b:]
    anchor = '    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py")'
    source = "\n".join(line for line in source.splitlines() if not line.startswith(anchor)) + "\n"
    env = {"__file__": str(REFERENCE), "__name__": "placed_driver", "MODES": MODES, "DRIVER": driver,
           "SETTINGS": (HERE, PARENT, runpy.run_path(str(PARENT / "build_candidate.py")))}
    exec(compile(source, str(REFERENCE), "exec"), env)
    env["verify"] = verify
    env["run"](args.label, args.mode)


if __name__ == "__main__":
    main()
