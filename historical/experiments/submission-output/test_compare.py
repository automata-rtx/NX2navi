import copy
from hashlib import sha256
import unittest

from compare import compare


def witness(role, payload):
    return {"role": role, "bytes": len(payload), "sha256": sha256(payload).hexdigest()}


def receipts():
    # Expected visible values of vk_exec_probe.c:test_current_image_ordered_prior_writer.
    prior = bytes([51]) * (19 * 9)
    first_sample = (0xff535300).to_bytes(4, "little") * (128 * 64)
    row = {
        "case": "full-replacement-with-old-image-retained",
        "input_sha256": "a" * 64,
        "ordered_operations_sha256": "b" * 64,
        "warm_prefix": "verified-independent",
        "complete": True,
        "overflow": False,
        "producer": [2, 1],
        "first_sample": [3, 7],
        "edge": {"issued": True, "dependency": "ordered", "writer": [2, 1]},
        "end_observable": "natural-fence",
        "timing": {"producer_enter": 100, "producer_handed": 120, "consumer_handed": 150, "end": 200},
        "outputs": [witness("earlier-raster-readback", prior), witness("first-sample-readback", first_sample)],
        "outcome": "baseline",
    }
    baseline = {"schema": 1, "trial": "mode17-receipt-example", "executable": "d" * 64, "rows": [row]}
    candidate = copy.deepcopy(baseline)
    used = candidate["rows"][0]
    used.update(outcome="adopted", candidate_source="producer-owned")
    used["timing"]["end"] -= 10
    return baseline, candidate


class CompareTest(unittest.TestCase):
    def test_exact_output_and_charged_fallback(self):
        old, new = receipts()
        for data in (old, new):
            data["rows"].append(copy.deepcopy(data["rows"][0]))
            data["rows"][1]["case"] = "overlapping-unknown-writer"
        new["rows"][1].update(outcome="fallback", fallback="unknown-writer")
        new["rows"][1]["timing"]["end"] += 30
        report = compare(old, new)
        self.assertEqual(report["disposition"], {"adopted": 1, "fallback": 1})
        self.assertEqual(report["baseline_total_ns"], 200)
        self.assertEqual(report["candidate_total_ns"], 210)

    def test_changed_pixel_refused(self):
        old, new = receipts()
        new["rows"][0]["outputs"][1]["sha256"] = "e" * 64
        with self.assertRaisesRegex(ValueError, "differs in outputs"):
            compare(old, new)

    def test_observed_wrong_writer_refused(self):
        old, new = receipts()
        new["rows"][0]["edge"]["writer"] = [1, 2]
        with self.assertRaisesRegex(ValueError, "lacks an exact issued producer edge"):
            compare(old, new)

    def test_fallback_only_refused(self):
        old, new = receipts()
        new["rows"][0].update(outcome="fallback", fallback="unproved-view")
        with self.assertRaisesRegex(ValueError, "No candidate path executed"):
            compare(old, new)

    def test_incomplete_warm_prefix_refused(self):
        old, new = receipts()
        new["rows"][0]["warm_prefix"] = "unverified"
        with self.assertRaisesRegex(ValueError, "independent verification"):
            compare(old, new)

    def test_missing_case_cannot_disappear_from_timing(self):
        old, new = receipts()
        old["rows"].append(copy.deepcopy(old["rows"][0]))
        old["rows"][1]["case"] = "unready-producer"
        with self.assertRaisesRegex(ValueError, "include every selected baseline case"):
            compare(old, new)


if __name__ == "__main__":
    unittest.main()
