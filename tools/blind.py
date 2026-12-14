#!/usr/bin/env python3
"""A blind comparison page: each corpus chart as drawn by several configurations, shuffled
and labelled A, B, C, … with no names, costs or timings. Identical drawings show once.

  tools/blind.py --runs DIR --configs culled,fast,rows,pipeline --out FILE.html
  tools/blind.py --runs DIR --configs today,steady --out FILE.html --labels OLD.key.json
  tools/blind.py --score RESULTS.json --key FILE.key.json

DIR holds `tools/jitter.py` runs; the page reads each configuration's seed-0 SVG at the text
scale. The key, which label is which configuration, goes beside the page as FILE.key.json;
--labels reuses an earlier key's page and labels. A chart's drawings share one scale, so
their sizes compare. Each pair of drawings gets a preference from "much better" through
"same", and any drawing can be marked unacceptable. The page keeps its answers in the
browser and copies them as JSON; `--score` reads that JSON with the key.
"""

import argparse
import base64
import hashlib
import html
import itertools
import json
import os
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CORPUS = REPO_ROOT / "test_data/charts"
SVG_TAG = re.compile(r"<svg\b[^>]*>", re.S)
ATTR = {k: re.compile(rf'\b{k}="(\d+(?:\.\d+)?)(?:px)?"') for k in ("width", "height")}
VIEWBOX = re.compile(r'viewBox="[-\d.]+\s+[-\d.]+\s+([\d.]+)\s+([\d.]+)"')
STRENGTH = {0: "same", 1: "slightly better", 2: "better", 3: "much better"}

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
h2 { font-size: 18px; margin: 0 0 4px; }
.scale { color: var(--muted); font-size: 12px; margin-bottom: 10px; }
.grid { display: flex; gap: 14px; align-items: flex-start; }
.grid.stack { flex-direction: column; }
.panel { flex: 1 1 0; min-width: 0; border: 2px solid var(--line); border-radius: 8px;
  padding: 10px; }
.grid.stack .panel { width: 100%; }
.panel.first { border-color: var(--pick); }
.panel.bad { border-color: var(--bad); border-style: dashed; }
.panel img { display: block; background: #fff; outline: 1px solid #e6e6e1; cursor: zoom-in; }
.label { font-size: 20px; font-weight: 600; margin-right: 10px; }
.ctl { display: flex; gap: 6px; align-items: center; flex-wrap: wrap; margin-bottom: 8px; }
.pref { display: flex; gap: 4px; flex-wrap: wrap; align-items: center; margin-top: 12px; }
.pref .pair { font-weight: 600; margin-right: 6px; }
.pref button.on { background: var(--pick); color: #fff; border-color: var(--pick); }
.pref button.same.on { background: var(--muted); border-color: var(--muted); }
.ctl button.badon { background: var(--bad); color: #fff; border-color: var(--bad); }
textarea { width: 100%; font: inherit; margin-top: 10px; min-height: 2.6em; }
#out { width: 100%; min-height: 8em; font: 12px ui-monospace, monospace; }
#view { position: fixed; inset: 0; z-index: 10; display: none; flex-direction: column;
  background: rgba(24, 24, 22, 0.94); }
#view.open { display: flex; }
#view .top { display: flex; gap: 8px; align-items: center; padding: 8px 14px; color: #eee; }
#view .top .title { font-weight: 650; margin-right: auto; }
#view button { border-color: #55554f; background: #2e2e2b; color: #eee; }
#view .pane { flex: 1; overflow: auto; cursor: grab; }
#view .pane.drag { cursor: grabbing; }
#view .strip { display: flex; gap: 28px; align-items: flex-start; padding: 16px; width: max-content; }
#view .strip.stack { flex-direction: column; }
#view figure { margin: 0; color: #eee; }
#view figcaption { font-size: 18px; font-weight: 600; margin-bottom: 6px; }
#view figure img { display: block; background: #fff; max-width: none; }
"""

SCRIPT = """
const PAGE = document.body.dataset.page, KEY = 'scav-blind-' + PAGE;
let state = JSON.parse(localStorage.getItem(KEY) || '{}');
// Answers from the ranked page: a rank order becomes "better", a close call "slightly better".
for (const e of Object.values(state)) {
  if (e.pref) continue;
  e.pref = {};
  const labs = Object.keys(e.rank || {}).sort();
  for (const [i, a] of labs.entries()) for (const b of labs.slice(i + 1)) {
    const d = e.rank[b] - e.rank[a];
    e.pref[a + '|' + b] = d === 0 ? 0 : Math.sign(d) * (e.close ? 1 : 2);
  }
  delete e.rank; delete e.close;
}
function save() { localStorage.setItem(KEY, JSON.stringify(state)); paint(); }
function entry(c) { return state[c] ||= { pref: {}, bad: [], note: '' }; }
function paint() {
  let done = 0, total = 0;
  for (const s of document.querySelectorAll('section[data-chart]')) {
    const e = entry(s.dataset.chart); total++;
    const pairs = [...s.querySelectorAll('.pref')].map(p => p.dataset.pair);
    if (pairs.every(p => e.pref[p] !== undefined)) done++;
    for (const p of s.querySelectorAll('.pref'))
      for (const b of p.querySelectorAll('button'))
        b.classList.toggle('on', Number(b.dataset.v) === e.pref[p.dataset.pair]);
    const wins = {};
    for (const [pair, v] of Object.entries(e.pref)) {
      const [a, b] = pair.split('|');
      if (v > 0) wins[a] = (wins[a] || 0) + 1; else if (v < 0) wins[b] = (wins[b] || 0) + 1;
    }
    const most = Math.max(0, ...Object.values(wins));
    for (const p of s.querySelectorAll('.panel')) {
      const l = p.dataset.label;
      p.classList.toggle('first', most > 0 && wins[l] === most);
      p.classList.toggle('bad', e.bad.includes(l));
      p.querySelector('button.badbtn').classList.toggle('badon', e.bad.includes(l));
    }
    s.querySelector('textarea').value = e.note;
  }
  document.getElementById('count').textContent = done + ' of ' + total + ' charts answered';
}
// Every drawing in a chart at one scale, all on one screen: side by side, or stacked when
// that shows them larger; never above full size.
function fit(s) {
  const grid = s.querySelector('.grid'), panels = [...s.querySelectorAll('.panel')];
  const dims = panels.map(p => [Number(p.dataset.w), Number(p.dataset.h)]);
  const n = panels.length, W = grid.clientWidth, H = window.innerHeight - 260, pad = 24;
  const at = (pw, ph) => Math.min(1, ...dims.map(([w, h]) => Math.min(pw / w, ph / h)));
  const row = at((W - 14 * (n - 1)) / n - pad, H), col = at(W - pad, H / n - 60);
  const stack = col > row * 1.15, k = stack ? col : row;
  grid.classList.toggle('stack', stack);
  panels.forEach((p, i) => {
    const img = p.querySelector('img');
    img.style.width = dims[i][0] * k + 'px';
    img.style.height = dims[i][1] * k + 'px';
  });
  s.querySelector('.scale').textContent =
    'All drawings here at ' + Math.round(k * 100) + '% of full size. Click one to zoom them together.';
}
function fitAll() { document.querySelectorAll('section[data-chart]').forEach(fit); }
// The chart's drawings full size, one zoom for all: fit, 1:1, +/- or the keys, drag to pan.
const view = document.getElementById('view'), pane = view.querySelector('.pane');
const strip = view.querySelector('.strip');
let figs = [], zoom = 1;
function vapply() {
  for (const f of figs) { f.img.style.width = f.w * zoom + 'px'; f.img.style.height = f.h * zoom + 'px'; }
  view.querySelector('.z').textContent = Math.round(zoom * 100) + '%';
}
function vfit() {
  const n = figs.length, W = pane.clientWidth - 40 - 28 * (n - 1), H = pane.clientHeight - 60;
  const stack = strip.classList.contains('stack');
  zoom = Math.min(...figs.map(f => stack ? Math.min(W / f.w, (H / n) / f.h) : Math.min(W / n / f.w, H / f.h)));
  vapply();
}
function by(f) {
  const cx = pane.scrollLeft + pane.clientWidth / 2, cy = pane.scrollTop + pane.clientHeight / 2;
  const old = zoom;
  zoom = Math.max(0.05, Math.min(8, zoom * f));
  vapply();
  pane.scrollLeft = cx * zoom / old - pane.clientWidth / 2;
  pane.scrollTop = cy * zoom / old - pane.clientHeight / 2;
}
function vopen(s) {
  strip.innerHTML = '';
  strip.classList.toggle('stack', s.querySelector('.grid').classList.contains('stack'));
  figs = [...s.querySelectorAll('.panel')].map(p => {
    const fig = document.createElement('figure'), cap = document.createElement('figcaption');
    const img = document.createElement('img');
    cap.textContent = p.dataset.label;
    img.src = p.querySelector('img').src;
    fig.append(cap, img);
    strip.append(fig);
    return { img, w: Number(p.dataset.w), h: Number(p.dataset.h) };
  });
  view.querySelector('.title').textContent = s.dataset.chart;
  view.classList.add('open');
  vfit();
}
function vclose() { view.classList.remove('open'); strip.innerHTML = ''; }
view.querySelector('.top').addEventListener('click', ev => {
  const z = ev.target.dataset && ev.target.dataset.z;
  if (z === 'fit') vfit();
  else if (z === '1') { zoom = 1; vapply(); }
  else if (z === 'in') by(1.25);
  else if (z === 'out') by(0.8);
  else if (z === 'close') vclose();
});
document.addEventListener('keydown', ev => {
  if (!view.classList.contains('open')) return;
  if (ev.key === 'Escape') vclose();
  else if (ev.key === '+' || ev.key === '=') by(1.25);
  else if (ev.key === '-') by(0.8);
  else if (ev.key === '0') vfit();
  else if (ev.key === '1') { zoom = 1; vapply(); }
});
let drag = null;
pane.addEventListener('mousedown', ev => { drag = [ev.clientX, ev.clientY]; pane.classList.add('drag'); ev.preventDefault(); });
window.addEventListener('mousemove', ev => {
  if (!drag) return;
  pane.scrollLeft -= ev.clientX - drag[0];
  pane.scrollTop -= ev.clientY - drag[1];
  drag = [ev.clientX, ev.clientY];
});
window.addEventListener('mouseup', () => { drag = null; pane.classList.remove('drag'); });
document.addEventListener('click', ev => {
  if (ev.target.closest('#view')) return;
  const b = ev.target.closest('button'), img = ev.target.closest('.panel img');
  if (img) { vopen(img.closest('section')); return; }
  if (!b) return;
  if (b.id === 'copy') {
    const text = JSON.stringify({ page: PAGE, charts: state }, null, 1);
    document.getElementById('out').value = text;
    navigator.clipboard?.writeText(text);
    return;
  }
  if (b.id === 'clear') { if (confirm('Clear every answer on this page?')) { state = {}; save(); } return; }
  const s = b.closest('section'), e = entry(s.dataset.chart);
  const pref = b.closest('.pref');
  if (pref) {
    const v = Number(b.dataset.v), pair = pref.dataset.pair;
    if (e.pref[pair] === v) delete e.pref[pair]; else e.pref[pair] = v;
  } else if (b.classList.contains('badbtn')) {
    const l = b.closest('.panel').dataset.label;
    e.bad = e.bad.includes(l) ? e.bad.filter(x => x !== l) : [...e.bad, l];
  }
  save();
});
document.addEventListener('input', ev => {
  const s = ev.target.closest('section[data-chart]');
  if (s) { entry(s.dataset.chart).note = ev.target.value; localStorage.setItem(KEY, JSON.stringify(state)); }
});
window.addEventListener('resize', fitAll);
fitAll();
paint();
"""


def svg_of(runs: Path, chart: str, config: str) -> bytes:
    path = runs / f"{chart}.text.{config}.0.svg"
    if not path.exists():
        raise SystemExit(f"no drawing at {path}; run tools/jitter.py for {config} first")
    return path.read_bytes()


def extent(svg: bytes) -> tuple[float, float]:
    """The drawing's width and height in px, from the root element's size or viewBox."""
    tag = SVG_TAG.search(svg.decode())
    if tag is None:
        raise SystemExit("an SVG without a root element")
    w, h = (ATTR[k].search(tag.group(0)) for k in ("width", "height"))
    if w and h:
        return float(w.group(1)), float(h.group(1))
    box = VIEWBOX.search(tag.group(0))
    if box is None:
        raise SystemExit("an SVG with neither a size nor a viewBox")
    return float(box.group(1)), float(box.group(2))


def shuffled(salt: str, chart: str, groups: list[list[str]]) -> list[list[str]]:
    """The groups in an order fixed by the salt and chart, unrelated to configuration order."""
    def key(g: list[str]) -> str:
        return hashlib.sha256(f"{salt}/{chart}/{','.join(g)}".encode()).hexdigest()
    return sorted(groups, key=key)


def preference(a: str, b: str) -> str:
    """The seven buttons for one pair: positive values favour `a`."""
    names = [(3, f"{a} much better"), (2, f"{a} better"), (1, f"{a} slightly better"),
             (0, "same"), (-1, f"{b} slightly better"), (-2, f"{b} better"),
             (-3, f"{b} much better")]
    buttons = "".join(f'<button data-v="{v}"{" class=same" if v == 0 else ""}>{t}</button>'
                      for v, t in names)
    return f'<div class="pref" data-pair="{a}|{b}"><span class="pair">{a} vs {b}</span>{buttons}</div>'


def build(runs: Path, configs: list[str], out: Path, labels_from: Path | None) -> None:
    old = json.loads(labels_from.read_text()) if labels_from else None
    if old is not None and old["configs"] != configs:
        raise SystemExit(f"{labels_from} keys configurations {old['configs']}, not {configs}")
    salt = os.urandom(8).hex()
    page_id = old["page"] if old else hashlib.sha256(salt.encode()).hexdigest()[:12]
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
        if old is not None and chart in old["charts"]:
            kept = old["charts"][chart]
            if sorted(map(sorted, kept.values())) != sorted(map(sorted, by_bytes.values())):
                raise SystemExit(f"{chart}: the drawings no longer group as {labels_from} has them")
            labels, groups = list(kept), list(kept.values())
        else:
            groups = shuffled(salt, chart, list(by_bytes.values()))
            labels = [chr(ord("A") + i) for i in range(len(groups))]
        key[chart] = dict(zip(labels, groups))
        panels = []
        for lab, g in zip(labels, groups):
            svg = svg_for[",".join(g)]
            w, h = extent(svg)
            uri = "data:image/svg+xml;base64," + base64.b64encode(svg).decode()
            panels.append(f'<div class="panel" data-label="{lab}" data-w="{w:g}" data-h="{h:g}">'
                          f'<div class="ctl"><span class="label">{lab}</span>'
                          f'<button class="badbtn">unacceptable</button></div>'
                          f'<img src="{uri}" alt="drawing {lab}"></div>')
        prefs = "".join(preference(a, b) for a, b in itertools.combinations(labels, 2))
        sections.append(f'<section data-chart="{html.escape(chart)}">'
                        f'<h2>{html.escape(chart)}</h2><div class="scale"></div>'
                        f'<div class="grid">{"".join(panels)}</div>{prefs}'
                        f'<textarea placeholder="notes on this chart"></textarea></section>')
    intro = ("Every drawing of a chart is shown at the same scale, so a smaller drawing looks "
             "smaller. Click one to zoom them together. For each pair, say which is better and "
             "by how much: slightly, clearly or much; same if neither. Mark a drawing "
             "unacceptable only if you would not ship it, so 'slightly better' with neither "
             "marked means you would happily live with either. Labels are shuffled per chart. "
             "Answers stay in this browser; Copy results puts them on the clipboard as JSON.")
    if same:
        intro += " Drawn identically by every configuration, so not shown: " + ", ".join(same) + "."
    body = (f'<body data-page="{page_id}"><h1>Which drawing is better?</h1>'
            f'<p class="sub">{html.escape(intro)}</p>'
            f'<div class="bar"><button id="copy">Copy results</button>'
            f'<button id="clear">Clear</button><span id="count"></span></div>'
            f'{"".join(sections)}<h2>Results</h2><textarea id="out" readonly></textarea>'
            '<div id="view"><div class="top"><span class="title"></span><span class="z"></span>'
            '<button data-z="fit">fit</button><button data-z="1">1:1</button>'
            '<button data-z="out">&minus;</button><button data-z="in">+</button>'
            '<button data-z="close">close</button></div>'
            '<div class="pane"><div class="strip"></div></div></div>'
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
    # Per ordered configuration pair, how many charts at each strength; plus summed strength.
    tally = {(x, y): {s: 0 for s in range(4)} for x in configs for y in configs if x != y}
    bad = {c: 0 for c in configs}
    for chart, labels in key["charts"].items():
        e = got["charts"].get(chart, {})
        verdicts = []
        for pair, v in sorted(e.get("pref", {}).items()):
            a, b = pair.split("|")
            win, lose = (labels[a], labels[b]) if v >= 0 else (labels[b], labels[a])
            for x in win:
                for y in lose:
                    tally[(x, y)][abs(v)] += 1
            verdicts.append(f"{'='.join(win)} {'=' if v == 0 else '>'} {'='.join(lose)}"
                            + ("" if v == 0 else f" ({STRENGTH[abs(v)]})"))
        unacceptable = [c for lab in e.get("bad", []) for c in labels[lab]]
        for c in unacceptable:
            bad[c] += 1
        tail = (f"  unacceptable: {', '.join(unacceptable)}" if unacceptable else "")
        note = f"  {e['note']}" if e.get("note") else ""
        print(f"{chart:<22} {'; '.join(verdicts) or '-'}{tail}{note}")
    print()
    for x, y in itertools.combinations(configs, 2):
        over, under = tally[(x, y)], tally[(y, x)]
        net = sum(s * (over[s] - under[s]) for s in (1, 2, 3))
        print(f"{x} over {y}: much {over[3]}, better {over[2]}, slightly {over[1]}; "
              f"same {over[0] + under[0]}; {y} over {x}: much {under[3]}, better {under[2]}, "
              f"slightly {under[1]}; net {net:+d}")
    for c in configs:
        print(f"{c:<10} unacceptable {bad[c]}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--runs", type=Path)
    ap.add_argument("--configs", help="comma-separated configuration names DIR holds")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--labels", type=Path, help="an earlier key whose page id and labels to keep")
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
    build(args.runs, args.configs.split(","), args.out, args.labels)
    return 0


if __name__ == "__main__":
    sys.exit(main())
