"""Offline optimistic materialization-cache simulation; no lifetime safety or real memory-saving claim."""
import csv,gzip,json,pathlib,collections,statistics
HERE=pathlib.Path(__file__).resolve().parent
RUN=HERE.parent/'next-identity/tour-runs/baseline-01-three-areas'

def main():
    a=json.loads((RUN/'analysis.json').read_text());first=a['markers']['movement-start']['frame']+1;last=a['markers']['movement-end']['frame']
    with gzip.open(RUN/'texture_identity.tsv.gz','rt')as f:rows=list(csv.DictReader(f,delimiter='\t'))
    framepath=next(RUN.rglob('frames.tsv.gz'))
    with gzip.open(framepath,'rt')as f:times={int(r['frame']):float(r['t_ms'])for r in csv.DictReader((s for s in f if not s.startswith('#')),delimiter='\t')}
    evidence=json.loads(gzip.open(HERE/'identity-next0-route.json.gz','rt').read());pairs=[r for r in evidence['matches']if r['drop_reason']in(3,6)]
    unique={};span=[]
    for r in pairs:
        unique[r['sha256']]=max(unique.get(r['sha256'],0),r['old_allocation_bytes'])
        span.append((r['drop_frame'],1,r['old_allocation_bytes']));span.append((r['upload_frame'],-1,r['old_allocation_bytes']))
    live=peak=0
    for frame,sign,n in sorted(span,key=lambda x:(x[0],-x[1])):live+=sign*n;peak=max(peak,live)
    gaps=[(times[r['upload_frame']]-times[r['drop_frame']])/1000 for r in pairs if r['upload_frame']in times and r['drop_frame']in times]
    out={'route_frames':[first,last],'unique_pressure_return_hashes':len(unique),'sum_one_allocation_per_unique_hash_bytes':sum(unique.values()),
         'peak_matched_interval_bytes_without_dedup':peak,'gap_seconds_percentiles':{str(p):sorted(gaps)[int((len(gaps)-1)*p)] for p in [0,.5,.9,1]},
         'returns_within_frames':{str(n):sum(r['gap_frames']<=n for r in pairs)for n in [60,120,240,600,1200]},'simulations':[],
         'limitations':['Content and hostformat match only; actual reuse additionally needs ImgKey usage/createflags compatibility and safe lifetime/alias semantics.',
                        'Cache admits only valid dropped-image fingerprints; consume transfers donor, keep models immutable donor copied into another image. No active-image sharing or COW assumed.',
                        'A cached donor retains extra memory that the real pressure eviction freed; budgets are hypothetical additional allocation-byte allowances.',
                        'Sum of unique allocations is not a required simultaneous working set; interval peak concerns only matched route-return cohort, with future knowledge.',
                        'No fence/readiness delay or lookup/hash cost is modeled; hit counts are optimistic opportunity, not expected FPS savings.']}
    for pressure_only,consume in [(True,True),(True,False),(False,False)]:
      for mb in [32,64,128,256,512,1024,2048,4096]:
        cap=mb<<20;cache=collections.OrderedDict();used=high=0;hits=[];evictions=0;oversized=0
        for r in rows:
          if r['valid']!='1':continue
          key=(r['sha256'],r['vk_format']);frame=int(r['frame'])
          if frame>last:break
          if r['event']=='drop' and (not pressure_only or int(r['detail'])in(3,6)):
            size=int(r['allocation_bytes'])
            if not size:continue
            if size>cap:oversized+=1;continue
            if key in cache:used-=cache.pop(key)[0]
            while cache and used+size>cap:
              _,old=cache.popitem(last=False);used-=old[0];evictions+=1
            cache[key]=(size,r);used+=size;high=max(high,used)
          elif r['event']in('up','reup') and key in cache:
            size,old=cache[key]
            if consume:cache.pop(key);used-=size
            else:cache.move_to_end(key)
            if first<=frame<=last:hits.append((r,old,size))
        out['simulations'].append({'admit':'pressure_drops_only'if pressure_only else 'all_valid_drops','hit_policy':'consume_donor'if consume else 'keep_donor_for_copy','cap_mib':mb,'peak_bytes':high,
            'route_hits':len(hits),'route_initial_up_hits':sum(r['event']=='up'for r,d,s in hits),
            'route_cross_address_hits':sum(r['addr']!=d['addr']for r,d,s in hits),
            'route_hit_upload_cpu_us_without_identity':sum(int(r['upload_without_identity_us'])for r,d,s in hits),
            'route_hit_source_bytes':sum(int(r['hashed_bytes'])for r,d,s in hits),
            'route_hit_allocation_bytes':sum(s for r,d,s in hits),'cache_evictions_full_session_until_route_end':evictions,'oversized_drops':oversized})
    (HERE/'identity-next0-cache-simulation.json').write_text(json.dumps(out,indent=2))
    print(json.dumps(out,indent=2))

if __name__=='__main__':main()
