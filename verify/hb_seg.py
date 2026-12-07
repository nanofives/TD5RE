"""hb_seg.py -- round H HB: where along the race does arm B lose time to arm A (10-span milestone segments).
    py -3.12 -I verify/hb_seg.py <atagprefix> <btagprefix> <cfg> [tr]   e.g. hb0A hb0B 26 0
Per 10-span segment k (progress from launch): mean over slots and seeds of (B ticks - A ticks) spent in that segment;
prints the worst 12 segments with the track span they start at (launch span + 10k, from the first slot's launch) and
the cumulative loss. Read-only over verify/out/zc result.json files."""
import json, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zc_smart_line as Z
a, b, cfg = sys.argv[1], sys.argv[2], sys.argv[3]
trs = [sys.argv[4]] if len(sys.argv) > 4 else ["0", "3"]
acc = {}
for sd in ("d", "11", "22"):
    for tr in trs:
        n = f"t{cfg}_tr{tr}_d1"
        A = Z.load(f"{a}_{sd}").get(n); B = Z.load(f"{b}_{sd}").get(n)
        if not A or not B: continue
        for s in range(6):
            ma = A["mile"].get(str(s), []); mb = B["mile"].get(str(s), [])
            k = min(len(ma), len(mb))
            for i in range(1, k):
                acc.setdefault(i, []).append((mb[i] - mb[i-1]) - (ma[i] - ma[i-1]))
segs = sorted(((sum(v)/len(v), i) for i, v in acc.items() if len(v) >= 4), reverse=True)
tot = sum(sum(v)/len(v) for v in acc.values() if len(v) >= 4)
print(f"cfg {cfg} tr {trs}: total mean loss {tot:.0f} ticks over {len(acc)} segments; worst:")
for d, i in segs[:12]:
    print(f"  progress {10*(i-1):5d}-{10*i:5d}: +{d:.1f} ticks")
print("best:", ", ".join(f"{10*(i-1)}:{d:.1f}" for d, i in segs[-5:]))
