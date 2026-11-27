"""Compose and verify the exact published renderer and the independently staged runtime changes."""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


OUT = Path(__file__).resolve().parents[1]
PARENT = OUT.parent / "resource-core-hybrid-player-partial-prefix"
STOCK_SHA = "43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31"
STOCK_RUNTIME = PARENT / "inputs/runtime"
BASE = OUT / "lane/runtime"


def digest(path):
    with path.open("rb") as data:
        return file_digest(data, "sha256").hexdigest()


def write(path, data):
    path.write_text(data, encoding="utf-8", newline="\n")


def changed(folder, previous):
    result = {}
    for file in sorted(folder.glob("*")):
        assert file.is_file(), file
        name = file.name
        original = previous.get(f"runtime/{name}")
        if not original or original != digest(file):
            result[name] = file
    return result


def merge(name, current, original, other):
    with TemporaryDirectory(dir=OUT / "offline") as temporary:
        paths = []
        for i, data in enumerate((current, original, other)):
            path = Path(temporary) / f"{i}.c"
            write(path, data.decode("utf-8").replace("\r\n", "\n"))
            paths.append(path)
        merge_result = subprocess.run(["git", "merge-file", "--diff3", "-p", *paths], capture_output=True)
    if merge_result.returncode:
        (OUT / "offline" / f"conflict-{name}").write_bytes(merge_result.stdout)
        raise RuntimeError(f"Nontrivial composition conflict for {name}")
    return merge_result.stdout


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output", type=Path, required=True, help="New scratch stage under build")
    cli.add_argument("--lane", type=Path, action="append", default=[])
    cli.add_argument("--instrumentation-only", action="store_true", help="Leave production complement out")
    cli.add_argument("--production-defaults", action="store_true", help="Enable the proved native cohort path by default")
    args = cli.parse_args()
    if args.instrumentation_only and args.production_defaults:
        cli.error("A stock instrumentation build must keep ordinary rendering defaults")
    out = args.output.resolve()
    assert out.parent == PARENT.parent and not out.exists(), out
    receipt = json.loads((PARENT / "verified-build.json").read_bytes())
    manifest = json.loads((PARENT / "input-manifest.json").read_bytes())
    effective = manifest["effective_source_inputs"]
    assert digest(PARENT / "ocarina.exe") == receipt["sha256"] == STOCK_SHA
    assert digest(PARENT / "input-manifest.json") == receipt["input_manifest_sha256"]
    assert digest(PARENT / "source-overlay.zip") == receipt["archive_sha256"]
    changes = {}
    provenance = {}
    for lane in args.lane if args.instrumentation_only else [BASE, *args.lane]:
        provenance[str(lane)] = {}
        for name, source in changed(lane, effective).items():
            data = source.read_bytes()
            provenance[str(lane)][name] = digest(source)
            if name in changes and data != changes[name]:
                original = STOCK_RUNTIME / name
                assert digest(original) == effective[f"runtime/{name}"]
                data = merge(name, changes[name], original.read_bytes(), data)
            changes[name] = data
    defaults = {}
    if args.production_defaults:
        name = "texture_table_draw.inc"
        off = b'rt_knob("TEXTURE_NATIVE_COHORTS", "0")'
        on = b'rt_knob("TEXTURE_NATIVE_COHORTS", "1")'
        assert changes[name].count(off) == 1
        changes[name] = changes[name].replace(off, on)
        defaults = {"NX2NAVI_TEXTURE_NATIVE_COHORTS": "1"}
    target = out / "lane/runtime"
    target.mkdir(parents=True)
    for name, data in changes.items():
        (target / name).write_bytes(data)
    write(out / "lane.json", json.dumps({"layout_changes": False,
                                        "files": [f"runtime/{name}" for name in sorted(changes)]}, indent=2))
    write(out / "source-provenance.json", json.dumps({"parent": STOCK_SHA, "inputs": provenance, "defaults": defaults,
            "merged": {file.name: digest(file) for file in sorted(target.iterdir())}}, indent=2))

    recipe = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    start = recipe.index("BASELINE = OUT / 'baseline-67b09af3'")
    recipe = recipe[:start] + f"""STOCK_PARENT = OUT.parent / '{PARENT.name}'
STOCK_SHA = {STOCK_SHA!r}
STOCK_INPUT = {receipt['input_manifest_sha256']!r}
STOCK_ARCHIVE = {receipt['archive_sha256']!r}
BASELINE = OUT / 'baseline-43768105'\n""" + recipe[recipe.index("HYBRID_SHA = ", start):]
    recipe = recipe.replace('    control = previous["baseline_link_control"]',
                            '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, STOCK_PARENT, STOCK_SHA,\n'
                            '        STOCK_INPUT, STOCK_ARCHIVE, TAIL_SHA)\n    control = previous["baseline_link_control"]')
    # vk_texture.c owns the changed use table and vk_memory.c owns the native hold and plane records.
    units = "set()" if args.instrumentation_only else "{'vk_texture.c','vk_memory.c'}"
    recipe = recipe.replace("NATIVE_UNITS = {'perf.c','vk_exec_draw.c','resource_core_registry.c'}",
                            f"NATIVE_UNITS = {units}")
    recipe = recipe.replace('OPTIONAL_UNITS = {', "OPTIONAL_UNITS = {'vk_exec_draw.c','resource_core_registry.c','fresh_deps.c','nvn_api_cmd.c',")
    recipe = recipe.replace('NATIVE_PRIVATE = {', 'NATIVE_PRIVATE = {\n'
                            '    "runtime/vk_native_custody.h", "runtime/vk_native_custody_memory.inc",')
    recipe = recipe.replace('ZipFile(TAIL_PARENT /', 'ZipFile(STOCK_PARENT /')
    recipe = recipe.replace('check_runnable(TAIL_PARENT, TAIL_SHA)', 'check_runnable(STOCK_PARENT, STOCK_SHA)')
    for label in ('"exe_sha256"', '"parent_exe_sha256"', '"parent"'):
        recipe = recipe.replace(label + ': TAIL_SHA', label + ': STOCK_SHA')
    recipe = recipe.replace('TAIL_SHA[:8]} with', 'STOCK_SHA[:8]} with')
    recipe = recipe.replace('"parent_input_manifest_sha256": TAIL_INPUT', '"parent_input_manifest_sha256": STOCK_INPUT')
    write(out / "build_candidate.py", recipe)
    print(f"Prepared {len(changes)} files against {STOCK_SHA[:8]}: {out}")


if __name__ == "__main__":
    main()
