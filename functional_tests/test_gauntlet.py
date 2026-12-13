#!/usr/bin/env python3
"""Runs the element suite through the CLI and tools, and checks the unit suites'
arrays list the same charts as the directory."""

import os
import re
import subprocess
import sys
import unittest
import xml.etree.ElementTree as ElementTree
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import scavtest  # noqa: E402

CHARTS = Path("test_data/charts/gauntlet")
# The one hand-maintained list of the element charts, shared by the unit suites.
SUITES = (Path("src/core/tests/corpus.h"),)
SVG_NS = "{http://www.w3.org/2000/svg}"

# The `GAUNTLET{...}` initializer, then the chart names inside it.
ARRAY = re.compile(r"GAUNTLET\{(.*?)\}", re.S)
NAME = re.compile(r'"([^"]+)"')

PROFILES = ("readable", "compact")


class TestGauntlet(unittest.TestCase):
    cfg: scavtest.Config
    exe: Path
    charts: list[Path]

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = scavtest.load_config()
        name = "scav.exe" if os.name == "nt" else "scav"
        cls.exe = cls.cfg.build_dir / "bin" / name
        cls.charts = sorted((cls.cfg.repo_root / CHARTS).glob("*.scav"))
        assert cls.charts

    def run_scav(self, *args: scavtest.Arg) -> subprocess.CompletedProcess[str]:
        argv = [str(self.exe), *[str(a) for a in args]]
        print(f"+ {' '.join(argv)}", flush=True)
        return subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, cwd=self.cfg.repo_root)

    def test_the_directory_and_the_suites_name_the_same_charts(self) -> None:
        for suite in SUITES:
            with self.subTest(suite=suite.name):
                source = (self.cfg.repo_root / suite).read_text(encoding="utf-8")
                body = ARRAY.search(source)
                self.assertIsNotNone(body, f"no GAUNTLET array in {suite}")
                named = set(NAME.findall(body.group(1)))
                self.assertEqual({c.name for c in self.charts}, named)

    def test_every_chart_is_canonical_and_valid(self) -> None:
        for chart in self.charts:
            with self.subTest(chart=chart.name):
                for verb in (("fmt", "--check"), ("check",)):
                    result = self.run_scav(*verb, (CHARTS / chart.name).as_posix())
                    self.assertEqual("", result.stderr)
                    self.assertEqual("", result.stdout)
                    self.assertEqual(0, result.returncode)

    @scavtest.full_only
    def test_a_start_dot_alone_in_its_rank_is_seated_on_its_state(self) -> None:
        # Under real text and the culled search, `fanwide`'s dot is centred on `S0`, `node_sep`
        # before it across the ranks or `rank_sep` before it along them.
        out = self.run_scav("dump", "--layout", "--search", "culled", CHARTS / "fanwide.scav")
        self.assertEqual(out.returncode, 0, out.stderr)
        boxes = {m[1]: tuple(map(int, m.group(2, 3, 4, 5))) for m in re.finditer(
            r"^  state (\S+) (-?\d+),(-?\d+) (\d+)x(\d+)", out.stdout, re.M)}
        node_sep = int(re.search(r" node_sep (\d+)", out.stdout)[1])
        rank_sep = int(re.search(r" rank_sep (\d+)", out.stdout)[1])
        down = re.search(r"^  rests on .* --orient 0(?: |$)", out.stdout, re.M) is not None
        sx, sy, sw, sh = boxes["S0"]
        dx, dy, dw, dh = boxes["$initial"]
        beside = dy + dh // 2 == sy + sh // 2  # left of `S0`
        over = dx + dw // 2 == sx + sw // 2  # above `S0`
        self.assertTrue(beside or over)
        if beside:
            self.assertEqual(dx + dw + (node_sep if down else rank_sep), sx)
        if over:
            self.assertEqual(dy + dh + (rank_sep if down else node_sep), sy)

    def test_every_chart_renders_at_both_profiles(self) -> None:
        # Unsearched: the unit gauntlet suite searches every chart at both profiles.
        for chart in self.charts:
            for profile in PROFILES:
                with self.subTest(chart=chart.name, profile=profile):
                    result = self.run_scav("render", "--no-search", "--profile", profile,
                                           chart)
                    self.assertEqual("", result.stderr)
                    self.assertEqual(0, result.returncode)
                    root = ElementTree.fromstring(result.stdout)
                    self.assertEqual(f"{SVG_NS}svg", root.tag)
                    # Something was actually drawn.
                    self.assertTrue(list(root))

    @scavtest.full_only
    def test_the_tools_reach_the_suite(self) -> None:
        """`baseline.py --gauntlet` renders every chart; `audit.py --gauntlet` finds
        each one rendered."""
        out = scavtest.fresh_dir(self.cfg.scratch_dir / "gauntlet")
        rendered = scavtest.run(
            [self.cfg.python, self.cfg.repo_root / "tools/baseline.py", "--gauntlet",
             "--scav", self.exe, "--out", out],
            env={k: v for k, v in os.environ.items() if k != "SCAV_BASELINE"})
        self.assertEqual(0, rendered.returncode, rendered.stdout)
        for chart in self.charts:
            self.assertTrue((out / f"{chart.stem}.scav.svg").is_file(), chart.name)

        audited = scavtest.run(
            [self.cfg.python, self.cfg.repo_root / "tools/audit.py", "--gauntlet",
             "--scav", self.exe, "--in", out])
        self.assertEqual(0, audited.returncode, audited.stdout)
        self.assertNotIn("not rendered", audited.stdout)
        self.assertIn("route segments", audited.stdout)


if __name__ == "__main__":
    unittest.main()
