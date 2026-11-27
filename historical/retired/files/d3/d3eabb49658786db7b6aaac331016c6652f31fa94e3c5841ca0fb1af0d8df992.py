"""Check the isolated optional observer with the accepted candidate's captured compiler flags."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compose

OUT = Path(__file__).resolve().parent
STAGE = OUT.parent
PREVIOUS = STAGE.with_name("resource-core-hybrid-07")


def main():
    scratch = OUT / "syntax-final"
    runtime = scratch / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    for name in compose.OPERATIONS:
        (runtime / name).write_bytes((compose.BASE / name).read_bytes())
    files = compose.compose(runtime)
    previous = json.loads((PREVIOUS / "source-check.json").read_bytes())
    template = previous["syntax"]["vk_exec_draw.c"]
    source = Path(template[-1]).parents[1]
    overlay = scratch / "overlay.json"
    sources = {p.relative_to(STAGE / "baseline"): p for p in (STAGE / "baseline").rglob("*") if p.is_file()}
    sources.update({p.relative_to(scratch): p for p in runtime.glob("*")})
    roots = [{"type": "file", "name": (source / relative).as_posix(), "external-contents": path.as_posix()}
             for relative, path in sorted(sources.items())]
    overlay.write_text(json.dumps({"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots}))
    env = dict(os.environ, PATH=str(Path(template[0]).parent) + os.pathsep + os.environ["PATH"])
    units = sorted(name for name in compose.OPERATIONS if name.endswith(".c"))

    def syntax(name):
        command = template.copy()
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        command[-1] = str(source / "runtime" / name)
        subprocess.run(command, cwd=STAGE, env=env, check=True)
        return name

    with ThreadPoolExecutor(max_workers=len(units)) as workers:
        checked = list(workers.map(syntax, units))
    parent = json.loads((STAGE / "baseline-inputs.json").read_bytes())["exe_sha256"]
    receipt = {"parent_executable_sha256": parent, "compiled_units": checked,
               "overlay_sha256": {name: sha256((scratch / name).read_bytes()).hexdigest() for name in files}}
    (OUT / "syntax-receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"Checked {', '.join(checked)} with captured candidate flags")


if __name__ == "__main__":
    main()
