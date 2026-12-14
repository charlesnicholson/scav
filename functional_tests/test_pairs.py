#!/usr/bin/env python3
"""Tests tools/pairs.py: the reader verdicts hold on the corpus, and the tool parses, orders and
tightens as it says."""

import os
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))

import pairs  # noqa: E402
import scavtest  # noqa: E402


def pair(line: str) -> pairs.Pair:
    (only,) = pairs.parse(line)
    return only


class TestParse(unittest.TestCase):
    def test_a_line_names_review_chart_scale_state_and_the_two_drawings(self) -> None:
        got = pair("blind3 dock text pending blind3/dock.term beats blind3/dock.today")
        self.assertEqual(("blind3", "dock", "text", "pending", "blind3/dock.term",
                          "blind3/dock.today"),
                         (got.review, got.chart, got.scale, got.state, got.better, got.worse))

    def test_a_malformed_line_is_rejected_with_its_line_number(self) -> None:
        for line in ("r dock text holds A B", "r dock huge holds A beats B",
                     "r dock text maybe A beats B", "r dock text holds A beats B C"):
            with self.subTest(line=line):
                with self.assertRaisesRegex(ValueError, r"^line 2: "):
                    pairs.parse("# header\n" + line)


class TestStatus(unittest.TestCase):
    def test_tier_0_orders_before_tier_2(self) -> None:
        holds = pair("r c text holds A beats B")
        self.assertEqual("holds", pairs.status(holds, pairs.Drawing((0, 900), False),
                                               pairs.Drawing((1, 100), False)))
        self.assertEqual("WORSE", pairs.status(holds, pairs.Drawing((0, 900), False),
                                               pairs.Drawing((0, 900), False)))

    def test_a_pending_verdict_that_holds_is_reported(self) -> None:
        pending = pair("r c text pending A beats B")
        self.assertEqual("NOW HOLDS", pairs.status(pending, pairs.Drawing((0, 1), False),
                                                   pairs.Drawing((0, 2), False)))
        self.assertEqual("pending", pairs.status(pending, pairs.Drawing((0, 2), False),
                                                 pairs.Drawing((0, 1), False)))

    def test_a_close_verdict_is_reported_and_not_enforced(self) -> None:
        close = pair("r c text close A beats B")
        self.assertEqual("close", pairs.status(close, pairs.Drawing((0, 1), False),
                                               pairs.Drawing((0, 2), False)))
        self.assertEqual("close miss", pairs.status(close, pairs.Drawing((0, 2), False),
                                                    pairs.Drawing((0, 1), False)))

    def test_a_redrawn_drawing_is_not_enforced(self) -> None:
        holds = pair("r c text holds A beats B")
        self.assertEqual("redrawn", pairs.status(holds, pairs.Drawing((0, 9), True),
                                                 pairs.Drawing((0, 1), False)))


class TestTool(unittest.TestCase):
    cfg: scavtest.Config
    exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = scavtest.load_config()
        cls.exe = cls.cfg.build_dir / "bin" / ("scav.exe" if os.name == "nt" else "scav")

    def test_the_reader_verdicts_hold(self) -> None:
        argv = [sys.executable, str(self.cfg.repo_root / "tools/pairs.py"), "check",
                "--scav", str(self.exe)]
        print(f"+ {' '.join(argv)}", flush=True)
        result = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                cwd=self.cfg.repo_root)
        print(result.stdout, result.stderr, flush=True)
        self.assertEqual("", result.stderr)
        self.assertNotIn("WORSE", result.stdout)
        self.assertEqual(0, result.returncode)

    def test_a_drawing_pinned_before_the_lane_reclaim_replays_without_it(self) -> None:
        # blind3's kiln.term was recorded before the reclaim: --no-reclaim draws the reader's SVG.
        flags, digest = pairs.read_pins("blind3/kiln.term")
        bare = [f for f in flags if f != "--no-reclaim"]
        _, skipped = pairs.draw(self.exe, "kiln", "text", [*bare, "--no-reclaim"])
        _, reclaimed = pairs.draw(self.exe, "kiln", "text", bare)
        self.assertEqual(digest, skipped)
        self.assertNotEqual(digest, reclaimed)


if __name__ == "__main__":
    unittest.main()
