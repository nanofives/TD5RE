"""ha_geo.py -- round H HA: print the cross-section of strip spans (offline, from the editable strip.json).

    py -3.12 -I verify/ha_geo.py re/assets/levels/level020/stripb.json 684 695 [more lo hi ...]

Per span: type, lane count, links, the near row's lane boundary positions along the row (0 = left vertex) and the
height of each boundary relative to the left one. A span's cross-section is vertices lvi .. lvi+lanes (the near row)."""
import json, math, sys


def main():
    obj = json.load(open(sys.argv[1], encoding="utf-8"))
    spans, vt = obj["spans"], obj["vertices"]
    ring = int(obj["header"][1])
    print(f"ring={ring} total={len(spans)}")
    args = [int(x) for x in sys.argv[2:]]
    for lo, hi in zip(args[0::2], args[1::2]):
        for s in range(lo, hi + 1):
            sp = spans[s]
            ty, surf, _res, packed, lvi, rvi, fwd, bwd, ox, oy, oz = sp[:11]
            lc = packed & 15
            row = [vt[lvi + i] for i in range(lc + 1)]
            far = [vt[rvi + i] for i in range(lc + 1)] if rvi + lc < len(vt) else row
            x0, y0, z0 = row[0]
            pos = [round(math.hypot(v[0] - x0, v[2] - z0)) for v in row]
            hs = [v[1] - y0 for v in row]
            fx0, fy0, fz0 = far[0]
            fpos = [round(math.hypot(v[0] - fx0, v[2] - fz0)) for v in far]
            ln = round(math.hypot((far[0][0] + far[-1][0] - row[0][0] - row[-1][0]) / 2,
                                  (far[0][2] + far[-1][2] - row[0][2] - row[-1][2]) / 2))
            print(f"{s:5d} ty={ty:2d} lanes={lc} fwd={fwd:5d} bwd={bwd:5d} w={pos[-1]:6d} farw={fpos[-1]:6d} len={ln:5d} "
                  f"org=({ox},{oy},{oz}) y0={y0} | near {pos} h {hs}")
        print()


if __name__ == "__main__":
    main()
