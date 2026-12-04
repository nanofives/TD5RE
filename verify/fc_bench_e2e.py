"""fc_bench_e2e.py -- round F child FC item 4: run the lighting benchmark end to end in a real boot.

    py -3.12 -I verify/fc_bench_e2e.py --tag e2e1 [--env K=V ...] [--arg=--Width=1920 ...] [--keep-ini]

Backs up td5re.ini, removes its [Lighting] Bench* keys, boots td5re.exe to the main menu with
TD5RE_RT_BENCH_FORCE=1 (dev: run the benchmark at the first main menu whatever the stored state), waits until the
benchmark writes [Lighting] BenchDone, lets the menu settle, closes the window (WM_CLOSE: a clean exit flushes the
logs), copies the logs + any framedumps to verify/out/fc/<tag>/, prints the stored result and the LIGHTING keys,
then restores td5re.ini (unless --keep-ini). Windowed, sent to the back, audio muted, only our own PID is killed.
Launch through the machine test slot (an RT launch).
"""
import argparse
import ctypes
import os
import re
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INI = os.path.join(WT, "td5re.ini")
LOGS = ("engine.log", "frontend.log", "race.log", "framestats.txt", "d3d12_debug.log")


def find_window(title):
    return ctypes.windll.user32.FindWindowW(None, title)


def ini_section(text, name):
    m = re.search(r"^\[" + re.escape(name) + r"\]\s*$(.*?)(?=^\[|\Z)", text, re.M | re.S)
    return m.group(1) if m else ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--arg", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--keep-ini", action="store_true")
    ap.add_argument("--no-force", action="store_true", help="do not set TD5RE_RT_BENCH_FORCE (the run must come from the button)")
    ap.add_argument("--fresh", action="store_true", help="also remove [Display] AutoPerfChecked: boot as a new install")
    ap.add_argument("--wait-done", type=float, default=0.0, help="no BenchDone expected: close after this many seconds")
    a = ap.parse_args()
    rd = os.path.join(WT, "verify", "out", "fc", a.tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    backup = INI + ".fc_e2e_backup"
    shutil.copyfile(INI, backup)
    try:
        txt = open(INI, encoding="utf-8", errors="replace").read()
        txt = re.sub(r"^Bench[A-Za-z]*=.*\n?", "", txt, flags=re.M)
        if a.fresh:
            txt = re.sub(r"^AutoPerfChecked=.*\n?", "", txt, flags=re.M)
        open(INI, "w", encoding="utf-8").write(txt)
        for f in LOGS:
            try:
                os.remove(os.path.join(WT, "log", f))
            except OSError:
                pass
        title = "TD5RE fc e2e " + a.tag
        env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
        env.update({"TD5RE_WINDOW_TITLE": title})
        if not a.no_force:
            env["TD5RE_RT_BENCH_FORCE"] = "1"
        for kv in a.env:
            k, v = kv.split("=", 1)
            env[k] = v.replace("{OUT}", rd)
        args = [os.path.join(WT, "td5re.exe"), "--Windowed=1", "--SkipIntro=1",
                "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"] + a.arg
        t0 = time.time()
        p = subprocess.Popen(args, cwd=WT, env=env)
        sent = False
        done_at = None
        result = "TIMEOUT"
        while p.poll() is None and time.time() - t0 < a.timeout:
            time.sleep(0.5)
            h = find_window(title)
            if h and not sent:
                ctypes.windll.user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x13)
                sent = True
            cur = open(INI, encoding="utf-8", errors="replace").read()
            m = re.search(r"^BenchDone=(\d+)", ini_section(cur, "Lighting"), re.M)
            if m and done_at is None:
                done_at = time.time()
                result = "BenchDone=" + m.group(1)
                print(f"[e2e] {result} after {done_at - t0:.1f} s", flush=True)
            if done_at is not None and time.time() - done_at > 4.0:
                break
            if a.wait_done and done_at is None and time.time() - t0 > a.wait_done:
                result = "no BenchDone in %.0f s" % a.wait_done
                break
        h = find_window(title)
        if h and p.poll() is None:
            ctypes.windll.user32.PostMessageW(h, 0x0010, 0, 0)   # WM_CLOSE
        try:
            p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()   # our own PID only
            print("[e2e] did not close in 30 s: killed (logs may be partial)")
        for f in LOGS:
            src = os.path.join(WT, "log", f)
            if os.path.exists(src):
                shutil.copyfile(src, os.path.join(rd, f))
        cur = open(INI, encoding="utf-8", errors="replace").read()
        shutil.copyfile(INI, os.path.join(rd, "td5re.after.ini"))
        sec = ini_section(cur, "Lighting")
        print(f"[e2e] {a.tag}: {result}, exit {p.returncode}, wall {time.time() - t0:.1f} s")
        for line in sec.splitlines():
            if re.match(r"^(Bench\w*|Quality|ShadowRays|ShadowRes|ReflectionQuality|ReflectionRange|GIQuality)=", line):
                print("   ", line)
        for f in ("engine.log", "race.log", "frontend.log"):
            fp = os.path.join(rd, f)
            if os.path.exists(fp):
                for line in open(fp, encoding="utf-8", errors="replace"):
                    if "lighting benchmark" in line:
                        print("   ", line.rstrip()[:300])
    finally:
        if not a.keep_ini:
            shutil.copyfile(backup, INI)
        os.remove(backup)
    return 0


if __name__ == "__main__":
    sys.exit(main())
