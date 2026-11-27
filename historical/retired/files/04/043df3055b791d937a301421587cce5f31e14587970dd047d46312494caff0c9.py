"""Summarize interval material counters without treating them as frame-time savings."""
from pathlib import Path
import gzip, json, re, sys

base = Path(__file__).resolve().parent
scene = 'kokiri' if '--kokiri' in sys.argv else 'field'
rows = []
for name in [s for s in sys.argv[1:] if not s.startswith('--')]:
    folder = base / name / f'runs/candidate-01-{scene}'
    lines = gzip.open(folder/'game.log.gz', 'rt', errors='replace').read().splitlines()
    intervals = []
    frame = 0
    for line in lines:
        if m := re.search(r'perf: frame (\d+): material reuse', line):
            frame = int(m[1])
        if not line.startswith('[host] tex-material:'):
            continue
        pairs = {}
        for key in ('physical', 'live', 'retained', 'providers', 'dropped', 'pending'):
            if m := re.search(r'\b'+key+r' ([\d.]+) MiB', line):
                pairs[key+'_mib'] = float(m[1])
        for key in ('evicted','restored'):
            if m := re.search(r'\b'+key+r' (\d+) ([\d.]+) MiB', line):
                pairs[key+'_count'] = int(m[1])
                pairs[key+'_mib'] = float(m[2])
        intervals.append(dict(frame=frame, **pairs))
    result = dict(name=name, scene=scene, scope='Whole diagnostic including loading; counters per log interval, not frame cost.',
        interval_count=len(intervals),
        total_evicted=sum(r['evicted_count'] for r in intervals),
        total_restored=sum(r['restored_count'] for r in intervals),
        total_evicted_mib=sum(r['evicted_mib'] for r in intervals),
        total_restored_mib=sum(r['restored_mib'] for r in intervals),
        max_providers_mib=max((r['providers_mib'] for r in intervals),default=0),
        provider_drop_mib=sum(r.get('dropped_mib',0) for r in intervals),
        pressure_transitions=[s for s in lines if s.startswith('[host] vk: system commit ')],
        intervals=intervals)
    (folder/'material-pressure.json').write_text(json.dumps(result,indent=2)+'\n')
    rows.append({k:v for k,v in result.items() if k not in ('intervals','pressure_transitions')})
print(json.dumps(rows,indent=2))
