"""Join actual fixed native fill, indirect dispatch and GPU-to-guest copy evidence."""


def rows(lines, prefix):
    return [dict(token.split("=", 1) for token in line.split(prefix, 1)[1].split() if "=" in token)
            for line in lines if prefix in line]


def point(row):
    return int(row["scene"]), int(row["ordinal"])


def verify(lines, canceled):
    output, = rows(lines, "device-buffer: native-groups=")
    fixed = {"successor": "0x7060504", "canceled": str(int(canceled)), "cpu-report-bytes": "24", "guards": "128"}
    if any(output[field] != expected for field, expected in fixed.items()):
        raise ValueError("Expected exact completion or cancellation byte and guard control")
    bound = rows(lines, "resource-core regular-device bound ")
    indirect, = [row for row in bound if row["role"] == "dispatch-indirect" and row["range"] == "12"]
    if indirect["authority"] != "ordered-result" or not int(indirect["mapping"]) or not int(indirect["allocation"]):
        raise ValueError("The actual original VkDispatchIndirectCommand did not choose its common ordered result")
    identity = ("allocation", "incarnation", "buffer", "mapping", "backing")
    matching = lambda row: all(row[key] == indirect[key] for key in identity)
    seed = [row for row in bound if row["role"] == "fill" and row["range"] == "4" and matching(row)]
    successor, = [row for row in bound if row["role"] == "fill" and row["range"] == "12" and matching(row)]
    copies = [row for row in bound if row["role"] == "copy-source" and row["range"] == "12" and matching(row)]
    first_offset = int(indirect["offset"])
    if (len(seed) != 3 or {int(row["offset"]) for row in seed} != {first_offset, first_offset + 4, first_offset + 8} or
            any(point(row) >= point(indirect) for row in seed) or len(copies) != 2 or
            any(row["authority"] != "ordered-result" for row in copies) or
            not point(indirect) < point(copies[0]) < point(successor) < point(copies[1])):
        raise ValueError("Real selected VkBuffer arguments/copy spans did not preserve the two original cuts")
    retire, = [row for row in rows(lines, "resource-core regular-buffer retire ")
              if row["scene"] == indirect["scene"] and row["part"] == indirect["part"] and row["buffer"] == indirect["buffer"]]
    if retire["disposition"] != ("canceled" if canceled else "completed"):
        raise ValueError("Fixed physical ownership did not follow actual recording disposition")
    disposition = "canceled" if canceled else "completed"
    raw = rows(lines, "resource-core regular-device projection ")
    projections = []
    for copy, report in zip(copies, (output["first"], output["second"])):
        projection, = [item for item in raw if point(item) == (int(copy["scene"]), int(copy["ordinal"]) + 1) and item["address"] == report]
        if projection["range"] != "12" or projection["disposition"] != disposition:
            raise ValueError("Exact direct imported projection did not match the original copy's queue disposition")
        projections.append(projection)
    return {"indirect": indirect, "seed": seed, "superseding": successor, "native_copies": copies,
            "retire": retire, "guarded_guest": output, "projections": projections}



def verify_mirror(lines, retained_pixels):
    """Join the existing guarded native draw to both exact direct mirror inputs."""
    bound = rows(lines, "resource-core regular-device bound ")
    packed = rows(lines, "focused-regular: packed ")
    vertex = rows(lines, "focused-regular: vertex-bind ")
    retired = rows(lines, "resource-core regular-buffer retire ")
    mirror, = rows(lines, "focused-regular: mirror ")
    if mirror["mirror"] == mirror["guest"]:
        raise ValueError("Expected the real VRAM mirror distinct from its original CPU import")
    identity = None
    observed = {}
    for phase in ("mirror-held-original", "mirror-later-original", "mirror-overlapping-gpu-write"):
        scene = retained_pixels[phase]["pixels"]["scene"]
        vb, = [row for row in bound if row["scene"] == scene and row["role"] == "vertex" and row["range"] == "192"]
        ssbo, = [row for row in bound if row["scene"] == scene and row["role"] == "readonly-storage" and row["slot"] == "2"]
        actual_vb, = [row for row in vertex if row["scene"] == scene]
        actual_ssbo, = [row for row in packed if row["scene"] == scene and row["set"] == "1" and row["binding"] == "2"]
        keys = ("buffer", "offset", "range")
        if any(vb[k] != actual_vb[k] or ssbo[k] != actual_ssbo[k] for k in keys):
            raise ValueError(f"{phase} did not use the exact captured mirror descriptors")
        shared = (vb["allocation"], vb["incarnation"], vb["buffer"])
        if not int(shared[0]) or not int(shared[1]) or shared[2] != mirror["mirror"] or any(
                (row["allocation"], row["incarnation"], row["buffer"]) != shared or row["authority"] != "physical" or
                row["mapping"] != "0" or row["backing"] != "0" or row["part"] != vb["part"] for row in (vb, ssbo)):
            raise ValueError(f"{phase} must select one exact physical mirror without claiming unproved canonical content")
        if identity and identity != shared:
            raise ValueError(f"{phase} unexpectedly replaced the retained mirror in this same-allocation control")
        identity = shared
        retire, = [row for row in retired if row["scene"] == scene and row["part"] == vb["part"] and row["buffer"] == shared[2]]
        if retire["disposition"] != "completed":
            raise ValueError(f"{phase} retained mirror use did not follow native completion")
        observed[phase] = {"vertex": vb, "readonly_storage": ssbo, "retire": retire}
    return observed
