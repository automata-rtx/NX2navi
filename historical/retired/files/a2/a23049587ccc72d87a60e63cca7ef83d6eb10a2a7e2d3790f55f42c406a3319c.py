"""Read completed ordinary runs only. No launches, active-log polling, or source mutations."""
from pathlib import Path
import argparse,csv,gzip,json,math,re,sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parents[2]/'tools'))
from frame_capture import read_frames

MAT=re.compile(r'perf: frame (\d+): material reuse hashes (\d+) \(([\d.]+) MiB, ([\d.]+) ms CPU\), lookups (\d+), copy hits (\d+) \(([\d.]+) MiB source, ([\d.]+) ms CPU recording\), avoided decode ([\d.]+) M texels, collisions (\d+)')
MKEY=('hashes','hash_mib','hash_cpu_ms','lookups','hits','copied_source_mib','copy_record_cpu_ms','avoided_decode_mtexels','collisions')
REC=re.compile(r'perf: frame (\d+): resource reclaim checks (\d+), inspected (\d+), scheduled ([\d.]+) MiB, waiting for allocator (\d+), pending ([\d.]+) MiB, CPU ([\d.]+) ms, commit deficit ([\d.]+) MiB')
RKEY=('checks','inspected','scheduled_mib','waiting_checks','pending_mib','cpu_ms','commit_deficit_mib')
MEM=re.compile(r'perf: frame (\d+): released textures kept (\d+) \(([\d.]+) MiB of own memory\)')
ASTC=re.compile(r'vk: ASTC: (\d+) regions, ([\d.]+) M texels decoded on the GPU so far; shared scratch (\d+) MiB, made (\d+) times, reused (\d+); decoder dispatches (\d+)')
METRICS=('average_fps','median_fps','p5_low_fps','p1_low_fps','p0_1_low_fps')

def read(p):
    with (gzip.open(p,'rt',errors='replace') if p.suffix=='.gz' else p.open(errors='replace')) as f:return f.read()
def load(p):return json.loads(read(p)) if p.exists() else {}
def table(p):return list(csv.DictReader((s for s in read(p).splitlines() if not s.startswith('#')),delimiter='\t'))
def number(v):
    try:return float(v) if '.' in v else int(v)
    except ValueError:return v

def intervals(pattern,keys,text):
    out=[];previous=0
    for m in pattern.finditer(text):
        end=int(m[1]);v=dict(zip(keys,map(number,m.groups()[1:])));v.update(start_frame=previous+1,end_frame=end)
        out.append(v);previous=end
    return out

def observer_intervals(text):
    rows=[{k:int(v)for k,v in re.findall(r'(\w+)=(\d+)',line)}for line in text.splitlines()if 'resource-observer frame='in line]
    material=[];reclaim=[];previous=None
    for r in rows:
        if previous is None:previous=r;continue
        if r['frame']<=previous['frame']:raise ValueError('Nonmonotonic resource-observer counters')
        delta={k:r[k]-previous[k]for k in r if k not in ('pending_bytes','commit_deficit_bytes')}
        geometry={'start_frame':previous['frame']+1,'end_frame':r['frame']}
        material.append(dict(geometry,hashes=delta['hashes'],hash_mib=delta['hash_bytes']/2**20,hash_cpu_ms=delta['hash_ns']/1e6,
            lookups=delta['lookups'],hits=delta['hits'],copied_source_mib=delta['copied_bytes']/2**20,
            copy_record_cpu_ms=delta['copy_ns']/1e6,avoided_decode_mtexels=delta['avoided_texels']/1e6,collisions=delta['collisions']))
        reclaim.append(dict(geometry,checks=delta['reclaim_checks'],inspected=delta['inspected'],scheduled_mib=delta['scheduled_bytes']/2**20,
            waiting_checks=delta['pending_checks'],pending_mib=r['pending_bytes']/2**20,cpu_ms=delta['reclaim_ns']/1e6,
            commit_deficit_mib=r['commit_deficit_bytes']/2**20))
        previous=r
    return material,reclaim

def aggregate(records,lo,hi,kind):
    # Logs use frame counters rounded down to60. Only complete summary buckets are retained for route comparisons.
    rows=[r for r in records if (lo is None or r['start_frame']>=lo) and (hi is None or r['end_frame']<=hi)]
    if not rows:return {'available':False,'reason':'No complete counter intervals in this window'}
    gauges={'pending_mib','commit_deficit_mib'}
    keys=MKEY if kind=='material'else RKEY
    totals={k:sum(r[k]for r in rows)for k in keys if k not in gauges}
    covered=sum(r['end_frame']-r['start_frame']+1 for r in rows)
    totals.update(available=True,summary_intervals=len(rows),covered_frame_count=covered,
        coverage_frames=[rows[0]['start_frame'],rows[-1]['end_frame']],
        boundary_note='Complete rounded60-frame summary buckets; not exact marker-to-marker counters')
    if kind=='material':
        totals['hit_percent_of_lookups']=100*totals['hits']/totals['lookups']if totals['lookups']else None
        totals['hash_plus_copy_record_ms_per_frame']=(totals['hash_cpu_ms']+totals['copy_record_cpu_ms'])/covered
        totals['hash_cpu_ms_per_frame']=totals['hash_cpu_ms']/covered
        totals['hash_throughput_gb_per_s']=totals['hash_mib']*2**20/totals['hash_cpu_ms']/1e6 if totals['hash_cpu_ms']else None
        totals['copy_record_us_per_hit']=totals['copy_record_cpu_ms']*1000/totals['hits']if totals['hits']else None
    else:
        totals['cpu_ms_per_frame']=totals['cpu_ms']/covered
        for k in gauges:totals[k+'_peak']=max(r[k]for r in rows);totals[k+'_last']=rows[-1][k]
    return totals

def snapshots(folder):
    out=[]
    for p in folder.glob('snapshot-*.json'):
        s=load(p);f=folder/'control'/('resources-'+str(s.get('id'))+'.tsv.gz')
        if not f.exists():f=f.with_suffix('')
        if f.exists():
            rows=table(f)
            if rows:out.append({'label':p.stem,'frame':s.get('frame'),'area':s.get('area'),**{k:number(v)for k,v in rows[-1].items()}})
    out.sort(key=lambda r:r['frame'])
    keys=('vram_used','vram_budget','process_commit_mb','system_commit_mb','commit_limit_mb','released_bytes','retiring_bytes','images')
    return {'samples':out,'sampled_peak':{k:max(r[k]for r in out if k in r)for k in keys if any(k in r for r in out)},
        'end':out[-1]if out else None,'scope':'Resource snapshots, not continuously measured peak memory'}

def decode_counts(text):
    keys=('regions','mtexels','scratch_mib','scratch_made','scratch_reused','dispatches')
    rows=[dict(zip(keys,map(number,m.groups())),position=m.start())for m in ASTC.finditer(text)]
    if not rows:return {'available':False}
    out={'available':True,'last_session_logged':{k:v for k,v in rows[-1].items()if k!='position'},
         'scope':'Cumulative periodic logs; bounded route totals, not GPU execution time'}
    start=re.search(r'(?:area-diag:.*?movement-start frame|segment: \'movement-start\' starts at frame)',text)
    end=re.search(r'(?:area-diag:.*?movement-end frame|segment: \'movement-end\' starts at frame)',text)
    if start and end:
        before=[r for r in rows if r['position']<start.start()]
        inside=[r for r in rows if start.start()<r['position']<end.start()]
        after=[r for r in rows if r['position']>end.start()]
        lower={k:inside[-1][k]-inside[0][k]for k in ('regions','mtexels','dispatches')}if len(inside)>=2 else None
        upper={k:after[0][k]-before[-1][k]for k in ('regions','mtexels','dispatches')}if before and after else None
        out['route_lower_bound']=lower;out['route_upper_bound']=upper
        if not after and before:
            out['route_region_upper_bound_from_log_cadence']=((rows[-1]['regions']//1024+1)*1024-1)-before[-1]['regions']
            out['cadence_bound_basis']='vk_astc.c logs each 1024-region boundary. Complete game log and no counter reset assumed; texels have no equivalent bound.'
        out['route_note']='Lower: first to last counter inside markers. Upper: last before start to first after end; no upper bound when end counter missing.'
    return out

def analyze(folder):
    logpath=folder/'game.log.gz'
    if not logpath.exists():raise ValueError('Run not completed/compressed; refusing to read active log: '+str(folder))
    tour=(folder/'analysis.json').exists();d=load(folder/('analysis.json'if tour else 'run.json'))
    if not d:raise ValueError('No completed analysis record: '+str(folder))
    text=read(logpath);build=load(folder/'build.json') if tour else d
    frames=list(read_frames(folder/'frames.bin'));byid={f.frame:f for f in frames}
    windows={};metrics={}
    if tour:
        marks=d['markers'];lo=marks['movement-start']['frame']+1;hi=marks['movement-end']['frame']
        start_us=marks['movement-start']['world_us'];opening=[f.frame for f in frames if lo<=f.frame<=hi and f.world_us<=start_us+10_000_000]
        windows={'route':(lo,hi),'walk':(lo,marks['walk-end']['frame']),'opening10':(lo,max(opening))}
        metrics={('route'if k=='whole'else k):v for k,v in d.get('compact',{}).items()if isinstance(v,dict)and 'average_fps'in v}
    else:
        scene=d.get('scene','kakariko');bounds={'kokiri':(1,8),'field':(24,32),'kakariko':(5,20)}[scene]
        markers={n:int(f)for n,f in re.findall(r"segment: '(movement-start|movement-end)' starts at frame (\d+)",text)}
        if 'movement-start'in markers and 'movement-end'in markers:windows['route']=(markers['movement-start']+1,markers['movement-end'])
        for name,start,end in [('stress',bounds[0],bounds[1]),('walk',5,20),('opening10',5,15)]:
            f=[x.frame for x in frames if start*1e6<x.world_us<=end*1e6]
            if f and name in d:windows[name]=(min(f),max(f))
        metrics={k:d[k]for k in windows if k in d}
    observer='resource-observer frame='in text
    mat,rec=observer_intervals(text)if observer else(intervals(MAT,MKEY,text),intervals(REC,RKEY,text))
    performance={'session_logged':{'material':aggregate(mat,None,None,'material'),'reclaim':aggregate(rec,None,None,'reclaim')}}
    for name,(lo,hi)in windows.items():
        performance[name]={'material':aggregate(mat,lo,hi,'material'),'reclaim':aggregate(rec,lo,hi,'reclaim')}
        if observer:
            for kind,rows in [('material',mat),('reclaim',rec)]:
                overlap=[r for r in rows if r['start_frame']<=hi and r['end_frame']>=lo]
                performance[name][kind+'_outer']=aggregate(overlap,None,None,kind)
            performance[name]['bracket_note']='Inner complete intervals undercount exact route work. Outer overlapping intervals overcount it. Ratios/per-frame costs are not mathematical bounds.'
    events={}
    dumps=sorted((folder/'timing').glob('*/events.tsv.gz'))if tour else []
    for f in dumps:
        rs=table(f)
        for name,(lo,hi)in windows.items():
            if name in events or not rs or int(rs[0]['frame'])>=lo or int(rs[-1]['frame'])<hi:continue
            counts={};reasons={};us=0
            for r in rs:
                if lo<=int(r['frame'])<=hi:
                    counts[r['event']]=counts.get(r['event'],0)+1;us+=int(r['us'])
                    if r['event']=='drop':reasons[r['detail']]=reasons.get(r['detail'],0)+1
            events[name]={'events':counts,'drop_reasons':reasons,'upload_cpu_ms':us/1000,'frames':hi-lo+1,'upload_cpu_ms_per_frame':us/1000/(hi-lo+1)}
    rel=[(int(m[1]),int(m[2]),float(m[3]))for m in MEM.finditer(text)]
    memory=snapshots(folder);memory['logged_released_peak_mib']=max((r[2]for r in rel),default=None)
    checkpoint=load(folder.parent.parent/'checkpoint.json');embedded=build.get('version');version=embedded
    if embedded is None:
        label=re.search(r'version: 2NX2Navi (.*?), game ',text)
        if label:version=embedded=label[1]
    exe_hash=build.get('sha256',build.get('exe_sha256'));provenance=None
    if checkpoint.get('label_only_difference') and exe_hash in checkpoint.get('expected_executables',{}).values():
        version=checkpoint['label'];provenance={'commit':checkpoint['commit'],'record':str(folder.parent.parent/'checkpoint.json'),'note':checkpoint['note']}
    route_lo,route_hi=windows.get('route',(0,-1))
    return {'folder':str(folder),'kind':'tour'if tour else 'fresh',
        'version':version,'embedded_version':embedded,'provenance':provenance,
        'production_sha256':build.get('normal_sha256',build.get('production_sha256')),
        'exe_sha256':build.get('sha256',build.get('exe_sha256')),
        'route_integrity_passed':d.get('route_integrity_passed'),'comparable_fully_warm':d.get('comparable_fully_warm'),
        'startup_terminal_status':d.get('startup_terminal_status'),'errors':d.get('errors',[]),
        'identity_observer_present':(folder/'texture_identity.tsv.gz').exists()or(folder/'texture_identity.tsv').exists(),
        'settings':d.get('identity',{}).get('settings',d.get('settings')),'windows':windows,'metrics':metrics,
        'route_evidence':{'camera':d.get('camera'),'markers':d.get('markers'),'recording_integrity_passed':d.get('recording_integrity_passed'),
            'compact_frames_contiguous':all(b.frame==a.frame+1 and b.world_us>=a.world_us for a,b in zip(frames,frames[1:])),
            'route_frame_count_matches':route_hi>=route_lo and sum(route_lo<=f.frame<=route_hi for f in frames)==route_hi-route_lo+1,
            'start_day_delta_seconds':d.get('start_day_delta_seconds'),'turn_degrees':d.get('turn_degrees'),
            'route_sha256':d.get('route_sha256'),'save_sha256':d.get('save_sha256'),'overlaps':d.get('overlaps')},
        'counter_windows':performance,'texture_events':events,'memory':memory,'astc_decode':decode_counts(text),
        'counter_availability':{'material':bool(mat),'reclaim':bool(rec),'isolated_cumulative_observer':observer,'note':'Absent counters cannot establish hit coverage or net savings; tracing may be disabled'},
        'fatal_log_matches':re.findall(r'VK_ERROR_DEVICE_LOST|FATAL:|EXCEPTION_ACCESS_VIOLATION',text),
        'note':'Hash/copy recording counters are costs, not net savings. Avoided decode texels are work counters, not GPU milliseconds. Upload CPU includes hash and copy recording; do not add them twice.'}

def main():
    p=argparse.ArgumentParser();p.add_argument('--baseline',type=Path);p.add_argument('--candidate',type=Path,required=True);p.add_argument('--output',type=Path,default=HERE/'next-comparison.json');a=p.parse_args()
    c=analyze(a.candidate);b=analyze(a.baseline)if a.baseline else None
    warnings=[];deltas={}
    if b:
        if b['kind']!=c['kind']:warnings.append('Different instrumentation families: do not treat as matched comparison')
        if b['counter_availability']['isolated_cumulative_observer']!=c['counter_availability']['isolated_cumulative_observer']:warnings.append('Counter observer enabled on only one capture; frame metrics are exploratory, not matched instrumentation')
        if b['identity_observer_present']or c['identity_observer_present']:warnings.append('Identity observer overhead: not an ordinary comparison')
        effective=lambda r:{k:v for k,v in (r['settings']or{}).items()if k not in ('FRAME_CAPTURE','FLIGHT_DIR')}
        if effective(b)!=effective(c):warnings.append('Settings records differ beyond recorder output paths; inspect effective settings before comparison')
        for name in b['metrics'].keys()&c['metrics'].keys():
            deltas[name]={k:100*(c['metrics'][name][k]/b['metrics'][name][k]-1)for k in METRICS if k in b['metrics'][name]and k in c['metrics'][name]}
    if not c['route_integrity_passed']or(b and not b['route_integrity_passed']):warnings.append('Route integrity not established')
    if not c['comparable_fully_warm']or(b and not b['comparable_fully_warm']):warnings.append('Exploratory routes: startup not fully warm')
    if not c['counter_availability']['material']:warnings.append('Candidate material/reclaim counter logs absent; hit coverage and net cost attribution unavailable')
    out={'baseline':b,'candidate':c,'metric_change_percent':deltas,'warnings':warnings}
    a.output.write_text(json.dumps(out,indent=2));lines=[]
    for label,r in [('baseline',b),('candidate',c)]:
        if not r:continue
        lines.append(f"{label}: {r['version']} | {r['folder']}")
        for name,v in r['metrics'].items():lines.append(f"  {name}: "+', '.join(f'{k}={v[k]:.2f}'for k in METRICS if k in v))
        for name,v in r['counter_windows'].items():
            m=v['material'];q=v['reclaim']
            if m['available']:lines.append(f"  {name} counters: {m['hits']}/{m['lookups']} material hits ({m['hit_percent_of_lookups']}%), hash={m['hash_cpu_ms']:.3f}ms, copy record={m['copy_record_cpu_ms']:.3f}ms, avoided={m['avoided_decode_mtexels']:.2f}M texels")
            if q['available']:lines.append(f"  {name} reclaim: CPU={q['cpu_ms']:.3f}ms, inspected={q['inspected']}, scheduled={q['scheduled_mib']:.2f}MiB, pending peak={q['pending_mib_peak']:.2f}MiB")
        lines.append('  Memory sampled peaks: '+json.dumps(r['memory']['sampled_peak']))
    lines.extend('WARNING: '+x for x in warnings);a.output.with_suffix('.txt').write_text('\n'.join(lines)+'\n');print('\n'.join(lines))

if __name__=='__main__':main()
