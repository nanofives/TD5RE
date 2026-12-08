#!/usr/bin/env python3
"""selftest_lanes.py -- round I IA2: the full selftest suite split into N lanes that run IN PARALLEL.

    py -3.12 -u verify/selftest_lanes.py [--lanes 6] [--exe td5re.exe] [--tag NAME]
    py -3.12 -u verify/selftest_lanes.py --affected master..HEAD      # only the rows the changed files can break
    py -3.12 -u verify/selftest_lanes.py --rows a,b,c                 # these rows, in lanes
    options: --hash (per-tick hashes in every lane), --report <csv> (run_ms source), --keep (keep the lane roots),
             --plan (print the lanes and exit), --env K=V (every lane)

Every lane is its own RUN ROOT under verify/out/lanes/<tag>/L<k>/: its own cwd, exe copy, td5re*.ini, log/, cup save,
generated levels (re/assets/levels/level09x copied) and route / time-trial files (re/assets/geo/<place>/routes
copied); everything else under re/assets and the worktree's top-level folders is a JUNCTION to the worktree (read
only for the game). Every link is listed in L<k>/LINKS.txt and removed alone (rmdir, never recursive) before the
lane root is deleted, and the deletion refuses to start while any reparse point is left under the root.

Lanes are balanced by each row's run_ms in the last report (--report, default .claude/round-i/integI_1/
selftest_report.csv; a row missing there counts 60 s). Rows that must stay together share a lane, in table order:
the screen walk (lane 0, TD5RE_SELFTEST_ROWS_SCREENS), each repeat series, each rain row and its dry twin, the time
trial record rows, the pad-throttle chain (GROUPS below). Each lane takes its own machine test slot.

Output: "[N/M] name STATUS (lane k)" as rows finish, a heartbeat every 30 s, then the merged report
log/selftest_report.csv + .md (the selftest's columns, plus a lane column in the .md) and one exit code (0 = all
rows passed). The report-phase rows (kind D) run in every lane: the merged report keeps lane 0's, every FAIL of
any lane, and each degradation row from the lane that ran its series.
"""
import argparse
import csv
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import threading
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(WT, "td5mod", "src", "td5re", "td5_selftest.c")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
DEFAULT_REPORT = os.path.join(WT, "..", "..", "round-i", "integI_1", "selftest_report.csv")
MAP = os.path.join(WT, "verify", "selftest_lanes_map.txt")
# rows that must share a lane (and keep table order): regexes over row names
GROUPS = [
    r"^ia4-deg-strip-\d+$", r"^ia4-deg-roam-sprint-\d+$",
    r"^g2-(dry|rain)-moscow$", r"^g2-(dry|rain)-keswick$",
    r"^(f-fb-tt-|g-ge-tt-)",
    r"^pad-throttle-chain-\d+$",
    # order-dependent on the serial neighbour (round I IA2): after a roam race with AI opponents f-fb-32pins reads the
    # last session's opponent count (td5_roam_ai_stats: "opponents finished 0/3"); keep the serial order
    r"^f-fb-(9ai|9ai-load|32pins)$",
    # after a reverse circuit (zd1-overrides-rev-maui) the TD6 timer row raced with g_special_encounter decided on the
    # previous track's circuit flag (InitRace "circuit=1" on Rome, reproduced on master's exe): keep the serial order
    r"^(yh2-rome-finish|yh7-ai-finish-brake|zf1-td6-)",
]
# rows that only hold under the full GPU: ray-traced / real-time rows run in one lane AFTER the parallel lanes
SOLO = set()
# v4-tunnel-no-shadow-rt holds under 6 lanes (L6a) but fails right after the five fc3-pool RT races (roof-probe fade
# 0.85 at its capture, reproduced alone: fc3-pool-1..5 then it), so it stays out of the solo lane's RT sequence
SOLO_NOT = {"v4-tunnel-no-shadow-rt"}
SOLO_RX = r"\.rt\s*=\s*1(?!\d)"
NOT_LINKED_TOP = {".git", "log", "re", "verify", ".claude", "_archive", "ghidra", "td5mod", "build", "build_release",
                  "codemap", "_before", "_red", "_vb"}
ENGINE_STEP = re.compile(r"\[selftest\] step (\S+)\s+(PASS|WARN|FAIL|SKIP)\s+\((\d+)ms")


def table_rows():
    """(race rows in table order, named_only set, screen names) parsed from td5_selftest.c"""
    s = open(SRC, encoding="utf-8", errors="replace").read()
    i = s.index("static const RaceScenario k_races[] = {")
    j = s.index("\n};", i)
    body = re.sub(r"/\*.*?\*/", "", s[i:j], flags=re.S)
    rows, named = [], set()
    global SOLO
    SOLO = set()
    for m in re.finditer(r'\{\s*\.name="([^"]+)"(.*?)\}\s*,', body, flags=re.S):
        rows.append(m.group(1))
        # named_only rows, and the two census rows the suite skips unless named (u_check 402 / 404)
        if re.search(r"\.named_only\s*=\s*1", m.group(2)) or re.search(r"\.u_check\s*=\s*40[24]\D", m.group(2)):
            named.add(m.group(1))
        if re.search(SOLO_RX, m.group(2)) and m.group(1) not in SOLO_NOT:
            SOLO.add(m.group(1))
    k = s.index("static const ScreenStep k_screens_full[] = {")
    screens = re.findall(r'\{\s*"(scr-[^"]+)"', s[k:s.index("\n};", k)])
    return rows, named, screens


def load_ms(path):
    ms = {}
    if path and os.path.exists(path):
        for r in csv.DictReader(open(path, encoding="utf-8", errors="replace")):
            try:
                ms[r["name"]] = int(r["run_ms"])
            except (KeyError, ValueError):
                pass
    return ms


def make_groups(rows):
    groups, used = [], set()
    for rx in GROUPS:
        g = [r for r in rows if re.search(rx, r) and r not in used]
        if g:
            groups.append(g)
            used.update(g)
    groups += [[r] for r in rows if r not in used]
    return groups


def plan(rows, screens, n, ms):
    groups = make_groups(rows)
    w = lambda g: sum(ms.get(r, 60000) for r in g)
    lanes = [{"rows": [], "screens": False, "ms": 0} for _ in range(n)]
    if screens:
        lanes[0]["screens"] = True
        lanes[0]["ms"] = sum(ms.get(x, 1500) for x in screens)
    for g in sorted(groups, key=w, reverse=True):   # longest first onto the lightest lane
        ln = min(lanes, key=lambda L: L["ms"])
        ln["rows"] += g
        ln["ms"] += w(g)
    order = {r: i for i, r in enumerate(rows)}
    for L in lanes:
        L["rows"].sort(key=lambda r: order[r])
    return [L for L in lanes if L["rows"] or L["screens"]]


# ------------------------------------------------------------------ lane roots
def mklink(link, target, links):
    subprocess.run(["cmd", "/c", "mklink", "/J", link, target], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   check=True)
    links.append(link)


def build_root(root, exe):
    links = []
    os.makedirs(os.path.join(root, "log"), exist_ok=True)
    shutil.copyfile(os.path.join(WT, exe), os.path.join(root, "td5re.exe"))
    for f in os.listdir(WT):
        p = os.path.join(WT, f)
        if os.path.isfile(p) and (f.startswith("td5re") and (f.endswith(".ini") or f.endswith(".default"))
                                  or f in ("pending_to_test.csv",)):
            shutil.copyfile(p, os.path.join(root, f))
        elif os.path.isdir(p) and f not in NOT_LINKED_TOP and not f.startswith("."):
            mklink(os.path.join(root, f), p, links)
    ra, la = os.path.join(WT, "re", "assets"), os.path.join(root, "re", "assets")
    os.makedirs(la)
    for f in os.listdir(ra):
        p = os.path.join(ra, f)
        if os.path.isfile(p):
            shutil.copyfile(p, os.path.join(la, f))
        elif f == "levels":
            os.makedirs(os.path.join(la, f))
            for lv in os.listdir(p):
                src = os.path.join(p, lv)
                if re.match(r"level0(9\d)$", lv) and os.path.isdir(src):
                    shutil.copytree(src, os.path.join(la, f, lv))      # generated: written by the auto-track rows
                elif os.path.isdir(src):
                    mklink(os.path.join(la, f, lv), src, links)
                else:
                    shutil.copyfile(src, os.path.join(la, f, lv))
        elif f == "geo":
            os.makedirs(os.path.join(la, f))
            for pl in os.listdir(p):
                src = os.path.join(p, pl)
                if os.path.isfile(src):
                    shutil.copyfile(src, os.path.join(la, f, pl))
                elif os.path.isdir(os.path.join(src, "routes")):
                    os.makedirs(os.path.join(la, f, pl))
                    for e in os.listdir(src):
                        s2 = os.path.join(src, e)
                        d2 = os.path.join(la, f, pl, e)
                        if e == "routes":
                            shutil.copytree(s2, d2)               # saved routes + time-trial records are written
                        elif os.path.isdir(s2):
                            mklink(d2, s2, links)
                        else:
                            shutil.copyfile(s2, d2)
                else:
                    mklink(os.path.join(la, f, pl), src, links)
        else:
            mklink(os.path.join(la, f), p, links)
    with open(os.path.join(root, "LINKS.txt"), "w") as fh:
        fh.write("\n".join(links) + "\n")
    return links


def remove_root(root):
    lf = os.path.join(root, "LINKS.txt")
    if os.path.exists(lf):
        for ln in open(lf).read().split():
            if os.path.lexists(ln):
                subprocess.run(["cmd", "/c", "rmdir", ln], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # the game's own links inside the lane's log/ (the mods selftest leaves log/selftest_mods/*/e_junction/...): removed
    # alone, never followed
    for dp, dns, fns in os.walk(os.path.join(root, "log")):
        for d in list(dns):
            pth = os.path.join(dp, d)
            if os.path.isjunction(pth) or os.path.islink(pth):
                subprocess.run(["cmd", "/c", "rmdir", pth], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                dns.remove(d)
    for dp, dns, fns in os.walk(root):
        for d in dns:
            if os.path.isjunction(os.path.join(dp, d)) or os.path.islink(os.path.join(dp, d)):
                print(f"[lanes] NOT deleting {root}: link left at {os.path.join(dp, d)}", flush=True)
                return False
    shutil.rmtree(root, ignore_errors=True)
    return True


# ------------------------------------------------------------------ run
class Lane(threading.Thread):
    def __init__(self, k, spec, root, exe_args, env, out):
        super().__init__(daemon=True)
        self.k, self.spec, self.root, self.args, self.env, self.out = k, spec, root, exe_args, env, out
        self.rc, self.t = None, 0.0

    def run(self):
        t0 = time.time()
        p = subprocess.Popen([sys.executable, SLOT] + self.args, cwd=self.root, env=self.env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.rc = p.wait()
        self.t = time.time() - t0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lanes", type=int, default=6)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--tag", default=time.strftime("%m%d_%H%M%S"))
    ap.add_argument("--rows", default="")
    ap.add_argument("--affected", default="")
    ap.add_argument("--report", default=DEFAULT_REPORT)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--hash", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--plan", action="store_true")
    a = ap.parse_args()

    rows, named, screens = table_rows()
    suite = [r for r in rows if r not in named]
    run_screens = True
    if a.affected:
        import selftest_lanes_affected as aff   # noqa: E402  (same folder)
        chosen = aff.select(a.affected, rows, named, screens, MAP, WT)
        if chosen is not None:
            suite, run_screens = chosen
    elif a.rows:
        want = [x for x in a.rows.split(",") if x]
        bad = [x for x in want if x not in rows]
        if bad:
            print(f"[lanes] unknown row(s): {','.join(bad)}", flush=True)
            return 2
        suite, run_screens = [r for r in rows if r in want], False
    ms = load_ms(a.report)
    solo = [r for r in suite if r in SOLO]
    lanes = plan([r for r in suite if r not in SOLO], screens if run_screens else [], max(1, a.lanes), ms)
    if solo:   # ray-traced / real-time rows: their own lane, started when every parallel lane has finished
        lanes.append({"rows": solo, "screens": False, "ms": sum(ms.get(r, 60000) for r in solo), "solo": True})
    total = len(suite) + (len(screens) if run_screens else 0)
    for k, L in enumerate(lanes):
        print(f"[plan] lane {k}: {len(L['rows'])} rows{' + screens' if L['screens'] else ''}"
              f"{' (SOLO, after the others)' if L.get('solo') else ''}, ~{L['ms'] // 1000} s", flush=True)
    if a.plan:
        for k, L in enumerate(lanes):
            print(f"  L{k}: {','.join(L['rows'])}", flush=True)
        return 0

    base = os.path.join(WT, "verify", "out", "lanes", a.tag)
    if os.path.isdir(base):
        for d in os.listdir(base):
            remove_root(os.path.join(base, d))
    os.makedirs(base, exist_ok=True)
    threads = []
    for k, L in enumerate(lanes):
        root = os.path.join(base, f"L{k}")
        build_root(root, a.exe)
        env = {kk: v for kk, v in os.environ.items() if not kk.upper().startswith("TD5RE_")}
        env.update({"TD5RE_NO_DIALOG": "1", "TD5RE_WINDOW_TITLE": f"TD5RE LANE {a.tag} {k}"})
        env["TD5RE_SELFTEST_ROWS"] = ",".join(L["rows"]) if L["rows"] else "ia9-smoke-split"
        if L["screens"]:
            env["TD5RE_SELFTEST_ROWS_SCREENS"] = "1"
            if not L["rows"]:
                env["TD5RE_SELFTEST_ROWS"] = ""
                env["TD5RE_SELFTEST_SCREENS_ONLY"] = "1"
        if a.hash:
            env["TD5RE_TICK_HASH"] = "1"
            env["TD5RE_TICK_HASH_FILE"] = os.path.join("log", "tickhash.csv")
        for kv in a.env:
            kk, _, v = kv.partition("=")
            env[kk] = v
        args = [os.path.join(root, "td5re.exe"), "--SelfTest=1", "--Windowed=1", "--VSync=0", "--SFXVolume=0",
                "--MusicVolume=0", "--RadioVolume=0"]
        if L["screens"] and not L["rows"]:
            args.append("--SelfTestSuite=1")
        th = Lane(k, L, root, args, env, base)
        threads.append(th)
    t0 = time.time()
    for th in threads:
        if not th.spec.get("solo"):
            th.start()
            time.sleep(2)
    solo_th = next((th for th in threads if th.spec.get("solo")), None)
    # progress: tail each lane's engine.log
    pos = [0] * len(threads)
    seen, n = set(), 0
    last_hb = time.time()
    while any(th.is_alive() for th in threads) or (solo_th and not solo_th.is_alive() and solo_th.rc is None):
        time.sleep(2)
        if solo_th and solo_th.rc is None and not solo_th.is_alive() and                 not any(th.is_alive() for th in threads if th is not solo_th):
            print(f"[lanes] parallel lanes done after {int(time.time() - t0)} s: the solo lane starts ({len(solo_th.spec['rows'])} rows)",
                  flush=True)
            solo_th.start()
        for k, th in enumerate(threads):
            lp = os.path.join(th.root, "log", "engine.log")
            try:
                with open(lp, "rb") as fh:
                    if os.path.getsize(lp) < pos[k]:
                        pos[k] = 0
                    fh.seek(pos[k])
                    chunk = fh.read()
                    cut = chunk.rfind(b"\n") + 1
                    pos[k] += cut
                    for line in chunk[:cut].decode("utf-8", "replace").splitlines():
                        m = ENGINE_STEP.search(line)
                        if m and (k, m.group(1)) not in seen:
                            seen.add((k, m.group(1)))
                            n += 1
                            print(f"[{n}/{total}] {m.group(1)} {m.group(2)} ({int(m.group(3)) // 1000} s, lane {k})",
                                  flush=True)
            except OSError:
                pass
        if time.time() - last_hb >= 30:
            alive = sum(th.is_alive() for th in threads)
            print(f"[wait] {int(time.time() - t0)} s, {alive} of {len(threads)} lanes running, {n}/{total} rows done",
                  flush=True)
            last_hb = time.time()
    wall = time.time() - t0

    # merge
    merged, rc = [], 0
    dfirst = {}
    for k, th in enumerate(threads):
        rep = os.path.join(th.root, "log", "selftest_report.csv")
        if th.rc not in (0, 1) or not os.path.exists(rep):
            rc = 1
            merged.append({"idx": "", "kind": "D", "name": f"lane-{k}-crashed", "status": "FAIL",
                           "note": f"lane {k} exit {th.rc}, report {'present' if os.path.exists(rep) else 'MISSING'}",
                           "lane": k})
            continue
        for r in csv.DictReader(open(rep, encoding="utf-8", errors="replace")):
            r["lane"] = k
            if r["kind"] != "D":
                merged.append(r)
            elif r["name"].startswith("degrade-") or r["status"] == "FAIL" or k == 0:
                if r["name"] not in dfirst or r["status"] == "FAIL":
                    dfirst[r["name"]] = r
    order = {r: i for i, r in enumerate(screens + rows)}
    merged.sort(key=lambda r: (0 if r["kind"] == "S" else 1, order.get(r["name"], 10 ** 6)))
    merged += sorted(dfirst.values(), key=lambda r: r["name"])
    cols = ["idx", "kind", "name", "status", "note", "load_ms", "run_ms", "frames", "avg_ms", "p95_ms", "max_ms",
            "sim_ticks", "buttons", "nav_reached", "nav_navigable", "ws_kb", "ws_peak_kb", "priv_kb", "gdi", "user",
            "handles", "heap_allocs", "heap_frees", "d_warns", "d_errs"]
    os.makedirs(os.path.join(WT, "log"), exist_ok=True)
    with open(os.path.join(WT, "log", "selftest_report.csv"), "w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for i, r in enumerate(merged):
            r["idx"] = i
            w.writerow(r)
    cnt = {s: sum(1 for r in merged if r["status"] == s) for s in ("PASS", "WARN", "FAIL", "SKIP")}
    if cnt["FAIL"]:
        rc = 1
    with open(os.path.join(WT, "log", "selftest_report.md"), "w", encoding="utf-8") as fh:
        fh.write(f"# TD5RE self-test report (lanes)\n\n{len(merged)} steps: **{cnt['PASS']} PASS / {cnt['WARN']} WARN / "
                 f"{cnt['FAIL']} FAIL / {cnt['SKIP']} SKIP** in {len(threads)} lanes, wall {int(wall)} s, exit {rc}\n\n")
        fh.write("| # | step | status | note | lane | run ms |\n|---|---|---|---|---|---|\n")
        for r in merged:
            fh.write(f"| {r['idx']} | {r['name']} | {r['status']} | {r['note']} | {r['lane']} | {r.get('run_ms', '')} |\n")
    if a.hash:   # each lane's per-row final hash, for an order-dependence comparison between two runs
        with open(os.path.join(WT, "log", f"lanes_hashes_{a.tag}.csv"), "w") as fh:
            for th in threads:
                hp = os.path.join(th.root, "log", "tickhash.csv")
                if os.path.exists(hp):
                    for line in open(hp):
                        if line.startswith("# end race"):
                            m = re.search(r"row=(\S+).*final=(\S+)", line)
                            if m:
                                fh.write(f"{m.group(1)},{m.group(2)},{th.k}\n")
    print(f"[lanes] {len(merged)} rows: {cnt['PASS']} PASS / {cnt['WARN']} WARN / {cnt['FAIL']} FAIL / {cnt['SKIP']} SKIP, "
          f"wall {int(wall)} s ({' '.join(f'L{th.k}={int(th.t)}s' for th in threads)}), exit {rc}", flush=True)
    for r in merged:
        if r["status"] == "FAIL":
            print(f"   FAIL {r['name']} (lane {r['lane']}): {r['note'][:160]}", flush=True)
    if not a.keep:
        for th in threads:
            remove_root(th.root)
    return rc


if __name__ == "__main__":
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    sys.exit(main())
