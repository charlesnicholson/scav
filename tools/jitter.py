#!/usr/bin/env python3
"""Lays the corpus and the gauntlet out under two configurations, at two scales, unperturbed
and under jitter seeds, and reports per chart whether one is worse, with Tier 0, Tier 2, offered
moves, instructions at -j 1 and tools/audit.py's defects.

A configuration is `NAME [SCAV] [VAR=VALUE ...] [FLAG ...]`: a scav binary (default --scav, else
the newest under out/), environment variables, then layout flags from the first `-` on.

  tools/jitter.py --runs DIR                                  --search full against culled
  tools/jitter.py --runs DIR --config "deep --search culled" --config "fast --search fast"
  tools/jitter.py --runs DIR --config "main out/a/bin/scav" \\
      --config "s5 out/b/bin/scav SCAV_X_ROWS=1" --seeds 2 --jobs 3 --wrap "nice -n 10"
  tools/jitter.py --runs DIR --report                         the two configurations DIR holds
  tools/jitter.py --runs DIR kiln.scav gauntlet/side.scav     two charts
  tools/jitter.py --runs DIR --timing                         plus CPU and wall at default -j

A run is `dump --layout --search-stats` at -j 1, plus `render` at the text scale for the audit.
DIR keeps each as <chart>.<scale>.<config>.<seed>.json, .dump.json and .svg, and the
configurations in configs.json. A configuration is worse on a chart and scale when every one of
its runs is more than 2% above every run of the other.
"""

import argparse
import hashlib
import json
import math
import os
import re
import shlex
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

import audit

REPO_ROOT = Path(__file__).resolve().parent.parent
CHARTS = REPO_ROOT / "test_data/charts"
SETS = {"corpus": "*.scav", "gauntlet": "gauntlet/*.scav"}
SCALES = ("text", "none")
DEFAULT_CONFIGS = ("full --search full", "culled --search culled")
BAR = 1.02  # worse: every run above every run of the other by this factor
TIME = Path("/usr/bin/time")
ENV = re.compile(r"[A-Za-z_][A-Za-z0-9_]*=")
NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_-]*")
INCLUDE = re.compile(r'include "([^"]+)"')


def find_scav() -> Path:
    """The newest `scav` under out/, whichever preset built it."""
    built = sorted(REPO_ROOT.glob("out/*/bin/scav"), key=lambda p: p.stat().st_mtime,
                   reverse=True)
    if not built:
        raise SystemExit("no scav binary under out/; build one first")
    return built[0]


def weight(path: Path) -> int:
    """Bytes of a chart and of every document it includes, recursively."""
    text = path.read_text(encoding="utf-8")
    return len(text) + sum(weight(path.parent / m) for m in INCLUDE.findall(text))


def parse_config(spec: str) -> dict:
    """`NAME [SCAV] [VAR=VALUE ...] [FLAG ...]` as name, scav (or None), env and flags."""
    words = shlex.split(spec)
    if not words or not NAME.fullmatch(words[0]):
        raise SystemExit(f"a configuration starts with a name of letters, digits, _ and -: "
                         f"{spec!r}")
    rest = words[1:]
    cut = next((i for i, w in enumerate(rest) if w.startswith("-")), len(rest))
    head, flags = rest[:cut], rest[cut:]
    env = dict(w.split("=", 1) for w in head if ENV.match(w))
    paths = [w for w in head if not ENV.match(w)]
    if len(paths) > 1:
        raise SystemExit(f"a configuration names one binary: {spec!r}")
    return {"name": words[0], "scav": paths[0] if paths else None, "env": env, "flags": flags}


def record_of(out: str) -> dict:
    """The fields a report reads from one `--search-stats` dump."""
    head, body = out.split("\n", 1)
    stats = json.loads(head)
    geo = json.loads(body)["geometry"]
    moves = stats["search"]["moves"].values()
    cost = geo["cost"]
    return {
        "t0": cost["t0_violations"],
        "t2": cost["t2"],
        "bends": cost["tier2"]["bends"],
        "crossings": cost["tier2"]["crossings"],
        "offered": sum(m["offered"] for m in moves),
        "scored": sum(m["offered"] - m["deduped"] - m["pruned"] for m in moves),
        "skipped": sum(m.get("skipped", 0) for m in moves),
        "searches": stats["search"]["searches"],
        "cpu_ms": stats["cpu_ms"],
        "rests_on": geo["rests_on"],
    }


def time_of(stderr: str) -> dict:
    """Instructions retired, peak RSS in bytes, and wall and CPU seconds from BSD `time -l`,
    zero where absent."""
    def count(label: str) -> int:
        m = re.search(rf"(\d+)\s+{label}", stderr)
        return int(m.group(1)) if m else 0

    m = re.search(r"([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys", stderr)
    return {"instructions": count("instructions retired"),
            "rss": count("maximum resident set size"),
            "wall": float(m.group(1)) if m else 0.0,
            "cpu": (float(m.group(2)) + float(m.group(3))) if m else 0.0}


def timed() -> list[str]:
    """The BSD `time -l` prefix where it exists, else nothing."""
    return [str(TIME), "-l"] if sys.platform == "darwin" and TIME.exists() else []


def layout_flags(c: dict, scale: str, seed: int) -> list[str]:
    flags = list(c["flags"])
    if scale == "none":
        flags.append("--no-text")
    if seed:
        flags += ["--jitter-seed", str(seed)]
    return flags


def stem(runs: Path, chart: str, scale: str, name: str, seed: int) -> str:
    return str(runs / f"{chart}.{scale}.{name}.{seed}")


def run_one(c: dict, chart: str, scale: str, seed: int, runs: Path, wrap: list[str]) -> str:
    """One run at -j 1, saved under DIR; returns a progress line."""
    at = stem(runs, chart, scale, c["name"], seed)
    Path(at).parent.mkdir(parents=True, exist_ok=True)
    flags = [*layout_flags(c, scale, seed), "-j", "1"]
    env = {**os.environ, **c["env"]}
    argv = [*wrap, *timed(), c["scav"], "dump", "--layout", "--json", "--search-stats", *flags,
            str(CHARTS / chart)]
    done = subprocess.run(argv, capture_output=True, text=True, env=env)
    what = f"{c['name']} {chart} {scale} seed {seed}"
    if done.returncode:
        return f"{what}: failed, exit {done.returncode}: {done.stderr.strip()[-300:]}"
    rec = record_of(done.stdout) | time_of(done.stderr)
    Path(at + ".dump.json").write_text(done.stdout.split("\n", 1)[1])
    if scale == "text":
        drawn = subprocess.run([*wrap, c["scav"], "render", "-o", at + ".svg", *flags,
                                str(CHARTS / chart)], capture_output=True, text=True, env=env)
        if drawn.returncode:
            return f"{what}: render failed, exit {drawn.returncode}: {drawn.stderr.strip()[-300:]}"
    Path(at + ".json").write_text(json.dumps(rec))  # the run's completion marker, written last
    return (f"{what}: t2 {rec['t2']} offered {rec['offered']} "
            f"{rec['instructions'] / 1e9:.1f} G instructions")


def time_one(c: dict, chart: str, scale: str, runs: Path, wrap: list[str]) -> str:
    """Three runs at default threads: min CPU and wall, peak RSS, and the 1-minute load average
    before each; saved under DIR."""
    at = stem(runs, chart, scale, c["name"], 0)
    Path(at).parent.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, **c["env"]}
    got, loads = [], []
    for _ in range(3):
        loads.append(os.getloadavg()[0])
        done = subprocess.run([*wrap, *timed(), c["scav"], "dump", "--layout", "--json",
                               *layout_flags(c, scale, 0), str(CHARTS / chart)],
                              capture_output=True, text=True, env=env)
        if done.returncode:
            return f"{c['name']} {chart} {scale} timing: failed, exit {done.returncode}"
        got.append(time_of(done.stderr))
    rec = {"cpu": min(t["cpu"] for t in got), "wall": min(t["wall"] for t in got),
           "rss": max(t["rss"] for t in got), "load": [min(loads), max(loads)]}
    Path(at + ".timing.json").write_text(json.dumps(rec))
    return f"{c['name']} {chart} {scale} timing: cpu {rec['cpu']:.2f} s wall {rec['wall']:.2f} s"


def load(runs: Path, chart: str, scale: str, name: str, seeds: int) -> dict[int, dict]:
    """The runs DIR holds, by seed."""
    got = {}
    for seed in range(seeds + 1):
        p = Path(stem(runs, chart, scale, name, seed) + ".json")
        if p.exists():
            got[seed] = json.loads(p.read_text())
    return got


def defects_of(runs: Path, chart: str, name: str, seed: int) -> dict[str, int]:
    """tools/audit.py's nonzero defect counts for one run at the text scale, by class."""
    at = stem(runs, chart, "text", name, seed)
    svg, dump = Path(at + ".svg"), Path(at + ".dump.json")
    if not (svg.exists() and dump.exists()):
        return {}
    doc = json.loads(dump.read_text())
    found, _, _ = audit.audit(svg.read_text(encoding="utf-8"), audit.boxes_of(doc),
                              tuple(doc["geometry"]["chart"]), doc, False)
    return {k: v for k, v in found.items() if k in audit.DEFECTS and v}


def worse(a: dict[int, dict], b: dict[int, dict]) -> bool:
    """True when every run of `a` is more than 2% above every run of `b`."""
    return bool(a and b) and (min(r["t2"] for r in a.values()) >
                              BAR * max(r["t2"] for r in b.values()))


def seed_matched(base: dict[str, dict[int, dict]], other: dict[str, dict[int, dict]],
                 key: str = "t2") -> dict:
    """Per seed, the sums of `key` over charts both sides ran at that seed; the mean over seeds
    of other's sum over base's; and the geometric mean of other over base per chart and seed."""
    sums: dict[int, tuple[int, int]] = {}
    logs = []
    for chart in base.keys() & other.keys():
        for seed in base[chart].keys() & other[chart].keys():
            x, y = base[chart][seed][key], other[chart][seed][key]
            sx, sy = sums.get(seed, (0, 0))
            sums[seed] = (sx + x, sy + y)
            logs.append(math.log(y / x) if x and y else 0.0)
    sums = dict(sorted(sums.items()))
    ratios = [y / x for x, y in sums.values() if x]
    return {"sums": sums,
            "sum_ratio": sum(ratios) / len(ratios) if ratios else 1.0,
            "geomean": math.exp(sum(logs) / len(logs)) if logs else 1.0,
            "pairs": len(logs)}


def span(rs: dict[int, dict]) -> str:
    lo = min(r["t2"] for r in rs.values())
    hi = max(r["t2"] for r in rs.values())
    return f"{lo}" if lo == hi else f"{lo}-{hi}"


def pct(ratio: float) -> str:
    return f"{100 * (ratio - 1):+.1f}%"


def label(chart: str) -> str:
    return chart.removeprefix("gauntlet/").removesuffix(".scav")


def report(runs: Path, sets: dict[str, list[str]], scales: list[str], seeds: int,
           names: tuple[str, str]) -> None:
    a, b = names
    issues = []
    for set_name, charts in sets.items():
        for scale in scales:
            base = {c: load(runs, c, scale, a, seeds) for c in charts}
            other = {c: load(runs, c, scale, b, seeds) for c in charts}
            both = [c for c in charts if base[c] and other[c]]
            if not both:
                continue
            print(f"\n{set_name}, {scale} scale, seeds 0-{seeds}; t2 ratio is {b} over {a}, "
                  f"geometric mean over matched seeds; offered and instructions at seed 0")
            print(f"{'chart':12} {a + ' t2':>13} {b + ' t2':>13} {'ratio':>7} {'verdict':>14} "
                  f"{a + ' offered':>14} {b + ' offered':>14} {a + ' G':>8} {b + ' G':>8}")
            worse_b, worse_a = [], []
            for chart in both:
                x, y = base[chart], other[chart]
                verdict = "incomplete"  # a verdict needs every seed of both
                if len(x) == len(y) == seeds + 1:
                    verdict = "within noise"
                    if worse(y, x):
                        verdict = f"{b} worse"
                        worse_b.append(chart)
                    elif worse(x, y):
                        verdict = f"{a} worse"
                        worse_a.append(chart)
                r = seed_matched({chart: x}, {chart: y})["geomean"]
                x0, y0 = x.get(0, {}), y.get(0, {})
                print(f"{label(chart):12} {span(x):>13} {span(y):>13} {r:7.3f} {verdict:>14} "
                      f"{x0.get('offered', ''):>14} {y0.get('offered', ''):>14} "
                      f"{x0.get('instructions', 0) / 1e9:8.1f} "
                      f"{y0.get('instructions', 0) / 1e9:8.1f}")
            t2 = seed_matched(base, other)
            offered = seed_matched(base, other, "offered")
            instr = seed_matched(base, other, "instructions")
            for seed, (x, y) in t2["sums"].items():
                ox, oy = offered["sums"][seed]
                ix, iy = instr["sums"][seed]
                print(f"  seed {seed}: t2 {a} {x}, {b} {y} ({pct(y / x)}); offered {ox}, {oy} "
                      f"({ox / max(oy, 1):.1f}x); instructions {ix / 1e9:.1f} G, "
                      f"{iy / 1e9:.1f} G ({ix / max(iy, 1):.1f}x)")
            print(f"  seed-matched: sum {pct(t2['sum_ratio'])} (mean over seeds), geometric "
                  f"mean {pct(t2['geomean'])} over {t2['pairs']} chart-seeds")
            ox, oy = (sum(s[i] for s in offered["sums"].values()) for i in (0, 1))
            ix, iy = (sum(s[i] for s in instr["sums"].values()) for i in (0, 1))
            print(f"  all seeds: offered {ox}, {oy} ({ox / max(oy, 1):.1f}x); instructions "
                  f"{ix / 1e9:.1f} G, {iy / 1e9:.1f} G ({ix / max(iy, 1):.1f}x)")
            over = [c for c in both if 0 in base[c] and 0 in other[c] and
                    other[c][0]["t2"] > 1.05 * base[c][0]["t2"]]
            print(f"  seed 0, {b} more than 5% above {a}: {len(over)} of {len(both)}"
                  f"{': ' + ', '.join(map(label, over)) if over else ''}")
            print(f"  worse by the 2% rule: {b} on {', '.join(map(label, worse_b)) or 'none'}; "
                  f"{a} on {', '.join(map(label, worse_a)) or 'none'}")
            for name, rs in ((a, base), (b, other)):
                for chart in both:
                    for seed, r in sorted(rs[chart].items()):
                        found = defects_of(runs, chart, name, seed) if scale == "text" else {}
                        if r["t0"]:
                            found = {"tier 0": r["t0"]} | found
                        if found:
                            issues.append(f"{name} {chart} {scale} seed {seed}: " +
                                          ", ".join(f"{k} {v}" for k, v in found.items()))
            timing(runs, both, scale, names)
    print("\nTier 0 and audit defects: " + ("none" if not issues else ""))
    for line in issues:
        print(f"  {line}")


def timing(runs: Path, charts: list[str], scale: str, names: tuple[str, str]) -> None:
    """The timing table for the charts DIR holds timings of under both configurations."""
    got = {}
    for chart in charts:
        ps = [Path(stem(runs, chart, scale, n, 0) + ".timing.json") for n in names]
        if all(p.exists() for p in ps):
            got[chart] = [json.loads(p.read_text()) for p in ps]
    if not got:
        return
    a, b = names
    print(f"  default -j, min of 3: {'chart':12} {a + ' cpu':>9} {a + ' wall':>9} "
          f"{b + ' cpu':>9} {b + ' wall':>9} {a + ' MB':>7} {b + ' MB':>7} {'load':>9}")
    for chart, (x, y) in got.items():
        lo = min(x["load"][0], y["load"][0])
        hi = max(x["load"][1], y["load"][1])
        print(f"  {'':20} {label(chart):12} {x['cpu']:9.2f} {x['wall']:9.2f} {y['cpu']:9.2f} "
              f"{y['wall']:9.2f} {x['rss'] / 2**20:7.0f} {y['rss'] / 2**20:7.0f} "
              f"{lo:4.1f}-{hi:4.1f}")
    total = [sum(v[i][k] for v in got.values()) for i in (0, 1) for k in ("cpu", "wall")]
    print(f"  {'':20} {'total':12} {total[0]:9.2f} {total[1]:9.2f} {total[2]:9.2f} "
          f"{total[3]:9.2f}")


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def resolve(specs: list[str], held: dict, default_scav: Path | None) -> list[dict]:
    """Each configuration with an absolute binary and its hash; a bare name DIR holds takes
    DIR's definition."""
    out = []
    for spec in specs:
        c = parse_config(spec)
        if c["name"] in held and not (c["scav"] or c["env"] or c["flags"]):
            c = {k: held[c["name"]][k] for k in ("name", "scav", "env", "flags")}
        scav = Path(c["scav"]).resolve() if c["scav"] else (default_scav or find_scav())
        if not scav.exists():
            raise SystemExit(f"no binary at {scav}")
        out.append(c | {"scav": str(scav), "sha256": sha256(scav)})
    return out


def register(runs: Path, held: dict, configs: list[dict]) -> None:
    """Adds each configuration to DIR/configs.json; exits when DIR holds a different one by
    that name."""
    for c in configs:
        if held.setdefault(c["name"], c) != c:
            raise SystemExit(f"{runs} holds {c['name']} as {held[c['name']]}; use another "
                             f"name or DIR")
    (runs / "configs.json").write_text(json.dumps(held, indent=1))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("chart", nargs="*", help="paths under test_data/charts")
    ap.add_argument("--runs", type=Path, required=True)
    ap.add_argument("--config", action="append", default=[],
                    help="twice: the reference, then the configuration judged against it")
    ap.add_argument("--set", choices=("corpus", "gauntlet", "both"), default="both")
    ap.add_argument("--seeds", type=int, default=3, help="jitter seeds 1..N beside seed 0")
    ap.add_argument("--scales", default=",".join(SCALES))
    ap.add_argument("--jobs", type=int, default=1, help="runs at once, each at -j 1")
    ap.add_argument("--wrap", default="", help="a command prefix for every scav run")
    ap.add_argument("--timing", action="store_true",
                    help="also time seed 0 at default threads, one run at a time")
    ap.add_argument("--report", action="store_true", help="report the runs DIR holds")
    ap.add_argument("--scav", type=Path, default=None)
    args = ap.parse_args()

    args.runs.mkdir(parents=True, exist_ok=True)
    held_path = args.runs / "configs.json"
    held = json.loads(held_path.read_text()) if held_path.exists() else {}
    specs = args.config or (list(held) if held else list(DEFAULT_CONFIGS))
    if len(specs) != 2:
        raise SystemExit("compare two configurations: give --config twice")
    names = tuple(parse_config(s)["name"] for s in specs)
    sets = {k: sorted(str(p.relative_to(CHARTS)) for p in CHARTS.glob(g))
            for k, g in SETS.items() if args.set in (k, "both")}
    if args.chart:
        picked = [str(Path(c)) for c in args.chart]
        sets = {k: [c for c in picked if c.startswith("gauntlet/") == (k == "gauntlet")]
                for k in SETS}
    scales = args.scales.split(",")
    if not args.report:
        configs = resolve(specs, held, args.scav)
        register(args.runs, held, configs)
        wrap = shlex.split(args.wrap)
        charts = sorted({c for cs in sets.values() for c in cs},
                        key=lambda c: -weight(CHARTS / c))  # largest first
        jobs = [(c, chart, scale, seed) for chart in charts for seed in range(args.seeds + 1)
                for scale in scales for c in configs
                if not Path(stem(args.runs, chart, scale, c["name"], seed) + ".json").exists()]
        with ThreadPoolExecutor(max(args.jobs, 1)) as pool:
            for done in as_completed([pool.submit(run_one, *j, args.runs, wrap) for j in jobs]):
                print(done.result(), flush=True)
        if args.timing:
            for chart in charts:
                for scale in scales:
                    for c in configs:
                        if not Path(stem(args.runs, chart, scale, c["name"], 0) +
                                    ".timing.json").exists():
                            print(time_one(c, chart, scale, args.runs, wrap), flush=True)
    report(args.runs, sets, scales, args.seeds, names)
    return 0


if __name__ == "__main__":
    sys.exit(main())
