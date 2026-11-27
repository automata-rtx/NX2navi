"""Freeze Stage 10 production and its reviewed cause-observer overlay."""
import argparse
from hashlib import sha256
import json
from pathlib import Path

STAGE = Path(__file__).resolve().parent


def read_runtime(folder):
    return {path.relative_to(folder).as_posix(): path.read_bytes()
            for path in sorted((folder / "runtime").iterdir()) if path.is_file()}


def digest_set(content):
    return {name: sha256(data).hexdigest() for name, data in content.items()}


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_bytes() != data:
        raise ValueError(f"Different bytes at the frozen path {path}")
    if not path.is_file():
        path.write_bytes(data)


def encode(value):
    return (json.dumps(value, indent=2, sort_keys=True) + "\n").encode("utf-8")


def freeze(observer, witness):
    observer = observer.resolve(strict=True)
    if not observer.is_relative_to(STAGE) or observer == STAGE / "lane":
        raise ValueError("Observer assembly must be a separate directory in the stage")
    manifest = json.loads((STAGE / "lane.json").read_bytes())
    production = read_runtime(STAGE / "lane")
    if set(manifest["files"]) != set(production):
        raise ValueError("Declared production inputs differ from their directory")
    evidence = witness.read_bytes()
    metadata = json.loads(evidence)
    proposal = read_runtime(observer)
    if not proposal:
        raise ValueError("No reviewed observer files")
    production_pins, observer_pins = digest_set(production), digest_set(proposal)
    inputs = {f"runtime/{name}": expected for name, expected in metadata["input_sha256"].items()}
    reviewed = {f"runtime/{name}": expected for name, expected in metadata["output_sha256"].items()}
    actual = {name: production_pins[name] if name in production_pins else
              sha256((STAGE / "baseline" / name).read_bytes()).hexdigest() for name in inputs}
    if actual != inputs or observer_pins != reviewed or set(metadata["files"]) != set(proposal):
        raise ValueError("Observer source or its production base has changed after review")

    merged = {**production, **proposal}
    frozen = {"production_sha256": production_pins, "observer_sha256": observer_pins,
              "observer_receipt_sha256": sha256(evidence).hexdigest(), "effective_lane_sha256": digest_set(merged)}
    pin = sha256(encode(frozen)).hexdigest()
    out = STAGE / "integrated-inputs" / pin[:16]
    for name, data in merged.items():
        write(out / "lane" / name, data)
    for subdir, files in (("production", production), ("observer", proposal)):
        for name, data in files.items():
            write(out / subdir / name, data)
    write(out / "observer-receipt.json", evidence)
    write(out / "lane.json", encode({**manifest, "files": sorted(merged)}))
    write(out / "composition.json", encode({**frozen, "input_pin": pin}))
    print(out)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("observer", type=Path)
    p.add_argument("observer_witness", type=Path)
    a = p.parse_args()
    freeze(a.observer, a.observer_witness)
