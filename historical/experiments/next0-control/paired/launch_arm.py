"""Launch one capture from its verified diagnostic build receipt."""
import argparse
import json
import os
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import run_checkpoint as checkpoint


def launch(arm):
    build = HERE / ("build-" + arm)
    receipt = json.loads((build / "build-receipt.json").read_text())
    source = Path(receipt["exe"]).resolve(strict=True)
    key = "next0-diagnostic" if arm == "next0" else "wip27"
    stage = checkpoint.STAGE if arm == "next0" else checkpoint.runner.NX
    digest = receipt["sha256"]
    if source.parent != build or checkpoint.runner.sha(source) != digest:
        raise ValueError("The instrumented executable differs from the build receipt")
    staged = stage / f"paired-{arm}-{digest[:12]}.exe"
    # Keep the private DLL and cache lookup identical to each archived executable.
    os.link(source, staged)
    try:
        checkpoint.run("kokiri", key, "paired-guest-01", sensor=True, minimal=True,
                       paired_exe=staged, paired_sha=digest)
    finally:
        if os.path.samefile(staged, source):
            staged.unlink()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arm", choices=("next0","wip27"))
    launch(parser.parse_args().arm)
