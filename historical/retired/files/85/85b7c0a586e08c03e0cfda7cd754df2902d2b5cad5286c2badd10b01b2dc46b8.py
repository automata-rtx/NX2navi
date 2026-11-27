"""Retain the actual first placed-copy decisions and independent post-cut invalidation."""
from argparse import ArgumentParser
import gzip
from hashlib import sha256
import json
from pathlib import Path
import re


WATCH = "1c94f37e7ba4e98354e2f74b8d1183927afb496d06eff444093dbdfadab8bb24"


def fields(line):
    return dict(re.findall(r"([a-z_]+)=(\S+)", line))


def pos(row, scene, ordinal):
    return int(row[scene]), int(row[ordinal])


def main(run):
    record = json.loads((run / "run.json").read_bytes())
    assert record["scene"] == "field" and record["executable_sha256"] == WATCH
    assert record["settings"]["PLACED_CUT_WATCH"] == "1"
    log = run / "game.log.gz"
    rows = {"1": [], "2": []}
    witnessed = []
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            prefix = "resource-core placed-cut "
            if prefix in line:
                event = line.split(prefix, 1)[1]
                row = fields(event)
                rows[row["subject"]].append({"type": event.split()[0], **row})
            elif "resource-core placed-image written world=1 " in line or "resource-core placed-image attachment-output world=1 " in line:
                witnessed.append(fields(line))
    subjects = {}
    for subject, group in rows.items():
        decisions = []
        current = {}
        for row in group:
            if row["type"] != "lifecycle":
                current.setdefault(row["type"], row)
                if row["type"] == "transfer":
                    decisions.append(current)
                    current = {}
        assert len(decisions) == 4
        first = decisions[0]
        version, decision = first["registry-version"], first["transfer"]
        read = pos(decision, "read_scene", "read_ordinal")
        life = [r for r in group if r["type"] == "lifecycle" and r["birth"] == version["birth"]]
        before = [r for r in life if r["event"] in ("registered", "full-seed")]
        later = [r for r in life if pos(r, "at_scene", "at_ordinal") > read and r["event"] == "compatibility-plane-revoke"]
        producers = [r for r in witnessed if r["birth"] == version["birth"] and r["scene"] == str(read[0]) and
                     int(r["ordinal"]) < read[1]]
        subjects[subject] = {"decisions": decisions, "birth_and_seed": before[:4],
                             "same_scene_world_seed_and_last_output": producers[:1] + producers[-1:],
                             "first_startup_invalidation": next((r for r in life if r["event"] not in ("registered", "full-seed")), None),
                             "first_later_compatibility_revoke": later[0] if later else None}
    large, small = (subjects[subject]["decisions"] for subject in ("1", "2"))
    assert all(row["registry-version"]["result"] == "missing-version" and
               int(row["registry-version"]["native_output_ordinal"]) for row in large)
    assert all(row["registry-version"]["result"] == "selected" and row["queue"]["queued"] == "1" and
               row["registry-current"]["result"] == "authority-blocked" and
               row["queue"]["producer_part"] == row["registry-version"]["prior_part"] for row in small)
    foreign = [row for row in small if (row["blocker"]["state"], row["blocker"]["flags"]) == ("3", "4")]
    pending = [row for row in small if (row["blocker"]["state"], row["blocker"]["flags"]) == ("1", "0")]
    assert len(foreign) == 3 and len(pending) == 1
    assert pending[0]["blocker"]["opaque_part"] == pending[0]["queue"]["producer_part"]
    proof = {"exe_sha256": WATCH, "source_archive_sha256": record["checkpoint_sha256"],
             "log_sha256": sha256(log.read_bytes()).hexdigest(), "run": run.name, "subjects": subjects,
             "source_findings": {
                "producer": "The 2580 plane still had a native output position but its physical version was missing at all four cuts. The 1290 plane always retained a real handed physical source version.",
                "blocker": "The 1290 authority walk stopped on the mixed foreign opaque guard at three cuts and an earlier live same-part opaque command at the fourth cut.",
                "large_limit": "Initial destructive-event slots were exhausted by startup self writes. The exact world version invalidator after its latest positive output was not captured.",
                "fate_limit": "ABANDONED belongs to the merged guard, and the saved part is the first member stamp. Neither establishes the fate, writes, position or overlap of all accumulated members.",
                "implementation": "resource_command_effects.c:settle_opaque; resource_core_registry.c:rc_registry_write_guard_accumulate; resource_core_registry.c:rc_registry_placed_image_read_current"}}
    out = run.parent.parent / "decision-cut.json"
    out.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    print(out, sha256(out.read_bytes()).hexdigest())


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    main(parser.parse_args().run)
