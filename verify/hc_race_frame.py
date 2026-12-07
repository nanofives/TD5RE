"""hc_race_frame.py -- round H HC item 2: one race frame at a fixed sim tick, for a base / fix A/B on a race track.

    py -3.12 -I verify/hc_race_frame.py --tag base_t60 --exe verify/out/hc/base_td5re.exe --track 60 --tier med

Boots straight into the race (AutoRace, SkipIntro), dumps the frame at sim tick --tick (TD5RE_FRAMEDUMP_TICK) and quits
(RaceTraceMaxSimTicks). Windowed, sent to the back without activation, unique title, every inherited TD5RE_* cleared, audio
muted, only the PID it started is ever killed. Launch through the machine test slot. Writes verify/out/hc/race_<tag>.png.
"""
import argparse
import ctypes
import os
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "hc")
REST = ["--SunShadows=0", "--Reflections=0", "--WetRoads=0", "--StreetLights=0", "--CarLights=0", "--VFX=0",
        "--WorldBillboards=0", "--FoliageAA=0", "--LegacyShadows=0", "--CarShadows=0"]
TIERS = {"low": ["--Lighting=1", "--Quality=0", "--GIQuality=0"], "med": ["--Lighting=1", "--Quality=1", "--GIQuality=0"],
         "high": ["--Lighting=1", "--Quality=1", "--GIQuality=1"]}


def send_to_back(title):
    u = ctypes.windll.user32
    h = u.FindWindowW(None, title)
    if h:
        u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)
        return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--track", type=int, default=60)
    ap.add_argument("--tier", default="med", choices=sorted(TIERS))
    ap.add_argument("--tick", type=int, default=300)
    ap.add_argument("--timeout", type=int, default=400)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    png = os.path.join(OUT, f"race_{a.tag}.png")
    if os.path.exists(png):
        os.remove(png)
    title = "TD5RE hc race " + a.tag
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("TD5RE_")}
    env.update(TD5RE_WINDOW_TITLE=title, TD5RE_FRAMEDUMP=png, TD5RE_FRAMEDUMP_TICK=str(a.tick), TD5RE_AUTOTRACK_SEED="99991")
    args = [os.path.join(WT, a.exe), "--AutoRace=1", "--SkipIntro=1", f"--DefaultTrack={a.track}", "--Windowed=1",
            "--Width=1280", "--Height=720", "--TutorialOverlay=0", f"--RaceTraceMaxSimTicks={a.tick + 60}",
            "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"] + TIERS[a.tier] + REST
    t0 = time.time()
    p = subprocess.Popen(args, cwd=WT, env=env)
    sent = False
    while p.poll() is None and time.time() - t0 < a.timeout:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
    if p.poll() is None:
        p.kill()   # this PID only
    print(f"[1/1] {a.tag} {'PASS' if os.path.exists(png) else 'FAIL'} ({int(time.time() - t0)} s)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
