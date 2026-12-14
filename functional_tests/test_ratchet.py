#!/usr/bin/env python3
"""Tests tools/ratchet.py: the review checks hold on the corpus, and the tool measures,
reports and tightens as it says on tiny inputs."""

import contextlib
import io
import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))

import annotate  # noqa: E402
import ratchet  # noqa: E402
import scavtest  # noqa: E402


def check(line: str) -> ratchet.Check:
    (only,) = ratchet.parse(line)
    return only


def drawing() -> dict:
    """A drawing as annotate.chart_data gives it. A's top face holds the start arrow at x 350
    between "go" leaving at x 250 and "back" arriving at x 450; "cut" crosses "back" once."""
    def state(name: str, box: list[int], kind: str = "normal", parent: int = 0) -> dict:
        return {"name": name, "kind": kind, "box": box, "parent": parent}

    def trans(name: str, src: int, dst: int, route: list[list[int]]) -> dict:
        return {"name": name, "src": src, "dst": dst, "route": route}

    return {
        "subs": [{"name": "(root)", "box": [0, 0, 2000, 1000]},
                 {"name": "P:0", "box": [1050, 100, 700, 650]},
                 {"name": "A:0", "box": [210, 210, 280, 180]}],
        "states": [state("A", [200, 200, 300, 200]), state("B", [550, 0, 350, 100]),
                   state("C", [200, 600, 300, 200]), state("D", [600, 250, 100, 100]),
                   state("P", [1000, 0, 800, 800]), state("P/Q", [1050, 500, 200, 100], parent=1),
                   state("$initial", [325, 50, 50, 50], kind="initial"),
                   state("A/E", [425, 300, 50, 50], parent=2), None],
        "trans": [trans("$initial -> A", 6, 0, [[350, 100], [350, 200]]),
                  trans('A -> B "go"', 0, 1, [[250, 200], [250, 50], [550, 50]]),
                  trans('B -> A "back"', 1, 0, [[800, 100], [800, 150], [450, 150], [450, 200]]),
                  trans('C -> B "cut"', 2, 1, [[500, 700], [600, 700], [600, 100]]), None],
    }


class TestParse(unittest.TestCase):
    def test_a_line_names_its_mark_chart_scale_state_kind_elements_and_bound(self) -> None:
        text = ("# a comment\n\n"
                "review1 brew 1 text pending bends 'SelfCheck -> Standby \"ok\"' <= 0\n"
                "review2 mill 3 none holds crossings <= 2\n"
                "review2 kiln 1 text holds left_of Firing:watch/$initial Firing:watch/Reading\n")
        first, second, third = ratchet.parse(text)
        self.assertEqual((2, "review1", "brew", "1", "text", "pending", "bends"),
                         (first.at, first.review, first.chart, first.mark, first.scale,
                          first.state, first.kind))
        self.assertEqual(['SelfCheck -> Standby "ok"'], first.names)
        self.assertEqual(0, first.bound)
        self.assertEqual(([], 2, "none"), (second.names, second.bound, second.scale))
        self.assertEqual(["Firing:watch/$initial", "Firing:watch/Reading"], third.names)
        self.assertIsNone(third.bound)

    def test_a_miss_line_names_its_pins_file(self) -> None:
        miss = check("review1 mill 1 text miss crossings <= 0")
        self.assertEqual("miss", miss.state)
        self.assertEqual("review1/mill.1.text", ratchet.pins_name(miss))

    def test_a_malformed_line_is_rejected_with_its_line_number(self) -> None:
        bad = ["review1 brew 1 text holds bends",
               "review1 brew 1 large holds bends T <= 0",
               "review1 brew 1 text maybe bends T <= 0",
               "review1 brew 1 text holds curves T <= 0",
               "review1 brew 1 text holds bends T",
               "review1 brew 1 text holds bends T <= -1",
               "review1 brew 1 text holds bends T U <= 0",
               "review1 brew 1 text holds gap S middle <= 0",
               "review1 brew 1 text holds gap_toward S <= 0",
               "review1 brew 1 text holds same_side A",
               "review1 brew 1 text holds apart T",
               "review1 brew 1 text holds same_side A B <= 0",
               "review1 brew 1 text holds crossings T <= 0",
               "review1 brew 1 text holds left_of A",
               "review1 brew 1 text holds left_of A B <= 3",
               "'review 1' brew 1 text holds bends T <= 0"]
        for line in bad:
            with self.subTest(line=line):
                with self.assertRaisesRegex(ValueError, r"^line 2: "):
                    ratchet.parse("# header\n" + line)


class TestMeasure(unittest.TestCase):
    def value(self, rest: str) -> ratchet.Value:
        return ratchet.measure(check(f"r c 1 text holds {rest}"), drawing())

    def test_route_bends_and_length(self) -> None:
        self.assertEqual(1, self.value("bends 'A -> B \"go\"' <= 9"))
        self.assertEqual(2, self.value("bends 'B -> A \"back\"' <= 9"))
        self.assertEqual(450, self.value("length 'B -> A \"back\"' <= 9"))

    def test_gap_is_to_the_face_of_the_region_the_state_is_in(self) -> None:
        for face, want in (("left", 0), ("top", 400), ("right", 500), ("bottom", 150)):
            with self.subTest(face=face):
                self.assertEqual(want, self.value(f"gap P/Q {face} <= 9"))
        self.assertEqual(200, self.value("gap A top <= 9"))

    def test_gap_toward_is_to_the_face_of_the_region_the_other_state_lies_beyond(self) -> None:
        for other, want in (("D", 15), ("B", 90), ("C", 40)):  # right, top, bottom of A:0
            with self.subTest(other=other):
                self.assertEqual(want, self.value(f"gap_toward A/E {other} <= 9"))
        self.assertEqual(0, self.value("gap_toward P/Q A <= 9"))  # left of P:0
        with self.assertRaisesRegex(ValueError, "beyond no face"):
            self.value("gap_toward A/E A <= 9")

    def test_apart_routes_have_no_ends_closer_than_a_node_gap(self) -> None:
        line = check("r c 1 text holds apart T U")
        data = {"states": [], "trans": [{"name": "T", "route": [[0, 0], [1000, 0]]},
                                        {"name": "U", "route": [[0, ratchet.APART], [0, 2000]]}]}
        self.assertIs(True, ratchet.measure(line, data))
        data["trans"][1]["route"][0] = [0, ratchet.APART - 1]
        self.assertIs(False, ratchet.measure(line, data))

    def test_same_side_states_lie_wholly_beyond_one_face_of_the_first(self) -> None:
        cases = [("same_side P A C", True), ("same_side A B D", True),
                 ("same_side A B C", False), ("same_side A C", True)]
        for rest, want in cases:
            with self.subTest(rest=rest):
                self.assertIs(want, self.value(rest))

    def test_crossings_among_named_routes_or_all(self) -> None:
        self.assertEqual(0, self.value("crossings 'A -> B \"go\"' 'B -> A \"back\"' <= 9"))
        self.assertEqual(1, self.value("crossings 'B -> A \"back\"' 'C -> B \"cut\"' <= 9"))
        self.assertEqual(1, self.value("crossings <= 9"))

    def test_routes_that_touch_or_run_together_do_not_cross(self) -> None:
        leg = [[0, 0], [100, 0]]
        self.assertEqual(1, ratchet.crossings(leg, [[50, -50], [50, 50]]))
        self.assertEqual(0, ratchet.crossings(leg, [[50, 0], [50, 50]]))
        self.assertEqual(0, ratchet.crossings(leg, [[100, 0], [100, 50]]))
        self.assertEqual(0, ratchet.crossings(leg, [[50, 0], [150, 0]]))
        self.assertEqual(2, ratchet.crossings(leg, [[25, -50], [25, 50], [75, 50], [75, -50]]))

    def test_distance_between_boxes(self) -> None:
        self.assertEqual(200, self.value("distance A C <= 9"))
        self.assertEqual(112, self.value("distance A B <= 9"))  # 50 across, 100 down
        self.assertEqual(0, self.value("distance P P/Q <= 9"))

    def test_relative_positions_hold_along_the_chain(self) -> None:
        cases = [("left_of A B", True), ("left_of B A", False), ("above B A C", True),
                 ("above A B", False), ("x_overlap A C", True), ("x_overlap A B", False),
                 ("y_overlap A D", True), ("y_overlap A D B", False)]
        for rest, want in cases:
            with self.subTest(rest=rest):
                self.assertIs(want, self.value(rest))

    def test_a_start_arrow_between_two_ends_on_its_face_is_sandwiched(self) -> None:
        self.assertIs(False, self.value("no_sandwich $initial"))
        data = drawing()
        back = data["trans"][2]  # on through A's top to A/E, so it crosses that face, not ends
        back["dst"] = 7
        back["route"].append([450, 300])
        self.assertIs(True, ratchet.measure(check("r c 1 text holds no_sandwich $initial"), data))

    def test_an_unknown_name_is_an_error(self) -> None:
        with self.assertRaisesRegex(ValueError, "0 elements are named 'Z'"):
            self.value("distance A Z <= 9")


class TestStatus(unittest.TestCase):
    def test_a_regression_is_reported_and_counted(self) -> None:
        checks = [check("r c 1 text holds bends T <= 0"), check("r c 2 text holds left_of A B"),
                  check("r c 3 text holds length T <= 500")]
        values = [1, False, 500]
        self.assertEqual(["WORSE", "WORSE", "holds"],
                         [ratchet.status(c, v) for c, v in zip(checks, values)])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(2, ratchet.report(checks, values, [None] * 3))
        self.assertIn("WORSE      r c 1 text holds bends T <= 0  (now 1)", out.getvalue())
        self.assertIn("3 checks: 1 holds, 2 WORSE", out.getvalue())

    def test_a_pending_check_that_holds_is_reported(self) -> None:
        bends = check("r c 1 text pending bends T <= 0")
        self.assertEqual("NOW HOLDS", ratchet.status(bends, 0))
        self.assertEqual("pending", ratchet.status(bends, 1))
        above = check("r c 1 text pending above A B")
        self.assertEqual("NOW HOLDS", ratchet.status(above, True))
        self.assertEqual("pending", ratchet.status(above, False))

    def test_a_miss_check_the_shipped_drawing_meets_now_holds(self) -> None:
        self.assertEqual("NOW HOLDS", ratchet.status(check("r c 1 text miss bends T <= 0"), 0))
        self.assertEqual("NOW HOLDS", ratchet.status(check("r c 1 text miss above A B"), True))

    def test_a_miss_is_a_cheaper_pinned_drawing_that_meets_the_check(self) -> None:
        miss = check("r c 1 text miss bends T <= 0")
        pinned = ratchet.Reference(0, (0, 900), (0, 1000))
        self.assertEqual("miss", ratchet.status(miss, 1, pinned))

    def test_a_miss_is_worse_when_its_pinned_drawing_costs_no_less(self) -> None:
        miss = check("r c 1 text miss bends T <= 0")
        for cost in ((0, 1000), (0, 1100), (1, 100)):  # Tier 0 orders before Tier 2
            with self.subTest(cost=cost):
                pinned = ratchet.Reference(0, cost, (0, 1000))
                self.assertEqual("WORSE", ratchet.status(miss, 1, pinned))

    def test_a_miss_is_worse_when_its_pinned_drawing_fails_the_check(self) -> None:
        bends = check("r c 1 text miss bends T <= 0")
        self.assertEqual("WORSE", ratchet.status(bends, 1, ratchet.Reference(1, (0, 9), (0, 10))))
        above = check("r c 1 text miss above A B")
        self.assertEqual("WORSE",
                         ratchet.status(above, False, ratchet.Reference(False, (0, 9), (0, 10))))

    def test_tighten_promotes_a_miss_the_shipped_drawing_meets(self) -> None:
        miss = check("r c 1 text miss length T <= 300")
        self.assertEqual("r c 1 text holds length T <= 250", ratchet.tightened(miss, 250))
        self.assertEqual(miss.text, ratchet.tightened(miss, 350))
        above = check("r c 1 text miss above A B")
        self.assertEqual("r c 1 text holds above A B", ratchet.tightened(above, True))

    def test_tighten_lowers_a_bound_and_never_raises_one(self) -> None:
        holds = check("r c 1 text holds length 'A -> B \"go\"' <= 500")
        self.assertEqual("r c 1 text holds length 'A -> B \"go\"' <= 400",
                         ratchet.tightened(holds, 400))
        self.assertEqual(holds.text, ratchet.tightened(holds, 500))
        self.assertEqual(holds.text, ratchet.tightened(holds, 600))
        pending = check("r c 1 text pending length T <= 300")
        self.assertEqual("r c 1 text holds length T <= 250", ratchet.tightened(pending, 250))
        self.assertEqual(pending.text, ratchet.tightened(pending, 350))
        above = check("r c 1 text pending above A B")
        self.assertEqual("r c 1 text holds above A B", ratchet.tightened(above, True))
        self.assertEqual(above.text, ratchet.tightened(above, False))


def write_pins(root: Path, name: str, flags: str) -> None:
    """A pins file as tools/pairs.py writes it; the ratchet does not read its digest."""
    path = root / f"{name}.pins"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(f"{flags}\n{'0' * 64}\n", encoding="utf-8")


class TestMiss(unittest.TestCase):
    def test_a_miss_replays_its_pins_and_compares_costs(self) -> None:
        calls = []

        def chart_data(scav: Path, chart: Path, flags: list[str]) -> dict:
            data = drawing()
            data["cost"] = (0, 1000)
            if "--no-search" in flags:  # the pinned drawing draws "back" straight, cheaper
                calls.append(flags)
                data["trans"][2]["route"] = [[800, 100], [800, 200]]
                data["cost"] = (0, 900)
            return data

        miss = check("r brew 1 text miss bends 'B -> A \"back\"' <= 0")
        with tempfile.TemporaryDirectory() as tmp:
            write_pins(Path(tmp), "r/brew.1.text", "--portfolio-row 0 --rank 1:2")
            with mock.patch.object(annotate, "chart_data", chart_data):
                values, pinned = ratchet.evaluate([miss], Path("scav"), Path(tmp))
        self.assertEqual([["--portfolio-row", "0", "--rank", "1:2", "--no-search"]], calls)
        self.assertEqual(([2], [ratchet.Reference(0, (0, 900), (0, 1000))]), (values, pinned))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(0, ratchet.report([miss], values, pinned))
        self.assertIn("1 checks: 1 miss", out.getvalue())


class TestTool(unittest.TestCase):
    cfg: scavtest.Config
    exe: Path
    scratch: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = scavtest.load_config()
        cls.exe = cls.cfg.build_dir / "bin" / ("scav.exe" if os.name == "nt" else "scav")
        cls.scratch = scavtest.fresh_dir(cls.cfg.scratch_dir / "ratchet")

    def ratchet(self, *args: scavtest.Arg) -> subprocess.CompletedProcess[str]:
        argv = [sys.executable, str(self.cfg.repo_root / "tools/ratchet.py"), *map(str, args),
                "--scav", str(self.exe)]
        print(f"+ {' '.join(argv)}", flush=True)
        result = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                cwd=self.cfg.repo_root)
        print(result.stdout, result.stderr, flush=True)
        return result

    def test_the_review_checks_hold(self) -> None:
        if self.cfg.build_type != "Release" or self.cfg.instrumented:  # same drawings, slower search
            self.skipTest("release builds only")
        result = self.ratchet("check")
        self.assertEqual("", result.stderr)
        self.assertNotIn("WORSE", result.stdout)
        self.assertEqual(0, result.returncode)

    def test_check_and_tighten_on_brew(self) -> None:
        ok = "'SelfCheck -> Standby \"ok\"'"
        (now,), _ = ratchet.evaluate([check(f"r brew 1 text holds length {ok} <= 0")], self.exe)
        lines = [f"r brew 1 text holds length {ok} <= {now - 1}",
                 f"r brew 2 text holds length {ok} <= {now + 100}",
                 f"r brew 3 text pending length {ok} <= {now}",
                 f"r brew 4 text pending length {ok} <= {now - 1}",
                 "r brew 5 text holds x_overlap Off Off"]
        path = self.scratch / "checks.txt"
        path.write_text("# brew\n" + "\n".join(lines) + "\n", encoding="utf-8")

        result = self.ratchet("check", "--checks", path)
        self.assertEqual(1, result.returncode)
        got = [line.split("  ")[0].strip() for line in result.stdout.splitlines()[:5]]
        self.assertEqual(["WORSE", "better", "NOW HOLDS", "pending", "holds"], got)
        self.assertIn(f"(now {now})", result.stdout)

        result = self.ratchet("tighten", "--checks", path)
        self.assertEqual(1, result.returncode)
        want = [lines[0], f"r brew 2 text holds length {ok} <= {now}",
                f"r brew 3 text holds length {ok} <= {now}", lines[3], lines[4]]
        self.assertEqual("# brew\n" + "\n".join(want) + "\n", path.read_text(encoding="utf-8"))

        path.write_text("\n".join(want[1:]) + "\n", encoding="utf-8")
        result = self.ratchet("tighten", "--checks", path)
        self.assertEqual(0, result.returncode)
        self.assertEqual("\n".join(want[1:]) + "\n", path.read_text(encoding="utf-8"))

    def test_check_and_tighten_a_miss_on_brew(self) -> None:
        brew = annotate.CORPUS / "brew.scav"
        shipped = annotate.chart_data(self.exe, brew, [])
        unsearched = annotate.chart_data(self.exe, brew, ["--portfolio-row", "0", "--no-search"])
        self.assertLess(shipped["cost"], unsearched["cost"])
        lengths = {t["name"]: (annotate.length(t["route"]), annotate.length(u["route"]))
                   for t, u in zip(shipped["trans"], unsearched["trans"]) if t}
        name, (now, shorter) = max(lengths.items(), key=lambda kv: kv[1][0] - kv[1][1])
        self.assertLess(shorter, now)  # a route the unsearched drawing draws shorter
        ok = shlex.quote('SelfCheck -> Standby "ok"')
        ok_now = lengths['SelfCheck -> Standby "ok"'][0]
        lines = [f"r brew 1 text miss length {ok} <= {ok_now}",
                 f"r brew 2 text miss length {shlex.quote(name)} <= {shorter}",
                 f"r brew 3 text miss length {ok} <= {ok_now - 1}"]
        root = scavtest.fresh_dir(self.scratch / "miss")
        write_pins(root / "pairs", "r/brew.2.text", "--portfolio-row 0")  # meets, costs more
        write_pins(root / "pairs", "r/brew.3.text", shipped["pins"])  # costs the same, fails
        path = root / "checks.txt"
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")

        result = self.ratchet("check", "--checks", path)
        self.assertEqual(1, result.returncode)
        got = [line.split("  ")[0].strip() for line in result.stdout.splitlines()[:3]]
        self.assertEqual(["NOW HOLDS", "WORSE", "WORSE"], got)

        result = self.ratchet("tighten", "--checks", path)
        self.assertEqual(1, result.returncode)
        want = [f"r brew 1 text holds length {ok} <= {ok_now}", *lines[1:]]
        self.assertEqual("\n".join(want) + "\n", path.read_text(encoding="utf-8"))

    def test_an_unknown_element_fails_naming_its_line(self) -> None:
        path = self.scratch / "unknown.txt"
        path.write_text("r brew 1 text holds bends 'Off -> Nowhere' <= 0\n", encoding="utf-8")
        result = self.ratchet("check", "--checks", path)
        self.assertEqual(1, result.returncode)
        self.assertIn("line 1: 0 elements are named 'Off -> Nowhere'", result.stderr)


if __name__ == "__main__":
    unittest.main()
