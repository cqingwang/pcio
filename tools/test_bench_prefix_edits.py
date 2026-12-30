"""Offline checks for the suffix-edit workload. No model needed."""
import json
import types
import unittest
from unittest.mock import patch

import bench_prefix_edits as bench

ARGS = types.SimpleNamespace(port=1, model="fixture")


def sample(n):
    return dict(start=0, marks=[n], text="fixture", cached=0, prompt=54000, tokens=1)


class PrefixEdits(unittest.TestCase):
    def test_suffixes(self):
        for lane in range(4):
            turns = [bench.fixture(0, lane, turn) for turn in range(4)]
            self.assertEqual(len(set(label for _, label in turns)), 4)
            self.assertEqual(len(set(prompt[:100000] for prompt, _ in turns)), 1)
            self.assertNotEqual(turns[0][0][:30], bench.fixture(1, lane, 0)[0][:30])

    def test_distribution(self):
        result = bench.summarize([sample(i) for i in range(24, 0, -1)])
        self.assertEqual((result["median_s"], result["p95_s"]), (12.5, 23))
        self.assertEqual(result["prompt_tokens"], 24 * 54000)

    def test_phases(self):
        with patch.object(bench, "batch", return_value=[sample(1)] * 4) as call:
            result = bench.main(ARGS)
        self.assertEqual([result[p]["n"] for p in ("seed", "edit", "revisit")], [12, 24, 4])
        self.assertEqual([c.args[1:] for c in call.call_args_list],
                         [(0, 0), (0, 1), (0, 2), (1, 0), (1, 1), (1, 2),
                          (2, 0), (2, 1), (2, 2), (0, 3)])
        self.assertEqual(result["edit"]["zero_reuse"], 24)
        self.assertIn("cold", result["warning"])
        self.assertNotIn("fixture", json.dumps(result))

    def test_lane_control(self):
        def batch(_, group, turn):
            return [dict(sample(i + 1), cached=0 if turn == 0 or i == 3 else 50000) for i in range(4)]

        with patch.object(bench, "batch", side_effect=batch):
            result = bench.main(ARGS)
        self.assertNotIn("warning", result)
        self.assertEqual(result["edit"]["zero_reuse"], 6)
        self.assertEqual([r["zero_reuse"] for r in result["edit"]["lanes"]], [0, 0, 0, 6])
        self.assertEqual([r["median_s"] for r in result["edit"]["lanes"]], [1, 2, 3, 4])

    def test_slot_guard(self):
        with patch.object(bench, "metrics", return_value={"slots_total": 3}):
            with self.assertRaisesRegex(RuntimeError, "slots"):
                bench.batch(ARGS, 0, 0)

    def test_mismatches(self):
        def check_batch(cached=0, label=True, total=4):
            def fake(_, payload, gate):
                gate.wait()
                messages = json.loads(payload)["messages"]
                answer = messages[0]["content"].split("lot number is ")[1].split(".")[0]
                return dict(sample(1), text=answer if label else "0", cached=cached)
            m = [dict(slots_total=4, emitted_tokens_total=0), dict(emitted_tokens_total=total)]
            with patch.object(bench, "metrics", side_effect=m), patch.object(bench, "stream", fake):
                return bench.batch(ARGS, 0, 0)

        self.assertEqual(len(check_batch()), 4)
        with self.assertRaisesRegex(RuntimeError, "seed"):
            check_batch(cached=1)
        with self.assertRaisesRegex(RuntimeError, "answer"):
            check_batch(label=False)
        with self.assertRaisesRegex(RuntimeError, "unexpected work"):
            check_batch(total=5)


if __name__ == "__main__":
    unittest.main()
