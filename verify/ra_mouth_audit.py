#!/usr/bin/env python3
"""[round H HE item 2] ROUNDABOUT MOUTH GROUND AUDIT: no hole in the ground around a roundabout's two mouths.

A hole is a spot where NOTHING facing up is drawn (no road, ground, skirt, gore, pavement, island, roof): from the road
you look through it at the sky dome below the horizon, a black / dark wedge (round H HD, seed 99991, F=977).

Reads the roundabouts from the build's race.log ("[ROUNDABOUT] outline F=.. row k: mx mz cx cz", the main and the
corridor inner edges per row; row 0 and the last row are the two mouths) and every triangle of MODELS.DAT. Samples a
square grid (--step, default 150 units) within --rad (default 9000 units, ~22 m) of each mouth point, and of every
outline row's midpoint, and keeps the samples no up-facing triangle (|normal y| >= 0.3) covers. Holes are clustered
(8-neighbour); a cluster of at least --min samples (default 6, ~0.8 m2 at the default step) is a FAIL line with its
area and centre.

    py -3.12 verify/ra_mouth_audit.py <level dir> <race.log> [--rad 9000] [--step 150] [--min 6]
Exit 1 on any FAIL; "ra_mouth_audit: N roundabout(s), M hole(s), A m2" last.
"""
import argparse, os, re, struct, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sc_dirt_audit import load, entry_tris   # noqa: E402

KINDS = ["OTHER", "SKIRT", "ROAD", "BRANCHROAD", "TUNNEL", "GANTRY", "ENDWALL", "DECK", "WATER", "COAST", "DECAL",
         "CITY", "BLOCK", "CROSS", "FLORA", "PARKTREE", "TERRAIN", "BUILDING", "PROP", "RAIL", "BRANCHSIDE", "ISLAND",
         "DIVIDED"]
UPM = 411.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("level"); ap.add_argument("log")
    ap.add_argument("--rad", type=float, default=9000.0)
    ap.add_argument("--step", type=float, default=150.0)
    ap.add_argument("--min", type=int, default=6)
    ap.add_argument("--dump", default="", help="write the hole samples as x z lines to this file")
    a = ap.parse_args()
    outl = {}
    for line in open(a.log, encoding="utf-8", errors="replace"):
        m = re.search(r"outline F=(\d+) row (\d+): (-?\d+) (-?\d+) (-?\d+) (-?\d+)", line)
        if m:
            v = [float(x) for x in m.groups()[2:]]
            outl.setdefault(int(m.group(1)), {})[int(m.group(2))] = (v[0], v[1], v[2], v[3])
    if not outl:
        print("ra_mouth_audit: 0 roundabout(s), 0 hole(s), 0.0 m2")
        return 0
    # sample points: a grid over the union of discs around each mouth (row 0, last row) and each row midpoint
    pts, owner = [], []
    for F, rows in sorted(outl.items()):
        rr = sorted(rows)
        centres = []
        for k in (rr[0], rr[-1]):
            mx, mz, cx, cz = rows[k]
            centres.append(((mx + cx) * 0.5, (mz + cz) * 0.5))
        for k in rr:
            mx, mz, cx, cz = rows[k]
            centres.append(((mx + cx) * 0.5, (mz + cz) * 0.5))
        x0 = min(c[0] for c in centres) - a.rad; x1 = max(c[0] for c in centres) + a.rad
        z0 = min(c[1] for c in centres) - a.rad; z1 = max(c[1] for c in centres) + a.rad
        gx = np.arange(x0, x1, a.step); gz = np.arange(z0, z1, a.step)
        X, Z = np.meshgrid(gx, gz)
        keep = np.zeros(X.shape, bool)
        for (cx, cz) in centres:
            keep |= (X - cx) ** 2 + (Z - cz) ** 2 <= a.rad * a.rad
        pts.append((F, X, Z, keep))
    # coverage
    if not os.path.exists(os.path.join(a.level, "MODELS.DAT")):
        print("ra_mouth_audit: no MODELS.DAT (scenery rolled off), 0 hole(s), 0.0 m2")
        return 0
    b, tags, stride = load(a.level)
    (nent,) = struct.unpack_from("<I", b, 0)
    cov = [np.zeros(p[1].shape, bool) for p in pts]
    boxes = [(p[1].min(), p[1].max(), p[2].min(), p[2].max()) for p in pts]
    for e in range(nent):
        for _i, k, _page, tris in entry_tris(b, tags, stride, e):
            if tris.size == 0: continue
            u = tris[:, 1, :] - tris[:, 0, :]; v = tris[:, 2, :] - tris[:, 0, :]
            n = np.cross(u, v); ln = np.linalg.norm(n, axis=1)
            up = (ln > 1e-9) & (np.abs(n[:, 1]) >= 0.3 * np.maximum(ln, 1e-9))
            if not up.any(): continue
            T = tris[up]
            tx0 = T[:, :, 0].min(1); tx1 = T[:, :, 0].max(1); tz0 = T[:, :, 2].min(1); tz1 = T[:, :, 2].max(1)
            for pi, (bx0, bx1, bz0, bz1) in enumerate(boxes):
                sel = (tx1 >= bx0) & (tx0 <= bx1) & (tz1 >= bz0) & (tz0 <= bz1)
                if not sel.any(): continue
                F, X, Z, keep = pts[pi]
                gx0 = X[0, 0]; gz0 = Z[0, 0]
                for t, xa, xb, za, zb in zip(T[sel], tx0[sel], tx1[sel], tz0[sel], tz1[sel]):
                    i0 = max(0, int(np.floor((za - gz0) / a.step))); i1 = min(X.shape[0] - 1, int(np.ceil((zb - gz0) / a.step)))
                    j0 = max(0, int(np.floor((xa - gx0) / a.step))); j1 = min(X.shape[1] - 1, int(np.ceil((xb - gx0) / a.step)))
                    if i1 < i0 or j1 < j0: continue
                    px = X[i0:i1 + 1, j0:j1 + 1]; pz = Z[i0:i1 + 1, j0:j1 + 1]
                    (ax, _, az), (bx_, _, bz_), (cx, _, cz) = t
                    d = (bz_ - cz) * (ax - cx) + (cx - bx_) * (az - cz)
                    if abs(d) < 1e-9: continue
                    l1 = ((bz_ - cz) * (px - cx) + (cx - bx_) * (pz - cz)) / d
                    l2 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) / d
                    l3 = 1.0 - l1 - l2
                    eps = -1e-4
                    inside = (l1 >= eps) & (l2 >= eps) & (l3 >= eps)
                    cov[pi][i0:i1 + 1, j0:j1 + 1] |= inside
    fails = 0; tot_area = 0.0
    dump = open(a.dump, "w") if a.dump else None
    for pi, (F, X, Z, keep) in enumerate(pts):
        hole = keep & ~cov[pi]
        if dump:
            for x, z in zip(X[hole], Z[hole]): dump.write("%d %.0f %.0f\n" % (F, x, z))
        # 8-neighbour clusters
        seen = np.zeros(hole.shape, bool)
        H, W = hole.shape
        for i in range(H):
            for j in range(W):
                if not hole[i, j] or seen[i, j]: continue
                st = [(i, j)]; seen[i, j] = True; cl = []
                while st:
                    y, x = st.pop(); cl.append((y, x))
                    for dy in (-1, 0, 1):
                        for dx in (-1, 0, 1):
                            yy, xx = y + dy, x + dx
                            if 0 <= yy < H and 0 <= xx < W and hole[yy, xx] and not seen[yy, xx]:
                                seen[yy, xx] = True; st.append((yy, xx))
                if len(cl) < a.min: continue
                area = len(cl) * (a.step / UPM) ** 2
                cx = np.mean([X[y, x] for y, x in cl]); cz = np.mean([Z[y, x] for y, x in cl])
                rows = outl[F]
                best = min(rows, key=lambda k: ((rows[k][0] + rows[k][2]) * 0.5 - cx) ** 2 + ((rows[k][1] + rows[k][3]) * 0.5 - cz) ** 2)
                print("FAIL roundabout F=%d: hole of %.1f m2 (%d samples) centred %.0f %.0f, nearest outline row %d of %d"
                      % (F, area, len(cl), cx, cz, best, max(rows)))
                fails += 1; tot_area += area
    if dump: dump.close()
    print("ra_mouth_audit: %d roundabout(s), %d hole(s), %.1f m2" % (len(pts), fails, tot_area))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
