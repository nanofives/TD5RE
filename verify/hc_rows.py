"""hc_rows.py -- round H child HC: run selftest rows with extra CLI args and env, keep the outputs.

    py -3.12 -I verify/hc_rows.py --tag fc1_hi --rows fc1-roam-rt [--n 3] [--env K=V ...] [--arg --Width=1280 ...]

Each run writes verify/out/hc/<tag>_<i>/ (selftest_report.csv/.md, tickhash.csv, race/engine logs, any framedumps the
env put under that folder via the {OUT} placeholder: --env TD5RE_FRAMEDUMP={OUT}/fd_%d.png). Prints each row's
verdict, note and the final tick hash. Launch through the machine test slot:

    py -3.12 C:\\Users\\maria\\Desktop\\Proyectos\\.claude\\scripts\\testslot\\proyectos_test_slot.py \\
        py -3.12 -I verify/hc_rows.py ...

Launch rules: windowed, sent to the back without activation, unique window title, every inherited TD5RE_* cleared,
audio muted, only our own PID is ever killed. Runs are sequential (the selftest writes log/ relative to the cwd).
(A PowerShell runner would be the house style; .ps1 writes are blocked on this account.)
"""
import argparse
import csv
import ctypes
import os
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "hc")
sys.path.insert(0, os.path.join(WT, "verify"))
import tick_hash_diff  # noqa: E402

LOGS = ("selftest_report.csv", "selftest_report.md", "race.log", "engine.log", "frontend.log",
        "framestats.txt", "rt_diag.log", "d3d12_debug.log", "hitch.txt", "d3d12_dred.log", "gpu_d3d_debug.log",
        "d3d12_init.log", "roam_traffic_trace.csv")


def send_to_back(title):
    try:
        u = ctypes.windll.user32
        h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)   # HWND_BOTTOM, NOMOVE|NOSIZE|NOACTIVATE
            return True
    except Exception:
        pass
    return False


def one_run(tag, rows, envs, cli, timeout, exe, lane=None, ini_file=None):
    rd = os.path.join(OUT, tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    log = os.path.join(WT, "log")
    if lane:
        # a LANE: a copy of the exe (+ its ini files) in its own folder, so its log/ (next to the exe) is its own and
        # several launches can run at once; the cwd stays the worktree (assets resolve from the cwd)
        ld = os.path.join(OUT, "lanes", lane)
        os.makedirs(ld, exist_ok=True)
        if os.path.abspath(os.path.join(WT, exe)) != os.path.abspath(os.path.join(ld, "td5re.exe")):
            shutil.copyfile(os.path.join(WT, exe), os.path.join(ld, "td5re.exe"))
        for ini in ("td5re.ini", "td5re_input.ini", "td5re_progress.ini"):
            if os.path.exists(os.path.join(WT, ini)):
                shutil.copyfile(os.path.join(WT, ini), os.path.join(ld, ini))
        if ini_file:   # [round H HC] the row's ini-independence check: another td5re.ini in the lane
            shutil.copyfile(os.path.join(WT, ini_file), os.path.join(ld, "td5re.ini"))
        exe = os.path.join(ld, "td5re.exe")
        log = os.path.join(ld, "log")
    os.makedirs(log, exist_ok=True)
    for f in LOGS:
        try:
            os.remove(os.path.join(log, f))
        except OSError:
            pass
    title = "TD5RE hc " + tag
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_TICK_HASH": "1",
                "TD5RE_TICK_HASH_FILE": os.path.join(rd, "tickhash.csv"), "TD5RE_SELFTEST_ROWS": rows})
    for kv in envs:
        k, v = kv.split("=", 1)
        env[k] = v.replace("{OUT}", rd)
    args = [os.path.join(WT, exe), "--SelfTest=1", "--Windowed=1",
            "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"] + list(cli)
    t0 = time.time()
    p = subprocess.Popen(args, cwd=WT, env=env)
    sent = killed = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
        if time.time() - t0 > timeout:
            p.kill()          # our own PID only
            killed = True
            time.sleep(2)
            break
    for f in LOGS:
        src = os.path.join(log, f)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(rd, f))
    print(f"[run] {tag} {'KILLED(timeout)' if killed else 'exit ' + str(p.returncode)} after {int(time.time() - t0)} s",
          flush=True)
    return rd


def report(rd):
    p = os.path.join(rd, "selftest_report.csv")
    fin = {}
    hp = os.path.join(rd, "tickhash.csv")
    if os.path.exists(hp):
        for r in tick_hash_diff.load(hp):
            fin[r["row"]] = (len(r["ticks"]), tick_hash_diff.final_of(r))
    if not os.path.exists(p):
        print("  (no report)")
        return
    with open(p, newline="", errors="replace") as f:
        rdr = csv.reader(f)
        hdr = next(rdr, None) or []
        ik, iname, ist = hdr.index("kind"), hdr.index("name"), hdr.index("status")
        inote = hdr.index("note") if "note" in hdr else None
        for r in rdr:
            if len(r) <= max(ik, iname, ist) or r[ik] != "R":
                continue
            t, h = fin.get(r[iname], (0, "-"))
            print(f"  {r[iname]} {r[ist]} ticks={t} final={h} | {r[inote] if inote is not None else ''}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--rows", required=True)
    ap.add_argument("--n", type=int, default=1)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--arg", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--lane", default=None, help="run from a copy of the exe in verify/out/hc/lanes/<name>")
    ap.add_argument("--ini", default=None, help="with --lane: copy this file in as the lane's td5re.ini")
    a = ap.parse_args()
    for i in range(a.n):
        tag = a.tag if a.n == 1 else f"{a.tag}_{i}"
        lane = a.lane if (a.n == 1 or not a.lane) else f"{a.lane}_{i}"   # a just-closed exe can still be locked
        rd = one_run(tag, a.rows, a.env, a.arg, a.timeout, a.exe, lane, a.ini)
        report(rd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
