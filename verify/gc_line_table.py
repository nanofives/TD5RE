"""gc_line_table.py -- round G GC item 5: the per-configuration table of the SMART-line-everywhere sweep.

    py -3.12 -I verify/gc_line_table.py --json verify/out/zc/g5_agg.json --a g5A --b g5B --seeds d,11,22

Reads verify/zc_smart_line.py agg json (per run name tN[r]_trT_d1: mean time A/B to the timing point, d%, stalls and
spins before it, summed over the seeds) and the per-run result.json files (finishers). One row per configuration
(track + direction), traffic 0 and 3 side by side, and a verdict:
  OK         d% <= +3 in both traffic settings and no more stall episodes in either
  SLOWER     d% > +3 in either (more than "a few percent")
  STALLS     more stall episodes with the line in either
Prints markdown.
"""
import argparse
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zc_smart_line as Z  # noqa: E402


def finishers(tag, seeds, run):
    n = tot = 0
    for sd in seeds:
        r = Z.load(f"{tag}_{sd}").get(run)
        if not r:
            continue
        for v in r["slots"].values():
            tot += 1
            n += 1 if v["fin"] else 0
    return n, tot


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--json", required=True)
    ap.add_argument("--a", required=True)
    ap.add_argument("--b", required=True)
    ap.add_argument("--seeds", default="d,11,22")
    ap.add_argument("--slower", type=float, default=3.0)
    a = ap.parse_args()
    seeds = a.seeds.split(",")
    rows = json.load(open(a.json))
    per = {}
    for r in rows:
        m = re.match(r"t(\d+r?)_tr(\d+)_d\d+", r["name"])
        if m:
            per.setdefault(m.group(1), {})[int(m.group(2))] = r
    print("| config | name | tr0 old -> new (d%) | tr0 stalls | tr0 spins | tr3 old -> new (d%) | tr3 stalls | tr3 spins "
          "| finishers old / new | verdict |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    counts = {}
    for key in sorted(per, key=lambda k: (int(k.rstrip("r")), k.endswith("r"))):
        cells, slower, stalls = [], False, False
        fa = fb = ta = tb = 0
        for tr in (0, 3):
            r = per[key].get(tr)
            if not r:
                cells += ["-", "-", "-"]
                continue
            slower |= r["dp"] > a.slower
            stalls |= r["sb"] > r["sa"]
            cells += [f"{r['a']:.0f} -> {r['b']:.0f} ({r['dp']:+.1f}%)", f"{r['sa']} -> {r['sb']}", f"{r['pa']} -> {r['pb']}"]
            run = f"t{key}_tr{tr}_d1"
            x, y = finishers(a.a, seeds, run); fa += x; ta += y
            x, y = finishers(a.b, seeds, run); fb += x; tb += y
        v = "OK" if not slower and not stalls else ("SLOWER+STALLS" if slower and stalls else ("SLOWER" if slower else "STALLS"))
        counts[v] = counts.get(v, 0) + 1
        nm = Z.NAMES.get(int(key.rstrip("r")), "?") + (" rev" if key.endswith("r") else "")
        names = {27: "Ireland", 29: "CapeHatteras", 30: "Switzerland", 31: "Egypt", 34: "Rome", 35: "HongKong", 36: "London"}
        if int(key.rstrip("r")) in names:
            nm = names[int(key.rstrip("r"))] + (" rev" if key.endswith("r") else "")
        print(f"| {key} | {nm} | {cells[0]} | {cells[1]} | {cells[2]} | {cells[3]} | {cells[4]} | {cells[5]} | "
              f"{fa}/{ta} / {fb}/{tb} | {v} |")
    print()
    print("verdicts: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))


if __name__ == "__main__":
    main()
