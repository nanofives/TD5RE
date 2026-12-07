"""hb_rows.py -- round H HB: run named selftest rows in a private lane (own exe copy, own log dir).

    py -3.12 -u -I verify/hb_rows.py --rows police --tag pol_on --env AI_SMART_LINE_EXCLUDE=none [--exe X] [--suite]

Copies the exe into verify/out/hbrows/<tag>/ (logs land next to the exe), runs
  td5re.exe --SelfTest=1 [--SelfTestSuite=1] --Windowed=1 --VSync=0 + muted audio
through the machine test slot with TD5RE_SELFTEST_ROWS=<rows>, cwd = the worktree (assets), the window
sent to the back. Prints the report rows (log/selftest_report.md lines naming each row) and the final
tick hash lines of the rows when TD5RE_TICK_HASH is in --env.
"""
import argparse
import ctypes
import os
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"


def send_to_back(title):
    try:
        u = ctypes.windll.user32
        h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)
            return True
    except Exception:
        pass
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--env", default="")
    ap.add_argument("--exe", default=os.path.join(WT, "td5re.exe"))
    ap.add_argument("--suite", action="store_true")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--ini", default=None, help="copy this file over the lane's td5re.ini first")
    a = ap.parse_args()
    lane = os.path.join(WT, "verify", "out", "hbrows", a.tag)
    shutil.rmtree(lane, ignore_errors=True)
    os.makedirs(lane, exist_ok=True)
    exe = os.path.join(lane, "td5re.exe")
    shutil.copyfile(a.exe, exe)
    if a.ini:
        shutil.copyfile(a.ini, os.path.join(lane, "td5re.ini"))
    title = f"TD5RE hb rows {a.tag}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_SELFTEST_ROWS": a.rows})
    for kv in a.env.replace(";", ",").split(","):
        if "=" in kv:
            k, v = kv.split("=", 1)
            k = k.strip()
            env[k if k.startswith("TD5RE_") else "TD5RE_" + k] = v.strip()
    os.makedirs(os.path.join(lane, "log"), exist_ok=True)
    if "TD5RE_TICK_HASH" in env:
        env["TD5RE_TICK_HASH_FILE"] = os.path.join(lane, "log", "tickhash.csv")
    args = [exe, "--SelfTest=1", "--Windowed=1", "--VSync=0", "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
    if a.suite:
        args.append("--SelfTestSuite=1")
    t0 = time.time()
    p = subprocess.Popen([sys.executable, SLOT] + args, cwd=WT, env=env,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    sent = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
        if time.time() - t0 > a.timeout:
            subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            print("KILLED (timeout)", flush=True)
            break
    print(f"[{a.tag}] exit={p.returncode} {int(time.time() - t0)}s", flush=True)
    rep = os.path.join(lane, "log", "selftest_report.md")
    if os.path.exists(rep):
        for ln in open(rep, encoding="utf-8", errors="replace"):
            if any(r.strip() and r.strip() in ln for r in a.rows.split(",")) or ln.startswith("**") or "PASS" in ln[:40] or "FAIL" in ln[:40]:
                print(ln.rstrip()[:900])
    else:
        print("no report", rep)
    for f in ("engine.log", "race.log", "frontend.log"):
        fp = os.path.join(lane, "log", f)
        if os.path.exists(fp):
            for ln in open(fp, encoding="utf-8", errors="replace"):
                if "TICK HASH race" in ln:
                    print(ln.rstrip())


if __name__ == "__main__":
    main()
