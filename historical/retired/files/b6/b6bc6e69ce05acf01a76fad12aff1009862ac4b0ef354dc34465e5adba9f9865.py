"""Verify real cache import, helper creation and teardown without writing the cache inputs."""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import re
from runpy import run_path
import subprocess
from types import SimpleNamespace


HERE = Path(__file__).resolve().parent


def fingerprint(path):
    with path.open("rb") as stream:
        return {"bytes": path.stat().st_size, "sha256": file_digest(stream, "sha256").hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=Path)
    parser.add_argument("original_cache", type=Path)
    args = parser.parse_args()
    native = args.native.resolve(strict=True)
    cache = args.original_cache.resolve(strict=True)
    play = cache.with_name(cache.stem + "-play" + cache.suffix)
    original = {str(path): fingerprint(path) for path in (cache, play)}
    source = HERE.parents[1] / "resource-core-hybrid-05-on-06/focused-native/run.py"
    functions = run_path(str(source), run_name="residual_native_cache")
    overrides = {
        "NX2NAVI_PIPELINE_CACHE": str(native / "pipeline-cache.bin"),
        "NX2NAVI_PROBE_CACHE_READ_ONLY": "1",
        "NX2NAVI_PROBE_CACHE_READ_BASE": str(cache),
        "NX2NAVI_PROBE_CACHE_READ_PLAY": str(play),
        "NX2NAVI_RESIDUAL_BUDGET_OBS": "1",
        "NX2NAVI_TEX_DISUSE": "1",
        "NX2NAVI_PIPE_BINARIES": "0",
    }

    def run_with_cache(*call, **named):
        named["env"].update(overrides)
        named["timeout"] = 120
        return subprocess.run(*call, **named)

    run_probe = functions["run_probe"]
    run_probe.__globals__["subprocess"] = SimpleNamespace(run=run_with_cache, STDOUT=subprocess.STDOUT)
    try:
        run_probe(native, False, False, False, False)
    finally:
        assert original == {str(path): fingerprint(path) for path in (cache, play)}

    lines = (native / "probe.log").read_text(encoding="utf-8").splitlines()
    stages = [line for line in lines if "cache admission create " in line or "cache admission merge " in line]
    imports = {int(match[1]) for line in stages
               if (match := re.search(r"cache admission create file_bytes=(\d+) .*result=0$", line))}
    assert imports == {item["bytes"] for item in original.values()}
    assert any("cache admission merge " in line and line.endswith("result=0") for line in stages)
    destroys = [line for line in lines if "cache admission destroyed " in line]
    assert len(destroys) >= 2
    astc = [line for line in lines if "ASTC helper admission " in line and line.endswith("result=0")]
    assert {re.search(r"role=(\w+)", line)[1] for line in astc} == {"decoder", "bc3", "bc1"}
    marks = [line for line in lines if "resource-core pool-marks " in line]
    assert any("pool-marks materialized buffers=5" in line for line in marks)
    assert any("pool-marks destroyed" in line for line in marks)
    receipt = native / "run.json"
    proof = json.loads(receipt.read_bytes())
    proof["cache_fixture_settings"] = overrides
    proof["unchanged_cache_inputs"] = original
    proof["cache_driver_lifetimes"] = stages + destroys
    proof["local_astc_admission"] = astc
    proof["pool_marks_lifetimes"] = marks
    receipt.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    print(*stages, *astc, *marks, *destroys, sep="\n")


if __name__ == "__main__":
    main()
