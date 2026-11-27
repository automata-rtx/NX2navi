# 2NX2Navi historical checkpoint

Andrew retired this fork on November 27, 2026. The default branch retains the Legacy release history. This branch preserves the resource-management work through the last offline experiments.

| Material | Location |
| --- | --- |
| Replacement renderer worktree at retirement | [Worktree snapshot](https://github.com/automata-rtx/NX2navi/tree/history-2026-11-27/resource-worktree) and [application source kit](resource-path-source/README.md) |
| Effective WIP27 renderer inputs | [Renderer source](historical/wip27/runtime), [source hashes](historical/wip27/source-sha256.json), and [verified delta](historical/wip27/verified-delta.json) |
| Two-route baseline and paired Kokiri comparison | [Formal benchmarks](historical/wip27/benchmarks.md) and [matched draws](historical/experiments/next0-control/paired/RESULT.md) |
| Later renderer changes and headless fixtures | [Experiment sources](historical/experiments) and [last worker-reuse evidence](historical/experiments/next0-control/paired/worker-reuse/evidence.json) |
| Earlier source variants | [Retired source catalogs](historical/retired/maps) and [restore tool](historical/retired/restore.py) |
| Other worktrees and shelved changes | [Historical references](historical/refs.json). Each name is a tag under `history-2026-11-27/`. |

WIP27’s six scored runs are the performance record for that build. The later worker experiments were in progress at retirement and have no measured gameplay gain. The earlier NEXT0 source is available at [00be9eb](https://github.com/automata-rtx/NX2navi/commit/00be9eb412e99299a4ee6258791c433488227116).

The source catalogs store repeated versions once. To restore a listed variant, run `python historical/retired/restore.py <catalog.tsv> <new-directory>` from this checkout. Paths containing an archive name identify its original member. Historical scripts may refer to the original ignored build directories, private game installation and toolchain.

Game files, keys, compiled shaders, executables, raw gameplay captures and machine caches stay local. One older frame-handoff stash has a source-only historical tag because its original Git ancestry tracked three compiled shader headers. The local stash retains its original ancestry.
