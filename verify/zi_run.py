"""zi_run.py -- round Z integration (ZI): selftest launches in parallel LANES, with the per-tick state hash.

    py -3.12 -I verify/zi_run.py run --tag T [--rows a,b] [--suite smoke|full] [--lane 0..N] [--hash 1|2]
                                     [--exe path] [--extra K=V ...] [--arg --Key=V ...] [--timeout s]
    py -3.12 -I verify/zi_run.py table --tags a,b,c        # per row: verdict + final tick hash, side by side
    py -3.12 -I verify/zi_run.py rows --tag T              # the R rows of one run, verbatim (name, status, note)

A LANE is a directory with its own copy of the runtime tree (re/, inputscripts/, horns/, td5re.ini.default,
the pending list), so several launches can run at once without sharing log/, the selftest report (written
relative to the cwd), td5re.ini or the generated levels. Lane 0 is this worktree; lanes 1..N live under
$ZI_LANES (default: the session scratchpad). The exe is copied into the lane before each launch.

Every launch: through the machine test slot, windowed, sent to the back, unique window title, every
inherited TD5RE_* cleared, all audio muted (--SFXVolume=0 --MusicVolume=0 --RadioVolume=0), and only our
own PID tree is ever killed. Output: verify/out/zi/<tag>/ (tickhash.csv, selftest_report.csv/.md, logs).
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
OUT = os.path.join(WT, "verify", "out", "zi")
LANES = os.environ.get("ZI_LANES", r"C:\Users\maria\AppData\Local\Temp\claude\357ecf53a9a7cb01"
                       r"\fd93337c-ea57-4f00-baa9-153b6317dd36\scratchpad")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
MUTE = ["--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
sys.path.insert(0, os.path.join(WT, "verify"))
import tick_hash_diff  # noqa: E402


def lane_dir(n):
    return WT if n == 0 else os.path.join(LANES, f"lane{n}")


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


def run(a):
    rd = os.path.join(OUT, a.tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    ld = lane_dir(a.lane)
    if not os.path.isdir(os.path.join(ld, "re", "assets")):
        sys.exit(f"lane {a.lane}: {ld} has no re/assets")
    exe_src = os.path.abspath(os.path.join(WT, a.exe))
    exe = os.path.join(ld, "td5re.exe") if a.lane else exe_src
    if a.lane:
        shutil.copyfile(exe_src, exe)
        pend = os.path.join(WT, "td5mod", "src", "td5re", "pending_to_test.csv")
        dst = os.path.join(ld, "td5mod", "src", "td5re")
        os.makedirs(dst, exist_ok=True)
        shutil.copyfile(pend, os.path.join(dst, "pending_to_test.csv"))
    log = os.path.join(ld, "log")
    os.makedirs(log, exist_ok=True)
    for f in os.listdir(log):
        if f.endswith((".csv", ".md", ".log", ".png")):
            try:
                os.remove(os.path.join(log, f))
            except OSError:
                pass
    title = f"TD5RE zi {a.tag}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_NO_DIALOG": "1",
                "TD5RE_TICK_HASH": str(a.hash), "TD5RE_TICK_HASH_FILE": os.path.join(rd, "tickhash.csv")})
    if a.rows:
        env["TD5RE_SELFTEST_ROWS"] = a.rows
    for kv in a.extra or []:
        k, v = kv.split("=", 1)
        env[k] = v
    args = [exe, "--SelfTest=1", "--Windowed=1", "--VSync=0"] + ([] if a.nomute else MUTE) + (a.arg or [])
    if a.suite == "full":
        args.append("--SelfTestSuite=1")
    t0 = time.time()
    p = subprocess.Popen([sys.executable, SLOT] + args, cwd=ld, env=env)
    sent = killed = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
        if time.time() - t0 > a.timeout:
            subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            killed = True
            time.sleep(2)
            break
    for f in os.listdir(log):
        if f.endswith((".csv", ".md", ".log")) and not f.startswith("race_trace_"):
            shutil.copyfile(os.path.join(log, f), os.path.join(rd, f))
    V = verdicts(rd)
    n = {s: sum(1 for v in V.values() if v[0] == s) for s in ("PASS", "WARN", "FAIL")}
    print(f"[run] {a.tag} lane{a.lane} {'KILLED(timeout)' if killed else 'exit ' + str(p.returncode)} after "
          f"{int(time.time() - t0)} s: {len(V)} R rows, PASS {n['PASS']} WARN {n['WARN']} FAIL {n['FAIL']}",
          flush=True)


GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0", "--StreetLights=0",
       "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0", "--ShadowRays=0", "--ReflectionQuality=0",
       "--CarShadows=0", "--VFX=0", "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]


def auto(a):
    """One AutoRace (not the selftest): PlayerIsAI slot 0 + field, RaceTrace on (fixed seed 0x1A2B3C4D),
    per-tick hash, ends after --ticks sim ticks. Low graphics, RT off, muted."""
    rd = os.path.join(OUT, a.tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    ld = lane_dir(a.lane)
    exe_src = os.path.abspath(os.path.join(WT, a.exe))
    exe = os.path.join(ld, "td5re.exe") if a.lane else exe_src
    if a.lane:
        shutil.copyfile(exe_src, exe)
    log = os.path.join(ld, "log")
    os.makedirs(log, exist_ok=True)
    for f in os.listdir(log):
        if f.endswith((".csv", ".md", ".log")):
            try:
                os.remove(os.path.join(log, f))
            except OSError:
                pass
    title = f"TD5RE zi {a.tag}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_NO_DIALOG": "1", "TD5RE_RT": "0",
                "TD5RE_TICK_HASH": str(a.hash), "TD5RE_TICK_HASH_FILE": os.path.join(rd, "tickhash.csv")})
    for kv in a.extra or []:
        k, v = kv.split("=", 1)
        env[k] = v
    if getattr(a, "plain", False):   # `launch`: only the given args + windowed, muted, low graphics
        args = [exe, "--Windowed=1", "--VSync=0", "--LogEnabled=1"] + MUTE + ([] if a.nogfx else GFX) + (a.arg or []) + a.args.split()
    else:
      args = [exe, "--AutoRace=1", "--SkipIntro=1", f"--DefaultTrack={a.track}", f"--DefaultReverse={a.reverse}",
            f"--DefaultOpponents={a.opponents}", f"--Traffic={a.traffic}", "--Cops=0", f"--Difficulty={a.difficulty}",
            "--PlayerIsAI=1", "--AutoThrottle=0", "--CarDamage=0", "--Windowed=1", "--VSync=0",
            "--Width=640", "--Height=360", "--LogEnabled=1", "--LogRace=1", "--RaceTrace=1", "--RaceTraceSlot=0",
            f"--RaceTraceMaxSimTicks={a.ticks}", "--RaceTraceMaxFrames=4000000", "--TraceModules=track",
            "--TraceStages=post_track", "--TraceFastForward=8"] + MUTE + GFX + (a.arg or []) + a.args.split()
    t0 = time.time()
    p = subprocess.Popen([sys.executable, SLOT] + args, cwd=ld, env=env)
    sent = killed = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
        if time.time() - t0 > a.timeout:
            subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            killed = True
            time.sleep(2)
            break
    for f in os.listdir(log):
        if f.endswith(".log"):
            shutil.copyfile(os.path.join(log, f), os.path.join(rd, f))
    F = finals(rd)
    print(f"[auto] {a.tag} lane{a.lane} {'KILLED(timeout)' if killed else 'exit ' + str(p.returncode)} after "
          f"{int(time.time() - t0)} s: " + ", ".join(f"{k} {v[0]} ticks {v[1]}" for k, v in F.items()), flush=True)


def report(rd):
    p = os.path.join(rd, "selftest_report.csv")
    if not os.path.exists(p):
        return [], []
    with open(p, newline="", errors="replace") as f:
        rdr = csv.reader(f)
        return next(rdr, []), list(rdr)


def verdicts(rd, kinds=("R",)):
    hdr, rows = report(rd)
    out = {}
    if not hdr:
        return out
    ik, iname, ist = hdr.index("kind"), hdr.index("name"), hdr.index("status")
    inote = hdr.index("note") if "note" in hdr else None
    for r in rows:
        if len(r) <= max(ik, iname, ist) or (kinds and r[ik] not in kinds):
            continue
        k = r[iname]
        i = 2
        while k in out:
            k = f"{r[iname]}#{i}"
            i += 1
        out[k] = (r[ist], r[inote] if inote is not None and inote < len(r) else "")
    return out


def finals(rd):
    p = os.path.join(rd, "tickhash.csv")
    out = {}
    if not os.path.exists(p):
        return out
    for r in tick_hash_diff.load(p):
        k = r["row"]
        i = 2
        while k in out:
            k = f"{r['row']}#{i}"
            i += 1
        out[k] = (len(r["ticks"]), tick_hash_diff.final_of(r))
    return out


def table(a):
    tags = a.tags.split(",")
    rds = [os.path.join(OUT, t) for t in tags]
    V = [verdicts(rd) for rd in rds]
    F = [finals(rd) for rd in rds]
    names = []
    for d in V + F:
        for k in d:
            if k not in names:
                names.append(k)
    print("row | " + " | ".join(tags) + " | same")
    nd = 0
    for k in names:
        cells = []
        keys = []
        for v, f in zip(V, F):
            st = v.get(k, ("-", ""))[0]
            tk, fh = f.get(k, (0, "-"))
            cells.append(f"{st} {tk} {fh}")
            keys.append((st, tk, fh))
        same = "yes" if len(set(keys)) == 1 else "NO"
        nd += same == "NO"
        print(f"{k} | " + " | ".join(cells) + f" | {same}")
    print(f"# {len(names)} rows, {nd} differ")


def rows_cmd(a):
    for k, (st, note) in verdicts(os.path.join(OUT, a.tag), kinds=None).items():
        print(f"{k}\t{st}\t{note}")


def main():
    ap = argparse.ArgumentParser()
    sp = ap.add_subparsers(dest="cmd", required=True)
    r = sp.add_parser("run")
    r.add_argument("--tag", required=True)
    r.add_argument("--rows", default="")
    r.add_argument("--suite", choices=["smoke", "full"], default="smoke")
    r.add_argument("--lane", type=int, default=0)
    r.add_argument("--hash", type=int, default=1)
    r.add_argument("--exe", default="td5re.exe")
    r.add_argument("--extra", nargs="*")
    r.add_argument("--arg", nargs="*")
    r.add_argument("--timeout", type=int, default=3000)
    r.add_argument("--nomute", action="store_true",
                   help="ONLY for a launch whose subject is audio (the harness mute itself)")
    u = sp.add_parser("auto")
    u.add_argument("--tag", required=True)
    u.add_argument("--lane", type=int, default=0)
    u.add_argument("--hash", type=int, default=1)
    u.add_argument("--exe", default="td5re.exe")
    u.add_argument("--track", type=int, default=0)
    u.add_argument("--reverse", type=int, default=0)
    u.add_argument("--opponents", type=int, default=5)
    u.add_argument("--traffic", type=int, default=1)
    u.add_argument("--difficulty", type=int, default=1)
    u.add_argument("--ticks", type=int, default=3000)
    u.add_argument("--extra", nargs="*")
    u.add_argument("--arg", nargs="*")
    u.add_argument("--timeout", type=int, default=1800)
    u.add_argument("--args", default="", help='extra game args as ONE string')
    la = sp.add_parser("launch")
    la.add_argument("--tag", required=True)
    la.add_argument("--lane", type=int, default=0)
    la.add_argument("--hash", type=int, default=0)
    la.add_argument("--exe", default="td5re.exe")
    la.add_argument("--extra", nargs="*")
    la.add_argument("--arg", nargs="*")
    la.add_argument("--timeout", type=int, default=600)
    la.add_argument("--args", default="", help='game args as ONE string: --args="--SkipIntro=1 --X=2"')
    la.add_argument("--nogfx", action="store_true", help="no low-graphics overrides (still muted)")
    la.set_defaults(plain=True)
    t = sp.add_parser("table")
    t.add_argument("--tags", required=True)
    w = sp.add_parser("rows")
    w.add_argument("--tag", required=True)
    a = ap.parse_args()
    {"run": run, "auto": auto, "launch": auto, "table": table, "rows": rows_cmd}[a.cmd](a)


if __name__ == "__main__":
    main()
