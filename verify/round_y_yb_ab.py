"""round_y_yb_ab.py -- round Y child YB: deterministic A/B traces for both items.

    py -3.12 -I verify/round_y_yb_ab.py run  --exp fwd    # item 1: Moscow + Newcastle, CLASSIC, knob 0 vs 1
    py -3.12 -I verify/round_y_yb_ab.py run  --exp edge   # item 2: Moscow traffic, re-pose 0 vs 1
    py -3.12 -I verify/round_y_yb_ab.py report --exp fwd|edge

Launch through the machine test slot:
    py -3.12 C:\\Users\\maria\\Desktop\\Proyectos\\.claude\\scripts\\testslot\\proyectos_test_slot.py \\
        py -3.12 -I verify/round_y_yb_ab.py run --exp fwd

Item 1 (UpdateRaceActors 0x00436A70, forward track component): TD5RE_AI_FWD_COMP_FAITHFUL=0 is the
previous formula, 1 (default) the original's. The airoute trace (post_ai) gives, per AI slot and
tick, fwd_comp, track_progress (span progress) and offset_bias (lateral offset). Both arms run with
the fixed RaceTrace seed, so every difference is the knob.

Item 2 (ProcessActorForwardCheckpointPass 0x004076C0): TD5RE_TRAFFIC_FWD_EDGE_REPOSE=0 is the old
one-tick-late push, 1 (default) re-poses at once. tools/frida_csv/traffic_edge_pen_port.csv
(--TrafficEdgePen=1) names the push ticks (call_id 2, pen < 0); the airoute trace (post_physics) shows
when span_raw / world_y / disp_yaw of that traffic car react.

(A PowerShell runner would be the house style; .ps1 writes are blocked on this account.)
Standing launch rules: windowed, sent to the back, RT off, minimum graphics, audio off, no sockets,
every inherited TD5RE_* cleared.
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
OUT = os.path.join(WT, "verify", "out", "round_y_yb")
GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0",
       "--StreetLights=0", "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0",
       "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]
TRACKS = {0: "moscow", 5: "newcastle"}
TEP = os.path.join(WT, "tools", "frida_csv", "traffic_edge_pen_port.csv")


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


def launch(name, env_extra, args_extra, ticks, timeout, ff, exe="td5re.exe"):
    log = os.path.join(WT, "log")
    os.makedirs(log, exist_ok=True)
    for f in os.listdir(log):
        if f.startswith("race_trace_") and f.endswith(".csv"):
            try:
                os.remove(os.path.join(log, f))
            except OSError:
                pass
    if os.path.exists(TEP):
        os.remove(TEP)
    title = "TD5RE yb " + name
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_RT": "0", "TD5RE_WINDOW_TITLE": title})
    env.update(env_extra)
    args = [os.path.join(WT, exe),
            "--AutoRace=1", "--SkipIntro=1", "--PlayerIsAI=1", "--AutoThrottle=0",
            "--Cops=0", "--CarDamage=0", "--Windowed=1", "--VSync=0",
            "--SFXVolume=0", "--MusicVolume=0", "--Width=640", "--Height=360",
            "--LogEnabled=1", "--LogRace=1",
            "--RaceTrace=1", "--RaceTraceSlot=-1",
            f"--RaceTraceMaxSimTicks={ticks}", "--RaceTraceMaxFrames=40000",
            "--TraceModules=airoute", f"--TraceFastForward={ff}"] + args_extra + GFX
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
    rd = os.path.join(OUT, name)
    os.makedirs(rd, exist_ok=True)
    for f in os.listdir(log):
        if f.startswith("race_trace_") and f.endswith(".csv"):
            shutil.copyfile(os.path.join(log, f), os.path.join(rd, f))
    for f in ("race.log", "engine.log"):
        if os.path.exists(os.path.join(log, f)):
            shutil.copyfile(os.path.join(log, f), os.path.join(rd, f))
    if os.path.exists(TEP):
        shutil.copyfile(TEP, os.path.join(rd, "traffic_edge_pen_port.csv"))
    print(f"[run] {name} {'KILLED(timeout)' if killed else 'exited'} after {int(time.time() - t0)} s",
          flush=True)


def runs(exp):
    if exp == "fwd":
        for trk in TRACKS:
            for arm in (0, 1):
                yield (f"fwd_{TRACKS[trk]}_k{arm}",
                       {"TD5RE_AI_MODEL": "0", "TD5RE_AI_FWD_COMP_FAITHFUL": str(arm)},
                       [f"--DefaultTrack={trk}", "--DefaultOpponents=5", "--Traffic=3",
                        "--TraceStages=post_ai"])
    else:
        for arm in (0, 1):
            yield (f"edge_moscow_r{arm}",
                   {"TD5RE_AI_MODEL": "0", "TD5RE_TRAFFIC_FWD_EDGE_REPOSE": str(arm)},
                   ["--DefaultTrack=0", "--DefaultOpponents=5", "--Traffic=3",
                    "--TrafficEdgePen=1", "--TraceStages=post_physics"])


def load_airoute(name):
    p = os.path.join(OUT, name, "race_trace_airoute.csv")
    rows = {}
    if not os.path.exists(p):
        return rows
    with open(p, newline="") as f:
        for r in csv.DictReader(f):
            rows[(int(r["sim_tick"]), r["stage"], int(r["slot"]))] = r
    return rows


def report_fwd():
    for trk, tname in TRACKS.items():
        a, b = load_airoute(f"fwd_{tname}_k0"), load_airoute(f"fwd_{tname}_k1")
        if not a or not b:
            print(f"[fwd] {tname}: missing trace(s) ({len(a)} / {len(b)} rows)")
            continue
        keys = sorted(set(a) & set(b))
        print(f"[fwd] {tname}: {len(keys)} common rows")
        for slot in range(1, 6):
            ks = [k for k in keys if k[2] == slot]
            if not ks:
                continue
            first = {}
            ndiff = {}
            mx = {}
            for k in ks:
                for col in ("fwd_comp", "track_progress", "offset_bias", "span_raw"):
                    d = abs(int(a[k][col]) - int(b[k][col]))
                    if d:
                        first.setdefault(col, k[0])
                        ndiff[col] = ndiff.get(col, 0) + 1
                        mx[col] = max(mx.get(col, 0), d)
            parts = []
            for col in ("fwd_comp", "track_progress", "offset_bias", "span_raw"):
                if col in first:
                    parts.append(f"{col}: first tick {first[col]}, {ndiff[col]}/{len(ks)} ticks differ, max {mx[col]}")
                else:
                    parts.append(f"{col}: identical")
            print(f"  slot {slot}: " + "; ".join(parts))
        # per-tick excerpt for slot 1 around the first fwd_comp divergence
        ks = [k for k in keys if k[2] == 1]
        ft = next((k[0] for k in ks if a[k]["fwd_comp"] != b[k]["fwd_comp"]), None)
        if ft is not None:
            print(f"  slot 1 excerpt (k0 | k1): tick fwd_comp track_progress offset_bias span_raw")
            for k in ks:
                if ft - 2 <= k[0] <= ft + 6:
                    print("   ", k[0], *(f"{a[k][c]}|{b[k][c]}" for c in
                                         ("fwd_comp", "track_progress", "offset_bias", "span_raw")))


def report_edge():
    for arm in (0, 1):
        name = f"edge_moscow_r{arm}"
        tep = os.path.join(OUT, name, "traffic_edge_pen_port.csv")
        air = load_airoute(name)
        if not os.path.exists(tep):
            print(f"[edge] {name}: no traffic_edge_pen_port.csv")
            continue
        pushes = []
        with open(tep, newline="") as f:
            for r in csv.DictReader(f):
                if r["call_id"] == "2" and int(r["pen_orig"]) < 0:
                    pushes.append((int(r["sim_tick"]), int(r["slot"]), int(r["span_idx"])))
        print(f"[edge] {name}: {len(pushes)} forward-edge pushes")
        for (t, slot, span) in pushes[:6]:
            line = [f"tick {t} slot {slot} span_at_test {span}:"]
            for dt in (0, 1):
                r = air.get((t + dt, "post_physics", slot))
                if r:
                    line.append(f"post_physics@{t + dt} span_raw={r['span_raw']} y={r['world_y']} yaw={r['disp_yaw']}")
            print("   ", " ".join(line))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("run", "report"))
    ap.add_argument("--exp", choices=("fwd", "edge"), required=True)
    ap.add_argument("--ticks", type=int, default=3000)
    ap.add_argument("--ff", default="8")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--extra", default="", help="extra CLI args for every launch, space separated (e.g. --StartSpanOffset=-75)")
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    if a.mode == "run":
        rl = list(runs(a.exp))
        for i, (name, env, extra) in enumerate(rl, 1):
            launch(name, env, extra + a.extra.split(), a.ticks, a.timeout, a.ff, a.exe)
            print(f"[{i}/{len(rl)}] {name} DONE", flush=True)
    (report_fwd if a.exp == "fwd" else report_edge)()


if __name__ == "__main__":
    sys.exit(main())
