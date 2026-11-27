"""Stage one private driver for pure GPA, mixed writer, and guarded depth-copy controls."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PLACED = BUILD / "resource-core-hybrid-native-physical-guards-on-transfer/focused-native/stage_placed.py"
TOOLS = runpy.run_path(str(PLACED))
BASE = TOOLS["BASE"]
one = TOOLS["one"]


def merge(parent, original, payloads, ordinary=False):
    TOOLS["merge"](parent, original, payloads)
    fixture = (BUILD / "resource-core-hybrid-native-copy-domain/plain-fixture") if ordinary else HERE.parent
    manifest = json.loads((fixture / "fixture-manifest.json").read_bytes())
    pending = {}
    for name, sha in manifest["files"].items():
        data = ((fixture if ordinary else fixture / "fixture") / name).read_bytes()
        assert sha256(data).hexdigest() == sha
        pending[name] = data
    member = "runtime/focused_plain_placed.inc" if ordinary else "runtime/placed_probe.inc"
    joint_source = pending.pop(member).decode()
    assert "#define NVN_STAGE_CS 5" in original("vk_exec_draw.c")
    joint_source = '#define NVN_STAGE_CS 5\n' + joint_source + '\n#undef NVN_STAGE_CS\n'
    payloads["runtime/focused_joint_placed.inc"] = joint_source.encode()
    payloads.update(pending)
    # A single driver runs either family. Keep its two fixture instances and state independent.
    probe = payloads["runtime/vk_exec_probe.c"].decode()
    shared = ["gp_blocked_source", "gp_blocked_probe", "focused_gpa_placed_before_copy", "focused_gpa_placed_test"]
    aliases = [name.replace("gpa", "joint") if "gpa" in name else "joint_" + name for name in shared]
    joint = (
        "\n".join(f"#define {old} {new}" for old, new in zip(shared, aliases))
        + '\n#include "focused_joint_placed.inc"\n'
        + "\n".join(f"#undef {name}" for name in shared)
    )
    probe = one(probe, '#include "focused_gpa_placed.inc"', '#include "focused_gpa_placed.inc"\n\n' + joint)
    probe = one(probe, "        const int bad = focused_gpa_placed_test(b, guest, gpa_placed);",
        "        const int bad = gpa_placed <= 3 ? focused_gpa_placed_test(b, guest, gpa_placed) :\n"
        "            focused_joint_placed_test(b, guest, gpa_placed - 3);")
    payloads["runtime/vk_exec_probe.c"] = probe.encode()
    transfer = payloads["runtime/vk_exec_xfer.c"].decode()
    transfer = one(transfer,
        "    if (focused_gpa_placed_before_copy(p->src, output.native != NULL)) return;",
        "    extern int focused_joint_placed_before_copy(const tex_t *, int);\n"
        "    if (focused_gpa_placed_before_copy(p->src, output.native != NULL) ||\n"
        "        focused_joint_placed_before_copy(p->src, output.native != NULL)) return;")
    payloads["runtime/vk_exec_xfer.c"] = transfer.encode()
    if ordinary:
        draw = payloads["runtime/vk_exec_draw.c"].decode()
        draw = one(draw, "    native_dispatch_issued(ex, OP_DISPATCH_IND);\n    storage_images_written(ex, 1);",
            "    native_dispatch_issued(ex, OP_DISPATCH_IND);\n    storage_images_written(ex, 1);\n"
            "    extern void focused_gpa_after_dispatch(void);\n    focused_gpa_after_dispatch();")
        payloads["runtime/vk_exec_draw.c"] = draw.encode()
        writer = original("vk_native_writer_set.inc")
        if "scratch=%u" not in writer:
            anchor = "    d->physical_writes = vk_gpa_footprint_union(base, ranges, n);"
            writer = one(writer, anchor, anchor + """
    if (d->physical_writes && scratch_write) {
        if (vk_gpa_footprint_query(d->physical_writes, scratch_write->memory,
                                   scratch_write->offset, scratch_write->size, 1) != VK_GPA_FOOTPRINT_OVERLAP)
            rt_fatal("focused plain dispatch: the physical writer lost its indirect constant copy");
        rt_log("resource-core opaque-origin writer-scratch scene=%llu part=%llu bytes=%llu",
               (unsigned long long)d->position.scene, (unsigned long long)d->physical_writer_part,
               (unsigned long long)scratch_write->size);
    }""")
            payloads["runtime/vk_native_writer_set.inc"] = writer.encode()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("name")
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--ordinary-fixture", metavar="EXPECTED_CANDIDATE_SHA256")
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    out = (HERE / args.name).resolve()
    assert out.parent == HERE
    verified = json.loads((parent / "verified-build.json").read_bytes())
    pin = verified["sha256"]
    parents = {
        "resource-core-hybrid-native-writer-set-on-physical":
            "9278dd81d80b2a587993485a0df0884a7ced33e760beea71c6925b820019e67c",
        "resource-core-hybrid-native-writer-set-on-residual":
            "938557ff80bf042289ab96929b449a578169bb093d44b83be347e4771d208708",
    }
    ordinary = args.ordinary_fixture is not None
    if ordinary:
        assert pin == args.ordinary_fixture and parent.name.startswith("resource-core-hybrid-")
    else:
        assert verified["parent_exe_sha256"] == parents[parent.name]
    fixture_manifest = BUILD / "resource-core-hybrid-native-copy-domain/plain-fixture/fixture-manifest.json" if ordinary \
        else HERE.parent / "fixture-manifest.json"
    fixture_digest = sha256(fixture_manifest.read_bytes()).hexdigest()
    recipe = HERE / ("verified-" + pin[:16] + ("-ordinary-" + fixture_digest[:8] if ordinary else ""))
    recipe.mkdir(exist_ok=True)
    review = {
        "parent_exe_sha256": pin, "source_overlay_sha256": verified["archive_sha256"], "files": {},
        ("ordinary_fixture_sha256" if ordinary else "mixed_fixture_sha256"): fixture_digest,
        "base_fixture_sha256": sha256(PLACED.read_bytes()).hexdigest(),
    }
    (recipe / "composition-manifest.json").write_text(json.dumps(review, indent=2) + "\n", encoding="utf8")
    text = BASE.read_text(encoding="utf8")
    text = one(text, 'UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}',
        'UNITS = {"vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_exec_xfer.c", "vk_texture.c"}')
    text = one(text, 'assert out.parent == HERE and not (out / "verified-build.json").exists()',
        'assert out.parent == TARGET and not (out / "verified-build.json").exists()')
    text = one(text, "    fixture_parent, shaders = fixture(out, original, payloads)",
        "    fixture_parent, shaders = fixture(out, original, payloads)\n    merge(original, payloads)")
    text = one(text, '        bundle.write(source_path, "composition-manifest.json")',
        '        bundle.write(source_path, "composition-manifest.json")\n'
        '        bundle.write(TARGET / "stage_joint.py", "probe/stage_joint.py")\n'
        '        bundle.write(TARGET / "run_joint.py", "probe/run_joint.py")')
    context = {"__file__": str(BASE), "__name__": "joint_placed", "TARGET": HERE,
               "merge": lambda original, payloads: merge(parent, original, payloads, ordinary)}
    exec(compile(text, str(BASE), "exec"), context)
    context["CHECK"]["PINS"]["PARENTS"][parent.name.removeprefix("resource-core-hybrid-")] = pin
    context["build"](parent, recipe, out, args.syntax)


if __name__ == "__main__":
    main()
