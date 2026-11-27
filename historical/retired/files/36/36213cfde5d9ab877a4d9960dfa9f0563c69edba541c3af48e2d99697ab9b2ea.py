"""Run the existing save-free graphics witness in an isolated profile."""
from argparse import ArgumentParser
from hashlib import file_digest
from json import dumps, loads
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
DRIVER = HERE / "focused-native-v2"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return loads(path.read_bytes())


def rows(lines, marker):
    return [dict(word.split("=", 1) for word in line.split(marker, 1)[1].split() if "=" in word)
            for line in lines if marker in line]


def verify(log, carrier):
    lines = log.read_text(encoding="utf8", errors="replace").splitlines()
    summary, = rows(lines, "resolved-fixture: passed ")
    assert (summary["pixels"], summary["guards"], summary["original_selector_changes"]) == ("1536", "1728", "1")
    assert int(summary["equal_sets"]) > 0
    positive = [rows(lines, "focused-regular: " + phase + " ")[0] for phase in
                ("same-set-native-u16-u32", "original-pointer-cut-u16-u32")]
    canceled, = rows(lines, "focused-regular: known-unhanded-native-input ")
    assert canceled["last-part"] == "0" and all(row["last-part"] == "1" for row in positive)
    issued = rows(lines, "resolved-buffer: issued ")
    assert any(row["reused"] == "1" and row["role"] == "readonly-storage" and
               row["scene"] == positive[0]["scene"] and int(row["part"]) > 0 for row in issued)
    for phase in positive:
        exact = [row for row in issued if row["scene"] == phase["scene"] and row["carrier"] == carrier]
        indices = [row for row in exact if row["role"] == "index"]
        assert {(row["index_bytes"], row["range"]) for row in indices} == {("2", "12"), ("4", "24")}, indices
        assert any(row["role"] == "uniform" and row["range"] == "960" for row in exact), exact
        assert all(int(row["allocation"]) > 0 and int(row["part"]) > 0 for row in exact)
    pointer_change, = rows(lines, "resolved-fixture: selector mutation ")
    selected = [row for row in issued if row["role"] == "readonly-storage" and row["scene"] == positive[1]["scene"]]
    assert len(selected) == 2 and {int(row["address"], 16) for row in selected} == {
        int(pointer_change["before"], 16), int(pointer_change["after"], 16)}, selected
    assert all(row["selector"] in {"verified-host", "legacy-host"} and row["selector_offset"] == "8" and
               int(row["selector_address"], 16) + 8 == int(pointer_change["address"], 16) for row in selected)
    retire = rows(lines, "resource-core regular-buffer retire ")
    assert any(row["scene"] == canceled["scene"] and row["disposition"] == "canceled" for row in retire), retire
    return {"summary": summary, "positive": positive, "unhanded": canceled, "selected": selected, "issued": issued}


def run(mode):
    pin = read(DRIVER / "verified-build.json")
    exe, source = DRIVER / "ocarina.exe", DRIVER / "probe-sources.zip"
    assert digest(exe) == pin["sha256"] and digest(source) == pin["archive_sha256"]
    seed = read(HERE.parent / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    dll_regex = r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll"
    for name, expected in seed["file_sha256"].items():
        if not re.fullmatch(dll_regex, name, re.I):
            continue
        live = Path(seed["stage"]) / name
        assert digest(live) == expected
        local = DRIVER / name
        if not local.exists():
            shutil.copy2(live, local)
        assert digest(local) == expected
    output = DRIVER / f"run-{mode}"
    (output / "profile").mkdir(parents=True)
    settings = {"PROBE_RESOLVED_BUFFER": "1", "MEMORY": mode, "FIX_ZERO": "1", "FIX_C0": "1",
        "UBO_SNAPSHOT": "0", "RESOURCE_PREP": "0", "BIND_SKIP": "1", "REGULAR_BUFFER_TRACE": "1",
        "RESOLVED_BUFFER_TRACE": "1", "PIPE_SYNC": "1", "PIPE_PREBUILD": "0", "REPLAY_ASYNC": "0",
        "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0",
        "VK_VALIDATION": "1", "VK_RECORDER": "0", "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off",
        "FULLSCREEN": "0", "INPUT": "none", "SHADER_CACHE": str(output / "shader-cache")}
    env = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(output)
    log = output / "probe.log"
    try:
        with log.open("w", encoding="utf8") as stream:
            proc = subprocess.run([str(exe), "--profile", str(output / "profile"), "--probe-vkexec"],
                cwd=output, stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=55)
    finally:
        run_game.release_gpu_lock(lease)
    assert proc.returncode == 0, f"Native witness exited {proc.returncode}. See {log}"
    assert digest(exe) == pin["sha256"] and digest(source) == pin["archive_sha256"]
    receipt = {"exe": pin["sha256"], "mode": mode, **verify(log, mode)}
    (output / "run.json").write_text(dumps(receipt, indent=2) + "\n", encoding="utf8")
    print(dumps(receipt["summary"]))


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("import", "mirror"))
    run(parser.parse_args().mode)

