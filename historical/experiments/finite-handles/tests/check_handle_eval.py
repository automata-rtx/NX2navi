"""Compare the compact C evaluator with the extractor's Python oracle."""

import ctypes as c
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
LANE = HERE.parent
ROOT = LANE.parents[2]
RUNTIME = LANE / "source/runtime"
sys.path.insert(0, str(LANE))
from extract import MASK, Unproved, evaluate
from generate_handle_table import KINDS, OPCODES, OPS, encode, emit, table_rows


class Node(c.Structure):
    _fields_ = [("a", c.c_uint16), ("b", c.c_uint16), ("c", c.c_uint16),
                ("op", c.c_uint8), ("original_set", c.c_uint8)]


class Use(c.Structure):
    _fields_ = [("root", c.c_uint16), ("binding", c.c_uint16), ("size", c.c_uint16),
                ("kind", c.c_uint8), ("original_set", c.c_uint8)]


class Program(c.Structure):
    _fields_ = [("nodes", c.POINTER(Node)), ("choices", c.POINTER(c.c_uint16)), ("uses", c.POINTER(Use)),
                ("node_count", c.c_uint16), ("choice_count", c.c_uint16), ("use_count", c.c_uint16)]


Key = c.c_uint8 * 32


class Recipe(c.Structure):
    _fields_ = [("cache_key", Key), ("translated_hash", Key), ("program", Program)]


class Handle(c.Structure):
    _fields_ = [("binding", c.c_uint16), ("index", c.c_uint16), ("kind", c.c_uint8), ("original_set", c.c_uint8)]


class Result(c.Structure):
    _fields_ = [("count", c.c_uint32), ("handles", Handle * 64)]


Read = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint, c.c_uint, c.c_uint, c.c_uint64, c.POINTER(c.c_uint32))


def read_c(lib, program, reader):
    examined = []

    @Read
    def read(_, kind, set_, binding, offset, out):
        examined.append((kind, set_, binding, offset))
        value = reader(("ubo", "ssbo")[kind], binding, offset)
        if value is None:
            return 0
        out[0] = value
        return 1

    result = Result()
    result.count = 456  # Unknown input must invalidate a previously used result.
    if not lib.fh_evaluate(program, read, None, c.byref(result)):
        assert not result.count
        return None, examined
    return [(item.kind, item.original_set, item.binding, item.index) for item in result.handles[:result.count]], examined


def reference(row, reader):
    try:
        result = set()
        for use in row["uses"]:
            values = evaluate(row["nodes"], use["root"], reader)
            if any(value >= use["pool_size"] for value in values):
                return None
            result.update((KINDS[use["kind"]], use.get("original_set", 0), use["original_binding"], value)
                          for value in values)
        return sorted(result) if 0 < len(result) <= 64 else None
    except Unproved:
        return None


def key(text):
    return Key.from_buffer_copy(bytes.fromhex(text))


def program_for(row):
    mapping = {OPCODES[op]: i for i, op in enumerate(OPS, 1)}
    nodes, choices, uses = encode(row)
    n = (Node * len(nodes))(*(Node(a, b, c_, mapping[op], set_) for a, b, c_, op, set_ in nodes))
    h = (c.c_uint16 * len(choices))(*choices)
    u = (Use * len(uses))(*(Use(*use) for use in uses))
    return Program(n, h, u, len(nodes), len(choices), len(uses))


def texture(root, binding=22):
    return {"root": root, "kind": "texture", "pool_size": 32768, "original_binding": binding}


def test_fixture(lib):
    def compare(nodes, root, reader=lambda *_: None):
        row = {"nodes": nodes, "uses": [texture(root)]}
        program = program_for(row)
        actual, calls = read_c(lib, c.byref(program), reader)
        assert actual == reference(row, reader), (nodes, actual, reference(row, reader))
        return actual, calls

    nodes = [("const", 0), ("const", 7), ("ssbo", 1, 0), ("select", 0, 2, 1)]
    assert compare(nodes, 3) == ([(0, 0, 22, 7)], [])
    nodes.extend([("choice", 0, 1), ("select", 4, 2, 1)])
    assert compare(nodes, 5) == (None, [(1, 0, 1, 0)])
    assert compare([("const", 32768)], 0) == (None, [])
    nodes = [("const", i) for i in range(65)] + [("choice", *range(65))]
    assert compare(nodes, 65) == (None, [])

    # Exercise every arithmetic opcode, including operations absent from the present Field corpus.
    arities = {"neg": 1, "not": 1, "logical-not": 1, "uclamp": 3, "sclamp": 3}
    for op in OPS[5:]:
        for args in [(MASK, 1, 8), (0x80000000, 32, 31), (5, 3, 7), (5, 7, 3), (0x7fffffff, 4, MASK)]:
            nodes = [("const", v) for v in (*args, 0x7fff)]
            nodes.extend([(op, *range(arities.get(op, 2))), ("and", 4, 3)])
            compare(nodes, 5)

    # Invalid bytecode cannot introduce a cycle or return a partly accepted result.
    row = {"nodes": [("const", 8), ("const", 9), ("add", 0, 1)], "uses": [texture(0), texture(2)]}
    program = program_for(row)
    program.nodes[2].a = 2
    assert read_c(lib, c.byref(program), lambda *_: None) == (None, [])
    program.nodes[2].op = 255
    assert read_c(lib, c.byref(program), lambda *_: None) == (None, [])


def test_corpus(lib, census):
    rows = table_rows(census)
    count = c.c_size_t.in_dll(lib, "fh_field_recipe_count").value
    recipes = (Recipe * count).in_dll(lib, "fh_field_recipes")
    assert len(rows) == count
    outcomes = {"finite": 0, "missing_read": 0, "known_refusal": 0, "unknown_identity": 0, "known_fixture": 0}

    def modeled(seed):
        def read(kind, binding, offset):
            if kind == "ubo":
                return seed
            index = (binding + offset + seed * 7) & 32767
            return (((offset // 4 + binding) & 4095) << 20) | index
        return read

    for row in rows:
        identity = key(row["translated_sha256"])
        program = lib.fh_find_recipe(recipes, count, key(row["shader_cache_key"]), identity)
        assert program
        identity[0] ^= 1
        assert not lib.fh_find_recipe(recipes, count, key(row["shader_cache_key"]), identity)
        if row["classification"] == "fallback":
            assert not program.contents.use_count
            assert read_c(lib, program, lambda *_: None) == (None, [])
            outcomes["known_refusal"] += 1
            continue
        for reader in [modeled(seed) for seed in (0, 1, 7, 63)] + [lambda *_: None]:
            expected = reference(row, reader)
            actual, calls = read_c(lib, program, reader)
            assert expected == actual, (row["shader_cache_key"], expected, actual)
            assert all(original_set == 0 for _, original_set, _, _ in calls)
            outcomes["finite" if actual else "missing_read"] += 1
        if row["input_id"] == "694759de01d11940101adb98f081860ebb2f41268d6b80cf78ad55f588658d5e":
            words = {("ubo", 25, 0x84): 5, ("ubo", 25, 0x88): 7, ("ubo", 26, 0x2ec): 3,
                     ("ubo", 27, 0x540): 0x12345008, ("ssbo", 18, 24): (37 << 20) | 34000,
                     ("ssbo", 18, 32): (19 << 20) | 1251}
            reader = lambda *parts: words.get(parts)
            actual, calls = read_c(lib, program, reader)
            python_calls = set()

            def oracle_word(kind, binding, offset):
                python_calls.add((int(kind == "ssbo"), 0, binding, offset))
                return words.get((kind, binding, offset))

            assert actual == reference(row, oracle_word)
            assert {(kind, index) for kind, _, _, index in actual} == {(0, 1251), (0, 32767), (1, 19), (1, 37)}
            assert set(calls) == python_calls
            outcomes["known_fixture"] += 1

    for row in census["shaders"]:
        if row["classification"] in ("finite", "fallback"):
            continue
        assert not lib.fh_find_recipe(recipes, count, key(row["shader_cache_key"]), Key())
        outcomes["unknown_identity"] += 1
    assert outcomes["known_fixture"] == 1
    assert outcomes["finite"] >= count and outcomes["missing_read"] >= count - outcomes["known_refusal"]
    return outcomes


def main():
    c.windll.kernel32.SetErrorMode(0x0001 | 0x0002 | 0x8000)
    census = json.loads((LANE / "field-census.json").read_bytes())
    table = RUNTIME / "finite_handle_table.c"
    assert table.read_bytes() == emit(census), "generated Field table is stale"
    manifest = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    clang = Path(json.loads(manifest.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    with tempfile.TemporaryDirectory(prefix="finite-eval-", dir=HERE) as folder:
        dll = Path(folder) / "finite_handle_check.dll"
        subprocess.run([str(clang), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=all", "-shared", "-Wl,--export-all-symbols", "-o", str(dll),
                        str(RUNTIME / "finite_handle_eval.c"), str(table)], env=env, check=True)
        lib = c.CDLL(str(dll))
        lib.fh_evaluate.argtypes = [c.POINTER(Program), Read, c.c_void_p, c.POINTER(Result)]
        lib.fh_evaluate.restype = c.c_int
        lib.fh_find_recipe.argtypes = [c.POINTER(Recipe), c.c_size_t, c.POINTER(c.c_uint8), c.POINTER(c.c_uint8)]
        lib.fh_find_recipe.restype = c.POINTER(Program)
        try:
            outcomes = test_corpus(lib, census)
            test_fixture(lib)
        finally:
            # Windows keeps a loaded DLL open until it is unloaded.
            c.windll.kernel32.FreeLibrary.argtypes = [c.c_void_p]
            c.windll.kernel32.FreeLibrary(lib._handle)
    print(f"C and Python agree on {outcomes}, plus arithmetic, bounded sets, and malformed inputs.")


if __name__ == "__main__":
    main()
