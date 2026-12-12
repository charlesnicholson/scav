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

sys.path.insert(0, str(Path(__file__).resolve().parent))

import scavtest  # noqa: E402

BREW = Path("test_data/charts/brew.scav")
VAC = Path("test_data/charts/vac.scav")
PRINTER = Path("test_data/charts/printer.scav")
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

    def test_a_drawing_the_search_would_improve_from_its_pins_still_replays(self) -> None:
        # Under the fast search, printer's pins searched again find a cheaper drawing.
        _, data = self.page("printer.html", PRINTER)
        geom = self.dump(PRINTER)["geometry"]
        self.assertEqual(f"{geom['coordinate_hash']:08x}", data["charts"][0]["coordinate"])

    def test_layout_flags_pass_through(self) -> None:
        _, data = self.page("brew-notext.html", BREW, "--", "--no-text")
        geom = self.dump("--no-text", BREW)["geometry"]
        self.assertEqual(["--no-text"], data["flags"])
        self.assertEqual(geom["rests_on"], data["charts"][0]["pins"])
        self.assertEqual(f"{geom['coordinate_hash']:08x}", data["charts"][0]["coordinate"])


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


if __name__ == "__main__":
    unittest.main()
