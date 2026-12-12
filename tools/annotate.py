#!/usr/bin/env python3
"""Marks layout defects on scav drawings, and reports each mark for an engineer.

  tools/annotate.py page [CHART...] [-o FILE] [--scav BIN] [-- LAYOUT FLAGS]
  tools/annotate.py report NOTES.json [--scav BIN]

`page` draws each chart, the corpus by default, and writes one self-contained HTML page
with each drawing, its element names, source lines, geometry, pins and coordinate hash
inlined; the default output is .context/annotate/<commit>.html. LAYOUT FLAGS go to scav
as given. On the page a click starts a mark on an element, shift-click adds or removes
one, and a drag marks a region with the elements in it. Marks take category chips and a
note; each chart takes a note and a "reviewed, fine" box. Marks stay in the browser, and
Copy gives them as JSON for `report`.

`report` replays each marked chart from its pins with the current binary, says whether
the drawing is unchanged by coordinate hash, prints the replay command, and describes
each mark's elements: names, kinds, source lines, boxes, routes and labels. Coordinates
are scav units, 1/16 pt, as in `scav dump --layout`.
"""

import argparse
import hashlib
import html
import json
import math
import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CORPUS = REPO_ROOT / "test_data/charts"
MODEL_LINE = re.compile(r"^ *(submachine|state|trans) .*\(([^()]*):(\d+)\)$")
GEOMETRY_STATE = re.compile(r"^  state (\S+) ")

STYLE = """
:root { --surface-0: #f4f4f2; --surface-1: #fcfcfb; --line: #dededa; --text: #0b0b0b;
  --muted: #52514e; --pick: #2a78d6; --sel: #d62a2a; --marked: #e08a00; }
* { box-sizing: border-box; }
body { margin: 0; height: 100vh; display: grid; background: var(--surface-0); color: var(--text);
  grid-template: "bar bar bar" auto "list view panel" 1fr / 190px 1fr 380px;
  font: 13px/1.45 ui-sans-serif, system-ui, -apple-system, "Segoe UI", sans-serif; }
#bar { grid-area: bar; display: flex; gap: 10px; align-items: center; padding: 8px 12px;
  border-bottom: 1px solid var(--line); }
#bar h1 { font-size: 15px; margin: 0 8px 0 0; }
#bar .meta { color: var(--muted); }
#status { margin-left: auto; color: var(--muted); font: 12px ui-monospace, monospace;
  white-space: nowrap; overflow: hidden; text-overflow: ellipsis; max-width: 50%; }
#list { grid-area: list; overflow: auto; min-height: 0; padding: 6px;
  border-right: 1px solid var(--line); }
#list button { display: flex; width: 100%; text-align: left; margin: 0 0 2px; border: 0;
  background: none; padding: 4px 8px; border-radius: 6px; }
#list button.on { background: var(--pick); color: #fff; }
#list .badge { margin-left: auto; color: var(--muted); }
#list button.on .badge { color: #fff; }
#view { grid-area: view; overflow: auto; min-height: 0; background: #fff; cursor: crosshair;
  user-select: none; -webkit-user-select: none; touch-action: none; }
#view.pan { cursor: grab; }
#view svg { display: block; }
#panel { grid-area: panel; overflow: auto; min-height: 0; padding: 10px 14px;
  border-left: 1px solid var(--line); }
#panel h2 { font-size: 16px; margin: 0 0 4px; }
#panel .meta { color: var(--muted); font: 11px ui-monospace, monospace; word-break: break-all; }
button { font: inherit; padding: 3px 9px; border: 1px solid var(--line); border-radius: 6px;
  background: var(--surface-1); cursor: pointer; color: inherit; }
textarea { width: 100%; font: inherit; min-height: 2.6em; margin: 4px 0; }
.mark { border: 1px solid var(--line); border-radius: 8px; padding: 8px; margin: 8px 0;
  background: var(--surface-1); cursor: pointer; }
.mark.sel { border: 2px solid var(--sel); }
.mark .head { display: flex; align-items: center; gap: 8px; }
.mark .head .del { margin-left: auto; }
.mark ul { margin: 4px 0; padding-left: 18px; font: 12px ui-monospace, monospace; }
.mark .geo { font: 12px ui-monospace, monospace; color: var(--muted); }
.chips { display: flex; flex-wrap: wrap; gap: 3px; margin: 4px 0; }
.chip { font-size: 11px; padding: 0 6px; border-radius: 9px; }
.chip.on { background: var(--sel); border-color: var(--sel); color: #fff; }
.help { color: var(--muted); }
#out { min-height: 8em; font: 11px ui-monospace, monospace; }
:is(rect, line, polyline, polygon, circle).a-marked { stroke: var(--marked); stroke-width: var(--hl); }
:is(text, polygon.scav-trans).a-marked { fill: var(--marked); }
:is(rect, line, polyline, polygon, circle).a-sel { stroke: var(--sel); stroke-width: var(--hl); }
:is(text, polygon.scav-trans).a-sel { fill: var(--sel); }
:is(rect, line, polyline, polygon, circle).a-hover { stroke: var(--pick); stroke-width: var(--hl); }
:is(text, polygon.scav-trans).a-hover { fill: var(--pick); }
.hit { stroke: transparent; stroke-width: 10px; vector-effect: non-scaling-stroke; fill: none;
  pointer-events: stroke; }
g.ann { pointer-events: none; }
"""

SCRIPT = """
const DATA = JSON.parse(document.getElementById('data').textContent);
const KEY = 'scav-annotate-' + DATA.page, NS = 'http://www.w3.org/2000/svg';
const TAGS = ['should be straight', 'pointless kink', 'too long', 'wrong side or face',
  'should swap or move', 'whitespace', 'aspect', 'pseudostate placement', 'fork/join sides',
  'label placement', 'overlap or crossing', 'other'];
const ELEM = /\\bscav-(state|trans|sub)\\b.*\\bscav-id-(\\d+)\\b/;
const byName = Object.fromEntries(DATA.charts.map(c => [c.name, c]));
const view = document.getElementById('view'), $ = id => document.getElementById(id);
let state = JSON.parse(localStorage.getItem(KEY) || '{}');
state.charts ||= {};
if (!byName[state.current]) state.current = DATA.charts[0].name;
let sel = null, zoom = 1, hovered = null, drag = null, space = false;

function entry(name) { return state.charts[name] ||= { reviewed: false, note: '', marks: [] }; }
function save() { localStorage.setItem(KEY, JSON.stringify(state)); }
function marks() { return entry(state.current).marks; }
function holder(name) { return document.querySelector(`.chart[data-chart="${CSS.escape(name)}"]`); }
function svg() { return holder(state.current).querySelector('svg'); }
function lookup(c, x) { return { state: c.states, trans: c.trans, sub: c.subs }[x.kind][x.id]; }
function prims(x) { return svg().querySelectorAll(`.scav-${x.kind}.scav-id-${x.id}:not(.hit)`); }
function hit(t) {  // the element a primitive belongs to, from its kind and id classes
  const n = t && t.closest && t.closest('[class*="scav-id-"]');
  const m = n && ELEM.exec(n.getAttribute('class'));
  return m ? { kind: m[1], id: +m[2] } : null;
}
function same(a, b) { return a && b && a.kind === b.kind && a.id === b.id; }
function box(r) { return `${r[0]},${r[1]} ${r[2]}x${r[3]}`; }
function title(c, x) { const e = lookup(c, x); return `${x.kind} ${e.name}  ${e.file.split('/').pop()}:${e.line}`; }

// Geometry in scav units: rectangles are [x, y, w, h].
function meets(a, b) { return a[0] <= b[0] + b[2] && b[0] <= a[0] + a[2] && a[1] <= b[1] + b[3] && b[1] <= a[1] + a[3]; }
function encloses(a, b) { return a[0] <= b[0] && a[1] <= b[1] && a[0] + a[2] >= b[0] + b[2] && a[1] + a[3] >= b[1] + b[3]; }
function span(p, q) { return [Math.min(p[0], q[0]), Math.min(p[1], q[1]), Math.abs(p[0] - q[0]), Math.abs(p[1] - q[1])]; }
function within(c, r) {  // states and transitions a region meets, less the states around it
  const out = [];
  c.states.forEach((s, i) => { if (s && meets(s.box, r) && !encloses(s.box, r)) out.push({ kind: 'state', id: i }); });
  c.trans.forEach((t, i) => {
    if (t && (t.route.some((p, k) => k && meets(span(t.route[k - 1], p), r)) || (t.label && meets(t.label, r))))
      out.push({ kind: 'trans', id: i });
  });
  return out;
}
function toScav(ev) {
  const p = new DOMPoint(ev.clientX, ev.clientY).matrixTransform(svg().getScreenCTM().inverse());
  return [Math.round(p.x), Math.round(p.y)];
}

function exported() {
  const charts = {};
  for (const c of DATA.charts) {
    const e = entry(c.name);
    charts[c.name] = { path: c.path, reviewed: e.reviewed, note: e.note, pins: c.pins,
      coordinate: c.coordinate, marks: e.marks.map(m => ({
        elements: m.elements.map(x => { const d = lookup(c, x);
          return { kind: x.kind, id: x.id, name: d.name, file: d.file, line: d.line }; }),
        region: m.region, move: m.move, tags: m.tags, note: m.note })) };
  }
  return { page: DATA.page, commit: DATA.commit, scav: DATA.scav, flags: DATA.flags, charts };
}

function addMark(elements, region, move) {
  marks().push({ elements, region, move, tags: [], note: '' });
  sel = marks().length - 1;
}
function clicked(h, shift) {
  if (!h) { if (!shift) sel = null; return; }
  if (shift && sel !== null) {
    const els = marks()[sel].elements, k = els.findIndex(e => same(e, h));
    if (k >= 0) els.splice(k, 1); else els.push(h);
    return;
  }
  addMark([h], null, null);
}

function size() {
  const s = svg();
  s.style.width = (s.getAttribute('width') * zoom) + 'px';
  s.style.height = (s.getAttribute('height') * zoom) + 'px';
  $('zoom').textContent = Math.round(zoom * 100) + '%';
}
function fit() {
  const s = svg();
  zoom = Math.min((view.clientWidth - 8) / s.getAttribute('width'), (view.clientHeight - 8) / s.getAttribute('height'));
  size(); view.scrollLeft = 0; view.scrollTop = 0; paint();
}
function setZoom(z, cx, cy) {  // keeps the client point (cx, cy) fixed
  const r = view.getBoundingClientRect();
  if (cx === undefined) { cx = r.left + (view.clientWidth / 2); cy = r.top + (view.clientHeight / 2); }
  const ox = view.scrollLeft + cx - r.left, oy = view.scrollTop + cy - r.top;
  z = Math.min(16, Math.max(0.05, z));
  const k = z / zoom;
  zoom = z; size();
  view.scrollLeft = (ox * k) - (cx - r.left); view.scrollTop = (oy * k) - (cy - r.top);
  paint();
}

function shape(g, tag, attrs, text) {
  const n = document.createElementNS(NS, tag);
  for (const [k, v] of Object.entries(attrs)) n.setAttribute(k, v);
  if (text !== undefined) n.textContent = text;
  g.append(n);
  return n;
}
function paint() {  // highlights and overlays on the shown drawing
  const s = svg(), g = s.querySelector('g.ann'), px = 1 / s.getScreenCTM().a;
  s.style.setProperty('--hl', Math.max(40, 3 * px) + 'px');
  for (const n of s.querySelectorAll('.a-sel, .a-marked, .a-hover')) n.classList.remove('a-sel', 'a-marked', 'a-hover');
  marks().forEach((m, i) => { for (const x of m.elements) for (const n of prims(x)) n.classList.add(i === sel ? 'a-sel' : 'a-marked'); });
  if (hovered) for (const n of prims(hovered)) n.classList.add('a-hover');
  g.replaceChildren();
  const line = c => ({ fill: 'none', stroke: c, 'stroke-width': 2 * px, 'stroke-dasharray': `${6 * px},${4 * px}` });
  marks().forEach((m, i) => {
    const c = i === sel ? 'var(--sel)' : 'var(--marked)';
    if (m.region) {
      const [x, y, w, h] = m.region;
      shape(g, 'rect', { x, y, width: w, height: h, ...line(c) });
      shape(g, 'text', { x: x + (4 * px), y: y + (14 * px), 'font-size': 13 * px, fill: c }, '#' + (i + 1));
    }
  });
  if (drag && drag.moved && !drag.pan) {
    const [x, y, w, h] = span(drag.at, drag.to);
    shape(g, 'rect', { x, y, width: w, height: h, ...line('var(--pick)') });
  }
}

function chip(text, on) { return `<button class="chip${on ? ' on' : ''}">${text}</button>`; }
function esc(t) { return String(t).replace(/[&<>"]/g, ch => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[ch]); }
function render() {  // the chart list, the panel and the shown drawing
  const c = byName[state.current];
  $('list').replaceChildren(...DATA.charts.map(d => {
    const e = entry(d.name), b = document.createElement('button');
    b.dataset.chart = d.name;
    b.className = d.name === state.current ? 'on' : '';
    const n = e.marks.length;
    b.innerHTML = `${esc(d.name)}<span class="badge">${n ? n : ''}${e.reviewed ? ' fine' : ''}</span>`;
    return b;
  }));
  const done = DATA.charts.filter(d => entry(d.name).reviewed || entry(d.name).marks.length).length;
  $('count').textContent = `${done} of ${DATA.charts.length} charts reviewed or marked`;
  for (const h of document.querySelectorAll('.chart')) h.hidden = h.dataset.chart !== state.current;
  $('title').textContent = c.name;
  $('meta').textContent = `${c.path}  coordinate ${c.coordinate}`;
  $('pins').textContent = c.pins;
  const e = entry(c.name);
  $('reviewed').checked = e.reviewed;
  $('chartnote').value = e.note;
  $('marks').innerHTML = e.marks.map((m, i) => {
    const els = m.elements.map(x => `<li>${esc(title(c, x))}</li>`).join('');
    const geo = m.region ? `<div class="geo">region ${box(m.region)}</div>` : '';
    return `<div class="mark${i === sel ? ' sel' : ''}" data-i="${i}"><div class="head"><b>#${i + 1}</b>` +
      `<button class="del">delete</button></div><ul>${els}</ul>${geo}` +
      `<div class="chips">${TAGS.map(t => chip(t, m.tags.includes(t))).join('')}</div>` +
      `<textarea placeholder="note on this mark">${esc(m.note)}</textarea></div>`;
  }).join('');
  paint();
}
function show(name) { state.current = name; sel = null; hovered = null; save(); render(); fit(); }

for (const s of document.querySelectorAll('.chart svg')) {  // wide hit lines over thin strokes, then the overlay
  const hits = document.createElementNS(NS, 'g');
  for (const p of s.querySelectorAll('polyline.scav-trans, line.scav-sub')) {
    const c = p.cloneNode();
    c.setAttribute('class', p.getAttribute('class') + ' hit');
    hits.append(c);
  }
  const ann = document.createElementNS(NS, 'g');
  ann.setAttribute('class', 'ann');
  s.append(hits, ann);
}

view.addEventListener('pointerdown', ev => {
  if (ev.button === 1 || (ev.button === 0 && space)) {
    drag = { pan: true, x: ev.clientX, y: ev.clientY };
  } else if (ev.button === 0 && ev.target.closest('svg')) {
    drag = { x: ev.clientX, y: ev.clientY, at: toScav(ev), hit: hit(ev.target), shift: ev.shiftKey, moved: false };
  } else return;
  view.setPointerCapture(ev.pointerId);
  ev.preventDefault();
});
view.addEventListener('pointermove', ev => {
  if (!drag) {
    const h = hit(ev.target);
    if (!same(h, hovered) && (h || hovered)) {
      hovered = h;
      $('status').textContent = h ? title(byName[state.current], h) : '';
      paint();
    }
    return;
  }
  if (drag.pan) {
    view.scrollLeft -= ev.clientX - drag.x; view.scrollTop -= ev.clientY - drag.y;
    drag.x = ev.clientX; drag.y = ev.clientY;
    return;
  }
  if (!drag.moved && Math.hypot(ev.clientX - drag.x, ev.clientY - drag.y) < 4) return;
  drag.moved = true; drag.to = toScav(ev);
  paint();
});
view.addEventListener('pointerup', ev => {
  const d = drag;
  drag = null;
  if (!d || d.pan) return;
  if (!d.moved) clicked(d.hit, d.shift);
  else { const r = span(d.at, toScav(ev)); addMark(within(byName[state.current], r), r, null); }
  save(); render();
});
view.addEventListener('pointercancel', () => { drag = null; paint(); });
view.addEventListener('wheel', ev => {  // ctrl- or pinch-scroll zooms; plain scrolling pans
  if (!ev.ctrlKey && !ev.metaKey) return;
  ev.preventDefault();
  setZoom(zoom * Math.exp(-Math.max(-50, Math.min(50, ev.deltaY)) * 0.005), ev.clientX, ev.clientY);
}, { passive: false });
const typing = t => t.closest('textarea, input');
document.addEventListener('keydown', ev => {
  if (typing(ev.target)) return;
  if (ev.key === ' ') { space = true; view.classList.add('pan'); ev.preventDefault(); }
  if (ev.key === 'Escape') { sel = null; render(); }
});
document.addEventListener('keyup', ev => { if (ev.key === ' ') { space = false; view.classList.remove('pan'); } });

$('list').addEventListener('click', ev => { const b = ev.target.closest('button'); if (b) show(b.dataset.chart); });
$('marks').addEventListener('click', ev => {
  const card = ev.target.closest('.mark');
  if (!card || typing(ev.target)) return;
  const i = +card.dataset.i, m = marks()[i];
  if (ev.target.closest('.del')) { marks().splice(i, 1); sel = null; }
  else if (ev.target.closest('.chip')) {
    const t = ev.target.textContent;
    m.tags = m.tags.includes(t) ? m.tags.filter(x => x !== t) : [...m.tags, t];
    sel = i;
  } else sel = i;
  save(); render();
});
$('marks').addEventListener('input', ev => {
  const card = ev.target.closest('.mark');
  if (card) { marks()[+card.dataset.i].note = ev.target.value; save(); }
});
$('reviewed').addEventListener('change', ev => { entry(state.current).reviewed = ev.target.checked; save(); render(); });
$('chartnote').addEventListener('input', ev => { entry(state.current).note = ev.target.value; save(); });
$('copy').addEventListener('click', () => {
  const text = JSON.stringify(exported(), null, 1);
  $('out').value = text;
  navigator.clipboard?.writeText(text).catch(() => {});
});
$('clear').addEventListener('click', () => {
  if (confirm('Clear every mark and note on this page?')) { state = { charts: {}, current: state.current }; sel = null; save(); render(); }
});
$('zin').addEventListener('click', () => setZoom(zoom * 1.25));
$('zout').addEventListener('click', () => setZoom(zoom / 1.25));
$('zfit').addEventListener('click', fit);
render();
fit();
"""


def find_scav() -> Path:
    """The newest `scav` under out/, whichever preset built it."""
    found = sorted((p for name in ("scav", "scav.exe") for p in REPO_ROOT.glob(f"out/*/bin/{name}")),
                   key=lambda p: p.stat().st_mtime, reverse=True)
    if not found:
        raise SystemExit("no scav binary under out/; build first or give --scav")
    return found[0]


def shown(path: Path) -> str:
    """A path relative to the repository when inside it, else absolute, with forward slashes."""
    path = path.resolve()
    return (path.relative_to(REPO_ROOT) if path.is_relative_to(REPO_ROOT) else path).as_posix()


def scav_out(scav: Path, *args: str) -> str:
    """scav's stdout, run from the repository root so the dump prints repo-relative paths."""
    p = subprocess.run([str(scav), *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       text=True, cwd=REPO_ROOT)
    if p.returncode != 0:
        raise RuntimeError(f"scav {' '.join(args)} failed:\n{p.stderr.strip()}")
    return p.stdout


def replay(pins: str) -> list[str]:
    """The flags that redraw a drawing exactly from the pins it rests on."""
    return [*pins.split(), "--no-search"]


def commit() -> str:
    p = subprocess.run(["git", "-C", str(REPO_ROOT), "rev-parse", "--short=8", "HEAD"],
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    return p.stdout.strip() or "unknown"


def source_lines(text: str, doc: dict) -> dict[tuple[str, int], tuple[str, int]]:
    """(kind, ordinal) to (file, line): the dump's model lines paired with a walk of the JSON
    model in the order the dump prints it."""
    model = text.split("\ngeometry ", 1)[0]
    found = [(m[1], m[2], int(m[3])) for m in map(MODEL_LINE.match, model.splitlines()) if m]
    states, subs, trans = doc["states"], doc["submachines"], doc["transitions"]
    by_sub: dict[int, list[int]] = {}
    for i, t in enumerate(trans):
        if t["live"]:
            by_sub.setdefault(states[t["src"]]["parent"], []).append(i)
    order: list[tuple[str, int]] = []

    def walk(m: int) -> None:  # a submachine, its states and their submachines, then its transitions
        if not subs[m]["live"]:
            return
        order.append(("submachine", m))
        for s in subs[m]["children"]:
            if states[s]["live"]:
                order.append(("state", s))
                for inner in states[s]["submachines"]:
                    walk(inner)
        order.extend(("trans", t) for t in by_sub.get(m, []))

    walk(doc["chart"]["root_submachine"])
    if [k for k, _ in order] != [k for k, _, _ in found]:
        raise RuntimeError("scav dump's model lines no longer follow the JSON model's order")
    return {o: (f, n) for o, (_, f, n) in zip(order, found)}


def chart_data(scav: Path, chart: Path, flags: list[str]) -> dict:
    """A chart's drawing under `flags`: pins, coordinate hash, and each element's name,
    source line and geometry. Names come from replaying the pins, checked by hash."""
    path = shown(chart)
    doc = json.loads(scav_out(scav, "dump", "--layout", "--json", *flags, path))
    geom = doc["geometry"]
    text = scav_out(scav, "dump", "--layout", *replay(geom["rests_on"]), path)
    coordinate = f"{geom['coordinate_hash']:08x}"
    if f" coordinate {coordinate}\n" not in text:
        raise RuntimeError(f"{path}: replaying its pins does not give the same drawing")
    lines = source_lines(text, doc)
    geometry = text.split("\ngeometry ", 1)[1].splitlines()
    live = [i for i, s in enumerate(doc["states"]) if s["live"]]
    path_of = dict(zip(live, (m[1] for m in map(GEOMETRY_STATE.match, geometry) if m)))
    labels = dict(zip(geom["placed_subject"], geom["placed"]))

    def where(kind: str, i: int) -> dict:
        file, line = lines[(kind, i)]
        return {"file": file, "line": line}

    states = [None if not s["live"] else
              {"name": path_of[i], "kind": s["kind"], **where("state", i), "box": geom["state"][i]}
              for i, s in enumerate(doc["states"])]
    trans = []
    for i, t in enumerate(doc["transitions"]):
        name = f"{path_of.get(t['src'])} -> {path_of.get(t['dst'])}"
        trans.append(None if not t["live"] else
                     {"name": name + (f' "{t["label"]}"' if t["label"] else ""),
                      **where("trans", i), "src": t["src"], "dst": t["dst"],
                      "route": geom["route"][i], "label": labels.get(i)})
    subs = []
    for m, s in enumerate(doc["submachines"]):
        owner = "(root)" if s["owner"] is None else f"{path_of[s['owner']]}:{s['name'] or s['ordinal']}"
        subs.append(None if not s["live"] else
                    {"name": owner, **where("submachine", m), "box": geom["sub"][m]})
    return {"name": chart.name, "path": path, "pins": geom["rests_on"],
            "coordinate": coordinate, "states": states, "trans": trans, "subs": subs}


def build_page(charts: list[Path], out: Path, scav: Path, flags: list[str]) -> None:
    records, svgs = [], []
    for chart in charts:
        record = chart_data(scav, chart, flags)
        svg = scav_out(scav, "render", *replay(record["pins"]), record["path"])
        records.append(record)
        svgs.append(re.sub(r"^<\?xml[^>]*>\s*", "", svg))
    names = [r["name"] for r in records]
    if len(set(names)) != len(names):
        raise SystemExit("two charts share a file name; the page keys charts by it")
    head = commit()
    key = json.dumps([head, flags, [(r["path"], r["coordinate"]) for r in records]])
    data = {"page": hashlib.sha256(key.encode()).hexdigest()[:12], "commit": head,
            "scav": shown(scav), "flags": flags, "charts": records}
    blob = json.dumps(data, separators=(",", ":")).replace("</", "<\\/")
    holders = "".join(f'<div class="chart" data-chart="{html.escape(r["name"])}" hidden>{s}</div>'
                      for r, s in zip(records, svgs))
    help_text = ("Click an element to start a mark; shift-click adds or removes one. Drag to "
                 "mark a region. Scroll to pan, ctrl-scroll or pinch to zoom, space-drag to "
                 "pan. Esc deselects. Marks stay in this browser; Copy gives the JSON.")
    flags_text = " ".join(flags) or "shipped flags"
    body = (f'<div id="bar"><h1>scav annotate</h1><span class="meta">{html.escape(head)} · '
            f'{html.escape(flags_text)}</span><button id="zout">−</button><span id="zoom">'
            f'</span><button id="zin">+</button><button id="zfit">fit</button>'
            f'<button id="copy">Copy</button><button id="clear">Clear</button>'
            f'<span id="count" class="meta"></span><span id="status"></span></div>'
            f'<nav id="list"></nav><main id="view">{holders}</main>'
            f'<aside id="panel"><h2 id="title"></h2><div id="meta" class="meta"></div>'
            f'<details class="meta"><summary>rests on</summary><span id="pins"></span></details>'
            f'<p><label><input type="checkbox" id="reviewed"> reviewed, fine</label></p>'
            f'<textarea id="chartnote" placeholder="note on this chart"></textarea>'
            f'<div id="marks"></div><p class="help">{html.escape(help_text)}</p>'
            f'<textarea id="out" readonly placeholder="Copy puts the JSON here"></textarea>'
            f'</aside>')
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f'<!doctype html><html lang="en"><meta charset="utf-8">'
                   f'<title>scav annotate {html.escape(head)}</title><style>{STYLE}</style>'
                   f'<body>{body}<script type="application/json" id="data">{blob}</script>'
                   f'<script>{SCRIPT}</script></body></html>', encoding="utf-8")
    print(f"{out}: {len(records)} charts")


def box_text(r: list[int]) -> str:
    return f"{r[0]},{r[1]} {r[2]}x{r[3]}"


def meets(a: list[int], b: list[int]) -> bool:
    return a[0] <= b[0] + b[2] and b[0] <= a[0] + a[2] and a[1] <= b[1] + b[3] and b[1] <= a[1] + a[3]


def encloses(a: list[int], b: list[int]) -> bool:
    return a[0] <= b[0] and a[1] <= b[1] and a[0] + a[2] >= b[0] + b[2] and a[1] + a[3] >= b[1] + b[3]


def span(p: list[int], q: list[int]) -> list[int]:
    """The box two points span."""
    return [min(p[0], q[0]), min(p[1], q[1]), abs(p[0] - q[0]), abs(p[1] - q[1])]


def bends(route: list[list[int]]) -> int:
    """Turns along a route: changes of direction between legs, repeated points skipped."""
    legs = [((q[0] > p[0]) - (q[0] < p[0]), (q[1] > p[1]) - (q[1] < p[1]))
            for p, q in zip(route, route[1:]) if p != q]
    return sum(a != b for a, b in zip(legs, legs[1:]))


def length(route: list[list[int]]) -> int:
    return round(sum(math.hypot(q[0] - p[0], q[1] - p[1]) for p, q in zip(route, route[1:])))


def face(box: list[int], p: list[int]) -> str:
    """The side of a box nearest a point."""
    x, y, w, h = box
    gaps = {"left": abs(p[0] - x), "right": abs(p[0] - x - w), "top": abs(p[1] - y),
            "bottom": abs(p[1] - y - h)}
    return min(gaps, key=gaps.get)


def plural(n: int, word: str) -> str:
    return f"{n} {word}{'' if n == 1 else 's'}"


def element_lines(el: dict, data: dict) -> list[str]:
    """One marked element as the current drawing has it."""
    kind, i = el["kind"], el["id"]
    items = {"state": data["states"], "trans": data["trans"], "sub": data["subs"]}[kind]
    cur = items[i] if i < len(items) else None
    if cur is None:
        return [f"    {kind} {i} {el['name']}: not in the current drawing"]
    renamed = f"  (recorded as {el['name']})" if el["name"] != cur["name"] else ""
    where = f"{cur['file']}:{cur['line']}"
    if kind == "state":
        return [f"    state {i} {cur['name']}  {cur['kind']}  {where}  box {box_text(cur['box'])}"
                f"{renamed}"]
    if kind == "sub":
        return [f"    sub {i} {cur['name']}  {where}  box {box_text(cur['box'])}{renamed}"]
    out = [f"    trans {i} {cur['name']}  {where}{renamed}"]
    route, src, dst = cur["route"], data["states"][cur["src"]], data["states"][cur["dst"]]
    if route:
        out.append("      route " + " ".join(f"({x},{y})" for x, y in route))
        out.append(f"      {plural(bends(route), 'bend')}, length {length(route)}, leaves "
                   f"{src['name']} {face(src['box'], route[0])}, enters {dst['name']} "
                   f"{face(dst['box'], route[-1])}")
    else:
        out.append("      no route")
    out.append(f"      label {box_text(cur['label'])}" if cur["label"] else "      no label")
    return out


def region_meets(data: dict, r: list[int]) -> list[str]:
    """Every state and transition a region meets, each with how."""
    out = []
    for i, s in enumerate(data["states"]):
        if s and meets(s["box"], r):
            how = ("inside" if encloses(r, s["box"]) else
                   "encloses" if encloses(s["box"], r) else "overlaps")
            out.append(f"state {i} {s['name']} ({how})")
    for i, t in enumerate(data["trans"]):
        if not t:
            continue
        if any(meets(span(p, q), r) for p, q in zip(t["route"], t["route"][1:])):
            how = "inside" if all(encloses(r, [*p, 0, 0]) for p in t["route"]) else "crosses"
        elif t["label"] and meets(t["label"], r):
            how = "label"
        else:
            continue
        out.append(f"trans {i} {t['name']} ({how})")
    return out


def report(notes_path: Path, scav: Path) -> None:
    notes = json.loads(notes_path.read_text(encoding="utf-8"))
    print(f"notes: page {notes['page']}, commit {notes['commit']}, flags "
          f"{' '.join(notes['flags']) or '(shipped)'}")
    print(f"scav: {shown(scav)}; coordinates in scav units, 1/16 pt")
    skipped = []
    for name, chart in notes["charts"].items():
        marks = chart["marks"]
        if not (marks or chart["reviewed"] or chart["note"]):
            skipped.append(name)
            continue
        status = ("reviewed, fine" if chart["reviewed"] and not marks else
                  plural(len(marks), "mark") + (", reviewed" if chart["reviewed"] else ""))
        print(f"\n{name}  {chart['path']}  {status}")
        try:
            data = chart_data(scav, REPO_ROOT / chart["path"], replay(chart["pins"]))
        except RuntimeError as e:
            print(f"  replay failed: {e}")
            continue
        if data["coordinate"] == chart["coordinate"]:
            print(f"  drawing unchanged: coordinate {data['coordinate']}")
        else:
            print(f"  drawing CHANGED: recorded {chart['coordinate']}, now "
                  f"{data['coordinate']}; the geometry below is the current drawing's")
        print(f"  replay: {shown(scav)} render -o {Path(chart['path']).stem}.svg "
              f"{' '.join(replay(chart['pins']))} {chart['path']}")
        if chart["note"]:
            print(f"  note: {chart['note']}")
        for n, mark in enumerate(marks, 1):
            print(f"  #{n} {', '.join(mark['tags']) or 'untagged'}"
                  + (f": {mark['note']}" if mark["note"] else ""))
            if mark["region"]:
                print(f"    region {box_text(mark['region'])}")
                print("    region meets: " + (", ".join(region_meets(data, mark["region"]))
                                              or "nothing"))
            for el in mark["elements"]:
                print("\n".join(element_lines(el, data)))
    if skipped:
        print("\nnot reviewed: " + ", ".join(skipped))


def main() -> int:
    argv = sys.argv[1:]
    flags: list[str] = []
    if "--" in argv:
        k = argv.index("--")
        argv, flags = argv[:k], argv[k + 1:]
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    verbs = ap.add_subparsers(dest="verb", required=True)
    page = verbs.add_parser("page", help="build the marking page")
    page.add_argument("charts", nargs="*", type=Path, help="defaults to the corpus")
    page.add_argument("-o", "--out", type=Path)
    page.add_argument("--scav", type=Path, help="defaults to the newest under out/")
    notes = verbs.add_parser("report", help="describe the marks in a notes file")
    notes.add_argument("notes", type=Path, help="the JSON the page's Copy gave")
    notes.add_argument("--scav", type=Path, help="defaults to the newest under out/")
    args = ap.parse_args(argv)
    scav = (args.scav or find_scav()).resolve()
    try:
        if args.verb == "page":
            charts = args.charts or sorted(CORPUS.glob("*.scav"))
            out = args.out or REPO_ROOT / ".context/annotate" / f"{commit()}.html"
            build_page(charts, out, scav, flags)
        else:
            report(args.notes, scav)
    except RuntimeError as e:
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
