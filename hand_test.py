"""hand_test.py -- one-command launchers for docs/HAND_TESTS.md (round H HD).

    hand_test.bat list            every entry, numbered, with its minutes and total
    hand_test.bat <n>             launch entry n (boots straight into the situation)
    hand_test.bat <n> --show      print what entry n runs, launch nothing
    hand_test.bat <n> --proof DIR (dev check) launch muted + sent to the back, dump a frame
                                  every ~1 s into DIR, close after the entry's proof time

Entries are numbered by their order in docs/HAND_TESTS.md ("### " headings). Entry n whose Launch
line is `hand_test.bat n` is the n-th entry of ENTRIES below (round H HD's, which come first in the
doc); any other entry's Launch line is run as written: `td5re.exe --Flag=1 ...`, optionally preceded
by `set TD5RE_X=1 &&` pairs or written as `TD5RE_X=1 td5re.exe ...`. So new sections appended at
the END of the doc run with `hand_test.bat <n>` too; `hand_test.bat list` flags a number mismatch.

Every launch: --Windowed=1, intro skipped, debug overlay off. Hand tests keep audio and the
player's graphics settings (td5re.ini) unless the entry sets them. Any TD5RE_* variable already in
the shell is cleared first, so a leftover knob cannot change what an entry shows.
"""
import ctypes
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.abspath(__file__))
DOC = os.path.join(ROOT, "docs", "HAND_TESTS.md")
EXE = os.path.join(ROOT, "td5re.exe")
MUTE = ["--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
BASE = ["--Windowed=1", "--SkipIntro=1", "--DebugOverlay=0"]
RACE = ["--AutoRace=1"]

# ---------------------------------------------------------------------------------------------
# Entry table, in doc order. name -> dict(
#   args   = extra td5re.exe flags (after BASE),
#   env    = TD5RE_* knobs,
#   setup  = name of a SETUP function run before the launch (fixtures),
#   multi  = list of (role, args, env) for multi-window entries (netplay),
#   proof  = seconds after launch when the Expect is on screen (the proof frame),
# )
# ---------------------------------------------------------------------------------------------
ENTRIES = {}


def entry(slug, **kw):
    ENTRIES[slug] = kw


# ---------------------------------------------------------------- doc parsing
def parse_doc():
    """[(n, heading, launch line)] in file order, one per "### " heading."""
    out = []
    if not os.path.exists(DOC):
        return out
    cur = None
    with open(DOC, encoding="utf-8") as f:
        for ln in f:
            ln = ln.rstrip("\r\n")
            if ln.startswith("### "):
                cur = {"head": ln[4:].strip(), "launch": None}
                out.append(cur)
            elif cur is not None and cur["launch"] is None and ln.startswith("Launch:"):
                cur["launch"] = ln[len("Launch:"):].strip().strip("`").strip()
    return [(i + 1, e["head"], e["launch"]) for i, e in enumerate(out)]


def minutes_of(head):
    m = re.search(r"about\s+(\d+(?:\.\d+)?)\s*min", head)
    return float(m.group(1)) if m else 0.0


def parse_raw_launch(line):
    """`set A=1 && set B=2 && td5re.exe --X=1` or `A=1 B=2 td5re.exe --X=1` -> (env, args)."""
    env, args = {}, []
    line = line.replace("&&", " ")
    toks = line.split()
    i = 0
    while i < len(toks):
        t = toks[i]
        if t.lower() == "set" and i + 1 < len(toks) and "=" in toks[i + 1]:
            k, v = toks[i + 1].split("=", 1)
            env[k] = v
            i += 2
            continue
        if "=" in t and not t.startswith("-") and re.match(r"^[A-Z0-9_]+=", t):
            k, v = t.split("=", 1)
            env[k] = v
            i += 1
            continue
        if t.lower().endswith("td5re.exe"):
            args = toks[i + 1:]
            break
        i += 1
    return env, args


# ---------------------------------------------------------------- launching
def clean_env(extra):
    e = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    for k, v in (extra or {}).items():
        e[k] = str(v)
    return e


def send_to_back(title, deadline):
    u = ctypes.windll.user32
    while time.time() < deadline:
        h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)
            return True
        time.sleep(0.25)
    return False


def close_title(title):
    u = ctypes.windll.user32
    h = u.FindWindowW(None, title)
    if h:
        u.PostMessageW(h, 0x0010, 0, 0)


def launch_one(exe, args, env, cwd, proof_dir=None, title=None, tag="p"):
    a = [exe] + BASE + list(args)
    if proof_dir:
        os.makedirs(proof_dir, exist_ok=True)
        a += MUTE
        env = dict(env)
        env["TD5RE_FRAMEDUMP"] = os.path.join(proof_dir, tag + "_%05d.png")
        env.setdefault("TD5RE_FRAMEDUMP_EVERY", "60")
    if title:
        env = dict(env)
        env["TD5RE_WINDOW_TITLE"] = title
    return subprocess.Popen(a, cwd=cwd, env=env)


def run_entry(n, show=False, proof_dir=None):
    doc = parse_doc()
    if n < 1 or n > len(doc):
        print("no entry %d (have %d): hand_test.bat list" % (n, len(doc)))
        return 2
    _, head, launch = doc[n - 1]
    if launch is None:
        print("entry %d has no Launch line" % n)
        return 2
    m = re.match(r"^hand_test(?:\.bat|\.py)?\s+(\d+)", launch)
    if m:
        k = int(m.group(1))
        if k != n or k > len(ENTRIES):
            print("entry %d's Launch line says hand_test.bat %d: fix docs/HAND_TESTS.md" % (n, k))
            return 2
        spec = list(ENTRIES.values())[k - 1]
    else:
        env, args = parse_raw_launch(launch)
        spec = dict(args=args, env=env, proof=20)
    print("[%d] %s" % (n, head), flush=True)
    if spec.get("lan") and not proof_dir:
        return run_lan(n, spec, show)
    if spec.get("multi"):
        return run_multi(spec, show, proof_dir)
    args = list(spec.get("args", []))
    env = dict(spec.get("env", {}))
    if show:
        print("  " + " ".join(["set %s=%s &&" % kv for kv in env.items()] + ["td5re.exe"] + BASE + args))
        if spec.get("setup"):
            print("  (first: %s)" % spec["setup"].__doc__.strip().splitlines()[0])
        return 0
    if spec.get("setup"):
        spec["setup"](proof_dir is not None)
    title = "hand_test_%d" % n
    t0 = time.time()
    p = launch_one(EXE, args, clean_env(env), ROOT, proof_dir, title)
    if not proof_dir:
        if spec.get("wait"):
            p.wait()
    else:
        proof_wait([p], [title], t0, spec.get("proof", 20), proof_dir)
    if spec.get("after"):
        spec["after"]()
    return 0


def proof_wait(procs, titles, t0, secs, proof_dir):
    """Proof mode: keep the windows at the back, close them at t0 + secs + 2, list the frames."""
    end = t0 + secs + 2
    while time.time() < end and any(p.poll() is None for p in procs):
        for t in titles:
            send_to_back(t, time.time() + 0.1)
        time.sleep(0.5)
    for t in titles:
        close_title(t)
    for p in procs:
        try:
            p.wait(25)
        except subprocess.TimeoutExpired:
            p.kill()        # only our own PID
    with open(os.path.join(proof_dir, "times.txt"), "w") as f:
        for fn in sorted(os.listdir(proof_dir)):
            if fn.endswith(".png"):
                f.write("%s %.1f\n" % (fn, os.path.getmtime(os.path.join(proof_dir, fn)) - t0))
    # the run's own logs beside its frames (game folder log/, and each netplay peer's log/)
    for src, tag in [(os.path.join(ROOT, "log"), "")] + [
            (os.path.join(NET_DIR, d, "log"), d + "_") for d in (os.listdir(NET_DIR) if os.path.isdir(NET_DIR) else [])]:
        for name in ("race.log", "engine.log", "frontend.log"):
            fp = os.path.join(src, name)
            if os.path.exists(fp) and os.path.getmtime(fp) >= t0:
                shutil.copy2(fp, os.path.join(proof_dir, tag + name))
    print("proof frames in %s (times.txt = seconds after launch)" % proof_dir, flush=True)
    return 0


# netplay: per-peer folders (each reads its own td5re.ini and writes its own log/ next to the exe)
NET_DIR = os.path.join(ROOT, "log", "hand_test_net")


def prep_peer(i, mods=None):
    """Peer folder i: a copy of td5re.exe and of your td5re.ini with Nickname=Peer<i> (a rejoin is matched
    by nickname), an empty mods/ (plus the entry's mods), its own log/."""
    d = os.path.join(NET_DIR, "p%d" % i)
    os.makedirs(os.path.join(d, "log"), exist_ok=True)
    shutil.copy2(EXE, os.path.join(d, "td5re.exe"))
    ini = os.path.join(ROOT, "td5re.ini")
    if not os.path.exists(ini):
        ini = os.path.join(ROOT, "td5re.ini.default")
    with open(ini, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    out, sect = [], ""
    for ln in lines:
        st = ln.strip()
        if st.startswith("[") and st.endswith("]"):
            sect = st
        if sect == "[Network]" and st.lower().startswith("nickname"):
            continue
        out.append(ln)
        if st == "[Network]":
            out.append("Nickname=Peer%d" % i)
    if "[Network]" not in [x.strip() for x in lines]:
        out += ["[Network]", "Nickname=Peer%d" % i]
    with open(os.path.join(d, "td5re.ini"), "w", encoding="utf-8", newline="") as f:
        f.write("\r\n".join(out) + "\r\n")
    md = os.path.join(d, "mods")
    if os.path.isdir(md):
        shutil.rmtree(md)
    os.makedirs(md, exist_ok=True)
    for m in mods or []:
        shutil.copytree(os.path.join(ROOT, "docs", "examples", "mods", m), os.path.join(md, m))
    return d


def run_multi(spec, show, proof_dir):
    peers = spec["multi"]
    if show:
        for k, (role, args, env) in enumerate(peers):
            print("  window %d (%s): %s" % (k, role, " ".join(["set %s=%s &&" % kv for kv in env.items()]
                                                              + ["td5re.exe"] + BASE + list(args))))
        return 0
    procs, titles = [], []
    t0 = time.time()
    for k, (role, args, env) in enumerate(peers):
        d = prep_peer(k, spec.get("mods", {}).get(k))
        title = "hand_test_net_%s_%d" % (role, k)
        e = clean_env(env)
        p = launch_one(os.path.join(d, "td5re.exe"), args, e, ROOT, proof_dir, title, tag="w%d" % k)
        procs.append(p)
        titles.append(title)
        time.sleep(1.5 if k == 0 else 0.5)
    for action in spec.get("actions", []):
        action(procs, titles, t0, proof_dir)
    if not proof_dir:
        if spec.get("wait"):
            for p in procs:
                p.wait()
        return 0
    return proof_wait(procs, titles, t0, spec.get("proof", 20), proof_dir)


LAN_ARGS = []   # set by main(): ["host"] or ["join", "<ip>"]


def run_lan(n, spec, show):
    """Two PCs: `hand_test.bat <n> host` on one, `hand_test.bat <n> join <host ip>` on the other."""
    role = LAN_ARGS[0] if LAN_ARGS else ""
    if role == "host":
        env = dict(spec["lan_host_env"])
    elif role == "join" and len(LAN_ARGS) > 1:
        env = dict(spec["lan_join_env"], TD5RE_NET_LOBBY_IP=LAN_ARGS[1])
    else:
        print("  on the host PC:   hand_test.bat %d host" % n)
        print("  on the other PC:  hand_test.bat %d join <the host's IP>   (ipconfig on the host shows it)" % n)
        return 2
    if show:
        print("  " + " ".join(["set %s=%s &&" % kv for kv in env.items()] + ["td5re.exe"] + BASE + spec["args"]))
        return 0
    launch_one(EXE, spec["args"], clean_env(env), ROOT, None, "hand_test_%d_%s" % (n, role))
    return 0


def cmd_list():
    doc = parse_doc()
    tot = 0.0
    for n, head, launch in doc:
        tot += minutes_of(head)
        m = re.match(r"^hand_test(?:\.bat|\.py)?\s+(\d+)", launch or "")
        warn = "   <-- Launch says %s" % m.group(1) if m and int(m.group(1)) != n else ""
        print("%3d  %s%s" % (n, head, warn))
    print("%d entries, about %.0f min" % (len(doc), tot))
    return 0


def main(argv):
    if not argv or argv[0] in ("-h", "--help", "help"):
        print(__doc__)
        return 0
    if argv[0] == "list":
        return cmd_list()
    try:
        n = int(argv[0])
    except ValueError:
        print("usage: hand_test.bat list | <n> [--show]")
        return 2
    show = "--show" in argv
    proof = None
    if "--proof" in argv:
        proof = os.path.abspath(argv[argv.index("--proof") + 1])
    rest = [a for a in argv[1:] if not a.startswith("--") and a != proof and (proof is None or os.path.abspath(a) != proof)]
    LAN_ARGS[:] = rest
    return run_entry(n, show, proof)


# =============================================================================================
# ENTRIES (round H HD). Groups follow docs/HAND_TESTS.md: auto track, shipped tracks, city, netplay.
# ORDER MATTERS: entry k here is entry k of the doc (its Launch line says hand_test.bat k).
# =============================================================================================
WATCH = ["--PlayerIsAI=1"]                 # the AI drives your car: you only watch
NO_TUT = ["--TutorialOverlay=0"]           # the first-race controls card would cover the screen
HIGH = ["--Lighting=1", "--Quality=1", "--ShadowRays=2", "--ShadowRes=1", "--ReflectionQuality=2",
        "--ReflectionRange=1", "--GIQuality=1", "--SunProbe=1", "--LightQuality=1"]
MEDIUM = ["--Lighting=1", "--Quality=1", "--ShadowRays=1", "--ShadowRes=0", "--ReflectionQuality=1",
          "--ReflectionRange=0", "--GIQuality=0", "--SunProbe=1", "--LightQuality=0"]
LOW = ["--Lighting=1", "--Quality=0", "--ShadowRays=1", "--ShadowRes=0", "--ReflectionQuality=0",
       "--ReflectionRange=0", "--GIQuality=0", "--SunProbe=0", "--LightQuality=0"]
AUTO = ["--DefaultTrack=60", "--DefaultOpponents=5", "--Traffic=1"] + RACE + NO_TUT
PLAZA_MORENO = "-34.9214,-57.9545"
SPRINT_START = "-34.92790,-57.95408"      # the self-test smoke sprint (415 m, Calle 15 -> Diagonal 74)


def at(seed, span, extra=(), env=None):
    e = {"TD5RE_AUTOTRACK_SEED": str(seed)}
    e.update(env or {})
    return dict(args=AUTO + ["--StartSpanOffset=%d" % span] + list(extra), env=e)


# ---- auto track, seed 99991 (one build, reused by all three)
entry("at-landmarks", proof=13.5, **at(99991, 876, WATCH + ["--CheckpointTimers=1"]))
entry("at-roundabout", proof=10.5, **at(99991, 950, WATCH + ["--DefaultOpponents=0"]))   # alone: a field piles up at the ring mouth
entry("at-shortcut", proof=15, **at(99991, 1350, WATCH, {"TD5RE_AI_SHORTCUT": "2"}))
# ---- auto track, seed 2001 (one build)
entry("at-divided", proof=18, **at(2001, 1372, WATCH))
entry("at-arch", proof=10, **at(2001, 1595, WATCH))
# ---- auto track, seed 2004: a generator-built lighthouse on the coast, in the open (2001's water tower hides in trees)
entry("at-builtpiece", proof=9.5, **at(2004, 1050, WATCH))
# ---- wreck (Moscow): racer 2 is knocked out 25 m ahead of you right after the countdown
entry("wreck-push", proof=8, args=["--DefaultTrack=0", "--DefaultOpponents=1", "--Traffic=0", "--CarDamage=1"] + RACE + NO_TUT,
      env={"TD5RE_DEV_WRECK_AHEAD": "15"})
# ---- shipped tracks
entry("rain-moscow", proof=12, args=["--DefaultTrack=0", "--DefaultOpponents=5", "--DefaultReverse=0"] + RACE + NO_TUT)
entry("smart-blueridge", proof=18, args=["--DefaultTrack=3", "--DefaultOpponents=5", "--StartSpanOffset=290",
                                          "--DefaultReverse=0"] + WATCH + RACE + NO_TUT)
entry("smart-honolulu", proof=16, args=["--DefaultTrack=8", "--DefaultOpponents=5", "--DefaultReverse=0"]
      + WATCH + RACE + NO_TUT)
entry("carbody-high", proof=12, args=["--DefaultTrack=8", "--DefaultOpponents=0"] + HIGH + WATCH + RACE + NO_TUT)
entry("carbody-medium", proof=12, args=["--DefaultTrack=8", "--DefaultOpponents=0"] + MEDIUM + WATCH + RACE + NO_TUT)
entry("shadow-size", proof=12, args=["--DefaultTrack=1", "--DefaultOpponents=3", "--CarShadows=2", "--LegacyShadows=0"]
      + LOW + WATCH + RACE + NO_TUT, env={"TD5RE_RT": "0"})


def bench_setup(proof):
    """back up td5re.ini (the benchmark writes its tier there); restored when the game closes"""
    ini = os.path.join(ROOT, "td5re.ini")
    if os.path.exists(ini):
        shutil.copy2(ini, ini + ".hand_test_backup")


def bench_after():
    ini = os.path.join(ROOT, "td5re.ini")
    if os.path.exists(ini + ".hand_test_backup"):
        shutil.copy2(ini + ".hand_test_backup", ini)
        os.remove(ini + ".hand_test_backup")
    try:
        for ln in open(os.path.join(ROOT, "log", "engine.log"), encoding="utf-8", errors="replace"):
            if "lighting benchmark" in ln:
                print("  " + ln.strip())
    except OSError:
        pass


entry("bench-target", proof=19, setup=bench_setup, after=bench_after, wait=True, args=NO_TUT,
      env={"TD5RE_RT_BENCH_FORCE": "2"})   # 2 = land on OPTIONS > PERFORMANCE (the result line)


# ---- city (free roam on La Plata)
def roam(ll, extra=(), env=None, yaw=None):
    a = ["--Roam=1", "--RoamSpawn=" + ll] + NO_TUT + list(extra)
    if yaw is not None:
        a.append("--RoamYaw=%d" % yaw)
    return dict(args=a, env=dict(env or {}))


entry("roam-rt-high", proof=14, **roam(PLAZA_MORENO, HIGH))
entry("roam-rt-notice", proof=12, **roam(PLAZA_MORENO, HIGH, {"TD5RE_RT_ROAM_TARGET_HZ": "100000",
                                                            "TD5RE_RT_ROAM_RADIUS_WIN_MS": "500",
                                                            "TD5RE_RT_ROAM_BUDGET_STRICT": "1"}))
entry("roam-shadow-low", proof=12, **roam(PLAZA_MORENO, LOW, {"TD5RE_RT": "0"}))
entry("roam-park", proof=14, **roam("-34.93290,-57.96700", ["--InputScript=inputscripts/ht_park.txt"], yaw=2102))
entry("roam-rain", proof=12, **roam(PLAZA_MORENO, (), {"TD5RE_ROAM_WEATHER": "1"}))


def sprint(env, extra=()):
    e = {"TD5RE_ROAM_SPRINT_TEST": "smoke", "TD5RE_ROAM_SPRINT_LINGER": "1"}
    e.update(env)
    return dict(args=["--Roam=1", "--RoamSpawn=" + SPRINT_START] + NO_TUT + list(extra), env=e)


def tt_setup(proof):
    """copy the hand-test time-trial record (route 8F4EE4BB, made by the bot) so the run has a ghost"""
    dst = os.path.join(ROOT, "re", "assets", "geo", "la_plata_partido", "routes", "tt2")
    os.makedirs(dst, exist_ok=True)
    src = os.path.join(ROOT, "inputscripts", "hand_test_fixtures", "tt2")
    for f in os.listdir(src):
        shutil.copy2(os.path.join(src, f), os.path.join(dst, f))


entry("roam-opp9", proof=12, **sprint({"TD5RE_ROAM_SPRINT_TEST": "ai_smoke", "TD5RE_ROAM_SPRINT_OPP": "9"}))
entry("roam-replay", proof=20, **sprint({"TD5RE_ROAM_SPRINT_NATURAL": "1", "TD5RE_DEV_AUTO_REPLAY": "1",
                                          "TD5RE_DEV_FF_RACE_ONLY": "1", "TD5RE_ROAM_SPRINT_COPS": "1"},
                                         ["--TraceFastForward=6"]))
entry("roam-tt-ghost", proof=14, setup=tt_setup,
      **sprint({"TD5RE_ROAM_SPRINT_TT": "1", "TD5RE_ROAM_SPRINT_TT_TRAFFIC": "1", "TD5RE_ROAM_TT_GHOST_LEAD": "45"}))

# ---- netplay on one PC: per-peer folders under log/hand_test_net (own td5re.ini with Nickname=Peer<i>)
NET_PORT = 37390
NET_COMMON = ["--StartScreen=11", "--GamePort=%d" % NET_PORT, "--DefaultTrack=0", "--DefaultOpponents=0"] + NO_TUT
NET_HOST_ENV = {"TD5RE_NET_LOBBY": "1", "TD5RE_NET_AUTOSTART": "2", "TD5RE_NET_BIND_ADDR": "127.0.0.1"}
NET_JOIN_ENV = {"TD5RE_NET_LOBBY": "join", "TD5RE_NET_BIND_ADDR": "127.0.0.1"}


def act_kill_client(at_s):
    def f(procs, titles, t0, proof_dir):
        while time.time() - t0 < at_s and procs[1].poll() is None:
            time.sleep(0.25)
        if procs[1].poll() is None:
            procs[1].kill()      # our own PID: a crash, not a clean leave (the host hears silence)
            print("  [%.0f s] window 2 (Peer1) killed: the host waits 10 s, then the AI drives Peer1's car"
                  % (time.time() - t0), flush=True)
    return f


def act_rejoin(at_s):
    def f(procs, titles, t0, proof_dir):
        while time.time() - t0 < at_s:
            time.sleep(0.25)
        d = os.path.join(NET_DIR, "p1")
        title = titles[1] + "_rejoin"
        p = launch_one(os.path.join(d, "td5re.exe"), NET_COMMON, clean_env(NET_JOIN_ENV), ROOT, proof_dir, title,
                       tag="w1r")
        procs.append(p)
        titles.append(title)
        print("  [%.0f s] Peer1 started again: it catches up, counts 3-2-1, then you drive it" % (time.time() - t0),
              flush=True)
    return f


entry("net-drop", proof=18, wait=True, multi=[("host", NET_COMMON, NET_HOST_ENV), ("client", NET_COMMON, NET_JOIN_ENV)],
      actions=[act_kill_client(14)])
# the rejoin follows a drop, so the host drops after 3 s of silence here (entry 22, net-drop, tests the real 10 s)
entry("net-rejoin", proof=24, proof_win="w1r", wait=True,
      multi=[("host", NET_COMMON, dict(NET_HOST_ENV, TD5RE_NET_DROP_MS="3000")), ("client", NET_COMMON, NET_JOIN_ENV)],
      actions=[act_kill_client(11), act_rejoin(15)])
entry("net-mods", proof=10, proof_win="w1", wait=True, mods={0: ["example_car_pack"]},
      multi=[("host", NET_COMMON, NET_HOST_ENV), ("client", NET_COMMON, NET_JOIN_ENV)])
# two PCs: the same lobby hooks without the loopback bind; the joiner dials TD5RE_NET_LOBBY_IP.
# The proof (one PC) runs both roles through that same IP path, on 127.0.0.1.
entry("net-lan", proof=14, lan=True, args=NET_COMMON,
      lan_host_env={"TD5RE_NET_LOBBY": "1", "TD5RE_NET_AUTOSTART": "2"},
      lan_join_env={"TD5RE_NET_LOBBY": "join"},
      multi=[("host", NET_COMMON, NET_HOST_ENV),
             ("client", NET_COMMON, dict(NET_JOIN_ENV, TD5RE_NET_LOBBY_IP="127.0.0.1"))])

# ---- round H siblings (HA, HB, HC, HE): their own Launch lines, unchanged, run through the same launcher
def raw(line, proof):
    env, args = parse_raw_launch(line)
    if not any(x.startswith("--TutorialOverlay") for x in args):
        args = args + NO_TUT        # the first-race controls card would cover the situation
    return dict(args=args, env=env, proof=proof, raw=line)


entry("he-pavement", **raw("set TD5RE_AUTOTRACK_SEED=99991 && td5re.exe --DefaultTrack=60 --StartSpanOffset=868 "
                           "--PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0", 14))
entry("he-ra-gap", **raw("set TD5RE_AUTOTRACK_SEED=99991 && td5re.exe --DefaultTrack=60 --StartSpanOffset=955 "
                         "--PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0", 13))
entry("hb-ai-brakes", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=0 --DefaultOpponents=5 --Difficulty=0 "
                            "--Traffic=0 --Cops=0 --Windowed=1", 12))
entry("hb-pelton", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=26 --PlayerIsAI=1 --DefaultOpponents=5 "
                         "--Traffic=0 --Cops=0 --Windowed=1", 16))
entry("ha-london-walls", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=36 --DefaultOpponents=5 --Traffic=0 "
                               "--Cops=0 --PlayerIsAI=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0", 18))
entry("hc-rt-colour", **raw("td5re.exe --Roam=1 --RoamSpawn=-34.922429,-57.953541 --RoamYaw=2523 --Lighting=1 "
                            "--Quality=1 --SkipIntro=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0", 12))
entry("hc-stuck-traffic", **raw("td5re.exe --Roam=1 --RoamSpawn=-34.9086,-57.9263 --SkipIntro=1 --Windowed=1 "
                                "--SFXVolume=0 --MusicVolume=0 --RadioVolume=0", 12))
# ---- round I IC (auto track): one build per seed
entry("ic-ra-island", **raw("set TD5RE_AUTOTRACK_SEED=2019 && td5re.exe --DefaultTrack=60 --StartSpanOffset=1228 "
                            "--PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0", 12))
entry("ic-sc-verge", **raw("set TD5RE_AUTOTRACK_SEED=36 && set TD5RE_AI_SHORTCUT=2 && td5re.exe --DefaultTrack=60 "
                           "--StartSpanOffset=1288 --PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 "
                           "--TutorialOverlay=0", 14))
entry("ic-sky", **raw("set TD5RE_AUTOTRACK_SEED=2039 && td5re.exe --DefaultTrack=60 --StartSpanOffset=300 "
                      "--PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0", 8))

# ---- round I IB: split-screen voices, RENDER SCALE menus, anisotropic filtering, FULLSCREEN
entry("ib-split-voices", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=0 --DefaultPlayers=2 --MpMode=0 "
                               "--MpAiPlayers=1 --PlayerIsAI=1 --DefaultOpponents=4 --Traffic=0 --Cops=0 --Windowed=1", 14))
entry("ib-fe-scale50", **raw("td5re.exe --SkipIntro=1 --RenderScale=50 --Windowed=1 --Width=1280 --Height=720", 8))
entry("ib-aniso", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=0 --PlayerIsAI=1 --DefaultOpponents=0 "
                        "--Traffic=0 --Cops=0 --Windowed=1 --Width=1280 --Height=720", 6))
entry("ib-fullscreen", **raw("td5re.exe --SkipIntro=1 --WindowMode=0 --Width=1280 --Height=720", 8))
entry("ib-td6-after-circuit", **raw("set TD5RE_SELFTEST_ROWS=zd1-overrides-rev-maui,zf1-td6-timer-budget-rome && "
                                    "td5re.exe --SelfTest=1 --Windowed=1", 60))
entry("ib-cc-cop-spawn", **raw("set TD5RE_SELFTEST_ROWS=f-fb-cc-ai && td5re.exe --SelfTest=1 --Windowed=1", 25))
entry("ib-cup-era", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultGameType=2 --DefaultTrack=1 --PlayerIsAI=1 "
                          "--EndCheckpoint=1 --Windowed=1", 20))

# ---- round I ID
entry("id-london-splits", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=36 --StartSpanOffset=440 --DefaultOpponents=5 "
                                "--Traffic=0 --Cops=0 --PlayerIsAI=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0", 20))
entry("id-newcastle-rev-fork", **raw("td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=5 --DefaultReverse=1 --StartSpanOffset=470 "
                                     "--DefaultOpponents=5 --Traffic=0 --Cops=0 --PlayerIsAI=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0", 22))

# DOC ORDER (round H integration): entry k of docs/HAND_TESTS.md is ORDER[k-1]
ORDER = ["at-landmarks", "he-pavement", "at-roundabout", "he-ra-gap", "at-shortcut", "at-divided", "at-arch", "at-builtpiece", "wreck-push", "rain-moscow", "hb-ai-brakes", "carbody-high", "carbody-medium", "bench-target", "roam-rt-high", "roam-rt-notice", "hc-rt-colour", "roam-park", "roam-opp9", "roam-replay", "roam-tt-ghost", "net-drop", "net-rejoin", "net-mods", "smart-blueridge", "smart-honolulu", "hb-pelton", "ha-london-walls", "shadow-size", "roam-shadow-low", "roam-rain", "hc-stuck-traffic", "net-lan", "ib-split-voices", "ib-fe-scale50", "ib-aniso", "ib-fullscreen", "id-london-splits", "id-newcastle-rev-fork", "ib-cup-era", "ib-td6-after-circuit", "ib-cc-cop-spawn", "ic-ra-island", "ic-sc-verge", "ic-sky"]   # CORE 1-24, OPTIONAL 25-45
assert sorted(ORDER) == sorted(ENTRIES), sorted(set(ENTRIES) ^ set(ORDER))
ENTRIES = {k: ENTRIES[k] for k in ORDER}

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
