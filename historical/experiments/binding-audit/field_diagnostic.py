"""Prepare the diagnostic or explicitly run a single protected Field route."""
import argparse
import gzip
import json
import os
from pathlib import Path
import sys
from threading import Thread

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from match_run import NX, RUNS, run, sha, validate_inputs, verify_runtime
from match_stutter import inspect_stutter
from score_probe import summarize
from visual_check import watch


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("prepare","run-one","score"))
    action = parser.parse_args().action
    exe = HERE / "ocarina-binding-audit.exe"
    build = json.loads((HERE/"build.json").read_bytes())
    if sha(exe) != build["sha256"]: raise ValueError("Diagnostic executable differs")
    label = "diagnostic-replay-prebuild-binding-" + build["sha256"][:10] + "-01"
    folder = RUNS / label / "nx-field"
    if action != "score":
        staged = NX / exe.name
        if not staged.exists(): os.link(exe,staged)
        verify_runtime("nx",binding_audit=True)
        validate_inputs("field")
        if action == "prepare":
            print("Executable, common settings and Field save verified; no launch.")
            return
        Thread(target=watch,daemon=True).start()
        run("field","nx",label,field_prebuild=True,binding_audit=True)
    summary = summarize(folder)
    m = json.loads((folder/"run.json").read_bytes())["metrics"]
    with gzip.open(folder/"game.log.gz","rt",errors="replace") as f:
        summary["stutter"] = inspect_stutter("field","nx",folder,f.read(),m)["state"]
    (folder/"cost-summary.json").write_text(json.dumps(summary,indent=2))
    print(folder/"cost-summary.json")


if __name__ == "__main__":
    main()
