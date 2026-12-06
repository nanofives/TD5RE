#!/usr/bin/env python3
"""[round F FD feature 6] SET-PIECE FOOTPRINT AUDIT: nothing else stands inside a placed set piece.

Reads every placement from race.log ("[PREFAB] span S NAME ... WxD h=H at (x,y,z)") and every mesh of MODELS.DAT
with its MESHTAG.BIN kind. A mesh FAILS when it is not the piece itself and has a vertex inside the piece's core
(a circle of 0.45 x its smaller footprint side around the centre) between 0.5 m over the piece's base and its top:
a tree band, a ridge wall, a facade, a tree card or another building standing through it. Ground kinds (TERRAIN,
SKIRT, WATER, COAST, ROAD, DECAL) are exempt: they lie under it. A floating piece (a balloon) is skipped.
Also FAIL a standing piece with a WATER / COAST surface drawn over its footprint above its base (drowned).

    py -3.12 verify/sp_footprint_audit.py <level dir> <race.log>
Exit 1 and one "FAIL ..." line per offending mesh; "sp_footprint_audit: N piece(s), M fail(s)" last.
"""
import math, re, struct, sys

KINDS = ["OTHER", "SKIRT", "ROAD", "BRANCHROAD", "TUNNEL", "GANTRY", "ENDWALL", "DECK", "WATER", "COAST", "DECAL",
         "CITY", "BLOCK", "CROSS", "FLORA", "PARKTREE", "TERRAIN", "BUILDING", "PROP", "RAIL", "BRANCHSIDE", "ISLAND",
         "DIVIDED"]
GROUND = {"TERRAIN", "SKIRT", "WATER", "COAST", "ROAD", "BRANCHROAD", "DECAL"}
RX = re.compile(r"\[PREFAB\] span +(\d+) +(\S+) +(\d+) verts, \d+ cmds, (\d+)x(\d+) h=(\d+) at \((-?\d+),(-?\d+),(-?\d+)\)")


def main():
    lvl, log = sys.argv[1], sys.argv[2]
    pieces = []
    for line in open(log, encoding="utf-8", errors="replace"):
        m = RX.search(line)
        if m:
            si, nm, nv, fx, fz, h, x, y, z = m.groups()
            pieces.append((int(si), nm, int(nv), float(fx), float(fz), float(h), float(x), float(y), float(z)))
    b = open(lvl + "/MODELS.DAT", "rb").read()
    t = open(lvl + "/MESHTAG.BIN", "rb").read()
    stride = struct.unpack_from("<5I", t, 0)[4]
    tags = t[20:]
    (nent,) = struct.unpack_from("<I", b, 0)
    meshes = []
    meshes_all = []
    for e in range(nent):
        eoff, es = struct.unpack_from("<II", b, 4 + e * 8)
        if es < 4:
            continue
        (nm,) = struct.unpack_from("<I", b, eoff)
        for i in range(nm):
            idx = e * stride + i
            k = tags[idx] if idx < len(tags) else 255
            kn = KINDS[k] if k < len(KINDS) else str(k)
            (mo,) = struct.unpack_from("<I", b, eoff + 4 + i * 4)
            m = eoff + mo
            ncmd, nv = struct.unpack_from("<II", b, m + 4)
            co, vo = struct.unpack_from("<II", b, m + 0x2C)
            if nv == 0 or nv > 20000:
                continue
            pts = [struct.unpack_from("<3f", b, m + vo + v * 44) for v in range(nv)]
            pages = sorted(set(struct.unpack_from("<HHIHHI", b, m + co + q * 16)[1] for q in range(ncmd)))
            meshes_all.append((e * 4, kn, nv, pts, pages))
            meshes.append((e * 4, kn, nv, pts, pages))
    def intri(p, px, pz):
        (ax, az), (bx, bz), (cx, cz) = p
        d1 = (px - bx) * (az - bz) - (ax - bx) * (pz - bz)
        d2 = (px - cx) * (bz - cz) - (bx - cx) * (pz - cz)
        d3 = (px - ax) * (cz - az) - (cx - ax) * (pz - az)
        return not (((d1 < 0) or (d2 < 0) or (d3 < 0)) and ((d1 > 0) or (d2 > 0) or (d3 > 0)))
    fails = 0
    # [round F FD feature 6] UNDER WATER: a water / coast surface drawn over a standing piece's centre or its four
    # half-way points, above its base (a bridge's river plane or a sea plane reaching over low land)
    wq = []
    for ent, kn, mnv, pts, pages in meshes_all:
        if kn not in ("WATER", "COAST"):
            continue
        for q in range(0, len(pts) - 3, 4):
            wq.append(([(pts[q + j][0], pts[q + j][2]) for j in range(4)], max(pts[q + j][1] for j in range(4)), ent))
    for si, nm, nv, fx, fz, h, x, y, z in pieces:
        if nm.startswith("L1.lm"):
            continue
        r = 0.4 * min(fx, fz)
        for px, pz in ((x, z), (x + r, z), (x - r, z), (x, z + r), (x, z - r)):
            hit = [(wy, ent) for poly, wy, ent in wq if wy > y + 200.0 and (intri(poly[:3], px, pz) or intri([poly[0], poly[2], poly[3]], px, pz))]
            if hit:
                print("FAIL %s at span %d: under a water surface at y %.0f (entry span %d), base %.0f" % (nm, si, hit[0][0], hit[0][1], y))
                fails += 1
                break
    for si, nm, nv, fx, fz, h, x, y, z in pieces:
        if nm.startswith("L1.lm"):          # the balloons float
            continue
        r = 0.45 * min(fx, fz)
        # the piece's own mesh: a BUILDING of exactly its vertex count whose vertices centre on it
        for ent, kn, mnv, pts, pages in meshes:
            if kn in GROUND:
                continue
            if kn == "BUILDING" and mnv >= nv:
                cx = sum(p[0] for p in pts) / len(pts)
                cz = sum(p[2] for p in pts) / len(pts)
                if math.hypot(cx - x, cz - z) < 0.5 * max(fx, fz):
                    continue
            hit = [p for p in pts if math.hypot(p[0] - x, p[2] - z) < r and y + 200.0 < p[1] < y + h]
            if hit:
                print("FAIL %s at span %d: %s mesh (entry span %d, %d vert(s) inside, pages %s)"
                      % (nm, si, kn, ent, len(hit), pages[:6]))
                fails += 1
    print("sp_footprint_audit: %d piece(s), %d fail(s)" % (len(pieces), fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
