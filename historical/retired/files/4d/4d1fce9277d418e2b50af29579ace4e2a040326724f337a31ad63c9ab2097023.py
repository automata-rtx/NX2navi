"""Source-check the authored table fixture over the previous verified driver inputs."""

import argparse
from pathlib import Path
import runpy
from zipfile import ZipFile

FOCUS = Path(__file__).resolve().parent
BUILD = FOCUS.parents[1]


def check(previous):
    glue = runpy.run_path(str(FOCUS / "prepare.py"))
    recipe = runpy.run_path(str(previous / "build_candidate.py"))
    driver = previous / "focused-native/driver"
    proof = recipe["read_json"](driver / "verified-build.json")
    parent = recipe["read_json"](previous / "verified-build.json")
    if proof["pinned_candidate_sha256"] != parent["sha256"]:
        raise ValueError("Driver and parent identities differ")
    recipe["check_hash"](driver / "probe-sources.zip", proof["source_archive_sha256"])
    ordered = recipe["read_response"](previous / "link.rsp")
    with ZipFile(driver / "probe-sources.zip") as bundle:
        inputs = {name: bundle.read(name) for name in bundle.namelist() if name.startswith("runtime/")}

    def original(name):
        return inputs["runtime/" + name].decode("utf-8")

    def source(name, data):
        inputs["runtime/" + name] = data.encode("utf-8")

    def one(text, old, new):
        if text.count(old) != 1:
            raise ValueError(f"Expected one prior native fixture anchor: {old[:90]}")
        return text.replace(old, new, 1)

    out = FOCUS / "syntax-fixture-only"
    out.mkdir(exist_ok=True)
    shader = glue["augment"](out, original, source, one, inputs, replay=False)
    roots = []
    for name, data in sorted(inputs.items()):
        path = out / "overlay-inputs" / name
        recipe["materialize"](path, data)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(),
                      "external-contents": path.as_posix()})
    overlay = out / "overlay.json"
    recipe["write_json"](overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = recipe["read_json"](recipe["HYBRID"] / "input-manifest.json")
    units = ["vk_exec_probe.c"]
    recipe["stage_compile_templates"](hybrid, units, ordered)
    recipe["compile_units"].__globals__["OUT"] = out
    recipe["compile_units"](hybrid, units, overlay, ordered, recipe["link_environment"](hybrid), True)
    recipe["write_json"](out / "source-check.json", {"verified_fixture": proof["sha256"], "shader": shader, "no_link": True})
    print("Verified authored texture fixture and generated low/high direct samples")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("previous", nargs="?", type=Path, default=BUILD / "resource-core-hybrid-11")
    check(parser.parse_args().previous.resolve(strict=True))

