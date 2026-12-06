#!/usr/bin/env python3
"""tg_prefab_fill.py -- round F FE feature 2: AUTHORED FILLS for the shipped set pieces, by SYMMETRY COMPLETION.

docs/plans/LANDMARK_GEN_HANDOFF.md approach 1 ("faithful, cheap, low risk"): most of the 24 Moscow set pieces in
td5_tg_prefab_data.h are symmetric (St Basil's is radial, wings repeat), and the pieces that are parked as OPEN
(GEO_LANDMARKS.md 6.1) are missing faces their own siblings still have. This tool:

  1. reads the prefab table (local frame: centred in XZ, base y = 0) WITH uv + baked light, and the J7 closing
     quads the generator already adds (td5_tg_prefab_close_data.h), so it judges the stamped geometry;
  2. per piece, finds its symmetries in XZ: mirror x = c, mirror z = c, point reflection, 90-degree rotation.
     Candidate parameters come from pairs of same-page faces (the parameter that maps one centroid onto the
     other), voted in 20-raw bins; a candidate is a symmetry when >= MIN_SCORE of the faces map onto an existing
     face (vertices welded at 3 raw);
  3. COMPLETES the piece: the image of an existing face is added when it is not already there, it stays inside
     the piece's bounding box (a reflected sibling must land in the footprint: the bbox-invariance check of the
     lm00 pass) and at least one of its edges is a FREE edge of the current mesh (it closes a hole). Repeated
     until nothing is added. UVs, page and light are the source face's, verbatim (the page is unchanged by an
     isometry); a mirror flips the vertex order so the winding stays outward.

It cannot invent structure that no sibling has: that was approach 2 (Claude authoring with web reference), which
needs account3's web access (account2 has none).

Output:
  re/tools/landmark_library/prefab_fills.json   reviewable data (local frame, per piece: transforms + faces)
  td5mod/src/td5re/td5_tg_prefab_fill_data.h    GENERATED, read by td5_tg_prefab.c tg_prefab_write
Usage:
  python re/tools/tg_prefab_fill.py [--all] [--only lm17] [--emit] [--min-score 0.3]
    --all   fill every piece (default: only the PARKED ones, so no placed piece changes)
"""
import argparse, json, math, os, re, sys
from collections import Counter, defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "td5mod", "src", "td5re")
DATA_H = os.path.join(SRC, "td5_tg_prefab_data.h")
CLOSE_H = os.path.join(SRC, "td5_tg_prefab_close_data.h")
FILL_H = os.path.join(SRC, "td5_tg_prefab_fill_data.h")
FILL_JSON = os.path.join(HERE, "landmark_library", "prefab_fills.json")
WELD = 3.0
BIN = 20.0
# the parked set (td5_tg_prefab.c k_pf_parked + k_pf_parked_audit) and the J7-excluded lm12
PARKED = {0, 2, 5, 6, 8, 9, 12, 13, 14, 16, 17, 18, 19, 21, 22, 23}


def parse(path):
    src = open(path, encoding="utf-8", errors="replace").read()
    arr = {}
    for m in re.finditer(r"static const (float|unsigned short|unsigned int) (k_pf\d+_[vlc])\[\]\s*=\s*\{(.*?)\};", src, re.S):
        toks = [t for t in re.split(r"[,\s]+", m.group(3)) if t]
        if m.group(1) == "float":
            arr[m.group(2)] = [float(t.rstrip("f")) for t in toks]
        else:
            arr[m.group(2)] = [int(t.rstrip("uU"), 0) for t in toks]
    tbl = re.search(r"static const TG_PrefabDef k_tg_prefabs\[\]\s*=\s*\{(.*?)\n\};", src, re.S).group(1)
    row = re.compile(r'\{\s*"([^"]+)"\s*,\s*(k_pf\d+_v)\s*,\s*(k_pf\d+_l)\s*,\s*(\d+)\s*,\s*(k_pf\d+_c)\s*,\s*(\d+)')
    out = []
    for m in row.finditer(tbl):
        name, vs, ls, nv, cs, nc = m.groups()
        v, l, c = arr[vs], arr[ls], arr[cs]
        faces, cur = [], 0
        for i in range(int(nc)):
            page, nt, nq = c[i * 3], c[i * 3 + 1], c[i * 3 + 2]
            for n, cnt in ((3, nt), (4, nq)):
                for _ in range(cnt):
                    faces.append(dict(page=page, p=[tuple(v[(cur + k) * 5:(cur + k) * 5 + 3]) for k in range(n)],
                                      t=[tuple(v[(cur + k) * 5 + 3:(cur + k) * 5 + 5]) for k in range(n)],
                                      l=[l[cur + k] for k in range(n)], src="shipped"))
                    cur += n
        out.append(dict(name=name, faces=faces))
    return out


def close_quads():
    src = open(CLOSE_H, encoding="utf-8", errors="replace").read()
    quads = []
    for m in re.finditer(r"\{\s*(\d+)\s*,\s*\{([^}]*)\}\s*\}", src.split("k_pfclose_quads[]")[1].split("};")[0]):
        v = [float(t.rstrip("f")) for t in re.split(r"[,\s]+", m.group(2)) if t]
        quads.append(dict(page=int(m.group(1)), p=[tuple(v[k * 5:k * 5 + 3]) for k in range(4)],
                          t=[tuple(v[k * 5 + 3:k * 5 + 5]) for k in range(4)], l=[0xFFA0A0A0] * 4, src="j7"))
    idx = [tuple(map(int, m.groups())) for m in re.finditer(r"\{\s*(\d+)\s*,\s*(\d+)\s*\},\s*/\*\s*L\d+\.lm\d+", src)]
    return quads, idx


def wk(p):
    return (int(round(p[0] / WELD)), int(round(p[1] / WELD)), int(round(p[2] / WELD)))


def fkey(f):
    return frozenset(wk(p) for p in f["p"])


def edges(f):
    ks = [wk(p) for p in f["p"]]
    out = []
    for i in range(len(ks)):
        a, b = ks[i], ks[(i + 1) % len(ks)]
        if a != b:
            out.append((a, b) if a < b else (b, a))
    return out


def free_edges(faces, ymin):
    cnt = Counter(e for f in faces for e in edges(f))
    fl = int(round((ymin + 20) / WELD))
    return {e for e, c in cnt.items() if c == 1 and not (e[0][1] <= fl and e[1][1] <= fl)}


def cent(f):
    n = len(f["p"])
    return (sum(p[0] for p in f["p"]) / n, sum(p[1] for p in f["p"]) / n, sum(p[2] for p in f["p"]) / n)


# transforms in XZ: (kind, a, b) -> point map; det < 0 flips winding
def apply(T, p):
    k, a, b = T
    x, y, z = p
    if k == "mx":
        return (2 * a - x, y, z)
    if k == "mz":
        return (x, y, 2 * a - z)
    if k == "pt":
        return (2 * a - x, y, 2 * b - z)
    if k == "r90":            # +90 about (a, b)
        return (a - (z - b), y, b + (x - a))
    if k == "r270":
        return (a + (z - b), y, b - (x - a))
    raise ValueError(k)


def flips(T):
    return T[0] in ("mx", "mz")


def image(f, T):
    p = [apply(T, q) for q in f["p"]]
    t, l = list(f["t"]), list(f["l"])
    if flips(T):
        p, t, l = p[::-1], t[::-1], l[::-1]
    return dict(page=f["page"], p=p, t=t, l=l, src="fill")


TOL = 40.0     # raw (~9 cm): a reflected vertex this near an existing one IS that vertex


class VGrid:
    def __init__(self, pts):
        self.g = defaultdict(list)
        for q in pts:
            self.add(q)

    def add(self, q):
        self.g[(int(q[0] // TOL), int(q[1] // TOL), int(q[2] // TOL))].append(q)

    def near(self, q):
        c = (int(q[0] // TOL), int(q[1] // TOL), int(q[2] // TOL))
        best, bd = None, TOL
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    for r in self.g.get((c[0] + dx, c[1] + dy, c[2] + dz), ()):
                        d = math.dist(r, q)
                        if d <= bd:
                            best, bd = r, d
        return best


def candidates(faces):
    """symmetry parameters voted by same-height VERTEX pairs (10-raw bins)"""
    V = sorted({p for f in faces for p in f["p"]})
    by = defaultdict(list)
    for p in V:
        by[round(p[1] / 10)].append(p)
    votes = defaultdict(Counter)
    for grp in by.values():
        for i in range(len(grp)):
            for j in range(i + 1, len(grp)):
                a, b = grp[i], grp[j]
                votes["pt"][(round((a[0] + b[0]) / 20), round((a[2] + b[2]) / 20))] += 1
                if abs(a[2] - b[2]) < 10:
                    votes["mx"][(round((a[0] + b[0]) / 20), 0)] += 1
                if abs(a[0] - b[0]) < 10:
                    votes["mz"][(round((a[2] + b[2]) / 20), 0)] += 1
                for k, sg in (("r90", 1), ("r270", -1)):
                    cx = (a[0] + b[0] + sg * (a[2] - b[2])) / 2.0
                    cz = (a[2] + b[2] - sg * (a[0] - b[0])) / 2.0
                    votes[k][(round(cx / 10), round(cz / 10))] += 1
    out = []
    for k, cnt in sorted(votes.items()):
        for (a, b), _n in sorted(cnt.items(), key=lambda t: (-t[1], t[0]))[:5]:
            out.append((k, a * 10.0, b * 10.0))
    return out


def score(faces, grid, T):
    V = {p for f in faces for p in f["p"]}
    return sum(1 for p in V if grid.near(apply(T, p)) is not None) / max(1, len(V))


def refine(faces, grid, T):
    best, bs = T, score(faces, grid, T)
    for da in (-5, 5):
        for db in ((-5, 0, 5) if T[0] in ("pt", "r90", "r270") else (0,)):
            U = (T[0], T[1] + da, T[2] + db)
            sc = score(faces, grid, U)
            if sc > bs:
                best, bs = U, sc
    return best, bs


def normal(pts):
    a, b, c = pts[0], pts[1], pts[2]
    u = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
    v = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
    n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
    L = math.sqrt(n[0] ** 2 + n[1] ** 2 + n[2] ** 2)
    return (n[0] / L, n[1] / L, n[2] / L) if L > 1e-9 else None


def covered(g, faces):
    """the image's centroid lies ON an existing face (same plane within 20 raw, inside it): a sibling tessellated
    differently already covers that surface, a copy would z-fight"""
    n = normal(g["p"])
    if n is None:
        return True
    c = cent(g)
    for f in faces:
        m = normal(f["p"])
        if m is None or abs(n[0] * m[0] + n[1] * m[1] + n[2] * m[2]) < 0.98:
            continue
        o = f["p"][0]
        if abs((c[0] - o[0]) * m[0] + (c[1] - o[1]) * m[1] + (c[2] - o[2]) * m[2]) > 20.0:
            continue
        # inside test in the face plane: drop the dominant normal axis
        ax = max(range(3), key=lambda k: abs(m[k]))
        P = [tuple(q[k] for k in range(3) if k != ax) for q in f["p"]]
        q = tuple(c[k] for k in range(3) if k != ax)
        sgn = 0
        inside = True
        for i in range(len(P)):
            a, b = P[i], P[(i + 1) % len(P)]
            cr = (b[0] - a[0]) * (q[1] - a[1]) - (b[1] - a[1]) * (q[0] - a[0])
            if abs(cr) < 1e-6:
                continue
            sg = 1 if cr > 0 else -1
            if sgn and sg != sgn:
                inside = False
                break
            sgn = sg
        if inside:
            return True
    return False


def find_syms(base, min_score):
    grid = VGrid({p for f in base for p in f["p"]})
    syms = []
    for T in candidates(base):
        T2, sc = refine(base, grid, T)
        if sc < min_score:
            continue
        if any(T2[0] == U[0] and abs(T2[1] - U[1]) <= 15 and abs(T2[2] - U[2]) <= 15 for U, _s in syms):
            continue
        syms.append((T2, sc))
    # two perpendicular mirrors compose into a point reflection (lm00's radial axis)
    mx = [t for t in syms if t[0][0] == "mx"]
    mz = [t for t in syms if t[0][0] == "mz"]
    if mx and mz:
        T = ("pt", mx[0][0][1], mz[0][0][1])
        if not any(U[0] == "pt" and abs(U[1] - T[1]) <= 15 and abs(U[2] - T[2]) <= 15 for U, _s in syms):
            syms.append((T, score(base, grid, T)))
    syms.sort(key=lambda t: (-t[1], t[0]))
    return syms


def fill_piece(pf, extra, min_score, max_pass=4, only=None):
    base = pf["faces"] + extra
    ys = [p[1] for f in base for p in f["p"]]
    xs = [p[0] for f in base for p in f["p"]]
    zs = [p[2] for f in base for p in f["p"]]
    ymin = min(ys)
    box = (min(xs) - 20, max(xs) + 20, min(ys) - 20, max(ys) + 20, min(zs) - 20, max(zs) + 20)
    grid = VGrid({p for f in base for p in f["p"]})
    syms = only if only is not None else find_syms(base, min_score)
    cur = list(base)
    added = []
    for _pass in range(max_pass):
        free = free_edges(cur, ymin)
        keys = {fkey(f) for f in cur}
        new = 0
        for T, _s in syms:
            for f in list(cur):
                g = image(f, T)
                # weld onto the existing vertices (the hole boundary), so the fill shares its edges exactly
                g["p"] = [grid.near(q) or q for q in g["p"]]
                k = fkey(g)
                if k in keys or len(k) < 3:
                    continue
                if any(not (box[0] <= q[0] <= box[1] and box[2] <= q[1] <= box[3] and box[4] <= q[2] <= box[5]) for q in g["p"]):
                    continue
                if not any(e in free for e in edges(g)):
                    continue
                if covered(g, cur):
                    continue
                g["via"] = "%s(%.0f,%.0f)" % T
                cur.append(g)
                added.append(g)
                keys.add(k)
                for e in edges(g):
                    free.symmetric_difference_update({e})
                for q in g["p"]:
                    if grid.near(q) is None:
                        grid.add(q)
                new += 1
        if not new:
            break
    return syms, added, len(free_edges(base, ymin)), len(free_edges(cur, ymin))


sys.path.insert(0, os.path.join(ROOT, "verify"))


def audit(faces):
    """the parking rule of GEO_LANDMARKS.md 6.1 (verify/r1015c_prefab_audit.py): (tall free wall ends, metres of
    wall end in the air, verdict)"""
    import r1015c_prefab_audit as A
    fl = [(f["page"], f["p"]) for f in faces]
    ymin = min(p[1] for f in faces for p in f["p"])
    _n, _d, dh, wf = A.wall_closure(fl, ymin)
    tall = sum(1 for (_e, _y, h) in wf if h / A.U >= A.TALL_M)
    return tall, round(dh, 1), ("OPEN" if (tall >= 2 or dh >= A.DANGLE_H_M) else "ok")


def choose(pf, extra, min_score):
    """the smallest symmetry set (one, or two) whose fill makes the piece pass the parking rule; none when no set
    does (a symmetry that cannot close the piece only adds faces)"""
    base = pf["faces"] + extra
    syms = find_syms(base, min_score)
    before = audit(base)
    if before[2] == "ok":                      # nothing to close by this rule: no fill
        return syms, [], before, before, []
    sets = [[t] for t in syms] + [[a, b] for i, a in enumerate(syms) for b in syms[i + 1:]]
    best = None
    for st in sets[:40]:
        _s, added, _f0, _f1 = fill_piece(pf, extra, min_score, only=st)
        if not added:
            continue
        after = audit(base + added)
        if after[2] != "ok":
            continue
        key = (len(added), -sum(t[1] for t in st))
        if best is None or key < best[0]:
            best = (key, st, added, after)
    if best is None:
        return syms, [], before, before, []
    return syms, best[2], before, best[3], best[1]


STAND_DEPTH_M = 8.0      # a piece shallower than this is a facade sheet (lm10: 5.0 m), not a building
STAND_FLOAT_M2 = 20.0    # an unsupported part this big floating over the floor (lm04 54 m2 at 11 m, lm15 56 m2 at 25 m)
AUDIT_U = 411.0          # raw units per metre of the parking audit (verify/r1015c_prefab_audit.py U)


def components(faces):
    par = {}

    def find(a):
        while par.setdefault(a, a) != a:
            par[a] = par[par[a]]
            a = par[a]
        return a
    for f in faces:
        ks = [wk(p) for p in f["p"]]
        for k in ks[1:]:
            par[find(ks[0])] = find(k)
    g = defaultdict(list)
    for f in faces:
        g[find(wk(f["p"][0]))].append(f)
    return [g[k] for k in sorted(g)]


def standalone(faces):
    """[feature 3] may the piece stand ALONE in a park? (ok, reason). Two measured rules on top of the parking audit:
    depth >= STAND_DEPTH_M (a lifted backdrop facade is a sheet), and no welded component of >= STAND_FLOAT_M2
    whose base is > 2.5 m over the floor with nothing under it covering a quarter of its plan (a block that stood on
    a building in L23 floats here)."""
    xs = [p[0] for f in faces for p in f["p"]]
    zs = [p[2] for f in faces for p in f["p"]]
    ymin = min(p[1] for f in faces for p in f["p"])
    depth = min(max(xs) - min(xs), max(zs) - min(zs)) / AUDIT_U
    if depth < STAND_DEPTH_M:
        return 0, "facade sheet: %.1f m deep" % depth
    info = []
    for c in components(faces):
        P = [p for f in c for p in f["p"]]
        info.append((min(p[1] for p in P), max(p[1] for p in P), min(p[0] for p in P), max(p[0] for p in P),
                     min(p[2] for p in P), max(p[2] for p in P)))
    for a in info:
        if a[0] <= ymin + 2.5 * AUDIT_U:
            continue
        A = (a[3] - a[2]) * (a[5] - a[4])
        if A / (AUDIT_U * AUDIT_U) < STAND_FLOAT_M2:
            continue
        sup = False
        for b in info:
            if b is a or b[1] < a[0] - 0.5 * AUDIT_U or b[0] >= a[0]:
                continue
            ox = max(0.0, min(a[3], b[3]) - max(a[2], b[2]))
            oz = max(0.0, min(a[5], b[5]) - max(a[4], b[4]))
            if ox * oz >= 0.25 * A:
                sup = True
                break
        if not sup:
            return 0, "floating part %.0f m2 at %.1f m" % (A / (AUDIT_U * AUDIT_U), (a[0] - ymin) / AUDIT_U)
    return 1, "depth %.1f m, no floating part" % depth


def ground_level(faces):
    """[feature 3] the piece's GROUND LEVEL (raw y): of the near-horizontal faces within 3 m of the floor, the 0.25 m
    height bin holding the most area (the L23 terrain / plaza plate the piece stood on; its walls run down past it into
    the ground). 0 when there is none."""
    ymin = min(p[1] for f in faces for p in f["p"])
    acc = defaultdict(float)
    for f in faces:
        n = normal(f["p"])
        ys = [p[1] for p in f["p"]]
        if n is None or abs(n[1]) < 0.9 or max(ys) - min(ys) > 40.0 or max(ys) - ymin > 3.0 * AUDIT_U:
            continue
        a, b, c = f["p"][0], f["p"][1], f["p"][2]
        ar = 0.5 * abs((b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]))
        if len(f["p"]) == 4:
            d = f["p"][3]
            ar += 0.5 * abs((c[0] - a[0]) * (d[2] - a[2]) - (c[2] - a[2]) * (d[0] - a[0]))
        acc[int(round((sum(ys) / len(ys) - ymin) / (0.25 * AUDIT_U)))] += ar
    if not acc:
        return 0.0
    k = max(sorted(acc), key=lambda q: acc[q])
    return ymin + k * 0.25 * AUDIT_U


def emit_header(pfs, fills, stand=None, ground=None):
    lines = ["/* GENERATED by re/tools/tg_prefab_fill.py --emit -- do not edit.", " *",
             " * AUTHORED FILLS for the shipped LANDMARK PREFABS (round F FE feature 2): faces each piece's own",
             " * symmetry (mirror / point reflection / quarter turn in XZ) says are missing, copied from the sibling",
             " * face with its page, UVs and light. LOCAL coordinates, the space of td5_tg_prefab_data.h. Appended by",
             " * td5_tg_prefab.c tg_prefab_write after the J7 closing quads (TD5RE_TG_PREFAB_FILLS=0 drops them).", " *"]
    for i, pf in enumerate(pfs):
        fs = fills.get(i)
        if fs and fs["faces"]:
            lines.append(" *   %s: %d face(s) via %s" % (pf["name"], len(fs["faces"]), ", ".join(fs["syms"])))
    lines += [" */", "#ifndef TD5_TG_PREFAB_FILL_DATA_H", "#define TD5_TG_PREFAB_FILL_DATA_H", "",
              "typedef struct {", "    unsigned short page_local;", "    unsigned short nv;          /* 3 or 4 */",
              "    float          v[20];       /* nv x (x,y,z,u,v) */", "    unsigned int   l[4];", "} TG_PrefabFillFace;", "",
              "static const TG_PrefabFillFace k_pffill_faces[] = {"]
    idx = []
    n = 0
    for i, pf in enumerate(pfs):
        fs = (fills.get(i) or {}).get("faces", [])
        idx.append((n, len(fs)))
        for f in fs:
            vv = []
            for k in range(4):
                if k < len(f["p"]):
                    vv += list(f["p"][k]) + list(f["t"][k])
                else:
                    vv += [0.0] * 5
            ll = list(f["l"]) + [0] * (4 - len(f["l"]))
            lines.append("    { %d, %d, { %s }, { %s } }," % (f["page"], len(f["p"]), ", ".join("%.4ff" % x for x in vv),
                                                           ", ".join("0x%08Xu" % (x & 0xFFFFFFFF) for x in ll)))
            n += 1
    if n == 0:
        lines.append("    { 0, 0, { 0 }, { 0 } },   /* placeholder: no fill */")
    lines += ["};", "", "/* [first, count] into k_pffill_faces per k_tg_prefabs row */",
              "static const unsigned short k_pffill[][2] = {"]
    for i, pf in enumerate(pfs):
        lines.append("    { %d, %d },   /* %s */" % (idx[i][0], idx[i][1], pf["name"]))
    lines += ["};", "", "/* [feature 3] may the piece stand ALONE in a free-roam park (re/tools/tg_prefab_fill.py standalone): depth",
              " * >= %.0f m and no unsupported part >= %.0f m2 floating over its floor; read with the parking audit */" % (STAND_DEPTH_M, STAND_FLOAT_M2),
              "static const unsigned char k_pfcity_ok[] = {"]
    for i, pf in enumerate(pfs):
        ok, why = (stand or {}).get(i, (0, "not measured"))
        lines.append("    %d,   /* %s: %s */" % (ok, pf["name"], why))
    lines += ["};", "", "/* [feature 3] the piece's GROUND LEVEL, local y (ground_level: the height of its biggest horizontal plate",
              " * within 3 m of the floor): in a park it is lowered by this so the plate meets the lawn, and the plate is dropped */",
              "static const float k_pfcity_ground[] = {"]
    for i, pf in enumerate(pfs):
        lines.append("    %.1ff,   /* %s */" % ((ground or {}).get(i, 0.0), pf["name"]))
    lines += ["};", "", "#endif", ""]
    with open(FILL_H, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--emit", action="store_true")
    ap.add_argument("--min-score", type=float, default=0.33)
    a = ap.parse_args()
    pfs = parse(DATA_H)
    cq, cidx = close_quads()
    fills = {}
    doc = {"_format": "td5_prefab_fills", "_version": 1, "frame": "local (td5_tg_prefab_data.h)", "fills": {}}
    print("%-9s %5s %-40s %-26s %5s %-18s %-18s" % ("prefab", "faces", "symmetries (vertex score)", "chosen", "added",
                                                       "before tall/dh", "after tall/dh"))
    for i, pf in enumerate(pfs):
        if a.only and pf["name"].split(".")[-1] not in a.only.split(","):
            continue
        if not a.all and i not in PARKED:
            continue
        extra = cq[cidx[i][0]:cidx[i][0] + cidx[i][1]] if i < len(cidx) else []
        syms, added, before, after, st = choose(pf, extra, a.min_score)
        sd = ["%s(%.0f,%.0f)=%.2f" % (T[0], T[1], T[2], sc) for T, sc in syms]
        ch = ["%s(%.0f,%.0f)" % T for T, _sc in st]
        fills[i] = {"faces": added, "syms": ch}
        doc["fills"][pf["name"]] = {"symmetries": sd, "chosen": ch, "audit_before": list(before), "audit_after": list(after),
                                    "faces": [{"page_local": g["page"], "via": g["via"],
                                               "v": [{"pos": list(g["p"][k]), "uv": list(g["t"][k]), "light": g["l"][k]}
                                                     for k in range(len(g["p"]))]} for g in added]}
        print("%-9s %5d %-40s %-26s %5d %-18s %-18s" % (pf["name"], len(pf["faces"]), " ".join(sd)[:40], " ".join(ch)[:26],
                                                       len(added), "%d/%.1f %s" % before, "%d/%.1f %s" % after), flush=True)
    stand, ground = {}, {}
    for i, pf in enumerate(pfs):            # [feature 3] every piece, fills included
        extra = cq[cidx[i][0]:cidx[i][0] + cidx[i][1]] if i < len(cidx) else []
        allf = pf["faces"] + extra + (fills.get(i) or {}).get("faces", [])
        stand[i] = standalone(allf)
        ground[i] = ground_level(allf)
    if a.emit:
        emit_header(pfs, fills, stand, ground)
        with open(FILL_JSON, "w", encoding="utf-8", newline="\n") as f:
            json.dump(doc, f, indent=1)
        print("wrote %s and %s" % (os.path.relpath(FILL_H, ROOT), os.path.relpath(FILL_JSON, ROOT)))


if __name__ == "__main__":
    main()
