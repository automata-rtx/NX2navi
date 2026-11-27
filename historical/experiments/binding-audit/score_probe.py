"""Score sampled main-context calls against same-run delivery clocks and fences."""
from bisect import bisect_left
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from match_score import BUNDLE, WAITS

HEADER = struct.Struct("<4I")
ROW = struct.Struct("<5Q6I")
RATES = [256, 2048, 128]
NAMES = ["graphics/compute binding", "texture table row", "direct CPU texture preparation"]


def decode(data, *, capped_prefix=False):
    version, size, count, cap = HEADER.unpack_from(data)
    if ((version, size, cap) != (1, ROW.size, 65536) or (count > cap and not capped_prefix)
            or len(data) != HEADER.size + min(count, cap) * size):
        raise ValueError("Incomplete or incompatible binding samples")
    for r in ROW.iter_unpack(data[HEADER.size:]):
        if r[1] < r[0] or r[7] >= len(RATES) or not r[6]:
            raise ValueError("Invalid duration, site or thread")
        yield r


def category(site, flags, result):
    if site == 0:
        if not flags & 1: return "returned before route selection"
        if not flags & 512: return "compute"
        reasons = [name for bit,name in ((2,"captured inputs"),(4,"native content"),(8,"native output"),
                   (16,"plane"),(32,"CPU sample"),(64,"tonemap")) if flags & bit]
        if flags & 128 and not flags & 30: reasons.append("inline uniforms")
        if reasons: return " + ".join(reasons)
        return "prepared instance" if flags & 1024 else "ordinary without prepared instance"
    if site == 2:
        if result == 0: return {0:"existing material",1:"upload",2:"restore"}.get(flags & 255,"other ready")
        return {1:"prepare",2:"fallback",3:"deferred",4:"unavailable"}.get(result,"other outcome")
    if flags & 6: return "full or historical projection"
    if not flags & 64 or result: return "uncertain or incomplete"
    origin = "address observed" if flags & 1 else "other or unknown origin"
    same = flags & 0xf80 == 0xf80
    return origin + (" / equal view, holder, registration and ranges" if same else " / changed selection or source")


def summarize(folder):
    raw = BUNDLE["read_bytes"]
    m = json.loads((folder/"run.json").read_bytes())["metrics"]
    first,last = m["first_present"],m["last_present"]
    app,host,_ = BUNDLE["read_capture"](folder/"cadence.bin.gz")
    deliveries = [(f,t) for f,t,ok,*_ in host if first<=f<=last and ok]
    full_times = [t for _,t in deliveries]
    data = raw(folder/"binding-audit.bin.gz")
    records = list(decode(data,capped_prefix=True))
    _,_,attempted,cap = HEADER.unpack_from(data)
    if attempted > cap:
        # Admission reserves its index just after the end timestamp. On a cap, the last retained
        # endpoint for a thread bounds that thread's usable coverage. Exclude boundary intervals.
        start = min(r[0] for r in records)
        ends = {}
        for r in records:
            ends[r[6]] = max(r[1],ends.get(r[6],0))
        stop = min(ends.values())
        deliveries = [(f,t) for f,t in deliveries if start<=t<=stop]
    times = [t for _,t in deliveries]
    if len(times)<2: raise ValueError("Too few fully covered delivery intervals")
    durations = [b-a for a,b in zip(times,times[1:])]
    worst = set(sorted(range(1,len(times)),key=lambda i:-durations[i-1])[:math.ceil(len(durations)*.01)])
    wait_data = raw(folder/"waits.bin.gz")
    app_rows = [r for r in app if first<=r[0]<=last]
    WAITS["score"](wait_data,app_rows,host)
    fences = {r[0]:r[5] for r in WAITS["ROW"].iter_unpack(wait_data[WAITS["HEADER"].size:]) if r[2]==5}
    bins = defaultdict(lambda: [0,0,0])
    programs = defaultdict(lambda: [0,0])
    address_outcomes = Counter()
    address_changes = Counter()
    cpu_materials = Counter()
    joins = Counter()
    profile,symbol,_ = BUNDLE["point_rows"](folder/"replay.profile.gz", HERE/"ocarina-binding-audit.exe")
    owner_tids = {tid for t,_,tid,_ in profile if times[0]<=t<=times[-1]}
    if not owner_tids: raise ValueError("No matching replay-owner thread samples")
    stages = ("named_table_prepare","named_table_install","resource_declare","bind_resources","prepare_draw_ex")
    owner_paths = defaultdict(Counter)
    owner_groups = defaultdict(Counter)
    for t,_,tid,stack in profile:
        i = bisect_left(times,t)
        if not 0<i<len(times): continue
        chain = [symbol(pc) for pc in stack]
        family = next((s for s in stages if s in chain), None)
        if family is None:
            family = "remaining replay" if "vk_exec_record" in chain else "outside replay or unresolved"
        for scope in (("whole","slowest 1%") if i in worst else ("whole",)):
            owner_groups[scope][family] += 1
            if family in ("remaining replay","outside replay or unresolved"):
                owner_paths[scope][" <- ".join(chain[:5]) or "unresolved"] += 1
    for begin,end,scene,ordinal,program,frame,tid,site,flags,subject,result in records:
        stop = bisect_left(times,end)
        if not 0<stop<len(times) or begin<times[0]: continue
        if tid not in owner_tids:
            joins["other context thread"] += 1
            continue
        if not scene or not ordinal: joins["missing operation position"] += 1
        joins["owner samples"] += 1
        if site == 1 and flags & 1 and not flags & 6 and flags & 64 and result == 0:
            equal = flags & 0xf80 == 0xf80
            address_outcomes["equal" if equal else "changed"] += 1
            if equal and not flags & 8: address_outcomes["equal_without_prior_direct_exact"] += 1
            if not equal:
                difference = [name for i,name in enumerate(("view or image","holder","registration","resolved range","authored range"),7)
                              if not flags & (1<<i)]
                address_changes[" + ".join(difference)] += 1
        if site == 2: cpu_materials[category(site,flags,result)] += 1
        fence = fences.get(deliveries[stop][0])
        if fence == scene: joins["same fence as next completed presentation"] += 1
        if begin < times[stop-1]: joins["spans a delivery boundary"] += 1
        label = category(site,flags,result)
        entry = bins[site,label]
        member = programs[site,program,label]
        member[0] += 1
        member[1] += end-begin
        entry[0] += 1
        entry[1] += end-begin
        # Intersect durations, so a long call straddling two intervals cannot be charged to both.
        first_interval = max(1,bisect_left(times,begin))
        for i in range(first_interval,stop+1):
            if i in worst: entry[2] += max(0,min(end,times[i])-max(begin,times[i-1]))
    if set(site for site,_ in bins) != {0,1,2}: raise ValueError("Missing route coverage for a sampled site")
    summary = {}
    for site,name in enumerate(NAMES):
        rows = sorted(((label,n) for (s,label),n in bins.items() if s==site),key=lambda p:-p[1][1])
        summary[name] = {label:dict(samples=n, estimated_ms_per_delivery=round(ns*RATES[site]/len(durations)/1e6,3),
            estimated_ms_per_worst_interval=round(tail*RATES[site]/len(worst)/1e6,3)) for label,(n,ns,tail) in rows}
    ranked = {}
    for site,name in enumerate(NAMES):
        ordered = sorted(((p,c,n) for (s,p,c),n in programs.items() if s==site),key=lambda x:-x[2][1])
        ranked[name] = [dict(program=p,category=c,samples=n, estimated_ms_per_delivery=round(ns*RATES[site]/len(durations)/1e6,3))
                        for p,c,(n,ns) in ordered[:5]]
    coverage = dict(attempted=attempted,stored=len(records),capacity=cap,full_delivery_intervals=len(full_times)-1,
                    covered_delivery_intervals=len(durations),first_frame=deliveries[0][0],last_frame=deliveries[-1][0],
                    covered_seconds=round((times[-1]-times[0])/1e9,3),full_seconds=round((full_times[-1]-full_times[0])/1e9,3))
    return dict(coverage=coverage,delivery_intervals=len(durations),slowest_intervals=len(worst),joins=joins,by_site=summary,top_programs=ranked,
                address_outcomes=address_outcomes,address_changes=address_changes,direct_texture_outcomes=cpu_materials,
                owner_stack_samples=dict(owner_groups),top_residual_stacks={k:v.most_common(6) for k,v in owner_paths.items()},
                interpretation="Randomized samples. Nested sites overlap. A coincident event or equal output alone cannot authorize a skip.")
