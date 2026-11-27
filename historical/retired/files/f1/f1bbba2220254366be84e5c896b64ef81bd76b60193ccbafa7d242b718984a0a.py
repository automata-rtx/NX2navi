"""Compose independently checked retained-heap, stage lowering, and sparse retirement sources."""
import argparse
from hashlib import file_digest
from pathlib import Path
import json
import subprocess
from tempfile import TemporaryDirectory


OUT = Path(__file__).resolve().parents[1]
BUILD = OUT.parent
BASE = BUILD / "resource-core-hybrid-player-clean-delta"
BANK = BUILD / "resource-core-hybrid-player-bank-repair-fixed"
PRECISION = BUILD / "resource-core-hybrid-player-precision-graph"
SHADER = BUILD / "resource-core-hybrid-pool-indirect-shader"
MEMORY = BUILD / "resource-core-hybrid-memory-metadata-receipts/lane/runtime"
EPOCH = BUILD / "resource-core-hybrid-precise-epoch/lane/runtime"
SPARE = BUILD / "resource-core-hybrid-indirect-spare/lane/runtime"
EXACT = BUILD / "resource-core-hybrid-player-exact-texture-deps/lane/runtime"
LANE = OUT / "lane/runtime"
EXPECTED = "3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275"

cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("heap", type=Path, help="Exact 3ed-based runtime source overlay for the heap publisher")
args = cli.parse_args()
heap = args.heap.resolve(strict=True)


def digest(path):
    with path.open("rb") as source:
        return file_digest(source, "sha256").hexdigest()


def merge(previous, incoming, name, base_dir):
    original = base_dir / name
    if not original.is_file():
        raise ValueError(f"Neither source lane declared a shared base for {name}")
    with TemporaryDirectory(dir=OUT/"offline") as scratch:
        files = []
        for index, source in enumerate((previous, original, incoming)):
            clean = Path(scratch) / f"{index}-{name}"
            clean.write_bytes(source.read_text(encoding="utf-8").encode("utf-8"))
            files.append(str(clean))
        conflict = subprocess.run(["git","merge-file","-p","--diff3","-L","integrated","-L","3ed426a6","-L","incoming",
                                   *files], capture_output=True)
    result = conflict.stdout.decode("utf-8")
    if conflict.returncode and name == "texture_table_draw.inc" and result.count("<<<<<<< integrated\n") == 1:
        start, end = result.index("<<<<<<< integrated\n"), result.index(">>>>>>> incoming\n")
        ours, rest = result[start:end].split("||||||| 3ed426a6\n")
        original_text, theirs = rest.split("=======\n")
        observational = ours.removeprefix("<<<<<<< integrated\n").removesuffix(original_text)
        if not (observational.startswith("    const uint64_t driver_writes") and
                "if (indirect) pool_journal_only = 1;" in theirs and "    int take = !indirect" in theirs):
            raise ValueError("Unexpected overlap in named table installation")
        result = result[:start] + observational + theirs + result[end+len(">>>>>>> incoming\n"):]
    elif conflict.returncode and name == "vk_exec_draw.c" and result.count("<<<<<<< integrated\n") == 1 and "static uint32_t pool_nw, pool_ni;" in result and "static uint32_t pool_nw;" in result:
        a = result.index("<<<<<<< integrated\n")
        b = result.index(">>>>>>> incoming\n")
        old = result[a:b]
        if not ("static uint32_t pool_nw, pool_ni;" in old and "static int pool_journal_only;" in old):
            raise ValueError("Unexpected overlap in descriptor write queue state")
        new = "static uint32_t pool_nw, pool_ni;\nstatic int pool_journal_only;\n"
        result = result[:a] + new + result[b+len(">>>>>>> incoming\n"):]
    elif conflict.returncode:
        (OUT/"offline"/f"conflict-{name}").write_bytes(conflict.stdout + conflict.stderr)
        raise ValueError(f"Resolve the recorded source overlap in {name}")
    previous.write_bytes(result.encode("utf-8"))


manifest = json.loads((BASE/"input-manifest.json").read_bytes())
assert digest(BASE/"ocarina.exe") == EXPECTED
LANE.mkdir(parents=True, exist_ok=True)
planned = {}
for path in sorted((PRECISION/"lane/runtime").iterdir()):
    planned[path.name] = path
for path in sorted((PRECISION/"offline/followup/runtime").iterdir()):
    planned[path.name] = path
for path in sorted((BANK/"lane/runtime").iterdir()):
    if path.name in planned:
        raise ValueError(f"Bank-only changes overlap instrumentation in {path.name}")
    planned[path.name] = path

for name, source in planned.items():
    (LANE/name).write_bytes(source.read_bytes())

# Choose the precise events by default. The compatibility knob restores region fan-out without
# dropping the exact source event producers available to both watch modes.
watch = LANE/"texture_table_watch.h"
data = watch.read_text(encoding="utf-8")
data = data.replace("    int capture;","    int capture, exact;")
data = data.replace("    fresh_deps_mark_start(watch->ranges, address);", """    if (watch->exact) fresh_deps_mark_start(watch->ranges, address);
    else if (address < RT_GPU_VA_BASE + RT_GPU_VA_SIZE) {
        uint32_t region = (uint32_t)(address >> TABLE_REGION_SHIFT);
        // Work sample is already recorded with its source address above.
        fresh_deps_observe_mapping(watch->ranges, region, 0);
    }""")
data = data.replace("    fresh_deps_mark_range(watch->ranges, range.offset, range.size);",
                   """    if (watch->exact) fresh_deps_mark_range(watch->ranges, range.offset, range.size);
    else for (uint32_t region = range.offset >> TABLE_REGION_SHIFT,
             last = (range.offset + range.size - 1) >> TABLE_REGION_SHIFT; region <= last; ++region)
        fresh_deps_observe_mapping(watch->ranges, region, 0);""")
data = data.replace("if (fresh_deps_matches(", "if (watch->exact && fresh_deps_matches(")
watch.write_text(data,encoding="utf-8")
draw = LANE/"texture_table_draw.inc"
text = draw.read_text(encoding="utf-8")
anchor = "    if (!named_table.watch.ranges) return 0;\n    vk_mem_dependency_watch();"
assert text.count(anchor) == 1
draw.write_text(text.replace(anchor, "    if (!named_table.watch.ranges) return 0;\n"
             '    named_table.watch.exact = rt_knob("TEXTURE_TABLE_EXACT_DEPS", "1") != 0;\n'
             "    vk_mem_dependency_watch();"),encoding="utf-8")

staged = set(planned)
for source_lane in (MEMORY, SHADER/"lane/runtime", heap):
    for incoming in sorted(source_lane.iterdir()):
        if not incoming.is_file() or incoming.suffix not in (".c",".h",".inc"):
            continue
        target = LANE/incoming.name
        original = BASE/"inputs/runtime"/incoming.name
        if original.is_file():
            assert digest(original) == manifest["effective_source_inputs"]["runtime/"+incoming.name]
        if incoming.name in staged:
            merge(target, incoming, incoming.name, BASE/"inputs/runtime")
        else:
            target.write_bytes(incoming.read_bytes())
        staged.add(incoming.name)

for field in ("vk_exec_draw.c", "texture_indirect_arena.inc"):
    merge(LANE/field, SPARE/field, field, heap)

for field in ("fresh_deps.c", "fresh_deps.h"):
    merge(LANE/field, EPOCH/field, field, EXACT)
merge(LANE/"vk_memory.c", EPOCH/"vk_memory.c", "vk_memory.c", BASE/"inputs/runtime")
exec(compile((OUT / "offline/merge_epoch.py").read_text(encoding="utf-8-sig"),
             "merge_epoch.py", "exec"), {"__file__": str(OUT / "offline/merge_epoch.py")})
exec(compile((OUT / "offline/integration_observers.py").read_text(encoding="utf-8-sig"),
             "integration_observers.py", "exec"), {"__file__": str(OUT / "offline/integration_observers.py")})

recipe = (PRECISION/"build_candidate.py").read_text(encoding="utf-8")
start, end = recipe.index("NATIVE_UNITS = "), recipe.index("OPTIONAL_UNITS")
units = ("fresh_deps.c", "memory.c", "perf.c", "vk_backend.c", "vk_dlaa.c", "vk_exec.c", "vk_exec_draw.c",
         "vk_memory.c", "vk_pipeline.c", "vk_sync.c", "vk_texture.c")
recipe = recipe[:start] + f"NATIVE_UNITS = {{{', '.join(map(repr, units))}}}\n" + recipe[end:]
recipe = recipe.replace("NATIVE_PRIVATE = {", """NATIVE_PRIVATE = {
    "runtime/vk.h", "runtime/vk_texture_uses.h", "runtime/vk_texture_lifetime.h",
    "runtime/spirv_pool_indirect.inc", "runtime/texture_indirect_arena.inc",""")
(OUT/"build_candidate.py").write_text(recipe,encoding="utf-8")
files = {p.relative_to(OUT/"lane").as_posix():digest(p) for p in sorted(LANE.iterdir()) if p.is_file()}
(OUT/"lane.json").write_text(json.dumps({"layout_changes":False,"files":list(files)},indent=2)+"\n",encoding="utf-8")
(OUT/"offline/composition.json").write_text(json.dumps({"parent":EXPECTED,"sources":files},indent=2)+"\n",encoding="utf-8")
