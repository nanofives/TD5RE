"""[round F FD] Nothing stands above a shortcut's dirt road.

usage: py -3.12 verify/sc_dirt_audit.py <levelDir> [--tol 8] [--clear 1200] [--verbose]

For every SHORTCUT fork (NETWORK.JSON kind 6) the dirt surface is the corridor's BRANCHROAD triangles
on the corridor's dominant page (MESHTAG kind 3, entries cbase/4 .. (cbase+L)/4). Each dirt triangle
is sampled on a barycentric grid and every other triangle of the level that covers a sample (any
MESHTAG kind but BRANCHROAD) is compared with the dirt height there. A sample where another triangle
rises more than --tol units above the dirt is a hit: terrain, skirt, gore, city ground, a wall,
anything that buries the dirt or stands on it. A TUNNEL, GANTRY or DECK part --clear (1200) or more
above the dirt is a roof the car drives under: printed as a NOTE, not a hit (seed 24's STAGE gantry
beam at the rejoin spans the dirt 2600 up, its leg stands beside it).

Prints one FAIL line per (fork, kind) with hits, the worst height, the span range of the dirt entries
hit and one world example; "OK fork ..." when the fork is clean. Exit code = number of FAIL lines.
"""
import collections
import json
import os
import struct
import sys

import numpy as np

KINDS = ["OTHER", "SKIRT", "ROAD", "BRANCHROAD", "TUNNEL", "GANTRY", "ENDWALL", "DECK", "WATER", "COAST",
         "DECAL", "CITY", "BLOCK", "CROSS", "FLORA", "PARKTREE", "TERRAIN", "BUILDING", "PROP", "RAIL",
         "BRANCHSIDE", "ISLAND", "DIVIDED"]
BRANCHROAD = 3
OVERHEAD = {4, 5, 7}   # TUNNEL, GANTRY, DECK: a car drives UNDER these when they clear the dirt
CLEAR = 1200.0         # an overhead part this far above the dirt is a roof, not a bump (--clear)
SUB = 6          # barycentric grid per dirt triangle: (SUB+1)(SUB+2)/2 samples
CELL = 1024.0    # bucket size for the point lookup


def load(level):
    b = open(os.path.join(level, "MODELS.DAT"), "rb").read()
    t = open(os.path.join(level, "MESHTAG.BIN"), "rb").read()
    stride = struct.unpack_from("<5I", t, 0)[4]
    tags = t[20:]
    return b, tags, stride


def entry_tris(b, tags, stride, e):
    """yield (mesh index, kind, page, tris[n,3,3]) for one MODELS.DAT entry"""
    eoff, es = struct.unpack_from("<II", b, 4 + e * 8)
    if es < 4:
        return
    (nm,) = struct.unpack_from("<I", b, eoff)
    for i in range(nm):
        k = tags[e * stride + i] if e * stride + i < len(tags) else 255
        (mo,) = struct.unpack_from("<I", b, eoff + 4 + i * 4)
        m = eoff + mo
        ncmd, nv = struct.unpack_from("<II", b, m + 4)
        co, vo = struct.unpack_from("<II", b, m + 0x2C)
        if nv == 0 or nv > 200000:
            continue
        vt = np.frombuffer(b, dtype="<f4", count=nv * 11, offset=m + vo).reshape(nv, 11)[:, :3].astype(np.float64)
        at = 0
        for c in range(ncmd):
            _d, page, _z, tri, quad, _z2 = struct.unpack_from("<HHIHHI", b, m + co + c * 16)
            out = []
            if tri:
                ix = at + np.arange(tri * 3)
                if ix[-1] < nv:
                    out.append(vt[ix].reshape(tri, 3, 3))
            at += tri * 3
            if quad:
                ix = at + np.arange(quad * 4)
                if ix[-1] < nv:
                    q = vt[ix].reshape(quad, 4, 3)
                    out.append(q[:, [0, 1, 2], :])
                    out.append(q[:, [0, 2, 3], :])
            at += quad * 4
            for o in out:
                yield i, k, page, o


def bary_grid():
    w = []
    for a in range(SUB + 1):
        for c in range(SUB + 1 - a):
            l1 = (a + 1.0 / 3) / (SUB + 1)
            l2 = (c + 1.0 / 3) / (SUB + 1)
            w.append((l1, l2, 1.0 - l1 - l2))
    return np.array(w)


def heights_at(T, px, pz):
    """T: one triangle [3,3]; px,pz: arrays. Returns heights (nan outside)."""
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = T
    d = (bz - cz) * (ax - cx) + (cx - bx) * (az - cz)
    if abs(d) < 1e-9:
        return np.full(px.shape, np.nan)
    l1 = ((bz - cz) * (px - cx) + (cx - bx) * (pz - cz)) / d
    l2 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) / d
    l3 = 1.0 - l1 - l2
    h = l1 * ay + l2 * by + l3 * cy
    h[(l1 < -1e-6) | (l2 < -1e-6) | (l3 < -1e-6)] = np.nan
    return h


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    tol = 8.0
    if "--tol" in sys.argv:
        tol = float(sys.argv[sys.argv.index("--tol") + 1])
        args = [a for a in args if a != sys.argv[sys.argv.index("--tol") + 1]]
    clear = CLEAR
    if "--clear" in sys.argv:
        clear = float(sys.argv[sys.argv.index("--clear") + 1])
        args = [a for a in args if a != sys.argv[sys.argv.index("--clear") + 1]]
    verbose = "--verbose" in sys.argv
    level = args[0]
    net = json.load(open(os.path.join(level, "NETWORK.JSON"), encoding="utf-8"))
    forks = [f for f in net.get("forks", []) if f.get("kind") == 6]
    if not forks:
        print("no shortcut")
        return 0
    b, tags, stride = load(level)
    (nent,) = struct.unpack_from("<I", b, 0)
    W = bary_grid()

    # every non-dirt triangle once, with its entry
    allt = []  # (entry, kind, tris)
    for e in range(nent):
        for _i, k, _pg, tr in entry_tris(b, tags, stride, e):
            if k != BRANCHROAD:
                allt.append((e, k, tr))

    nfail = 0
    for f in forks:
        cb, L = f["cbase"], f["L"]
        e0, e1 = cb // 4, min((cb + L) // 4, nent - 1)
        dirt = []   # (entry, page, tris)
        for e in range(e0, e1 + 1):
            for _i, k, pg, tr in entry_tris(b, tags, stride, e):
                if k == BRANCHROAD:
                    dirt.append((e, pg, tr))
        if not dirt:
            print("FAIL fork F=%d: no dirt triangles in entries %d..%d" % (f["F"], e0, e1))
            nfail += 1
            continue
        pc = collections.Counter()
        for e, pg, tr in dirt:
            pc[pg] += len(tr)
        dpage = pc.most_common(1)[0][0]
        P, H, E = [], [], []
        for e, pg, tr in dirt:
            if pg != dpage:
                continue
            pts = np.einsum("wk,tkc->twc", W, tr).reshape(-1, 3)
            P.append(pts)
            E.append(np.full(len(pts), e))
        P = np.concatenate(P)
        E = np.concatenate(E)
        px, py, pz = P[:, 0], P[:, 1], P[:, 2]
        x0, x1, z0, z1 = px.min(), px.max(), pz.min(), pz.max()
        cell = collections.defaultdict(list)
        cx = np.floor(px / CELL).astype(int)
        cz = np.floor(pz / CELL).astype(int)
        for n, key in enumerate(zip(cx.tolist(), cz.tolist())):
            cell[key].append(n)
        cell = {k: np.array(v) for k, v in cell.items()}
        worst = {}   # kind -> [hits, max dy, example, entries]
        above = {}   # overhead kind -> [samples, lowest clearance]: a roof over the dirt, reported, not failed
        for e, k, tr in allt:
            mnx, mxx = tr[:, :, 0].min(axis=1), tr[:, :, 0].max(axis=1)
            mnz, mxz = tr[:, :, 2].min(axis=1), tr[:, :, 2].max(axis=1)
            sel = np.nonzero((mxx >= x0) & (mnx <= x1) & (mxz >= z0) & (mnz <= z1))[0]
            for t in sel:
                ks = []
                for gx in range(int(np.floor(mnx[t] / CELL)), int(np.floor(mxx[t] / CELL)) + 1):
                    for gz in range(int(np.floor(mnz[t] / CELL)), int(np.floor(mxz[t] / CELL)) + 1):
                        v = cell.get((gx, gz))
                        if v is not None:
                            ks.append(v)
                if not ks:
                    continue
                ix = np.concatenate(ks)
                h = heights_at(tr[t], px[ix], pz[ix])
                dy = h - py[ix]
                if k in OVERHEAD:
                    over = np.nonzero(dy >= clear)[0]
                    if len(over):
                        o = above.setdefault(k, [0, 1e9])
                        o[0] += len(over)
                        o[1] = min(o[1], float(dy[over].min()))
                    bad = np.nonzero((dy > tol) & (dy < clear))[0]
                else:
                    bad = np.nonzero(dy > tol)[0]
                if len(bad) == 0:
                    continue
                w = worst.setdefault(k, [0, -1e9, None, set(), set()])
                w[0] += len(bad)
                j = bad[np.argmax(dy[bad])]
                if dy[j] > w[1]:
                    w[1] = float(dy[j])
                    n = ix[j]
                    w[2] = (round(px[n]), round(py[n]), round(pz[n]), e * 4)
                w[3].update((E[ix[bad]] * 4).tolist())
                w[4].add(e * 4)
        name = "fork F=%d R=%d corridor %d..%d (dirt page %d, %d samples)" % (f["F"], f["R"], cb, cb + L, dpage, len(P))
        for k, (n, lo) in sorted(above.items()):
            print("NOTE %s: %s over the dirt at %d samples, lowest %.0f above it (clears %.0f)"
                  % (name, KINDS[k], n, lo, clear))
        if not worst:
            print("OK %s" % name)
            continue
        for k, (n, mdy, ex, ents, owners) in sorted(worst.items(), key=lambda kv: -kv[1][1]):
            kn = KINDS[k] if k < len(KINDS) else str(k)
            print("FAIL %s: %s above the dirt at %d samples, max +%.0f, dirt spans %d..%d, at (%d,%d,%d) mesh entry span %d%s"
                  % (name, kn, n, mdy, min(ents), max(ents) + 3, ex[0], ex[1], ex[2], ex[3],
                     (" owners %s" % sorted(owners)[:12]) if verbose else ""))
            nfail += 1
    return nfail


if __name__ == "__main__":
    sys.exit(main())
