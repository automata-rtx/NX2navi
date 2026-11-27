"""Run a pinned save-free direct-image copy proof under the private GPU lease."""
import argparse
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
REFERENCE = BUILD / "resource-core-hybrid-11d/focused-native"


def verify_copy(lines, rows, require, mode):
    phase = {row["phase"]: row for row in rows(lines, "focused-transfer: ")}
    issued = rows(lines, "resource-core transfer-plane issued ")
    census = rows(lines, "resource-core transfer-census emitted ")
    direct = [row for row in census if row["copy"] == "t2t" and row["path"] == "copy"]
    require(direct and all(row["src_format"] == row["dst_format"] == "126" and row["src_aspect"] == "2"
                           and row["src_image"] != row["dst_image"] for row in direct),
            "Actual distinct D32 native images must be copied by the original direct command")
    if mode == 'alternate-plane':
        alternate = phase['alternate-plane']
        require(not issued and alternate['pixels'] == '1049' and int(alternate['guards']) > 0 and
                all(row['src_mip'] == row['dst_mip'] == row['src_layer'] == row['dst_layer'] == '1' for row in direct),
                'True unsupported original array/mip uses exact emitted compatibility subresource and preserves the other')
    elif mode == 'alias':
        topology = phase["alias-topology"]
        require(not issued and int(topology["backing"]) > 0 and topology["source_mapping"] != topology["destination_mapping"]
                and (phase["alias-compatibility"]["pixels"], phase["alias-compatibility"]["guards"]) == ("851", "800"),
                "Same canonical backing through two original maps must preserve compatibility and actual bytes")
    else:
        first = phase["full-and-partial"]
        load = phase["later-load"]
        recorded = phase["recording"]
        canceled = phase["after-cancel"]
        by_copy = [row for row in issued if row["scene"] == first["scene"]]
        require(len(by_copy) == 2 and {row["full"] for row in by_copy} == {"0", "1"}
                and (first["pixels"], first["guards"]) == ("1702", "1600"),
                "The guarded full and region copies must register their exact producer/output")
        partial, = [row for row in by_copy if row["full"] == "0"]
        require((partial["sx"], partial["sy"], partial["dx"], partial["dy"], partial["w"], partial["h"]) ==
                ("3", "5", "1", "1", "22", "14") and
                all((int(row["source_scene"]), int(row["source_ordinal"])) < (int(row["scene"]), int(row["ordinal"]))
                    and row["source_owner"] != row["destination_owner"] for row in issued),
                "Original source selection and distinct physical generation must precede the exact emitted destination")
        physical = [row for row in rows(lines, "resource-core native-attachment load-issued ")
                    if row["scene"] == load["scene"] and row["prior_scene"] == partial["scene"] and
                    row["prior_ordinal"] == partial["ordinal"] and row["owner"] == partial["destination_owner"] and
                    row["birth"] == partial["destination_birth"] and row["prior_completed"] == "1"]
        projected = [row for row in rows(lines, "resource-core image-plane load-issued ")
                     if row["scene"] == load["scene"] and row["producer_scene"] == partial["scene"] and
                     row["producer_ordinal"] == partial["ordinal"] and row["owner"] == partial["destination_owner"] and
                     row["birth"] == partial["destination_birth"]]
        require((physical or projected) and (load["pixels"], load["guards"]) == ("851", "800"),
                "Later actual D32 attachment LOAD must select the exact prior transferred version")
        require(recorded["handed"] == "0" and int(recorded["commands"]) > 0 and canceled["prior"] == recorded["scene"] and
                int(canceled["scene"]) > int(recorded["scene"]) and
                any(row["scene"] == recorded["scene"] for row in issued) and
                (canceled["pixels"], canceled["guards"]) == ("851", "800"),
                "Known-unhanded copy must leave public report and earlier contents unchanged")
    return {"stages": phase, "issued": issued, "emitted": census}


def main(parent, label, mode, driver):
    path = REFERENCE / "run.py"
    source = path.read_text(encoding="utf-8")
    source = source.replace("from stage import FOCUS, STAGE, RECIPE", "FOCUS, STAGE, RECIPE = SETTINGS")
    anchor = '    env = {key: value for key, value in os.environ.items()'
    assert source.count(anchor) == 1
    source = source.replace(anchor, '''    del settings["PROBE_FOCUSED_REGULAR"]
    settings.update(PROBE_FOCUSED_TRANSFER={"depth": "0", "alias": "1", "default-view": "2", "alternate-plane": "3"}[mode], NATIVE_TRANSFER_TRACE="1",
                    TRANSFER_CENSUS="1", NATIVE_CUSTODY_LOG="1", NATIVE_ATTACHMENT_TRACE="1",
                    MEMORY="mirror", RESOURCE_PREP="0", BARRIER_GAME="0")
''' + anchor)
    anchor = '"focused-native-attachment:", "FATAL:"'
    source = source.replace(anchor, '"focused-native-attachment:", "focused-transfer:", "transfer-plane ", '
                                    '"transfer-census ", "FATAL:"')
    a = source.index('        if mode in {"c0", "sampler"}:\n            measured = verify_regression')
    b = source.index("    except (KeyError, ValueError)", a)
    source = source[:a] + '        measured = verify_copy(evidence, rows, require, mode)\n' + source[b:]
    cleanup = '    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py")'
    source = "\n".join(line for line in source.splitlines() if not line.startswith(cleanup)) + "\n"
    settings = (driver.parent, parent, runpy.run_path(str(parent / "build_candidate.py")))
    env = {"__file__": str(path), "__name__": "transfer_driver", "SETTINGS": settings, "verify_copy": verify_copy}
    exec(compile(source, str(path), "exec"), env)
    env["run"](label, mode)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("label")
    parser.add_argument("mode", choices=("depth", "alias", "default-view", "alternate-plane"))
    parser.add_argument("--driver", type=Path, default=HERE / "driver")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if driver.name != "driver" or not driver.is_relative_to(HERE.parent.resolve(strict=True)):
        parser.error("Focused driver must remain inside the transfer leaf")
    main(args.parent.resolve(strict=True), args.label, args.mode, driver)
