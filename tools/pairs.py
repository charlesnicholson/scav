#!/usr/bin/env python3
"""Holds Tier 2 to reader verdicts on whole drawings: the drawing a reader preferred must cost
less than the one it beat, both replayed from their pins with --no-search.

  tools/pairs.py check [--pairs FILE] [--scav BIN]
  tools/pairs.py tighten [--pairs FILE] [--scav BIN]
  tools/pairs.py record CHART NAME [--scav BIN] [--as SVG] [LAYOUT...]

Each line of the pairs file, test_data/review/pairs.txt by default, is one verdict:

  REVIEW CHART SCALE STATE A beats B

REVIEW names the review, CHART a chart under test_data/charts without `.scav`, and SCALE is
`text` or `none`. STATE is `holds`, which must stay ordered; `pending`, a verdict Tier 2
does not yet agree with; or `close`, a near tie that is reported and never enforced. A and B name pins files under test_data/review/pairs/: the first line
is the drawing's `rests on` flags, the second the SHA-256 of its SVG as the reader saw it.

`check` lays each drawing out and prints one line per verdict: `holds`; `WORSE`, a holds
verdict A no longer costs less than; `pending`; `NOW HOLDS`; `close` or `close miss`. Costs compare Tier 0, then
Tier 2. A drawing whose pins no longer draw what the reader saw is `redrawn`: the verdict is
not about it, so it is reported and not enforced. It exits 1 on any WORSE. `tighten` makes
each pending verdict that now holds a holds verdict. `record` writes a pins file from the
default search's drawing, or from LAYOUT flags; --as checks the SVG against the one shown.
"""

import argparse
import hashlib
import re
import shlex
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

import annotate

PAIRS = annotate.REPO_ROOT / "test_data/review/pairs.txt"
PINS = annotate.REPO_ROOT / "test_data/review/pairs"
CHARTS = annotate.REPO_ROOT / "test_data/charts"
SCALES = {"text": [], "none": ["--no-text"]}
STATES = ("holds", "pending", "close")
COST = re.compile(r"^\s*cost t0 (\d+) t2 (\d+)$", re.M)
PENDING = re.compile(r"^(\s*(?:\S+\s+){3})pending\b")


@dataclass
class Pair:
    at: int
    line: str
    review: str
    chart: str
    scale: str
    state: str
    better: str
    worse: str


@dataclass
class Drawing:
    cost: tuple[int, int]
    redrawn: bool


def parse_line(at: int, line: str) -> Pair:
    words = line.split()
    if len(words) != 7 or words[5] != "beats":
        raise ValueError("expected REVIEW CHART SCALE STATE A beats B")
    review, chart, scale, state, better, _, worse = words
    if scale not in SCALES:
        raise ValueError(f"scale {scale!r} is not one of {', '.join(SCALES)}")
    if state not in STATES:
        raise ValueError(f"state {state!r} is not one of {', '.join(STATES)}")
    return Pair(at, line, review, chart, scale, state, better, worse)


def parse(text: str) -> list[Pair]:
    """Every verdict in a pairs file's text; comments and blank lines are skipped."""
    pairs = []
    for at, line in enumerate(text.splitlines()):
        if line.strip() and not line.lstrip().startswith("#"):
            try:
                pairs.append(parse_line(at, line))
            except ValueError as e:
                raise ValueError(f"line {at + 1}: {e}: {line}") from None
    return pairs


def read_pins(name: str, root: Path = PINS) -> tuple[list[str], str]:
    flags, digest = (root / f"{name}.pins").read_text().splitlines()[:2]
    return shlex.split(flags), digest


def replay(scale: str, flags: list[str]) -> list[str]:
    """scav's flags that redraw a pinned drawing at a scale."""
    return [*SCALES[scale], *flags, "--no-search"]


def draw(scav: Path, chart: str, scale: str, flags: list[str]) -> tuple[tuple[int, int], str]:
    """A pinned drawing's (Tier 0, Tier 2) and its SVG's SHA-256."""
    path = CHARTS / f"{chart}.scav"
    args = replay(scale, flags)
    found = COST.search(annotate.scav_out(scav, "dump", "--layout", *args, str(path)))
    if not found:
        raise ValueError(f"no cost line for {chart}")
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "drawing.svg"
        annotate.scav_out(scav, "render", "-o", str(out), *args, str(path))
        digest = hashlib.sha256(out.read_bytes()).hexdigest()
    return (int(found[1]), int(found[2])), digest


def drawing(scav: Path, pair: Pair, name: str) -> Drawing:
    flags, digest = read_pins(name)
    cost, seen = draw(scav, pair.chart, pair.scale, flags)
    return Drawing(cost, seen != digest)


def status(pair: Pair, better: Drawing, worse: Drawing) -> str:
    if better.redrawn or worse.redrawn:
        return "redrawn"
    met = better.cost < worse.cost
    if pair.state == "close":
        return "close" if met else "close miss"
    if pair.state == "pending":
        return "NOW HOLDS" if met else "pending"
    return "holds" if met else "WORSE"


def evaluate(pairs: list[Pair], scav: Path) -> list[tuple[str, Drawing, Drawing]]:
    out = []
    for pair in pairs:
        better, worse = drawing(scav, pair, pair.better), drawing(scav, pair, pair.worse)
        out.append((status(pair, better, worse), better, worse))
    return out


def report(pairs: list[Pair], results: list[tuple[str, Drawing, Drawing]]) -> int:
    counts: dict[str, int] = {}
    for pair, (state, better, worse) in zip(pairs, results):
        counts[state] = counts.get(state, 0) + 1
        print(f"{state:10} {pair.line}  (t2 {better.cost[1]} vs {worse.cost[1]})")
    summary = ", ".join(f"{n} {s}" for s, n in counts.items())
    print(f"{len(pairs)} verdicts: {summary}")
    return 1 if counts.get("WORSE") else 0


def record(scav: Path, chart: str, name: str, scale: str, shown: Path | None,
           flags: list[str]) -> int:
    path = CHARTS / f"{chart}.scav"
    if not flags:
        text = annotate.scav_out(scav, "dump", "--layout", *SCALES[scale], str(path))
        flags = re.search(r"^  rests on (.*)$", text, re.M)[1].split()
    _, digest = draw(scav, chart, scale, flags)
    if shown and hashlib.sha256(shown.read_bytes()).hexdigest() != digest:
        print(f"{name}: the pinned drawing is not the one in {shown}", file=sys.stderr)
        return 1
    out = PINS / f"{name}.pins"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"{shlex.join(flags)}\n{digest}\n")
    print(f"wrote {out}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("verb", choices=("check", "tighten", "record"))
    ap.add_argument("rest", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    sub = argparse.ArgumentParser(prog=f"pairs.py {args.verb}")
    sub.add_argument("--pairs", type=Path, default=PAIRS)
    sub.add_argument("--scav", type=Path)
    if args.verb == "record":
        sub.add_argument("--scale", choices=SCALES, default="text")
        sub.add_argument("--as", dest="shown", type=Path)
        sub.add_argument("chart")
        sub.add_argument("name")
    opts, flags = sub.parse_known_args(args.rest)
    scav = opts.scav or annotate.find_scav()
    if args.verb == "record":
        return record(scav, opts.chart, opts.name, opts.scale, opts.shown, flags)
    text = opts.pairs.read_text()
    pairs = parse(text)
    results = evaluate(pairs, scav)
    if args.verb == "check":
        return report(pairs, results)
    lines = text.splitlines(keepends=True)
    for pair, (state, _, _) in zip(pairs, results):
        if state == "NOW HOLDS":
            lines[pair.at] = PENDING.sub(r"\1holds", lines[pair.at])
    opts.pairs.write_text("".join(lines))
    return report(parse("".join(lines)), results)


if __name__ == "__main__":
    sys.exit(main())
