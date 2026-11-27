"""Restore one catalog of retired source into a new local directory."""
import argparse
import hashlib
from pathlib import Path


def restore(catalog, destination):
    root = Path(__file__).resolve().parent
    catalog = catalog.resolve(strict=True)
    if catalog.parent != root / "maps" or catalog.suffix != ".tsv":
        raise ValueError("Choose one TSV from the maps directory.")
    destination = destination.resolve()
    destination.mkdir(parents=True, exist_ok=False)
    for line in catalog.read_text(encoding="utf-8").splitlines():
        name, source = line.split("\t")
        blob = (root / source).resolve(strict=True)
        target = (destination / name).resolve()
        if not blob.is_relative_to(root / "files") or not target.is_relative_to(destination):
            raise ValueError("Invalid catalog path")
        data = blob.read_bytes()
        if hashlib.sha256(data).hexdigest() != blob.stem:
            raise ValueError(f"Source checksum mismatch for {name}")
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as output:
            output.write(data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("catalog", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    restore(args.catalog, args.destination)
