"""Pin the finite writer and extend the separately proven mapped indirect fixture."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PARENT = BUILD / "resource-core-hybrid-12g"
PARENT_SHA = "72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795"
FINITE = BUILD / "resource-core-hybrid-binding-buffers/review-on-72c"
ORIGINAL = BUILD / "resource-core-hybrid-device-buffer/focused-native/prepare.py"
VERTEX_BIND_WITH_CONDITION = True


def pin(delta):
    def digest(data):
        return sha256(data).hexdigest()

    base = json.loads((PARENT / "verified-build.json").read_bytes())
    raw = (PARENT / "input-manifest.json").read_bytes()
    assert base["sha256"] == PARENT_SHA and base["input_manifest_sha256"] == digest(raw)
    baseline = json.loads(raw)["effective_source_inputs"]
    spec_raw = (delta / "composition-manifest.json").read_bytes()
    spec = json.loads(spec_raw)
    assert spec["parent_exe_sha256"] == PARENT_SHA and not spec["layout_changes"]
    changed = {name: item["sha256"] for name, item in sorted(spec["files"].items())}
    inputs = {name: baseline[name] for name in changed if name in baseline}
    staged = HERE / "assemblies" / digest(spec_raw)[:16]
    for name, expected in changed.items():
        assert len(Path(name).parts) == 2 and Path(name).parts[0] == "runtime"
        raw = (delta / name).read_bytes()
        assert digest(raw) == expected and expected != inputs.get(name)
        out = staged / "lane" / name
        out.parent.mkdir(parents=True, exist_ok=True)
        if out.exists():
            assert out.read_bytes() == raw
        else:
            out.write_bytes(raw)
    proof = {"parent_exe_sha256": PARENT_SHA, "input_manifest_sha256": base["input_manifest_sha256"],
             "input_sha256": inputs, "output_sha256": changed,
             "composition_sha256": digest(spec_raw)}
    manifest = staged / "composed.json"
    encoded = (json.dumps(proof, indent=2) + "\n").encode()
    if manifest.exists():
        assert manifest.read_bytes() == encoded
    else:
        manifest.write_bytes(encoded)
    print(staged)
    return staged


def augment(out, original, put, splice, payloads):
    baseline = runpy.run_path(str(ORIGINAL))["compose"](original("focused_compute_probe.inc"), splice)
    extension = runpy.run_path(str(HERE / "compose.py"))
    put("focused_compute_probe.inc", extension["compose"](baseline))
    put("focused_finite_args.inc", (HERE / "finite_args.inc").read_text(encoding="utf-8"))
    header, modules = runpy.run_path(str(HERE / "shaders.py"))["generate"]()
    put("focused_finite_args_spv.h", header)
    return {"finite_shader_modules": modules, "source_control": "authored OP27 storage before OP45 and readonly OP27"}


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--delta", type=Path, default=FINITE)
    parser.add_argument("--driver", type=Path, help="explicit independent output for the authorized Vulkan link")
    args = parser.parse_args()
    assembly = pin(args.delta)
    if args.driver:
        shared = runpy.run_path(str(BUILD / "resource-core-native-fixtures/build_patch_probe.py"))
        shared["build"](PARENT, assembly, args.driver, HERE / "stage.py")
