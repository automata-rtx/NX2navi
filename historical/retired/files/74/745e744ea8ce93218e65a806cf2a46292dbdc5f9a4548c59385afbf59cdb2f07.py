"""Record the direct native provider selected at actual in-world bindings."""
import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re


def examine(run):
    proof = json.loads((run / 'run.json').read_bytes())
    assert proof['exit_code'] == 0 and proof['world_loaded'] and proof['verified_executable_unchanged']
    assert all(proof[k] for k in ('save_inputs_unchanged', 'player_save_unchanged', 'player_ini_unchanged'))
    world = False
    counts, owned, authored = Counter(), {}, {}
    with gzip.open(run / 'game.log.gz', 'rt', encoding='utf-8', errors='replace') as log:
        for line in log:
            world |= 'world clock starts at present ' in line
            if not world or 'resource-core direct-native sample issued ' not in line:
                continue
            row = dict(re.findall(r'(\w+)=([^\s]+)', line))
            chosen = row.get('source', '0')
            classification = {'0': 'custody', '1': 'mapped', '2': 'opaque'}[chosen]
            key = f'{classification}-Vk{row["format"]}'
            counts[key] += 1
            if chosen == '0':
                continue
            assert all(int(row[key], 0) for key in ('part', 'owner', 'layout', 'registration', 'authored_serial'))
            assert int(row['usage'], 0) & 4 and int(row['image'], 16) and int(row['view'], 16)
            assert bool(int(row['mapping'])) == (chosen == '1')
            owned.setdefault(key, row)
            if int(row['gpu_owned']) and int(row['writer']):
                authored.setdefault(key, row)
    return {'executable': proof['executable_sha256'], 'world_issues': dict(counts), 'first_owned_bindings': owned,
            'first_owned_with_gpu_writer': authored}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gameplay', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    runs = args.gameplay / 'diagnostic-runs'
    result = {scene: examine(runs / f'{scene}-sync-no-pipe-prebuild-stock-visuals-image-producers-native-game-aa')
              for scene in ('field', 'kokiri')}
    assert result['field']['executable'] == result['kokiri']['executable']
    args.output.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
