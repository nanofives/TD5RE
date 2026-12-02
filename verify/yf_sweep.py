#!/usr/bin/env python3
"""[round Y YF] Generate the auto track (slot 60) for a list of seeds, one launch
each, and keep race.log + MODELS.DAT + MESHTAG.BIN per seed.

Synchronous build (TD5RE_AUTOTRACK_STREAM=0, so MODELS.DAT is complete before the
race starts), no reuse, and --RaceTraceMaxSimTicks so the game quits CLEANLY a
few ticks into the race (race.log only flushes on a clean shutdown).

Every TD5RE_* variable of the caller is dropped first (they persist in a shell).
Extra knobs: --env KEY=VAL (repeatable). The window is sent to the back.

    py -3.12 verify/yf_sweep.py --out <dir> --seeds 99991,20260901 [--env K=V]
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import os
import shutil
import subprocess
import sys
import time

EXE = ["td5re.exe"]
GFX = ["--Windowed=1", "--Lighting=0", "--Quality=0", "--SunShadows=0",
       "--Reflections=0", "--WetRoads=0", "--StreetLights=0", "--CarLights=0",
       "--LegacyShadows=0", "--GIQuality=0", "--ShadowRays=0",
       "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]


def send_to_back(pid: int) -> None:
    user32 = ctypes.windll.user32
    found = []
    PROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def cb(hwnd, _lp):
        p = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(p))
        if p.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True
    user32.EnumWindows(PROC(cb), 0)
    for h in found:
        user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x13)


def run_seed(wt_root: str, seed: str, out: str, extra: dict, timeout: int,
             ticks: int, tag: str) -> None:
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("TD5RE_")}
    env.update({
        "TD5RE_AUTOTRACK_SEED": seed,
        "TD5RE_AUTOTRACK_STREAM": "0",
        "TD5RE_AUTOTRACK_REUSE": "0",
        "TD5RE_RT": "0",
        "TD5RE_WINDOW_TITLE": "TD5RE yf-sweep %s %s" % (tag, seed),
    })
    env.update(extra)
    log = os.path.join(wt_root, "log", "race.log")
    for f in ("race.log", "engine.log"):
        p = os.path.join(wt_root, "log", f)
        if os.path.exists(p):
            os.remove(p)
    lvl = os.path.join(wt_root, "re", "assets", "levels", "level090")
    if os.path.isdir(lvl):
        shutil.rmtree(lvl)
    args = [os.path.join(wt_root, EXE[0]), "--AutoRace=1", "--SkipIntro=1",
            "--DefaultTrack=60", "--VSync=0",
            "--RaceTraceMaxSimTicks=%d" % ticks] + GFX
    t0 = time.time()
    p = subprocess.Popen(args, cwd=wt_root, env=env)
    for _ in range(20):
        time.sleep(0.5)
        send_to_back(p.pid)
    try:
        rc = p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()            # PID-scoped: only the process this script started
        rc = "TIMEOUT"
    dt = time.time() - t0
    dst = os.path.join(out, "%s_%s" % (tag, seed))
    os.makedirs(dst, exist_ok=True)
    if os.path.exists(log):
        shutil.copy(log, os.path.join(dst, "race.log"))
    for f in ("MODELS.DAT", "MESHTAG.BIN", "STRIP.DAT", "GENSTAMP.TXT"):
        q = os.path.join(lvl, f)
        if os.path.exists(q):
            shutil.copy(q, os.path.join(dst, f))
    print("[seed %s] %s rc=%s %.0fs -> %s" % (seed, tag, rc, dt, dst), flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--seeds", required=True)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--tag", default="run")
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--ticks", type=int, default=30)
    ap.add_argument("--exe", default="td5re.exe")
    a = ap.parse_args()
    EXE[0] = a.exe
    wt_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    extra = dict(kv.split("=", 1) for kv in a.env)
    seeds = [s for s in a.seeds.split(",") if s]
    os.makedirs(a.out, exist_ok=True)
    for i, s in enumerate(seeds):
        print("[%d/%d] seed %s start" % (i + 1, len(seeds), s), flush=True)
        run_seed(wt_root, s, a.out, extra, a.timeout, a.ticks, a.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
