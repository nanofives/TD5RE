#!/usr/bin/env python3
"""Run named selftest rows (or a suite tier) in a clean environment and print one line per row.

[round I IA item 7] Every inherited TD5RE_* variable is cleared first (a knob left in the shell
changed what a row tested), except the allowlist below; knobs for this run go through --env.

  py -3.12 verify/selftest_rows.py --rows race-r1-baseline-min,ovr-speed-1x [--env TD5RE_X=1 ...]
  py -3.12 verify/selftest_rows.py --suite smoke|full
  options: --exe td5re.exe  --tag name (copies the report to log/selftest_report_<tag>.csv)
           --timeout 3600   --keep-env (do not clear TD5RE_*)

Exit code = the game's (0 all rows passed, 1 a row failed), 2 = launch problem.
Launches windowed, muted, at the bottom of the z-order (no focus steal).
"""
import argparse
import csv
import ctypes
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# The only TD5RE_* variables a caller's shell may pass through (machine facts, not test knobs).
ALLOW = {"TD5RE_NO_DIALOG", "TD5RE_WINDOW_TITLE"}


def clean_env(keep, extra):
    env = dict(os.environ)
    if not keep:
        for k in list(env):
            if k.upper().startswith("TD5RE_") and k.upper() not in ALLOW:
                del env[k]
    for kv in extra:
        k, _, v = kv.partition("=")
        env[k] = v
    env["TD5RE_NO_DIALOG"] = "1"
    return env


def send_to_back(pid, title, secs=20.0):
    """SetWindowPos(HWND_BOTTOM, no move/size/activate) on the game's window once it exists."""
    user32 = ctypes.windll.user32
    t0 = time.time()
    while time.time() - t0 < secs:
        hwnd = user32.FindWindowW(None, title)
        if not hwnd:
            # the selftest retitles its window per step: match by pid instead
            found = []

            @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
            def cb(h, _):
                p = ctypes.c_ulong()
                user32.GetWindowThreadProcessId(h, ctypes.byref(p))
                if p.value == pid and user32.IsWindowVisible(h):
                    found.append(h)
                return True
            user32.EnumWindows(cb, 0)
            hwnd = found[0] if found else 0
        if hwnd:
            user32.SetWindowPos(hwnd, 1, 0, 0, 0, 0, 0x13)
            return True
        time.sleep(0.25)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", default="")
    ap.add_argument("--suite", choices=["smoke", "full"], default=None)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--tag", default="")
    ap.add_argument("--timeout", type=int, default=7200)
    ap.add_argument("--keep-env", action="store_true")
    a = ap.parse_args()

    exe = os.path.join(ROOT, a.exe)
    if not os.path.exists(exe):
        print(f"exe not found: {exe}", flush=True)
        return 2
    # run a copy, so a rebuild of the exe can link while the rows run (logs still land next to it)
    run_exe = os.path.join(os.path.dirname(exe), f"_st_{a.tag or os.getpid()}.exe")
    shutil.copyfile(exe, run_exe)
    env = clean_env(a.keep_env, a.env)
    if a.rows:
        env["TD5RE_SELFTEST_ROWS"] = a.rows
    title = f"TD5RE SELFTEST rows {a.tag or os.getpid()}"
    env["TD5RE_WINDOW_TITLE"] = title
    args = [run_exe, "--SelfTest=1", "--Windowed=1", "--VSync=0", "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
    if a.suite == "full":
        args.append("--SelfTestSuite=1")
    logdir = os.path.join(os.path.dirname(exe), "log")   # the game writes its logs next to the exe
    rep = os.path.join(logdir, "selftest_report.csv")
    try:
        os.remove(rep)
    except OSError:
        pass
    print(f"[run] {os.path.basename(exe)} rows={a.rows or a.suite or 'smoke'} env={a.env}", flush=True)
    t0 = time.time()
    p = subprocess.Popen(args, cwd=ROOT, env=env)
    send_to_back(p.pid, title)
    while True:
        try:
            rc = p.wait(timeout=30)
            break
        except subprocess.TimeoutExpired:
            now = time.time()
            if now - t0 > a.timeout:
                print(f"[run] timeout after {a.timeout} s, stopping pid {p.pid}", flush=True)
                p.kill()
                return 2
            print(f"[wait] {int(now - t0)} s, pid {p.pid} running", flush=True)
    dt = time.time() - t0
    try:
        os.remove(run_exe)
    except OSError:
        pass
    if not os.path.exists(rep):
        print(f"[run] exit {rc} after {dt:.0f} s, NO REPORT", flush=True)
        return 2
    with open(rep, newline="", encoding="utf-8", errors="replace") as f:
        rows = list(csv.DictReader(f))
    for i, r in enumerate(rows):
        print(f"[{i + 1}/{len(rows)}] {r['name']} {r['status']}  {r['note']}", flush=True)
    if a.tag:
        shutil.copyfile(rep, os.path.join(logdir, f"selftest_report_{a.tag}.csv"))
    print(f"[run] exit {rc} after {dt:.0f} s, {len(rows)} rows", flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
