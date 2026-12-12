"""rows.json: brew's and tcp's Level 2 rows under the fast schedule, each unsearched and searched alone."""

import time

import common as X

FAST_ROWS = [i for i in range(16) if not i & 2]  # the culled table: no compaction rows
NOTES = [
    "Level 2 is a table of 16 rows; row i is the profile with four bits flipped: bit 0 the box packer (trybox), bit 1 compaction on, bit 2 the DAR source (owner's hole), bit 3 fold always instead of fold-to-scale (src/layout/layout.cpp search_tuple). Row 0 is the caller's own tuple.",
    "fast and culled lay out the 8 rows without compaction (bit 1 clear): 0, 1, 4, 5, 8, 9, 12, 13. full lays out all 16.",
    "unsearched = `--portfolio-row N --no-search`: the row laid out whole from no pins. This is the Level 2 table entry as scored before any move.",
    "searched = `--portfolio-row N`: a table of one row, searched as fast searches its row: Level 1 rounds with candidate lists to convergence, then kick rounds confined to the kicked frame, then a settling search. fast itself searches only the row whose unsearched drawing costs least (ties to the lower row) and ships it, so for the other rows this is a counterfactual: what that row would reach.",
    "level2_pick_unsearched = `--no-search` with no row: the cheapest unsearched row, the one fast searches.",
    "culled = `--search culled`: every row searched, the 4 cheapest kicked with kicks that also search outward, and a refold pass; the cheapest row ships.",
    "costs compare lexicographically: t0 (tier-0 violation count) first, then t2. scav also keeps a t1_hints field internally that the dump does not print, so t1 is null throughout."]


def tuple_of(i: int) -> dict:
    return {"index": i, "box_packer_flipped": bool(i & 1), "compaction": bool(i & 2),
            "dar": "owner_hole" if i & 4 else "profile", "fold": "always" if i & 8 else "scale"}


def row_of(g: dict) -> int:
    return int(dict((p + [None])[:2] for p in g["pin_list"])["--portfolio-row"])


def build(scav: X.Scav) -> dict:
    res = {"notes": NOTES, "table_rows": FAST_ROWS, "charts": {}}
    for name in ["brew", "tcp"]:
        t = time.time()
        shipped, _ = X.geometry(scav, name, with_svg=False)
        pick, _ = X.geometry(scav, name, ["--no-search"], with_svg=False)
        culled, _ = X.geometry(scav, name, ["--search", "culled"], with_svg=False)
        rows = []
        for i in FAST_ROWS:
            un, _ = X.geometry(scav, name, ["--portfolio-row", str(i), "--no-search"])
            se, _ = X.geometry(scav, name, ["--portfolio-row", str(i)])
            rows.append({"row": i, "tuple": tuple_of(i), "unsearched": un, "searched": se})
        best = min(rows, key=lambda r: (r["searched"]["cost"]["t0"], r["searched"]["cost"]["t2"], r["row"]))
        res["charts"][name] = {
            "shipped_pins": shipped["pins"], "shipped_cost": shipped["cost"], "shipped_row": row_of(shipped),
            "best_searched_row": best["row"],
            "level2_pick_unsearched": {"pins": pick["pins"], "cost": pick["cost"], "row": row_of(pick)},
            "culled": {"pins": culled["pins"], "cost": culled["cost"], "row": row_of(culled)},
            "rows": rows}
        c = res["charts"][name]
        if c["shipped_row"] != c["level2_pick_unsearched"]["row"]:
            raise RuntimeError(f"{name}: fast shipped row {c['shipped_row']}, not the cheapest unsearched row")
        print(f"  {name} {time.time() - t:.1f}s shipped row {c['shipped_row']}, best searched {best['row']}, "
              f"culled row {c['culled']['row']}", flush=True)
    return res
