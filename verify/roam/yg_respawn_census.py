#!/usr/bin/env python3
"""round Y YG item 1: roam AI respawn / launch / off-road census over many self-test runs.

Each LAUNCH runs the named roam rows once (TD5RE_SELFTEST_ROWS) through the machine test slot, windowed and
pushed to the back, then copies log/*.log, log/roam_ai_*.txt and the self-test report to <out>/launch_NN and
reads the DEV history lines of td5_roam_ai.c:
  ROAM_AI: slot N RESPAWN_WHY ...      (the respawn net fired; class + flags of the pin)
  ROAM_AI: slot N LAUNCH at ...        (vertical speed > 3 m/s or 8+ ticks with every wheel up)
  ROAM_AI: slot N OFFROAD at ...       (chassis 2 m past the road edge)
  ROAM_AI: event census: ...           (one per race)
Stops after --launches launches, or earlier once --min-respawns respawns were seen.

  py -3.12 verify/roam/yg_respawn_census.py --out _archive/roamYG/before --launches 15
  py -3.12 verify/roam/yg_respawn_census.py --out _archive/roamYG/after --launches 15 -e TD5RE_X=1

Prints one line per launch: "[N/M] launch_NN PASS|FAIL respawns=.. launches=.. offroads=.." and a class table.
"""
import argparse, collections, ctypes, glob, os, re, shutil, subprocess, sys, time

ROWS = "roam-sprint-ai-smoke,roam-circuit-smoke,roam-sprint-ai,roam-circuit"
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
RX_EVT = re.compile(r"ROAM_AI: slot (\d+) (RESPAWN_WHY|LAUNCH|OFFROAD) .*?class ([a-z-]+) \| flags([^|]*)\|")
RX_RESPAWN = re.compile(r"ROAM_AI: slot (\d+) RESPAWN (\d+):")
RX_CENSUS = re.compile(r"ROAM_AI: event census: respawns (\d+) launches (\d+) offroads (\d+)")


def push_back(title, deadline):
    user32 = ctypes.windll.user32
    while time.time() < deadline:
        h = user32.FindWindowW(None, title)
        if h:
            user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x13)   # HWND_BOTTOM, NOMOVE|NOSIZE|NOACTIVATE
            return True
        time.sleep(0.2)
    return False


def read(p):
    try:
        return open(p, encoding="utf-8", errors="replace").read()
    except OSError:
        return ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--out", required=True)
    ap.add_argument("--rows", default=ROWS)
    ap.add_argument("--launches", type=int, default=15)
    ap.add_argument("--min-respawns", type=int, default=0, help="stop once this many respawns were seen (0 = run all)")
    ap.add_argument("--timeout", type=float, default=900.0)
    ap.add_argument("--vary", action="store_true",
                    help="vary each launch: TD5RE_ROAM_TRAFFIC_SEED=launch*7919, TD5RE_SELFTEST_ROAM_SPOT=(launch-1)%%6, "
                         "TD5RE_SELFTEST_DETERMINISTIC=0 (the rows are deterministic otherwise: N launches = 1 run)")
    ap.add_argument("-e", action="append", default=[], help="KEY=VALUE env for the game")
    a = ap.parse_args()
    exe = os.path.abspath(a.exe)
    root = os.path.dirname(exe)
    logdir = os.path.join(root, "log")
    os.makedirs(a.out, exist_ok=True)
    tot = collections.Counter()
    cls = collections.Counter()
    flags = collections.Counter()
    rows_run = 0
    for i in range(1, a.launches + 1):
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("TD5RE_")}
        title = "td5re-yg-census-%d-%d" % (os.getpid(), i)
        env["TD5RE_WINDOW_TITLE"] = title
        env["TD5RE_SELFTEST_ROWS"] = a.rows
        if a.vary:
            env["TD5RE_ROAM_TRAFFIC_SEED"] = str(i * 7919)
            env["TD5RE_SELFTEST_ROAM_SPOT"] = str((i - 1) % 6)
            env["TD5RE_SELFTEST_DETERMINISTIC"] = "0"
        for kv in a.e:
            k, v = kv.split("=", 1)
            env[k] = v
        # clear this run's inputs: old dumps and the rotated logs (engine.1.log held the previous launch's lines)
        for p in glob.glob(os.path.join(logdir, "roam_ai_*.txt")) + glob.glob(os.path.join(logdir, "*.log")):
            try:
                os.remove(p)
            except OSError:
                pass
        cmd = [sys.executable, SLOT, exe, "--SelfTest=1", "--Windowed=1", "--LogEnabled=1"]
        t0 = time.time()
        pr = subprocess.Popen(cmd, cwd=root, env=env)
        push_back(title, time.time() + 600)       # the slot may queue first
        try:
            rc = pr.wait(timeout=a.timeout)
        except subprocess.TimeoutExpired:
            pr.kill()                               # our own wrapper PID only
            rc = 124
        dt = time.time() - t0
        od = os.path.join(a.out, "launch_%02d" % i)
        os.makedirs(od, exist_ok=True)
        for p in glob.glob(os.path.join(logdir, "*.log")) + glob.glob(os.path.join(logdir, "roam_ai_*.txt")) + \
                glob.glob(os.path.join(logdir, "selftest_report.*")):
            if os.path.getmtime(p) >= t0 - 1:
                shutil.copy2(p, od)
        text = "".join(read(p) for p in glob.glob(os.path.join(od, "*.log")))
        rep = read(os.path.join(od, "selftest_report.md"))
        n_rows = sum(1 for r in a.rows.split(",") if r and r in rep)
        rows_run += n_rows
        n = collections.Counter()
        for m in RX_EVT.finditer(text):
            kind = {"RESPAWN_WHY": "respawn", "LAUNCH": "launch", "OFFROAD": "offroad"}[m.group(2)]
            n[kind] += 1
            cls[(kind, m.group(3))] += 1
            for f in m.group(4).split():
                flags[(kind, f)] += 1
        n["respawn_net"] = len(RX_RESPAWN.findall(text))
        tot.update(n)
        with open(os.path.join(od, "RUN.txt"), "w") as f:
            f.write("knobs: %s\n" % {k: env[k] for k in env if k.startswith("TD5RE_")})
            f.write("cmd: %s\nenv: %s\nrc: %d\nsecs: %.1f\nrows in report: %d\n" % (" ".join(cmd), " ".join(a.e), rc, dt, n_rows))
        print("[%d/%d] launch_%02d %s rows=%d respawns=%d (net %d) launches=%d offroads=%d secs=%.0f" %
              (i, a.launches, i, "PASS" if rc == 0 else "FAIL rc=%d" % rc, n_rows, n["respawn"], n["respawn_net"],
               n["launch"], n["offroad"], dt), flush=True)
        if a.min_respawns and tot["respawn_net"] >= a.min_respawns:
            break
    lines = ["rows run: %d  respawns %d (net lines %d)  launches %d  offroads %d" %
             (rows_run, tot["respawn"], tot["respawn_net"], tot["launch"], tot["offroad"]),
             "", "class counts:"]
    lines += ["  %-8s %-18s %d" % (k, c, v) for (k, c), v in sorted(cls.items())]
    lines += ["", "flag counts:"]
    lines += ["  %-8s %-10s %d" % (k, f, v) for (k, f), v in sorted(flags.items())]
    open(os.path.join(a.out, "CENSUS.txt"), "w").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
