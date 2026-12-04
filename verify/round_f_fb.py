"""round_f_fb.py -- round F child FB: selftest rows (muted) with the per-tick state hash, 3x repeat tables.

    py -3.12 -I verify/round_f_fb.py run --tag police_a --rows police [--n 5] [--hash 2] [--extra K=V ...]
    py -3.12 -I verify/round_f_fb.py run --tag smoke1 --suite smoke          # the whole smoke suite
    py -3.12 -I verify/round_f_fb.py run --tag full1 --suite full            # the whole full suite
    py -3.12 -I verify/round_f_fb.py table --tags a_0,a_1,...                # per row: verdict + final hash

Each run writes verify/out/round_f_fb/<tag>_<i>/ (tickhash.csv, selftest_report.csv/.md, race.log,
engine.log). Compare two runs with verify/tick_hash_diff.py diff <a>/tickhash.csv <b>/tickhash.csv.

Launch through the machine test slot:
    py -3.12 C:\\Users\\maria\\Desktop\\Proyectos\\.claude\\scripts\\testslot\\proyectos_test_slot.py \\
        py -3.12 -I verify/round_f_fb.py run ...

(A PowerShell runner would be the house style; .ps1 writes are blocked on this account.)
Launch rules: windowed, sent to the back, unique window title, every inherited TD5RE_* cleared,
only our own PID is ever killed. Runs are sequential: the selftest writes log/ relative to the cwd.
"""
import argparse
import csv
import ctypes
import os
import re
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "round_f_fb")
sys.path.insert(0, os.path.join(WT, "verify"))
import tick_hash_diff  # noqa: E402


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


def one_run(tag, rows, suite, hashmode, extra, timeout, exe, cli=()):
    rd = os.path.join(OUT, tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    log = os.path.join(WT, "log")
    os.makedirs(log, exist_ok=True)
    for f in ("selftest_report.csv", "selftest_report.md", "race.log", "engine.log", "frontend.log"):
        try:
            os.remove(os.path.join(log, f))
        except OSError:
            pass
    title = "TD5RE fb " + tag
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_TICK_HASH": str(hashmode),
                "TD5RE_TICK_HASH_FILE": os.path.join(rd, "tickhash.csv")})
    if rows:
        env["TD5RE_SELFTEST_ROWS"] = rows
    for kv in extra:
        k, v = kv.split("=", 1)
        env[k] = v
    args = [os.path.join(WT, exe), "--SelfTest=1", "--Windowed=1", "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
    if suite == "full":
        args.append("--SelfTestSuite=1")
    args.extend(cli)   # [round F FB] e.g. --VSync=0 for timing runs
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
    for f in ("selftest_report.csv", "selftest_report.md", "race.log", "engine.log", "frontend.log"):
        src = os.path.join(log, f)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(rd, f))
    rc = p.returncode
    print(f"[run] {tag} {'KILLED(timeout)' if killed else 'exit ' + str(rc)} after {int(time.time() - t0)} s", flush=True)
    return rd


def verdicts(rd):
    out = {}
    p = os.path.join(rd, "selftest_report.csv")
    if not os.path.exists(p):
        return out
    with open(p, newline="", errors="replace") as f:
        rdr = csv.reader(f)
        hdr = next(rdr, None)
        if not hdr:
            return out
        try:
            ik, iname, ist = hdr.index("kind"), hdr.index("name"), hdr.index("status")
        except ValueError:
            return out
        inote = hdr.index("note") if "note" in hdr else None
        for r in rdr:
            if len(r) <= max(ik, iname, ist):
                continue
            if r[ik] != "R":
                continue
            out[r[iname]] = (r[ist], r[inote] if inote is not None and inote < len(r) else "")
    return out


def finals(rd):
    p = os.path.join(rd, "tickhash.csv")
    out = {}
    if not os.path.exists(p):
        return out
    for r in tick_hash_diff.load(p):
        key = r["row"]
        k = key
        i = 2
        while k in out:
            k = f"{key}#{i}"
            i += 1
        out[k] = (len(r["ticks"]), tick_hash_diff.final_of(r))
    return out


def table(tags):
    rds = [os.path.join(OUT, t) for t in tags]
    V = [verdicts(rd) for rd in rds]
    F = [finals(rd) for rd in rds]
    rows = []
    for d in V + F:
        for k in d:
            if k not in rows:
                rows.append(k)
    print("row | " + " | ".join(tags) + " | verdicts same | hashes same")
    nsame_v = nsame_h = 0
    for r in rows:
        cells = []
        vs, hs = [], []
        for v, f in zip(V, F):
            vv = v.get(r, ("-", ""))[0]
            ff = f.get(r)
            vs.append(vv)
            hs.append(ff)
            cells.append(f"{vv} {ff[0]}t {ff[1][:8]}" if ff else f"{vv} -")
        sv = len(set(vs)) == 1
        sh = len(set(hs)) == 1 and hs[0] is not None
        nsame_v += sv
        nsame_h += sh
        print(f"{r} | " + " | ".join(cells) + f" | {'yes' if sv else 'NO'} | {'yes' if sh else 'NO'}")
    print(f"rows {len(rows)}: verdicts identical {nsame_v}, final hashes identical {nsame_h}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("run", "table"))
    ap.add_argument("--tag")
    ap.add_argument("--tags")
    ap.add_argument("--rows", default="")
    ap.add_argument("--suite", choices=("rows", "smoke", "full"), default="rows")
    ap.add_argument("--n", type=int, default=1)
    ap.add_argument("--hash", type=int, default=1)
    ap.add_argument("--extra", action="append", default=[])
    ap.add_argument("--cli", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--exe", default="td5re.exe")
    a = ap.parse_args()
    if a.mode == "table":
        table(a.tags.split(","))
        return 0
    tags = []
    for i in range(a.n):
        t = f"{a.tag}_{i}" if a.n > 1 else a.tag
        one_run(t, a.rows if a.suite == "rows" else "", a.suite, a.hash, a.extra, a.timeout, a.exe, a.cli)
        tags.append(t)
    if len(tags) > 1:
        table(tags)
    return 0


if __name__ == "__main__":
    sys.exit(main())
