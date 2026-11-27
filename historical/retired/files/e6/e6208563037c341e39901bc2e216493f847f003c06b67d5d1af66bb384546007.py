"""Read completed saved records; write comparison.json. Never launch or modify a run."""
from pathlib import Path
import argparse
import csv
import gzip
import json
import math
import re
import statistics
import sys

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT.parent.parent / 'tools'))
from frame_capture import read_frames
CANDIDATE = 'e37b55a411b5633198972188447f672063d033f3f6b389fbefeeecb26ff2560e'
METRICS = ('average_fps', 'median_fps', 'p5_low_fps', 'p1_low_fps', 'p0_1_low_fps')
KEYS = ('queries', 'ready', 'prepare', 'deferred', 'unavailable', 'fallback', 'used',
        'live_visits', 'avoided_capacity_visits', 'dependency_detaches')
PATTERN = re.compile(r'resource path query/ready/prepare/defer/unavailable/fallback/use '
                     r'(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+)/(\d+); live visits (\d+), '
                     r'avoided capacity visits (\d+), dependency detaches (\d+)')

def read(path):
    if path.suffix == '.gz':
        with gzip.open(path, 'rt', errors='replace') as f:
            return f.read()
    return path.read_text(errors='replace')

def load(path):
    return json.loads(read(path)) if path.exists() else {}

def log_summary(folder):
    path = folder / 'game.log.gz'
    if not path.exists():
        path = folder / 'game.log'
    if not path.exists():
        return {}
    text = read(path)
    samples = [dict(zip(KEYS, map(int, m.groups()))) for m in PATTERN.finditer(text)]
    out = {'resource_summary_samples': len(samples), 'resource_counts':
           {k: sum(s[k] for s in samples) for k in KEYS} if samples else None}
    out['boot_summary'] = next((x for x in reversed(text.splitlines()) if x.startswith('boot: frames ')), None)
    lines = text.splitlines()
    boot_index = next((i for i in range(len(lines)-1, -1, -1) if lines[i].startswith('boot: frames ')), len(lines))
    out['session_exit_diagnostics'] = {
        'scope': 'Whole session, including loading/menu; not scored-route timings. Components may overlap.',
        'frametime_lines': [x for x in lines[boot_index:] if '[host] frametime:' in x],
        'pipeline_lines': [x for x in lines[boot_index:] if '[host] vk_pipeline:' in x],
    }
    return out

def metrics(value):
    return {k: value[k] for k in ('frames', *METRICS) if k in value}

def memory_snapshots(folder):
    out = []
    for p in sorted(folder.glob('snapshot-*.json')):
        s = load(p)
        resource = folder / 'control' / ('resources-' + str(s.get('id')) + '.tsv')
        if not resource.exists():
            resource = resource.with_suffix('.tsv.gz')
        if not resource.exists():
            continue
        rows = list(csv.DictReader(read(resource).splitlines(), delimiter='\t'))
        if not rows:
            continue
        values = {k: float(v) if '.' in v else int(v) for k, v in rows[-1].items()}
        out.append({'snapshot': p.stem, 'area': s.get('area'), 'frame': s.get('frame'), 'values': values})
    return sorted(out, key=lambda s: s['frame'])

def record(folder, tour=False, tour_overlay=None):
    source = folder / ('analysis.json' if tour else 'run.json')
    d = load(source)
    build = load(folder / 'build.json') if tour else d
    variant = build.get('variant', folder.name.split('-')[0])
    production = build.get('normal_sha256') if tour else d.get('production_sha256')
    actual_overlay = build.get('overlay', {}).get('sources', {}).get('area_diagnostic.inc') if tour else None
    route_ok = d.get('route_integrity_passed')
    recording_ok = d.get('recording_integrity_passed')
    compatibility = None
    # This run predates explicit integrity fields; independently recheck its original evidence.
    if folder.name == 'baseline-02-kakariko' and recording_ok is None:
        try:
            frames = list(read_frames(folder / 'frames.bin'))
            contiguous = bool(frames) and all(b.frame == a.frame + 1 and b.world_us >= a.world_us
                                             for a,b in zip(frames, frames[1:]))
            gate = d.get('menu_gate', {})
            recording_ok = contiguous and not d.get('overlaps') and not gate.get('error') and gate.get('reason') != 'wait limit'
            route_ok = recording_ok and d.get('camera', {}).get('accepted', False)
            compatibility = 'Historical record: compact continuity, original overlap/menu checks and recorded camera acceptance independently checked; source unchanged.'
        except (OSError, ValueError):
            recording_ok = route_ok = False
    reasons = []
    if not d:
        reasons.append('No completed analysis record')
    if folder.name == 'baseline-01-kakariko':
        reasons.append('Initial warm-cache repair run excluded')
    if variant == 'candidate' and production != CANDIDATE:
        reasons.append('Not the selected final production candidate')
    if tour and (not tour_overlay or actual_overlay != tour_overlay):
        reasons.append('Tour diagnostic helper differs from current candidate manifest')
    if not route_ok:
        reasons.append('Route integrity not established')
    if not tour and not recording_ok:
        reasons.append('Recording integrity not established')
    if d.get('overlaps'):
        reasons.append('Competing process overlap')
    source_windows = d.get('compact', {}) if tour else d
    windows = {('route' if k == 'whole' else k): metrics(v) for k, v in source_windows.items()
               if isinstance(v, dict) and all(m in v for m in METRICS)}
    if not windows:
        reasons.append('Missing compact frame metrics')
    out = {'id': folder.name, 'kind': 'tour' if tour else 'fresh', 'scene': d.get('scene', 'kakariko'),
           'variant': variant, 'production_sha256': production, 'source': str(source.relative_to(ROOT)),
           'tour_diagnostic_overlay_sha256': actual_overlay,
           'source_accepted': d.get('accepted'), 'route_integrity_passed': route_ok,
           'recording_integrity_passed': recording_ok if not tour else None,
           'compatibility_recheck': compatibility,
           'comparable_fully_warm': d.get('comparable_fully_warm'),
           'startup_terminal_status': d.get('startup_terminal_status', d.get('library_reuse')),
           'included_route_comparison': not reasons, 'exclusion_reasons': reasons,
           'source_errors': d.get('errors', []), 'windows': windows,
           'route_sha256': d.get('route_sha256'), 'save_sha256': d.get('save_sha256'),
           'settings': d.get('identity', {}).get('settings') if tour else d.get('settings'),
           'camera': d.get('camera'), 'turn_degrees': d.get('turn_degrees'),
           'underhood': log_summary(folder)}
    if tour:
        out['memory_snapshots'] = memory_snapshots(folder)
        out['trajectory'] = d.get('trajectory', {})
        out['identity'] = d.get('identity', {})
        out['route_diagnostics'] = {'texture_events': d.get('textures'),
                                    'flight_windows': {k: d[k] for k in ('whole', 'walk', 'opening10') if k in d},
                                    'scope': 'Existing marker-bounded diagnostic data; route integrity flag still applies.'}
    return out

def aggregate(records):
    windows = sorted({k for r in records for k in r['windows']})
    return {w: {m: {'median_of_runs': statistics.median(v), 'min': min(v), 'max': max(v), 'runs': len(v)}
                for m in METRICS if (v := [r['windows'][w][m] for r in records if w in r['windows']])}
            for w in windows}

def compare(a, b):
    return {w: {m: (b[w][m]['median_of_runs'] / a[w][m]['median_of_runs'] - 1) * 100
                for m in METRICS if m in a[w] and m in b[w]}
            for w in sorted(a.keys() & b.keys())}

def tour_pair_checks(records):
    eligible = [r for r in records if r['kind'] == 'tour' and r['included_route_comparison']]
    pairs = []
    for a in eligible:
        if a['variant'] != 'baseline':
            continue
        for b in eligible:
            if b['variant'] != 'candidate':
                continue
            issues = []
            ia, ib = dict(a['identity']), dict(b['identity'])
            ia.pop('exe_hash', None); ib.pop('exe_hash', None)
            if ia != ib:
                issues.append('Settings, INI, dependencies, save or reference differs')
            ta, tb = a['trajectory'], b['trajectory']
            if not ta or ta.keys() != tb.keys():
                issues.append('Missing/mismatched trajectory bins')
            deviations = []
            for k in sorted(ta.keys() & tb.keys(), key=int):
                p, q = ta[k], tb[k]
                length = math.sqrt(sum(v*v for v in p['forward']) * sum(v*v for v in q['forward']))
                deg = math.degrees(math.acos(max(-1, min(1, sum(x*y for x,y in zip(p['forward'],q['forward'])) / length)))) if length else float('inf')
                delta = {'bin': k, 'player_m': math.dist(p['player'], q['player']),
                         'camera_m': math.dist(p['camera'], q['camera']), 'degrees': deg}
                deviations.append(delta)
                if delta['player_m'] > .75 or delta['camera_m'] > 1.25 or deg > 2:
                    issues.append('Route differs at bin ' + k)
            pairs.append({'baseline': a['id'], 'candidate': b['id'], 'comparable_route': not issues,
                          'both_fully_warm': bool(a['comparable_fully_warm'] and b['comparable_fully_warm']),
                          'issues': issues, 'matched_bins': len(deviations),
                          'maximum_deviation': {k: max((d[k] for d in deviations), default=None)
                                                for k in ('player_m', 'camera_m', 'degrees')}})
    return pairs

def selected_resource_counts(records):
    selected = [r for r in records if r['included_route_comparison'] and r['variant'] == 'candidate'
                and r['production_sha256'] == CANDIDATE and r['underhood'].get('resource_counts')]
    return {'runs': [r['id'] for r in selected],
            'scope': 'Whole logged intervals in final-production valid-route runs; counts, not CPU time.',
            'counts': {k: sum(r['underhood']['resource_counts'][k] for r in selected) for k in KEYS}}

def memory_compare(records):
    result = {}
    tours = [r for r in records if r['kind'] == 'tour' and r['included_route_comparison'] and
             r['route_integrity_passed'] and
             (r['variant'] == 'baseline' or r['production_sha256'] == CANDIDATE)]
    for snapshot, area in sorted({(s['snapshot'], s['area']) for r in tours for s in r['memory_snapshots']}):
        sides = {v: [s['values'] for r in tours if r['variant'] == v
                     for s in r['memory_snapshots'] if s['snapshot'] == snapshot and s['area'] == area]
                 for v in ('baseline', 'candidate')}
        if not all(sides.values()):
            continue
        fields = {}
        for k in sorted(sides['baseline'][0].keys() & sides['candidate'][0].keys()):
            if k in ('frame', 'submit_epoch'):
                continue
            a, b = [statistics.median(s[k] for s in sides[v]) for v in ('baseline', 'candidate')]
            fields[k] = {'baseline': a, 'candidate': b, 'delta': b-a,
                         'delta_percent': (b/a-1)*100 if a else None}
        result[snapshot] = {'area': area, 'fields': fields,
                            'scope': 'Same labeled snapshots from completed route-integrity-passed tours only.'}
    return result

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, default=ROOT / 'comparison.json')
    args = ap.parse_args()
    tour_overlay = load(ROOT / 'candidate/area-history/manifest.json').get('overlay', {}).get('sources', {}).get('area_diagnostic.inc')
    records = [record(p) for p in sorted((ROOT / 'runs').iterdir()) if p.is_dir()]
    records += [record(p, True, tour_overlay) for p in sorted((ROOT / 'tour-runs').iterdir()) if p.is_dir()]
    pair_checks = tour_pair_checks(records)
    tour_compatible = bool(pair_checks) and all(p['comparable_route'] for p in pair_checks)
    groups = {}
    for kind, scene in sorted({(r['kind'], r['scene']) for r in records}):
        group = [r for r in records if r['kind'] == kind and r['scene'] == scene and r['included_route_comparison']]
        a = aggregate([r for r in group if r['variant'] == 'baseline'])
        b = aggregate([r for r in group if r['variant'] == 'candidate'])
        groups[kind + '/' + scene] = {'run_ids': [r['id'] for r in group], 'baseline': a, 'candidate': b,
                                     'candidate_delta_percent': compare(a, b) if kind != 'tour' or tour_compatible else {},
                                     'fully_warm_only': {'baseline': aggregate([r for r in group if r['variant'] == 'baseline' and r['comparable_fully_warm']]),
                                                         'candidate': aggregate([r for r in group if r['variant'] == 'candidate' and r['comparable_fully_warm']])}}
    result = {'candidate_production_sha256': CANDIDATE,
              'matched_tour_diagnostic_overlay_sha256': tour_overlay,
              'method': ['Compact recorder metrics copied without changing source records.',
                         'Average FPS is reciprocal mean frame time; lows are reciprocal frame-time percentiles.',
                         'Groups use medians of individual run metrics, with min/max and sample count.',
                         'Valid routes with partial startup reuse remain explicitly separated from fully warmed evidence.',
                         'Tour and fresh diagnostic builds are separate groups; do not pool their timings.',
                         'Resource counters cover logged aggregate intervals, not route-only timing; avoided visits are not CPU time saved.',
                         'A 0.1% low in a short route rests on very few frames and is unstable.'],
              'groups': groups, 'tour_pair_checks': pair_checks,
              'tour_memory_comparison': memory_compare(records) if tour_compatible else {},
              'selected_candidate_resource_counts': selected_resource_counts(records), 'runs': records}
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'output': str(args.output), 'groups': {k: {'runs': v['run_ids'], 'delta_percent': v['candidate_delta_percent']} for k,v in groups.items()}}, indent=2))

if __name__ == '__main__':
    main()
