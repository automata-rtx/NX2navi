"""Pin the exact scope and compatible LOAD controls before the protected pair."""
from hashlib import file_digest
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
DRIVER = HERE.parent / "resource-core-hybrid-native-physical-guards-on-transfer/focused-native/driver-9278-placed"
TEST_COMMON = {"runtime/vk_exec.c", "runtime/vk_exec_draw.c", "runtime/vk_exec_xfer.c",
               "runtime/vk_texture_uses.h"}
TEST_NEW = {"runtime/vk_exec_probe.c", "runtime/focused_gpa_probe.inc", "runtime/focused_gpa_placed.inc",
            "runtime/focused_placed_geometry.inc", "runtime/focused_placed_attachment.inc",
            "runtime/focused_placed_spv.h", "runtime/focused_transfer_probe.inc",
            "runtime/gpa_writer_spv.h", "runtime/gpa_long_writer_spv.h"}


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def rows(lines, marker):
    return [dict(word.split("=", 1) for word in line.split(marker, 1)[1].split() if "=" in word)
            for line in lines if marker in line]


def main():
    normal = read(HERE / "verified-build.json")
    proof = read(DRIVER / "verified-build.json")
    assert normal["sha256"] == sha(HERE / "ocarina.exe") == proof["pinned_candidate_sha256"]
    assert normal["archive_sha256"] == sha(HERE / "source-overlay.zip") == proof["pinned_candidate_source_sha256"]
    assert proof["sha256"] == sha(DRIVER / "ocarina.exe")
    assert proof["source_archive_sha256"] == sha(DRIVER / "probe-sources.zip")
    with ZipFile(HERE / "source-overlay.zip") as normal_source, ZipFile(DRIVER / "probe-sources.zip") as fixture_source:
        original = {name for name in normal_source.namelist() if name.startswith("runtime/")}
        tested = {name for name in fixture_source.namelist() if name.startswith("runtime/")}
        assert original <= tested and tested - original <= TEST_NEW
        changes = {name for name in original if normal_source.read(name) != fixture_source.read(name)}
        assert changes <= TEST_COMMON | TEST_NEW and TEST_COMMON <= changes
    cases = {}
    modes = ("bound", "gpa-disjoint", "gpa-overlap", "gpa-canceled", "opaque")
    for mode in modes:
        run = DRIVER / f"run-final-{mode}/run.json"
        record = read(run)
        assert record["verified_candidate"] == normal["sha256"] and record["verified_driver"] == proof["sha256"]
        assert record["passed"] and not record["exit_code"] and record["log_sha256"] == sha(run.parent / "probe.log")
        cases[mode] = {"receipt": str(run), "sha256": sha(run)}
    bound = read(DRIVER / "run-final-bound/run.json")
    scopes = rows(bound["lines"], "resource-core opaque-origin explicit-buffer ")
    loaded, = [row for row in rows(bound["lines"], "resource-core native-attachment load-issued ")
               if row["prior_completed"] == "1"]
    prior = [row for row in scopes if row["scene"] == loaded["prior_scene"] and row["part"] == loaded["prior_part"]]
    assert len(prior) == 2 and len({row["offset"] for row in prior}) == 2
    assert all(row["attached"] == row["external"] == "1" and row["opcode"] == "34" and int(row["memory"],16)
               and int(row["ordinal"]) > int(loaded["prior_ordinal"]) for row in prior)
    receipt = {"candidate": normal["sha256"], "parent": normal["parent_exe_sha256"],
               "driver": proof["sha256"], "normal_source": normal["archive_sha256"],
               "driver_source": proof["source_archive_sha256"], "changed_for_fixture": sorted(changes | (tested - original)),
               "modes": cases, "restored_completed_native_load": loaded, "prior_explicit_native_outputs": prior}
    (HERE / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(normal["sha256"])


if __name__ == "__main__":
    main()
