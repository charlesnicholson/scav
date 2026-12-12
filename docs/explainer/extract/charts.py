"""charts.json: every chart the page draws, its source, model, geometry, paint and ranks,
and its drawing with no search and under the culled schedule."""

import time

import common as X

CHARTS = ["estop", "led", "brew", "dock", "tcp", "axis", "toolchanger", "bottler", "kiln"]
NOTEXT = ("estop", "brew")
OTHER = {"nosearch": ["--no-search"], "culled": ["--search", "culled"]}  # beside the shipped fast drawing


def build(scav: X.Scav) -> dict:
    res = {"schema": "explainer geometry v1; integers are scav grid units (1/16 pt)",
           "binary": scav.label,
           "source_of": {"geometry": "scav dump --json --layout [flags]",
                         "draw": "scav render [flags], parsed per element (class scav-state|trans|sub scav-id-N), paint order in z",
                         "ranks": "scav dump --json --layout --trace (shipped scope): rank_assigned/rank_pinned per frame, in-rank order by node_placed cross coordinate",
                         "text": "the shipped drawing: the default schedule, fast",
                         "nosearch": "--no-search: the schedule's cheapest row as the stages draw it, no moves; under fast, row 0",
                         "culled": "--search culled: the deeper schedule, every row searched"},
           "charts": {}}
    for name in CHARTS:
        t = time.time()
        rec, doc = X.geometry(scav, name)
        ev, _ = scav.trace(name)
        rec["ranks"] = X.ranks_from_trace(ev, doc, X.downs_from_pins(rec["pins"]))
        entry = {"source": (X.REPO_ROOT / X.chart_path(name)).read_text(encoding="utf-8"),
                 "model": X.model_summary(doc), "text": rec}
        if name in NOTEXT:
            entry["notext"], _ = X.geometry(scav, name, scale="notext")
        for key, flags in OTHER.items():
            entry[key], _ = X.geometry(scav, name, flags)
        res["charts"][name] = entry
        print(f"  {name} {time.time() - t:.2f}s t2 {rec['cost']['t2']} (no search {entry['nosearch']['cost']['t2']}, "
              f"culled {entry['culled']['cost']['t2']}): {rec['pins']}", flush=True)
    return res
