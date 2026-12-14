#!/usr/bin/env python3
"""Tests tools/annotate.py: the page it builds, and the report it prints from notes.
The browser test runs only when SCAV_CHROME names a Chrome binary."""

import base64
import json
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))

import annotate  # noqa: E402
import scavtest  # noqa: E402

BREW = Path("test_data/charts/brew.scav")
VAC = Path("test_data/charts/vac.scav")
TCP = Path("test_data/charts/tcp.scav")
ESTOP = Path("test_data/charts/estop.scav")
DATA = re.compile(r'<script type="application/json" id="data">(.*?)</script>', re.S)


class Context:
    cfg: scavtest.Config
    exe: Path
    tool: Path
    scratch: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = scavtest.load_config()
        cls.exe = cls.cfg.build_dir / "bin" / ("scav.exe" if os.name == "nt" else "scav")
        cls.tool = cls.cfg.repo_root / "tools" / "annotate.py"
        cls.scratch = cls.cfg.scratch_dir / "annotate"
        cls.scratch.mkdir(parents=True, exist_ok=True)

    @classmethod
    def annotate(cls, *args: scavtest.Arg) -> subprocess.CompletedProcess[str]:
        argv = [sys.executable, str(cls.tool), *[str(a) for a in args]]
        print(f"+ {' '.join(argv)}", flush=True)
        return subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                              cwd=cls.cfg.repo_root)

    @classmethod
    def page(cls, name: str, *args: scavtest.Arg) -> tuple[Path, dict]:
        """Builds a page into the scratch directory; returns its path and inlined data."""
        out = cls.scratch / name
        result = cls.annotate("page", "-o", out, "--scav", cls.exe, *args)
        assert result.returncode == 0, result.stderr
        return out, json.loads(DATA.search(out.read_text(encoding="utf-8")).group(1))

    @classmethod
    def dump(cls, *args: scavtest.Arg) -> dict:
        argv = [str(cls.exe), "dump", "--layout", "--json", *[str(a) for a in args]]
        out = subprocess.run(argv, stdout=subprocess.PIPE, text=True, check=True,
                             cwd=cls.cfg.repo_root)
        return json.loads(out.stdout)


def named(items: list[dict | None], name: str) -> dict:
    return next(i for i in items if i and i["name"] == name)


class TestPage(Context, unittest.TestCase):
    html: Path
    data: dict

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        cls.html, cls.data = cls.page("brew.html", BREW)

    def test_each_element_has_its_qualified_name_and_source_line(self) -> None:
        chart = self.data["charts"][0]
        self.assertEqual("brew.scav", chart["name"])
        self.assertEqual(BREW.as_posix(), chart["path"])
        cases = [
            (chart["trans"][2], 'SelfCheck -> Standby "ok"', 13),
            (chart["trans"][6],
             'Brewing:water/Pumping -> Brewing:water/Pumping "pressure adjust"', 24),
            (chart["trans"][0], "$initial -> Off", 11),
            (chart["states"][2], "SelfCheck", 9),
            (chart["states"][4], "Brewing:water/Heating", 20),
            (chart["states"][9], "Brewing:water/$initial", 22),
            (chart["subs"][2], "Brewing:grinder", 26),
        ]
        for element, name, line in cases:
            with self.subTest(name=name):
                self.assertEqual(name, element["name"])
                self.assertEqual(line, element["line"])
                self.assertEqual(BREW.as_posix(), element["file"])
        self.assertEqual("choice", chart["states"][2]["kind"])

    def test_the_page_carries_the_drawing_it_shows(self) -> None:
        doc = self.dump(BREW)
        geom = doc["geometry"]
        chart = self.data["charts"][0]
        self.assertEqual(geom["rests_on"], chart["pins"])
        self.assertEqual(f"{geom['coordinate_hash']:08x}", chart["coordinate"])
        self.assertEqual(geom["state"][1], chart["states"][1]["box"])
        self.assertEqual(geom["route"][2], chart["trans"][2]["route"])
        label = geom["placed"][geom["placed_subject"].index(2)]
        self.assertEqual(label, chart["trans"][2]["label"])
        self.assertIsNone(chart["trans"][0]["label"])
        self.assertEqual([], self.data["flags"])
        html = self.html.read_text(encoding="utf-8")
        self.assertIn('class="scav-trans scav-id-2"', html)
        self.assertNotIn("<?xml", html)

    def test_included_elements_name_their_own_document(self) -> None:
        _, data = self.page("vac.html", VAC)
        chart = data["charts"][0]
        full = named(chart["trans"], 'dock/On/Charging -> dock/lamp/Solid "full"')
        self.assertEqual(("test_data/charts/dock.scav", 14), (full["file"], full["line"]))
        solid = named(chart["states"], "dock/lamp/Solid")
        self.assertEqual(("test_data/charts/led.scav", 8), (solid["file"], solid["line"]))
        idle = named(chart["states"], "On:aux/Idle")
        self.assertEqual(("test_data/charts/vac.scav", 29), (idle["file"], idle["line"]))

    @scavtest.full_only
    def test_a_drawing_the_search_would_improve_from_its_pins_still_replays(self) -> None:
        # Under the fast search, tcp's pins searched again find another drawing.
        _, data = self.page("tcp.html", TCP)
        geom = self.dump(TCP)["geometry"]
        self.assertEqual(f"{geom['coordinate_hash']:08x}", data["charts"][0]["coordinate"])
        again = self.dump(*geom["rests_on"].split(), TCP)["geometry"]
        self.assertNotEqual(geom["coordinate_hash"], again["coordinate_hash"])

    def test_layout_flags_pass_through(self) -> None:
        _, data = self.page("brew-notext.html", BREW, "--", "--no-text")
        geom = self.dump("--no-text", BREW)["geometry"]
        self.assertEqual(["--no-text"], data["flags"])
        self.assertEqual(geom["rests_on"], data["charts"][0]["pins"])
        self.assertEqual(f"{geom['coordinate_hash']:08x}", data["charts"][0]["coordinate"])


class TestRouteMeasures(unittest.TestCase):
    def test_bends_count_turns_not_points(self) -> None:
        self.assertEqual(0, annotate.bends([[0, 0], [0, 100]]))
        self.assertEqual(1, annotate.bends([[0, 0], [0, 100], [50, 100]]))
        self.assertEqual(2, annotate.bends([[0, 0], [0, 100], [50, 100], [50, 300]]))
        self.assertEqual(0, annotate.bends([[0, 0], [100, 0], [250, 0], [400, 0]]))
        self.assertEqual(1, annotate.bends([[0, 0], [0, 100], [0, 100], [50, 100]]))

    def test_length_sums_the_legs(self) -> None:
        self.assertEqual(150, annotate.length([[0, 0], [0, 100], [50, 100]]))
        self.assertEqual(5, annotate.length([[0, 0], [3, 4]]))

    def test_face_is_the_box_side_a_point_lies_on(self) -> None:
        box = [100, 200, 400, 300]
        self.assertEqual("left", annotate.face(box, [100, 300]))
        self.assertEqual("right", annotate.face(box, [500, 300]))
        self.assertEqual("top", annotate.face(box, [300, 200]))
        self.assertEqual("bottom", annotate.face(box, [300, 500]))


def box_text(r: list[int]) -> str:
    return f"{r[0]},{r[1]} {r[2]}x{r[3]}"


class TestReport(Context, unittest.TestCase):
    geom: dict

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        cls.geom = cls.dump(BREW)["geometry"]
        cls.drafts = scavtest.fresh_dir(cls.scratch / "drafts")

    def notes(self, coordinate: str | None = None, marks: list[dict] = (),
              reviewed: bool = False) -> Path:
        """A notes file as the page copies it, for brew and an untouched estop."""
        brew = {"path": BREW.as_posix(), "reviewed": reviewed, "note": "too tall",
                "pins": self.geom["rests_on"],
                "coordinate": coordinate or f"{self.geom['coordinate_hash']:08x}",
                "marks": list(marks)}
        estop = {"path": ESTOP.as_posix(), "reviewed": False, "note": "", "pins": "",
                 "coordinate": "", "marks": []}
        return self.write_notes({"brew.scav": brew, "estop.scav": estop})

    def write_notes(self, charts: dict) -> Path:
        path = self.scratch / "notes.json"
        path.write_text(json.dumps({"page": "p", "commit": "c", "scav": "scav", "flags": [],
                                    "charts": charts}))
        return path

    def check(self, draft: Path) -> None:
        for verb in (("check",), ("fmt", "--check")):
            result = scavtest.run([self.exe, *verb, draft])
            self.assertEqual(0, result.returncode, result.stdout)

    def report(self, notes: Path) -> list[str]:
        result = self.annotate("report", notes, "--scav", self.exe, "--drafts", self.drafts)
        self.assertEqual(0, result.returncode, result.stderr)
        return result.stdout.splitlines()

    def test_the_drawing_is_checked_and_its_replay_printed(self) -> None:
        lines = self.report(self.notes())
        coordinate = f"{self.geom['coordinate_hash']:08x}"
        self.assertIn(f"  drawing unchanged: coordinate {coordinate}", lines)
        exe = annotate.shown(self.exe)
        self.assertIn(f"  replay: {exe} render -o brew.svg {self.geom['rests_on']} --no-search "
                      f"{BREW.as_posix()}", lines)
        self.assertIn("  note: too tall", lines)
        self.assertIn("not reviewed: estop.scav", lines)

    def test_a_changed_drawing_is_flagged(self) -> None:
        lines = self.report(self.notes(coordinate="00000000"))
        coordinate = f"{self.geom['coordinate_hash']:08x}"
        self.assertIn(f"  drawing CHANGED: recorded 00000000, now {coordinate}; the geometry "
                      f"below is the current drawing's", lines)

    def test_a_reviewed_chart_without_marks_reads_as_fine(self) -> None:
        lines = self.report(self.notes(reviewed=True))
        self.assertIn(f"brew.scav  {BREW.as_posix()}  reviewed, fine", lines)

    def test_each_marked_element_is_described(self) -> None:
        mark = {"elements": [
                    {"kind": "trans", "id": 2, "name": 'SelfCheck -> Standby "ok"',
                     "file": BREW.as_posix(), "line": 13},
                    {"kind": "state", "id": 1, "name": "Standby (old name)",
                     "file": BREW.as_posix(), "line": 8}],
                "region": None, "move": None, "tags": ["should be straight", "too long"],
                "note": "straight down"}
        lines = self.report(self.notes(marks=[mark]))
        self.assertIn(f"brew.scav  {BREW.as_posix()}  1 mark", lines)
        self.assertIn("  #1 should be straight, too long: straight down", lines)
        self.assertIn(f'    trans 2 SelfCheck -> Standby "ok"  {BREW.as_posix()}:13', lines)
        route = self.geom["route"][2]
        self.assertIn("      route " + " ".join(f"({x},{y})" for x, y in route), lines)
        at = lines.index("      route " + " ".join(f"({x},{y})" for x, y in route))
        self.assertRegex(lines[at + 1], r"^      \d+ bends?, length \d+, leaves SelfCheck "
                                        r"(top|bottom|left|right), enters Standby "
                                        r"(top|bottom|left|right)$")
        label = self.geom["placed"][self.geom["placed_subject"].index(2)]
        self.assertEqual(f"      label {box_text(label)}", lines[at + 2])
        self.assertIn(f"    state 1 Standby  normal  {BREW.as_posix()}:8  box "
                      f"{box_text(self.geom['state'][1])}  (recorded as Standby (old name))",
                      lines)

    def test_a_region_lists_every_element_it_meets(self) -> None:
        x, y, w, h = self.geom["state"][4]  # Brewing:water/Heating, inside Brewing
        region = [x - 50, y - 50, w + 100, h + 100]
        mark = {"elements": [{"kind": "state", "id": 4, "name": "Brewing:water/Heating",
                              "file": BREW.as_posix(), "line": 20}],
                "region": region, "move": None, "tags": ["whitespace"], "note": ""}
        lines = self.report(self.notes(marks=[mark]))
        self.assertIn("  #1 whitespace", lines)
        self.assertIn(f"    region {box_text(region)}", lines)
        meets = next(line for line in lines if line.startswith("    region meets: "))
        self.assertIn("state 3 Brewing (encloses)", meets)
        self.assertIn("state 4 Brewing:water/Heating (inside)", meets)
        self.assertNotIn("state 0 Off", meets)

    def test_a_move_says_where_the_state_should_go(self) -> None:
        x, y, w, h = self.geom["state"][0]  # Off
        centre = [x + (w // 2), y + (h // 2)]
        mark = {"elements": [{"kind": "state", "id": 0, "name": "Off", "file": BREW.as_posix(),
                              "line": 7}],
                "region": None, "move": {"state": 0, "from": centre,
                                         "to": [centre[0] + 1000, centre[1] - 40]},
                "tags": ["should swap or move"], "note": ""}
        lines = self.report(self.notes(marks=[mark]))
        self.assertIn(f"    move state 0 Off from ({centre[0]},{centre[1]}) to "
                      f"({centre[0] + 1000},{centre[1] - 40}): right 1000, up 40; box would be "
                      f"{box_text([x + 1000, y - 40, w, h])}", lines)

    def test_each_mark_gets_a_draft_chart_that_checks(self) -> None:
        def el(kind: str, i: int) -> dict:
            return {"kind": kind, "id": i, "name": "", "file": BREW.as_posix(), "line": 0}

        straight = {"elements": [el("trans", 2), el("state", 1)], "region": None,
                    "move": None, "tags": ["should be straight"], "note": "straight down"}
        nested = {"elements": [el("trans", 4), el("state", 7)], "region": None, "move": None,
                  "tags": [], "note": ""}
        empty = {"elements": [], "region": [0, 0, 1, 1], "move": None, "tags": [], "note": ""}
        lines = self.report(self.notes(marks=[straight, nested, empty]))

        first = self.drafts / "brew_1_draft.scav"
        self.assertIn(f"    draft {annotate.shown(first)}: scav check passes", lines)
        self.check(first)
        text = first.read_text(encoding="utf-8")
        self.assertIn('chart brew_1_draft "draft: brew.scav mark 1" {', text)
        self.assertIn("// should be straight: straight down", text)
        for want in ("state SelfCheck choice", 'state Standby "warm and idle"',
                     'trans SelfCheck -> Standby "ok"'):
            self.assertIn(want, text)
        self.assertNotIn("Brewing", text)
        self.assertNotIn("Off", text)

        second = self.drafts / "brew_2_draft.scav"
        self.check(second)
        text = second.read_text(encoding="utf-8")
        for want in ('submachine water "boiler and pump" {', "submachine grinder {",
                     "state Heating", "trans * -> Heating", "state Dosing"):
            self.assertIn(want, text)
        self.assertNotIn("Pumping", text)
        self.assertNotIn("Grinding", text)
        self.assertIn("    no draft: the mark names no state or transition", lines)

    def test_a_draft_flattens_included_documents(self) -> None:
        geom = self.dump(VAC)["geometry"]
        full = 8  # dock/On/Charging -> dock/lamp/Solid "full"
        vac = {"path": VAC.as_posix(), "reviewed": False, "note": "", "pins": geom["rests_on"],
               "coordinate": f"{geom['coordinate_hash']:08x}",
               "marks": [{"elements": [{"kind": "trans", "id": full,
                                        "name": 'dock/On/Charging -> dock/lamp/Solid "full"',
                                        "file": "test_data/charts/dock.scav", "line": 14}],
                          "region": None, "move": None, "tags": [], "note": ""}]}
        lines = self.report(self.write_notes({"vac.scav": vac}))
        self.assertIn(f'    trans {full} dock/On/Charging -> dock/lamp/Solid "full"  '
                      f"test_data/charts/dock.scav:14", lines)
        draft = self.drafts / "vac_1_draft.scav"
        self.check(draft)
        text = draft.read_text(encoding="utf-8")
        for want in ("state dock {", "state lamp {", "state Solid", "state On {",
                     "state Charging", 'trans dock/On/Charging -> dock/lamp/Solid "full"'):
            self.assertIn(want, text)
        self.assertNotIn("include", text)


class Chrome:
    """Headless Chrome driven over --remote-debugging-pipe: NUL-ended JSON on fds 3 and 4."""

    def __init__(self, binary: str, width: int = 1400, height: int = 900) -> None:
        import fcntl  # POSIX only, like the pipe this class drives

        self.profile = tempfile.mkdtemp(prefix="scav-annotate-chrome-")
        to_chrome, self.to_w = os.pipe()
        self.from_r, from_chrome = os.pipe()

        def fds() -> None:  # copies both ends above fd 10, then onto fds 3 and 4
            a = fcntl.fcntl(to_chrome, fcntl.F_DUPFD, 10)
            b = fcntl.fcntl(from_chrome, fcntl.F_DUPFD, 10)
            os.dup2(a, 3)
            os.dup2(b, 4)

        self.proc = subprocess.Popen(
            [binary, "--headless=new", "--remote-debugging-pipe", "--no-first-run",
             "--no-default-browser-check", f"--user-data-dir={self.profile}",
             f"--window-size={width},{height}", "--hide-scrollbars", "about:blank"],
            preexec_fn=fds, close_fds=False, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        os.close(to_chrome)
        os.close(from_chrome)
        self.buf, self.seq = b"", 0
        target = self.send("Target.createTarget", url="about:blank")["targetId"]
        self.session = self.send("Target.attachToTarget", targetId=target,
                                 flatten=True)["sessionId"]
        self.call("Emulation.setDeviceMetricsOverride", width=width, height=height,
                  deviceScaleFactor=1, mobile=False)

    def close(self) -> None:
        self.proc.kill()
        self.proc.wait()
        os.close(self.to_w)
        os.close(self.from_r)
        shutil.rmtree(self.profile, ignore_errors=True)

    def send(self, method: str, session: str | None = None, **params: object) -> dict:
        self.seq += 1
        msg: dict = {"id": self.seq, "method": method, "params": params}
        if session:
            msg["sessionId"] = session
        os.write(self.to_w, json.dumps(msg).encode() + b"\0")
        while True:
            while b"\0" not in self.buf:
                if not select.select([self.from_r], [], [], 30)[0]:
                    raise TimeoutError(method)
                chunk = os.read(self.from_r, 1 << 16)
                if not chunk:
                    raise EOFError(method)
                self.buf += chunk
            raw, self.buf = self.buf.split(b"\0", 1)
            reply = json.loads(raw)
            if reply.get("id") == self.seq:
                if "error" in reply:
                    raise RuntimeError(f"{method}: {reply['error']}")
                return reply["result"]

    def call(self, method: str, **params: object) -> dict:
        return self.send(method, self.session, **params)

    def eval(self, expr: str) -> object:
        got = self.call("Runtime.evaluate", expression=expr, returnByValue=True,
                        awaitPromise=True)
        if "exceptionDetails" in got:
            raise RuntimeError(got["exceptionDetails"])
        return got["result"].get("value")

    def load(self, url: str) -> None:
        self.call("Page.navigate", url=url)
        for _ in range(200):
            if self.eval("document.readyState") == "complete":
                return
            select.select([], [], [], 0.05)
        raise TimeoutError(url)

    def mouse(self, kind: str, x: float, y: float, modifiers: int = 0,
              buttons: int = 0) -> None:
        self.call("Input.dispatchMouseEvent", type=kind, x=x, y=y, modifiers=modifiers,
                  button="left" if kind != "mouseMoved" or buttons else "none",
                  buttons=buttons, clickCount=1 if kind != "mouseMoved" else 0)

    def click(self, x: float, y: float, modifiers: int = 0) -> None:
        self.mouse("mouseMoved", x, y, modifiers)
        self.mouse("mousePressed", x, y, modifiers, 1)
        self.mouse("mouseReleased", x, y, modifiers)

    def drag(self, a: tuple[float, float], b: tuple[float, float], modifiers: int = 0) -> None:
        self.mouse("mouseMoved", *a, modifiers)
        self.mouse("mousePressed", *a, modifiers, 1)
        for k in range(1, 6):
            t = k / 5
            self.mouse("mouseMoved", a[0] + ((b[0] - a[0]) * t), a[1] + ((b[1] - a[1]) * t),
                       modifiers, 1)
        self.mouse("mouseReleased", *b, modifiers)

    def screenshot(self, path: Path) -> None:
        png = self.call("Page.captureScreenshot", format="png")["data"]
        path.write_bytes(base64.b64decode(png))


SHIFT, ALT = 8, 1  # CDP modifier bits


@unittest.skipUnless(os.environ.get("SCAV_CHROME") and os.name != "nt",
                     "SCAV_CHROME names no Chrome binary")
class TestPageInBrowser(Context, unittest.TestCase):
    """Real mouse input on the brew page: a click, a shift-click and a drag, then Copy."""

    def setUp(self) -> None:
        self.html, self.data = self.page("brew-browser.html", BREW)
        self.chrome = Chrome(os.environ["SCAV_CHROME"])
        self.addCleanup(self.chrome.close)
        self.chrome.load(self.html.as_uri())
        self.shots = self.scratch / "shots"
        self.shots.mkdir(exist_ok=True)

    def at(self, x: float, y: float) -> tuple[float, float]:
        """A scav-unit point on the shown chart, in client pixels."""
        return tuple(self.chrome.eval(
            "(() => { const s = document.querySelector('.chart:not([hidden]) svg');"
            f" const p = new DOMPoint({x}, {y}).matrixTransform(s.getScreenCTM());"
            " return [p.x, p.y]; })()"))

    def copied(self) -> dict:
        self.chrome.eval("document.getElementById('copy').click()")
        return json.loads(self.chrome.eval("document.getElementById('out').value"))

    def test_click_shift_click_and_drag_make_marks_that_copy_and_persist(self) -> None:
        chart = self.data["charts"][0]
        (x0, y0), (x1, y1) = chart["trans"][2]["route"][:2]  # SelfCheck -> Standby, first leg
        self.chrome.click(*self.at((x0 + x1) / 2, (y0 + y1) / 2))
        self.chrome.screenshot(self.shots / "1-click.png")
        bx, by, bw, bh = chart["states"][1]["box"]  # Standby
        self.chrome.click(*self.at(bx + (bw / 4), by + (bh / 4)), SHIFT)
        self.chrome.screenshot(self.shots / "2-shift-click.png")
        ox, oy, ow, oh = chart["states"][0]["box"]  # Off
        region = (ox - 100, oy - 100, ow + 200, oh + 200)
        self.chrome.drag(self.at(region[0], region[1]),
                         self.at(region[0] + region[2], region[1] + region[3]))
        self.chrome.screenshot(self.shots / "3-drag.png")

        notes = self.copied()
        self.assertEqual(self.data["page"], notes["page"])
        self.assertEqual([], notes["flags"])
        brew = notes["charts"]["brew.scav"]
        self.assertEqual(chart["pins"], brew["pins"])
        self.assertEqual(chart["coordinate"], brew["coordinate"])
        self.assertEqual(BREW.as_posix(), brew["path"])
        first, second = brew["marks"]
        self.assertEqual([{"kind": "trans", "id": 2, "name": 'SelfCheck -> Standby "ok"',
                           "file": BREW.as_posix(), "line": 13},
                          {"kind": "state", "id": 1, "name": "Standby",
                           "file": BREW.as_posix(), "line": 8}], first["elements"])
        self.assertIsNone(first["region"])
        self.assertIsNone(first["move"])
        x, y, w, h = second["region"]
        for got, want in zip((x, y, x + w, y + h),
                             (region[0], region[1], region[0] + region[2],
                              region[1] + region[3])):
            self.assertLess(abs(got - want), 40)  # within a pixel or so at the fitted zoom
        self.assertIn({"kind": "state", "id": 0, "name": "Off", "file": BREW.as_posix(),
                       "line": 7}, second["elements"])

        self.chrome.eval("document.querySelector('.mark.sel .chip').click()")
        self.chrome.eval("const n = document.querySelector('.mark.sel textarea');"
                         " n.value = 'off is boxed in'; n.dispatchEvent(new Event('input',"
                         " {bubbles: true}))")
        self.chrome.load(self.html.as_uri())
        again = self.copied()["charts"]["brew.scav"]
        self.assertEqual(brew["marks"][0], again["marks"][0])
        self.assertEqual(["should be straight"], again["marks"][1]["tags"])
        self.assertEqual("off is boxed in", again["marks"][1]["note"])
        self.chrome.screenshot(self.shots / "4-reloaded.png")

    def test_alt_drag_from_a_state_records_where_it_should_go(self) -> None:
        chart = self.data["charts"][0]
        x, y, w, h = chart["states"][0]["box"]  # Off
        grab = (x + (w // 4), y + (h // 4))
        self.chrome.drag(self.at(*grab), self.at(grab[0] + 1000, grab[1]), ALT)
        self.chrome.screenshot(self.shots / "5-alt-drag.png")
        (mark,) = self.copied()["charts"]["brew.scav"]["marks"]
        self.assertEqual([{"kind": "state", "id": 0, "name": "Off", "file": BREW.as_posix(),
                           "line": 7}], mark["elements"])
        self.assertIsNone(mark["region"])
        move = mark["move"]
        self.assertEqual(0, move["state"])
        self.assertEqual([x + (w // 2), y + (h // 2)], move["from"])
        self.assertLess(abs(move["to"][0] - move["from"][0] - 1000), 40)
        self.assertLess(abs(move["to"][1] - move["from"][1]), 40)


if __name__ == "__main__":
    unittest.main()
