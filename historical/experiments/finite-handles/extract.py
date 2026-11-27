"""Extract finite material-handle expressions from cached SPIR-V without running the game."""

import argparse
from array import array
from collections import Counter, defaultdict
from dataclasses import dataclass
from hashlib import sha256
from itertools import product
import json
from pathlib import Path
import struct


class Unproved(Exception):
    pass


@dataclass(frozen=True)
class Module:
    instructions: tuple

    @classmethod
    def read(cls, blob):
        words = array("I")
        words.frombytes(blob)
        if len(words) < 5 or words[0] != 0x07230203:
            raise Unproved("invalid SPIR-V header")
        instructions = []
        index = 5
        while index < len(words):
            length, opcode = words[index] >> 16, words[index] & 65535
            if length == 0 or index + length > len(words):
                raise Unproved("truncated SPIR-V instruction")
            instructions.append((opcode, tuple(words[index + 1:index + length])))
            index += length
        return cls(tuple(instructions))


# Instructions accepted by the evaluator name their exact interpretation of a word.
UNARY = {126: "neg", 168: "logical-not", 200: "not"}
BINARY = {
    128: "add", 130: "sub", 132: "mul", 164: "eq", 165: "ne",
    166: "logical-or", 167: "logical-and", 170: "eq", 171: "ne",
    172: "ugt", 173: "sgt", 174: "uge", 175: "sge",
    176: "ult", 177: "slt", 178: "ule", 179: "sle",
    194: "shr", 195: "ashr", 196: "shl", 197: "or", 198: "xor", 199: "and",
}
DEFS = {12, 41, 42, 43, 46, 59, 61, 65, 66, 83, 124, 169, 245, *UNARY, *BINARY}
EXTENDED_INTEGER = {38: "umin", 39: "smin", 41: "umax", 42: "smax", 44: "uclamp", 45: "sclamp"}
MASK = 0xffffffff
MAX_VALUES = 64
MAX_NODES = 1024


class Extractor:
    def __init__(self, module, reflection):
        self.types = {}
        self.defs = {}
        self.decorations = defaultdict(dict)
        self.members = defaultdict(dict)
        self.imports = {}
        self.blocks = {}
        self.block_function = {}
        self.function_entries = {}
        self.predecessors = defaultdict(set)
        self.block_successors = {}
        self.reachable = set()
        self.stores = defaultdict(list)
        self.escaped = set()
        self.pool = {}
        self.uses = []
        self.nodes = []
        self.intern = {}
        self.memo = {}
        self.reaching = {}
        self.active = set()
        self.buffers = {
            (category, row["binding"]): row
            for category, name in (("ubo", "cbufs"), ("ssbo", "sbufs"))
            for row in reflection.get(name, ())
        }
        function = block = None
        for op, a in module.instructions:
            if op in (20, 21, 22, 23, 25, 26, 28, 29, 30, 32):
                self.types[a[0]] = (op, a[1:])
            elif op == 11:
                self.imports[a[0]] = b"".join(struct.pack("<I", x) for x in a[1:]).split(b"\0")[0]
            elif op == 71 and len(a) > 2:
                self.decorations[a[0]][a[1]] = a[2]
            elif op == 71:
                self.decorations[a[0]][a[1]] = True
            elif op == 72 and len(a) > 3:
                self.members[a[0], a[1]][a[2]] = a[3]
            elif op == 54:
                function = a[1]
            elif op == 248:
                block = a[0]
                self.function_entries.setdefault(function, block)
                self.block_function[block] = function
                self.blocks[block] = []
            elif op == 56:
                function = block = None
            position = len(self.blocks[block]) if block is not None else -1
            if op in DEFS:
                self.defs[a[1]] = (op, a, block, position)
            if block is not None:
                self.blocks[block].append((op, a))
                if op == 62:
                    self.stores[a[0]].append((block, position, a[1]))
        self._control_flow()
        self._pool_accesses()

    def _control_flow(self):
        locals_ = {
            id_ for id_, (op, a, _, _) in self.defs.items() if op == 59 and a[2] == 7
        }
        for block, instructions in self.blocks.items():
            for op, a in instructions:
                # Loads and stores may use the scalar function variable directly.
                # Any other reference might pass or alias its pointer.
                if op in (59, 61):
                    operands = a[3:]
                elif op == 62:
                    operands = a[1:]
                elif op == 8:   # debug line and column are literals
                    operands = ()
                else:
                    operands = self._referenced_words(op, a)
                self.escaped.update(locals_.intersection(operands))
            for op, a in reversed(instructions):
                if op in (0, 8, 317):
                    continue
                if op == 249:
                    successors = a[:1]
                elif op == 250:
                    successors = a[1:3]
                elif op == 251:
                    # Only translated 32-bit switches are supported. Unknown
                    # selector widths disable extraction for the function.
                    selector = self.defs.get(a[0])
                    if selector is None or self.types.get(selector[1][0]) not in (
                        (21, (32, 0)), (21, (32, 1))
                    ):
                        successors = None
                    else:
                        successors = a[1:2] + a[3::2]
                elif op in (252, 253, 254, 255, 4416):
                    successors = ()
                else:
                    successors = None
                self.block_successors[block] = successors
                break
        for function, entry in self.function_entries.items():
            todo = [entry]
            visited = set()
            while todo:
                block = todo.pop()
                if block in visited:
                    continue
                visited.add(block)
                targets = self.block_successors.get(block)
                if targets is None or self.block_function.get(block) != function:
                    break
                todo.extend(targets)
            else:
                self.reachable.update(visited)
                for block in visited:
                    for target in self.block_successors[block]:
                        self.predecessors[target].add(block)

    def _pool_accesses(self):
        for id_, (op, a, _, _) in self.defs.items():
            if op != 59 or a[2] != 0:
                continue
            pointer = self.types.get(a[0])
            target = self.types.get(pointer[1][1]) if pointer else None
            if not target or target[0] != 28:
                continue
            element, length = target[1]
            kind = self.types.get(element, (None, ()))[0]
            size = self._literal(length)
            if (kind, size) in ((25, 32768), (26, 4096)):
                row = dict(kind="texture" if kind == 25 else "sampler", pool_size=size,
                           original_set=self.decorations[id_].get(34),
                           original_binding=self.decorations[id_].get(33))
                if kind == 25:
                    fields = ("dimension", "depth", "arrayed", "multisampled", "sampled", "format")
                    row["image_type"] = dict(zip(fields, self.types[element][1][1:7], strict=True))
                self.pool[id_] = row
        for block, instructions in self.blocks.items():
            for position, (op, a) in enumerate(instructions):
                mentioned = self.pool.keys() & set(self._referenced_words(op, a))
                if not mentioned:
                    continue
                if op in (65, 66) and len(a) == 4 and a[2] in mentioned and len(mentioned) == 1:
                    variable, index = a[2:]
                    self.uses.append((block, position, a[1], variable, index))
                else:
                    # A literal can share an ID's number. A conservative refusal
                    # here is preferable to silently losing an access.
                    for variable in sorted(mentioned):
                        self.uses.append((block, position, None, variable, None))

    @staticmethod
    def _referenced_words(op, a):
        # Strip literal operands from the emitted instructions that can cause
        # false pointer-use reports. Keep unknown layouts conservative.
        if op in (0, 8, 317):
            return ()
        if op == 12:   # extended-instruction number
            return a[:3] + a[4:]
        if op == 79:   # vector shuffle components
            return a[:4]
        if op == 81:   # composite extract indices
            return a[:3]
        if op == 82:   # composite insert indices
            return a[:4]
        if op == 247:  # selection control mask
            return a[:1]
        if op == 250:  # branch weights
            return a[:3]
        return a

    def _literal(self, id_):
        op, a, _, _ = self.defs.get(id_, (None, (), None, None))
        if op in (41, 42, 46):
            return int(op == 41)
        if op == 43 and len(a) == 3:
            return a[2]
        return None

    def _node(self, *node):
        if node not in self.intern:
            if len(self.nodes) >= MAX_NODES:
                raise Unproved("expression size limit")
            self.intern[node] = len(self.nodes)
            self.nodes.append(node)
        return self.intern[node]

    def _choice(self, choices):
        choices = tuple(sorted(set(choices)))
        if not choices:
            raise Unproved("no value reaches this use")
        return choices[0] if len(choices) == 1 else self._node("choice", *choices)

    def _scalar(self, type_id):
        kind, args = self.types.get(type_id, (None, ()))
        if kind == 20 or kind in (21, 22) and args[0] == 32:
            return
        raise Unproved("unsupported value width")

    def _local_values(self, variable, block, position):
        key = variable, block, position
        if key in self.reaching:
            return self.reaching[key]
        definition = self.defs[variable]
        if variable in self.escaped or self.block_function[definition[2]] != self.block_function[block]:
            raise Unproved("local pointer escapes")
        todo = [(block, position)]
        seen = set()
        values = set()
        entry = self.function_entries[self.block_function[block]]
        while todo:
            current, limit = todo.pop()
            if (current, limit) in seen:
                continue
            seen.add((current, limit))
            candidate = next((
                item for item in reversed(self.stores[variable])
                if item[0] == current and item[1] < limit
            ), None)
            if candidate is not None:
                values.add(candidate[2])
            elif current == entry:
                if len(definition[1]) < 4:
                    raise Unproved("uninitialized reaching local")
                values.add(definition[1][3])
            else:
                todo.extend((pred, len(self.blocks[pred])) for pred in self.predecessors[current])
        self.reaching[key] = values
        return values

    def _buffer_load(self, pointer):
        op, a, _, _ = self.defs.get(pointer, (None, (), None, None))
        if op not in (65, 66):
            raise Unproved("indirect or unsupported load pointer")
        base, *indices = a[2:]
        variable = self.defs.get(base)
        if not variable or variable[0] != 59 or variable[1][2] not in (2, 12):
            raise Unproved("load depends on invocation input or unsupported memory")
        storage = variable[1][2]
        typ = self.types[variable[1][0]][1][1]
        category = "ssbo" if storage == 12 or 3 in self.decorations[typ] else "ubo"
        location = self.decorations[base]
        binding = location.get(33)
        if location.get(34) != 0 or (category, binding) not in self.buffers:
            raise Unproved("buffer reflection mismatch")
        if category == "ssbo" and self.buffers[category, binding].get("flags", 0) & 1:
            raise Unproved("storage buffer may be written by this stage")
        offset = self._node("const", 0)
        for index in indices:
            kind, args = self.types.get(typ, (None, ()))
            constant = self._literal(index)
            if kind == 30:
                if constant is None or not 0 <= constant < len(args) or 35 not in self.members[typ, constant]:
                    raise Unproved("unproved buffer member layout")
                term = self._node("const", self.members[typ, constant][35])
                typ = args[constant]
            elif kind in (23, 28, 29):
                stride = 4 if kind == 23 else self.decorations[typ].get(6)
                if not stride:
                    raise Unproved("unproved buffer array stride")
                count = args[1] if kind == 23 else self._literal(args[1]) if kind == 28 else None
                if constant is not None and count is not None and constant >= count:
                    raise Unproved("out-of-range constant index")
                if constant is None and (category == "ubo" or kind != 29):
                    raise Unproved("unproved bounds for buffer index")
                term = self._node("offset-mul", self.value(index), self._node("const", stride))
                typ = args[0]
            else:
                raise Unproved("unsupported buffer element type")
            offset = self._node("offset-add", offset, term)
        kind, args = self.types.get(typ, (None, ()))
        if kind not in (21, 22) or args[0] != 32:
            raise Unproved("load does not read one 32-bit word")
        return self._node(category, binding, offset)

    def value(self, id_):
        if id_ in self.memo:
            return self.memo[id_]
        if id_ in self.active:
            raise Unproved("loop-carried value")
        if len(self.active) >= 64:
            raise Unproved("expression depth limit")
        self.active.add(id_)
        try:
            result = self._value(id_)
            self.memo[id_] = result
            return result
        finally:
            self.active.remove(id_)

    def _value(self, id_):
        if id_ not in self.defs:
            raise Unproved("unrecognized value producer")
        op, a, block, position = self.defs[id_]
        self._scalar(a[0])
        literal = self._literal(id_)
        if literal is not None:
            return self._node("const", literal)
        if block not in self.reachable:
            raise Unproved("unsupported or unreachable value block")
        if op == 61:
            if len(a) > 3 and a[3] & ~2:
                raise Unproved("unsupported memory access flags")
            pointer = self.defs.get(a[2])
            if pointer and pointer[0] == 59 and pointer[1][2] == 7:
                return self._choice(self.value(x) for x in self._local_values(a[2], block, position))
            return self._buffer_load(a[2])
        if op in (83, 124):
            return self.value(a[2])
        if op in UNARY:
            return self._node(UNARY[op], self.value(a[2]))
        if op in BINARY:
            return self._node(BINARY[op], self.value(a[2]), self.value(a[3]))
        if op == 169:
            yes, no = self.value(a[3]), self.value(a[4])
            try:
                condition = self.value(a[2])
            except Unproved:
                return self._choice((yes, no))
            return self._node("select", condition, yes, no)
        if op == 245:
            sources = dict(zip(a[3::2], a[2::2], strict=True))
            return self._choice(self.value(sources[pred]) for pred in self.predecessors[block])
        if op == 12 and self.imports.get(a[2]) == b"GLSL.std.450":
            if a[3] in EXTENDED_INTEGER:
                return self._node(EXTENDED_INTEGER[a[3]], *(self.value(arg) for arg in a[4:]))
            raise Unproved(f"unsupported GLSL extended instruction {a[3]}")
        raise Unproved(f"unsupported value opcode {op}")

    def extract(self):
        uses = []
        for block, position, access, pool, index in self.uses:
            row = dict(block=block, instruction=position, access=access, **self.pool[pool])
            if block not in self.reachable:
                row["fallback"] = "unsupported or unreachable access block"
            elif index is None:
                row["fallback"] = "unrecognized pool use"
            else:
                try:
                    row["root"] = self.value(index)
                except Unproved as exc:
                    row["fallback"] = str(exc)
            uses.append(row)
        return {
            "all_pool_uses_proved": bool(uses) and all("root" in use for use in uses),
            "buffers": [
                dict(kind=kind, original_set=0, **row)
                for (kind, _), row in sorted(self.buffers.items())
            ],
            "nodes": self.nodes,
            "uses": uses,
        }


def evaluate(nodes, root, read_word):
    """Evaluate possible 32-bit values against a caller-certified descriptor snapshot."""
    memo = {}

    def signed(x):
        return x if x < 0x80000000 else x - 0x100000000

    def evaluate_node(id_):
        if id_ in memo:
            return memo[id_]
        op, *args = nodes[id_]
        if op == "const":
            values = {args[0]}
        elif op in ("ubo", "ssbo"):
            values = {read_word(op, args[0], offset) for offset in evaluate_node(args[1])}
            if any(not isinstance(value, int) or not 0 <= value <= MASK for value in values):
                raise Unproved("buffer word unavailable")
        elif op == "choice":
            values = set().union(*(evaluate_node(arg) for arg in args))
        elif op == "select":
            values = set().union(*(evaluate_node(args[1 if condition else 2])
                                   for condition in evaluate_node(args[0])))
        else:
            values = {apply(op, *items) for items in product(*(evaluate_node(arg) for arg in args))}
        if len(values) > MAX_VALUES:
            raise Unproved("too many candidate handles")
        memo[id_] = values
        return values

    def apply(op, a, b=None, c=None):
        if op in ("offset-add", "offset-mul"):
            value = a + b if op == "offset-add" else a * b
            if a >= 0x80000000 or value > MASK:
                raise Unproved("buffer offset overflow")
            return value
        if op in ("shr", "ashr", "shl") and b >= 32:
            raise Unproved("undefined shift count")
        if op in ("uclamp", "sclamp"):
            convert = signed if op == "sclamp" else int
            value, lower, upper = map(convert, (a, b, c))
            if lower > upper:
                raise Unproved("undefined clamp bounds")
            return min(max(value, lower), upper) & MASK
        return ({
            "neg": lambda: -a, "not": lambda: ~a, "logical-not": lambda: not a,
            "add": lambda: a + b, "sub": lambda: a - b, "mul": lambda: a * b,
            "and": lambda: a & b, "or": lambda: a | b, "xor": lambda: a ^ b,
            "shl": lambda: a << b, "shr": lambda: a >> b, "ashr": lambda: signed(a) >> b,
            "logical-or": lambda: bool(a or b), "logical-and": lambda: bool(a and b),
            "eq": lambda: a == b, "ne": lambda: a != b,
            "ugt": lambda: a > b, "sgt": lambda: signed(a) > signed(b),
            "uge": lambda: a >= b, "sge": lambda: signed(a) >= signed(b),
            "ult": lambda: a < b, "slt": lambda: signed(a) < signed(b),
            "ule": lambda: a <= b, "sle": lambda: signed(a) <= signed(b),
            "umin": lambda: min(a, b), "umax": lambda: max(a, b),
            "smin": lambda: min(signed(a), signed(b)), "smax": lambda: max(signed(a), signed(b)),
        }[op]()) & MASK

    return evaluate_node(root)


@dataclass(frozen=True)
class CaptureShader:
    translated: bytes
    input_id: bytes


def capture(path):
    header = struct.Struct("<10Q")
    counts = struct.Struct("<23Q")
    binding = struct.Struct("<44Q")
    producer = struct.Struct("<10Q")
    identified = defaultdict(set)
    weights = Counter()
    with path.open("rb") as stream:
        if header.unpack(stream.read(header.size))[:4] != (
            0x3150524f43584e32, binding.size, producer.size, counts.size
        ):
            raise ValueError("unexpected capture format")
        startup, world = (counts.unpack(stream.read(counts.size)) for _ in range(2))
        for phase, count in enumerate((startup, world)):
            for _ in range(count[8] + count[9]):
                row = binding.unpack(stream.read(binding.size))
                if phase == 1 and row[0] == 0:
                    cache, translated, input_id = (struct.pack("<4Q", *row[i:i+4]) for i in (32, 36, 40))
                    weights[cache] += row[12]
                    identified[cache].add(CaptureShader(translated, input_id))
            stream.seek(count[21] * producer.size, 1)
    return identified, weights, world


def pipeline_inputs(path):
    ids = Counter()
    with path.open("rb") as stream:
        magic, version, size = struct.unpack("<8sII", stream.read(16))
        if magic != b"NX2NPKEY" or version != 4 or size < 104:
            raise ValueError("unexpected pipeline key file format")
        while record := stream.read(size):
            if len(record) != size:
                raise ValueError("truncated pipeline key record")
            fragment, task = struct.unpack_from("<2I", record, 96)
            if fragment not in (0, 1) or task not in (0, 1):
                raise ValueError("invalid stages in pipeline key record")
            ids[record[:32], "pre-raster"] += 1
            if fragment:
                ids[record[32:64], "fragment"] += 1
            if task:
                ids[record[64:96], "task"] += 1
    return ids


def stored_input_valid(blob):
    if len(blob) < 24:
        return False
    magic, version, stage, length, c1, answers = struct.unpack_from("<4s5I", blob)
    return (
        magic == b"TKSI" and version == 1 and stage <= 7 and answers > 0
        and len(blob) == 24 + answers + 0x880 + length + c1
    )


def analyze(corpus, cache_pack, pipeline_keys=None):
    identified, weights, world = capture(corpus)
    pipelines = pipeline_inputs(pipeline_keys) if pipeline_keys else None
    results = []
    totals = defaultdict(Counter)
    with cache_pack.open("rb") as pack:
        magic, entries, reserved = struct.unpack("<8sII", pack.read(16))
        if magic != b"TKSPACK1" or reserved or not 0 < entries < 1_000_000:
            raise ValueError("unexpected shader pack format")
        index = {
            (key, kind): (size, offset)
            for key, kind, size, offset in struct.iter_unpack("<32sIIQ", pack.read(entries * 48))
        }

        def item(key, kind):
            size, offset = index.get((key, kind), (0, 0))
            pack.seek(offset)
            return pack.read(size)

        for key, weight in weights.most_common():
            row = dict(shader_cache_key=key.hex(), direct_descriptor_observations=weight)
            matches = identified[key]
            if len(matches) == 1 and any(key):
                identity = next(iter(matches))
                row.update(input_id=identity.input_id.hex(), translated_sha256=identity.translated.hex())
                blob = item(key, 1)
                reflection = item(key, 2)
                if blob and reflection and sha256(blob).digest() == identity.translated:
                    row["reflection_sha256"] = sha256(reflection).hexdigest()
                    reflection = json.loads(reflection)
                    try:
                        extractor = Extractor(Module.read(blob), reflection)
                        if extractor.pool:
                            row["stage"] = reflection["stage"]
                            row["stored_input_valid"] = stored_input_valid(item(identity.input_id, 4))
                            if pipelines is not None:
                                row["pipeline_key_stage_counts"] = {
                                    name: pipelines[identity.input_id, name]
                                    for name in ("pre-raster", "fragment", "task")
                                    if pipelines[identity.input_id, name]
                                }
                            row.update(extractor.extract())
                            row["classification"] = "finite" if row["all_pool_uses_proved"] else "fallback"
                        else:
                            row["classification"] = "no_pool"
                    except Unproved as exc:
                        row.update(classification="fallback", fallback=str(exc))
            classification = row.setdefault("classification", "unjoined")
            totals[classification].update(modules=1, direct_descriptor_observations=weight,
                                          access_sites=len(row.get("uses", ())))
            if classification != "no_pool":
                results.append(row)
    return {
        "schema": 1,
        "original_runtime_path_required": True,
        "corpus_sha256": sha256(corpus.read_bytes()).hexdigest(),
        "field_world_issued_graphics_commands": world[0],
        "field_world_indexed_graphics_commands": world[2],
        "field_world_direct_descriptor_observations": world[4],
        "field_world_serialized_direct_descriptor_observations": sum(weights.values()),
        "totals": totals,
        "shaders": results,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("cache_pack", type=Path)
    parser.add_argument("--pipeline-keys", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = analyze(args.corpus, args.cache_pack, args.pipeline_keys)
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: val for key, val in report.items() if key != "shaders"}, indent=2))


if __name__ == "__main__":
    main()
