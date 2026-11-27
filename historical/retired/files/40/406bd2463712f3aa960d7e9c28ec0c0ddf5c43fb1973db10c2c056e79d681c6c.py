"""Freeze Stage 09's reviewed production inputs and exact optional observer overlay."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

STAGE = Path(__file__).resolve().parent
PROPOSAL = STAGE.parent / "resource-core-hybrid-08/pool-image-observer"
OBSERVER = {
    "vk_exec_draw.c", "vk_memory.c", "vk_sampler_pool_observer_pipeline.inc",
    "vk_pool_image_domain_memory.inc", "vk_pool_image_domain_observer.h", "vk_pool_image_domain_observer.inc",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def write(path, payload):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_bytes() != payload:
        raise ValueError(f"Already staged different bytes at {path}")
    if not path.is_file():
        path.write_bytes(payload)


def pack_json(data):
    return (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")


def prepare():
    lane = (STAGE / "lane.json").read_bytes()
    files = json.loads(lane)["files"]
    if sorted(files) != sorted(p.relative_to(STAGE / "lane").as_posix() for p in (STAGE / "lane/runtime").iterdir()):
        raise ValueError("Stage 09 production inventory and lane declaration differ")
    production = {name: (STAGE / "lane" / name).read_bytes() for name in files}
    hashes = {name: digest(data) for name, data in production.items()}
    proposal_files = {
        name: (PROPOSAL / name).read_bytes() for name in
        ("compose.py", "vk_pool_image_domain_memory.inc", "vk_pool_image_domain_observer.h",
         "vk_pool_image_domain_observer.inc", "module-layout-witness.json")
    }
    spec = {"production": hashes, "manifest": digest(lane),
            "observer": {name: digest(data) for name, data in proposal_files.items()}}
    pin = digest(pack_json(spec))
    out = STAGE / "integrated-inputs" / pin[:16]
    baseline = STAGE / "baseline/runtime"
    frozen_source = out / "production"
    for name, data in production.items():
        write(frozen_source / name, data)
    write(frozen_source / "lane.json", lane)
    observer_sources = out / "proposal"
    for name, data in proposal_files.items():
        write(observer_sources / name, data)
    observer_output = out / "observer/runtime"
    subprocess.run([sys.executable, "-B", str(observer_sources / "compose.py"), "--overlay",
                    str(frozen_source / "runtime"), "--baseline", str(baseline), "--output", str(observer_output)],
                   check=True)
    if {p.name for p in observer_output.iterdir()} != OBSERVER:
        raise ValueError("Unexpected optional observer composition scope")
    if (STAGE / "lane.json").read_bytes() != lane or any((STAGE / "lane" / name).read_bytes() != data
                                                        for name, data in production.items()):
        raise ValueError("Stage 09 production source changed during the composition")
    merged = {**production, **{f"runtime/{name}": (observer_output / name).read_bytes() for name in OBSERVER}}
    for name, data in merged.items():
        write(out / "lane" / name, data)
    write(out / "lane.json", pack_json({**json.loads(lane), "files": sorted(merged)}))
    write(out / "composition.json", pack_json({
        **spec, "input_pin": pin, "effective_lane_sha256": {name: digest(data) for name, data in merged.items()},
    }))
    print(out, flush=True)


if __name__ == "__main__":
    prepare()
