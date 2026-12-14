#!/usr/bin/env python3
"""Holds corpus drawings to the properties reader reviews asked for, and tightens the bounds.

  tools/ratchet.py check [--checks FILE] [--scav BIN]
  tools/ratchet.py tighten [--checks FILE] [--scav BIN]

Each line of the checks file, test_data/review/checks.txt by default, is one property of
one chart's drawing under the default schedule:

  REVIEW CHART MARK SCALE STATE KIND ELEMENT... [<= BOUND]

REVIEW and MARK name the mark the check came from, as in `review1 brew 1`. CHART is a chart
under test_data/charts, without `.scav`. SCALE is `text`, real text, or `none`, `--no-text`.
STATE is `holds`, which must hold; `pending`, wanted but not yet met; or `miss`, met by a
drawing the search missed. A miss check's drawing is the pins file
pairs/REVIEW/CHART.MARK.SCALE.pins beside the checks file, as `tools/pairs.py record` writes
it. Elements are the qualified names `scav dump --layout` gives, shell-quoted where they
hold spaces; a transition is `SRC -> DST "label"`. Lengths are scav units, 1/16 pt. The
kinds:

  bends T <= N           transition T's route turns at most N times
  length T <= L          T's route is at most L long
  gap S FACE <= G        state S sits at most G from FACE (left, right, top or bottom) of
                         the region it is in
  gap_toward S X <= G    state S sits at most G from the face of its region that state X
                         lies wholly beyond, the farthest beyond when X clears two
  crossings [T...] <= N  at most N crossings among the routes of the transitions named, or
                         of every transition when none is named
  distance A B <= D      the boxes of states A and B are at most D apart
  left_of A B...         each state's box lies wholly left of the next one's
  above A B...           each state's box lies wholly above the next one's
  x_overlap A B...       the states' boxes share some x
  y_overlap A B...       the states' boxes share some y
  same_side C A...       states A... all lie wholly beyond one face of state C
  apart T U              no end of route T lies within 288, the readable node_sep, of an
                         end of route U
  no_sandwich DOT        start dot DOT's arrow does not end between two other route ends on
                         the same face of its target

`check` lays each chart out once at its scale and prints one line per check: `holds`;
`WORSE`, a holds check past its bound; `better`, a holds check whose bound could be lower;
`pending`; or `NOW HOLDS`, a pending or miss check that is now met. A miss check that is
not met replays its pins with --no-search: `miss` when that drawing meets the check and
costs less than the shipped one, Tier 0 then Tier 2, else `WORSE`. It exits 1 on any
WORSE. `tighten` rewrites the file: a bound that improved drops to its current value, and
a pending or miss check now met becomes a holds check at its current value. It never
raises a bound. Lines starting with # are comments.
"""

import argparse
import itertools
import math
import re
import shlex
import sys
from dataclasses import dataclass
from pathlib import Path

import annotate
import pairs

CHECKS = annotate.REPO_ROOT / "test_data/review/checks.txt"
SCALES = {"text": [], "none": ["--no-text"]}
STATES = ("holds", "pending", "miss")
FACES = ("left", "right", "top", "bottom")
BOUNDED = ("bends", "length", "gap", "gap_toward", "crossings", "distance")
ORDERED = ("left_of", "above", "x_overlap", "y_overlap", "same_side")
KINDS = (*BOUNDED, *ORDERED, "no_sandwich", "apart")
APART = 288  # the readable profile's node_sep
UNMET = re.compile(r"^(\s*(?:\S+\s+){4})(?:pending|miss)\b")
BOUND = re.compile(r"(<=\s*)\d+(\s*)$")

type Value = int | bool
type Cost = tuple[int, int]  # (Tier 0, Tier 2)


@dataclass
class Check:
    at: int  # line index in the file
    text: str
    review: str
    chart: str
    mark: str
    scale: str
    state: str
    kind: str
    names: list[str]
    bound: int | None  # None for a kind that is met or not


@dataclass
class Reference:
    """A miss check's pinned drawing: its value, its cost, and the shipped drawing's cost."""
    value: Value
    cost: Cost
    shipped: Cost


def parse_line(at: int, line: str) -> Check:
    words = shlex.split(line)
    if len(words) < 7:
        raise ValueError("too few fields")
    if line.split()[:6] != words[:6]:
        raise ValueError("the first six fields are plain words")
    review, chart, mark, scale, state, kind, *names = words
    if scale not in SCALES:
        raise ValueError(f"scale {scale!r} is not one of {', '.join(SCALES)}")
    if state not in STATES:
        raise ValueError(f"state {state!r} is not one of {', '.join(STATES)}")
    if kind not in KINDS:
        raise ValueError(f"kind {kind!r} is not one of {', '.join(KINDS)}")
    bound = None
    if kind in BOUNDED:
        if len(names) < 2 or names[-2] != "<=" or not names[-1].isdigit():
            raise ValueError(f"{kind} ends in <= BOUND")
        names, bound = names[:-2], int(names[-1])
    elif "<=" in names:
        raise ValueError(f"{kind} takes no bound")
    arity = {"bends": len(names) == 1, "length": len(names) == 1,
             "gap": len(names) == 2 and names[-1] in FACES, "gap_toward": len(names) == 2,
             "crossings": len(names) != 1,
             "distance": len(names) == 2, "no_sandwich": len(names) == 1,
             "apart": len(names) == 2}
    if not arity.get(kind, len(names) >= 2):
        raise ValueError(f"wrong elements for {kind}")
    return Check(at, line, review, chart, mark, scale, state, kind, names, bound)


def parse(text: str) -> list[Check]:
    """Every check in a checks file's text; comments and blank lines are skipped."""
    checks = []
    for at, line in enumerate(text.splitlines()):
        if line.strip() and not line.lstrip().startswith("#"):
            try:
                checks.append(parse_line(at, line))
            except ValueError as e:
                raise ValueError(f"line {at + 1}: {e}: {line}") from None
    return checks


def index(items: list[dict | None], name: str) -> int:
    found = [i for i, item in enumerate(items) if item and item["name"] == name]
    if len(found) != 1:
        raise ValueError(f"{len(found)} elements are named {name!r}")
    return found[0]


def crossings(a: list[list[int]], b: list[list[int]]) -> int:
    """Points where a leg of one route crosses a leg of the other, both strictly inside."""
    def side(p: list[int], q: list[int], r: list[int]) -> int:
        return ((q[0] - p[0]) * (r[1] - p[1])) - ((q[1] - p[1]) * (r[0] - p[0]))

    return sum(side(r, s, p) * side(r, s, q) < 0 and side(p, q, r) * side(p, q, s) < 0
               for p, q in zip(a, a[1:]) for r, s in zip(b, b[1:]))


def gap(box: list[int], frame: list[int], face: str) -> int:
    """How far a box sits from one face of a frame that holds it."""
    x, y, w, h = box
    fx, fy, fw, fh = frame
    return {"left": x - fx, "right": fx + fw - x - w, "top": y - fy,
            "bottom": fy + fh - y - h}[face]


def beyond(frame: list[int], box: list[int]) -> dict[str, int]:
    """How far a box clears each face of a frame, outward; negative where it does not."""
    x, y, w, h = box
    fx, fy, fw, fh = frame
    return {"left": fx - x - w, "right": x - fx - fw, "top": fy - y - h, "bottom": y - fy - fh}


def facing(frame: list[int], box: list[int]) -> str:
    """The face of a frame a box lies farthest beyond."""
    clear = beyond(frame, box)
    face = max(clear, key=clear.get)
    if clear[face] < 0:
        raise ValueError("the other state lies beyond no face of the region")
    return face


def distance(a: list[int], b: list[int]) -> int:
    """The shortest distance between two boxes; 0 when they touch or overlap."""
    dx = max(0, b[0] - a[0] - a[2], a[0] - b[0] - b[2])
    dy = max(0, b[1] - a[1] - a[3], a[1] - b[1] - b[3])
    return round(math.hypot(dx, dy))


def on_face(box: list[int], face: str, p: list[int]) -> bool:
    x, y, w, h = box
    if face in ("left", "right"):
        return p[0] == (x if face == "left" else x + w) and y <= p[1] <= y + h
    return p[1] == (y if face == "top" else y + h) and x <= p[0] <= x + w


def sandwiched(data: dict, name: str) -> bool:
    """Whether a start dot's arrow ends between two other route ends on its target's face."""
    states, trans = data["states"], data["trans"]
    dot = index(states, name)
    arrows = [t for t in trans if t and t["src"] == dot]
    if states[dot]["kind"] != "initial" or len(arrows) != 1 or not arrows[0]["route"]:
        raise ValueError(f"{name} is not a start dot with one drawn arrow")
    box, seat = states[arrows[0]["dst"]]["box"], arrows[0]["route"][-1]
    face = annotate.face(box, seat)
    axis = 1 if face in ("left", "right") else 0
    ends = [p for t in trans if t and t is not arrows[0] and t["route"]
            for p in (t["route"][0], t["route"][-1]) if on_face(box, face, p)]
    return (any(p[axis] < seat[axis] for p in ends) and
            any(p[axis] > seat[axis] for p in ends))


def measure(check: Check, data: dict) -> Value:
    """A check's quantity in one drawing: a number for bounded kinds, else whether it is met."""
    states, trans = data["states"], data["trans"]
    names = check.names

    def box(name: str) -> list[int]:
        return states[index(states, name)]["box"]

    def route(name: str) -> list[list[int]]:
        return trans[index(trans, name)]["route"]

    match check.kind:
        case "bends":
            return annotate.bends(route(names[0]))
        case "length":
            return annotate.length(route(names[0]))
        case "gap":
            state = states[index(states, names[0])]
            return gap(state["box"], data["subs"][state["parent"]]["box"], names[1])
        case "gap_toward":
            state = states[index(states, names[0])]
            frame = data["subs"][state["parent"]]["box"]
            return gap(state["box"], frame, facing(frame, box(names[1])))
        case "crossings":
            routes = [route(n) for n in names] if names else [t["route"] for t in trans if t]
            return sum(crossings(a, b) for a, b in itertools.combinations(routes, 2))
        case "distance":
            return distance(box(names[0]), box(names[1]))
        case "no_sandwich":
            return not sandwiched(data, names[0])
        case "apart":
            ends = [[r[0], r[-1]] for r in (route(names[0]), route(names[1]))]
            return all(math.dist(p, q) >= APART for p in ends[0] for q in ends[1])
    boxes = [box(n) for n in names]
    pairs = list(zip(boxes, boxes[1:]))
    match check.kind:
        case "left_of":
            return all(a[0] + a[2] <= b[0] for a, b in pairs)
        case "above":
            return all(a[1] + a[3] <= b[1] for a, b in pairs)
        case "x_overlap":
            return max(b[0] for b in boxes) < min(b[0] + b[2] for b in boxes)
        case "same_side":
            return any(all(beyond(boxes[0], b)[f] >= 0 for b in boxes[1:]) for f in FACES)
    return max(b[1] for b in boxes) < min(b[1] + b[3] for b in boxes)


def pins_name(check: Check) -> str:
    """The name of a miss check's pins file, relative to the pairs directory."""
    return f"{check.review}/{check.chart}.{check.mark}.{check.scale}"


def met(check: Check, value: Value) -> bool:
    return bool(value) if check.bound is None else value <= check.bound


def status(check: Check, value: Value, pinned: Reference | None = None) -> str:
    if met(check, value):
        if check.state != "holds":
            return "NOW HOLDS"
        return "better" if check.bound is not None and value < check.bound else "holds"
    if check.state == "pending":
        return "pending"
    if (check.state == "miss" and pinned and met(check, pinned.value) and
            pinned.cost < pinned.shipped):
        return "miss"
    return "WORSE"


def tightened(check: Check, value: Value) -> str:
    """A check's line with its bound lowered to `value` and a met pending or miss check
    promoted."""
    line, got = check.text, status(check, value)
    if got == "NOW HOLDS":
        line = UNMET.sub(r"\1holds", line, count=1)
    if got in ("better", "NOW HOLDS") and check.bound is not None:
        line = BOUND.sub(lambda m: f"{m[1]}{value}{m[2]}", line)
    return line


def evaluate(checks: list[Check], scav: Path, pins: Path = pairs.PINS
             ) -> tuple[list[Value], list[Reference | None]]:
    """Each check's value in the shipped drawing, and the pinned drawing of each miss check
    that value does not meet, from pins files under `pins`. Each drawing is laid out once."""
    drawings: dict[tuple[str, ...], dict] = {}

    def draw(chart: str, flags: list[str]) -> dict:
        if (key := (chart, *flags)) not in drawings:
            path = annotate.CORPUS / f"{chart}.scav"
            if not path.is_file():
                raise ValueError(f"no chart {annotate.shown(path)}")
            drawings[key] = annotate.chart_data(scav, path, flags)
        return drawings[key]

    values, pinned = [], []
    for c in checks:
        try:
            shipped = draw(c.chart, SCALES[c.scale])
            values.append(measure(c, shipped))
            reference = None
            if c.state == "miss" and not met(c, values[-1]):
                flags, _ = pairs.read_pins(pins_name(c), pins)
                drawing = draw(c.chart, pairs.replay(c.scale, flags))
                reference = Reference(measure(c, drawing), drawing["cost"], shipped["cost"])
            pinned.append(reference)
        except (ValueError, OSError) as e:
            raise ValueError(f"line {c.at + 1}: {e}: {c.text}") from None
    return values, pinned


def shown(value: Value) -> str:
    return ("yes" if value else "no") if isinstance(value, bool) else str(value)


def cost_text(cost: Cost) -> str:
    return f"t0 {cost[0]} t2 {cost[1]}"


def report(checks: list[Check], values: list[Value], pinned: list[Reference | None]) -> int:
    """Prints each check's status and a count of each; returns the number WORSE."""
    got = [status(c, v, p) for c, v, p in zip(checks, values, pinned)]
    for c, v, p, s in zip(checks, values, pinned, got):
        seen = f"now {shown(v)}"
        if p:
            seen += (f"; pinned {shown(p.value)} at {cost_text(p.cost)},"
                     f" shipped at {cost_text(p.shipped)}")
        print(f"{s:<9}  {c.text.strip()}  ({seen})")
    counts = ", ".join(f"{got.count(s)} {s}" for s in
                       ("holds", "better", "pending", "miss", "NOW HOLDS", "WORSE") if s in got)
    print(f"{len(checks)} checks: {counts}")
    return got.count("WORSE")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("verb", choices=("check", "tighten"))
    ap.add_argument("--checks", type=Path, default=CHECKS)
    ap.add_argument("--scav", type=Path, help="defaults to the newest under out/")
    args = ap.parse_args()
    scav = (args.scav or annotate.find_scav()).resolve()
    text = args.checks.read_text(encoding="utf-8")
    try:
        checks = parse(text)
        values, pinned = evaluate(checks, scav, args.checks.parent / "pairs")
    except (ValueError, RuntimeError) as e:
        print(f"{annotate.shown(args.checks)}: {e}", file=sys.stderr)
        return 1
    worse = report(checks, values, pinned)
    if args.verb == "tighten":
        lines = text.splitlines(keepends=True)
        for c, v in zip(checks, values):
            if (line := tightened(c, v)) != c.text:
                print(f"tightened: {line}")
                lines[c.at] = line + lines[c.at][len(c.text):]
        if (new := "".join(lines)) != text:
            args.checks.write_text(new, encoding="utf-8", newline="")
    return 1 if worse else 0


if __name__ == "__main__":
    sys.exit(main())
