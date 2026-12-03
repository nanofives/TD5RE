#!/usr/bin/env python3
"""fe_prefab_fill_render.py -- round F FE feature 2: before / after renders of the set pieces the AUTHORED FILLS
(re/tools/tg_prefab_fill.py -> td5_tg_prefab_fill_data.h) complete.

  py -3.14 verify/fe_prefab_fill_render.py [--only lm00,lm02,lm17] [--out log]

Per piece one PNG, log/fe_fill_<lmNN>.png: top row BEFORE (shipped + J7 closing quads), bottom row AFTER (+ the
fills in ORANGE); three views each; red = the parking rule's dangling wall ends (verify/r1015c_prefab_audit.py).
Needs matplotlib (py -3.14 has it on this PC).
"""
import argparse, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "re", "tools"))
sys.path.insert(0, HERE)
import tg_prefab_fill as F            # noqa: E402
import r1015c_prefab_audit as A       # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    ap.add_argument("--out", default=os.path.join(ROOT, "log"))
    a = ap.parse_args()
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from mpl_toolkits.mplot3d.art3d import Poly3DCollection
    pfs = F.parse(F.DATA_H)
    cq, cidx = F.close_quads()
    U = A.U
    for i, pf in enumerate(pfs):
        short = pf["name"].split(".")[-1]
        if a.only and short not in a.only.split(","):
            continue
        if not a.only and i not in F.PARKED:
            continue
        extra = cq[cidx[i][0]:cidx[i][0] + cidx[i][1]] if i < len(cidx) else []
        _s, added, before, after, st = F.choose(pf, extra, 0.33)
        if not added:
            continue
        base = pf["faces"] + extra
        fig = plt.figure(figsize=(15, 9))
        for row, (faces, verdict) in enumerate(((base, before), (base + added, after))):
            fl = [(f["page"], f["p"]) for f in faces]
            ymin = min(p[1] for f in faces for p in f["p"])
            _n, _d, _dh, wf = A.wall_closure(fl, ymin)
            for k, (el, az) in enumerate(((22, 35), (22, 215), (70, 120))):
                ax = fig.add_subplot(2, 3, row * 3 + k + 1, projection="3d")
                polys = [[(p[0] / U, p[2] / U, p[1] / U) for p in f["p"]] for f in faces]
                cols = [("#ff8c00" if f.get("src") == "fill" else plt.cm.tab20((f["page"] % 20) / 20.0)) for f in faces]
                ax.add_collection3d(Poly3DCollection(polys, facecolors=cols, edgecolors="#00000040", linewidths=0.3, alpha=0.92))
                for (e, y0, h) in wf:
                    ax.plot([e[0] / U, e[0] / U], [e[1] / U, e[1] / U], [y0 / U, (y0 + h) / U], color="red", lw=2.5)
                xs = [p[0] / U for f in base for p in f["p"]]
                zs = [p[2] / U for f in base for p in f["p"]]
                ys = [p[1] / U for f in base for p in f["p"]]
                span = max(max(xs) - min(xs), max(zs) - min(zs), max(ys) - min(ys))
                cx, cz, cy = (max(xs) + min(xs)) / 2, (max(zs) + min(zs)) / 2, (max(ys) + min(ys)) / 2
                ax.set_xlim(cx - span / 2, cx + span / 2)
                ax.set_ylim(cz - span / 2, cz + span / 2)
                ax.set_zlim(cy - span / 2, cy + span / 2)
                ax.view_init(elev=el, azim=az)
                ax.set_title("%s %s: %d tall free ends, %.1f m dangling, %s%s" % (
                    pf["name"], "BEFORE" if row == 0 else "AFTER", verdict[0], verdict[1], verdict[2],
                    "" if row == 0 else " (+%d fill faces, orange)" % len(added)), fontsize=8)
        path = os.path.join(a.out, "fe_fill_%s.png" % short)
        fig.tight_layout()
        fig.savefig(path, dpi=72)
        plt.close(fig)
        print("[render] %s %s -> %s" % (pf["name"], " ".join("%s(%.0f,%.0f)" % T for T, _s in st), path), flush=True)


if __name__ == "__main__":
    main()
