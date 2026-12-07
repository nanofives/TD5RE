"""gc_rain_slot0.py -- round G GC item 2: one car's numbers (slot 0, or the AI mean) per configuration over seeds,
from verify/zc_smart_line.py run outputs (verify/out/zc/<tag>/<run>/result.json).

    py -3.12 -I verify/gc_rain_slot0.py --arms dry=g2HA,fb85=g2HB,lat85=g2HL85,lat92=g2HL92 --seeds d,11,22 [--slot 0|ai]

Per configuration (track + traffic) and arm: slot 0's time to the common timing point (zc_smart_line.timing_point
against the first arm; estimated from its pace when it did not get there, marked *), and stall / spin episodes of
that car (or of the 5 AI cars with --slot ai) before the point, summed over the seeds; finish order of slot 0.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zc_smart_line as Z  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--arms", required=True)
    ap.add_argument("--seeds", default="d,11,22")
    ap.add_argument("--slot", default="0")
    a = ap.parse_args()
    arms = [kv.split("=", 1) for kv in a.arms.split(",")]
    seeds = a.seeds.split(",")
    slots = [0] if a.slot == "0" else [1, 2, 3, 4, 5]
    data = {name: {sd: Z.load(f"{tag}_{sd}") for sd in seeds} for name, tag in arms}
    base = arms[0][0]
    runs = sorted(set().union(*[set(data[base][sd]) for sd in seeds]))
    print(f"{'config':<14}" + "".join(f"{n:>26}" for n, _ in arms))
    for run in runs:
        cells = []
        t0 = None
        for name, _ in arms:
            tt, st, sp, est, nn = 0.0, 0, 0, False, 0
            for sd in seeds:
                ra, rb = data[base][sd].get(run), data[name][sd].get(run)
                if not ra or not rb:
                    continue
                P = Z.timing_point(ra, rb)
                for s in slots:
                    t, real = Z.slot_time(rb, s, P)
                    if t is None:
                        continue
                    tt += t
                    nn += 1
                    est |= not real
                st += sum(1 for e in Z.events(rb, "stall_spans", P) if e[0] in slots)
                sp += sum(1 for e in Z.events(rb, "spin_spans", P) if e[0] in slots)
            if nn == 0:
                cells.append(f"{'-':>26}")
                continue
            m = tt / nn
            if t0 is None:
                t0 = m
            d = 100.0 * (m - t0) / t0 if t0 else 0.0
            cells.append(f"{m:8.0f}{'*' if est else ' '} {d:+6.1f}% st{st:3d} sp{sp:3d}")
        print(f"{run:<14}" + "".join(f"{c:>26}" for c in cells))


if __name__ == "__main__":
    main()
