"""Correlate diagnostic staged-content fingerprints; does not assert lifetime-safe reuse."""
import argparse,collections,csv,gzip,json,pathlib

def analyze(path, first=None, last=None, resident_events=False):
    opener=gzip.open if path.suffix=='.gz' else open
    with opener(path,'rt') as f:
        rows=list(csv.DictReader((s for s in f if not s.startswith('#')),delimiter='\t'))
    pending=collections.defaultdict(list);matches=[];coverage=collections.Counter();counts=collections.Counter()
    resident={};resident_matches=[]
    totals=collections.Counter();previous_sequence=0;gaps=0
    for r in rows:
        frame=int(r['frame']);seq=int(r['sequence']);gaps+=seq!=previous_sequence+1;previous_sequence=seq
        inside=(first is None or frame>=first) and (last is None or frame<=last)
        entry=int(r['entry'])
        if resident_events:
            if r['event'] in ('drop','invalidate'):resident.pop(entry,None)
            elif r['event'] in ('release','takeback') and entry in resident:
                resident[entry]['released']=r['event']=='release'
            elif r['event'] in ('up','reup'):resident.pop(entry,None)
        if inside:
            counts[r['event']]+=1
            if r['event'] in ('up','reup'):
                coverage[r['status']]+=1
                totals['upload_cpu_us_including_identity']+=int(r['upload_including_identity_us'])
                totals['identity_cpu_us']+=int(r['identity_cpu_us'])
                totals['upload_cpu_us_without_identity']+=int(r['upload_without_identity_us'])
                totals['hashed_bytes']+=int(r['hashed_bytes'])
        if r['valid']!='1':continue
        k=(r['sha256'],r['vk_format'])
        if r['event']=='drop':pending[k].append(r)
        elif r['event'] in ('up','reup'):
            if resident_events:
                prior=[v for i,v in resident.items() if i!=entry and v['key']==k]
                if prior and inside:
                    old=max(prior,key=lambda x:int(x['row']['sequence']))
                    resident_matches.append({'prior_entry':int(old['row']['entry']),'upload_entry':entry,
                        'upload_frame':frame,'same_address':old['row']['addr']==r['addr'],
                        'prior_released':old['released'],'old_allocation_bytes':int(old['row']['allocation_bytes']),
                        'upload_cpu_us_without_identity':int(r['upload_without_identity_us'])})
                resident[entry]={'row':r,'key':k,'released':False}
            if not pending[k]:continue
            # One-to-one nearest predecessor: do not credit one old image for unlimited new uploads.
            d=pending[k].pop()
            if inside:
                matches.append({'drop_frame':int(d['frame']),'upload_frame':frame,'gap_frames':frame-int(d['frame']),
                    'drop_entry':int(d['entry']),'upload_entry':int(r['entry']),
                    'same_address':d['addr']==r['addr'],'same_full_key':d['key_hash']==r['key_hash'],
                    'drop_reason':int(d['detail']),'old_allocation_bytes':int(d['allocation_bytes']),
                    'uploaded_source_bytes':int(r['hashed_bytes']),'upload_cpu_us_without_identity':int(r['upload_without_identity_us']),
                    'identity_cpu_us':int(r['identity_cpu_us']),'sha256':r['sha256'],'format':r['format'],
                    'width':int(r['width']),'height':int(r['height']),'event':r['event']})
    groups={}
    for name,cohort in [('all_matches',matches),('pressure_matches',[r for r in matches if r['drop_reason'] in (3,6)]),
                         ('relocated_pressure_matches',[r for r in matches if r['drop_reason'] in (3,6) and not r['same_address']])]:
        gaps_sorted=sorted(r['gap_frames'] for r in cohort)
        groups[name]={'count':len(cohort),'same_address':sum(r['same_address'] for r in cohort),
            'sum_old_allocation_bytes':sum(r['old_allocation_bytes'] for r in cohort),
            'sum_uploaded_source_bytes':sum(r['uploaded_source_bytes'] for r in cohort),
            'sum_upload_cpu_us_without_identity':sum(r['upload_cpu_us_without_identity'] for r in cohort),
            'gap_frames_percentiles':{str(p):gaps_sorted[min(len(gaps_sorted)-1,int((len(gaps_sorted)-1)*p))] if gaps_sorted else None for p in [0,.5,.9,1]}}
    return {'input':str(path),'frame_window_inclusive':[first,last],'sequence_discontinuities':gaps,
        'events':dict(counts),'upload_coverage_status':dict(coverage),'upload_totals':dict(totals),'groups':groups,
        'matches':matches,'prior_resident_analysis_enabled':resident_events,'prior_resident_matches':resident_matches,
        'limitations':[
            'Fingerprint describes complete source bytes actually staged for an image, not current guest-memory contents.',
            'Compatible identical source content is potential reuse; alias, synchronization, lifetime and budget safety still require validation.',
            'Invalid/partial/GPU-written coverage is explicitly excluded; missing matches do not prove lack of reuse outside coverage.',
            'Upload CPU minus measured identity work still includes diagnostic effects; this is not a clean benchmark.',
            'Summed allocation bytes count repeated lifetime events, not simultaneous or physical memory saved.']}

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('input',type=pathlib.Path);p.add_argument('--first',type=int);p.add_argument('--last',type=int);p.add_argument('--output',type=pathlib.Path)
    p.add_argument('--resident-events',action='store_true',help='Only for observer v2 or later with content invalidation events')
    a=p.parse_args();out=analyze(a.input,a.first,a.last,a.resident_events);s=json.dumps(out,indent=2)
    if a.output:a.output.write_text(s)
    else:print(s)
