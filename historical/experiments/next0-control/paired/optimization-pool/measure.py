"""Compare WIP27 indirect preparation with a speculative-root precheck headlessly."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[2]
REPO = MATCH.parents[1]
MANIFEST = REPO / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
PREFLIGHT = """// Check the same immutable current-root view and submitted-upload cutoff as the patch path.
// A precheck never supplies a result to the writer or transfers a view hold.
static int indirect_preflight_unready(uint32_t root, uint32_t family, uint32_t cell,
                                     TextureTableView view, uint64_t submitted) {
    return view.image && !indirect_view_matches(root, family, cell, view) &&
           (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted));
}

static int indirect_preflight_refused(const TextureTableRefresh *plan, uint32_t current, uint32_t kinds,
                                      uint32_t rebase, uint64_t submitted) {
    for (uint32_t i = 0; i < rebase; ++i) {
        const uint32_t entry = indirect_pool.rebase_entries[i];
        if (indirect_preflight_unready(current, entry / VK_POOL_TEX - 2, entry % VK_POOL_TEX,
                                       indirect_desired_view(entry), submitted)) return 1;
    }
    for (uint32_t i = 0; i < plan->count; ++i) {
        const TextureTableCell *cell = &plan->cells[i];
        if (cell->history_standins & kinds) return 0;
        for (uint32_t pending = kinds; pending; pending &= pending - 1) {
            const uint32_t kind = (uint32_t)__builtin_ctz(pending);
            if (indirect_preflight_unready(current, kind - 2, cell->id, cell->views[kind], submitted)) return 1;
        }
    }
    return 0;
}

"""


def between(text, start, end):
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


def prepare(directory, emit=False):
    overlay = json.loads((MATCH / "resource-lookup/objects/overlay.json").read_bytes())
    pinned = {Path(e["name"]).name: Path(e["external-contents"]) for e in overlay["roots"]}
    source = pinned["texture_indirect_arena.inc"]
    text = source.read_text(encoding="utf-8")
    print("Pinned arena SHA-256", hashlib.sha256(source.read_bytes()).hexdigest(), flush=True)
    declarations = between(text, "enum {\n", "static PlatMutex indirect_init_lock")
    family = between(text, "static uint32_t indirect_family_cells", "static VkDeviceSize indirect_align")
    routines = between(text, "static uint32_t *indirect_root_map", "static void indirect_pool_shutdown")
    readiness = pinned["texture_table_view_hold.inc"].read_text(encoding="utf-8")
    readiness = readiness[readiness.index("int vk_texture_table_view_indirect_ready"):].split("\n}", 1)[0] + "\n}\n"
    production = between(text, "static uint32_t indirect_prepare", "static void indirect_bind")
    (directory / "production.inc").write_text(declarations + family + readiness + routines + production, encoding="utf-8")
    clone = between(text, "static uint32_t indirect_root_clone(", "static void indirect_clear_family")
    split = "    uint32_t *map = indirect_root_map(root);"
    pick, materialize = clone.split(split, 1)
    pick = pick.replace("indirect_root_clone", "indirect_root_pick")
    pick += "    return root;\n}\n"
    materialize = "static void indirect_root_materialize(uint32_t source, uint32_t root) {\n" + split + materialize
    materialize = materialize.replace("    return root;\n", "")
    entry = """    uint32_t root = indirect_root_clone(current);
    if (!root) { indirect_pool.refused_space++; return 0; }
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    (void)completed;
"""
    replacement = """    const int preflight = !full_seed && !sparse_seed && previous->kinds == image_kinds &&
        indirect_preflight_on();
    uint32_t root = indirect_root_pick(current);
    if (!root) { indirect_pool.refused_space++; return 0; }
    if (!preflight) indirect_root_materialize(current, root);
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    (void)completed;
    if (preflight) {
        if (indirect_preflight_refused(plan, current, image_kinds, rebase, submitted)) {
            indirect_pool.refused_unready++;
            return 0;
        }
        indirect_root_materialize(current, root);
    }
"""
    assert production.count(entry) == 1
    new_prepare = production.replace(entry, replacement)
    candidate = new_prepare.replace("static uint32_t indirect_prepare", "static uint32_t candidate_prepare")
    (directory / "candidate.inc").write_text(
        pick + materialize + PREFLIGHT +
        "static int test_preflight_enabled = 1;\n"
        "static int indirect_preflight_on(void) { return test_preflight_enabled; }\n" + candidate,
        encoding="utf-8",
    )
    if emit:
        option = """static int indirect_preflight_on(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("INDIRECT_REFUSAL_PREFLIGHT", "0") == 1;
    return enabled;
}

"""
        overlay_source = text.replace(clone, pick + materialize)
        overlay_source = overlay_source.replace(production, PREFLIGHT + option + new_prepare)
        target = HERE / "source/runtime/texture_indirect_arena.inc"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(overlay_source, encoding="utf-8", newline="\n")
        return target
    return None


def check_pinned_translation_unit(directory, candidate, env):
    build_pair = runpy.run_path(str(HERE.parent / "build_pair.py"))
    original, _, _, overlay, _, _, commands, default, _, _, _, _ = build_pair["wip_inputs"]()
    virtual = (original / "runtime" / candidate.name).as_posix()
    row, = [row for row in overlay["roots"] if row["name"] == virtual]
    row["external-contents"] = candidate.as_posix()
    vfs = directory / "candidate-overlay.json"
    vfs.write_text(json.dumps(overlay), encoding="utf-8")
    args = list(commands.get("vk_exec_draw.c", default))
    args[args.index("-ivfsoverlay") + 1] = str(vfs)
    for flag in ("-o", "-MF", "-MT"):
        if flag in args:
            i = args.index(flag)
            del args[i:i + 2]
    args[-1] = str(original / "runtime/vk_exec_draw.c")
    args = [arg for arg in args if arg not in ("-MD", "-MMD", "-MP", "-c")]
    subprocess.run([*args, "-fsyntax-only"], env=env, check=True)
    print("Pinned WIP27 draw translation unit syntax check passed", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write-combine", action="store_true")
    parser.add_argument("--emit", action="store_true", help="retain the opt-in WIP27 source overlay")
    args = parser.parse_args()
    command = json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"]
    compiler = Path(command[0])
    with tempfile.TemporaryDirectory(dir=HERE, prefix="headless-") as tmp:
        tmp = Path(tmp)
        candidate = prepare(tmp, args.emit)
        env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"],
               "TEMP": str(tmp), "TMP": str(tmp)}
        exe = tmp / "indirect-preflight.exe"
        modes = ("check", "benchmark-wc" if args.write_combine else "benchmark")
        for mode in modes:
            extra = ["-fsanitize=undefined", "-fsanitize-trap=all"] if mode == "check" else []
            subprocess.run([str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-function", *extra, "-I", str(tmp),
                            "-I", str(REPO / ".worktrees/resource-path/runtime"),
                            str(HERE / "indirect_fixture.c"), "-o", str(exe)], check=True, env=env)
            subprocess.run([str(exe), mode], check=True, env=env)
        if candidate:
            check_pinned_translation_unit(tmp, candidate, env)
