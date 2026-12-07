#!/usr/bin/env python3
"""gc_candidate_frames.py -- round G GC2 item 8: frames of each candidate set piece standing in a real city park.

  python verify/roam/gc_candidate_frames.py --census-dir <dir with cand_<name>/log/engine.log> \
      --names B.chapel,L4.lm08 [--pick median|largest] [--tagp gc8]

Per candidate: the scenery census run with TD5RE_ROAM_SETPIECE_EXTRA=<name> TD5RE_ROAM_SETPIECE_ONLY=<name> placed it in
parks ("[ROAM SETPIECE] ... -> <name> at place (x,z) yaw Y deg" lines); one park is picked (the median-size one by
default) and verify/roam/fe_lmlib_tour.py shoots it with the same two knobs: g1 / g2 = ground level (1.8 m up, 35 m
away, from the piece's front and back three-quarter), top = 70 m up looking down. Frames:
log/f4a_<tagp>_<name>_<pose>.png. Prints "[N/M] name STATUS".
"""
import argparse, json, math, os, re, subprocess, sys

WT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(WT, "re", "tools"))
from geo_common import LocalProjection  # noqa: E402

RX = re.compile(r"park (\d+) \((\d+) m2\) -> (\S+) at place \((-?\d+),(-?\d+)\) yaw (-?\d+) deg")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--census-dir", required=True)
    ap.add_argument("--names", required=True)
    ap.add_argument("--pick", default="median")
    ap.add_argument("--tagp", default="gc8")
    ap.add_argument("--default-knobs", action="store_true",
                    help="shoot with the game's default picker (no EXTRA / ONLY knobs): the piece where it really stands")
    ap.add_argument("--log", default="", help="with --default-knobs: one census engine.log for every name")
    a = ap.parse_args()
    P = json.load(open(os.path.join(WT, "re", "assets", "geo", "la_plata_partido", "PLACE.JSON"), encoding="utf-8"))
    proj = LocalProjection(P["centre"]["lat"], P["centre"]["lon"])
    names = a.names.split(",")
    for n, name in enumerate(names, 1):
        log = a.log if a.log else os.path.join(a.census_dir, "cand_" + name, "log", "engine.log")
        hits = []
        for line in open(log, encoding="utf-8", errors="replace"):
            m = RX.search(line)
            if m and m.group(3) == name:
                hits.append((int(m.group(2)), float(m.group(4)), float(m.group(5)), float(m.group(6)), m.group(1)))
        if not hits:
            print("[%d/%d] %s FAIL (no placement)" % (n, len(names), name), flush=True)
            continue
        hits.sort()
        m2, x, z, yaw, park = hits[-1] if a.pick == "largest" else hits[len(hits) // 2]
        lat, lon = proj.to_degrees(-x / 430.0, z / 430.0)       # game frame x = -east
        poses = []
        for pn, b, d, hh, pt in (("g1", yaw + 200.0, 35.0, 2, -2), ("g2", yaw + 20.0, 35.0, 2, -2),
                                 ("top", yaw + 180.0, 12.0, 70, -80)):
            t = math.radians(b)
            plat = lat + d * math.cos(t) / 111320.0
            plon = lon + d * math.sin(t) / (111320.0 * math.cos(math.radians(lat)))
            poses.append("%s:%.6f,%.6f,%d,%.1f,%d" % (pn, plat, plon, hh, (b + 180.0) % 360.0, pt))
        tag = "%s_%s" % (a.tagp, name.replace(".", "_"))
        extra = "TD5RE_ROAM_SETPIECE_EXTRA=%s|TD5RE_ROAM_SETPIECE_ONLY=%s" % (name, name)
        cmd = [sys.executable, os.path.join(WT, "verify", "roam", "fe_lmlib_tour.py"), "--tag", tag, "--lat", "%.6f" % lat,
               "--lon", "%.6f" % lon, "--poses", ";".join(poses)]
        if not a.default_knobs:
            cmd += ["--extra", extra]
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=WT)
        ok = all(os.path.exists(os.path.join(WT, "log", "f4a_%s_%s.png" % (tag, p.split(":")[0]))) for p in poses)
        print("[%d/%d] %s park %s (%d m2) at %.6f,%.6f %s" % (n, len(names), name, park, m2, lat, lon,
                                                           "PASS" if ok else "FAIL"), flush=True)
        if not ok:
            print(r.stdout[-600:], r.stderr[-300:], flush=True)


if __name__ == "__main__":
    main()
