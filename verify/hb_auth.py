"""hb_auth.py -- round H HB: the authored corner accel of each track from a TD5RE_AI_SMART_LINE_DUMP=1 race.log.
Per span: auth (route byte 2 coast gate, u/t) and Rref (radius of the authored reference line). Corner spans:
auth < 0.98 * 1024 and Rref < RMAX. a = auth^2 / Rref; prints percentiles and the RREF that a implies
(1024^2 / a), next to the line's own planned v."""
import re, glob, sys, statistics as S
tag = sys.argv[1] if len(sys.argv) > 1 else "hbdump3"
RMAX = float(sys.argv[2]) if len(sys.argv) > 2 else 200000
for f in sorted(glob.glob(f"verify/out/zc/{tag}/t*_tr0_d1/race.log")):
    rows = []
    for ln in open(f, errors="replace"):
        m = re.search(r"smart_line_dump: span=(\d+) u=([\d.]+) R=(\d+) v=(\d+) g=([\d.]+) seg=(\d+) w=(\d+) auth=(-?\d+) Rref=(-?\d+)", ln)
        if m:
            rows.append([float(x) for x in m.groups()])
    if not rows:
        continue
    c = [r for r in rows if r[7] < 0.98 * 1024 and 0 < r[8] < RMAX and r[4] >= 1.0]
    a = sorted(r[7] ** 2 / r[8] for r in c)
    if not a:
        print(f, "no corners"); continue
    pc = lambda p: a[min(len(a) - 1, int(p * len(a)))]
    gated = sum(1 for r in rows if r[7] < 0.98 * 1024)
    print(f"{f.split(tag)[1][2:7]:6s} spans {len(rows):5d} gated {100*gated/len(rows):3.0f}% corners {len(c):4d} "
          f"a p25/50/75 {pc(.25):5.1f} {pc(.5):5.1f} {pc(.75):5.1f} -> RREF@p50 {1048576/pc(.5):7.0f} @p25 {1048576/pc(.25):7.0f} "
          f"| mean auth {S.mean(r[7] for r in rows):4.0f} mean line v {S.mean(r[3] for r in rows):4.0f}")
