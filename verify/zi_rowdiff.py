"""zi_rowdiff.py -- first differing sim tick of the SAME selftest row in two tickhash.csv files (matched by row
name, not by race index). py -3.12 -I verify/zi_rowdiff.py a.csv b.csv [row]"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tick_hash_diff as T
args = [x for x in sys.argv[1:] if not x.startswith("--")]
A, B = T.load(args[0]), T.load(args[1])
want = args[2] if len(args) > 2 else None
for ra in A:
    if want and ra["row"] != want:
        continue
    rb = next((r for r in B if r["row"] == ra["row"]), None)
    if rb is None:
        continue
    n = min(len(ra["ticks"]), len(rb["ticks"]))
    # --slots: compare the countdown timer, the rand state and the per-slot actor hashes only (the total
    # also covers the race-metrics struct, whose size changes between builds)
    key = (lambda t: [t[3], t[4]] + t[6:]) if "--slots" in sys.argv else (lambda t: t[3:])
    first = next((i for i in range(n) if key(ra["ticks"][i]) != key(rb["ticks"][i])), None)
    if first is None and len(ra["ticks"]) == len(rb["ticks"]):
        print(f"{ra['row']}: identical, {n} ticks, final {T.final_of(ra)}"); continue
    if first is None:
        print(f"{ra['row']}: same first {n} ticks, lengths {len(ra['ticks'])}/{len(rb['ticks'])}"); continue
    ta, tb = ra["ticks"][first], rb["ticks"][first]
    slots = [i for i in range(6, min(len(ta), len(tb))) if ta[i] != tb[i]]
    print(f"{ra['row']}: first diff seq {first} tick {ta[1]} phase {ta[2]} cd {ta[3]}/{tb[3]} rand {ta[4]}/{tb[4]} "
          f"hash {ta[5]}/{tb[5]} slots {[s - 6 for s in slots][:20]}")
