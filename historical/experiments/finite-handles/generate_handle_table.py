"""Encode the proven Field handle recipes for the shadow evaluator."""

import argparse
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path[:0] = [str(HERE), str(ROOT / "tools")]
from check_content import GENERATED_MARKER
from extract import MAX_NODES, MASK


OPS = ("const", "ubo", "ssbo", "choice", "select", "neg", "not", "logical-not",
       "add", "sub", "mul", "and", "or", "xor", "shl", "shr", "ashr", "logical-or", "logical-and",
       "eq", "ne", "ugt", "uge", "ult", "ule", "sgt", "sge", "slt", "sle", "umin", "umax", "smin",
       "smax", "uclamp", "sclamp", "offset-add", "offset-mul")
OPCODES = {op: ("FH_LOAD_" if op in ("ubo", "ssbo") else "FH_") + op.upper().replace("-", "_") for op in OPS}
UNARY = {"neg", "not", "logical-not"}
TERNARY = {"select", "uclamp", "sclamp"}
KINDS = {"texture": 0, "sampler": 1}


def checked(value, limit):
    if type(value) is not int or not 0 <= value < limit:
        raise ValueError(f"invalid recipe integer {value!r} for limit {limit}")
    return value


def encode(row):
    """Return C node, choice and use tuples with recipe-relative operands."""
    nodes = []
    choices = []
    uses = []
    if not 0 < len(row["nodes"]) <= MAX_NODES or not 0 < len(row["uses"]) <= MAX_NODES:
        raise ValueError("unsupported recipe size")
    for index, (op, *args) in enumerate(row["nodes"]):
        if op == "const":
            (value,) = args
            checked(value, MASK + 1)
            a, b, c = value & 65535, value >> 16, 0
        elif op in ("ubo", "ssbo"):
            binding, offset = args
            a, b, c = checked(offset, index), checked(binding, 65536), 0
        elif op == "choice":
            if not args or len(choices) + len(args) > 65535:
                raise ValueError("unsupported choice size")
            a, b, c = len(choices), len(args), 0
            choices.extend(checked(child, index) for child in args)
        else:
            arity = 1 if op in UNARY else 3 if op in TERNARY else 2
            if len(args) != arity:
                raise ValueError(f"unsupported {op} operand count")
            a, b, c = [checked(child, index) for child in args] + [0] * (3 - arity)
        nodes.append((a, b, c, OPCODES[op], 0))
    for use in row["uses"]:
        kind = KINDS[use["kind"]]
        size = 4096 if kind else 32768
        if use["pool_size"] != size or use.get("original_set", 0) != 0:
            raise ValueError("unsupported pool identity")
        uses.append((checked(use["root"], len(nodes)), checked(use["original_binding"], 65536), size, kind, 0))
    return nodes, choices, uses


def byte_array(hex_string):
    data = bytes.fromhex(hex_string)
    if len(data) != 32 or not any(data):
        raise ValueError("invalid shader identity")
    return "{" + ", ".join(f"0x{value:02x}" for value in data) + "}"


def table_rows(census):
    if census["schema"] != 1 or not census["original_runtime_path_required"]:
        raise ValueError("unknown shadow recipe schema")
    rows = sorted((r for r in census["shaders"] if r["classification"] in ("finite", "fallback")),
                  key=lambda r: r["shader_cache_key"])
    if len({r["shader_cache_key"] for r in rows}) != len(rows):
        raise ValueError("duplicate shader cache identity")
    for row in rows:
        if (row["stage"] != "ps" or not row["stored_input_valid"] or not row["reflection_sha256"] or
                not row["pipeline_key_stage_counts"].get("fragment") or
                row["all_pool_uses_proved"] != (row["classification"] == "finite")):
            raise ValueError("unverified fragment identity")
    return rows


def emit(census):
    nodes, choices, uses, programs = [], [], [], []
    for row in table_rows(census):
        identity = f"{byte_array(row['shader_cache_key'])}, {byte_array(row['translated_sha256'])}"
        if row["classification"] == "fallback":
            programs.append(f"    {{ {identity}, {{0}} }},")
            continue
        n, c, u = encode(row)
        pointers = f"fh_nodes + {len(nodes)}, " + (f"fh_choices + {len(choices)}" if c else "NULL") + f", fh_uses + {len(uses)}"
        programs.append(f"    {{ {identity}, {{ {pointers}, {len(n)}, {len(c)}, {len(u)} }} }},")
        nodes.extend(n)
        choices.extend(c)
        uses.extend(u)
    lines = [f"// {GENERATED_MARKER}", '#include "finite_handle_eval.h"', ""]
    for name, typ, rows in (("fh_nodes", "FhNode", nodes), ("fh_uses", "FhUse", uses)):
        lines.append(f"static const {typ} {name}[] = {{")
        lines.extend("    { " + ", ".join(map(str, row)) + " }," for row in rows)
        lines.extend(("};", ""))
    if choices:
        lines.append("static const uint16_t fh_choices[] = {")
        lines.extend("    " + ", ".join(map(str, choices[i:i + 16])) + "," for i in range(0, len(choices), 16))
        lines.extend(("};", ""))
    lines.extend(("const FhRecipe fh_field_recipes[] = {", *programs, "};", "",
                  "const size_t fh_field_recipe_count = sizeof fh_field_recipes / sizeof fh_field_recipes[0];", ""))
    return "\n".join(lines).encode()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--census", type=Path, default=HERE / "field-census.json")
    parser.add_argument("--output", type=Path, default=HERE / "source/runtime/finite_handle_table.c")
    options = parser.parse_args()
    options.output.write_bytes(emit(json.loads(options.census.read_bytes())))


if __name__ == "__main__":
    main()
