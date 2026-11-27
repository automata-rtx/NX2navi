"""Consolidate final completed NEXT3 captures; no launches or active-log reads."""
from pathlib import Path
import json,math
from compare_next import analyze,METRICS

HERE=Path(__file__).resolve().parent
ROOT=HERE.parent

def reduced(r):
    return {k:r[k]for k in ('folder','version','embedded_version','provenance','exe_sha256','production_sha256',
        'route_integrity_passed','comparable_fully_warm','startup_terminal_status','errors','identity_observer_present',
        'settings','windows','metrics','route_evidence','texture_events','astc_decode','fatal_log_matches')}|{
        'memory':{k:r['memory'][k]for k in ('sampled_peak','end','scope')}}

def comparison(b,c):
    names=('route','walk','opening10')
    changes={n:{k:100*(c['metrics'][n][k]/b['metrics'][n][k]-1)for k in METRICS}for n in names if n in b['metrics']and n in c['metrics']}
    skip=('FRAME_CAPTURE','FLIGHT_DIR')
    checks={}
    if b['kind']=='tour'and c['kind']=='tour':
        x=json.loads((Path(b['folder'])/'analysis.json').read_text())['trajectory']
        y=json.loads((Path(c['folder'])/'analysis.json').read_text())['trajectory']
        times=x.keys()&y.keys()
        distances=[math.dist(x[t]['player'],y[t]['player'])for t in times]
        angles=[math.degrees(math.acos(max(-1,min(1,sum(a*b for a,b in zip(x[t]['forward'],y[t]['forward']))/(math.sqrt(sum(a*a for a in x[t]['forward']))*math.sqrt(sum(a*a for a in y[t]['forward'])))))))for t in times]
        checks={'matched_trajectory_samples':len(times),'max_player_distance_game_units':max(distances),
            'mean_player_distance_game_units':sum(distances)/len(distances),'max_camera_angle_difference_degrees':max(angles)}
    return {'baseline':reduced(b),'candidate':reduced(c),'metric_change_percent':changes,'independent_pair_route_checks':checks,
        'effective_settings_match':{k:v for k,v in b['settings'].items()if k not in skip}=={k:v for k,v in c['settings'].items()if k not in skip}}

def main():
    fresh=comparison(analyze(ROOT/'next-workflow/runs/baseline-01-kakariko'),analyze(ROOT/'next-workflow/runs/candidate-01-kakariko'))
    tour=comparison(analyze(ROOT/'next-workflow/tour-runs/baseline-01-three-areas'),analyze(ROOT/'next-workflow/tour-runs/candidate-02-three-areas'))
    cb=analyze(ROOT/'next-counters/tour-runs/candidate-01-three-areas');cc=analyze(ROOT/'next-counters-3/tour-runs/candidate-01-three-areas')
    counters={label:{'folder':r['folder'],'version':r['version'],'counter_windows':r['counter_windows'],
        'texture_events':r['texture_events'],'astc_decode':r['astc_decode']}for label,r in [('NEXT2',cb),('NEXT3',cc)]}
    notes=[
        'One ordinary fresh pair and one ordinary multi-area tour pair. All partial-residency startup; exploratory observations, not repeatability proof.',
        'DLSS Performance, no frame generation, unlimited cap, one-frame-ahead off. Same route checks; recordings measured rendered frames.',
        'NEXT0 baseline source provenance verified by checkpoint executable hash; embedded label remains Legacy - WIP 2.',
        'Separate isolated-counter tours demonstrate actual resident-copy hit coverage and identity CPU cost; their FPS is not substituted into ordinary comparison.',
        'Content reuse avoids materialization, but GPU copy duration and net GPU-time reduction are not directly measured.',
        'Route event counts and upload CPU are exact within retained flight data; ASTC periodic counts are bounded, not exact marker counts.',
        'Memory values are point-in-time samples, not continuous peaks. No 16GB-system or 8GB-VRAM support claim follows from this machine.',
        '0.1% lows use very few frames in a short route and should not be interpreted as stable tail estimates.',
    ]
    tail={
        'report':'next3-tail-analysis.json',
        'candidate_texture':{'addr':'0x2492bb400','format':'R16_UNORM (0x06)','width':2000,'height':3200,'levels':1,'layers':8,
            'staged_mib':97.7,'parts':4,'route_reupload_frames':[5400,5418,5419,5481,5482],
            'route_reupload_ms':[11.169,11.190,11.145,11.187,11.347],'write_texels_since_upload':0},
        'baseline_descriptor_equivalent':{'addr':'0x24890fc00','route_uploads':0,
            'retained_preroute_reupload_frames':[4080,4081,4649,4690,4691,4695],
            'retained_preroute_reupload_ms':[11.222,10.981,11.355,11.088,11.010,10.937]},
        'interpretation':'Five of seven worst opening frames contain a full 97.7MiB non-ASTC reupload. This bypasses the new ASTC content digest/reuse. A descriptor-equivalent baseline resource shows the same cost before the route, not during it. Equal content is not established.',
        'code_path':'make_fresh/make_fresh_snap sees changed or untracked storage; same_content excludes textures above CHASH_MAX. Non-ASTC upload runs nvn_deswizzle and staging/copy across all layers; partial retained-region optimization requires ASTC gdsw.',
        'unresolved':'No saved per-upload staging/deswizzle/driver timing or dirty-range reason. Cannot distinguish actual content writes from conservative invalidation, nor prove why timing differs between builds. No deliberate sleep or per-part GPU flush in this upload path.',
        'other_slow_frames':'Candidate frame5775 at6.785s:30.6ms frame,25.9ms replay,0.2ms texture,2.9ms fence; frame5647 at4.719s:25.6ms frame,20.7ms replay,0 texture,3.3ms fence. Not explained by this texture.'}
    out={'fresh':fresh,'tour':tour,'separate_diagnostic_counters':counters,'opening_tail_findings':tail,'limitations':notes}
    (HERE/'next3-results.json').write_text(json.dumps(out,indent=2))
    lines=['NEXT - 3 current results (exploratory single pairs)']
    for label,r in [('Fresh Kakariko',fresh),('Kakariko after three-area tour',tour)]:
        lines.append('\n'+label)
        lines.append('Metric order: average / median / 5% low / 1% low / 0.1% low FPS')
        for n in ('route','walk','opening10'):
            if n not in r['metric_change_percent']:continue
            for side in ('baseline','candidate'):
                lines.append(f"  {n} {r[side]['version']}: "+' / '.join(f"{r[side]['metrics'][n][k]:.2f}"for k in METRICS))
            lines.append('  change: '+' / '.join(f"{r['metric_change_percent'][n][k]:+.2f}%"for k in METRICS))
        for side in ('baseline','candidate'):
            s=r[side];e=s['texture_events'].get('route')
            if e:lines.append(f"  {s['version']} route uploads: {e['events'].get('up',0)} new + {e['events'].get('reup',0)} reuploads; CPU {e['upload_cpu_ms']:.3f}ms ({e['upload_cpu_ms_per_frame']:.3f}ms/frame); drops {e['drop_reasons']}")
            if s['memory']['end']:
                m=s['memory']['end'];lines.append(f"  {s['version']} sampled end VRAM {m['vram_used']/2**30:.3f}GiB, process commit {m['process_commit_mb']:.0f}MiB, system commit {m['system_commit_mb']:.0f}MiB")
        lines.append(f"  Route passed both: {r['baseline']['route_integrity_passed'] and r['candidate']['route_integrity_passed']}; settings match: {r['effective_settings_match']}; fully warm: false")
        if r['independent_pair_route_checks']:lines.append('  Independent route comparison: '+json.dumps(r['independent_pair_route_checks']))
    lines.append('\nSeparate counter tours: measured reuse and CPU overhead')
    for label,r in counters.items():
        m=r['counter_windows']['route']['material'];q=r['counter_windows']['route']['reclaim'];outer=r['counter_windows']['route']['material_outer']
        lines.append(f"  {label}: {m['hits']}/{m['lookups']} hits ({m['hit_percent_of_lookups']:.2f}%), {m['hash_throughput_gb_per_s']:.2f}GB/s digest, {m['hash_cpu_ms_per_frame']:.3f}ms/frame digest; {m['copy_record_us_per_hit']:.2f}us/hit copy recording; {q['cpu_ms_per_frame']:.3f}ms/frame reclaim")
        lines.append(f"    Route bracket {m['hits']}-{outer['hits']} hits; {m['hash_cpu_ms']:.3f}-{outer['hash_cpu_ms']:.3f}ms digest; {m['avoided_decode_mtexels']:.1f}-{outer['avoided_decode_mtexels']:.1f}M texels avoided")
    lines.append('\nOpening-tail finding')
    lines.extend('- '+tail[k]for k in ('interpretation','code_path','unresolved','other_slow_frames'))
    lines.append('\nLimitations');lines.extend('- '+n for n in notes)
    (HERE/'next3-results.txt').write_text('\n'.join(lines)+'\n');print('\n'.join(lines))

if __name__=='__main__':main()
