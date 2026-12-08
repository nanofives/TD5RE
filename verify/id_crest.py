"""id_crest.py -- round I ID item 1: the vertical profile of a strip, offline (the editable strip json).

    py -3.12 -I verify/id_crest.py <strip.json> lo hi [lo hi ...] [--g 7.42] [--k 1]

Per span: centre height of the near row (world), the slope to the next span, the slope change at the span (kink,
positive = the road falls away = a crest), the 3-point vertical curvature over +-k spans, and the lift-off speed
v = sqrt(g / kappa) in u/t (g = gravity 1900/256 u/t^2 at normal difficulty). Follows the forward link of a type-10
span and the plain +1 elsewhere (a corridor is printed in raw order)."""
import json, math, sys


def main():
    a = sys.argv[1:]
    g = 1900 / 256.0; k = 1
    if "--g" in a: i = a.index("--g"); g = float(a[i + 1]); del a[i:i + 2]
    if "--k" in a: i = a.index("--k"); k = int(a[i + 1]); del a[i:i + 2]
    obj = json.load(open(a[0], encoding="utf-8"))
    spans, vt = obj["spans"], obj["vertices"]
    ring = int(obj["header"][1])

    def centre(s):
        ty, surf, _r, packed, lvi, rvi, fwd, bwd, ox, oy, oz = spans[s][:11]
        n = packed & 15
        x = (vt[lvi][0] + vt[lvi + n][0]) / 2 + ox
        y = (vt[lvi][1] + vt[lvi + n][1]) / 2 + oy
        z = (vt[lvi][2] + vt[lvi + n][2]) / 2 + oz
        return x, y, z

    def nxt(s):
        if spans[s][0] == 10: return spans[s][6]
        if s + 1 == ring: return 0
        return s + 1 if s + 1 < len(spans) else s

    def prv(s):
        if spans[s][0] == 9: return spans[s][7]
        return s - 1 if s > 0 else s

    print(f"ring={ring} total={len(spans)} g={g:.2f}")
    args = [int(x) for x in a[1:]]
    for lo, hi in zip(args[0::2], args[1::2]):
        for s in range(lo, hi + 1):
            p = s; n = s
            for _ in range(k): p = prv(p); n = nxt(n)
            a0, b0, c0 = centre(p), centre(s), centre(n)
            d1 = math.hypot(b0[0] - a0[0], b0[2] - a0[2]); d2 = math.hypot(c0[0] - b0[0], c0[2] - b0[2])
            if d1 < 1 or d2 < 1: continue
            s1 = (b0[1] - a0[1]) / d1; s2 = (c0[1] - b0[1]) / d2
            kink = s1 - s2                         # > 0: the road falls away (y up)
            kap = kink / (0.5 * (d1 + d2))
            v = math.sqrt(g / kap) if kap > 1e-9 else 9999
            print(f"{s:5d} ty={spans[s][0]:2d} y={b0[1]:8.0f} slope_in={s1:+.3f} slope_out={s2:+.3f} kink={kink:+.4f} "
                  f"len={d2:6.0f} v_lift={v:6.0f}{'  <-- CREST' if v < 600 else ''}")
        print()


if __name__ == "__main__":
    main()
