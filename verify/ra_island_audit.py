#!/usr/bin/env python3
"""[round F FD feature 4] ROUNDABOUT ISLAND AUDIT: no foreign mesh inside a roundabout island.

Reads the islands from the build's race.log: the island's outline ("[ROUNDABOUT] outline F=.. row k: mx mz cx cz", the
two inner edges row by row, built into a polygon) or, for an older log, its circle ("island of F=..: centre X Z radius R"),
and every mesh of
MODELS.DAT with its MESHTAG.BIN kind. FAIL for each mesh of any kind other than ISLAND (the island's top, kerb, fill,
monument, trees), SKIRT and TERRAIN (ground laid under the raised island) with a vertex more than TOL inside an island
radius: an arm mouth, give-way paint, a deck, a parapet, a rail, a gantry, city dressing or a tree band standing in the
island. WATER / COAST planes are exempt too: a bridge's water plane is a wide flat quad at water level, under the
island (seed 1031, spans 808-812), not something standing in it.

    py -3.12 verify/ra_island_audit.py <level dir> <race.log> [--tol 1500]
Exit 1 and one "FAIL ..." line per offending mesh; "ra_island_audit: N island(s), M fail(s)" last.
"""
import argparse, math, re, struct, sys

KINDS = ["OTHER", "SKIRT", "ROAD", "BRANCHROAD", "TUNNEL", "GANTRY", "ENDWALL", "DECK", "WATER", "COAST", "DECAL",
         "CITY", "BLOCK", "CROSS", "FLORA", "PARKTREE", "TERRAIN", "BUILDING", "PROP", "RAIL", "BRANCHSIDE", "ISLAND"]
ALLOWED = {"ISLAND", "SKIRT", "TERRAIN", "WATER", "COAST"}   # the island itself, and ground / water planes under it


def depth_in_poly(px, pz, poly):
    """distance from (px, pz) to the outline when the point is inside the polygon, else 0"""
    inside = False
    n = len(poly)
    for i in range(n):
        (ax, az), (bx, bz) = poly[i], poly[(i + 1) % n]
        if (az > pz) != (bz > pz) and px < (bx - ax) * (pz - az) / ((bz - az) or 1e-9) + ax:
            inside = not inside
    if not inside: return 0.0
    best = 1e30
    for i in range(n):
        (ax, az), (bx, bz) = poly[i], poly[(i + 1) % n]
        dx, dz = bx - ax, bz - az
        L = dx * dx + dz * dz
        t = 0.0 if L == 0 else max(0.0, min(1.0, ((px - ax) * dx + (pz - az) * dz) / L))
        d = math.hypot(px - (ax + t * dx), pz - (az + t * dz))
        if d < best: best = d
    return best


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("level"); ap.add_argument("log"); ap.add_argument("--tol", type=float, default=1500.0)
    a = ap.parse_args()
    isl = {}
    outl = {}
    for line in open(a.log, encoding="utf-8", errors="replace"):
        m = re.search(r"island of F=(\d+): centre (-?\d+) (-?\d+) radius (\d+)", line)
        if m: isl[int(m.group(1))] = (float(m.group(2)), float(m.group(3)), float(m.group(4)))
        m = re.search(r"outline F=(\d+) row (\d+): (-?\d+) (-?\d+) (-?\d+) (-?\d+)", line)
        if m:
            v = [float(x) for x in m.groups()[2:]]
            outl.setdefault(int(m.group(1)), {})[int(m.group(2))] = ((v[0], v[1]), (v[2], v[3]))
    # [feature 4 follow-up] the island's real outline: main inner edges forward, corridor inner edges back
    polys = {}
    for F, rows in outl.items():
        rr = sorted(rows)
        if len(rr) >= 3:
            polys[F] = [rows[r][0] for r in rr] + [rows[r][1] for r in reversed(rr)]
    b = open(a.level + "/MODELS.DAT", "rb").read()
    t = open(a.level + "/MESHTAG.BIN", "rb").read()
    stride = struct.unpack_from("<5I", t, 0)[4]; tags = t[20:]
    (nent,) = struct.unpack_from("<I", b, 0)
    fails = 0
    for e in range(nent):
        eoff, es = struct.unpack_from("<II", b, 4 + e * 8)
        if es < 4: continue
        (nm,) = struct.unpack_from("<I", b, eoff)
        for i in range(nm):
            idx = e * stride + i
            k = tags[idx] if idx < len(tags) else 255
            kn = KINDS[k] if k < len(KINDS) else str(k)
            if kn in ALLOWED: continue
            (mo,) = struct.unpack_from("<I", b, eoff + 4 + i * 4); m = eoff + mo
            ncmd, nv = struct.unpack_from("<II", b, m + 4); co, vo = struct.unpack_from("<II", b, m + 0x2C)
            if nv == 0 or nv > 20000: continue
            for F, (cx, cz, r) in isl.items():
                inside = 0.0
                poly = polys.get(F)
                for v in range(nv):
                    x, _y, z = struct.unpack_from("<3f", b, m + vo + v * 44)
                    d = depth_in_poly(x, z, poly) if poly else r - math.hypot(x - cx, z - cz)
                    if d > inside: inside = d
                if inside > a.tol:
                    pages = sorted(set(struct.unpack_from("<HHIHHI", b, m + co + q * 16)[1] for q in range(ncmd)))
                    print("FAIL island F=%d: %s mesh (entry span %d, pages %s) reaches %.0f inside the island" %
                          (F, kn, e * 4, pages, inside))
                    fails += 1
    print("ra_island_audit: %d island(s), %d fail(s)" % (len(isl), fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
