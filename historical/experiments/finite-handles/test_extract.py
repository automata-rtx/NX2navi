import json
from pathlib import Path
import unittest

from extract import Extractor, MASK, Module, Unproved, evaluate


def module(body, extra=()):
    # One texture and one sampler pool, plus an initialized scalar local.
    declarations = (
        (20, (1,)), (21, (2, 32, 0)), (21, (3, 32, 1)), (22, (16, 32)),
        (25, (4, 16, 1, 0, 0, 0, 1, 0)), (26, (5,)),
        (43, (2, 6, 32768)), (43, (2, 7, 4096)),
        (28, (8, 4, 6)), (28, (9, 5, 7)),
        (32, (10, 0, 8)), (32, (11, 0, 9)),
        (32, (12, 0, 4)), (32, (13, 0, 5)),
        (32, (14, 7, 2)), (32, (15, 1, 1)),
        (43, (2, 20, 0)), (43, (2, 21, 7)), (43, (2, 22, 9)),
        (59, (10, 30, 0)), (59, (11, 31, 0)), (59, (15, 32, 1)),
    )
    entry = ((54, (2, 40, 0, 41)), (248, (42,)), (59, (14, 43, 7, 20)))
    return Module((*declarations, *extra, *entry, *body, (56, ())))


def branch(local=True):
    initial = (
        (61, (1, 50, 32)), (247, (53, 0)), (250, (50, 51, 52)),
        (248, (51,)), (62, (43, 21)), (249, (53,)),
        (248, (52,)), (62, (43, 22)), (249, (53,)), (248, (53,)),
    )
    return (*initial, (61, (2, 60, 43)) if local else (245, (2, 60, 21, 51, 22, 52)))


def finish(texture_index=60, sampler_index=21):
    return ((65, (12, 61, 30, texture_index)), (65, (13, 62, 31, sampler_index)), (253, ()))


def evaluate_uses(report, reader=lambda *_: None):
    return [
        (use["kind"], evaluate(report["nodes"], use["root"], reader))
        for use in report["uses"] if "root" in use
    ]


class Extraction(unittest.TestCase):
    def test_reaching_stores_at_diamond(self):
        report = Extractor(module((*branch(), *finish())), {}).extract()
        self.assertTrue(report["all_pool_uses_proved"])
        self.assertEqual(evaluate_uses(report), [("texture", {7, 9}), ("sampler", {7})])

    def test_last_store_in_block_wins(self):
        report = Extractor(module((*branch()[:-1], (62, (43, 20)), *branch()[-1:], *finish())), {}).extract()
        self.assertEqual(evaluate_uses(report), [("texture", {0}), ("sampler", {7})])

    def test_unreachable_block_cannot_supply_local_store(self):
        body = ((249, (53,)), (248, (51,)), (62, (43, 21)), (249, (53,)),
                (248, (53,)), (61, (2, 60, 43)), *finish())
        report = Extractor(module(body), {}).extract()
        self.assertEqual(evaluate_uses(report), [("texture", {0}), ("sampler", {7})])

    def test_phi_union(self):
        report = Extractor(module((*branch(False), *finish())), {}).extract()
        self.assertEqual(evaluate_uses(report), [("texture", {7, 9}), ("sampler", {7})])

    def test_loop_carried_phi_falls_back_for_whole_shader(self):
        body = (
            (249, (51,)), (248, (51,)), (245, (2, 60, 21, 42, 59, 52)),
            (61, (1, 50, 32)), (246, (53, 52, 0)), (250, (50, 52, 53)),
            (248, (52,)), (128, (2, 59, 60, 22)), (249, (51,)),
            (248, (53,)), *finish(),
        )
        report = Extractor(module(body), {}).extract()
        self.assertFalse(report["all_pool_uses_proved"])
        self.assertEqual(report["uses"][0]["fallback"], "loop-carried value")

    def test_unproved_pointer_alias(self):
        body = ((83, (14, 70, 43)), *branch(), *finish())
        report = Extractor(module(body), {}).extract()
        self.assertFalse(report["all_pool_uses_proved"])
        self.assertEqual(report["uses"][0]["fallback"], "local pointer escapes")

    def test_unrecognized_pool_use_invalidates_whole_shader(self):
        body = ((67, (12, 63, 30, 20)), *finish(22))
        report = Extractor(module(body), {}).extract()
        self.assertFalse(report["all_pool_uses_proved"])
        self.assertEqual(report["uses"][0]["fallback"], "unrecognized pool use")

    def test_field_like_storage_load_and_both_indices(self):
        extra = (
            (43, (2, 23, 0xfffff)), (43, (2, 24, 20)), (43, (2, 25, 0x7fff)),
            (29, (70, 2)), (30, (71, 70)), (32, (72, 12, 71)), (32, (73, 12, 2)),
            (71, (70, 6, 4)), (72, (71, 0, 35, 16)), (71, (74, 33, 18)), (71, (74, 34, 0)),
            (59, (72, 74, 12)),
            (11, (26, 0x4c534c47, 0x6474732e, 0x3035342e, 0)),
        )
        body = (
            (65, (73, 75, 74, 20, 21)), (61, (2, 76, 75)), (199, (2, 77, 76, 23)),
            (12, (2, 78, 26, 38, 77, 25)), (194, (2, 79, 76, 24)), *finish(78, 79),
        )
        reflection = {"sbufs": [{"binding": 18, "slot": 0, "cb_slot": 0, "cb_offset": 336}]}
        report = Extractor(module(body, extra), reflection).extract()
        self.assertTrue(report["all_pool_uses_proved"])
        read = {("ssbo", 18, 16 + 7 * 4): (37 << 20) | 34000}
        self.assertEqual(evaluate_uses(report, lambda *k: read.get(k)),
                         [("texture", {32767}), ("sampler", {37})])
        with self.assertRaisesRegex(Unproved, "word unavailable"):
            evaluate_uses(report)
        reflection["sbufs"][0]["flags"] = 1
        report = Extractor(module(body, extra), reflection).extract()
        self.assertFalse(report["all_pool_uses_proved"])
        self.assertEqual(report["uses"][0]["fallback"], "storage buffer may be written by this stage")


class Evaluation(unittest.TestCase):
    def test_bitvector_signed_unsigned_and_overflow(self):
        nodes = (
            ("const", MASK), ("const", 1), ("add", 0, 1), ("ashr", 0, 1),
            ("shr", 0, 1), ("slt", 0, 1), ("ult", 0, 1), ("neg", 0),
        )
        self.assertEqual([evaluate(nodes, i, None) for i in range(2, 8)],
                         [{0}, {MASK}, {0x7fffffff}, {1}, {0}, {1}])

    def test_unavailable_unchosen_select_arm(self):
        nodes = (("const", 0), ("const", 9), ("ssbo", 18, 0), ("select", 0, 2, 1))
        self.assertEqual(evaluate(nodes, 3, lambda *_: self.fail("unchosen read")), {9})

    def test_undefined_shifts_and_out_of_range_offsets_refuse(self):
        nodes = (("const", 1), ("const", 32), ("shr", 0, 1), ("const", MASK),
                 ("offset-add", 3, 0), ("offset-mul", 3, 1))
        for root in (2, 4, 5):
            with self.subTest(root=root), self.assertRaises(Unproved):
                evaluate(nodes, root, None)

    def test_candidate_limit(self):
        nodes = [("const", i) for i in range(65)]
        nodes.append(("choice", *range(65)))
        with self.assertRaisesRegex(Unproved, "too many"):
            evaluate(nodes, 65, None)

    def test_real_field_expression_with_controlled_snapshot(self):
        report = json.loads(Path(__file__).with_name("field-census.json").read_bytes())
        key = "694759de01d11940101adb98f081860ebb2f41268d6b80cf78ad55f588658d5e"
        shader = next(row for row in report["shaders"] if row.get("input_id") == key)
        self.assertTrue(shader["stored_input_valid"])
        self.assertGreater(shader["pipeline_key_stage_counts"]["fragment"], 0)
        # Two different material members. A third read or an unexpected binding
        # means the recovered expression disagrees with this snapshot.
        words = {
            ("ubo", 25, 0x84): 5,
            ("ubo", 25, 0x88): 7,
            ("ubo", 26, 0x2ec): 3,
            ("ubo", 27, 0x540): 0x12345008,
            ("ssbo", 18, 24): (37 << 20) | 34000,
            ("ssbo", 18, 32): (19 << 20) | 1251,
        }
        results = evaluate_uses(shader, lambda *k: words.get(k))
        self.assertEqual(len(results), 14)
        self.assertEqual(set.union(*(v for kind, v in results if kind == "texture")), {1251, 32767})
        self.assertEqual(set.union(*(v for kind, v in results if kind == "sampler")), {19, 37})


if __name__ == "__main__":
    unittest.main()
