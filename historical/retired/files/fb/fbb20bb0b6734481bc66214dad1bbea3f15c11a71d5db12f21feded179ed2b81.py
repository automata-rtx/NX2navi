"""Summarize exact protected named-table reads and their optional allocation outcomes."""
import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re


def summarize(run, cell):
    proof = json.loads((run / 'run.json').read_bytes())
    assert proof['exit_code'] == 0 and proof['world_loaded'] and proof['verified_executable_unchanged']
    assert all(proof[guard] for guard in ('save_inputs_unchanged', 'player_save_unchanged', 'player_ini_unchanged'))
    after_world = False
    outcomes, issues = [], []
    with gzip.open(run / 'game.log.gz', 'rt', encoding='utf-8', errors='replace') as log:
        for line in log:
            after_world |= 'world clock starts at present ' in line
            if 'resource-core texture-table ' not in line:
                continue
            flavor = line.split('resource-core texture-table ', 1)[1]
            row = dict(re.findall(r'(\w+)=([^\s]+)', flavor), in_world=after_world)
            if flavor.startswith('issued ') and int(row['native_views']):
                issues.append(row)
            elif 'outcome' in row:
                outcomes.append(row)
    assert any(issue['in_world'] for issue in issues)
    selected = [row for row in outcomes if row.get('cell') == str(cell)]
    failures = [row for row in outcomes if row['outcome'] in ('shared-capacity', 'work-window')]
    neighbors = []
    for row in failures:
        pool, frame = row['pool_id'], int(row['frame'])
        same = [issue for issue in issues if issue['pool_id'] == pool and int(issue['frame']) == frame]
        if same:
            neighbors.append({'outcome': row['outcome'], 'cell': row['cell'], 'frame': frame,
                              'same_frame_issued_native_views': max(int(issue['native_views']) for issue in same)})
    return {'executable': proof['executable_sha256'], 'tracked_cell': cell, 'outcomes': dict(Counter(x['outcome'] for x in outcomes)),
            'selected_cell': selected, 'actual_native_publications': len(issues), 'world_native_publications': sum(x['in_world'] for x in issues),
            'same_frame_ready_publications': neighbors, 'first_pending_issue': next((x for x in issues if int(x['pending'])), None)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gameplay', type=Path)
    parser.add_argument('--cell', type=int, default=322)
    parser.add_argument('--output', type=Path)
    options = parser.parse_args()
    runs = options.gameplay / 'diagnostic-runs'
    report = {}
    for scene in ('field', 'kokiri'):
        run = runs / f'{scene}-sync-no-pipe-prebuild-stock-visuals-image-producers-native-game-aa'
        report[scene] = summarize(run, options.cell)
    assert report['field']['executable'] == report['kokiri']['executable']
    result = json.dumps(report, indent=2) + '\n'
    if options.output:
        options.output.write_text(result, encoding='utf-8')
    else:
        print(result, end='')


if __name__ == '__main__':
    main()
