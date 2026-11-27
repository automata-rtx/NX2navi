"""Summarize bounded D32 alias observations from existing protected logs."""
import argparse
import gzip
import json
from pathlib import Path


MARKER = 'resource-core d32-alias '


def typed(value):
    if ',' in value:
        return [typed(v) for v in value.split(',')]
    try:
        return int(value, 0)
    except ValueError:
        return value


def parse(lines):
    pairs = {}
    pending = None
    for line in lines:
        _, found, detail = line.partition(MARKER)
        if not found:
            continue
        tag, *fields = detail.split()
        row = {key: typed(value) for key, value in (field.split('=', 1) for field in fields)}
        witness = row.pop('witness')
        if tag == 'pair':
            assert witness not in pairs and 1 <= witness <= 4
            pairs[witness] = {'cut': row, 'operands': {}, 'later': []}
            pending = (witness, pairs[witness]['operands'], 2)
        elif tag == 'later':
            pair = pairs[witness]
            assert (row['scene'], row['ordinal']) > (pair['cut']['scene'], pair['cut']['ordinal'])
            pair['later'].append(row)
            pending = (witness, row, 1)
        elif tag == 'operand':
            expect, destination, count = pending
            assert expect == witness
            role = row.pop('role')
            destination[role if count == 2 or destination is pairs[witness]['operands'] else 'operand'] = row
            pending = (expect, destination, count - 1) if count > 1 else None
    assert pending is None
    for pair in pairs.values():
        assert set(pair['operands']) == {'sample', 'attachment'}
        sample = pair['operands']['sample']
        target = pair['operands']['attachment']
        assert sample['image'] != target['image'] and sample['format'] == target['format'] == 126
        cut = pair['cut']
        pair['missing_evidence'] = [name for name, known in (
            ('exact authored sample origin', sample['origin_known']),
            ('sample mapping', sample['mapped']), ('attachment mapping', target['mapped']),
            ('attachment view', cut['pass_known']), ('native memory geometry', cut['physical_known']),
            ('meaningful guest extent', cut['logical_geometry_known']),
            ('sample initialized seed', any(sample['seed'])), ('attachment initialized seed', any(target['seed'])),
            ('qualified draw write', cut['qualified_write'] if cut['selected_depth_write'] else True),
            ('later original demand joined to physical birth or backing', any(
                e['kind'] != 'clear' and (e['physical_same'] or e['backing_overlap']) for e in pair['later'])),
        ) if not known]
    return {'observed': bool(pairs), 'pairs': pairs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('logs', type=Path, nargs='+')
    parser.add_argument('-o', '--output', required=True, type=Path)
    args = parser.parse_args()
    reports = {}
    for path in args.logs:
        open_log = gzip.open if path.suffix == '.gz' else open
        with open_log(path, 'rt', encoding='utf-8', errors='replace') as records:
            reports[str(path)] = parse(records)
    args.output.write_text(json.dumps(reports, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
