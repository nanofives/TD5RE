"""id_cmp.py -- round I ID: two ha_ab.py arms side by side, per row and seed.

    py -3.12 -I verify/id_cmp.py <tagA> <tagB> [--seeds 0,11,22] [--air row:lo-hi[,lo-hi] ...]

Per row-run: race length in sim ticks (the tick-hash file's row length = the time to the natural finish), branch /
main-road stalls, corridor entries; totals and the time change in %. --air sums the racers' airborne ticks (the
"id_air:" flight lines, TD5RE_ID_AIR=1) whose take-off span is in the window, for both arms."""
import argparse, os, re, sys
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "ga")
sys.path.insert(0, os.path.join(WT, "verify"))
import ga_ab, tick_hash_diff  # noqa: E402


def ticks_of(rd):
    out = {}
    hp = os.path.join(rd, "tickhash.csv")
    if os.path.exists(hp):
        for r in tick_hash_diff.load(hp):
            out[r["row"]] = len(r["ticks"])
    return out


def flights(rd):
    """{row: [(slot, raw0, raw1, ticks, v)]}"""
    out = {}; row = None; names = []
    p = os.path.join(rd, "engine.log")
    if os.path.exists(p):
        for ln in open(p, errors="replace"):
            m = re.search(r"=== step \d+/\d+: ([\w-]+) ===", ln)
            if m: names.append(m.group(1))
    i = -1
    p = os.path.join(rd, "race.log")
    if not os.path.exists(p): return out
    for ln in open(p, errors="replace"):
        if "InitRace step 1/19" in ln:
            i += 1; row = names[i] if i < len(names) else "?"
        m = re.search(r"id_air: tick=\d+ slot=(\d+) raw=(\d+)\.\.(\d+) ticks=(\d+) v=(-?\d+)", ln)
        if m and row:
            out.setdefault(row, []).append(tuple(int(x) for x in m.groups()))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a"); ap.add_argument("b"); ap.add_argument("--seeds", default="0,11,22")
    ap.add_argument("--air", action="append", default=[])
    a = ap.parse_args()
    tot = {"ta": 0, "tb": 0}
    rowt = {}
    for sd in a.seeds.split(","):
        ra, rb = os.path.join(OUT, f"{a.a}_s{sd}"), os.path.join(OUT, f"{a.b}_s{sd}")
        la, lb = ga_ab.log_counts(ra), ga_ab.log_counts(rb)
        ta, tb = ticks_of(ra), ticks_of(rb)
        for row in la:
            if row not in lb: continue
            A, B = la[row], lb[row]
            x, y = ta.get(row, 0), tb.get(row, 0)
            pct = 100.0 * (y - x) / x if x else 0.0
            print(f"s{sd:>2s} {row:26s} ticks {x:6d} -> {y:6d} ({pct:+5.1f}%)  branch {A[1]} -> {B[1]}  main {A[2]:2d} -> {B[2]:2d}  "
                  f"entries {A[3]:3d} -> {B[3]:3d}  {A[0]} -> {B[0]}")
            r = rowt.setdefault(row, [0, 0]); r[0] += x; r[1] += y
            tot["ta"] += x; tot["tb"] += y
    for row, (x, y) in rowt.items():
        print(f"   {row:26s} time over the seeds {x} -> {y} ({100.0 * (y - x) / x if x else 0:+.1f}%)")
    print(f"   ALL race ticks {tot['ta']} -> {tot['tb']} ({100.0 * (tot['tb'] - tot['ta']) / max(tot['ta'], 1):+.1f}%)")
    for spec in a.air:
        row, wins = spec.split(":")
        for w in wins.split(","):
            lo, hi = (int(v) for v in w.split("-"))
            res = []
            for tag in (a.a, a.b):
                n = t = longest = 0
                for sd in a.seeds.split(","):
                    for (sl, r0, r1, tk, v) in flights(os.path.join(OUT, f"{tag}_s{sd}")).get(row, []):
                        if lo <= r0 <= hi:
                            n += 1; t += tk; longest = max(longest, tk)
                res.append((n, t, longest))
            print(f"   air {row} take-off in {lo}-{hi}: flights {res[0][0]} -> {res[1][0]}, airborne ticks {res[0][1]} -> {res[1][1]}, "
                  f"longest {res[0][2]} -> {res[1][2]}")


if __name__ == "__main__":
    sys.exit(main())
