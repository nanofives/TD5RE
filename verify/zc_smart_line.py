"""zc_smart_line.py -- round Z ZC: SMART racing line evidence runs.

    py -3.12 -I verify/zc_smart_line.py run --tag base --exe <exe> --env AI_MODEL=1,AI_SMART_LINE=0 \
        --tracks stock,rev,td6,auto --traffic 0,3 --jobs 6
    py -3.12 -I verify/zc_smart_line.py report --a base --b line

Every race: 6-car ALL-AI field (--PlayerIsAI=1, 5 opponents), cops off, damage off, RaceTrace on
(fixed seed 0x1A2B3C4D unless --seed), TD5RE_TICK_HASH=1 (final per-tick hash kept), and the DEV
read-only stats TD5RE_AI_LINE_STATS=1: per slot the finish tick, stall episodes (< 24 u/t for 45
ticks after the launch), spin episodes (velocity 135 deg off the heading at speed, 3 ticks) and
wall-contact %. The race ends when it finishes (slot 0 crosses the line) or at --ticks.

Parallel lanes: logs go next to the exe (<exe_dir>/log), so every lane runs its own copy of the
exe from a scratch lane dir, with cwd = the worktree (assets). Every game launch goes through the
machine test slot (proyectos_test_slot.py). A PowerShell runner would be the house style; .ps1
writes are blocked on this account.

Track tokens: a DefaultTrack index ("5"), reverse ("0r"), groups: stock (0..18), rev (the 12
point-to-point tracks reversed), td6 (26 Pelton, 28 Lake Tahoe, 32 Paris, 33 New York), auto
(slot 60, TD5RE_AUTOTRACK_SEED=99991).
"""
import argparse
import concurrent.futures as cf
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "zc")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0",
       "--StreetLights=0", "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0",
       "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]
CIRCUITS = {4, 5, 6, 7, 16, 17, 18}
P2P = [0, 1, 2, 3, 8, 9, 10, 11, 12, 13, 14, 15]
TD6 = [26, 28, 32, 33]
NAMES = {0: "Moscow", 1: "Edinburgh", 2: "Sydney", 3: "BlueRidge", 4: "Jarash", 5: "Newcastle",
         6: "Maui", 7: "Courmayeur", 8: "Honolulu", 9: "Tokyo", 10: "Keswick", 11: "SanFrancisco",
         12: "Bern", 13: "Kyoto", 14: "Washington", 15: "Munich", 16: "Slot16", 17: "Slot17",
         18: "Slot18", 26: "Pelton", 28: "LakeTahoe", 32: "Paris", 33: "NewYork", 60: "Auto99991"}


def expand_tracks(spec):
    out = []
    for tok in spec.split(","):
        tok = tok.strip()
        if not tok:
            continue
        if tok == "stock":
            out += [str(t) for t in range(19)]
        elif tok == "rev":
            out += [f"{t}r" for t in P2P]
        elif tok == "td6":
            out += [str(t) for t in TD6]
        elif tok == "auto":
            out.append("60")
        else:
            out.append(tok)
    return out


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


def parse_env(s):
    e = {}
    for kv in (s or "").replace(";", ",").split(","):
        if "=" not in kv:
            continue
        k, v = kv.split("=", 1)
        k = k.strip()
        if not k.startswith("TD5RE_"):
            k = "TD5RE_" + k
        e[k] = v.strip()
    return e


STAT_RE = re.compile(r"line_stats: why=(\S+) slot=(\d+) fin=(\d+) fin_tick=(-?\d+) end_tick=(\d+) "
                     r"progress=(-?\d+) ring=(\d+) laps=(\d+) circuit=(\d+) stalls=(\d+) "
                     r"stall_ticks=(\d+) spins=(\d+) wall_pct=([\d.]+) line=(\d+)"
                     r"(?: launch_tick=(-?\d+) launch_prog=(-?\d+) fin_prog=(-?\d+))?")


def parse_run(rd):
    res = {"slots": {}, "why": None, "line_built": None, "stall_spans": [], "spin_spans": [], "mile": {}}
    p = os.path.join(rd, "race.log")
    if not os.path.exists(p):
        return res
    with open(p, encoding="utf-8", errors="replace") as f:
        for ln in f:
            m = STAT_RE.search(ln)
            if m:
                g = m.groups()
                res["why"] = g[0]
                res["slots"][int(g[1])] = dict(fin=int(g[2]), fin_tick=int(g[3]), end_tick=int(g[4]),
                                               progress=int(g[5]), ring=int(g[6]), laps=int(g[7]),
                                               circuit=int(g[8]), stalls=int(g[9]), stall_ticks=int(g[10]),
                                               spins=int(g[11]), wall=float(g[12]), line=int(g[13]),
                                               launch_tick=int(g[14] or 0), launch_prog=int(g[15] or 0),
                                               fin_prog=int(g[16] or 0))
                continue
            if "smart_line: built" in ln:
                res["line_built"] = ln.split("smart_line: built", 1)[1].strip()
            m = re.search(r"line_stats_mile: slot=(\d+) step=(\d+) k0=(\d+) ticks=([\d,]*)", ln)
            if m:
                res["mile"].setdefault(m.group(1), [])
                res["mile"][m.group(1)] += [int(x) for x in m.group(4).split(",") if x]
                res["mile_step"] = int(m.group(2))
                continue
            m = re.search(r"line_stats_stall: slot=(\d+) tick=(\d+) span=(-?\d+)(?: cov=(-?\d+))?", ln)
            if m:
                res["stall_spans"].append([int(x) if x is not None else -1 for x in m.groups()])
            m = re.search(r"line_stats_spin: slot=(\d+) tick=(\d+) span=(-?\d+)(?: cov=(-?\d+))?", ln)
            if m:
                res["spin_spans"].append([int(x) if x is not None else -1 for x in m.groups()])
    th = os.path.join(rd, "tickhash.csv")
    if os.path.exists(th):
        last = None
        n = 0
        with open(th, encoding="utf-8", errors="replace") as f:
            for ln in f:
                if ln.strip():
                    last = ln.strip()
                    n += 1
        res["tickhash_last"] = last
        res["tickhash_lines"] = n
    return res


def one_run(job):
    (tag, exe, env_extra, tok, traffic, diff, ticks, ff, seed, lane_root, laps, timeout, keep_hash) = job
    rev = tok.endswith("r")
    trk = int(tok.rstrip("r"))
    name = f"t{tok}_tr{traffic}_d{diff}"
    rd = os.path.join(OUT, tag, name)
    os.makedirs(rd, exist_ok=True)
    lane = tempfile.mkdtemp(prefix="zc_", dir=lane_root)
    lexe = os.path.join(lane, "td5re.exe")
    shutil.copyfile(exe, lexe)
    title = f"TD5RE zc {tag} {name}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_RT": "0", "TD5RE_WINDOW_TITLE": title, "TD5RE_AI_LINE_STATS": "1",
                "TD5RE_TICK_HASH": "1",
                "TD5RE_TICK_HASH_FILE": os.path.join(lane, "log", "tickhash.csv")})
    if seed is not None:
        env["TD5RE_RACE_SEED"] = str(seed)
    if trk == 60:
        env["TD5RE_AUTOTRACK_SEED"] = "99991"
    env.update(env_extra)
    args = [lexe, "--AutoRace=1", "--SkipIntro=1", f"--DefaultTrack={trk}",
            f"--DefaultReverse={1 if rev else 0}", "--DefaultOpponents=5", f"--Traffic={traffic}",
            "--Cops=0", f"--Difficulty={diff}", "--PlayerIsAI=1", "--AutoThrottle=0",
            # a fresh lane writes a default td5re.ini: pin the two race options the line runs assume
            # (round F FD: the defaults became checkpoint timers ON, which ends a slow race at 132 s)
            "--CheckpointTimers=0", "--Collisions=0",
            "--CarDamage=0", "--Windowed=1", "--VSync=0", "--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0",
            "--Width=640", "--Height=360", "--LogEnabled=1", "--LogRace=1",
            "--RaceTrace=1", "--RaceTraceSlot=0", f"--RaceTraceMaxSimTicks={ticks}",
            "--RaceTraceMaxFrames=4000000", f"--TraceModules={os.environ.get('ZC_TRACE_MODULES', 'track')}", f"--TraceStages={os.environ.get('ZC_TRACE_STAGES', 'post_track')}",
            f"--TraceFastForward={ff}"]
    if laps is not None:
        args.append(f"--Laps={laps}")
    if os.environ.get("ZC_HUMAN") == "1":
        # [round G GC item 2] slot 0 a scripted "human": human physics (UpdatePlayerVehicleDynamics), AutoThrottle
        # holds the gas, lane assist steers (the race-r7-lane-assist recipe)
        args = [x for x in args if x not in ("--PlayerIsAI=1", "--AutoThrottle=0")]
        args += ["--PlayerIsAI=0", "--AutoThrottle=1", "--LaneAssist=1"]
    args += GFX
    cmd = [sys.executable, SLOT] + args
    t0 = time.time()
    p = subprocess.Popen(cmd, cwd=WT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    sent = killed = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = send_to_back(title)
        if time.time() - t0 > timeout:
            # our own PID and its children (the slot wrapper -> the game), by PID, never by name
            subprocess.call(["taskkill", "/PID", str(p.pid), "/T", "/F"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            killed = True
            time.sleep(2)
            break
    for f in ("race.log", "engine.log", "tickhash.csv"):
        src = os.path.join(lane, "log", f)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(rd, f))
    if os.path.isdir(os.path.join(lane, "log")) and keep_hash:
        for f in os.listdir(os.path.join(lane, "log")):
            if f.startswith("race_trace_") and f.endswith(".csv"):
                shutil.copyfile(os.path.join(lane, "log", f), os.path.join(rd, f))
    res = parse_run(rd)
    if not keep_hash and os.path.exists(os.path.join(rd, "tickhash.csv")):
        os.remove(os.path.join(rd, "tickhash.csv"))
    res.update(name=name, tag=tag, track=tok, traffic=traffic, diff=diff, killed=killed,
               secs=int(time.time() - t0), env=env_extra)
    with open(os.path.join(rd, "result.json"), "w") as f:
        json.dump(res, f, indent=1)
    shutil.rmtree(lane, ignore_errors=True)
    s0 = res["slots"].get(0, {})
    st = sum(v["stalls"] for v in res["slots"].values())
    sp = sum(v["spins"] for v in res["slots"].values())
    return (f"{tag} {name} {'KILLED' if killed else 'ok'} {res['secs']}s why={res['why']} "
            f"s0fin={s0.get('fin_tick')} stalls={st} spins={sp} slots={len(res['slots'])}")


def cmd_run(a):
    env_extra = parse_env(a.env)
    toks = expand_tracks(a.tracks)
    lane_root = a.lanes or os.path.join(tempfile.gettempdir(), "zc_lanes")
    os.makedirs(lane_root, exist_ok=True)
    jobs = []
    for tok in toks:
        for tr in [int(x) for x in a.traffic.split(",")]:
            for d in [int(x) for x in a.diff.split(",")]:
                jobs.append((a.tag, os.path.abspath(a.exe), env_extra, tok, tr, d, a.ticks, a.ff,
                             a.seed, lane_root, a.laps, a.timeout, a.keep_hash))
    n = len(jobs)
    done = 0
    with cf.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        futs = [ex.submit(one_run, j) for j in jobs]
        for fu in cf.as_completed(futs):
            done += 1
            try:
                line = fu.result()
                st = "PASS"
            except Exception as e:
                line, st = f"error {e!r}", "FAIL"
            print(f"[{done}/{n}] {line} {st}", flush=True)


def load(tag):
    d = os.path.join(OUT, tag)
    out = {}
    if not os.path.isdir(d):
        return out
    for name in os.listdir(d):
        p = os.path.join(d, name, "result.json")
        if os.path.exists(p):
            out[name] = json.load(open(p))
    return out


def race_dist(r):
    """Distance (progress spans) from launch to the line, from the finished slots (median)."""
    d = sorted(v["fin_prog"] - v["launch_prog"] for v in r["slots"].values()
               if v["fin"] and v.get("fin_prog", 0) > v.get("launch_prog", 0))
    if d:
        return d[len(d) // 2]
    c = [v["progress"] - v.get("launch_prog", 0) for v in r["slots"].values()]
    return max(c) if c else None


FINISH_ZONE = 20   # spans before the line: finished cars braking to a stop past the line are
                   # an obstacle there in a wait-for-all run (harness artifact), so the timing
                   # point sits before them and stalls/spins in the zone are not counted


def timing_point(ra, rb):
    da, db = race_dist(ra), race_dist(rb)
    if not da or not db:
        return None
    return min(da, db) - FINISH_ZONE


def slot_time(r, s, P):
    """Tick at which slot s first reached P spans past its launch point; estimated from its
    average pace when it never got there (marked estimated)."""
    v = r["slots"].get(str(s), r["slots"].get(s))
    if not v:
        return None, None
    if v["fin"]:
        return v["fin_tick"], True       # a real finish time
    if P is None or P <= 0:
        return None, None
    m = r.get("mile", {}).get(str(s), [])
    step = r.get("mile_step", 10)
    k = (P + step - 1) // step
    if k < len(m):
        return m[k], True
    cov = v["progress"] - v.get("launch_prog", 0)
    if cov <= 0:
        return None, False
    lt = v.get("launch_tick", 0)
    return int(lt + (v["end_tick"] - lt) * P / cov), False


def events(r, kind, P):
    """Stall or spin events before the timing point."""
    return [e for e in r.get(kind, []) if P is None or e[3] < 0 or e[3] < P]


def compare(A, B, names=None, quiet=False):
    rows = []
    for n in sorted(set(A) & set(B)) if names is None else names:
        if n not in A or n not in B:
            continue
        ra, rb = A[n], B[n]
        P = timing_point(ra, rb)
        ta, tb, cells = [], [], []
        for s in range(6):
            x, fx = slot_time(ra, s, P)
            y, fy = slot_time(rb, s, P)
            if x is None or y is None:
                cells.append("-")
                continue
            ta.append(x); tb.append(y)
            cells.append(f"{x}{'' if fx else '*'}>{y}{'' if fy else '*'}")
        sa, sb = len(events(ra, "stall_spans", P)), len(events(rb, "stall_spans", P))
        pa, pb = len(events(ra, "spin_spans", P)), len(events(rb, "spin_spans", P))
        if not ta:
            if not quiet:
                print(f"{n:<22} no data (A why={ra.get('why')} B why={rb.get('why')})")
            continue
        ma, mb = sum(ta) / len(ta), sum(tb) / len(tb)
        rows.append(dict(name=n, P=P, a=ma, b=mb, dp=100.0 * (mb - ma) / ma, sa=sa, sb=sb, pa=pa, pb=pb,
                         cells=cells, killed=bool(ra.get("killed") or rb.get("killed"))))
    return rows


def cmd_report(a):
    A, B = load(a.a), load(a.b)
    rows = compare(A, B)
    print(f"{'run':<22} {'P':>5} {'A mean':>7} {'B mean':>7} {'d%':>6}  A st/sp  B st/sp  per-slot ticks A>B (* = estimated)")
    for r in rows:
        print(f"{r['name']:<22} {r['P']:5d} {r['a']:7.0f} {r['b']:7.0f} {r['dp']:+6.1f}  {r['sa']:3d}/{r['pa']:<3d}  "
              f"{r['sb']:3d}/{r['pb']:<3d}  {' '.join(r['cells'])}{' KILLED' if r['killed'] else ''}")
    slower = [r for r in rows if r["dp"] > 0.0]
    adds = [r for r in rows if r["sb"] > r["sa"]]
    print(f"runs={len(rows)} B faster={len(rows) - len(slower)} B slower={len(slower)} "
          f"B adds stalls={len(adds)} mean d%={sum(r['dp'] for r in rows) / max(1, len(rows)):+.2f} "
          f"stalls A={sum(r['sa'] for r in rows)} B={sum(r['sb'] for r in rows)} "
          f"spins A={sum(r['pa'] for r in rows)} B={sum(r['pb'] for r in rows)}")
    if a.json:
        json.dump(rows, open(a.json, "w"), indent=1)


def cmd_agg(a):
    """Per configuration, over seed pairs (A[i] vs B[i]): mean finish time A/B, mean d%, summed
    stalls/spins before the timing point. A config counts as slower when its mean d% > 0, and as
    adding stalls when B's summed stalls exceed A's."""
    As, Bs = a.a.split(","), a.b.split(",")
    per = {}
    for ta, tb in zip(As, Bs):
        for r in compare(load(ta), load(tb), quiet=True):
            per.setdefault(r["name"], []).append(r)
    out = []
    print(f"{'run':<14} {'seeds':>5} {'A mean':>7} {'B mean':>7} {'d%':>6}  A st/sp   B st/sp   per-seed d%")
    for n in sorted(per, key=lambda x: (x.split("_")[1], int(x.split("_")[0][1:].rstrip("r")), x)):
        rs = per[n]
        ma = sum(r["a"] for r in rs) / len(rs); mb = sum(r["b"] for r in rs) / len(rs)
        dp = 100.0 * (mb - ma) / ma
        sa = sum(r["sa"] for r in rs); sb = sum(r["sb"] for r in rs)
        pa = sum(r["pa"] for r in rs); pb = sum(r["pb"] for r in rs)
        out.append(dict(name=n, seeds=len(rs), a=ma, b=mb, dp=dp, sa=sa, sb=sb, pa=pa, pb=pb,
                        per=[round(r["dp"], 1) for r in rs]))
        print(f"{n:<14} {len(rs):5d} {ma:7.0f} {mb:7.0f} {dp:+6.1f}  {sa:3d}/{pa:<3d}   {sb:3d}/{pb:<3d}   "
              f"{' '.join(f'{x:+.1f}' for x in out[-1]['per'])}")
    slower = [o["name"] for o in out if o["dp"] > 0]
    adds = [o["name"] for o in out if o["sb"] > o["sa"]]
    print(f"configs={len(out)} slower={len(slower)} {slower}")
    print(f"adds stalls={len(adds)} {adds}")
    print(f"mean d%={sum(o['dp'] for o in out) / max(1, len(out)):+.2f} stalls A={sum(o['sa'] for o in out)} "
          f"B={sum(o['sb'] for o in out)} spins A={sum(o['pa'] for o in out)} B={sum(o['pb'] for o in out)}")
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--tag", required=True)
    r.add_argument("--exe", default=os.path.join(WT, "td5re.exe"))
    r.add_argument("--env", default="")
    r.add_argument("--tracks", default="stock")
    r.add_argument("--traffic", default="0")
    r.add_argument("--diff", default="1")
    r.add_argument("--ticks", type=int, default=9000)
    r.add_argument("--ff", default="8")
    r.add_argument("--seed", type=int, default=None)
    r.add_argument("--laps", type=int, default=None)
    r.add_argument("--jobs", type=int, default=6)
    r.add_argument("--timeout", type=int, default=900)
    r.add_argument("--lanes", default=None)
    r.add_argument("--keep-hash", action="store_true")
    rp = sub.add_parser("report")
    rp.add_argument("--a", required=True)
    rp.add_argument("--b", required=True)
    rp.add_argument("--json", default=None)
    ag = sub.add_parser("agg")
    ag.add_argument("--a", required=True, help="comma list of A tags (one per seed)")
    ag.add_argument("--b", required=True, help="comma list of B tags, same seed order")
    ag.add_argument("--json", default=None)
    a = ap.parse_args()
    if a.cmd == "run":
        cmd_run(a)
    elif a.cmd == "agg":
        cmd_agg(a)
    else:
        cmd_report(a)


if __name__ == "__main__":
    main()
