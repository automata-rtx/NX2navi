"""Join the resident-source fix with the optional exact volume issue witness."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    resident = run_path(str(here / "resident_on_fdd.py"))
    observer = here.parent / "resource-core-hybrid-volume-witness"
    volume = run_path(str(observer / "compose.py"))
    transforms = {
        "vk_texture_content.h": resident["material"],
        "vk_cpu_sample_source.inc": resident["sample"],
        "vk_exec_draw.c": volume["compose"],
    }
    runtime = args.output / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for name, transform in transforms.items():
        parent = (args.parent_runtime / name).read_bytes()
        candidate = transform(parent.decode("utf-8")).encode("utf-8")
        (runtime / name).write_bytes(candidate)
        manifest[f"runtime/{name}"] = {"parent": sha256(parent).hexdigest(), "candidate": sha256(candidate).hexdigest()}
    name = "volume_observer.inc"
    data = (observer / name).read_bytes()
    (runtime / name).write_bytes(data)
    manifest[f"runtime/{name}"] = {"candidate": sha256(data).hexdigest()}
    (args.output / "composition-manifest.json").write_text(json.dumps({
        "files": manifest, "rebuild_units": ["vk_texture.c", "vk_exec_draw.c"],
    }, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
