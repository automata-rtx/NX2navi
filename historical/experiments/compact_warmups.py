"""Compact only finished, explicitly designated warm-ups. Never enumerate private runtime or cache trees."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import ctypes
from ctypes import wintypes

HERE=Path(__file__).resolve().parent
RUNS=HERE/"runs"
PURGE={"run.json","game.log.gz","cadence.bin.gz","waits.bin.gz","app.csv.gz","host.csv.gz",
       "phases.csv.gz","renderer.csv.gz","visual-entry.png","visual-movement.png","excluded.txt"}
LIVE={"game.log","cadence.bin","waits.bin","app.csv","host.csv","phases.csv","renderer.csv"}
def phase(label,scene):
    if re.fullmatch(r"replay-warm-[a-z0-9]+-\d+",label): return "warmup"
    if re.fullmatch(r"scored-replay-[a-z0-9]+-\d+",label): return "scored"
    if label=="measured-before-bloom-02" and scene=="field": return "warmup"
    if label=="measured-before-bloom-03": return "warmup"
    if re.fullmatch(r"fresh-warm-0[123](?:-retry[0-9]+)?",label): return "warmup"
    if label.startswith("scored-before-bloom"): return "scored"
    return "discarded"

def verify_path(p,folder=False):
    info=p.lstat()
    if stat.S_ISLNK(info.st_mode) or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError(f"Refusing link: {p}")
    if folder and not stat.S_ISDIR(info.st_mode): raise ValueError(f"Expected folder: {p}")
    if not folder and (not stat.S_ISREG(info.st_mode) or info.st_nlink!=1): raise ValueError(f"Expected private file: {p}")

def compact(folder,apply):
    if not apply: return _compact(folder,apply)
    # The finishing harness and the supervisor may both observe the same close.
    # A named per-directory Win32 mutex disappears when its last handle is closed.
    api=ctypes.WinDLL("kernel32",use_last_error=True)
    api.CreateMutexW.argtypes=[ctypes.c_void_p,wintypes.BOOL,wintypes.LPCWSTR]
    api.CreateMutexW.restype=wintypes.HANDLE
    api.WaitForSingleObject.argtypes=[wintypes.HANDLE,wintypes.DWORD]
    api.ReleaseMutex.argtypes=api.CloseHandle.argtypes=[wintypes.HANDLE]
    name="Local\\TriforceWarmupCompact-"+hashlib.sha256(str(folder).casefold().encode()).hexdigest()
    handle=api.CreateMutexW(None,False,name)
    if not handle: raise ctypes.WinError(ctypes.get_last_error())
    try:
        if api.WaitForSingleObject(handle,10000) not in (0,128): return None
        try: return _compact(folder,apply)
        finally: api.ReleaseMutex(handle)
    finally:
        api.CloseHandle(handle)


def _compact(folder,apply):
    label=folder.parent.name
    if label.startswith("replay-warm-") and label.endswith("-01") and not (folder/"review.json").exists():
        return None
    engine,scene=folder.name.split("-",1)
    if engine not in ("nx","fork") or scene not in ("kokiri","field") or phase(label,scene)!="warmup": return None
    if (label,folder.name)==("measured-before-bloom-03","nx-field") and not (RUNS/"fresh-warm-01/nx-kokiri").is_dir():
        return None
    if folder.absolute()!=RUNS/label/f"{engine}-{scene}": raise ValueError("Unexpected output path")
    for base in (RUNS,folder.parent,folder): verify_path(base,True)
    existing={p.name:p for p in folder.iterdir()}
    if existing.keys() & LIVE: return None
    if "cadence.bin.skips.gz" in existing and "replay-diagnostics.json" not in existing: return None
    receipt=folder/"run.json"
    target=folder/"warmup.json"
    if not receipt.exists() and not target.exists(): return None
    if set(existing)=={"run.json","game.log.gz"}: return None
    additional={"replay-diagnostics.json","cadence.bin.skips.gz","replay.profile.gz"}
    unknown=existing.keys()-PURGE-additional-{"warmup.json","review.json","warmup.tmp"}
    if unknown: raise ValueError(f"Review unknown warm-up files in {folder.name}: {sorted(unknown)}")
    for p in existing.values(): verify_path(p)
    if target.exists():
        values=json.loads(target.read_bytes())
        if (values.get("attempt"),values.get("engine"),values.get("scene"))!=(label,engine,scene): raise ValueError("Compact receipt identity changed")
        if receipt.exists() and values["original_run_sha256"]!=hashlib.sha256(receipt.read_bytes()).hexdigest(): raise ValueError("Pending cleanup receipt changed")
        if apply and "review.json" in existing:
            report=json.loads(existing["review.json"].read_bytes())
            values["visual_review"]={k:report[k] for k in ("status","phase","evidence","image_sha256") if k in report}
            tmp=folder/"warmup.tmp"
            with tmp.open("x",encoding="utf8") as f:
                json.dump(values,f,indent=2);f.flush();os.fsync(f.fileno())
            os.replace(tmp,target)
    else:
        raw=receipt.read_bytes()
        data=json.loads(raw)
        if (engine,scene)!=(data["engine"],data["scene"]): raise ValueError("Scene identity differs")
        if not all(k in data for k in ("exit_code","protected_fixtures_verified_after","personal_profiles_and_settings_unchanged")): return None
        if not (folder/"game.log.gz").is_file(): return None
        if data.get("exit_code")!=0 or not data.get("timing_scored") or data.get("error"):
            # Preserve the original exception, protection checks and full verified game log.
            # A failed route is never counted. Raw timing and captures are disposable.
            if apply:
                for name in sorted(PURGE-{"run.json","game.log.gz"}):
                    if name in existing: existing[name].unlink()
            return None
        with gzip.open(folder/"game.log.gz","rt",encoding="utf-8",errors="replace") as source:
            log=source.read()
        metrics=data.get("metrics",{})
        from match_stutter import inspect_stutter
        gate=inspect_stutter(scene,engine,folder,log,metrics)
        location=data.get("position_review",{})
        structured_review=folder/"review.json"
        images=[name for name in ("visual-entry.png","visual-movement.png") if name in existing]
        review=None
        if structured_review.exists():
            report=json.loads(structured_review.read_bytes())
            review={k:report[k] for k in ("status","phase","evidence","image_sha256") if k in report}
        device_match=re.search(r"(?:vk: using gpu \d+: |vk: )(NVIDIA GeForce RTX 5090)",log)
        preset=re.search(r"(\d+x\d+)(?: \([^\n()]*\))? -> (3440x1440), (?:quality value |mode )2, preset K",log)
        bounds=metrics.get("route_qpc_bounds_ns",[])
        values=dict(kind="warmup",attempt=label,engine=engine,scene=scene,
                    original_run_sha256=hashlib.sha256(raw).hexdigest(),executable_sha256=data["exe_sha256"],
                    renderer_sha256=data.get("renderer_sha256"),settings_sha256=data.get("settings_sha256"),
                    route_sha256=data["route_sha256"],save_sha256=data.get("save_sha256"),exit_code=data["exit_code"],
                    completed_movement=bool(data.get("timing_scored") and len(bounds)==2 and bounds[1]>bounds[0]),
                    spawn_xyz=location.get("spawn_xyz"),last_sample_xyz=location.get("last_position_xyz"),
                    source_saves_unchanged=data["protected_fixtures_verified_after"],personal_state_unchanged=data["personal_profiles_and_settings_unchanged"],
                    overlap_observed_in_movement=data.get("overlapping_processes"),cache=data.get("menu_gate",{}).get("reason") or data.get("shared_program_cache"),
                    observed_device=device_match[1] if device_match else None,
                    observed_quality_preset_K=list(preset.groups()) if preset else None,
                    in_route_swapchain_extents=list(metrics.get("successful_swapchain_sizes",{})) or metrics.get("native_present_source_sizes"),
                    visual_capture_phases=[n[7:-4] for n in images],visual_review=review,run_error=data.get("error"))
        values["compile_validation"]=dict(state=gate["state"],observed_linked_hitches=gate["observed_count"],
                                     slow_returns=gate["slow_intervals"],slow_returns_with_diagnostics=gate["slow_intervals_with_joined_diagnostics"])
        if apply:
            tmp=folder/"warmup.tmp"
            with tmp.open("x",encoding="utf8") as f:
                json.dump(values,f,indent=2);f.flush();os.fsync(f.fileno())
            os.replace(tmp,target)
    if apply:
        if json.loads(target.read_bytes())!=values: raise ValueError("Compact receipt verification failed")
        # Only exact names belonging to this one closed attempt. Delete the original receipt last.
        for name in sorted(PURGE-{"run.json"}):
            if name in existing: existing[name].unlink()
        if "review.json" in existing: existing["review.json"].unlink()
        if receipt.exists(): receipt.unlink()
    return values

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument("--apply",action="store_true");args=p.parse_args()
    for folder in sorted(RUNS.glob("*/*")):
        if folder.is_dir() and re.fullmatch(r"(nx|fork)-(field|kokiri)",folder.name):
            result=compact(folder,args.apply)
            if result: print(folder.parent.name,folder.name,"complete" if result["completed_movement"] else "incomplete")
if __name__=="__main__":main()
