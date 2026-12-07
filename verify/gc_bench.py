"""gc_bench.py -- round G GC item 6: run the LIGHTING benchmark once and print the tier it picks.

    py -3.12 -I verify/gc_bench.py --tag real [--target 60] [--exe <exe>] [--width 1920 --height 1080]

One launch through the machine test slot, from a scratch lane (exe copy, its own td5re.ini and log), RT on, audio
muted, window sent to the back. TD5RE_RT_BENCH_FORCE=1 (dev) starts the benchmark at the first main menu frame; the
runner waits for [Lighting] BenchDone in the lane's td5re.ini, closes the window with WM_CLOSE (a clean exit flushes
the logs) and prints the benchmark's log lines (target fps, budget, MEDIUM / HIGH RT p95, the tier).
A PowerShell runner would be the house style; .ps1 writes are blocked on this account.
"""
import argparse
import ctypes
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"


def find(title):
    try:
        return ctypes.windll.user32.FindWindowW(None, title)
    except Exception:
        return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--target", type=int, default=None)
    ap.add_argument("--exe", default=os.path.join(WT, "td5re.exe"))
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--timeout", type=int, default=600)
    a = ap.parse_args()
    out = os.path.join(WT, "verify", "out", "gc_bench", a.tag)
    os.makedirs(out, exist_ok=True)
    lane = tempfile.mkdtemp(prefix="gcbench_")
    exe = os.path.join(lane, "td5re.exe")
    shutil.copyfile(a.exe, exe)
    title = f"TD5RE gc bench {a.tag}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_RT_BENCH_FORCE": "1"})
    if a.target is not None:
        env["TD5RE_RT_BENCH_TARGET_FPS"] = str(a.target)
    args = [exe, "--Windowed=1", "--SkipIntro=1", f"--Width={a.width}", f"--Height={a.height}",
            "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0", "--LogEnabled=1"]
    t0 = time.time()
    p = subprocess.Popen([sys.executable, SLOT] + args, cwd=WT, env=env,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ini = os.path.join(lane, "td5re.ini")
    sent = closed = False
    done_at = None
    while p.poll() is None:
        time.sleep(1.0)
        h = find(title)
        if h and not sent:
            ctypes.windll.user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)
            sent = True
        if done_at is None and os.path.exists(ini):
            try:
                txt = open(ini, errors="replace").read()
            except OSError:
                txt = ""
            if re.search(r"^BenchDone\s*=\s*[12]", txt, re.M):
                done_at = time.time()
        if done_at is not None and not closed and time.time() - done_at > 3.0 and h:
            ctypes.windll.user32.PostMessageW(h, 0x0010, 0, 0)   # WM_CLOSE: a clean exit flushes the logs
            closed = True
        if time.time() - t0 > a.timeout:
            subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            print(f"[1/1] {a.tag} TIMEOUT", flush=True)
            break
    for f in ("engine.log", "frontend.log", "race.log"):
        src = os.path.join(lane, "log", f)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(out, f))
    if os.path.exists(ini):
        shutil.copyfile(ini, os.path.join(out, "td5re.ini"))
    lines = []
    for f in ("engine.log", "frontend.log", "race.log"):
        pth = os.path.join(out, f)
        if os.path.exists(pth):
            for ln in open(pth, errors="replace"):
                if "lighting benchmark" in ln or "BenchTier" in ln:
                    lines.append(ln.rstrip()[:400])
    st = "PASS" if done_at is not None else "FAIL"
    print(f"[1/1] {a.tag} target={a.target} {int(time.time() - t0)}s {st}", flush=True)
    for ln in lines:
        print("   ", ln)
    if os.path.exists(ini):
        for ln in open(ini, errors="replace"):
            if ln.startswith("Bench"):
                print("    ini:", ln.rstrip())
    shutil.rmtree(lane, ignore_errors=True)


if __name__ == "__main__":
    main()
