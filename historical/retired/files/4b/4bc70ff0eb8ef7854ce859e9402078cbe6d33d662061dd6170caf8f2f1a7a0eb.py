"""Read-only run analysis plus private records; never grants benchmark acceptance."""
from datetime import datetime, timezone
from pathlib import Path
import gzip
import hashlib
import json
import re
import sys

PROJECT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PROJECT / 'tools'))
from frame_capture import read_frames


def digest(data):
    return hashlib.sha256(data).hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def identity_bundle(root):
    manifest_path = root / 'candidate/diagnostic/manifest.json'
    manifest_bytes = manifest_path.read_bytes()
    manifest = json.loads(manifest_bytes)
    stage = root / 'candidate/diagnostic/stage'
    exe_hash = digest((stage / 'ocarina.exe').read_bytes())
    if exe_hash != manifest['sha256']:
        raise ValueError('Staged diagnostic executable does not match its manifest')
    identity = {k: manifest[k] for k in ('version', 'base', 'sha256', 'production_sha256', 'overlay_sha256')}
    identity.update(manifest_sha256=digest(manifest_bytes), staged_exe_sha256=exe_hash,
                    source_diff_sha256=digest(manifest.get('source_diff', '').encode()),
                    settings_ini_sha256=digest((stage / 'nx2navi.ini').read_bytes()),
                    manifest_mtime_utc=datetime.fromtimestamp(manifest_path.stat().st_mtime, timezone.utc).isoformat())
    return identity, manifest_bytes, (stage / 'stage.json').read_bytes()


def archive_identity(folder, bundle, provenance):
    target = folder / 'diagnostic-identity.json'
    if target.exists():
        return json.loads(target.read_text())
    identity, manifest, stage = bundle
    identity = dict(identity, provenance=provenance)
    (folder / 'diagnostic-build-manifest.json.gz').write_bytes(gzip.compress(manifest, mtime=0))
    (folder / 'diagnostic-stage.json').write_bytes(stage)
    write_json(target, identity)
    return identity


CORE = re.compile(r'resource-core: source observations (\d+) blocked (\d+) notifications (\d+) rebuilds (\d+); '
                  r'registry records (\d+) writers (\d+) failed (\d+);')
REGISTRY_DETAILS = (
    (re.compile(r'sources (\d+) descriptors (\d+) history (\d+) leases (\d+);'),
     ('sources', 'descriptors', 'history', 'leases')),
    (re.compile(r'writers pending (\d+) submitted (\d+) holds (\d+) foreign (\d+);'),
     ('writers_pending', 'writers_submitted', 'writers_holds', 'writers_foreign')),
    (re.compile(r'refusals records (\d+) writers (\d+);'), ('record_refusals', 'writer_refusals')),
)


def analyze(folder, identity, harness_error=None):
    """Preserve the harness's strict fields and add a separate diagnostic verdict."""
    meta_path = folder / 'run.json'
    meta = json.loads(meta_path.read_text())
    previous = folder / 'diagnostic.json'
    if harness_error is None and previous.exists():
        harness_error = json.loads(previous.read_text()).get('strict_benchmark', {}).get('harness_error')
    log_path = folder / 'game.log.gz'
    log = gzip.decompress(log_path.read_bytes()).decode('utf-8', errors='replace')
    lines = log.splitlines()
    errors, frames = [], []
    try:
        frames = list(read_frames(folder / 'frames.bin'))
    except (OSError, ValueError) as error:
        errors.append(str(error))
    continuous = bool(frames) and all(b.frame == a.frame + 1 and b.world_us >= a.world_us
                                     for a, b in zip(frames, frames[1:]))
    if not continuous:
        errors.append('Missing or discontinuous frame recording')
    markers = {}
    for name in ('movement-start', 'movement-end'):
        found = re.findall(r"segment: '" + name + r"' starts at frame (\d+), world ([\d.]+) s", log)
        if len(found) != 1:
            errors.append(f'Missing or repeated {name} marker')
        else:
            markers[name] = {'frame': int(found[0][0]), 'world_seconds': float(found[0][1])}
    selected = []
    if len(markers) == 2:
        begin, end = (markers[name]['frame'] for name in ('movement-start', 'movement-end'))
        selected = [frame for frame in frames if begin < frame.frame <= end]
        if end <= begin or len(selected) != end - begin:
            errors.append('Incomplete movement interval in frame recording')
    capture_saved = f'frame capture: saved {len(frames)} frames' in log
    if not capture_saved:
        errors.append('Capture completion count missing or different')
    gate = meta.get('menu_gate', {})
    if gate.get('error') or gate.get('reason') == 'wait limit':
        errors.append('Menu gate failed or reached its wait limit')

    fatal = [{'line': i, 'text': line} for i, line in enumerate(lines, 1)
             if re.search(r'\bFATAL\s*:', line, re.I)]
    device = [{'line': i, 'text': line} for i, line in enumerate(lines, 1)
              if re.search(r'VK_ERROR_DEVICE_LOST|device (?:was |is )?lost|device loss detected', line, re.I)]
    boot_summary = re.findall(r'boot: frames .*?unimplemented (\d+), validation errors (\d+), '
                              r'shader failures (\d+), draws skipped (\d+)\)', log)
    runtime_counters = dict(zip(('unimplemented', 'validation_errors', 'shader_failures', 'draws_skipped'),
                               map(int, boot_summary[-1]))) if boot_summary else None
    normal_shutdown = 'boot: passed (' in log
    if not normal_shutdown:
        errors.append('Normal boot completion marker absent')
    samples = []
    keys = ('observations', 'blocked', 'notifications', 'rebuilds', 'records', 'writers', 'failed')
    for line_number, line in enumerate(lines, 1):
        match = CORE.search(line)
        if match:
            sample = dict(line=line_number, **dict(zip(keys, map(int, match.groups()))))
            for pattern, names in REGISTRY_DETAILS:
                detail = pattern.search(line)
                if detail:
                    sample.update(zip(names, map(int, detail.groups())))
            samples.append(sample)
    failed = [sample for sample in samples if sample['failed']]
    refusal_reports = [sample for sample in samples if 'record_refusals' in sample and 'writer_refusals' in sample]
    refused = [sample for sample in refusal_reports if sample['record_refusals'] or sample['writer_refusals']]
    totals = {key: sum(sample[key] for sample in samples) for key in keys[:4]}
    core = dict(report_count=len(samples), reported_interval_totals=totals,
                scope='Sums cover logged reporting intervals; the trailing interval may be unreported.',
                nonblocked_observations_reported=totals['observations'] - totals['blocked'],
                blocked_fraction_reported=totals['blocked'] / totals['observations'] if totals['observations'] else None,
                entirely_blocked_reporting_intervals=sum(bool(s['observations']) and s['blocked'] == s['observations']
                                                        for s in samples),
                coverage_boundary='Blocking ratios describe observation coverage; no ratio grants correctness acceptance.',
                maximum_records=max((s['records'] for s in samples), default=0),
                maximum_writers=max((s['writers'] for s in samples), default=0),
                registry_detail_maxima={name: max((s[name] for s in samples if name in s), default=None)
                                        for _, names in REGISTRY_DETAILS[:2] for name in names},
                refusal_report_count=len(refusal_reports),
                record_refusals_reported=max((s['record_refusals'] for s in refusal_reports), default=None),
                writer_refusals_reported=max((s['writer_refusals'] for s in refusal_reports), default=None),
                refusal_counter_scope='Maximum logged cumulative counters, not a sum of reporting intervals; null means unreported.',
                registry_capacity_refusal_observed=bool(refused),
                first_refusal_report=refused[0] if refused else None,
                fail_closed_observed=bool(failed), failed_report_count=len(failed),
                first_failed_report=failed[0] if failed else None, last_report=samples[-1] if samples else None)
    authority_names = ('pending', 'submitted', 'foreign', 'held', 'image', 'buffer', 'unknown', 'fail_closed',
                       'visibility_proofs', 'visibility_applied', 'foreign_removed', 'foreign_retained',
                       'reconcile_busy', 'reconcile_capacity')
    source_names = ('capacity', 'stale', 'other', 'authority_blocked', 'authority_stale', 'authority_other', 'raced')
    authority_reports, source_reports = [], []
    for line in lines:
        if 'resource-core authority totals: ' in line:
            values = list(map(int, re.findall(r'\d+', line.split('resource-core authority totals: ', 1)[1])))
            if len(values) != len(authority_names):
                raise ValueError('Unexpected authority counter schema')
            authority_reports.append(dict(zip(authority_names, values)))
        elif 'resource-core observations: ' in line:
            values = list(map(int, re.findall(r'\d+', line.split('resource-core observations: ', 1)[1])))
            if len(values) != len(source_names):
                raise ValueError('Unexpected source counter schema')
            source_reports.append(dict(zip(source_names, values)))
    core['authority_cumulative_last'] = authority_reports[-1] if authority_reports else None
    ordered_names = ('observations', 'blocked', 'future_writers_ignored', 'exact_versions',
                     'late_declarations', 'completion_refusals')
    ordered = []
    for line in lines:
        if 'resource-core ordered: ' in line:
            values = list(map(int, re.findall(r'\d+', line.split('resource-core ordered: ', 1)[1])))
            if len(values) != len(ordered_names):
                raise ValueError('Unexpected ordered-authority counter schema')
            ordered.append(dict(zip(ordered_names, values)))
    core['ordered_cumulative_last'] = ordered[-1] if ordered else None
    core['ordered_reports'] = len(ordered)
    core['lifecycle_evidence_lines'] = [line for line in lines
        if any(tag in line for tag in ('tex-material:', 'resource effects:', 'resource GPA effects:',
                                        'resource command effects:', 'material uses ', 'resource-core samples:',
                                        'resource-core compatibility totals:', 'resource-core binding receipts:',
                                        'resource pool receipts:', 'resource pool invalidation:',
                                        'resource-core compatibility preparation:', 'resource-core compatibility commit:',
                                        'resource-core compatibility use:'))]
    core['authority_scope'] = 'First overlapping blocker only, not all simultaneous causes; foreign removals count records, not bytes.'
    core['source_failure_interval_totals'] = {name: sum(s[name] for s in source_reports) for name in source_names} if source_reports else None
    strict_checks = {
        'capture_saved_count': capture_saved,
        'clock_driven': 'game steps by the clock' in log,
        'replay_ahead_disabled': 'NX2NAVI_REPLAY_ASYNC=0' in log,
        'expected_resolution': '1720x720 -> 3440x1440' in log,
        'immediate_presentation': 'present mode immediate' in log,
        'expected_version': f"version: 2NX2Navi {identity['version']}, game " in log,
        'frame_generation_absent': 'DLSS Frame Generation on the swapchain' not in log,
        'performance_trace_absent': 'perf: slow frame ' not in log,
    }
    strict_rejections = [name for name, passed in strict_checks.items() if not passed]
    if not strict_checks['expected_version']:
        errors.append('Logged version does not match the archived build identity')
    failures = []
    if errors:
        failures.append('Route/recording or identity validation failed')
    if fatal or device:
        failures.append('Fatal or device error in log')
    if runtime_counters is None or any(runtime_counters.values()):
        failures.append('Missing or nonzero runtime completion error counters')
    if not samples:
        failures.append('No resource-core diagnostic reports')
    if failed:
        failures.append('Resource registry entered fail-closed state')
    if refused:
        failures.append('Resource registry record or writer capacity refusals occurred')
    if any(s['late_declarations'] or s['completion_refusals'] for s in ordered):
        failures.append('Ordered resource declarations or completion coverage were refused')
    if any(name != 'performance_trace_absent' for name in strict_rejections):
        failures.append('Diagnostic renderer or capture configuration mismatch')
    if harness_error and harness_error != 'ValueError: Unexpected renderer settings, version or capture mode':
        failures.append('Harness failed outside the expected diagnostic trace rejection')
    terminal = re.search(r'library reuse: terminal ([a-z-]+)', log.split("segment: 'movement-start'")[0])
    result = dict(schema=2, diagnostic_only=True, performance_accepted=False,
                  status='failed_diagnostic_checks' if failures else 'completed_without_observed_core_failure',
                  core_checks_passed=not failures, correctness_accepted=False,
                  checks_scope='Reported fatal, device, runtime-counter, registry fail-closed and record/writer refusal signals '
                               'plus route completeness. Missing counters are unreported, never proof of absence.',
                  acceptance_boundary='Log and route checks only; visual correctness and benchmark acceptance are separate.',
                  failures=failures, identity=identity,
                  artifacts={name: digest((folder / name).read_bytes()) for name in ('run.json', 'game.log.gz', 'frames.bin')
                             if (folder / name).exists()},
                  settings=meta.get('settings'), route_sha256=meta.get('route_sha256'), save_sha256=meta.get('save_sha256'),
                  route=dict(completed=not errors, errors=errors, markers=markers,
                             captured_frames=len(frames), movement_frames=len(selected), continuous=continuous,
                             normal_shutdown_marker=normal_shutdown, overlaps=meta.get('overlaps', [])),
                  strict_benchmark=dict(accepted=False, checks=strict_checks, rejected_checks=strict_rejections,
                                        harness_error=harness_error, startup_terminal_status=terminal[1] if terminal else None,
                                        original_route_integrity_passed=meta.get('route_integrity_passed', False)),
                  runtime=dict(fatal=fatal, device_errors=device, completion_counters=runtime_counters), core=core)
    # Preserve the original harness record and its hash before the first annotation.
    original = folder / 'harness-run.json'
    if not original.exists():
        original.write_bytes(meta_path.read_bytes())
    result['artifacts']['harness-run.json'] = digest(original.read_bytes())
    result['artifacts'].pop('run.json', None)
    write_json(folder / 'diagnostic.json', result)
    meta.update(diagnostic_only=True, accepted=False, performance_accepted=False,
                diagnostic_status=result['status'], diagnostic_route_complete=not errors,
                diagnostic_core_checks_passed=not failures, correctness_accepted=False,
                diagnostic_record='diagnostic.json', exe_sha256=identity['sha256'],
                production_sha256=identity['production_sha256'], overlay_sha256=identity['overlay_sha256'])
    write_json(meta_path, meta)
    (folder / 'excluded.txt').write_text('Diagnostic TRACE=perf run; excluded from benchmark acceptance.\n' +
        '\n'.join(failures or ['No observed core log failure; visual correctness remains unreviewed.']) + '\n')
    return {key: result[key] for key in ('status', 'core_checks_passed', 'performance_accepted', 'failures')} | {
        'route_complete': result['route']['completed'], 'core': core, 'record': str(folder / 'diagnostic.json')}
