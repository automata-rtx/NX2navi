"""Run the retained converted-texture driver oracle on the current exact stage 07 build."""

import argparse
import importlib.util
from pathlib import Path
import re


STAGE = Path(__file__).resolve().parents[1]
ORIGINAL = STAGE.parent / "resource-core-hybrid-05-on-06" / "focused-native" / "run.py"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--label", default="candidate")
    parser.add_argument("--run-only", action="store_true")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", args.label):
        parser.error("invalid fixture label")
    fixture = load("retained_astc_fixture", ORIGINAL)
    fixture.build = load("content_effects_candidate", STAGE / "build_candidate.py")
    fixture.STAGE = STAGE
    out = STAGE / "focused-converted" / args.label
    out.mkdir(parents=True, exist_ok=True)
    if not args.run_only:
        fixture.make_probe(STAGE, out)
    fixture.run_probe(out, control=False, fault_tests=False, external_cancel=True, no_progress=False)


if __name__ == "__main__":
    main()
