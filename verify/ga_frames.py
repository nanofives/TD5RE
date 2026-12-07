"""ga_frames.py -- round G GA item 4: the same pose at LIGHTING HIGH and MEDIUM (and single-knob variants).

    py -3.12 -I verify/ga_frames.py --tag hi --tier high [--track 0] [--ticks 260] [--env K=V ...] [--arg --X=1 ...]

AutoRace on --track with no opponents: slot 0 sits on the grid (AutoRace does not drive), chase camera, so the pose at a
given sim tick is the same in every run. TD5RE_FRAMEDUMP_TICKS writes verify/out/ga/frames/<tag>_<tick>.png; the run
quits itself (RaceTraceMaxSimTicks). Runs from a lane copy of the exe (verify/out/ga/lanes/<tag>) so it can go in
parallel with other launches. Windowed, sent to the back, all audio muted, own PID only. Ray tracing ON (TD5RE_RT
not cleared to 0), raster extras off."""
import argparse, ctypes, os, shutil, subprocess, sys, time
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "ga")
TIERS = {   # k_light_tier in main.c: quality rays res refl rng gi probe lights
    "high":   dict(Quality=1, ShadowRays=2, ShadowRes=1, ReflectionQuality=2, ReflectionRange=1, GIQuality=1, SunProbe=1, LightQuality=1),
    "medium": dict(Quality=1, ShadowRays=1, ShadowRes=0, ReflectionQuality=1, ReflectionRange=0, GIQuality=0, SunProbe=1, LightQuality=0),
}

def send_to_back(title):
    try:
        u = ctypes.windll.user32; h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013); return True
    except Exception:
        pass
    return False

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True); ap.add_argument("--tier", default="high", choices=list(TIERS))
    ap.add_argument("--track", type=int, default=0); ap.add_argument("--ticks", default="260")
    ap.add_argument("--env", action="append", default=[]); ap.add_argument("--arg", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=300)
    a = ap.parse_args()
    ld = os.path.join(OUT, "lanes", "fr_" + a.tag); fd = os.path.join(OUT, "frames")
    os.makedirs(ld, exist_ok=True); os.makedirs(fd, exist_ok=True)
    shutil.copyfile(os.path.join(WT, "td5re.exe"), os.path.join(ld, "td5re.exe"))
    for ini in ("td5re.ini", "td5re_input.ini", "td5re_progress.ini"):
        if os.path.exists(os.path.join(WT, ini)): shutil.copyfile(os.path.join(WT, ini), os.path.join(ld, ini))
    title = "TD5RE ga frames " + a.tag
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_FRAMEDUMP": os.path.join(fd, a.tag + "_%d.png"),
                "TD5RE_FRAMEDUMP_TICKS": a.ticks})
    for kv in a.env:
        k, v = kv.split("=", 1); env[k] = v
    last = max(int(t) for t in a.ticks.split(","))
    args = [os.path.join(ld, "td5re.exe"), "--Windowed=1", "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0",
            "--AutoRace=1", "--SkipIntro=1", f"--DefaultTrack={a.track}", "--DefaultOpponents=0", "--Traffic=0",
            "--Lighting=1", "--TutorialOverlay=0", "--VFX=0", "--WorldBillboards=0", "--WetRoads=0", "--StreetLights=0", "--FoliageAA=0",
            "--Width=1280", "--Height=720", f"--RaceTraceMaxSimTicks={last + 30}"]
    args += [f"--{k}={v}" for k, v in TIERS[a.tier].items()] + list(a.arg)
    t0 = time.time(); p = subprocess.Popen(args, cwd=WT, env=env); sent = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent: sent = send_to_back(title)
        if time.time() - t0 > a.timeout:
            p.kill(); break
    shots = sorted(f for f in os.listdir(fd) if f.startswith(a.tag + "_"))
    print(f"[frames] {a.tag} tier={a.tier} exit={p.returncode} {int(time.time()-t0)} s: " + ", ".join(os.path.join(fd, s) for s in shots), flush=True)
    for f in ("engine.log",):
        src = os.path.join(ld, "log", f)
        if os.path.exists(src): shutil.copyfile(src, os.path.join(fd, a.tag + "_" + f))

if __name__ == "__main__":
    sys.exit(main())
