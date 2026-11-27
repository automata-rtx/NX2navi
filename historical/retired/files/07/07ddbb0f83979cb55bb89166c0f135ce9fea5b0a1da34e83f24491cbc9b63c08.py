"""Join the named transition, real pressure settlements and presented images."""

from hashlib import file_digest
import gzip
import json
import math
from pathlib import Path
import re
import sys

from PIL import Image, ImageDraw


def hash_file(path):
    with path.open('rb') as handle:
        return file_digest(handle, 'sha256').hexdigest()


NUMBERS = re.compile(r'(\w+)=([^ ]+)')
SPAWN = re.compile(r'world clock starts at present (\d+).*?\(the player at ([-\d.]+) ([-\d.]+) ([-\d.]+)\)')


def values(line):
    return dict(NUMBERS.findall(line))


def review(run_path, natural_exit):
    out = run_path.parent.parent
    suffix = '-natural' if natural_exit else ''
    launch = json.loads((out / f'area-launch{suffix}.json').read_text())
    play = json.loads((run_path / 'run.json').read_text())
    plan = json.loads((out / 'area-plan.json').read_text())
    milestones, stats, prefixes, outcomes, world = [], [], [], [], None
    log_file = run_path / 'game.log.gz'
    with gzip.open(log_file, 'rt', encoding='utf8', errors='replace') as logs:
        for n, line in enumerate(logs, 1):
            line = line.rstrip()
            if 'world clock starts at present' in line and (match := SPAWN.search(line)):
                world = {'present': int(match[1]), 'position': list(map(float, match.groups()[1:])), 'line': n}
            if 'debug-area-return:' in line:
                what, _, tail = line.split('debug-area-return: ', 1)[1].partition(' ')
                item = {'kind': what, 'line': n, **values(tail), 'text': line}
                (stats if what == 'writer-cut' else milestones).append(item)
            if 'resource-core result-prefix ' in line:
                prefixes.append({'line': n, **values(line)})
            if 'FATAL:' in line or ' presented (nvn calls ' in line:
                outcomes.append({'line': n, 'text': line})

    assert play['executable_sha256'] == launch['exe_sha256']
    assert launch['restored_shared_stage_executable_sha256'].startswith('7b916239')
    assert launch['protected_state_unchanged'] and launch['frozen_save_unchanged'] and launch['private_input_removed']
    actual = [m for m in milestones if m['kind'] == 'arrived']
    departures = [m for m in milestones if m['kind'] == 'depart']
    moving = [m for m in milestones if m['kind'] == 'movement-end']
    move_start = next((m for m in milestones if m['kind'] == 'movement-start'), None)
    expected = [('KokiriForest_Child', 'EntrancePos'), ('HyruleField_Child', 'HyruleField_FrontOfLostWoodBridge')]
    arrival_positions = [list(map(float, item['player'].split(','))) for item in actual]

    captures = []
    def capture(label, after, before):
        for guest, wsi in sorted(play['paired_capture_ids'].items()):
            frame = int(Path(guest).stem[1:])
            if not after + 3 <= frame < before:
                continue
            paths = (run_path / 'shots' / guest, run_path / 'swapchain-captures' / wsi)
            checksums = (play['capture_sha256'][guest], play['swapchain_capture_sha256'][wsi])
            assert tuple(hash_file(p) for p in paths) == checksums
            captures.append({'label': label, 'frame': frame, 'wsi_frame': int(Path(wsi).stem[1:]),
                             'guest': str(paths[0].relative_to(out)), 'wsi': str(paths[1].relative_to(out)),
                             'hashes': list(checksums)})
            break

    if world and departures:
        capture('Field start', world['present'], int(departures[0]['present']))
    if actual:
        capture('Kokiri after arrival', int(actual[0]['present']),
                int(departures[1]['present']) if len(departures) > 1 else math.inf)
    if len(actual) > 1:
        capture('Field after return', int(actual[1]['present']), math.inf)
        if moving:
            capture('Field after movement', int(moving[-1]['present']), math.inf)

    sheet = None
    if captures:
        sheet = out / f'area-guest-wsi{suffix}.png'
        canvas = Image.new('RGB', (420 * len(captures), 406), (24, 26, 30))
        text = ImageDraw.Draw(canvas)
        for i, capture_row in enumerate(captures):
            x = i * 420 + 7
            text.text((x, 4), capture_row['label'], fill='white')
            for row, key in enumerate(('guest', 'wsi')):
                with Image.open(out / capture_row[key]) as source:
                    frame = source.convert('RGB')
                    frame.thumbnail((406, 176), Image.Resampling.LANCZOS)
                    y = 24 + 190 * row
                    canvas.paste(frame, (x, y))
                    text.text((x + 4, y + 4), f'{key} {capture_row["wsi_frame" if row else "frame"]}', fill='white', stroke_width=2, stroke_fill='black')
        canvas.save(sheet)

    coordinates_ok = len(arrival_positions) == 2 and all(
        math.dist(ours, expected_point['referencePosition']) < 1
        for ours, expected_point in zip(arrival_positions, plan['initial_phases'][1:], strict=True))
    movement = None
    if move_start and moving:
        end = moving[-1]
        start_pos = list(map(float, move_start['player'].split(',')))
        end_pos = list(map(float, end['player'].split(',')))
        movement = {'start': start_pos, 'end': end_pos,
                    'elapsed_guest_seconds': (int(end['world_us']) - int(move_start['world_us'])) / 1000000,
                    'horizontal_distance_metres': math.hypot(start_pos[0] - end_pos[0], start_pos[2] - end_pos[2])}
    verification = out / f'area-guest-wsi-reviewed{suffix}.json'
    visual_review = json.loads(verification.read_text()) if verification.exists() else None
    if visual_review:
        assert sheet and visual_review['sheet_sha256'] == hash_file(sheet)
    terminals = {'exit_code': play['exit_code'], 'outcome': play['game_outcome']}
    if 'wall_limit' in play:
        terminals['wall_limit_seconds'] = play['wall_limit']
    report = {'candidate': launch['parent_exe_sha256'], 'diagnostic': launch['exe_sha256'], 'exit': play['exit_code'],
              'start': play['started'], 'end': play['ended'], 'world': world, 'named_milestones': milestones,
              'registry_cuts': stats, 'peak_active': max(int(cut['peak']) for cut in stats),
              'writer_refusals': max(int(cut['refusals']) for cut in stats),
              'prefixes': prefixes, 'terminal_lines': outcomes, 'terminal': terminals, 'protected_restore': launch,
              'named_route_match': [(m['area'], m['entrance']) for m in actual] == expected,
              'named_positions': arrival_positions, 'coordinates_match': coordinates_ok, 'movement': movement,
              'captured_pairs': captures, 'sheet': sheet.name if sheet else None, 'visual_review': visual_review,
              'log_sha256': hash_file(log_file)}
    (out / f'area-review{suffix}.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Area exit', report['exit'], 'named route', report['named_route_match'], 'paired views', len(captures))


if __name__ == '__main__':
    review(Path(sys.argv[1]).resolve(strict=True), '--natural-exit' in sys.argv[2:])
