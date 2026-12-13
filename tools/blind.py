#!/usr/bin/env python3
"""A blind comparison page: each corpus chart as drawn by several configurations, shuffled
and labelled A, B, C, … with no names, costs or timings. Identical drawings show once.

  tools/blind.py --runs DIR --configs culled,fast,rows,pipeline --out FILE.html
  tools/blind.py --score RESULTS.json --key FILE.key.json

DIR holds `tools/jitter.py` runs; the page reads each configuration's seed-0 SVG at the text
scale. The key, which label is which configuration, goes beside the page as FILE.key.json.
The page keeps a ranking per chart in the browser and copies it as JSON; `--score` reads
that JSON with the key and reports each configuration's ranks.
"""

import argparse
import base64
import hashlib
import html
import json
import os
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CORPUS = REPO_ROOT / "test_data/charts"
WIDTH = re.compile(r'<svg[^>]* width="(\d+)"')
WIDE = 1000  # an SVG wider than this, in px, gets a full-width panel

STYLE = """
:root { --surface-0: #f4f4f2; --surface-1: #fcfcfb; --line: #dededa;
  --text: #0b0b0b; --muted: #52514e; --pick: #2a78d6; --bad: #b42318; }
* { box-sizing: border-box; }
body { margin: 0; padding: 28px 32px 64px; background: var(--surface-0); color: var(--text);
  font: 14px/1.5 ui-sans-serif, system-ui, -apple-system, "Segoe UI", sans-serif; }
h1 { font-size: 24px; margin: 0 0 6px; }
.sub { color: var(--muted); max-width: 100ch; margin: 0 0 16px; }
.bar { position: sticky; top: 0; z-index: 2; background: var(--surface-0); padding: 8px 0;
  display: flex; gap: 12px; align-items: center; border-bottom: 1px solid var(--line); }
button { font: inherit; padding: 4px 10px; border: 1px solid var(--line); border-radius: 6px;
  background: var(--surface-1); cursor: pointer; }
section { background: var(--surface-1); border: 1px solid var(--line); border-radius: 10px;
  padding: 16px 18px; margin: 20px 0; }
h2 { font-size: 18px; margin: 0 0 10px; }
.grid { display: grid; gap: 14px; grid-template-columns: repeat(auto-fit, minmax(420px, 1fr)); }
.panel { border: 2px solid var(--line); border-radius: 8px; padding: 10px; }
.panel.first { border-color: var(--pick); }
.panel.bad { border-color: var(--bad); border-style: dashed; }
.panel.wide { grid-column: 1 / -1; }
.panel img { display: block; width: 100%; height: auto; cursor: zoom-in; background: #fff; }
.panel.wide img { cursor: zoom-out; }
.label { font-size: 20px; font-weight: 600; margin-right: 10px; }
.ctl { display: flex; gap: 6px; align-items: center; flex-wrap: wrap; margin-bottom: 8px; }
.ctl button.on { background: var(--pick); color: #fff; border-color: var(--pick); }
.ctl button.badon { background: var(--bad); color: #fff; border-color: var(--bad); }
textarea { width: 100%; font: inherit; margin-top: 10px; min-height: 2.6em; }
#out { width: 100%; min-height: 8em; font: 12px ui-monospace, monospace; }
"""

SCRIPT = """
const PAGE = document.body.dataset.page, KEY = 'scav-blind-' + PAGE;
let state = JSON.parse(localStorage.getItem(KEY) || '{}');
function save() { localStorage.setItem(KEY, JSON.stringify(state)); paint(); }
function entry(c) { return state[c] ||= { rank: {}, bad: [], close: false, note: '' }; }
function paint() {
  let done = 0, total = 0;
  for (const s of document.querySelectorAll('section[data-chart]')) {
    const e = entry(s.dataset.chart); total++;
    const labels = [...s.querySelectorAll('.panel')].map(p => p.dataset.label);
    if (labels.every(l => e.rank[l])) done++;
    for (const p of s.querySelectorAll('.panel')) {
      const l = p.dataset.label, r = e.rank[l];
      p.classList.toggle('first', r === 1);
      p.classList.toggle('bad', e.bad.includes(l));
      for (const b of p.querySelectorAll('button[data-rank]'))
        b.classList.toggle('on', Number(b.dataset.rank) === r);
      p.querySelector('button.badbtn').classList.toggle('badon', e.bad.includes(l));
    }
    s.querySelector('button.closebtn').classList.toggle('on', !!e.close);
    s.querySelector('textarea').value = e.note;
  }
  document.getElementById('count').textContent = done + ' of ' + total + ' charts ranked';
}
document.addEventListener('click', ev => {
  const b = ev.target.closest('button'), img = ev.target.closest('img');
  if (img) { img.closest('.panel').classList.toggle('wide'); return; }
  if (!b) return;
  if (b.id === 'copy') {
    const text = JSON.stringify({ page: PAGE, charts: state }, null, 1);
    document.getElementById('out').value = text;
    navigator.clipboard?.writeText(text);
    return;
  }
  if (b.id === 'clear') { if (confirm('Clear every ranking on this page?')) { state = {}; save(); } return; }
  const s = b.closest('section'), e = entry(s.dataset.chart);
  if (b.classList.contains('closebtn')) { e.close = !e.close; save(); return; }
  const l = b.closest('.panel').dataset.label;
  if (b.dataset.rank) {
    const r = Number(b.dataset.rank);
    if (e.rank[l] === r) delete e.rank[l]; else e.rank[l] = r;
  } else if (b.classList.contains('badbtn')) {
    e.bad = e.bad.includes(l) ? e.bad.filter(x => x !== l) : [...e.bad, l];
  }
  save();
});
document.addEventListener('input', ev => {
  const s = ev.target.closest('section[data-chart]');
  if (s) { entry(s.dataset.chart).note = ev.target.value; localStorage.setItem(KEY, JSON.stringify(state)); }
});
paint();
"""


def svg_of(runs: Path, chart: str, config: str) -> bytes:
    path = runs / f"{chart}.text.{config}.0.svg"
    if not path.exists():
        raise SystemExit(f"no drawing at {path}; run tools/jitter.py for {config} first")
    return path.read_bytes()


def shuffled(salt: str, chart: str, groups: list[list[str]]) -> list[list[str]]:
    """The groups in an order fixed by the salt and chart, unrelated to configuration order."""
    def key(g: list[str]) -> str:
        return hashlib.sha256(f"{salt}/{chart}/{','.join(g)}".encode()).hexdigest()
    return sorted(groups, key=key)


def build(runs: Path, configs: list[str], out: Path) -> None:
    salt = os.urandom(8).hex()
    page_id = hashlib.sha256(salt.encode()).hexdigest()[:12]
    charts = sorted(p.name for p in CORPUS.glob("*.scav"))
    key, same, sections = {}, [], []
    for chart in charts:
        by_bytes: dict[bytes, list[str]] = {}
        for c in configs:
            by_bytes.setdefault(svg_of(runs, chart, c), []).append(c)
        if len(by_bytes) == 1:
            same.append(chart)
            continue
        svg_for = {",".join(g): s for s, g in by_bytes.items()}
        groups = shuffled(salt, chart, list(by_bytes.values()))
        labels = [chr(ord("A") + i) for i in range(len(groups))]
        key[chart] = {lab: g for lab, g in zip(labels, groups)}
        widths = [int(m.group(1)) for m in (WIDTH.search(s.decode()) for s in by_bytes) if m]
        wide = " wide" if max(widths, default=0) > WIDE else ""  # large charts stack, full width
        panels = []
        for lab, g in zip(labels, groups):
            uri = "data:image/svg+xml;base64," + base64.b64encode(svg_for[",".join(g)]).decode()
            ranks = "".join(f'<button data-rank="{r}">{r}</button>'
                            for r in range(1, len(groups) + 1))
            panels.append(f'<div class="panel{wide}" data-label="{lab}"><div class="ctl">'
                          f'<span class="label">{lab}</span>rank {ranks}'
                          f'<button class="badbtn">unacceptable</button></div>'
                          f'<img src="{uri}" alt="drawing {lab}"></div>')
        sections.append(f'<section data-chart="{html.escape(chart)}">'
                        f'<h2>{html.escape(chart)}</h2><div class="grid">{"".join(panels)}</div>'
                        f'<div class="ctl"><button class="closebtn">close call</button></div>'
                        f'<textarea placeholder="notes on this chart"></textarea></section>')
    intro = ("Rank each chart's drawings, 1 best; ties are allowed. Mark a drawing "
             "unacceptable if you would not ship it, and a chart a close call when its ranks "
             "are a near tie. Click a drawing to widen it. Labels are shuffled per chart. "
             "Rankings stay in this browser; Copy results puts them on the clipboard as JSON.")
    if same:
        intro += " Drawn identically by every configuration, so not shown: " + ", ".join(same) + "."
    body = (f'<body data-page="{page_id}"><h1>Which drawing is better?</h1>'
            f'<p class="sub">{html.escape(intro)}</p>'
            f'<div class="bar"><button id="copy">Copy results</button>'
            f'<button id="clear">Clear</button><span id="count"></span></div>'
            f'{"".join(sections)}<h2>Results</h2><textarea id="out" readonly></textarea>'
            f'<script>{SCRIPT}</script></body>')
    out.write_text(f'<!doctype html><html lang="en"><meta charset="utf-8">'
                   f'<title>scav blind comparison</title><style>{STYLE}</style>{body}</html>')
    key_path = out.with_suffix(".key.json")
    key_path.write_text(json.dumps({"page": page_id, "configs": configs, "charts": key},
                                   indent=1))
    print(f"{out}: {len(sections)} charts, {len(same)} identical; key in {key_path}")


def score(results: Path, key_path: Path) -> None:
    got = json.loads(results.read_text())
    key = json.loads(key_path.read_text())
    if got.get("page") != key["page"]:
        raise SystemExit("these results are from a different page than this key")
    configs = key["configs"]
    ranks = {c: [] for c in configs}
    firsts = {c: 0 for c in configs}
    bad = {c: 0 for c in configs}
    print(f"{'chart':<22}" + "".join(f"{c:>10}" for c in configs) + "  note")
    for chart, labels in key["charts"].items():
        e = got["charts"].get(chart, {"rank": {}, "bad": [], "note": ""})
        row = {}
        for lab, group in labels.items():
            r = e["rank"].get(lab) or (len(labels) if lab in e["bad"] else None)  # unacceptable, unranked: last
            for c in group:
                row[c] = f"{r if r else '-'}{'x' if lab in e['bad'] else ''}"
                if r:
                    ranks[c].append(r)
                    firsts[c] += r == 1
                bad[c] += lab in e["bad"]
        close = "(close) " if e.get("close") else ""
        print(f"{chart:<22}" + "".join(f"{row[c]:>10}" for c in configs) +
              f"  {close}{e.get('note', '')}")
    print()
    for c in configs:
        mean = sum(ranks[c]) / len(ranks[c]) if ranks[c] else float("nan")
        print(f"{c:<10} mean rank {mean:.2f} over {len(ranks[c])} charts, ranked first "
              f"{firsts[c]}, unacceptable {bad[c]}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--runs", type=Path)
    ap.add_argument("--configs", help="comma-separated configuration names DIR holds")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--score", type=Path, help="results JSON the page copied")
    ap.add_argument("--key", type=Path)
    args = ap.parse_args()
    if args.score:
        if not args.key:
            raise SystemExit("--score needs --key")
        score(args.score, args.key)
        return 0
    if not (args.runs and args.configs and args.out):
        raise SystemExit("give --runs, --configs and --out, or --score and --key")
    build(args.runs, args.configs.split(","), args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
