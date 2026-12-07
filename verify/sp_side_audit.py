#!/usr/bin/env python3
"""[round H HE item 1] SET-PIECE VERGE COUNT: scenery beside each set piece, on its own verge and on the opposite one.

Reads race.log "[SETPIECE] verge NAME spans A-B road side S reserved R fix F: node X Z t TX TZ half H centre PX PZ
fp FX FZ" (the road node at the piece's span, its unit tangent, half road width, the piece centre and footprint)
and every mesh of MODELS.DAT with its MESHTAG.BIN kind. In the road frame (+lateral = (tz, -tx) = LEFT of travel)
the piece's verge window is: along the road within FX/2 + 1500 of the piece, lateral from the road edge (H) out to
the piece's far side + 1500. The mirror window is the same on the other side. A scenery mesh (FLORA, PARKTREE,
PROP, CITY, BLOCK, BUILDING) counts in a window when its centroid lies in it; the piece's own meshes (BUILDING with
the centroid within 0.5 x its smaller side of the centre) are left out. Also counts scenery VERTICES per window
(a tree band is one mesh over many spans).

    py -3.12 verify/sp_side_audit.py <level dir> <race.log> [--quiet]
Last line: "sp_side_audit: N piece(s) own M meshes / V verts, opposite M2 meshes / V2 verts".
"""
import argparse, math, re, struct

KINDS = ["OTHER", "SKIRT", "ROAD", "BRANCHROAD", "TUNNEL", "GANTRY", "ENDWALL", "DECK", "WATER", "COAST", "DECAL",
         "CITY", "BLOCK", "CROSS", "FLORA", "PARKTREE", "TERRAIN", "BUILDING", "PROP", "RAIL", "BRANCHSIDE", "ISLAND",
         "DIVIDED"]
SCENERY = {"FLORA", "PARKTREE", "PROP", "CITY", "BLOCK", "BUILDING"}
RX = re.compile(r"\[SETPIECE\] verge (\S+) spans (-?\d+)-(-?\d+) road side ([+-]\d+) reserved ([+-]\d+) fix (\d): "
                r"node (-?[\d.]+) (-?[\d.]+) t (-?[\d.]+) (-?[\d.]+) half ([\d.]+) centre (-?[\d.]+) (-?[\d.]+) "
                r"fp ([\d.]+) ([\d.]+)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("level"); ap.add_argument("log"); ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    pieces = []
    for line in open(a.log, encoding="utf-8", errors="replace"):
        m = RX.search(line)
        if m:
            g = m.groups()
            pieces.append(dict(name=g[0], a=int(g[1]), b=int(g[2]), side=int(g[3]), res=int(g[4]),
                               nx=float(g[6]), nz=float(g[7]), tx=float(g[8]), tz=float(g[9]), half=float(g[10]),
                               px=float(g[11]), pz=float(g[12]), fx=float(g[13]), fz=float(g[14])))
    b = open(a.level + "/MODELS.DAT", "rb").read()
    t = open(a.level + "/MESHTAG.BIN", "rb").read()
    stride = struct.unpack_from("<5I", t, 0)[4]; tags = t[20:]
    (nent,) = struct.unpack_from("<I", b, 0)
    meshes = []   # (kind, centroid x, z, [(x,z)...])
    for e in range(nent):
        eoff, es = struct.unpack_from("<II", b, 4 + e * 8)
        if es < 4: continue
        (nm,) = struct.unpack_from("<I", b, eoff)
        for i in range(nm):
            idx = e * stride + i
            k = tags[idx] if idx < len(tags) else 255
            kn = KINDS[k] if k < len(KINDS) else str(k)
            if kn not in SCENERY: continue
            (mo,) = struct.unpack_from("<I", b, eoff + 4 + i * 4); m = eoff + mo
            ncmd, nv = struct.unpack_from("<II", b, m + 4); co, vo = struct.unpack_from("<II", b, m + 0x2C)
            if nv == 0 or nv > 20000: continue
            pts = [struct.unpack_from("<3f", b, m + vo + v * 44) for v in range(nv)]
            cx = sum(p[0] for p in pts) / nv; cz = sum(p[2] for p in pts) / nv
            meshes.append((kn, cx, cz, [(p[0], p[2]) for p in pts]))
    tot = {"own_m": 0, "own_v": 0, "opp_m": 0, "opp_v": 0}
    for p in pieces:
        L = (p["tz"], -p["tx"])                       # road frame +lateral = LEFT of travel
        dx, dz = p["px"] - p["nx"], p["pz"] - p["nz"]
        lp = dx * L[0] + dz * L[1]; ap_ = dx * p["tx"] + dz * p["tz"]
        s = 1 if lp > 0 else -1
        along = p["fx"] * 0.5 + 1500.0
        far = abs(lp) + p["fz"] * 0.5 + 1500.0
        own_r = math.hypot(dx, dz)

        def side_of(x, z):
            qx, qz = x - p["nx"], z - p["nz"]
            al = qx * p["tx"] + qz * p["tz"]; la = qx * L[0] + qz * L[1]
            if abs(al - ap_) > along or abs(la) < p["half"] or abs(la) > far: return 0
            return 1 if la * s > 0 else -1
        c = {"own_m": 0, "own_v": 0, "opp_m": 0, "opp_v": 0}
        kinds = {}
        for kn, cx, cz, pts in meshes:
            if kn == "BUILDING" and math.hypot(cx - p["px"], cz - p["pz"]) < 0.5 * min(p["fx"], p["fz"]):
                continue   # the piece itself
            w = side_of(cx, cz)
            if w:
                key = "own_m" if w > 0 else "opp_m"
                c[key] += 1
                kinds[(key[:3], kn)] = kinds.get((key[:3], kn), 0) + 1
            for x, z in pts:
                w2 = side_of(x, z)
                if w2: c["own_v" if w2 > 0 else "opp_v"] += 1
        for k in tot: tot[k] += c[k]
        if not a.quiet:
            ks = " ".join("%s:%s=%d" % (k[0], k[1], v) for k, v in sorted(kinds.items()))
            print("piece %-14s spans %d-%d on road side %+d (reserved %+d): own %d meshes / %d verts, opposite %d / %d  [%s]"
                  % (p["name"], p["a"], p["b"], s, p["res"], c["own_m"], c["own_v"], c["opp_m"], c["opp_v"], ks))
            if s != p["side"]:
                print("WARN piece %s: the log's road side %+d disagrees with the measured side %+d" % (p["name"], p["side"], s))
    print("sp_side_audit: %d piece(s) own %d meshes / %d verts, opposite %d meshes / %d verts"
          % (len(pieces), tot["own_m"], tot["own_v"], tot["opp_m"], tot["opp_v"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
