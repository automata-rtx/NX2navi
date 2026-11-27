"""Verify the placed-image source overlay and run the focused registry checks without a game link."""
from argparse import ArgumentParser
from concurrent.futures import ThreadPoolExecutor
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path
import runpy
import subprocess
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PINS = runpy.run_path(str(HERE / "rebase_placement.py"))
UNITS = ("resource_core_registry.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_texture.c")


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def main(parent, source):
    root = HERE.parent / ("resource-core-hybrid-" + parent)
    identity, original = PINS["pin"](root, PINS["PARENTS"][parent])
    combined = source / "composition-manifest.json"
    cfg = read(combined)
    assert cfg["parent_exe_sha256"] == identity["sha256"] and source.is_relative_to(HERE)
    output = HERE / ("checked-" + sha(combined)[:12])
    output.mkdir(exist_ok=True)
    with ZipFile(root / "source-overlay.zip") as archive:
        payloads = {name: archive.read(name) for name in original["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payloads.items()} == original["source_overlay"]
    for name, spec in cfg["files"].items():
        raw = (source / name).read_bytes()
        assert sha256(raw).hexdigest() == spec["sha256"]
        assert spec["parent_input_sha256"] == original["effective_source_inputs"][name]
        payloads[name] = raw
    recipe = runpy.run_path(str(root / "build_candidate.py"))
    inputs = recipe["SOURCE"]
    maps = []
    for name, raw in sorted(payloads.items()):
        written = output / "inputs" / name
        path = inputs / name
        written.parent.mkdir(exist_ok=True, parents=True)
        written.write_bytes(raw)
        maps.append({"type": "file", "name": path.as_posix(), "external-contents": written.as_posix()})
    overlay = output / "overlay.json"
    overlay.write_text(json.dumps({"version": 0, "use-external-names": False, "case-sensitive": False, "roots": maps}), encoding="utf-8")
    templates = original["compile"]
    tasks = {}
    for name in UNITS:
        flags = templates.get(name, templates["vk_texture.c"]).copy()
        flags[flags.index("-ivfsoverlay")+1] = str(overlay)
        at = flags.index("-o")
        flags[at:at+2] = ["-fsyntax-only"]
        if flags[1] == "-MD":
            assert flags[2] == "-MF" and flags[4] == "-MT"
            del flags[1:6]
        flags.remove("-c")
        flags[-1] = str(inputs / "runtime" / name)
        tasks[name] = flags
    clang = Path(next(iter(tasks.values()))[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
    if str(clang) in original["toolchain"]:
        assert sha(clang) == original["toolchain"][str(clang)]

    def syntax(item):
        name, command = item
        with (output / (Path(name).stem + "-syntax.log")).open("w", encoding="utf-8") as log:
            result = subprocess.run(command, env=env, cwd=output, stdout=log, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(f"Captured syntax check failed for {name}: {log.name}")

    with ThreadPoolExecutor(max_workers=2) as workers:
        list(workers.map(syntax, tasks.items()))
    host_source = HERE / "focused-host/physical_range.c"
    host = output / "physical_range.exe"
    subprocess.run([str(clang), "-std=gnu11", "-O1", "-fsanitize=undefined", "-fsanitize-trap=all",
                    "-I" + str(output / "inputs/runtime"), "-I" + str(inputs / "runtime"),
                    str(host_source), "-o", str(host)], check=True, env=env, cwd=output)
    completed = subprocess.run([str(host)], capture_output=True, text=True, env=env, cwd=output)
    (output / "physical_range.log").write_text(completed.stdout + completed.stderr, encoding="utf-8")
    if completed.returncode:
        raise ValueError(f"Physical registry fixture failed: {completed.stderr.strip()}")
    proof = {"parent": identity["sha256"], "source_composition_sha256": sha(combined), "overlay_sha256": sha(overlay),
             "compile_units": sorted(tasks), "host_source_sha256": sha(host_source), "host_sha256": sha(host),
             "host_result": completed.stdout.strip()}
    (output / "source-check.json").write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    print(completed.stdout.strip())
    print(output / "source-check.json")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", choices=sorted(PINS["PARENTS"]))
    parser.add_argument("source", type=Path)
    args = parser.parse_args()
    main(args.parent, args.source.resolve(strict=True))
