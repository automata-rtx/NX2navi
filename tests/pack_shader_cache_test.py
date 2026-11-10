"""tools/pack_shader_cache.py on a fake shader cache: the pack layout gfx_shader.c reads (sorted index, bounds, data),
loose files folded in and deleted, a second run merging new loose files, a loose file winning over its packed copy,
malformed files skipped and --keep. No game files; stdlib only.

Run: python tests/pack_shader_cache_test.py
"""
import hashlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import pack_shader_cache as psc  # noqa: E402

USE = struct.pack('<5I', 0x4d554b54, 1, 3, 0, 1)   # gfx_shader.c use_store


def name(seed):
    return hashlib.sha256(seed.encode()).hexdigest()


def read_pack(path):
    """{(kind, name hex): bytes}, checking what gfx_shader.c pack_open checks."""
    b = path.read_bytes()
    assert b[:8] == psc.MAGIC
    count = struct.unpack_from('<I', b, 8)[0]
    out, last = {}, None
    for i in range(count):
        nm, kind, size, offset = struct.unpack_from('<32sIIQ', b, 16 + 48 * i)
        assert offset + size <= len(b) and offset >= 16 + 48 * count
        assert last is None or (last[0], last[1]) < (kind, nm), 'index not sorted by (kind, name)'
        last = (kind, nm)
        out[(kind, nm.hex())] = b[offset:offset + size]
    return out


class PackTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cache = Path(self.tmp.name) / 'shader-cache'
        (self.cache / 'in').mkdir(parents=True)

    def tearDown(self):
        self.tmp.cleanup()

    def shader(self, seed, spv=b'\x03\x02\x23\x07spirv', res=b'{"x":1}'):
        k = name(seed)
        (self.cache / f'{k}.spv').write_bytes(spv + seed.encode())
        (self.cache / f'{k}.res.json').write_bytes(res)
        (self.cache / f'{name("use" + seed)}.use').write_bytes(USE)
        (self.cache / 'in').mkdir(exist_ok=True)   # in_store makes it again after a pack removed it
        (self.cache / 'in' / f'{name("in" + seed)}.in').write_bytes(b'TKSI' + seed.encode())
        return k

    def test_pack_holds_every_file_and_deletes_the_loose_ones(self):
        keys = [self.shader(str(i)) for i in range(50)]
        (self.cache / 'notes.txt').write_text('kept')
        (self.cache / f'{keys[0]}.code').write_bytes(b'kept too')
        n, new, skipped, _ = psc.pack(self.cache)
        self.assertEqual((n, new, skipped), (200, 200, 0))
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(1, keys[3])], b'\x03\x02\x23\x07spirv3')
        self.assertEqual(got[(2, keys[3])], b'{"x":1}')
        self.assertEqual(got[(3, name('use3'))], USE)
        self.assertEqual(got[(4, name('in3'))], b'TKSI3')
        left = sorted(p.name for p in self.cache.iterdir())
        self.assertEqual(left, sorted([psc.PACK, '.pack.lock', 'notes.txt', f'{keys[0]}.code']))

    def test_second_run_merges_new_loose_files_and_loose_wins(self):
        a = self.shader('a')
        psc.pack(self.cache)
        b = self.shader('b')
        (self.cache / f'{a}.res.json').write_bytes(b'{"newer":1}')
        n, new, _, _ = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(n, 8)
        self.assertEqual(new, 5)
        self.assertEqual(got[(2, a)], b'{"newer":1}')
        self.assertEqual(got[(1, b)], b'\x03\x02\x23\x07spirvb')

    def test_malformed_files_are_skipped_or_replaced_by_the_packed_copy(self):
        a = self.shader('a')
        psc.pack(self.cache)
        (self.cache / f'{name("usea")}.use').write_bytes(b'short')   # bad loose copy: the packed one stays
        (self.cache / f'{name("bad")}.use').write_bytes(b'short')    # bad and nowhere else: skipped
        (self.cache / f'{name("empty")}.spv').write_bytes(b'')
        n, _, skipped, _ = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(3, name('usea'))], USE)
        self.assertNotIn((3, name('bad')), got)
        self.assertEqual((n, skipped), (4, 2))
        self.assertTrue((self.cache / f'{name("bad")}.use').exists())   # never deleted unless packed

    def test_keep_leaves_the_loose_files(self):
        k = self.shader('a')
        psc.pack(self.cache, keep=True)
        self.assertTrue((self.cache / f'{k}.spv').exists())
        self.assertEqual(len(read_pack(self.cache / psc.PACK)), 4)

    @unittest.skipIf(psc.zstd is None, 'Python 3.14 required for compressed rebuild inputs')
    def test_compress_inputs_and_restore_old_reader_layout(self):
        raw = b'TKSI' + bytes(range(100)) * 32
        keys = [name(s) for s in ('a', 'b')]
        for key in keys:
            (self.cache / 'in' / (key + '.in')).write_bytes(raw)
        (self.cache / (keys[0] + '.spv')).write_bytes(raw)
        path = self.cache / psc.PACK
        psc.pack(self.cache, raw_inputs=True)
        old = path.read_bytes()
        psc.pack(self.cache)
        entries = read_pack(path)
        compressed = entries[4, keys[0]]
        self.assertLess(len(compressed), len(raw))
        self.assertEqual(psc.zstd.decompress(compressed), raw)
        self.assertEqual(entries[1, keys[0]], raw)
        self.assertEqual(len(set(psc.read_pack(path).values())), 2)
        psc.pack(self.cache, raw_inputs=True)
        self.assertEqual(path.read_bytes(), old)

    @unittest.skipIf(psc.zstd is None, 'Python 3.14 required for compressed rebuild inputs')
    def test_bad_input_frame_aborts_raw_restore(self):
        key = name('corrupt')
        (self.cache / 'in' / (key + '.in')).write_bytes(b'TKSI' + bytes(1000))
        psc.pack(self.cache)
        path = self.cache / psc.PACK
        damaged = bytearray(path.read_bytes())
        damaged[-1] ^= 1
        path.write_bytes(damaged)
        with self.assertRaises((ValueError, psc.zstd.ZstdError)):
            psc.pack(self.cache, raw_inputs=True)
        self.assertEqual(path.read_bytes(), damaged)

    def test_existing_pack_without_loose_files_is_compacted_once(self):
        path = self.cache / psc.PACK
        keys = sorted(bytes.fromhex(name(s)) for s in ('a', 'b'))
        data = b'shader' * 50
        start = 16 + 48 * len(keys)
        entries = [struct.pack('<32sIIQ', key, 1, len(data), start + i * len(data)) for i, key in enumerate(keys)]
        path.write_bytes(psc.MAGIC + struct.pack('<II', 2, 0) + b''.join(entries) + data * 2)
        self.assertEqual(psc.pack(self.cache), (2, 0, 0, start + len(data)))
        self.assertEqual(len(set(psc.read_pack(path).values())), 1)
        self.assertEqual(list(read_pack(path).values()), [data, data])
        with patch.object(psc.os, 'replace', side_effect=AssertionError('rewrote a compact pack')):
            psc.pack(self.cache)

        # Overriding one alias must leave its neighbour's bytes in the pack.
        (self.cache / (keys[0].hex() + '.spv')).write_bytes(data[::-1])
        psc.pack(self.cache)
        self.assertEqual(list(read_pack(path).values()), [data[::-1], data])

    def test_digest_collision_requires_identical_bytes(self):
        expected = {(1, name(s)): data for s, data in [('a', b'A' * 200), ('b', b'B' * 200), ('c', b'A' * 200)]}
        for (_, key), data in expected.items():
            (self.cache / (key + '.spv')).write_bytes(data)
        with patch.object(psc.hashlib, 'sha256') as digest:
            digest.return_value.digest.return_value = bytes(32)
            psc.pack(self.cache)
        self.assertEqual(read_pack(self.cache / psc.PACK), expected)
        self.assertEqual(len(set(psc.read_pack(self.cache / psc.PACK).values())), 2)

    def test_interrupted_repack_preserves_pack_and_loose_inputs(self):
        self.shader('a')
        psc.pack(self.cache)
        path = self.cache / psc.PACK
        original = path.read_bytes()
        key = self.shader('b')
        with patch.object(psc.os, 'replace', side_effect=PermissionError), self.assertRaises(PermissionError):
            psc.pack(self.cache)
        self.assertEqual(path.read_bytes(), original)
        self.assertTrue((self.cache / (key + '.spv')).exists())
        self.assertFalse(path.with_suffix('.pack.tmp').exists())
        self.assertEqual(psc.pack(self.cache)[:3], (8, 4, 0))

    def test_a_broken_pack_is_rebuilt_from_the_loose_files(self):
        self.shader('a')
        (self.cache / psc.PACK).write_bytes(b'garbage')
        n, _, _, _ = psc.pack(self.cache)
        self.assertEqual(n, 4)


if __name__ == '__main__':
    unittest.main()
