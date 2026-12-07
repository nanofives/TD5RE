"""hc_traffic_ab.py -- round H child HC item 1: the roam-traffic soak at a spawn over several seeds, in parallel lanes.

    py -3.12 -I verify/hc_traffic_ab.py --tag before_museo --spawn museo --seeds 0-6 [--row roam-traffic] [--par 4]
    py -3.12 -I verify/hc_traffic_ab.py --tag before_def --spawn default --seeds 0-2

Each seed runs hc_rows.py in its own lane (a copy of the exe, so its log/ is its own) through the machine test slot,
kept local (PROYECTOS_TEST_HUB=off: game runs are not set up on the hubs). Prints one "[N/M] seed S STATUS" line as each
finishes, then a table from each run's race/engine log VERDICT line: off-surface events / ticks (no racer contact),
stuck>10s live, despawns by reason, the drive's note.
"""
import argparse
import glob
import os
import re
import subprocess
import sys
import threading

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "hc")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
SPAWNS = {"museo": "-34.9086,-57.9263", "default": None}


def seeds_of(s):
    out = []
    for part in s.split(","):
        if "-" in part:
            a, b = part.split("-")
            out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def parse(rd):
    txt = ""
    for f in ("race.log", "engine.log", "frontend.log"):
        p = os.path.join(rd, f)
        if os.path.exists(p):
            with open(p, errors="replace") as fh:
                txt += fh.read()
    m = re.search(r"\[ROAMTRAFFIC\] VERDICT (\w+):.*?despawns (\d+) \(far (\d+) dead-end (\d+) stuck (\d+) hold (\d+) off (\d+) "
                  r"unresident (\d+) lost (\d+) wreck (\d+)\).*?off-surface ticks (\d+) \((\d+) within 2 s of a racer contact, events (\d+)\)"
                  r".*?stuck>10s live (\d+)", txt)
    r = {"verdict": "-", "off_ev": "-", "off_t": "-", "off_c": "-", "stuck_live": "-", "d_stuck": "-", "d_lost": "-", "d_off": "-",
         "d_wreck": "-"}
    if m:
        r.update(verdict=m.group(1), d_stuck=m.group(5), d_off=m.group(7), d_lost=m.group(9), d_wreck=m.group(10),
                 off_t=m.group(11), off_c=m.group(12), off_ev=m.group(13), stuck_live=m.group(14))
    m2 = re.search(r"off ticks free under the old 2 s rule (\d+)", txt)
    r["free2s"] = m2.group(1) if m2 else "-"
    r["offlines"] = len(re.findall(r"ROAM_TRAFFIC_OFF slot", txt))
    r["lostlines"] = len(re.findall(r"ROAM_TRAFFIC_LOST slot", txt))
    note = "-"
    p = os.path.join(rd, "selftest_report.csv")
    if os.path.exists(p):
        with open(p, errors="replace") as fh:
            for line in fh:
                if line.startswith("R,") or ",R," in line[:6]:
                    note = line.strip()[-160:]
    r["note"] = note
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--spawn", default="museo", choices=sorted(SPAWNS))
    ap.add_argument("--seeds", default="0-6")
    ap.add_argument("--row", default="roam-traffic")
    ap.add_argument("--par", type=int, default=4)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--timeout", type=int, default=1500)
    a = ap.parse_args()
    seeds = seeds_of(a.seeds)
    sem = threading.Semaphore(a.par)
    lock = threading.Lock()
    done = [0]
    res = {}

    def run(sd):
        with sem:
            tag = f"{a.tag}_s{sd}"
            env = dict(os.environ)
            env["PROYECTOS_TEST_HUB"] = "off"
            args = [sys.executable, "-I", os.path.join(WT, "verify", "hc_rows.py"), "--tag", tag, "--rows", a.row,
                    "--lane", tag, "--exe", a.exe, "--timeout", str(a.timeout), "--env", f"TD5RE_ROAM_TRAFFIC_SEED={sd}"]
            if SPAWNS[a.spawn]:
                args += ["--env", f"TD5RE_SELFTEST_ROAM_LATLON={SPAWNS[a.spawn]}"]
            for e in a.env:
                args += ["--env", e]
            p = subprocess.run(["py", "-3.12", SLOT] + args, cwd=WT, env=env, capture_output=True, text=True, errors="replace")
            rd = os.path.join(OUT, tag)
            r = parse(rd)
            r["out"] = (p.stdout or "")[-400:]
            with lock:
                res[sd] = r
                done[0] += 1
                print(f"[{done[0]}/{len(seeds)}] seed {sd} {r['verdict']} off_ev {r['off_ev']} stuck_live {r['stuck_live']}", flush=True)

    th = [threading.Thread(target=run, args=(s,)) for s in seeds]
    for t in th:
        t.start()
    for t in th:
        t.join()
    print(f"\n{a.tag} ({a.spawn}, row {a.row})")
    print("seed verdict off_events off_ticks(free) off_ticks(contact) stuck_live desp_stuck desp_off desp_lost desp_wreck OFFlines LOSTlines free_2s_rule")
    for sd in seeds:
        r = res[sd]
        print(sd, r["verdict"], r["off_ev"], r["off_t"], r["off_c"], r["stuck_live"], r["d_stuck"], r["d_off"], r["d_lost"], r["d_wreck"],
              r["offlines"], r["lostlines"], r["free2s"])
    for sd in seeds:
        print(f"  s{sd}: {res[sd]['note']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
