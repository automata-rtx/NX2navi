"""Prepare a private diagnostic session. Launch only with explicit --launch.

The player's executable, INI, profile and caches are never replaced or deleted.
Shared caches may be updated by the game, as in ordinary play; their identities are recorded.
"""
from pathlib import Path
import argparse, ctypes, gzip, hashlib, json, os, shutil, struct, subprocess, sys, threading, time
from control import BASE, Client, calibrate, run_condition, write_json
from build import digest

REPO = Path(__file__).resolve().parents[2]
PROJECT = REPO.parent.parent
BUILD = PROJECT / "build/area-history-diagnostic-build"
PLAY = Path("F:/Games/2NX2Navi - WIP 10")
SAVES = PROJECT / "build/benchmark-saves"
RUNS = PROJECT / "build/area-history-diagnostic-runs"
EXPECTED_PLAY_HASH = "36818a5947311f1d1a2bf0223571d6140f7f0aca15455229e0ae99d9c4525aa7"

def ensure_owned(path, root):
    path, root = Path(path), Path(root).resolve()
    if not path.resolve().is_relative_to(root) or path.resolve() == root:
        raise ValueError(f"Not a private child of {root}: {path}")
    if path.is_symlink() or (hasattr(path, "is_junction") and path.is_junction()):
        raise ValueError("Refusing to treat a shared link as owned data")

def junction(path, source):
    env = os.environ.copy(); env.update(AD_LINK=str(path), AD_SOURCE=str(source.resolve()))
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "$ErrorActionPreference='Stop'; New-Item -ItemType Junction -Path $env:AD_LINK -Target $env:AD_SOURCE | Out-Null"],
        env=env, check=True, capture_output=True)

def stage():
    manifest = json.loads((BUILD / "manifest.json").read_text())
    if manifest["base"] != BASE or not manifest["diagnostic_only"]: raise ValueError("Wrong diagnostic base")
    exe = Path(manifest["exe"])
    if digest(exe) != manifest["sha256"]: raise ValueError("Diagnostic executable changed since build")
    if digest(PLAY / "ocarina.exe") != EXPECTED_PLAY_HASH: raise ValueError("Playable WIP 10 changed; recheck dependencies")
    target = BUILD / "stage"
    if target.exists():
        old = json.loads((target / "stage.json").read_text())
        if old["exe_hash"] != manifest["sha256"]: raise RuntimeError("Old staging exists; clean it before staging a new diagnostic")
        for name, expected in old["dll_hashes"].items():
            if digest(target/name) != expected: raise RuntimeError("A staged dependency changed: "+name)
        return target
    target.mkdir()
    record = dict(exe_hash=manifest["sha256"], files=[], links=[], copied_bytes=0)
    # Hardlink the single diagnostic executable within E:. Rebuilding must wait until this staging is removed.
    os.link(exe, target / "ocarina-area-history-diagnostic.exe")
    record["files"].append("ocarina-area-history-diagnostic.exe")
    try:
        for src in PLAY.iterdir():
            if src.is_dir() and (src.name in ("exefs", "romfs", "mods", "shader-cache") or src.name.startswith("romfs-patches-")):
                junction(target / src.name, src); record["links"].append(src.name)
            elif src.suffix.lower() == ".dll" or src.name in ("nx2navi_xlate.exe", "nx2navi_xlate.id", "romfs-index.bin", "romfs-check.json"):
                try:
                    os.symlink(src, target / src.name); record["links"].append(src.name)
                except OSError:
                    # Libraries are the only copy fallback. Game files and shader caches are always shared.
                    if record["copied_bytes"] + src.stat().st_size > 512*1024*1024:
                        raise RuntimeError("Dependency copy budget exceeded; use file symlinks")
                    shutil.copyfile(src, target / src.name)
                    record["files"].append(src.name); record["copied_bytes"] += src.stat().st_size
        shutil.copyfile(PLAY / "nx2navi.ini", target / "nx2navi.ini")
        record["files"].append("nx2navi.ini")
        record["dll_hashes"] = {p.name:digest(p) for p in target.glob("*.dll")}
        write_json(target / "stage.json", record)
    except Exception:
        write_json(target / "stage.json", record)
        cleanup_stage(target)
        raise
    return target

def cleanup_stage(target):
    if target.resolve() != (BUILD / "stage").resolve() or target.is_symlink(): raise ValueError("Unexpected staging path")
    record = json.loads((target / "stage.json").read_text())
    for name in record["links"]:
        p = target / name
        if p.parent != target or Path(name).name != name: raise ValueError("Invalid owned link")
        if p.is_symlink(): p.unlink()
        elif hasattr(p, "is_junction") and p.is_junction(): os.rmdir(p)  # Remove junction itself, never its destination.
        elif p.exists(): raise ValueError("Recorded link became ordinary data; preserving it")
    for name in record["files"]:
        p = target / name; ensure_owned(p, target); p.unlink(missing_ok=True)
    # Remaining files were created inside this exclusive staging directory by the
    # diagnostic game. All shared links have been detached above; refuse unknown links.
    for p in target.rglob("*"):
        ensure_owned(p,target)
    shutil.rmtree(target)

def prepare(name):
    if not name or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_" for c in name):
        raise ValueError("Use a simple session name")
    staged = stage(); RUNS.mkdir(exist_ok=True)
    root = RUNS / name; root.mkdir(exist_ok=False)
    profile = root / "profile"; profile.mkdir(); (root / "control").mkdir()
    uid = (SAVES / "kakariko-account.uid").read_bytes(); lo, hi = struct.unpack("<QQ", uid)
    (profile / "account.uid").write_bytes(uid)
    shutil.copytree(SAVES / "kakariko", profile / "save" / f"{hi:016x}{lo:016x}")
    menu = "\n".join(l for l in (SAVES / "kakariko-route.txt").read_text().splitlines() if not l.startswith("@"))
    (root / "menu.txt").write_text(menu + "\n@0 MARK area-history-ready\n")
    settings = dict(AREA_DIAGNOSTIC=str(root / "control"), FLIGHT="1", FLIGHT_THUMBS="0",
        FLIGHT_FRAMES="7200", FLIGHT_EVERY="0", FLIGHT_SPIKE_MS="0", FLIGHT_DIR=str(root / "timing"),
        PRESENT_TIMING=str(root / "delivery.tsv"), DLSS="quality", TAA="dlss", DLAA="1",
        FRAMEGEN="dlss", FRAMEGEN_MULTIPLIER="2", FPS_LIMIT="unlimited", REPLAY_ASYNC="0",
        PERF_OVERLAY="full", INPUT="auto")
    meta = dict(schema=1, diagnostic_only=True, base=BASE, exe=str(staged / "ocarina-area-history-diagnostic.exe"),
        settings=settings, profile=str(profile), desktop_capture=False, stage=json.loads((staged / "stage.json").read_text()),
        save_hashes={str(p.relative_to(SAVES / "kakariko")):digest(p) for p in (SAVES / "kakariko").rglob("*") if p.is_file()},
        ini=(staged / "nx2navi.ini").read_text(encoding="utf-8-sig"), overlaps=[], exit_code=None)
    write_json(root / "session.json", meta)
    return root

def compress(path):
    tmp = path.with_name(path.name+".gz.tmp"); dest = path.with_name(path.name+".gz")
    with path.open("rb") as src, tmp.open("wb") as out:
        with gzip.GzipFile(filename="", fileobj=out, mode="wb", mtime=0) as packed: shutil.copyfileobj(src, packed)
    with gzip.open(tmp,"rb") as f:
        if hashlib.file_digest(f,"sha256").hexdigest() != digest(path): raise IOError("Compression verification failed")
    os.replace(tmp, dest); path.unlink()

def finalize(root, meta, proc):
    meta["exit_code"]=proc.poll() if proc else None
    if proc and proc.poll() is None:
        meta["cleanup_pending"]="Game is still running; preserve private files until it closes"
        return
    errors=[]
    staged=Path(meta["exe"]).parent
    # Preserve SDK logs before removing the disposable runtime dependencies.
    for p in staged.glob("*.log"):
        if p.is_file() and not p.is_symlink():shutil.copyfile(p,root/("sdk-"+p.name))
    for p in list(root.rglob("*.tsv"))+list(root.glob("*.log"))+[root/"menu.txt"]:
        if p.exists():
            try:compress(p)
            except Exception as e:errors.append(f"{p}: {e}")
    meta["compression_errors"]=errors
    profile=root/"profile";ensure_owned(profile,RUNS)
    if any(p.is_symlink() or (hasattr(p,"is_junction") and p.is_junction()) for p in profile.rglob("*")):
        raise RuntimeError("Unexpected profile link; refusing cleanup")
    shutil.rmtree(profile)
    cleanup_stage(staged)
    meta["temporary_profile_and_stage_removed"]=True

def launch(root, args):
    # Token check only; this does not access the desktop or request Administrator privileges.
    if ctypes.windll.shell32.IsUserAnAdmin(): raise RuntimeError("Run as a standard user")
    sys.path.insert(0, str(REPO / "tools"))
    sys.path.insert(0, str(PROJECT / "tools"))  # Existing local benchmark utilities are not part of the WIP 10 source commit.
    from benchmark_menu import MenuGate
    from benchmark_processes import competing
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    meta = json.loads((root / "session.json").read_text()); exe = Path(meta["exe"])
    if competing(): raise RuntimeError("Another game or build is running")
    if digest(exe) != meta["stage"]["exe_hash"]: raise RuntimeError("Staged executable changed")
    gpu_lock = run_game.take_gpu_lock(exe.parent)
    gate = MenuGate(root / "menu.txt", root / "game.log"); client = None; proc = None
    stop = threading.Event(); monitor = None; watchdog = None
    env = {k:v for k,v in os.environ.items() if not k.startswith("NX2NAVI_")}
    env.update({"NX2NAVI_"+k:v for k,v in meta["settings"].items()}); env["NX2NAVI_INPUT_SCRIPT"] = gate.path
    try:
        with (root / "game.log").open("wb") as log:
            proc = subprocess.Popen([str(exe), "--profile", meta["profile"]], cwd=exe.parent, env=env, stdout=log, stderr=subprocess.STDOUT)
            meta["pid"] = proc.pid; write_json(root / "session.json", meta); gate.pid = proc.pid
            if getattr(args,"max_wall_seconds",None):
                def enforce_deadline():
                    if not stop.wait(args.max_wall_seconds) and proc.poll() is None:
                        meta["wall_limit_reached"]=args.max_wall_seconds
                        proc.terminate()  # Only this launch's diagnostic PID; guarantees a bounded session.
                watchdog=threading.Thread(target=enforce_deadline,daemon=True);watchdog.start()
            def watch_processes():
                while not stop.wait(5):
                    try:
                        other=competing(proc.pid)
                        if other:meta["overlaps"].append(dict(qpc_ns=time.perf_counter_ns(),processes=other))
                    except Exception as e:meta.setdefault("monitor_errors",[]).append(str(e))
            monitor=threading.Thread(target=watch_processes,daemon=True);monitor.start()
            # The world marker comes from the game. No window inspection or desktop polling.
            deadline = time.monotonic()+1500
            while proc.poll() is None and time.monotonic()<deadline:
                if "world clock starts at present" in (root / "game.log").read_text(errors="replace"): break
                time.sleep(.5)
            else: raise RuntimeError("Game did not reach the benchmark save")
            if gate.note.get("reason") == "wait limit" or gate.note.get("error"): raise RuntimeError("Shader warmup gate failed")
            client = Client(root)
            if args.condition == "calibrate": calibrate(client, args.reference)
            else:
                idle = None
                if args.idle_from: idle = json.loads(args.idle_from.read_text())["tour_wall_seconds"]
                run_condition(client, args.condition, json.loads(args.reference.read_text()),
                              json.loads(args.plan.read_text()) if args.plan else None, idle)
                # Covers the flight recorder's 30 post-trigger frames without changing the scored window.
                client.wait(2000)
            client.command("quit"); proc.wait(timeout=30)
    except Exception as exc:
        meta["error"] = str(exc)
        if client and proc and proc.poll() is None:
            try: client.command("quit", timeout=3); proc.wait(timeout=30)
            except Exception: meta["needs_manual_close"] = True
        if proc and proc.poll() is None:
            # Only the private diagnostic process created above, never a discovered player process.
            proc.terminate()
            try:proc.wait(timeout=15);meta["forced_diagnostic_exit"]=True;meta.pop("needs_manual_close",None)
            except subprocess.TimeoutExpired:meta["needs_manual_close"]=True
        raise
    finally:
        if client: client.close()
        stop.set()
        if monitor: monitor.join(timeout=6)
        if watchdog: watchdog.join(timeout=1)
        gate.cancel.set(); meta["menu_gate"] = gate.note
        try:finalize(root,meta,proc)
        except Exception as exc:meta["cleanup_error"]=str(exc)
        finally:
            write_json(root / "session.json", meta)
            run_game.release_gpu_lock(gpu_lock)

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("name"); ap.add_argument("--launch", action="store_true")
    ap.add_argument("--condition", choices=["calibrate","fresh","tour","idle"], default="calibrate")
    ap.add_argument("--reference",type=Path,required=True); ap.add_argument("--plan",type=Path)
    ap.add_argument("--idle-from",type=Path)
    a=ap.parse_args()
    if a.launch and a.condition!="calibrate" and not a.reference.is_file(): ap.error("Reference missing")
    if a.launch and a.condition=="tour" and not a.plan: ap.error("Tour requires a reviewed destination plan")
    root=prepare(a.name);print("Prepared private diagnostic session:",root,flush=True)
    if a.launch: launch(root,a)

if __name__ == "__main__": main()
