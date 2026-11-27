"""Consolidate completed separation experiments. Never launches the game."""
from pathlib import Path
import gzip,json,re,statistics
from compare_next import analyze,METRICS

HERE=Path(__file__).resolve().parent
ROOT=HERE.parent
PATHS={
 'fresh':{'NEXT3':'next4-workflow/runs/baseline-01-kakariko','NEXT4':'next4-workflow/runs/candidate-01-kakariko','NEXT5':'next5-workflow/runs/candidate-01-kakariko'},
 'tour':{'NEXT3':'next4-workflow/tour-runs/baseline-01-three-areas','NEXT4':'next-counters-4/tour-runs/candidate-01-three-areas','NEXT5':'next-counters-5/tour-runs/candidate-01-three-areas'}}
out={'runs':{},'limitations':[
 'Single exploratory run per version and condition, not repeatability evidence. Every launch reported partial-residency startup; none is accepted as a fully warmed benchmark.',
 'DLSS Performance, no FG, unlimited FPS, one-frame-ahead off. NEXT3 is the retained checkpoint; NEXT4 and NEXT5 are not promoted.',
 'NEXT4 and NEXT5 tours contain diagnostic counters. NEXT4 also had two game-window screenshots before the measured movement, not during it.',
 'Early snapshot copy/hash moved ahead of the upload timer in NEXT4/NEXT5. Lower upload time alone is not a net preparation saving. Snapshot copy time is not independently measured.',
 'Observer intervals bracket the route, so deltas include adjacent frames. Counter rates are not exact route rates. Resident CLEAN checks bypass these hit counters.',
 'Periodic memory samples are not continuous peaks. Higher discard counts do not prove memory pressure caused poorer lows.',
 'No full Vulkan-validation or whole-game correctness claim; mixed CPU/GPU authority remains outside the new immutable CPU-sampled path.',
 '0.1% lows in a short route depend on very few frames.'
]}
lines=['NEXT - 5 separation experiment; NEXT - 3 checkpoint retained.','FPS order: average / median / 5% low / 1% low / 0.1% low.']
for kind,paths in PATHS.items():
 out['runs'][kind]={};lines.append('\n'+kind)
 for version,relative in paths.items():
  folder=ROOT/relative;r=analyze(folder)
  r['note']='Early snapshot/hash costs are outside the NEXT4/NEXT5 upload timer; do not interpret lower upload time as total CPU savings.'
  with gzip.open(folder/'game.log.gz','rt',errors='replace')as f:log=f.read()
  lo,hi=r['windows']['route']
  rows=[{k:int(v)for k,v in re.findall(r'(\w+)=(\d+)',s)}for s in log.splitlines()if 'resource-observer frame='in s]
  if rows:
   before=max((x for x in rows if x['frame']<lo),key=lambda x:x['frame'])
   after=min((x for x in rows if x['frame']>=hi),key=lambda x:x['frame'])
   gauges={'resident_bytes','live_bytes','retained_bytes','pending_bytes','commit_deficit_bytes'}
   delta={k:after[k]-before[k]for k in after if k not in gauges}
   r['outer_observer']={'frames':[before['frame'],after['frame']],'delta':delta,'end_gauges':{k:after[k]for k in gauges},'hash_ms_per_frame':delta['hash_ns']/1e6/delta['frame']}
  mem=[]
  for s in log.splitlines():
   m=re.search(r'perf: frame (\d+):.*gpu avg',s)
   if m and lo<=int(m[1])<=hi:mem.append(s)
  r['route_gpu_memory_log_samples']=mem
  out['runs'][kind][version]=r
  for window in ('route','opening10'):
   if window in r['metrics']:lines.append(version+' '+window+': '+' / '.join(f'{r["metrics"][window][k]:.2f}'for k in METRICS))
  if rows:lines.append(version+' observer: '+json.dumps(r['outer_observer']))
  if r['texture_events']:lines.append(version+' route uploads: '+json.dumps(r['texture_events'].get('route',{})))
lines.extend(['\nLimitations:']+out['limitations'])
(HERE/'next5-results.json').write_text(json.dumps(out,indent=2))
(HERE/'next5-results.txt').write_text('\n'.join(lines)+'\n')
print('\n'.join(lines))
for v,r in out['runs']['tour'].items():
 print(v,'memory samples:',r['route_gpu_memory_log_samples'][:2])
