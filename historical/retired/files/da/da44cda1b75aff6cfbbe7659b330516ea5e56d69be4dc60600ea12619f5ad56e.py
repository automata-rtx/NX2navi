"""Control a separately launched diagnostic process through its private command files.

No desktop APIs, screenshots, process injection, save reloads or cache-clearing commands.
"""
from pathlib import Path
import argparse, csv, gzip, hashlib, json, math, os, re, time

BASE = "e86ea45e5d7434c46da1af4fb3e8fc153970f16b"

def publish_command(temp, target, timeout=2.0):
    # Windows can reject replacement while the game's brief command-file read
    # is open. Retry the same atomic publication, never rewrite the live file
    # or issue a new command ID. Persistent permission errors still fail closed.
    deadline = time.monotonic() + timeout
    try:
        while True:
            try:
                os.replace(temp, target)
                return
            except OSError as exc:
                if getattr(exc, "winerror", None) not in (5, 32, 33) or time.monotonic() >= deadline:
                    raise
                time.sleep(.01)
    finally:
        temp.unlink(missing_ok=True)

def write_json(path, value):
    path = Path(path)
    temp = path.with_name(path.name + ".tmp")
    temp.write_text(json.dumps(value, indent=2), encoding="utf-8")
    os.replace(temp, path)

def distance(a, b): return math.sqrt(sum((x-y)**2 for x,y in zip(a,b)))

def angle(a, b):
    den = math.sqrt(sum(x*x for x in a)*sum(x*x for x in b))
    if den < 0.01: return 180.0
    return math.degrees(math.acos(max(-1, min(1, sum(x*y for x,y in zip(a,b))/den))))

def alignment_errors(state, reference):
    errors = []
    if state["area"] != reference["area"]: errors.append("different area")
    if distance(state["player"], reference["player"]) > .20: errors.append("player position")
    if distance(state["camera"], reference["camera"]) > .25: errors.append("camera position")
    if angle(state["forward"], reference["forward"]) > .5: errors.append("camera direction")
    if state["camera_age_ms"] > 250 or state["day_age_ms"] > 1000: errors.append("stale telemetry")
    return errors

class Client:
    def __init__(self, session):
        self.root = Path(session).resolve()
        self.channel = self.root / "control"
        self.channel.mkdir(exist_ok=True)
        self.lock = self.channel / "controller.lock"
        self.fd = os.open(self.lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        os.write(self.fd, str(os.getpid()).encode())
        self.id = time.time_ns() // 1000  # Unique and below UINT64_MAX, including controller restarts.

    def close(self):
        os.close(self.fd); self.lock.unlink()

    def command(self, verb, *args, timeout=130):
        self.id += 1
        line = f"{self.id} {verb} " + " ".join(map(str, args)) + "\n"
        if "\n" in line[:-1] or len(line) > 1300: raise ValueError("Invalid command")
        tmp = self.channel / "command.tmp"
        tmp.write_text(line, encoding="ascii")
        publish_command(tmp, self.channel / "command.txt")
        start = time.monotonic()
        while time.monotonic() - start < timeout:
            try: answer = json.loads((self.channel / "response.json").read_text())
            except (OSError, ValueError): answer = {}
            if answer.get("id") == self.id:
                record = dict(command=line.strip(), seconds=time.monotonic()-start, response=answer)
                with (self.root / "commands.jsonl").open("a", encoding="utf-8") as f: f.write(json.dumps(record)+"\n")
                if not answer["ok"]: raise RuntimeError(f"{verb}: {answer['reason']}")
                return answer
            time.sleep(.05)
        raise TimeoutError(f"No completion for {verb}; no further commands will be issued")

    def wait(self, ms):
        # Internal game-clock timing; no external pulse whose duration grows during hitches.
        return self.command("pad", 0, 0, 0, 0, 0, ms, timeout=ms/1000*4+15)

    def catalog(self):
        self.command("places")
        with (self.channel / "places.tsv").open() as f: return list(csv.DictReader(f, delimiter="\t"))

    def snapshot(self, tag):
        reply = self.command("resources")
        write_json(self.root / f"snapshot-{tag}.json", reply)
        return reply

def validate_plan(plan, places, reference):
    if plan.get("schema") != 1: raise ValueError("Plan schema must be 1")
    known = {(p["area"], p["start"]) for p in places}
    visits = plan.get("visits", [])
    if not 2 <= len(visits) <= 12: raise ValueError("Specify 2 to 12 validated tour destinations")
    if len({v["area"] for v in visits}) < 2: raise ValueError("Tour must visit distinct areas")
    for v in visits + [plan["return"]]:
        if (v["area"], v["start"]) not in known: raise ValueError(f"Unknown exact destination: {v}")
    if plan["return"]["area"] != reference["area"]: raise ValueError("Return area differs from reference")
    for v in visits:
        if not 5000 <= v.get("dwell_ms", 10000) <= 60000: raise ValueError("Dwell outside 5-60 seconds")
        if not 1000 <= v.get("pan_ms", 5000) <= 15000: raise ValueError("Pan outside 1-15 seconds")

def calibrate(client, output):
    state = client.command("status")
    if not 0 <= state["world_us"] < 30000000:
        raise RuntimeError("Calibration must use the first 30 seconds of a fresh benchmark-save session")
    if state["world_us"] < 5000000: client.wait(max(1, math.ceil((5000000-state["world_us"])/1000)))
    state = client.command("status")
    if state["camera_age_ms"] > 250 or state["day_age_ms"] > 1000 or not 0 <= state["day_seconds"] < 86400:
        raise RuntimeError("No valid camera/day sample")
    state.update(schema=1, base=BASE, source_session=str(client.root))
    if Path(output).exists(): raise FileExistsError("Reference exists; never overwrite it implicitly")
    write_json(output, state)
    catalog = client.catalog()
    write_json(Path(output).with_name("places.json"), catalog)
    # Suggest a return entrance, but require the operator to review/choose it.
    nearby = [p for p in catalog if p["area"] == state["area"] and p["has_xyz"] == "1"]
    nearby.sort(key=lambda p: distance([float(p[k]) for k in ("x","y","z")], state["player"]))
    write_json(Path(output).with_name("return-candidates.json"), nearby[:8])
    print("Saved reference and exact destination catalog. No tour or benchmark was run.")

def restore(client, ref):
    # This is walking plus normal right-stick camera control, not actor-memory or free-camera substitution.
    result = client.command("align", *ref["player"], *ref["camera"], *ref["forward"])
    errors = alignment_errors(result, ref)
    if errors: raise RuntimeError("Alignment rejected: " + ", ".join(errors))
    return result

def run_condition(client, condition, ref, plan=None, idle_seconds=None):
    if ref.get("base") != BASE: raise ValueError("Reference is not WIP 10 diagnostic")
    initial = client.command("status")
    # Prevent accidentally treating a previously toured process as the fresh control.
    result_path = client.root / "condition.json"
    if result_path.exists(): raise RuntimeError("One condition per process; use a fresh private profile for another")
    if initial["world_us"] > 120000000:
        raise RuntimeError("Start the condition within two game minutes of loading the benchmark save")
    result = dict(schema=1, condition=condition, base=BASE, reference=ref, initial=initial,
                  accepted=False, phase="preparing", visits=[])
    write_json(result_path, result)
    try:
        client.snapshot("before")
        if condition == "tour":
            validate_plan(plan, client.catalog(), ref)
            result["plan"] = plan
            begin = time.monotonic()
            for i, visit in enumerate(plan["visits"]):
                arrived = client.command("warp", visit["area"], visit["start"])
                client.wait(visit.get("dwell_ms", 10000))
                client.command("pad", 0, 0, 32767, 0, 0, visit.get("pan_ms", 5000))
                client.wait(2000)
                result["visits"].append(dict(destination=visit, arrival=arrived,
                                             snapshot=client.snapshot(f"visit-{i+1}")))
                write_json(result_path, result)
            client.command("warp", plan["return"]["area"], plan["return"]["start"])
            client.wait(2000)
            result["tour_wall_seconds"] = time.monotonic()-begin
        elif condition == "idle":
            if idle_seconds is None or not 1 <= idle_seconds <= 3600:
                raise ValueError("Idle control needs measured tour duration (1-3600 seconds)")
            begin = time.monotonic()
            while time.monotonic()-begin < idle_seconds:
                client.wait(min(30000, max(1, int((idle_seconds-(time.monotonic()-begin))*1000))))
            result["idle_wall_seconds"] = time.monotonic()-begin
        elif condition != "fresh": raise ValueError("Unknown condition")
        result["aligned"] = restore(client, ref)
        client.snapshot("before-route")
        # Give the game's lighting/clock consumers two game seconds to observe the reset.
        # The measured sequence starts when the clock reaches the captured reference time.
        target = ref["day_seconds"]
        client.command("day", (target-240) % 86400)
        result["phase"] = "measuring"; write_json(result_path, result)
        result["measurement"] = client.command("measure", condition, target, timeout=105)
        client.snapshot("after-route")
        result["phase"] = "recorded-awaiting-validation"
        result["route_file"] = f"control/route-{result['measurement']['id']}.tsv"
    except Exception as exc:
        result.update(phase="failed", error=str(exc))
        raise
    finally: write_json(result_path, result)
    print("Route recorded. It is not accepted until the timing, focus, FG and alignment audit passes.")
    return result

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--session", type=Path, required=True)
    sub = ap.add_subparsers(dest="action", required=True)
    sub.add_parser("status"); sub.add_parser("places")
    cal = sub.add_parser("calibrate"); cal.add_argument("--out", type=Path, required=True)
    run = sub.add_parser("run"); run.add_argument("condition", choices=["fresh", "tour", "idle"])
    run.add_argument("--reference", type=Path, required=True); run.add_argument("--plan", type=Path)
    run.add_argument("--idle-seconds", type=float)
    args = ap.parse_args(); client = Client(args.session)
    try:
        if args.action == "calibrate": calibrate(client, args.out)
        elif args.action == "run":
            run_condition(client, args.condition, json.loads(args.reference.read_text()),
                          json.loads(args.plan.read_text()) if args.plan else None, args.idle_seconds)
        else: print(json.dumps(client.catalog() if args.action == "places" else client.command("status"), indent=2))
    finally: client.close()

if __name__ == "__main__": main()
