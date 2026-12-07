"""gc_rain_pace.py -- round G GC2 item 7: tune the AI pace factor in the rain.

    py -3.12 -I verify/gc_rain_pace.py --dry g7dry --arms p100=g7p100,p97=g7p97,p94=g7p94 --seeds d,11,22

Runs are verify/zc_smart_line.py outputs with ZC_HUMAN=1 (slot 0 a scripted careful human: lane assist + auto
throttle, human physics; slots 1-5 the AI field). Per configuration (track + traffic) and seed, against the DRY run
of the same configuration and seed (timing point = zc_smart_line.timing_point of the pair):
  gap  = slot 0's time - the AI field's mean time (ticks; > 0 = the human is behind)
  pos  = slot 0's place among the 6 cars by that time (1 = first)
For every arm: mean |gap_rain - gap_dry| (as % of the dry AI mean time), mean |pos_rain - pos_dry|, the signed
mean gap change, and the AI's stall / spin episodes (slots 1-5, before the timing point) against dry.
The arm with the smallest gap change (and no extra AI stalls / spins) keeps the race closest to the dry one.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zc_smart_line as Z  # noqa: E402


def times(r, P):
    out = []
    for s in range(6):
        t, _ = Z.slot_time(r, s, P)
        out.append(t)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry", required=True)
    ap.add_argument("--arms", required=True)
    ap.add_argument("--seeds", default="d,11,22")
    a = ap.parse_args()
    seeds = a.seeds.split(",")
    arms = [kv.split("=", 1) for kv in a.arms.split(",")]
    D = {sd: Z.load(f"{a.dry}_{sd}") for sd in seeds}
    print(f"{'arm':<8} {'runs':>4} {'|dgap|%':>8} {'dgap%':>7} {'|dpos|':>7} {'pos dry->rain':>14} "
          f"{'AI st dry->rain':>16} {'AI sp dry->rain':>16}")
    per_cfg = {}
    for name, tag in arms:
        R = {sd: Z.load(f"{tag}_{sd}") for sd in seeds}
        n = 0
        adg = dg = adp = pd = pr = 0.0
        sd_ = sr = pd_ = pr_ = 0
        for sd in seeds:
            for run, rd in D[sd].items():
                rr = R[sd].get(run)
                if not rr:
                    continue
                P = Z.timing_point(rd, rr)
                td, tr = times(rd, P), times(rr, P)
                if any(x is None for x in td + tr):
                    continue
                ad = sum(td[1:]) / 5.0
                ar = sum(tr[1:]) / 5.0
                gd, gr = td[0] - ad, tr[0] - ar
                posd = 1 + sum(1 for x in td[1:] if x < td[0])
                posr = 1 + sum(1 for x in tr[1:] if x < tr[0])
                n += 1
                adg += abs(gr - gd) / ad * 100.0
                dg += (gr - gd) / ad * 100.0
                adp += abs(posr - posd)
                pd += posd
                pr += posr
                sd_ += sum(1 for e in Z.events(rd, "stall_spans", P) if e[0] >= 1)
                sr += sum(1 for e in Z.events(rr, "stall_spans", P) if e[0] >= 1)
                pd_ += sum(1 for e in Z.events(rd, "spin_spans", P) if e[0] >= 1)
                pr_ += sum(1 for e in Z.events(rr, "spin_spans", P) if e[0] >= 1)
                c = per_cfg.setdefault(run, {})
                c.setdefault(name, []).append((gr - gd) / ad * 100.0)
        if n == 0:
            print(f"{name:<8} no data")
            continue
        print(f"{name:<8} {n:4d} {adg / n:8.2f} {dg / n:+7.2f} {adp / n:7.2f} {pd / n:6.2f}->{pr / n:5.2f}  "
              f"{sd_:7d}->{sr:<7d} {pd_:7d}->{pr_:<7d}")
    print("\nper configuration, mean gap change (% of the dry AI time; > 0 = the human falls further behind in rain):")
    names = [n for n, _ in arms]
    print(f"{'config':<14}" + "".join(f"{n:>9}" for n in names))
    for run in sorted(per_cfg):
        c = per_cfg[run]
        print(f"{run:<14}" + "".join(f"{(sum(c[n]) / len(c[n])) if n in c else float('nan'):+9.2f}" for n in names))


if __name__ == "__main__":
    main()
