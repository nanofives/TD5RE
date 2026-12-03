#!/usr/bin/env python3
"""fe_setpiece_frames.py -- round F FE feature 3: a framedump tour per placed SET PIECE in the free-roam parks.

  python verify/roam/fe_setpiece_frames.py --placed log/fe3_on_placed.txt [--extra "K=V|K=V"] [--only lm00,lm17]
      [--arms on,off] [--tagp fe3]

--placed: the "[ROAM SETPIECE] tile a,b park ID (M m2) -> L23.lmNN at place (x,z) yaw Y deg, ..." lines of a scenery
build (--RoamBuildScenery=casco, race.log). One placement per piece (the first in the file). Spawn at the piece; two
views from 45 m, 18 m up (from the yaw's +z side and a three-quarter). Arm off = TD5RE_ROAM_SETPIECES=0 (A/B).
Frames: log/f4a_<tagp><arm>_<lmNN>_<pose>.png. Prints "[N/M] name STATUS" per tour.
"""
import argparse, json, math, os, re, subprocess, sys

WT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(WT, "re", "tools"))
from geo_common import LocalProjection  # noqa: E402

RX = re.compile(r"-> (L23\.(lm\d+)) at place \((-?\d+),(-?\d+)\) yaw (-?\d+) deg")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--placed", required=True)
    ap.add_argument("--extra", default="")
    ap.add_argument("--only", default="")
    ap.add_argument("--arms", default="on")
    ap.add_argument("--tagp", default="fe3")
    a = ap.parse_args()
    P = json.load(open(os.path.join(WT, "re", "assets", "geo", "la_plata_partido", "PLACE.JSON"), encoding="utf-8"))
    proj = LocalProjection(P["centre"]["lat"], P["centre"]["lon"])
    seen = {}
    for line in open(os.path.join(WT, a.placed), encoding="utf-8", errors="replace"):
        m = RX.search(line)
        if m and m.group(2) not in seen and (not a.only or m.group(2) in a.only.split(",")):
            seen[m.group(2)] = (float(m.group(3)), float(m.group(4)), float(m.group(5)))
    jobs = [(k, arm) for k in sorted(seen) for arm in a.arms.split(",")]
    for n, (k, arm) in enumerate(jobs, 1):
        x, z, _yaw = seen[k]
        lat, lon = proj.to_degrees(-x / 430.0, z / 430.0)       # game frame x = -east
        poses = []
        for name, b, d, hh, pt in (("a", 200.0, 45.0, 18, -14), ("b", 250.0, 45.0, 18, -14), ("c", 160.0, 40.0, 45, -42)):
            t = math.radians(b)
            plat = lat + d * math.cos(t) / 111320.0
            plon = lon + d * math.sin(t) / (111320.0 * math.cos(math.radians(lat)))
            poses.append("%s:%.6f,%.6f,%d,%.1f,%d" % (name, plat, plon, hh, (b + 180.0) % 360.0, pt))
        tag = "%s%s_%s" % (a.tagp, arm, k)
        extra = a.extra + ("|TD5RE_ROAM_SETPIECES=0" if arm == "off" else "")
        cmd = [sys.executable, os.path.join(WT, "verify", "roam", "fe_lmlib_tour.py"), "--tag", tag, "--lat", "%.6f" % lat,
               "--lon", "%.6f" % lon, "--poses", ";".join(poses)]
        if extra.strip("|"):
            cmd += ["--extra", extra.strip("|")]
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=WT)
        ok = all(os.path.exists(os.path.join(WT, "log", "f4a_%s_%s.png" % (tag, p.split(":")[0]))) for p in poses)
        print("[%d/%d] %s %s" % (n, len(jobs), tag, "PASS" if ok else "FAIL"), flush=True)
        if not ok:
            print(r.stdout[-600:], r.stderr[-300:], flush=True)


if __name__ == "__main__":
    main()
