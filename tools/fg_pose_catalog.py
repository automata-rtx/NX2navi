"""Build local index fingerprints for the frame-generation pose pass from the player's models.

Run with the shader preparation Python. Set NX2NAVI_FG_POSE_CATALOG to the printed path
when diagnosing animated motion. The output contains only draw identifiers.
"""
import argparse
import json
import struct
from pathlib import Path

import zstd_compat as zstd
from shader_census import sarc


MODELS = ('Player_Child.Player_Child', 'Player_Adult.Player_Adult', 'Npc_Navi.Npc_Navi', 'Npc_Navi.Dm_Npc_Navi',
          'Weapon_Shield_Deku.Weapon_Shield_Deku')
OUTPUT = Path(__file__).resolve().parents[1] / 'build/fg-motion-check/pose-catalog.txt'


def shapes(blob):
    def unpack(fmt, pos):
        return struct.unpack_from('<' + fmt, blob, pos)[0]

    def tagged(pos, tag):
        if blob[pos:pos + 4] != tag:
            raise ValueError(f'Expected {tag!r} at {pos:#x}')

    tagged(0, b'FRES')
    model = unpack('Q', 0x28)
    tagged(model, b'FMDL')
    first = unpack('Q', model + 0x28)
    arena = unpack('Q', unpack('Q', 0xb0) + 8)
    for i in range(unpack('H', model + 106)):
        shape = first + 96 * i
        tagged(shape, b'FSHP')
        tagged(unpack('Q', shape + 16), b'FVTX')
        lods = unpack('Q', shape + 24)
        for j in range(blob[shape + 91]):
            lod = lods + 56 * j
            offset, _, fmt, count, base = struct.unpack_from('<5I', blob, lod + 32)
            width = (1, 2, 4)[fmt]
            end = arena + offset + width * count
            if not count or end > len(blob):
                raise ValueError('Invalid model index range')
            data = memoryview(blob)[arena + offset:end]
            h = 0xcbf29ce484222325
            for byte in data:
                h = ((h ^ byte) * 0x100000001b3) & 0xffffffffffffffff
            yield count, width, base, h


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--romfs', required=True, type=Path)
    folder = parser.parse_args().romfs
    index = {e['path']: e for e in json.loads((folder / 'index.json').read_bytes())['files']}
    with (folder / 'romfs.bin').open('rb') as stream:
        def read(name):
            entry = index[name]
            stream.seek(entry['offset'])
            return stream.read(entry['size'])

        pack = sarc(zstd.decompress(read('Pack/ZsDic.pack.zs')))
        dictionaries = {d.dict_id: d for d in map(zstd.ZstdDict, pack.values())}
        records = {}
        for actor, name in enumerate(MODELS, 1):
            data = read(f'Model/{name}.bfres.zs')
            dictionary = dictionaries.get(zstd.get_frame_info(data).dictionary_id)
            for key in shapes(zstd.decompress(data, zstd_dict=dictionary)):
                records[key] = actor if key not in records else 0  # shared geometry has no unique owner
    lines = [f'{count} {width} {base} {h:016x} {actor}\n'
             for (count, width, base, h), actor in sorted(records.items()) if actor and width in (2, 4)]
    OUTPUT.parent.mkdir(parents=True, exist_ok=True)
    temp = OUTPUT.with_suffix('.tmp')
    temp.write_text('NX2NAVI pose catalog 2\n' + ''.join(lines), encoding='ascii')
    temp.replace(OUTPUT)
    print(f'{len(lines)} unique index ranges in {OUTPUT}')


if __name__ == '__main__':
    main()
