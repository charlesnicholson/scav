"""search.json: brew's shipped search step by step, tcp's Level 1 path, both charts' kick
rounds, and the candidate list of brew's first round.

The steps follow the shipped run's search trace in order; each is laid out again from its
pins, and `verified` says the re-derived cost equals the cost the trace scored for it.
"""

import collections

import common as X

METHOD = {
    "order": "(a) the trace: `scav dump --json --layout --trace --trace-search` of the shipped run, under the default schedule, fast. Every Level 1 round's candidates are emitted back to back (candidate_scored + candidate_terms) after the round is scored, so a round is a run of consecutive candidate events; the last `taken` in a round is the move the round takes (`taken` marks each new running best in enumeration order). row_searched ends the row's Level 1 search; each kick round ends with one kick_scored per kick, then kick_taken for what the row took.",
    "geometry": "(b) every step is re-derived with `--portfolio-row R --no-search` plus its pins; `verified` says the re-derived t0/t2 equal the trace's score for that move. A start (the row unsearched, or a kick's warm start) has no score in the trace, so it carries no `verified` unless the search from it took nothing.",
    "kicks": "A kick is not a candidate_scored event. It drops the kicked frame's rank, cut, end, fold and loop pins from the incumbent's, adds its own pin (a reversal, a turn to run down, a fold flip or a growth), and searches that frame to convergence; fast keeps the search inside the frame. kick_scored gives each kick's converged cost; `start` is its warm start laid out with --no-search, for the first kick round. The taken kick's moves are the pins the shipped drawing adds to its warm start, ordered by the trace rounds that took them.",
    "list": "fast's candidate list scores every rank move and, of the n other moves, all of them if n <= 16, else the max(16, n/10) whose subject carries the most Tier 2 in the incumbent (`charge`), ties to enumeration order. list_round is round 1 of the shipped row under `--search culled`, which scores every move; `listed` marks the moves fast's list holds, and `matches_fast` checks that set against fast's own round 1 in the shipped trace."}
FACE = {0: "left", 1: "right", 2: "top", 3: "bottom"}
LIST_LEAST = 16  # layout.cpp CANDIDATE_LIST_LEAST
LIST_PERMILLE = 100  # the fast schedule's candidate_list


def weighted(terms: dict, prof: dict) -> int:
    """The Tier 2 sum under the dump's profile weights and em."""
    t2 = terms["tier2"]
    return sum(prof["w_" + k] * -(-t2[k] // prof["em"] ** terms["em_power"][k]) for k in t2)


def with_bound(scav: X.Scav, name: str, row: list, base: list, m: dict) -> dict:
    """`m` laid out again on `base`, with the lower bound a labelled round scores it by
    (layout.cpp scored_of unlabelled): no label terms, and aspect unpriced unless every label fits."""
    g, doc = X.geometry(scav, name, row + base + pin_of(m), with_svg=False)
    c, chart, prof = doc["geometry"]["cost"], doc["geometry"]["chart"], doc["geometry"]["profile"]
    if weighted(c, prof) != c["t2"]:
        raise RuntimeError(f"{name} {pin_of(m)}: weights give {weighted(c, prof)}, scav {c['t2']}")
    b = dict(c, tier2=dict(c["tier2"], label=0, label_near=0))
    if not all(r[2] <= chart[2] and r[3] <= chart[3] for r in doc["geometry"]["placed"]):
        b["tier2"]["aspect"] = 0
    xs = [v for r in doc["geometry"]["state"] for v in (r[0], r[0] + r[2])]
    xs += [q[0] for leg in doc["geometry"]["route"] for q in leg]
    ys = [v for r in doc["geometry"]["state"] for v in (r[1], r[1] + r[3])]
    ys += [q[1] for leg in doc["geometry"]["route"] for q in leg]
    inside = all(r[0] >= min(xs) and r[1] >= min(ys) and r[0] + r[2] <= max(xs) and r[1] + r[3] <= max(ys)
                 for r in doc["geometry"]["placed"])
    return dict(m, bound=[c["t0_violations"] - c["tier0"]["label_over_box"] - c["tier0"]["label_over_route"],
                         weighted(b, prof)],
                inside=inside, rederived=(g["cost"]["t0"], g["cost"]["t2"]) == (m["t0"], m["t2"]))


def pin_of(m: dict) -> list | None:
    k = m["move"]
    if k == "rank":
        return ["--rank", f"{m['state_id']}:{m['rank']}"]
    e = 0 if m.get("end") == "src" else 1
    if k in ("face", "side"):
        return ["--end", f"{m['trans']}:{m['leg']}:{e}:{m[k]}"]
    if k == "cut":
        return ["--cut", f"{m['trans']}:{m['leg']}"]
    if k == "reverse":
        return ["--reverse", f"{m['trans']}:{m['leg']}"]
    if k == "loop":
        return ["--loop", f"{m['state_id']}:{m['face']}:{m['end']}"]
    return None


def move_key(m: dict) -> tuple:
    """What names a scored move, for comparing two rounds' candidates."""
    return tuple(m.get(k) for k in ("move", "trans", "leg", "end", "face", "side", "state_id", "rank", "frame"))


def describe(m: dict, model: dict) -> str:
    tr = model["transitions"]
    paths = X.state_paths(model)
    if m["move"] == "rank":
        return f"pin {paths[m['state_id']]} to rank {m['rank']}"
    if m["move"] == "fold":
        return f"refold frame {m.get('frame')} at layer {m.get('layer')}"
    if m["move"] == "loop":
        return (f"put {paths[m['state_id']]}'s loop room on the {FACE[m['face']]} face's "
                f"{'leading' if m['end'] == 0 else 'trailing'} end")
    t = tr[m["trans"]]
    what = f"t{m['trans']} {paths[t['src']]} -> {paths[t['dst']]}"
    if m["move"] == "face":
        return f"turn the {m['end']} end of {what} leg {m['leg']} to its {FACE[m['face']]} face"
    if m["move"] == "side":
        return f"move the {m['end']} end of {what} leg {m['leg']} to the {FACE[m['side']]} side"
    return f"{m['move']} {what} leg {m['leg']}"


def describe_kick(k: dict, model: dict) -> str:
    paths = X.state_paths(model)
    if k["move"] == "reverse":
        t = model["transitions"][k["trans"]]
        return f"reverse t{k['trans']} {paths[t['src']]} -> {paths[t['dst']]} (frame {k['frame']})"
    if k["move"] == "orient":
        return f"turn frame {k['frame']} to run down"
    if k["move"] == "fold":
        return f"flip frame {k['frame']}'s fold"
    return f"grow {paths[k['state_id']]} to {k['seats'][0]} x {k['seats'][1]} seats"


def round_summary(r: dict, model: dict, full=False) -> dict:
    c = r["cands"]
    viable = [x for x in c if x["verdict"] != "not_viable"]
    taken = [x for x in c if x["verdict"] == "taken"]
    out = {"first_event": r["first_event"], "n": len(c),
           "by_verdict": dict(collections.Counter(x["verdict"] for x in c)),
           "by_move": dict(collections.Counter(x["move"] for x in c)),
           "by_listed": dict(collections.Counter(x.get("listed") for x in c)),
           "taken": ({k: v for k, v in taken[-1].items() if k != "share"} if taken else None),
           "best": min(((x["t0"], x["t2"]) for x in viable), default=None)}
    if full:
        out["candidates"] = [dict(x, what=describe(x, model)) for x in c]
    return out


def taken_of(r: dict) -> dict | None:
    t = [x for x in r["cands"] if x["verdict"] == "taken"]
    return t[-1] if t else None


def flat(pins: list) -> list:
    return [a for p in pins for a in p]


def row_of(g: dict) -> int:
    return int(dict((p + [None])[:2] for p in g["pin_list"])["--portfolio-row"])


def pins_of(g: dict) -> list:
    """The drawing's pins without its row."""
    return [p for p in g["pin_list"] if p[0] != "--portfolio-row"]


def frames_of(scav: X.Scav, name: str) -> tuple[dict, list]:
    """Each transition leg's frame, from the decomposition's nets, and each state's frame."""
    ev, doc = scav.trace(name)
    seg = {}
    for e in ev:
        if e["kind"] == "net_planned":
            seg.setdefault(e["seg"], (e["trans"], e["frame"]))
    by = collections.defaultdict(list)
    for s in sorted(seg):
        by[seg[s][0]].append(s)
    legs = {(t, k): seg[s][1] for t, segs in by.items() for k, s in enumerate(segs)}
    return legs, [s["parent"] for s in doc["states"]]


def warm(pins: list, frames: set, legs: dict, parent: list) -> list:
    """`pins` less every rank, cut, end, fold and loop pin in `frames` (layout.cpp kick warm)."""
    out = []
    for p in pins:
        a = p[1].split(":") if len(p) > 1 else []
        f = None
        if p[0] in ("--rank", "--loop"):
            f = parent[int(a[0])]
        elif p[0] in ("--end", "--cut"):
            f = legs.get((int(a[0]), int(a[1])))
        elif p[0] == "--fold":
            f = int(a[0])
        if f not in frames:
            out.append(p)
    return out


def folded_frames(scav: X.Scav, name: str, flags: list) -> set:
    """Frames the drawing folds: those its trace cuts into pieces."""
    ev, _ = scav.trace(name, flags)
    return {e["frame"] for e in ev if e["kind"] == "fold_cut" and not e["refused"]}


def kick_pin(k: dict, folded: set) -> list:
    if k["move"] == "reverse":
        return ["--reverse", f"{k['trans']}:{k['leg']}"]
    if k["move"] == "orient":
        return ["--orient", str(k["frame"])]
    if k["move"] == "fold":
        return ["--fold", f"{k['frame']}:{2 if k['frame'] in folded else 1}"]  # FOLD_NEVER 2, FOLD_ALWAYS 1
    return ["--grow", f"{k['state_id']}:{k['seats'][0]}:{k['seats'][1]}"]


def kick_rounds(outline: list) -> tuple[list, dict | None]:
    """The kick rounds after the row's Level 1 search: each round's kicks, what it took, and
    the trace rounds its searches span; then the settling search."""
    after = next(i for i, e in enumerate(outline) if e["kind"] == "row_searched")
    out, lo, i = [], outline[after]["after_round"], after + 1
    while i < len(outline) and outline[i]["kind"] == "kick_scored":
        kicks = []
        while i < len(outline) and outline[i]["kind"] == "kick_scored":
            kicks.append(outline[i])
            i += 1
        hi = kicks[-1]["after_round"]
        took = []
        while i < len(outline) and outline[i]["kind"] == "kick_taken" and outline[i]["how"] != "settled":
            took.append(outline[i])
            i += 1
        out.append({"round": len(out) + 1, "kicks": kicks, "taken": took, "search_rounds": [lo, hi],
                    "reduce_rounds": [hi, took[-1]["after_round"] if took else hi]})
        lo = out[-1]["reduce_rounds"][1]
    settle = None
    if any(r["taken"] for r in out):
        settled = [e for e in outline[i:] if e["kind"] == "kick_taken" and e["how"] == "settled"]
        settle = {"search_rounds": [lo, None], "taken": settled[0] if settled else None}
    return out, settle


def kick_table(scav: X.Scav, name: str, base: list, held: list, rnd: dict, model: dict,
               legs: dict, parent: list, folded: set | None) -> list:
    """One kick round's kicks; with `folded`, each warm start laid out from `held`."""
    rows = []
    for k in rnd["kicks"]:
        frame = parent[k["state_id"]] if k["move"] == "grow" else k["frame"]
        rec = {"move": k["move"], "frame": frame, "what": describe_kick(k, model), "verdict": k["verdict"],
               "t0": k["t0"], "t2": k["t2"], "start": None}
        if folded is not None:
            pins = warm(held, {frame}, legs, parent) + [kick_pin(k, folded)]
            g, _ = X.geometry(scav, name, base + flat(pins), with_svg=False)
            rec["pins"] = pins
            rec["start"] = {"t0": g["cost"]["t0"], "t2": g["cost"]["t2"]}
        rows.append(rec)
    return rows


def level1(scav: X.Scav, name: str, rounds: list, outline: list, model: dict, base: list, step) -> tuple[list, int]:
    """Steps for each move the row's Level 1 search took; the pins it ends on and its rounds."""
    n = next(e for e in outline if e["kind"] == "row_searched")["after_round"]
    pins = []
    for ri in range(n):
        m = taken_of(rounds[ri])
        if m is None:
            continue
        pins = pins + [pin_of(m)]
        step(f"Level 1 round {ri + 1}: best of {len(rounds[ri]['cands'])} moves", pins, "level1", ri, m,
             (m["t0"], m["t2"]))
    return pins, n


def list_round(scav: X.Scav, name: str, row: int, fast_first: dict, model: dict) -> dict:
    """Round 1 of `row` under culled, every move scored, marked with what fast's list holds."""
    rounds, _, _ = scav.search_rounds(name, ["--portfolio-row", str(row), "--search", "culled"])
    c = [dict(x, what=describe(x, model)) for x in rounds[0]["cands"]]
    others = [i for i, x in enumerate(c) if x["move"] != "rank"]
    n = len(others)
    keep = n if n <= LIST_LEAST else max(LIST_LEAST, n * LIST_PERMILLE // 1000)
    top = set(sorted(others, key=lambda i: (-c[i].get("charge", 0), i))[:keep])
    for i, x in enumerate(c):
        x["listed"] = x["move"] == "rank" or i in top
        x["charge_rank"] = (sorted(others, key=lambda j: (-c[j].get("charge", 0), j)).index(i) + 1) if i in others else None
    viable = [x for x in c if x["verdict"] not in ("not_viable", "inflated", "degraded")]
    best = min(viable, key=lambda x: (x["t0"], x["t2"]))
    best_listed = min((x for x in viable if x["listed"]), key=lambda x: (x["t0"], x["t2"]))
    fast_set = {move_key(x) for x in fast_first["cands"]}
    return {"row": row, "n": len(c), "others": n, "kept": keep, "candidates": c,
            "best": {k: v for k, v in best.items() if k != "share"},
            "best_listed": {k: v for k, v in best_listed.items() if k != "share"},
            "matches_fast": fast_set == {move_key(x) for x in c if x["listed"]}}


def brew(scav: X.Scav) -> dict:
    name = "brew"
    rounds, outline, model = scav.search_rounds(name)
    shipped, _ = X.geometry(scav, name)
    row = row_of(shipped)
    base = ["--portfolio-row", str(row), "--no-search"]
    steps = []

    def step(label, pins, kind, rnd=None, move=None, expect=None, note=None):
        g, _ = X.geometry(scav, name, base + flat(pins))
        s = {"step": len(steps), "kind": kind, "label": label, "pins_added": flat(pins), "geometry": g,
             "cost": g["cost"]}
        if rnd is not None:
            s["trace_round"] = rnd
            s["round"] = round_summary(rounds[rnd], model)
        if move is not None:
            s["move"] = move
            s["what"] = describe(move, model)
        if expect is not None:
            s["verified"] = (g["cost"]["t0"], g["cost"]["t2"]) == tuple(expect)
            s["trace_cost"] = list(expect)
        if note:
            s["note"] = note
        steps.append(s)

    step(f"row {row} as Level 2 lays it out, no moves", [], "start",
         note=f"the cheapest of the 8 rows fast lays out, unsearched")
    l1_pins, l1_n = level1(scav, name, rounds, outline, model, base, step)
    last_take = max(i for i in range(l1_n) if taken_of(rounds[i]))
    conv = {"trace_rounds": list(range(last_take + 1, l1_n)),
            "rounds": [round_summary(rounds[i], model) for i in range(last_take + 1, l1_n)]}

    legs, parent = frames_of(scav, name)
    krounds, settle = kick_rounds(outline)
    folded = folded_frames(scav, name, base + flat(l1_pins))
    tables = []
    for k, r in enumerate(krounds):
        tables.append(dict(r, kicks=kick_table(scav, name, base, l1_pins, r, model, legs, parent,
                                               folded if k == 0 else None)))
    takes = [t for r in krounds for t in r["taken"]] + ([settle["taken"]] if settle and settle["taken"] else [])
    r1 = tables[0] if tables else None
    if r1 and len(takes) == 1 and r1["taken"] and r1["taken"][0]["how"] == "single":
        won = r1["taken"][0]
        j = next(i for i, x in enumerate(r1["kicks"])
                 if x["verdict"] == "improves" and (x["t0"], x["t2"]) == (won["t0"], won["t2"]))
        kick = r1["kicks"][j]
        start = kick["pins"]
        extra = collections.Counter(map(tuple, pins_of(shipped))) - collections.Counter(map(tuple, start))
        lo, hi = r1["search_rounds"]
        run = []
        for s0 in range(lo, hi):
            want, got = collections.Counter(extra), []
            for ri in range(s0, hi):
                m = taken_of(rounds[ri])
                if m is None or want[tuple(pin_of(m))] == 0:
                    break
                want[tuple(pin_of(m))] -= 1
                got.append((ri, m))
                if not +want:
                    break
            if got and not +want and (got[-1][1]["t0"], got[-1][1]["t2"]) == (won["t0"], won["t2"]):
                run = got
                break
        step(f"kick: {kick['what']}", start, "kick",
             expect=None if run else (won["t0"], won["t2"]),
             note="the kicked frame's rank, cut, end, fold and loop pins are dropped and the kick's pin added; "
                  "the search then runs inside that frame")
        pins = list(start)
        for n, (ri, m) in enumerate(run):
            pins = pins + [pin_of(m)]
            step(f"kick search round {n + 1}: best of {len(rounds[ri]['cands'])} moves", pins, "kick_search",
                 ri, m, (m["t0"], m["t2"]))
    else:
        step("after the kick rounds and the settling search", pins_of(shipped), "shipped",
             expect=(shipped["cost"]["t0"], shipped["cost"]["t2"]),
             note="the kick phase is not decomposed into steps here")
    if (steps[-1]["cost"]["t0"], steps[-1]["cost"]["t2"]) != (shipped["cost"]["t0"], shipped["cost"]["t2"]):
        steps[-1]["verified"] = False
    for k, t in enumerate(tables):
        t["kicks"] = [{x: v for x, v in kk.items() if x != "pins"} for kk in t["kicks"]]
    res = {"row": row, "shipped_pins": shipped["pins"], "shipped_cost": shipped["cost"],
           "order_source": "trace (a), each step re-derived (b)",
           "steps": steps, "level1_converged": conv, "kick_rounds": tables, "settle": settle,
           "all_rounds": [round_summary(r, model) for r in rounds],
           "round_1_candidates": round_summary(rounds[0], model, full=True),
           "round_2_candidates": round_summary(rounds[1], model, full=True),
           "list_round": list_round(scav, name, row, rounds[0], model)}
    for key, b in (("round_1_candidates", []), ("round_2_candidates", steps[1]["pins_added"])):
        res[key]["candidates"] = [with_bound(scav, name, base, b, m) for m in res[key]["candidates"]]
    print("  brew steps", [(s["kind"], s["cost"]["t0"], s["cost"]["t2"], s.get("verified")) for s in steps],
          flush=True)
    return res


def tcp(scav: X.Scav) -> dict:
    name = "tcp"
    rounds, outline, model = scav.search_rounds(name)
    shipped, _ = X.geometry(scav, name)
    row = row_of(shipped)
    base = ["--portfolio-row", str(row), "--no-search"]
    g, _ = X.geometry(scav, name, base)
    steps = [{"step": 0, "kind": "start", "label": f"row {row} as Level 2 lays it out", "pins_added": [],
              "geometry": g, "cost": g["cost"]}]

    def step(label, pins, kind, rnd, m, expect):
        g, _ = X.geometry(scav, name, base + flat(pins))
        steps.append({"step": len(steps), "kind": kind, "label": label, "pins_added": flat(pins), "move": m,
                      "what": describe(m, model), "trace_round": rnd, "round": round_summary(rounds[rnd], model),
                      "geometry": g, "cost": g["cost"],
                      "verified": (g["cost"]["t0"], g["cost"]["t2"]) == tuple(expect)})

    l1_pins, l1_n = level1(scav, name, rounds, outline, model, base, step)
    legs, parent = frames_of(scav, name)
    krounds, settle = kick_rounds(outline)
    folded = folded_frames(scav, name, base + flat(l1_pins))
    tables = [dict(r, kicks=[{x: v for x, v in kk.items() if x != "pins"}
                             for kk in kick_table(scav, name, base, l1_pins, r, model, legs, parent,
                                                  folded if k == 0 else None)])
              for k, r in enumerate(krounds)]
    steps.append({"step": len(steps), "kind": "shipped", "label": "after the kick rounds and the settling search",
                  "pins_added": flat(pins_of(shipped)), "geometry": shipped, "cost": shipped["cost"],
                  "note": "the kick phase is summarised in kick_rounds, not decomposed into steps"})
    print("  tcp steps", [(s["kind"], s["cost"]["t0"], s["cost"]["t2"], s.get("verified")) for s in steps],
          flush=True)
    return {"row": row, "shipped_pins": shipped["pins"], "shipped_cost": shipped["cost"],
            "order_source": "trace (a) for Level 1, each step re-derived (b); kick rounds from kick_scored",
            "steps": steps, "kick_rounds": tables, "settle": settle,
            "all_rounds": [round_summary(r, model) for r in rounds],
            "round_1_candidates": round_summary(rounds[0], model, full=True)}


def build(scav: X.Scav) -> dict:
    return {"method": METHOD, "charts": {"brew": brew(scav), "tcp": tcp(scav)}}
