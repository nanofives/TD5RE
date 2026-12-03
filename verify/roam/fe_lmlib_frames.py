#!/usr/bin/env python3
"""fe_lmlib_frames.py -- round F FE: one framedump tour per library landmark, library ON and OFF (A/B).

  python verify/roam/fe_lmlib_frames.py --log log/fe_on5_race.log [--only museo_la_plata,...] [--arms on,off,fix]

Spawn = the landmark (re/tools/geo_landmark_library.py latlon); poses from the front the game chose (the
"[ROAM LMLIB] <id> laid: ... front (fx,fz)" line of a scenery build log, game frame x = -east): a front view and
a three-quarter view from 1.6 x the box's larger side, 25 m up. Frames: log/f4a_fe<arm>_<id>_<pose>.png.
Prints one line per frame as "[N/M] name STATUS".
"""
import argparse, math, os, re, subprocess, sys

WT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--only", default="")
    ap.add_argument("--arms", default="on,off")
    a = ap.parse_args()
    ll = {}
    out = subprocess.run([sys.executable, os.path.join(WT, "re", "tools", "geo_landmark_library.py"), "latlon"],
                         capture_output=True, text=True, cwd=WT).stdout
    for line in out.splitlines():
        k, v = line.split()
        ll[k] = tuple(float(t) for t in v.split(","))
    front = {}
    rx = re.compile(r"\[ROAM LMLIB\] (\S+) laid: \S+, box (\d+) x (\d+) m, front \((-?[\d.]+),(-?[\d.]+)\)")
    for line in open(os.path.join(WT, a.log), encoding="utf-8", errors="replace"):
        m = rx.search(line)
        if m:
            front[m.group(1)] = (float(m.group(2)), float(m.group(3)), float(m.group(4)), float(m.group(5)))
    ids = [i for i in sorted(front) if i in ll and (not a.only or i in a.only.split(","))]
    arms = a.arms.split(",")
    jobs = [(i, arm) for i in ids for arm in arms]
    for n, (i, arm) in enumerate(jobs, 1):
        lat, lon = ll[i]
        w, d, fx, fz = front[i]
        b = math.degrees(math.atan2(-fx, fz))            # compass bearing of the front
        dist = max(60.0, 1.6 * max(w, d))
        poses = []
        for name, off in (("front", 0.0), ("quarter", 40.0)):
            t = math.radians(b + off)
            plat = lat + dist * math.cos(t) / 111320.0
            plon = lon + dist * math.sin(t) / (111320.0 * math.cos(math.radians(lat)))
            poses.append("%s:%.6f,%.6f,25,%.1f,-12" % (name, plat, plon, (b + off + 180.0) % 360.0))
        tag = "fe%s_%s" % (arm, i)
        cmd = [sys.executable, os.path.join(WT, "verify", "roam", "fe_lmlib_tour.py"), "--tag", tag,
               "--lat", "%.6f" % lat, "--lon", "%.6f" % lon, "--poses", ";".join(poses)]
        if arm == "off":
            cmd += ["--extra", "TD5RE_ROAM_LM_LIB=0"]
        elif arm == "fix":              # the hand-made mesh drop-in fixture (verify/roam/fe_lmlib_fixture)
            cmd += ["--extra", "TD5RE_ROAM_LM_LIB_DIR=verify/roam/fe_lmlib_fixture"]
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=WT)
        ok = all(os.path.exists(os.path.join(WT, "log", "f4a_%s_%s.png" % (tag, p.split(":")[0]))) for p in poses)
        print("[%d/%d] %s %s" % (n, len(jobs), tag, "PASS" if ok else "FAIL"), flush=True)
        if not ok:
            print(r.stdout[-800:], r.stderr[-400:], flush=True)


if __name__ == "__main__":
    main()
