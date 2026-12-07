"""gc_rows.py -- round G GC: zc_rows.py (round Z ZC) with the engine log kept and the output under verify/out/gc_rows.
Run selftest rows (TD5RE_SELFTEST_ROWS) and print their report lines.

    py -3.12 -I verify/gc_rows.py --rows zc-smart-newcastle-shipped,zc-smart-line-bern-rev,zc-line-forced-tokyo [--env K=V,...]
           [--exe <exe>] [--repeat 3] [--tag name]

Each run: a scratch lane dir holds a copy of the exe (logs land next to the exe), cwd = the
worktree (assets), the launch goes through the machine test slot, the window is sent to the back,
TD5RE_TICK_HASH=1 so the final per-race tick hash is printed with the report rows.
Run ONE instance at a time: the selftest report is written to <cwd>/log.
(A PowerShell runner would be the house style; .ps1 writes are blocked on this account.)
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
    ap.add_argument("--env", default="")
    ap.add_argument("--exe", default=os.path.join(WT, "td5re.exe"))
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tag", default="gc")
    ap.add_argument("--timeout", type=int, default=900)
    a = ap.parse_args()
    out_dir = os.path.join(WT, "verify", "out", "gc_rows", a.tag)
    os.makedirs(out_dir, exist_ok=True)
    for rep in range(a.repeat):
        lane = tempfile.mkdtemp(prefix="gcrow_")
        exe = os.path.join(lane, "td5re.exe")
        shutil.copyfile(a.exe, exe)
        title = f"TD5RE gc rows {a.tag} {rep}"
        env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
        env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_SELFTEST_ROWS": a.rows, "TD5RE_TICK_HASH": "1",
                    "TD5RE_TICK_HASH_FILE": os.path.join(lane, "log", "tickhash.csv")})
        for kv in a.env.split(";" if ";" in a.env else ","):   # ";" when a value holds a comma (lat,lon)
            if "=" in kv:
                k, v = kv.split("=", 1)
                env[k if k.startswith("TD5RE_") else "TD5RE_" + k] = v
        t0 = time.time()
        p = subprocess.Popen([sys.executable, SLOT, exe, "--SelfTest=1", "--Windowed=1",
                              "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"], cwd=WT, env=env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sent = False
        while p.poll() is None:
            time.sleep(0.5)
            if not sent:
                sent = send_to_back(title)
            if time.time() - t0 > a.timeout:
                subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                break
        rd = os.path.join(out_dir, f"rep{rep}")
        os.makedirs(rd, exist_ok=True)
        for f in ("selftest_report.md", "selftest_report.csv", "race.log", "tickhash.csv", "frontend.log", "engine.log", "hitch.txt"):
            # the report is written relative to the CWD (worktree log/), the logs next to the exe
            src = os.path.join(WT if f.startswith("selftest_report") else lane, "log", f)
            if os.path.exists(src):
                shutil.copyfile(src, os.path.join(rd, f))
        finals = []
        th = os.path.join(rd, "tickhash.csv")
        if os.path.exists(th):
            for ln in open(th, errors="replace"):
                m = re.match(r"# end race (\d+) row=(\S+) ticks=(\d+) final=(\S+)", ln)
                if m:
                    finals.append(f"{m.group(2)} ticks={m.group(3)} final={m.group(4)}")
        rows = []
        csvp = os.path.join(rd, "selftest_report.md")
        if os.path.exists(csvp):
            for ln in open(csvp, errors="replace"):
                if any(r in ln for r in a.rows.split(",")):
                    rows.append(ln.strip())
        print(f"[{rep + 1}/{a.repeat}] {a.tag} exit={p.returncode} {int(time.time() - t0)}s", flush=True)
        for r in rows:
            print("   row:", r[:300])
        for f in finals:
            print("   hash:", f)
        shutil.rmtree(lane, ignore_errors=True)


if __name__ == "__main__":
    main()
