#!/usr/bin/env python3
"""Tests tools/jitter.py's configuration parsing, run parsing, worse rule and seed-matched sums."""

import json
import math
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))

import jitter  # noqa: E402

STATS = {"cpu_ms": 7, "search": {"searches": 3, "moves": {
    "rank": {"offered": 10, "deduped": 2, "pruned": 3, "taken": 1},
    "face": {"offered": 5, "deduped": 1, "pruned": 0, "taken": 0}}}}
DUMP = {"geometry": {"rests_on": "--portfolio-row 0", "cost": {
    "t0_violations": 0, "t2": 1234, "tier2": {"bends": 4, "crossings": 1}}}}
TIME = """        1.25 real         1.00 user         0.50 sys
            3670016  maximum resident set size
                   0  average shared memory size
            47245023  instructions retired
            16590142  cycles elapsed
             2687336  peak memory footprint
"""


def runs(*t2s: int) -> dict[int, dict]:
    return {seed: {"t2": t2} for seed, t2 in enumerate(t2s)}


class TestConfig(unittest.TestCase):
    def test_name_binary_environment_and_flags(self) -> None:
        c = jitter.parse_config("fast /x/scav SCAV_X_ROWS=1 SCAV_X_CAND=100 --search culled")
        self.assertEqual("fast", c["name"])
        self.assertEqual("/x/scav", c["scav"])
        self.assertEqual({"SCAV_X_ROWS": "1", "SCAV_X_CAND": "100"}, c["env"])
        self.assertEqual(["--search", "culled"], c["flags"])

    def test_flags_alone_leave_the_binary_unset(self) -> None:
        c = jitter.parse_config("deep --search culled")
        self.assertIsNone(c["scav"])
        self.assertEqual({}, c["env"])
        self.assertEqual(["--search", "culled"], c["flags"])

    def test_a_flag_value_with_an_equals_sign_stays_a_flag(self) -> None:
        c = jitter.parse_config("x --profile a=b")
        self.assertEqual({}, c["env"])
        self.assertEqual(["--profile", "a=b"], c["flags"])

    def test_a_name_is_required(self) -> None:
        with self.assertRaises(SystemExit):
            jitter.parse_config("")
        with self.assertRaises(SystemExit):
            jitter.parse_config("--search culled")


class TestParse(unittest.TestCase):
    def test_record_of_reads_the_stats_line_and_the_dump(self) -> None:
        rec = jitter.record_of(json.dumps(STATS) + "\n" + json.dumps(DUMP))
        self.assertEqual(0, rec["t0"])
        self.assertEqual(1234, rec["t2"])
        self.assertEqual(15, rec["offered"])
        self.assertEqual(9, rec["scored"])
        self.assertEqual(3, rec["searches"])
        self.assertEqual("--portfolio-row 0", rec["rests_on"])

    def test_time_of_reads_bsd_time(self) -> None:
        t = jitter.time_of(TIME)
        self.assertEqual(47245023, t["instructions"])
        self.assertEqual(3670016, t["rss"])
        self.assertAlmostEqual(1.25, t["wall"])
        self.assertAlmostEqual(1.5, t["cpu"])

    def test_time_of_without_counters_is_zero(self) -> None:
        self.assertEqual({"instructions": 0, "rss": 0, "wall": 0.0, "cpu": 0.0},
                         jitter.time_of(""))


class TestWorse(unittest.TestCase):
    def test_every_run_above_every_other_by_more_than_two_percent(self) -> None:
        self.assertTrue(jitter.worse(runs(1030, 1050), runs(1000, 1009)))

    def test_one_run_within_two_percent_is_not_worse(self) -> None:
        self.assertFalse(jitter.worse(runs(1020, 1050), runs(1000, 990)))

    def test_overlapping_spans_are_not_worse(self) -> None:
        self.assertFalse(jitter.worse(runs(1100, 900), runs(1000, 1000)))

    def test_no_runs_is_not_worse(self) -> None:
        self.assertFalse(jitter.worse({}, runs(1000)))
        self.assertFalse(jitter.worse(runs(1000), {}))


class TestSeedMatched(unittest.TestCase):
    def test_each_seed_against_the_same_seed(self) -> None:
        base = {"a": runs(100, 200), "b": runs(300, 400)}
        other = {"a": runs(110, 200), "b": runs(330, 300)}
        m = jitter.seed_matched(base, other)
        self.assertEqual({0: (400, 440), 1: (600, 500)}, m["sums"])
        self.assertAlmostEqual(((440 / 400) + (500 / 600)) / 2, m["sum_ratio"])
        ratios = [1.1, 1.0, 1.1, 0.75]
        self.assertAlmostEqual(math.exp(sum(map(math.log, ratios)) / 4), m["geomean"])
        self.assertEqual(4, m["pairs"])

    def test_a_seed_one_side_lacks_is_left_out(self) -> None:
        m = jitter.seed_matched({"a": runs(100, 200)}, {"a": runs(150)})
        self.assertEqual({0: (100, 150)}, m["sums"])
        self.assertEqual(1, m["pairs"])


if __name__ == "__main__":
    unittest.main()
