#!/usr/bin/env python3
"""hc_awning_tour.py -- round H HC item 2 (from fe_lmlib_tour.py): free-roam framedumps at a chosen lighting tier (verify/roam/f4a_tour.ps1 in Python, audio muted).

  python verify/roam/fe_lmlib_tour.py --tag museo --lat -34.9086 --lon -57.9263 \
      --poses "front:-34.9094,-57.9255,25,315,-12;top:-34.9086,-57.9263,180,0,-89" [--extra "TD5RE_ROAM_LM_LIB=0"]

Pose = name:lat,lon,height_above_ground_m,yaw_deg,pitch_deg (yaw 0 = north on the map). Same two launches as
f4a_tour.ps1: the pose generator (TD5RE_ROAM_RENDER_POSES), then --Roam=1 spawned at --lat/--lon with the free-cam
tour, windowed, sent to the back without activation, RT off + min graphics, SFX / music / radio at 0, and only the
PID this script started is ever killed. Writes log/f4a_<tag>_<pose>.png + a manifest.
"""
import argparse, ctypes, os, subprocess, sys, time

WT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0", "--StreetLights=0",
       "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0", "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0",
       "--VFX=0", "--WorldBillboards=0", "--FoliageAA=0"]
MUTE = ["--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]


def send_to_back(pid):
    user32 = ctypes.windll.user32
    found = []
    WNDENUMPROC = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)

    def cb(hwnd, _l):
        p = ctypes.c_ulong(0)
        user32.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(p))
        if p.value == pid and user32.IsWindowVisible(ctypes.c_void_p(hwnd)):
            found.append(hwnd)
        return True
    user32.EnumWindows(WNDENUMPROC(cb), 0)
    for h in found:
        user32.SetWindowPos(ctypes.c_void_p(h), ctypes.c_void_p(1), 0, 0, 0, 0, 0x0013)
    return bool(found)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--lat", type=float, required=True)
    ap.add_argument("--lon", type=float, required=True)
    ap.add_argument("--poses", required=True)
    ap.add_argument("--extra", default="")
    ap.add_argument("--gfx", default="", help="replace the min-graphics flags, space separated")
    ap.add_argument("--rt", default="0", help="TD5RE_RT value, '' = leave unset")
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--out", default=os.path.join(WT, "log"))
    ap.add_argument("--dwell", type=int, default=240)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    a = ap.parse_args()
    exe = os.path.join(WT, a.exe)
    os.makedirs(a.out, exist_ok=True)
    base = {k: v for k, v in os.environ.items() if not k.upper().startswith("TD5RE_")}
    pose = os.path.join(a.out, "f4a_%s_poses.txt" % a.tag)
    lines = ["%s_%s" % (a.tag, p.strip()) for p in a.poses.split(";") if p.strip()]
    names = [l.split(":")[0] for l in lines]
    with open(pose, "w", encoding="ascii", newline="\r\n") as f:
        f.write("\n".join(lines) + "\n")
    ll = "%.6f,%.6f" % (a.lat, a.lon)
    env = dict(base, TD5RE_ROAM_RENDER_POSES=pose, TD5RE_ROAM_RENDER_POSES_SPAWN=ll)
    subprocess.run([exe], cwd=WT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=300)
    tour = pose + ".tour.txt"
    if not os.path.exists(tour):
        sys.exit("pose generator wrote nothing")
    for n in names:
        q = os.path.join(a.out, "f4a_%s.png" % n)
        if os.path.exists(q):
            os.remove(q)
    manifest = os.path.join(a.out, "f4a_%s_manifest.csv" % a.tag)
    if os.path.exists(manifest):
        os.remove(manifest)
    env = dict(base, TD5RE_D3D12_CAPTURE="1", TD5RE_WINDOW_TITLE="TD5RE hc-awning %s" % a.tag,
               TD5RE_FREECAM_TOUR_FAST="1", TD5RE_FREECAM_TOUR_NOWAIT="1", TD5RE_FREECAM_TOUR_FILE=tour,
               TD5RE_FREECAM_TOUR_PATH=os.path.join(a.out, "f4a_%s.png").replace("\\", "/"),
               TD5RE_FREECAM_TOUR_MANIFEST=manifest.replace("\\", "/"), TD5RE_FREECAM_TOUR_DWELL=str(a.dwell))
    if a.rt != "":
        env["TD5RE_RT"] = a.rt
    for kv in [x for x in a.extra.replace(";", "|").split("|") if "=" in x]:
        k, v = kv.split("=", 1)
        env[k.strip()] = v.strip()
    args = [exe, "--Roam=1", "--RoamSpawn=" + ll, "--SkipIntro=1", "--CarDamage=0", "--Windowed=1", "--VSync=0",
            "--TutorialOverlay=0",   # [round G GC] the first-race controls card covered every frame of a fresh tree
            "--Width=%d" % a.width, "--Height=%d" % a.height] + (a.gfx.split() if a.gfx else GFX) + MUTE
    for f in ("race.log", "engine.log", "frontend.log"):
        try:
            os.remove(os.path.join(WT, "log", f))
        except OSError:
            pass
    t0 = time.time()
    p = subprocess.Popen(args, cwd=WT, env=env)
    print("pid=%d tag=%s" % (p.pid, a.tag))
    sent = False
    while p.poll() is None and time.time() - t0 < a.timeout:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(p.pid)
    killed = p.poll() is None
    if killed:
        p.kill()                     # this PID only
        p.wait(10)
    print("game %s after %d s" % ("KILLED at timeout" if killed else "exited cleanly", time.time() - t0))
    for f in ("engine.log", "race.log"):
        src = os.path.join(WT, "log", f)
        if os.path.exists(src):
            with open(src, "rb") as fi, open(os.path.join(a.out, "f4a_%s_%s" % (a.tag, f)), "wb") as fo:
                fo.write(fi.read())
    for n in names:
        q = os.path.join(a.out, "f4a_%s.png" % n)
        print("  %s: %s" % (n, ("%d bytes" % os.path.getsize(q)) if os.path.exists(q) else "MISSING"))


if __name__ == "__main__":
    main()
