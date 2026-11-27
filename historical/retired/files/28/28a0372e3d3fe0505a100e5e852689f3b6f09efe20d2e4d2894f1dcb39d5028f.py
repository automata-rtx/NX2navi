
"""Run the isolated mapped-image native witness under the shared GPU lock."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage import BUILD, FOCUS, PROJECT, build


def fields(rows, kind):
    return [dict(item.split("=", 1) for item in line.split(kind, 1)[1].split() if "=" in item)
            for line in rows if kind in line]


def placement_errors(receipts, scope):
    def number(row, name):
        return int(row[name], 0)

    placement = fields(receipts, "resource-core native-placement issued ")
    custody = fields(receipts, "resource-core native-custody issued ")
    if scope == "excluded":
        qualifications = fields(receipts, "resource-core native-placement qualification ")
        role_opcode = {(row.get("role"), row.get("opcode")) for row in qualifications
                       if row.get("result") == "original-pool-flags" and int(row.get("original_flags", "0"), 0) == 0x189}
        if not placement and len(custody) == 3 and role_opcode == {("sample-read", "27"), ("storage-write", "45")}:
            return []
        return ["live packed compatibility bindings failed the typed original-pool-flags control"]
    cancel = scope in {"cancel", "cancel-clear"}
    straddled = scope == "foreign-after"
    foreign = scope in {"foreign-before", "foreign-between", "foreign-after", "disjoint", "foreign-overwritten", "opaque"}
    full_clear = scope in {"clear", "cancel-clear"} or foreign
    count = 4 if cancel or straddled else 3
    if len(placement) != count or len(custody) != count:
        return [f"wanted {count} positive placement and custody issues, received {len(placement)} and {len(custody)}"]

    errors = []
    def check(condition, reason):
        if not condition:
            errors.append(reason)

    first, writer, reader = placement[:3]
    old, store, read = custody[:3]
    same_position = ("native_owner", "image", "view", "batch", "scene", "ordinal", "program", "fence", "format")
    same_placement = ("native_owner", "image", "window", "mapping", "backing", "virtual_pool", "physical_pool",
                      "guest", "guest_bytes", "backing_offset", "backing_memory", "backing_base", "backing_size",
                      "native_memory", "native_offset", "native_bytes", "native_alignment", "serial", "serial_cut")
    try:
        check(all(all(row[key] == selected[key] for key in same_position)
                  for row, selected in zip(placement, custody)), "placement receipt did not belong to actual issued descriptor")
        check(all(all(row[key] == first[key] for key in same_placement) for row in placement),
              "old/ordered/newly submitted reads did not name same original physical placement")
        check([row["role"] for row in placement] == ["sample-read", "storage-write", "sample-read"] +
              (["sample-read"] if cancel or straddled else []), "unexpected native roles")
        check([(number(row, "opcode"), number(row, "set"), number(row, "binding"), number(row, "slot"),
                number(row, "format")) for row in custody[:3]] == [(27, 0, 1, 5, 37), (45, 0, 3, 1, 98), (27, 0, 1, 5, 37)],
              "actual OP45/OP27 reader and storage views differ from required types or descriptor bindings")
        check(first["view"] == reader["view"] != writer["view"] and
              number(first, "scene") < number(writer, "scene") == number(reader, "scene") and
              number(writer, "ordinal") < number(reader, "ordinal") and
              first["batch"] != writer["batch"] == reader["batch"] and writer["fence"] == reader["fence"],
              "last writer and reader were not ordered views of one image in one real recording batch")
        check(all(read["producer_" + key] == store[key] for key in ("program", "scene", "ordinal", "fence", "view")) and
              old["init"] == "buffer-copy-recorded" and number(old, "init_scene") < number(old, "scene"),
              "ordinary sample producer or initial B2T seed receipt missing")
        check(number(first, "virtual_flags") == 0x2a1 and number(first, "physical_flags") == 0x18c and
              number(first, "virtual_pool") != number(first, "physical_pool") and
              number(first, "virtual_offset") == number(first, "backing_offset") == 0x10200 and
              2048 <= number(first, "guest_bytes") <= 0x100000 - 0x10200 and
              all(number(first, key) > 0 for key in ("window", "mapping", "backing", "native_owner",
                                                     "native_memory", "backing_memory", "native_bytes", "native_alignment")) and
              number(first, "serial") > number(first, "serial_cut"),
              "unexpected topology, guest extent, or original texture incarnation")
        start, extent = number(first, "native_offset"), number(first, "native_bytes")
        pool, size = number(first, "backing_base"), number(first, "backing_size")
        check(start % number(first, "native_alignment") == 0 and
              (first["native_memory"] != first["backing_memory"] or start + extent <= pool or pool + size <= start),
              "native allocation was not aligned and disjoint from physical backing")
        if full_clear:
            check(number(first, "clear_opcode") == 0 and number(writer, "clear_opcode") == 38 and
                  all(writer[key] == reader[key] for key in ("clear_opcode", "clear_scene", "clear_ordinal", "clear_batch")) and
                  writer["scene"] == writer["clear_scene"] and writer["batch"] == writer["clear_batch"] and
                  0 < number(writer, "clear_ordinal") < number(writer, "ordinal"),
                  "actual OP38 clear did not precede and join the selected writer and reader")
        else:
            check(all(number(row, "clear_opcode") == 0 for row in placement), "fixture unexpectedly claimed an OP38 clear")
        if cancel:
            later = custody[3]
            check(later["batch"] != store["batch"] and later["view"] == first["view"] and number(later, "producer_scene") == 0,
                  "canceled producer joined a subsequent submitted reader")
            check(any("known-unhanded batch released native use count=0" in line for line in receipts),
                  "native hold did not release on known-unhanded disposition")
        if scope in ("remap", "live-window"):
            remapped, = fields(receipts, "held-rgba8: map-aba ")
            for key, unique in (("mapping", 3), ("backing", 2), ("native_owner", 3)):
                old, same, new = (int(value) for value in remapped[key].split(","))
                check(old == number(first, key) and len({old, same, new}) == unique and
                      (key != "backing" or old == same), f"wrong {key} across MapVirtual replacements")
            check(number(remapped, "window") == number(first, "window") and number(remapped, "retained") == 1,
                  "remap failed to retain one recording owner in the same virtual window")
            check(any("retained allocation uses=1" in line for line in receipts) and
                  any("driver completed and deferred allocation plus exact views were destroyed" in line for line in receipts),
                  "retired allocation and views lacked recorded pre-handoff and driver-completion evidence")
        if foreign:
            ranges = fields(receipts, "held-rgba8: foreign-range ")
            check(len(ranges) == 1, "missing proof of distinct original and alias virtual mappings")
            if ranges:
                alias = ranges[0]
                check(number(alias, "image_window") == number(first, "window") != number(alias, "alias_window") and
                      number(alias, "image_mapping") == number(first, "mapping") != number(alias, "alias_mapping") and
                      number(alias, "image_backing") == number(first, "backing") and
                      ((number(alias, "image_backing") == number(alias, "alias_backing")) == (scope not in {"disjoint", "opaque"})) and
                      number(alias, "backing_offset") == number(first, "backing_offset") and
                      number(alias, "alias_guest") != number(first, "guest"),
                      "actual guest-disjoint write did not resolve to the expected canonical backing range")
            raw = fields(receipts, "held-rgba8: foreign-write ")
            check(len(raw) == 1 and number(raw[0], "value") == 0x7b3c5926 and
                  number(raw[0], "bytes") == 4 and number(raw[0], "guard") == 64,
                  "real GPU alias-write bytes or guards failed")
        if straddled:
            second = custody[3]
            check(second["batch"] == read["batch"] and second["view"] == read["view"] and
                  number(second, "ordinal") > number(read, "ordinal"), "second real reader did not follow the earlier read")
        if scope == "handed-clear":
            check(any("completed separately handed clear" in line for line in receipts),
                  "missing actual earlier completed OP38")
        if scope == "live-window":
            window, = fields(receipts, "held-rgba8: live-window ")
            check(number(window, "old") == number(first, "window") and
                  0 < number(window, "new") != number(window, "old") and
                  number(window, "rejected_preserved") == number(window, "recorded_retained") == 1,
                  "live-key Initialize refusal success or old recorded lifetime evidence missing")
    except (KeyError, ValueError, ZeroDivisionError) as error:
        errors.append(f"incomplete native placement evidence: {error}")
    return errors


def content_errors(receipts, scope):
    custody = fields(receipts, "resource-core native-custody issued ")
    placement = fields(receipts, "resource-core native-placement issued ")
    active = fields(receipts, "resource-core native-content issued ")
    refused = fields(receipts, "resource-core native-content qualification ")
    core_pair = {"clear", "disjoint", "foreign-after", "cancel-clear", "foreign-overwritten"}
    if scope in core_pair:
        expected = ("storage-write", "sample-read")
    elif scope in {"foreign-between", "opaque"}:
        expected = ("storage-write",)
    else:
        expected = ()
    actual = tuple(row.get("role") for row in active)
    if actual != expected:
        return [f"{scope}: expected core issues {expected}, got {actual}"]
    if scope == "excluded":
        return []

    def position(row):
        return (row["scene"], row["ordinal"], row["opcode"])

    errors = []
    try:
        original, writer, reader = custody[:3]
        places = {(row["scene"], row["ordinal"]): row for row in placement}
        for row, matched in zip(active, (writer, reader)):
            recorded = places[row["scene"], row["ordinal"]]
            descriptor = ("role", "scene", "ordinal", "opcode", "program", "batch", "native_owner", "view", "image")
            if (row["strategy"] != "retained-native" or any(row[key] != matched[key] for key in descriptor) or
                any(row[key] != recorded[key] for key in ("mapping", "backing")) or
                (row["seed_scene"], row["seed_ordinal"], row["batch"]) !=
                    (recorded["clear_scene"], recorded["clear_ordinal"], recorded["clear_batch"]) or
                (row["writer_scene"], row["writer_ordinal"]) != (writer["scene"], writer["ordinal"])):
                errors.append("content authority did not match the actual seeded image, command position, and held view")

        blocked = {(row["scene"], row["ordinal"], row["opcode"]): row["result"] for row in refused}
        if scope == "foreign-before" and blocked.get(position(writer)) != "canonical-overlap":
            errors.append("earlier alias write did not revoke the image writer's normalized predecessor")
        if scope == "foreign-between" and blocked.get(position(reader)) != "canonical-overlap":
            errors.append("alias write between the writer and reader did not revoke the selected sample")
        if scope == "opaque":
            opaque = fields(receipts, "held-rgba8: opaque-control ")
            if (len(opaque) != 1 or not (opaque[0].get("scene") == reader["scene"] and
                int(writer["ordinal"]) < int(opaque[0]["ordinal"]) < int(reader["ordinal"])) or
                blocked.get(position(reader)) != "unbounded-output"):
                errors.append("opaque issued scope did not decline the later native sample")
        if scope == "foreign-after" and blocked.get(position(custody[3])) != "canonical-overlap":
            errors.append("earlier read stayed admitted but later alias write did not revoke the following read")
        if scope in {"partial-clear", "handed-clear"} and blocked.get(position(writer)) != "no-exact-writer":
            errors.append("unqualified partial or separate-batch clear did not remain compatibility")
        # The later recorder may have no active content and go directly to compatibility.
        if scope == "cancel-clear" and blocked.get(position(custody[3])) not in {None, "no-exact-writer", "unsealed-prefix"}:
            errors.append("known-unhanded earlier proof escaped its canceled batch")
    except (KeyError, ValueError) as error:
        errors.append(f"incomplete core content evidence: {error}")
    return errors


def run():
    label = sys.argv[1] if len(sys.argv) >= 2 else "candidate"
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid fixture label")
    OUT = FOCUS / label
    proof = build.read_json(OUT / "verified-probe.json")
    exe = OUT / "ocarina.exe"
    build.check_hash(exe, proof["exe_sha256"])
    stage = build.read_json(BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"

    label = sys.argv[2] if len(sys.argv) >= 3 else "first"
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid run label")
    out = OUT / ("run-" + label)
    out.mkdir()
    private = out / exe.name
    shutil.copy2(exe, private)
    build.check_hash(private, proof["exe_sha256"])
    for name, digest in stage["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll",
                        name, flags=re.IGNORECASE):
            source = Path(stage["stage"]) / name
            build.check_hash(source, digest)
            shutil.copy2(source, out / name)
            build.check_hash(out / name, digest)

    settings = {"MEMORY": "mirror", "FIX_ZERO": "1", "IMAGE_PRODUCER_TRACE": "1",
                "VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "UBO_SNAPSHOT": "1",
                "DLAA": "0", "FRAMEGEN": "off", "FSR4": "0", "FULLSCREEN": "0", "INPUT": "none",
                "RESOURCE_PREP": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "NATIVE_CUSTODY_LOG": "1", "VK_RECORDER": "0", "WB_SPLIT": "0", "SUBMIT_BATCH": "1", "BARRIER_GAME": "0"}
    accepted = []
    lock = run_game.take_gpu_lock(out)
    try:
        modes = [("1", "ordered"), ("2", "clear"), ("3", "cancel"), ("5", "remap"), ("6", "excluded"),
                 ("7", "live-window"), ("8", "foreign-before"), ("9", "foreign-between"),
                 ("10", "foreign-after"), ("11", "disjoint"), ("12", "partial-clear"), ("13", "handed-clear"),
                 ("14", "cancel-clear"), ("15", "foreign-overwritten")]
        if "runtime/vk_native_effects.h" in proof["source_overlay"]:
            modes.append(("16", "opaque"))
        if len(sys.argv) == 4:
            modes = [pair for pair in modes if pair[1] == sys.argv[3]]
            build.require(len(modes) == 1, "Unknown custody case")
        for mode, scope in modes:
            settings.update(PROBE_CUSTODY=mode, SHADER_CACHE=str(out / ("shader-cache-" + scope)))
            env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
            env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
            profile = out / ("profile-" + scope)
            profile.mkdir()
            args = [str(private), "--profile", str(profile), "--probe-vkexec"]
            path = out / (scope + ".log")
            with path.open("w", encoding="utf-8") as log:
                process = subprocess.run(args, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=55)
            body = path.read_text(encoding="utf-8", errors="replace")
            receipts = [line for line in body.splitlines() if line.startswith(
                ("held-rgba8:", "probe-vkexec:")) or "native-custody" in line or "native-placement" in line or "native-content" in line or
                ("texture clear of region" in line and "skipped" in line)]
            errors = placement_errors(receipts, scope)
            if not errors and "runtime/vk_native_effects.h" in proof["source_overlay"]:
                errors += content_errors(receipts, scope)
            if process.returncode != 0 or not any(f"mode={scope} passed" in line for line in receipts):
                errors.append("real pixel or guard check did not complete")
            passed = not errors
            build.write_json(out / (scope + ".json"), {"executable": proof["exe_sha256"],
                "parent": proof["parent_exe_sha256"], "mode": scope, "settings": settings,
                "args": args, "exit_code": process.returncode, "passed": passed, "receipts": receipts, "errors": errors,
                "log_sha256": build.file_hash(path),
                "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in body})
            print(*receipts, *errors, sep="\n", flush=True)
            accepted.append(passed)
    finally:
        run_game.release_gpu_lock(lock)
    build.check_hash(exe, proof["exe_sha256"])
    build.check_hash(private, proof["exe_sha256"])
    build.require(all(accepted), f"Native held-image witness failed; see {out}")
    cleanup = BUILD / "resource-core-thread-storage/cleanup.py"
    subprocess.run([sys.executable, str(cleanup), "--stage-end", "07"], check=True)


if __name__ == "__main__":
    run()


