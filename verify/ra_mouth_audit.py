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
[round I IC item 5] Then the ISLAND COVER check: inside each ring's outline (main inner edge out, corridor inner edge
back) the highest up-facing surface must be the island (or the road / paint over its edge); a ring whose outline is
more than --island-max (2%) something else (WATER, ground, nothing) is a FAIL line (seed 2019: the over-water audit had
deleted the island over a bridge's side water plane, a lake inside the ring). --no-island skips it.
Exit 1 on any FAIL; "ra_mouth_audit: N roundabout(s), M hole(s), A m2, K open island(s)" last.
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
    ap.add_argument("--no-island", action="store_true", help="[round I IC] skip the island-cover check")
    ap.add_argument("--island-step", type=float, default=300.0)
    ap.add_argument("--island-max", type=float, default=0.02, help="largest open fraction of the island outline")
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
    # [round I IC item 5] ISLAND COVER: inside the island outline (the main half's inner edge out, the corridor's back)
    # the highest up-facing surface must be the island (or the road over its edge), not WATER and not nothing. A bridge's
    # side water plane reached under seed 2019's ring and the over-water audit deleted the island pieces over it: a
    # lake inside the ring, which the mouth discs above never sampled. One FAIL line per ring with its open area.
    isl_fail = 0
    if not a.no_island:
        for F, rows in sorted(outl.items()):
            rr = sorted(rows)
            poly = [(rows[k][0], rows[k][1]) for k in rr] + [(rows[k][2], rows[k][3]) for k in reversed(rr)]
            P = np.array(poly)
            gx = np.arange(P[:, 0].min(), P[:, 0].max(), a.island_step); gz = np.arange(P[:, 1].min(), P[:, 1].max(), a.island_step)
            X, Z = np.meshgrid(gx, gz)
            inside = np.zeros(X.shape, bool)
            j = len(P) - 1
            for i in range(len(P)):   # even-odd rule
                xi, zi = P[i]; xj, zj = P[j]
                cond = ((zi > Z) != (zj > Z)) & (X < (xj - xi) * (Z - zi) / ((zj - zi) if zj != zi else 1e-9) + xi)
                inside ^= cond
                j = i
            # stay 600 units inside the outline: the kerbs and road edges are not the island's business
            if not inside.any():
                continue
            H = np.full(X.shape, -1e30); K = np.full(X.shape, -1, int)
            bx0, bx1, bz0, bz1 = X.min(), X.max(), Z.min(), Z.max()
            for e in range(nent):
                for _i, k, _page, tris in entry_tris(b, tags, stride, e):
                    if tris.size == 0: continue
                    u = tris[:, 1, :] - tris[:, 0, :]; v = tris[:, 2, :] - tris[:, 0, :]
                    nn = np.cross(u, v); ln = np.linalg.norm(nn, axis=1)
                    up = (ln > 1e-9) & (np.abs(nn[:, 1]) >= 0.3 * np.maximum(ln, 1e-9))
                    if not up.any(): continue
                    T = tris[up]
                    tx0 = T[:, :, 0].min(1); tx1 = T[:, :, 0].max(1); tz0 = T[:, :, 2].min(1); tz1 = T[:, :, 2].max(1)
                    sel = (tx1 >= bx0) & (tx0 <= bx1) & (tz1 >= bz0) & (tz0 <= bz1)
                    for t, xa, xb, za, zb in zip(T[sel], tx0[sel], tx1[sel], tz0[sel], tz1[sel]):
                        i0 = max(0, int(np.floor((za - gz[0]) / a.island_step))); i1 = min(X.shape[0] - 1, int(np.ceil((zb - gz[0]) / a.island_step)))
                        j0 = max(0, int(np.floor((xa - gx[0]) / a.island_step))); j1 = min(X.shape[1] - 1, int(np.ceil((xb - gx[0]) / a.island_step)))
                        if i1 < i0 or j1 < j0: continue
                        px = X[i0:i1 + 1, j0:j1 + 1]; pz = Z[i0:i1 + 1, j0:j1 + 1]
                        (ax, ay, az), (bx_, by, bz_), (cx, cy, cz) = t
                        d = (bz_ - cz) * (ax - cx) + (cx - bx_) * (az - cz)
                        if abs(d) < 1e-9: continue
                        l1 = ((bz_ - cz) * (px - cx) + (cx - bx_) * (pz - cz)) / d
                        l2 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) / d
                        l3 = 1.0 - l1 - l2
                        ins = (l1 >= -1e-4) & (l2 >= -1e-4) & (l3 >= -1e-4)
                        hy = l1 * ay + l2 * by + l3 * cy
                        hh = H[i0:i1 + 1, j0:j1 + 1]; kk = K[i0:i1 + 1, j0:j1 + 1]
                        m = ins & (hy > hh); hh[m] = hy[m]; kk[m] = k
            ISL, ROAD = KINDS.index("ISLAND"), KINDS.index("ROAD")
            bad = inside & (K != ISL) & (K != ROAD) & (K != KINDS.index("BRANCHROAD")) & (K != KINDS.index("DECAL"))
            n_in, n_bad = int(inside.sum()), int(bad.sum())
            area = n_bad * (a.island_step / UPM) ** 2
            kinds = {}
            for kv in K[bad]:
                nm = KINDS[kv] if 0 <= kv < len(KINDS) else ("none" if kv < 0 else str(kv))
                kinds[nm] = kinds.get(nm, 0) + 1
            frac = n_bad / max(1, n_in)
            if frac > a.island_max:
                print("FAIL roundabout F=%d: island open on %.0f%% of its outline (%.0f m2; top surface %s)"
                      % (F, 100.0 * frac, area, ", ".join("%s %d" % kv for kv in sorted(kinds.items(), key=lambda x: -x[1]))))
                isl_fail += 1
            else:
                print("OK roundabout F=%d: island covers %.1f%% of its outline (%d samples)" % (F, 100.0 * (1 - frac), n_in))
    print("ra_mouth_audit: %d roundabout(s), %d hole(s), %.1f m2, %d open island(s)" % (len(pts), fails, tot_area, isl_fail))
    return 1 if (fails or isl_fail) else 0


if __name__ == "__main__":
    sys.exit(main())
