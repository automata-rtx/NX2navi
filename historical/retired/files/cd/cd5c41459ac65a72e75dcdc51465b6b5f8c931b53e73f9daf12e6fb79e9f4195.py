"""Run the isolated hardware control for the authored inline uniform mirror update."""
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
RUNNER = HERE.parents[1] / "resource-core-hybrid-buffer-consumer/focused-native/run.py"


def verify(lines, mode):
    del mode
    rows = SHARED["rows"]
    require = SHARED["require"]
    finished, = rows(lines, "focused-inline-uniform: completed ")
    require(finished["update_offset"] == "32" and finished["update_bytes"] == "64" and
            finished["guarded_bytes"] == "5248", "actual frozen author packet and both guarded pixel reports")
    reported = [row for row in rows(lines, "resource-core inline-uniform issued ") if row["scene"] == finished["scene"]]
    selected = {tuple(sorted(row.items())) for row in reported}
    require(len(selected) == 1, "correct pixels alone do not establish a unique actual inline mirror supplier")
    issued = dict(next(iter(selected)))
    require(issued["provider"] == "ordered-mirror" and issued["updated_offset"] == "32" and issued["updated_bytes"] == "64" and
            0 < int(issued["writer_ordinal"]) < int(issued["ordinal"]) and
            all(int(issued[key]) > 0 for key in ("part", "allocation", "incarnation", "bytes")),
            "actual draw did not use the exact retained caller bytes, mirror occurrence and original cut")
    return {"fixture": finished, "issued": issued, "identical_issued_rows": len(reported)}


def setup():
    global SHARED
    source = RUNNER.read_text(encoding="utf-8")
    known = ['HERE = Path(__file__).resolve().parent', '"PROBE_FINITE_BUFFER": mode',
             '("regular-device", "regular-buffer retire", "finite-buffer:", "held-rgba8", "vk: validation", "FATAL:")']
    actual = ['HERE = TARGET', '"PROBE_FOCUSED_INLINE_UNIFORM": "1", "UBO_SNAPSHOT": "1"',
              '("inline-uniform", "regular-buffer retire", "vk: validation", "FATAL:")']
    for old, new in zip(known, actual, strict=True):
        assert source.count(old) == 1
        source = source.replace(old, new, 1)
    SHARED = {"__name__": "native_inline_uniform_runner", "__file__": str(RUNNER), "TARGET": HERE}
    exec(compile(source, str(RUNNER), "exec"), SHARED)
    SHARED["verify"] = verify


def main():
    setup()
    SHARED["run"](HERE / "driver", "inline", "initial")


if __name__ == "__main__":
    main()
