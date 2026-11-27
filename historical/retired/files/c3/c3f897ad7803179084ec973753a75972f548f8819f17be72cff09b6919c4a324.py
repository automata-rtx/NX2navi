"""Join bounded existing flat-copy and final shader receipts without reading any guest texture bytes."""

from collections import Counter, defaultdict
from hashlib import sha256
import gzip
import json
from pathlib import Path
import re
import struct


ROOT = Path(__file__).resolve().parent
BUILD = ROOT.parent


def three_dimensional_bindings(path):
    raw = path.read_bytes()
    if sha256(raw).hexdigest() != path.stem:
        raise ValueError(f"Changed final-module bytes: {path}")
    words = struct.unpack(f"<{len(raw) // 4}I", raw)
    decorated, images, arrays, pointers, variables, accesses = defaultdict(dict), {}, {}, {}, {}, Counter()
    at = 5
    while at < len(words):
        length, opcode = words[at] >> 16, words[at] & 0xFFFF
        if not length or at + length > len(words):
            raise ValueError(f"Malformed retained module: {path}")
        w = words[at + 1:at + length]
        if opcode == 71 and len(w) == 3 and w[1] in (33, 34):
            decorated[w[0]][w[1]] = w[2]
        elif opcode == 25:
            images[w[0]] = (w[2], w[6])
        elif opcode in (28, 29):
            arrays[w[0]] = w[1]
        elif opcode == 32:
            pointers[w[0]] = w[2]
        elif opcode == 59:
            variables[w[1]] = w[0]
        elif opcode in (65, 66, 67):
            accesses[w[2]] += 1
        at += length
    result = []
    for variable, pointer in variables.items():
        pointee = pointers.get(pointer)
        dimensions = images.get(arrays.get(pointee, pointee))
        location = decorated[variable]
        if dimensions == (2, 1) and 33 in location and 34 in location:
            result.append({"set": location[34], "binding": location[33], "direct_access_chains": accesses[variable]})
    return result


def copies_and_joins(stage, save):
    run, = (BUILD / f"resource-core-hybrid-{stage}" / "gameplay/diagnostic-runs").glob(f"{save}-*/game.log.gz")
    with gzip.open(run, "rt", encoding="utf-8", errors="replace") as log:
        body = log.read()
    copies = []
    for hit in re.finditer(r"layer (\d+): immutable 3D sampling copy recorded at scene (\d+) operation (\d+)", body):
        layer, scene, ordinal = map(int, hit.groups())
        issue = re.compile(rf"^.*(?:issued|used).*scene={scene}\b.*ordinal={ordinal}\b.*$", re.M)
        copies.append({"layer": layer, "scene": scene, "ordinal": ordinal, "same_cut_issue_receipts": len(issue.findall(body))})
    return {"route_log": run.relative_to(BUILD).as_posix(), "copy_rows": copies}


def retained_modules(save):
    stage = BUILD / "resource-core-hybrid-07"
    index = stage / "sampler-observer" / f"{save}-evidence.json"
    issued = json.loads(index.read_text())["issued"]
    active = {row["module_sha256"] for row in issued if int(row["world_us"]) >= 0}
    directory, = (stage / "gameplay/diagnostic-runs").glob(f"{save}-*/sampler-modules")
    retained = {path.stem: three_dimensional_bindings(path) for path in directory.glob("*.spv")}
    return {"exact_modules": len(retained), "world_modules_seen": len(active),
            "world_modules_retained": len(active & retained.keys()),
            "sampled_3d_declarations": {key: rows for key, rows in retained.items() if rows}}


if __name__ == "__main__":
    result = {"routes": {save: {stage: copies_and_joins(stage, save) for stage in ("07", "08", "10c", "11b")}
                         for save in ("field", "kokiri")},
              "spv": {save: retained_modules(save) for save in ("field", "kokiri")},
              "limits": "A recorded preparation copy does not identify direct versus pooled use or a runtime cell. "
                        "The opt-in module sidecar is bounded and cannot rule out other shaders."}
    (ROOT / "pooled-3d-use.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
