"""ya_ab.py -- round Y YA: fixed-seed race A/B runner (one launch per --runs entry).

    py -3.12 -I verify/ya_ab.py --tag att --runs "on:POSE_WHEEL_ATTITUDE=1|POSE_ATT_LOG=1,off:POSE_WHEEL_ATTITUDE=0|POSE_ATT_LOG=1"

Each run: AutoRace, all-AI field (--PlayerIsAI=1 unless --human), RaceTrace on every slot,
fixed seed, quits itself at --ticks sim ticks (clean exit, logs flush). Keeps
    verify/out/ya_<tag>/<run>/race.log + race_trace_*.csv
Launch rules (COMMON.md): windowed, sent to the back, RT off, minimum graphics, audio off.
Every inherited TD5RE_* is cleared; knobs reach the game only via the run spec.
(A PowerShell runner is the house style; .ps1 writes are blocked on this account.)
"""
import argparse
import ctypes
import os
import shutil
import subprocess
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0",
       "--StreetLights=0", "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0",
       "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0"]


def send_to_back(title):
    try:
        u = ctypes.windll.user32
        h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)   # HWND_BOTTOM | NOSIZE|NOMOVE|NOACTIVATE
            return True
    except Exception:
        pass
    return False


def parse_kv(spec):
    out = {}
    for kv in spec.split("|"):
        if "=" not in kv:
            continue
        k, v = kv.split("=", 1)
        k = k.strip()
        if k:
            out[k if k.startswith("TD5RE_") else "TD5RE_" + k] = v.strip()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--runs", required=True, help="name:K=V|K=V,name2:...")
    ap.add_argument("--track", type=int, default=0)
    ap.add_argument("--seed", type=int, default=11)
    ap.add_argument("--ticks", type=int, default=1500)
    ap.add_argument("--opponents", type=int, default=5)
    ap.add_argument("--traffic", type=int, default=0)
    ap.add_argument("--players", type=int, default=1)
    ap.add_argument("--human", action="store_true", help="do not pass --PlayerIsAI=1")
    ap.add_argument("--modules", default="rotation,pose,controls")
    ap.add_argument("--stages", default="post_physics")
    ap.add_argument("--ff", default="8")
    ap.add_argument("--timeout", type=int, default=420)
    ap.add_argument("--args", default="", help="extra CLI args, space separated")
    ap.add_argument("--selftest", default="", help="comma list of selftest rows: run them instead of a race")
    a = ap.parse_args()

    log = os.path.join(WT, "log")
    out_root = os.path.join(WT, "verify", "out", "ya_" + a.tag)
    os.makedirs(log, exist_ok=True)
    os.makedirs(out_root, exist_ok=True)
    runs = [r for r in a.runs.split(",") if r.strip()]
    for i, r in enumerate(runs):
        name, _, spec = r.partition(":")
        for f in os.listdir(log):
            if f in ("race.log", "engine.log", "frontend.log", "selftest_report.md", "selftest_report.csv") or (f.startswith("race_trace_") and f.endswith(".csv")):
                for _ in range(20):
                    try:
                        os.remove(os.path.join(log, f))
                        break
                    except OSError:
                        time.sleep(0.3)
        title = f"TD5RE ya {a.tag} {name}"
        env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
        env["TD5RE_RT"] = "0"
        env["TD5RE_RACE_SEED"] = str(a.seed)
        env["TD5RE_WINDOW_TITLE"] = title
        env.update(parse_kv(spec))
        if a.selftest:
            env["TD5RE_SELFTEST_ROWS"] = a.selftest
            args = [os.path.join(WT, "td5re.exe"), "--SelfTest=1", "--SelfTestSuite=1", "--Windowed=1",
                    "--LogEnabled=1", "--LogRace=1"]
        else:
          args = [os.path.join(WT, "td5re.exe"),
                "--AutoRace=1", "--SkipIntro=1", f"--DefaultTrack={a.track}",
                f"--DefaultOpponents={a.opponents}", f"--DefaultPlayers={a.players}",
                f"--Traffic={a.traffic}", "--Cops=0",
                "--AutoThrottle=0", "--CarDamage=0", "--Collisions=1", "--Windowed=1", "--VSync=0",
                "--SFXVolume=0", "--MusicVolume=0", "--Width=640", "--Height=360", "--RenderScale=50",
                "--LogEnabled=1", "--LogRace=1",
                "--RaceTrace=1", "--RaceTraceSlot=-1",
                f"--RaceTraceMaxSimTicks={a.ticks}", "--RaceTraceMaxFrames=4000000",
                f"--TraceModules={a.modules}", f"--TraceStages={a.stages}",
                f"--TraceFastForward={a.ff}"] + GFX
        if not a.human and not a.selftest:
            args.append("--PlayerIsAI=1")
        args += [x for x in a.args.split() if x]
        t0 = time.time()
        p = subprocess.Popen(args, cwd=WT, env=env)
        sent = killed = False
        while p.poll() is None:
            time.sleep(0.5)
            if not sent:
                sent = send_to_back(title)
            if time.time() - t0 > a.timeout:
                p.kill()          # our own PID only
                killed = True
                time.sleep(2)
                break
        rd = os.path.join(out_root, name)
        os.makedirs(rd, exist_ok=True)
        for f in os.listdir(log):
            if f in ("race.log", "engine.log", "frontend.log", "selftest_report.md", "selftest_report.csv") or (f.startswith("race_trace_") and f.endswith(".csv")):
                shutil.copyfile(os.path.join(log, f), os.path.join(rd, f))
        rows = {}
        for f in os.listdir(rd):
            if f.endswith(".csv"):
                with open(os.path.join(rd, f), encoding="utf-8", errors="replace") as fh:
                    rows[f] = sum(1 for _ in fh)
        print(f"[{i + 1}/{len(runs)}] {a.tag} {name} {'KILLED(timeout)' if killed else 'exited'} "
              f"after {int(time.time() - t0)}s rows={rows}", flush=True)
    print(f"out -> {out_root}")


if __name__ == "__main__":
    main()
