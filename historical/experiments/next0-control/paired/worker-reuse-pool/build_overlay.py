"""Prepare and verify the opt-in named root reuse overlay against the pinned WIP27 renderer."""

import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
HELPERS = ("named_pool_worker_reuse_key.h", "named_pool_worker_reuse.inc")


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one source anchor: {old!r}")
    return source.replace(old, new, 1)


def draw_overlay(source):
    function = "static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {"
    source = once(source, function, '#include "named_pool_worker_reuse.inc"\n\n' + function)
    start = source.index(function)
    end = source.index("\n}", start) + 2
    body = source[start:end]
    plan = "    TextureTableRefresh named = named_table_prepare(ex, info);\n"
    body = once(body, plan, """    NamedPoolReuseEpoch before = {0};
    if (named_pool_reuse_enabled()) {
        const uint64_t started = route_cadence_on ? kern_now_ns() : 0;
        if (named_pool_reuse_scope(ex, info)) {
            VkDescriptorSet reused = named_pool_reuse_try(ex, info, started);
            if (reused) return reused;
            before = named_pool_reuse_before();
        } else named_pool_reuse_report(NAMED_REUSE_SCOPE_MISS, started);
        named_pool_seal = (NamedPoolReuseKey){0};
    }
""" + plan)
    emit = """            pipeline_recording_use(ex, draw->indirect_pipe_use);
            bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, draw->indirect_pipeline);
            indirect_bind(ex, indirect, root);
            if (route_cadence_on) {
                route_cadence_add(CAD_INDIRECT_ADMITTED, 1);
                route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
            }
            indirect_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
            draw->indirect_issue_at = vk_exec_resource_position();
            draw->table_issue = (TextureTableIssued){0};
            draw->sampler_issue = (SamplerIssued){0};
            nvn_sampler_authored_release(wanted.authored);
            sampler_compatibility_release(wanted.compatibility);
            plat_mutex_unlock(&pool_mt);
            plat_mutex_unlock(&named_table_planning);
            return indirect_pool.set[0];
"""
    body = once(body, emit, """            named_pool_reuse_mint(ex, root, &named, &wanted, before);
            return named_pool_emit_indirect(ex, root, &wanted, indirect_writes);
""")
    return source[:start] + body + source[end:]


def table_overlay(source):
    field = "    uint64_t projection_epoch;\n"
    source = once(source, field, field + "    uint64_t observation;\n    uint32_t dirty_words;\n")
    dirty = "    named_table.dirty[cell / 64] |= UINT64_C(1) << (cell % 64);\n"
    source = once(source, dirty, """    uint64_t *word = &named_table.dirty[cell / 64];
    named_table.dirty_words += !*word;
    *word |= UINT64_C(1) << (cell % 64);
}

static void named_table_clean(uint32_t cell) {
    uint64_t *word = &named_table.dirty[cell / 64];
    const uint64_t before = *word;
    *word &= ~(UINT64_C(1) << (cell % 64));
    named_table.dirty_words -= before && !*word;
""")
    source = once(source, "            named_table.dirty[cell->id / 64] |= UINT64_C(1) << (cell->id % 64);\n",
                  "            named_table_dirty(cell->id, NULL);\n")
    source = once(source, "            named_table.dirty[cell->id / 64] &= ~(UINT64_C(1) << (cell->id % 64));\n",
                  "            named_table_clean(cell->id);\n")
    clear = "    memset(named_table.dirty, 0, sizeof named_table.dirty);\n"
    source = once(source, clear, clear + "    named_table.dirty_words = 0;\n")
    watcher = "static void named_table_watch_refresh(RcRegistryPosition position, int groups_safe) {\n"
    return once(source, watcher, watcher + "    if (named_table.observation != UINT64_MAX) ++named_table.observation;\n")


def fresh_header(source):
    old = "void fresh_deps_mark_range(FreshDeps *d, uint64_t address, uint64_t size);\n"
    return once(source, old, old + "int fresh_deps_any_overlap(const FreshDeps *d, uint64_t address, uint64_t size);\n")


def fresh_source(source):
    old = "void fresh_deps_mark_range(FreshDeps *d, uint64_t addr, uint64_t size) {"
    code = """// A caller may only reuse a read proof when an exact write range is disjoint.
int fresh_deps_any_overlap(const FreshDeps *d, uint64_t addr, uint64_t size) {
    uint64_t limit = (uint64_t)d->regions << d->shift;
    if (!size || addr >= limit || size > limit - addr) return 1;
    uint64_t end = addr + size;
    uint32_t first = (uint32_t)(addr >> d->shift), last = (uint32_t)((end - 1) >> d->shift);
    for (uint32_t region = first; region <= last; ++region) {
        for (uint32_t link = d->region[region].head; link; link = d->link[link].next) {
            const Node *node = &d->node[d->link[link].node];
            if (addr < node->end && node->begin < end) return 1;
        }
    }
    return 0;
}

"""
    return once(source, old, code + old)


def verify():
    archived = runpy.run_path(str(HERE.parent / "build_pair.py"))
    original, paths, _, overlay, _, _, commands, default, _, _, _, _ = archived["wip_inputs"]()
    overlays = {
        "vk_exec_draw.c": draw_overlay,
        "texture_table_draw.inc": table_overlay,
        "fresh_deps.h": fresh_header,
        "fresh_deps.c": fresh_source,
    }
    out = HERE / "source/runtime"
    out.mkdir(parents=True, exist_ok=True)
    for name, transform in overlays.items():
        text = paths[f"runtime/{name}"].read_text(encoding="utf-8")
        (out / name).write_text(transform(text), encoding="utf-8", newline="\n")
    for name in HELPERS:
        shutil.copyfile(HERE / name, out / name)
    rows = {row["name"]: row for row in overlay["roots"]}
    for name in (*overlays, *HELPERS):
        virtual = (original / "runtime" / name).as_posix()
        rows[virtual] = {"type": "file", "name": virtual, "external-contents": (out / name).as_posix()}
    args = list(commands.get("vk_exec_draw.c", default))
    compiler = Path(args[0])
    with tempfile.TemporaryDirectory(dir=HERE, prefix="check-") as td:
        directory = Path(td)
        env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"],
               "TEMP": td, "TMP": td}
        vfs = directory / "overlay.json"
        vfs.write_text(json.dumps(dict(overlay, roots=list(rows.values()))), encoding="utf-8")
        args[args.index("-ivfsoverlay") + 1] = str(vfs)
        for flag in ("-o", "-MF", "-MT"):
            if flag in args:
                index = args.index(flag)
                del args[index:index + 2]
        args[-1] = str(original / "runtime/vk_exec_draw.c")
        args = [arg for arg in args if arg not in ("-MD", "-MMD", "-MP", "-c")]
        subprocess.run([*args, "-fsyntax-only"], env=env, check=True)
        print("Pinned WIP27 draw translation unit syntax check passed", flush=True)
        exe = directory / "pool-reuse-check.exe"
        subprocess.run([compiler, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all",
                        "-I", str(out), str(HERE / "test_named_pool.c"), str(out / "fresh_deps.c"),
                        "-o", exe], env=env, check=True)
        subprocess.run([exe], env=env, check=True)
    return out


if __name__ == "__main__":
    verify()
