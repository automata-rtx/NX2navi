import csv,gzip,json,pathlib,collections,statistics
BASE=pathlib.Path(__file__).resolve().parents[1]
def pct(v,p):
    v=sorted(v)
    return v[min(len(v)-1,int((len(v)-1)*p))] if v else None
def sig(r):return tuple(r[k] for k in ('addr','format','width','height','layers'))
def analyze(name):
    d=BASE/'tour-runs'/name
    meta=json.loads((d/'analysis.json').read_text())
    first=meta['markers']['movement-start']['frame'];last=meta['markers']['movement-end']['frame']
    f=next(d.rglob('events.tsv.gz'))
    with gzip.open(f,'rt') as h:
        header=next(h).strip();rows=list(csv.DictReader(h,delimiter='\t'))
    ff=next(d.rglob('frames.tsv.gz'))
    with gzip.open(ff,'rt') as h:
        frames={int(r['frame']):r for r in csv.DictReader((s for s in h if not s.startswith('#')),delimiter='\t')}
    for i,r in enumerate(rows):r.update(i=i,frame=int(r['frame']),us=int(r['us']))
    pending={};pairs=[];newpair={};allpressure=[];unpaired=[]
    for r in rows:
        k=sig(r)
        if r['event']=='drop':
            if k in pending:unpaired.append(pending.pop(k))
            newpair.pop(k,None)
            if r['detail'] in ('under commit pressure','idle, under commit pressure'):
                pending[k]=r;allpressure.append(r)
        elif r['event']=='new':
            newpair.pop(k,None)
            if k in pending:
                drop=pending.pop(k)
                p={'drop':drop,'new':r,'up':None,'frames':r['frame']-drop['frame']}
                if r['frame'] in frames and drop['frame'] in frames:p['ms']=float(frames[r['frame']]['t_ms'])-float(frames[drop['frame']]['t_ms'])
                pairs.append(p);newpair[k]=p
        elif r['event']=='up' and k in newpair:
            p=newpair.pop(k)
            p['up']=r
    out={'run':name,'event_header':header,'route_frames':[first+1,last], 'limitations':['Signature is address/format/width/height/layers, not full TexKey or content identity. Matches are candidate recreation, not proven unchanged content.','Events have no allocated bytes/mips, memory generation, GPU conversion timing or causal critical-path attribution. Upload us measures CPU upload work only.','Event ring retains only suffix of multi-area session; loading/tour phases before suffix cannot be quantified.']}
    for label,lo,hi in [('retained_suffix',rows[0]['frame']+1,rows[-1]['frame']),('scored_route',first+1,last),('before_route_suffix',rows[0]['frame']+1,first)]:
        rr=[r for r in rows if lo<=r['frame']<=hi]
        dd=[r for r in allpressure if lo<=r['frame']<=hi]
        pp=[p for p in pairs if lo<=p['drop']['frame']<=hi]
        nn=[p for p in pairs if lo<=p['new']['frame']<=hi]
        uu=[p for p in pairs if p['up'] and lo<=p['up']['frame']<=hi]
        out[label]={'frames':[lo,hi],'events':dict(collections.Counter(r['event'] for r in rr)), 'pressure_drops':len(dd),'matched_drop_to_new':len(pp),'matched_new':len(nn),'matched_uploads':len(uu),'matched_upload_cpu_ms':sum(p['up']['us'] for p in uu)/1000,'all_upload_cpu_ms':sum(r['us'] for r in rr)/1000,'recreation_frames_percentiles':{str(p):pct([v['frames'] for v in pp],p) for p in [0,.5,.9,.99,1]},'recreation_ms_percentiles':{str(p):pct([v['ms'] for v in pp if 'ms'in v],p) for p in [0,.5,.9,.99,1]},'matched_within_frames':{str(n):sum(p['frames']<=n for p in pp) for n in [0,1,2,5,30,60,120,600]},'pressure_drop_classes':dict(collections.Counter(r['flags'] for r in dd)),'matched_classes':dict(collections.Counter(p['drop']['flags'] for p in pp))}
        groups=collections.defaultdict(list)
        for p in nn:groups[sig(p['new'])].append(p)
        out[label]['top_recreated']=[{'signature':k,'count':len(v),'gap_frames_median':statistics.median(p['frames'] for p in v),'upload_cpu_ms':sum(p['up']['us'] for p in v if p['up'])/1000,'flags':v[0]['drop']['flags']} for k,v in sorted(groups.items(),key=lambda kv:len(kv[1]),reverse=True)[:15]]
    return out
if __name__=='__main__':
    out=[analyze(n) for n in ['baseline-03-three-areas','candidate-02-three-areas']]
    (pathlib.Path(__file__).parent/'churn.json').write_text(json.dumps(out,indent=2))
    for r in out:
        print(r['run']); print(json.dumps({k:v for k,v in r['scored_route'].items() if k!='top_recreated'},indent=2));print('Top',r['scored_route']['top_recreated'][:3])
