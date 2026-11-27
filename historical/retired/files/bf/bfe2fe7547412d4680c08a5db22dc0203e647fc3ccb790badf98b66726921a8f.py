"""Prepare private matched-game runner for an explicit named-arrival and return check."""
import argparse
import hashlib
from pathlib import Path
parser=argparse.ArgumentParser()
parser.add_argument("checkpoint",type=Path)
args=parser.parse_args()
root=Path.cwd().resolve()
build=args.checkpoint.resolve(strict=True)
assert build.is_relative_to(root/"build")
base=build/"run_correctness.py"
plan=Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119/area-return")
s=base.read_text()
changes=[
('STAGE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-game-stage")',
 f'AREA_RETURN_PLAN_DIR = Path({str(plan)!r})\nSTAGE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-game-stage")'),
 ('while not cancel.wait(0.05) and len(evidence) < 10:', 'while not cancel.wait(0.05) and len(evidence) < 24:'),
 ('if len(evidence) >= 10:', 'if len(evidence) >= 24:'),
 ('    source = SAVES / scene\n    route = SAVES / f"{scene}-route.txt"',
  '    if scene != "field" or not stock_visuals or fg_path or startup_size:\n'
  '        raise SystemExit("Use field --stock-visuals for the staged area-return route")\n'
  '    area_plan = AREA_RETURN_PLAN_DIR / "plan.json"\n'
  '    assert digest(area_plan) == "ffb42a1303d60740fc71eb0836858fd241c4243f3a288fe2fb28183544ab85d5"\n'
  '    plan = json.loads(area_plan.read_text())\n'
  '    source = SAVES / scene\n    route = AREA_RETURN_PLAN_DIR / "entry-menu.txt"\n'
  '    assert digest(route) == "0e647499bffa4b46974a5abc5bf6816c3613042271d4930bae014872ec3337cd"'),
 ('    root = Path(verified["artifact_root"]) / "diagnostic-runs" / tag',
  '    tag += "-area-return"\n    root = Path(verified["artifact_root"]) / "diagnostic-runs" / tag'),
 ('    log = root / "game.log"\n    seconds = 71 if scene == "field" else 21',
  '    settings.update(plan["settings"])\n    log = root / "game.log"\n    seconds = plan["seconds"]'),
 ('    manifest = root / "run.json"',
  '    meta["area_return_plan_sha256"] = digest(area_plan)\n    manifest = root / "run.json"'),
 ('        selected = [line for line in lines if match.search(line)]',
  '        # The engine confirms actual player placement/area, independently from the preload profiler.\n'
  '        route_expected = [\n'
  '            \'Sequence_CurrentBanc = "HyruleField_Child"\',\n'
  '            "Arrived in KokiriForest_Child, EntrancePos.",\n'
  '            \'Sequence_CurrentBanc = "KokiriForest_Child"\',\n'
  '            "Arrived in HyruleField_Child, HyruleField_FrontOfLostWoodBridge.",\n'
  '            \'Sequence_CurrentBanc = "HyruleField_Child"\',\n'
  '        ]\n'
  '        route_steps = []\n'
  '        refused = []\n'
  '        for line in lines:\n'
  '            if len(route_steps) < len(route_expected) and route_expected[len(route_steps)] in line and "(not found)" not in line:\n'
  '                route_steps.append(line)\n'
  '            if "debug:" in line and any(s in line for s in ("fell through", "lists no start position", "refused", "no arrival was seen", "could not be asked for")):\n'
  '                refused.append(line)\n'
  '        meta["engine_area_return"] = {"confirmed":len(route_steps) == len(route_expected) and not refused,\n'
  '                                      "records":route_steps,"refusals":refused}\n'
  '        meta["visual_comparison_pending"] = True\n'
  '        selected = [line for line in lines if match.search(line) or line in route_steps or line in refused]'),
 ('        try:\n            if cache is not None and (process is None or process.poll() is not None):\n                reusable_diagnostic_cache.save_changes(cache, expected, root / "shader-cache-changes")\n        finally:\n            try:\n                if sdk_restore and (process is None or process.poll() is not None):\n                    fg_companion.restore_locked(sdk_restore)\n            finally:\n                run_game.release_gpu_lock(lock)\n        if (process is None or process.poll() is not None) and profile.resolve().parent == root.resolve() and not profile.is_symlink() and not profile.is_junction():\n            if not any(path.is_symlink() or path.is_junction() for path in profile.rglob("*")):\n                shutil.rmtree(profile)\n                meta["private_profile_removed"] = True\n        meta["ended"] = datetime.now(timezone.utc).isoformat()\n        write(manifest, meta)', '        try:\n            try:\n                if cache is not None and (process is None or process.poll() is not None):\n                    reusable_diagnostic_cache.save_changes(cache, expected, root / "shader-cache-changes")\n            except Exception as exc:\n                meta["shader_cache_archive_error"] = f"{type(exc).__name__}: {exc}"\n                raise\n            finally:\n                try:\n                    if sdk_restore and (process is None or process.poll() is not None):\n                        fg_companion.restore_locked(sdk_restore)\n                finally:\n                    run_game.release_gpu_lock(lock)\n        finally:\n            try:\n                if (process is None or process.poll() is not None) and profile.resolve().parent == root.resolve() and not profile.is_symlink() and not profile.is_junction():\n                    if not any(path.is_symlink() or path.is_junction() for path in profile.rglob("*")):\n                        shutil.rmtree(profile)\n                        meta["private_profile_removed"] = True\n            finally:\n                meta["ended"] = datetime.now(timezone.utc).isoformat()\n                write(manifest, meta)'),
 ('    if meta["exit_code"] or not meta["world_loaded"] or not meta["capture_sha256"] or not meta["verified_executable_unchanged"]:',
  '    if (meta["exit_code"] or not meta["world_loaded"] or not meta["capture_sha256"] or\n'
  '        not meta["verified_executable_unchanged"] or not meta["engine_area_return"]["confirmed"] or\n'
  '        len(meta["paired_capture_ids"]) < 3):')
]
for before,after in changes:
    assert s.count(before)==1,before
    s=s.replace(before,after)
target=build/"run_area_return.py"
compile(s,str(target),"exec")
target.write_text(s)
print(target, hashlib.sha256(target.read_bytes()).hexdigest())

