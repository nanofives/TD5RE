#!/usr/bin/env python3
"""geo_landmark_library.py -- round F FE: the free-roam LANDMARK LIBRARY (Tier B), offline side.

The game reads re/assets/library/<id>/LANDMARK.JSON (+ optional MODEL.OBJ) at run time (td5_roam_landmark.c).
re/assets is untracked, so the tracked seed lives in re/tools/landmark_library/<id>/ and this tool installs it.
No network: every match key (OSM id, name, wikidata) is already in the geo cache.

  install                 copy the seed into re/assets/library/ (writes in place, never deletes: the ACL there
                          denies deletes; a file you removed from the seed must be removed by hand)
  census  [--place P]     resolve every entry against the cache with the game's rule (osm id first; name /
                          wikidata only for an entry with no osm id, or match.by_name) and print each hit:
                          id, area, height, lat/lon, its roam tile; then the notable records NOT in the library
  tiles   [--place P]     the roam tiles (tx tz) of every matched record, one per line (the dev CLI's
                          --RoamBuildScenery=list:<file> input)
  latlon  [--place P]     "<id> <lat>,<lon>" per entry (spawn points for verify/roam/f4a_tour.ps1)

Name rule = td5_roam_lmlib_name_hash: Latin-1 accents folded, lowercase, [a-z0-9] only, FNV-1a 32.
"""
import argparse, glob, json, math, os, shutil, sys, unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SEED = os.path.join(HERE, "landmark_library")
LIB = os.path.join(ROOT, "re", "assets", "library")
U = 430.0


def name_key(s):
    if not s:
        return ""
    t = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode().lower()
    return "".join(ch for ch in t if ch.isalnum())


def entries():
    out = []
    for d in sorted(os.listdir(SEED)):
        p = os.path.join(SEED, d, "LANDMARK.JSON")
        if os.path.isfile(p):
            out.append(json.load(open(p, encoding="utf-8")))
    return out


def cmd_install(_a):
    n = 0
    for d in sorted(os.listdir(SEED)):
        src = os.path.join(SEED, d)
        if not os.path.isdir(src):
            continue
        dst = os.path.join(LIB, d)
        os.makedirs(dst, exist_ok=True)
        for f in sorted(os.listdir(src)):
            with open(os.path.join(src, f), "rb") as fi:
                data = fi.read()
            with open(os.path.join(dst, f), "r+b" if os.path.exists(os.path.join(dst, f)) else "wb") as fo:
                fo.seek(0); fo.write(data); fo.truncate()
            n += 1
    print("installed %d file(s) into %s" % (n, LIB))


def load_place(place):
    base = os.path.join(ROOT, "re", "assets", "geo", place)
    P = json.load(open(os.path.join(base, "PLACE.JSON"), encoding="utf-8"))
    G = json.load(open(os.path.join(base, "roam", "ROAMGRID.JSON"), encoding="utf-8"))
    recs = []
    for f in sorted(glob.glob(os.path.join(base, "tiles", "BUILDINGS_*.JSON"))):
        for x in json.load(open(f, encoding="utf-8"))["buildings"]:
            t = x.get("tags") or {}
            recs.append(dict(key="w%d" % x["id"] if x["id"] > 0 else None, name=x.get("name") or t.get("name"),
                             wd=t.get("wikidata"), area=x.get("area_m2", 0), h=x.get("height_m"), pts=x["points"],
                             landmark=x.get("landmark"), cls=x.get("class"), part=x.get("part")))
    rp = os.path.join(base, "S3D_RELATIONS.JSON")
    if os.path.exists(rp):
        for r in json.load(open(rp, encoding="utf-8"))["relations"]:
            t = r.get("tags") or {}
            o = r["outer"][0] if r.get("outer") else []
            recs.append(dict(key="r%d" % r["id"], name=r.get("name") or t.get("name"), wd=t.get("wikidata"),
                             area=r.get("area_m2", 0), h=r.get("height_m"), pts=o, landmark=True, cls=r.get("class"),
                             part=False))
    return P, G, recs


def centroid(pts):
    q = [(p["x"], p["z"]) if isinstance(p, dict) else (p[0], p[1]) for p in pts]
    return sum(a for a, _ in q) / len(q), sum(b for _, b in q) / len(q)


def to_latlon(P, x, z):
    lat0, lon0 = P["centre"]["lat"], P["centre"]["lon"]
    sys.path.insert(0, HERE)
    from geo_common import LocalProjection
    return LocalProjection(lat0, lon0).to_degrees(x / U, z / U)


def tile_of(G, xs, z):
    x = -xs                                   # source frame x = east -> game frame x = -east
    ox, oz = G["origin"]; c, s = G["c"], G["s"]
    u = c * (x - ox) + s * (z - oz); v = c * (z - oz) - s * (x - ox)
    return int(math.floor(u / G["tile_units"])), int(math.floor(v / G["tile_units"]))


def match(e, r):
    m = e.get("match", {})
    if r["key"] and r["key"] in m.get("osm", []):
        return "osm"
    if m.get("osm") and not m.get("by_name"):
        return None
    if r["wd"] and r["wd"] in m.get("wikidata", []):
        return "wikidata"
    if r["name"] and name_key(r["name"]) in {name_key(n) for n in m.get("name", [])}:
        return "name"
    return None


def resolve(place):
    P, G, recs = load_place(place)
    hits = []
    for e in entries():
        if e.get("place") and e["place"] != place:
            continue
        hs = [(r, match(e, r)) for r in recs]
        hs = [(r, k) for r, k in hs if k]
        hits.append((e, hs))
    return P, G, recs, hits


def cmd_census(a):
    P, G, recs, hits = resolve(a.place)
    lib_keys = set()
    print("library census, place %s: %d entr(ies)" % (a.place, len(hits)))
    for e, hs in hits:
        if not hs:
            print("  %-26s NO MATCH in the cache" % e["id"])
        for r, how in hs:
            cx, cz = centroid(r["pts"])
            lat, lon = to_latlon(P, cx, cz)
            tx, tz = tile_of(G, cx, cz)
            lib_keys.add(r["key"])
            print("  %-26s %-12s by %-8s %7.0f m2 h=%-6s %.6f,%.6f tile %d,%d  %s" % (
                e["id"], r["key"], how, r["area"], r["h"], lat, lon, tx, tz, r["name"] or "-"))
    print("notable records not in the library (landmark tag or wikidata, >= 300 m2, not a part):")
    for r in sorted(recs, key=lambda r: -(r["area"] or 0)):
        if r["key"] in lib_keys or r["part"] or (r["area"] or 0) < 300:
            continue
        if not (r["landmark"] or r["wd"]):
            continue
        print("    %-12s %7.0f m2 %-14s %s %s" % (r["key"], r["area"], r["cls"], r["wd"] or "", r["name"] or "-"))


def cmd_tiles(a):
    _P, G, _recs, hits = resolve(a.place)
    seen = []
    for _e, hs in hits:
        for r, _k in hs:
            t = tile_of(G, *centroid(r["pts"]))
            if t not in seen:
                seen.append(t)
    for t in seen:
        print("%d %d" % t)


def cmd_latlon(a):
    P, _G, _recs, hits = resolve(a.place)
    for e, hs in hits:
        if hs:
            r = max((r for r, _k in hs), key=lambda r: r["area"] or 0)
            lat, lon = to_latlon(P, *centroid(r["pts"]))
            print("%s %.6f,%.6f" % (e["id"], lat, lon))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["install", "census", "tiles", "latlon"])
    ap.add_argument("--place", default="la_plata_partido")
    a = ap.parse_args()
    {"install": cmd_install, "census": cmd_census, "tiles": cmd_tiles, "latlon": cmd_latlon}[a.cmd](a)


if __name__ == "__main__":
    main()
