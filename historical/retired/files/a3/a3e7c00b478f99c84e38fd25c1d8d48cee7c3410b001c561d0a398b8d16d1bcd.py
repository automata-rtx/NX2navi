"""Summarize issued named 3D views and actual stock volume copies from protected logs."""
import argparse
import gzip
import json
from pathlib import Path
import re


def audit(path):
    views, writes = {}, {}
    issued_images = []
    pooled_reachability = []
    with gzip.open(path, 'rt', encoding='utf-8', errors='replace') as stream:
        for line in stream:
            fields = dict(re.findall(r'(\w+)=([^\s]+)', line))
            if 'resource-core volume-sample issued ' in line:
                mode = fields['mode']
                if mode == 'pooled-shader':
                    pooled_reachability.append(int(fields['frame']))
                    continue
                issued_images.append(fields)
                extent = [int(fields[k]) for k in ('width', 'height', 'depth')]
                key = (mode, fields['address'], fields['format'], tuple(extent), fields.get('origin', 'unobserved'))
                entry = views.setdefault(key, {'mode': mode, 'address': fields['address'], 'format': int(fields['format']),
                    'extent': extent, 'origin': fields.get('origin'), 'first': fields, 'reported_issues': 0})
                entry['last'] = fields
                entry['reported_issues'] += 1
            elif 'resource-core buffer-image emitted copy=b2t' in line and int(fields.get('depth', '0')) > 1:
                key = (fields['format'], fields['width'], fields['height'], fields['depth'], fields['image'])
                writes[key] = {'emitted_write': fields}
            elif 'resource-core transfer-census emitted copy=b2t' in line and int(fields.get('dst_nz', '0')) > 1:
                key = (fields['dst_format'], fields['dst_w'], fields['dst_h'], fields['dst_nz'], fields['dst_image'])
                writes.setdefault(key, {})['destination_address'] = fields['dst_address']
    for key, item in writes.items():
        write = item.get('emitted_write')
        address = item.get('destination_address')
        later_reads = []
        if write and address:
            write_position = (int(write['scene']), int(write['ordinal']))
            for row in issued_images:
                if (row['image'], row['address'], row['format'], row['width'], row['height'], row['depth']) != (
                    key[4], address, *key[:4]):
                    continue
                if (int(row['scene']), int(row['ordinal'])) > write_position:
                    later_reads.append(row)
        item['later_matching_image_address_and_shape'] = len(later_reads)
        item['same_writer_sample_observed'] = any(row.get('origin') == 'native-image' and
            row.get('writer') == write['scene'] for row in later_reads)
    return {'path': str(path), 'named_issued_views': list(views.values()), 'emitted_volume_writes': list(writes.values()),
            'pooled_shader_reachability_frames': pooled_reachability}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gameplay_dir', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    receipts = {p.parent.name.split('-', 1)[0]: audit(p) for p in sorted(args.gameplay_dir.glob('*/game.log.gz'))}
    assert receipts.keys() == {'field', 'kokiri'}
    for run in receipts.values():
        assert any(r['format'] == 122 and r['extent'] == [8, 8, 8] for r in run['named_issued_views'])
        assert any(w.get('emitted_write', {}).get('copied_bytes') == '131072' for w in run['emitted_volume_writes'])
    assert any(r['mode'] == 'flat-derived' and r['extent'] == [4, 4, 1] for r in receipts['kokiri']['named_issued_views'])
    args.output.write_text(json.dumps(receipts, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
