"""Verify actual buffer/image copies under the shared GPU lease."""
from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PROJECT = HERE.parents[4]
DRIVER = HERE / "inputs-50ad4c9a2520-final"
MODE = {"volume": (38, 32, 32, 32, 4), "hd-r8": (9, 1920, 1080, 1, 1), "srgb": (43,32,32,1,4)}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def rows(lines, marker):
    return [dict(item.split("=", 1) for item in line.split(marker, 1)[1].split() if "=" in item)
        for line in lines if marker in line]


def verify(log, mode, native_readback=False):
    lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    fmt, width, height, depth, channels = MODE[mode]
    full, = rows(lines, "focused-buffer-image complete ")
    assert int(full["fresh"]) > int(full["old"]) > int(full["canceled"]) > int(full["seed"])
    assert full["captures"] == "2"
    checks = rows(lines, "focused-buffer-image ")
    expected = [r for r in checks if "pixels" in r]
    assert [(int(item["pixels"]), int(item["guards"]), item["partial"]) for item in expected[:2]] == [
        (width*height*depth*channels, 128+24*height*depth, flag) for flag in ("0", "1")]
    emitted = rows(lines, "resource-core buffer-image emitted ")
    b2t = [item for item in emitted if item["copy"] == "b2t" and item["result"] == "immutable-rows"]
    seed, = [item for item in b2t if item["scene"] == full["seed"]]
    assert (int(seed["format"]), int(seed["width"]), int(seed["height"]), int(seed["depth"])) == (fmt,width,height,depth)
    assert seed["selected_buffer"] != seed["actual_buffer"] and int(seed["part"]) > 0
    assert int(seed["copied_bytes"]) == width*height*depth*channels and int(seed["original_envelope"]) > int(seed["copied_bytes"])
    new, = [item for item in b2t if item["scene"] == full["fresh"]]
    assert new["image"] == seed["image"] and new["x"] == "5" and new["y"] == "7"
    canceled = [item for item in emitted if item["scene"] == full["canceled"]]
    assert {item["copy"] for item in canceled} == {"t2b", "b2t"}
    material = rows(lines, "focused-buffer-image material_read ")
    projected = [item for item in emitted if item["copy"] == "t2b" and item["result"] == "public-readback"]
    if mode == "srgb":
        witness, = [item for item in projected if item["scene"] == material[0]["scene"]]
        projection_rows=9 if "canceled" in material[0] else height
        assert int(witness["part"]) > 0 and witness["projected_runs"] == witness["runs"] == str(projection_rows)
        assert len(expected) == 3 and int(expected[2]["pixels"]) == int(witness["copied_bytes"])
        assert int(expected[2]["pixels"]) + int(expected[2]["guards"]) == 128+(width*channels+24)*height*depth
        if "canceled" in material[0]:
            canceled_witness, = [item for item in projected if item["scene"] == material[0]["canceled"]]
            assert int(canceled_witness["part"]) > 0 and canceled_witness["projected_runs"] == str(projection_rows)
    else:
        assert len(expected) == 2
    terminal = rows(lines, "resource-core buffer-image projection ")
    if native_readback:
        native = [item for item in projected if item.get("origin") == "selected-native"]
        assert {item["scene"] for item in native} >= {full["canceled"], full["old"], full["fresh"]}, native
        assert all(item["image"] == seed["image"] and item["source_owner"] != "0" and
                   item["source_reason"] == "ready" and item["projected_runs"] == item["runs"] for item in native)
        assert len({item["source_owner"] for item in native}) == 1
        assert any(item["scene"] == full["canceled"] and item["disposition"] == "canceled" for item in terminal)
        if mode == "srgb":
            for name in ("old", "fresh"):
                completed = [item for item in terminal if item["scene"] == full[name] and item["disposition"] == "completed"]
                assert len(completed) == height and all(int(item["range"]) == width*channels for item in completed)
    return {"fixture": full, "pixels": expected, "first_snapshot": seed, "partial_snapshot": new,
            "canceled": canceled, "image_copy_receipts": emitted, "public_readback": projected,
            "readback_terminal": terminal}


def run(mode, label, driver=DRIVER, native_readback=False):
    pin = json.loads((driver / "verified-build.json").read_bytes())
    exe, bundle = driver / "ocarina.exe", driver / "probe-sources.zip"
    assert digest(exe) == pin["sha256"] and digest(bundle) == pin["archive_sha256"]
    seed = json.loads((BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json").read_bytes())
    pattern = r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll"
    for name, expected in seed["file_sha256"].items():
        if not re.fullmatch(pattern, name, re.I): continue
        original = Path(seed["stage"]) / name
        local = driver / name
        assert digest(original) == expected
        if not local.is_file(): shutil.copy2(original, local)
        assert digest(local) == expected
    output = driver / f"run-{label}-{mode}"
    (output / "profile").mkdir(parents=True)
    settings = {"PROBE_BUFFER_IMAGE": "1", "PROBE_COPY_VOLUME": str(int(mode=="volume")),
        "PROBE_COPY_R8": str(int(mode=="hd-r8")), "PROBE_COPY_FULL_HD": str(int(mode=="hd-r8")),
        "BUFFER_IMAGE_TRACE": "1", "MEMORY": "import", "FIX_ZERO": "1", "PIPE_SYNC": "1", "PIPE_PREBUILD": "0",
        "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0",
        "VK_VALIDATION":"1", "VK_RECORDER":"0", "DLAA":"0", "FSR4":"0", "FRAMEGEN":"off",
        "INPUT":"none", "SHADER_CACHE": str(output / "shader-cache")}
    env = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(output)
    log = output / "probe.log"
    try:
        with log.open("w", encoding="utf-8") as stream:
            proc = subprocess.run([str(exe), "--profile", str(output / "profile"), "--probe-vkexec"],
                cwd=output, stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=60)
    finally:
        run_game.release_gpu_lock(lease)
    assert digest(exe) == pin["sha256"] and digest(bundle) == pin["archive_sha256"]
    record = {"driver": pin["sha256"], "parent": pin["candidate"], "source": pin["production_composition"],
              "mode": mode,"exit_code":proc.returncode,"log_sha256":digest(log)}
    try:
        assert proc.returncode == 0, f"Driver exited {proc.returncode}"
        record.update(verify(log,mode,native_readback), passed=True)
    except (AssertionError, ValueError, IndexError, KeyError) as exc:
        record.update(passed=False, error=str(exc))
    (output / "run.json").write_text(json.dumps(record,indent=2)+"\n", encoding="utf-8")
    assert record["passed"], f"Transfer witness failed: {log}"
    print(f"Verified {mode} transfer on {pin['sha256'][:8]}")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=MODE)
    parser.add_argument("label")
    parser.add_argument("--driver", type=Path, default=DRIVER)
    parser.add_argument("--native-readback", action="store_true")
    args = parser.parse_args()
    run(args.mode,args.label,args.driver.resolve(strict=True),args.native_readback)
