"""ff_mods_screen.py -- round F FF: frame of the MODS screen with a fixture mods folder.

    py -3.12 -I verify/ff_mods_screen.py [--out log/ff_mods_screen.png] [--secs 14] [--exe td5re.exe]

Builds verify/out/ff_mods_screen/mods/ from docs/examples/mods (the two examples) plus one broken
mod, launches the game windowed at --StartScreen=58 (OPTIONS > MODS) with TD5RE_MODS_DIR pointing
there and TD5RE_FRAMEDUMP set, sends the window to the back, waits, then closes the window
(WM_CLOSE, logs flush) and kills only its own PID if it does not exit.
Launch through the machine test slot.
"""
import argparse
import ctypes
import os
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_window(title):
    try:
        return ctypes.windll.user32.FindWindowW(None, title)
    except Exception:
        return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join("log", "ff_mods_screen.png"))
    ap.add_argument("--secs", type=float, default=14.0)
    ap.add_argument("--exe", default="td5re.exe")
    a = ap.parse_args()

    root = os.path.join(WT, "verify", "out", "ff_mods_screen", "mods")
    if os.path.isdir(root):
        shutil.rmtree(root)
    ex = os.path.join(WT, "docs", "examples", "mods")
    for name in os.listdir(ex):
        shutil.copytree(os.path.join(ex, name), os.path.join(root, name))
    os.makedirs(os.path.join(root, "broken_mod"))
    with open(os.path.join(root, "broken_mod", "mod.json"), "w") as f:
        f.write('{"id": "broken_mod", "assets": "../../re"}')
    out = os.path.join(WT, a.out)
    if os.path.exists(out):
        os.remove(out)

    title = "TD5RE ff mods screen"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_MODS_DIR": root, "TD5RE_FRAMEDUMP": out,
                "TD5RE_RT": "0"})
    args = [os.path.join(WT, a.exe), "--Windowed=1", "--SkipIntro=1", "--StartScreen=58",
            "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0",
            "--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0",
            "--StreetLights=0", "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0",
            "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
            "--WorldBillboards=0", "--FoliageAA=0"]
    p = subprocess.Popen(args, cwd=WT, env=env)
    t0 = time.time()
    sent = False
    while p.poll() is None and time.time() - t0 < a.secs:
        time.sleep(0.5)
        if not sent:
            h = find_window(title)
            if h:
                ctypes.windll.user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)
                sent = True
    h = find_window(title)
    if h:
        ctypes.windll.user32.PostMessageW(h, 0x0010, 0, 0)   # WM_CLOSE
    try:
        p.wait(timeout=20)
    except subprocess.TimeoutExpired:
        p.kill()   # our own PID only
    print(f"[ff_mods_screen] exit {p.returncode}, frame {'written' if os.path.exists(out) else 'MISSING'}: {out}")
    return 0 if os.path.exists(out) else 1


if __name__ == "__main__":
    sys.exit(main())
