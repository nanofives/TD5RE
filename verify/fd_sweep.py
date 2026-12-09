#!/usr/bin/env python3
"""[round F FD] Auto-track (slot 60) seed sweep: generation audits + one selftest race per seed.

Per seed, ONE launch of the dev exe in the worktree root:
  * --mode gen  : generate level090 (STREAM=0, REUSE=0) and quit a few ticks into the race;
  * --mode race : run selftest row(s) (--rows) on that seed (the row generates the level).
Afterwards the level files (STRIP.DAT, NETWORK.JSON, MODELS.DAT, MESHTAG.BIN, GENSTAMP.TXT),
race.log / engine.log and the selftest report are copied to <out>/<tag>_<seed>/, and the
generator's own audits are run on them:
  re/tools/tg_strip_audit.py STRIP.DAT, re/tools/tg_network_audit.py NETWORK.JSON,
  verify/sc_dirt_audit.py (nothing above a shortcut's dirt),
  verify/ra_mouth_audit.py (no hole in the ground around a roundabout's mouths; column ramouth),
  plus counts of the race.log audit lines (on-road guard rejects, over-water rejects,
  R14COAST straddles, YF water audit) and the fork lines (side L/R).
One summary row per seed goes to <out>/<tag>_summary.tsv and stdout as "[N/M] seed STATUS".

Every TD5RE_* variable of the caller is dropped first (they persist in a shell); pass knobs
with --env KEY=VAL (repeatable). Audio is muted, graphics minimal, the window sent to the back.
Run it through the machine test slot.

    py -3.12 verify/fd_sweep.py --out <dir> --seeds 1,2,3 --tag left --env TD5RE_TG_NET_LEFT=1
    py -3.12 verify/fd_sweep.py --mode race --rows fd1-left-race --out <dir> --seeds 1,2 ...
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

GFX = ["--Windowed=1", "--Lighting=0", "--Quality=0", "--SunShadows=0",
       "--Reflections=0", "--WetRoads=0", "--StreetLights=0", "--CarLights=0",
       "--LegacyShadows=0", "--GIQuality=0", "--ShadowRays=0",
       "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]
MUTE = ["--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]
LEVEL_FILES = ("STRIP.DAT", "NETWORK.JSON", "MODELS.DAT", "MESHTAG.BIN", "GENSTAMP.TXT")


def send_to_back(pid: int) -> None:
    user32 = ctypes.windll.user32
    found = []
    PROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def cb(hwnd, _lp):
        p = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(p))
        if p.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True
    user32.EnumWindows(PROC(cb), 0)
    for h in found:
        user32.SetWindowPos(h, 1, 0, 0, 0, 0, 0x13)


def sha_md5(path: str) -> tuple[str, str]:
    b = open(path, "rb").read()
    return hashlib.sha256(b).hexdigest()[:8].upper(), hashlib.md5(b).hexdigest()[:8].upper()


def run_audit(script: str, arg: str, root: str) -> tuple[int, str]:
    if not os.path.exists(arg):
        return -1, "missing"
    p = subprocess.run([sys.executable, "-I", os.path.join(root, script), arg],
                       capture_output=True, text=True, cwd=root)
    out = (p.stdout + p.stderr).strip().splitlines()
    bad = [ln for ln in out if re.search(r"FAIL|VIOL|ERROR", ln, re.I)]
    return p.returncode, ("; ".join(bad[:3]) if bad else (out[-1] if out else ""))


def count(text: str, pat: str) -> int:
    return len(re.findall(pat, text, re.M))


def run_seed(root: str, seed: str, out: str, extra: dict, a, idx: int, total: int) -> dict:
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("TD5RE_")}
    env.update({
        "TD5RE_AUTOTRACK_SEED": seed,
        "TD5RE_AUTOTRACK_REUSE": "0",
        "TD5RE_RT": "0",
        "TD5RE_WINDOW_TITLE": "TD5RE fd-sweep %s %s" % (a.tag, seed),
    })
    if a.mode == "gen":
        env["TD5RE_AUTOTRACK_STREAM"] = "0"
    else:
        env["TD5RE_SELFTEST_ROWS"] = a.rows
    env.update(extra)
    rr = a.runroot or root   # where the exe runs (its log/ and level090); the audits always run from root
    logd = os.path.join(rr, "log")
    os.makedirs(logd, exist_ok=True)
    for f in ("race.log", "engine.log", "frontend.log", "selftest_report.csv", "selftest_report.md", "tickhash.csv"):
        p = os.path.join(logd, f)
        if os.path.exists(p):
            os.remove(p)
    lvl = os.path.join(rr, "re", "assets", "levels", "level090")
    if os.path.islink(lvl) or (hasattr(os.path, "isjunction") and os.path.isjunction(lvl)):
        raise SystemExit("level090 under %s is a link: refusing to delete through it" % rr)
    if os.path.isdir(lvl):
        shutil.rmtree(lvl)
    exe = os.path.join(rr, a.exe)
    if a.mode == "gen":
        args = [exe, "--AutoRace=1", "--SkipIntro=1", "--DefaultTrack=60", "--VSync=0",
                "--RaceTraceMaxSimTicks=%d" % a.ticks, "--TutorialOverlay=0"] + GFX + MUTE
    else:
        args = [exe, "--SelfTest=1", "--Windowed=1"] + MUTE
    args += a.arg
    t0 = time.time()
    p = subprocess.Popen(args, cwd=rr, env=env)
    for _ in range(20):
        time.sleep(0.5)
        send_to_back(p.pid)
    try:
        rc = p.wait(timeout=a.timeout)
    except subprocess.TimeoutExpired:
        p.kill()            # PID-scoped: only the process this script started
        rc = "TIMEOUT"
    dt = time.time() - t0
    dst = os.path.join(out, "%s_%s" % (a.tag, seed))
    os.makedirs(dst, exist_ok=True)
    for f in ("race.log", "engine.log", "selftest_report.csv", "selftest_report.md", "tickhash.csv"):
        q = os.path.join(logd, f)
        if os.path.exists(q):
            shutil.copy(q, os.path.join(dst, f))
    for f in LEVEL_FILES:
        q = os.path.join(lvl, f)
        if os.path.exists(q):
            shutil.copy(q, os.path.join(dst, f))
    race = ""
    for f in ("race.log", "engine.log"):
        q = os.path.join(dst, f)
        if os.path.exists(q):
            race += open(q, encoding="utf-8", errors="replace").read()
    forks = re.findall(r"trackgen: fork \d+ (\w+) F=(\d+) len=(\d+) .*side=([LR])", race)
    row = {
        "seed": seed, "rc": rc, "secs": int(dt),
        "forks": len(forks),
        "left": sum(1 for f in forks if f[3] == "L"),
        "left_list": " ".join("%s:%s+%s" % (f[0], f[1], f[2]) for f in forks if f[3] == "L"),
        "guard_rej": count(race, r"on-road guard: rejected"),
        "water_rej": count(race, r"over-water audit: rejected"),
        "coast": (re.findall(r"R14COAST: (\d+) meshes straddle", race) or ["0"])[-1],
        "mesh_cap": count(race, r"(?i)mesh.*(cap|clamp).*256|256.*mesh"),
        "eng_left": count(race, r"corridor on the LEFT"),
        # [round F FD feature 3] shortcuts: detours planned / cancelled, shortcuts built (their savings), refused
        "detours": count(race, r"\[DETOUR\] \d+ planned"),
        "detour_cancel": count(race, r"\[DETOUR\] \d+ at node \d+ dropped|\[DETOUR\] \d+: no window"),
        "sc": count(race, r"\[SHORTCUT\] (detour \d+: )?F=\d+"),
        "sc_save": " ".join(re.findall(r"\[SHORTCUT\] (?:detour \d+: )?F=\d+ L=\d+ R=\d+ side=\w saves (\d+)%", race)),
        "sc_refused": " | ".join(re.findall(r"\[SHORTCUT\] detour \d+ \(node \d+, \d+ spans\) has no shortcut: (.*)", race)),
        "sc_signs": count(race, r"\[SHORTCUT\] sign at span"),
        # [round I IC item 8] spans over their PER-BIOME grade cap (the 0.20 absolute cap is the strip audit's)
        "grade_over": int((re.findall(r"\[R21 GRADE\].*?(\d+) span\(s\) over cap", race) or ["-1"])[-1]),
        "grade_max": (re.findall(r"\[R21 GRADE\].*? max ([\d.]+) \(aim", race) or ["-"])[-1],
        # [round I IC item 7] which shipped panorama the sky was borrowed from
        "sky": (re.findall(r"trackgen: sky from level(\d+)", race) or ["-"])[-1],
    }
    sd = os.path.join(dst, "STRIP.DAT")
    nj = os.path.join(dst, "NETWORK.JSON")
    row["strip_audit"] = run_audit("re/tools/tg_strip_audit.py", sd, root)[0]
    row["net_audit"], row["net_note"] = run_audit("re/tools/tg_network_audit.py", nj, root)
    md = os.path.join(dst, "MODELS.DAT")
    row["models"] = "%s/%s" % sha_md5(md) if os.path.exists(md) else "-"
    # [round F FD feature 4] no foreign mesh inside a roundabout island (verify/ra_island_audit.py)
    row["ra_island"] = 0
    if os.path.exists(md) and os.path.exists(os.path.join(dst, "MESHTAG.BIN")) and ("island of F=" in race or "[DIVIDED] median" in race):
        lg = os.path.join(dst, "_ra_islands.log")
        with open(lg, "w", encoding="utf-8") as fh:
            fh.write("\n".join(l for l in race.splitlines() if "island of F=" in l or "outline F=" in l or "[DIVIDED] median" in l))
        out = subprocess.run([sys.executable, os.path.join(root, "verify", "ra_island_audit.py"), dst, lg],
                             capture_output=True, text=True)
        row["ra_island"] = len(re.findall(r"^FAIL", out.stdout, re.M))
    # [round H HE item 2] no hole in the ground around a roundabout's mouths (verify/ra_mouth_audit.py)
    row["ra_mouth"] = 0
    row["ra_mouth_note"] = ""
    if os.path.exists(md) and os.path.exists(os.path.join(dst, "MESHTAG.BIN")) and "outline F=" in race:
        lg = os.path.join(dst, "_ra_outline.log")
        with open(lg, "w", encoding="utf-8") as fh:
            fh.write(chr(10).join(l for l in race.splitlines() if "outline F=" in l))
        out = subprocess.run([sys.executable, os.path.join(root, "verify", "ra_mouth_audit.py"), dst, lg],
                             capture_output=True, text=True)
        fails = re.findall(r"^FAIL (.*)$", out.stdout, re.M)
        row["ra_mouth"] = len(fails)
        row["ra_mouth_note"] = " | ".join(fails)[:400]
    # [round F FD feature 6] set pieces: nothing inside one (verify/sp_footprint_audit.py), and the smallest
    # measured setback of a standing piece from the road edge
    row["sp_fail"] = 0
    gaps = [float(g) for g in re.findall(r"\[SETPIECE\] \S+ at span \d+ side [LR] \(\S+ run \d+-\d+\) gap ([\d.]+) m(?! floating)", race)]
    row["sp_n"] = len(re.findall(r"\[SETPIECE\] \S+ at span", race))
    row["sp_mingap"] = ("%.1f" % min(gaps)) if gaps else "-"
    if os.path.exists(md) and os.path.exists(os.path.join(dst, "MESHTAG.BIN")) and row["sp_n"]:
        lg = os.path.join(dst, "_sp.log")
        with open(lg, "w", encoding="utf-8") as fh:
            fh.write(chr(10).join(l for l in race.splitlines() if "[PREFAB] span" in l))
        out = subprocess.run([sys.executable, os.path.join(root, "verify", "sp_footprint_audit.py"), dst, lg],
                             capture_output=True, text=True)
        row["sp_fail"] = len(re.findall(r"^FAIL", out.stdout, re.M))
    # [round F FD feature 3] nothing above a shortcut's dirt (verify/sc_dirt_audit.py: any non-dirt triangle more
    # than 8 units over a dirt point is a FAIL line)
    row["dirt"] = 0
    row["dirt_note"] = ""
    if os.path.exists(md) and os.path.exists(os.path.join(dst, "MESHTAG.BIN")) and row["sc"]:
        out = subprocess.run([sys.executable, os.path.join(root, "verify", "sc_dirt_audit.py"), dst],
                             capture_output=True, text=True)
        fails = re.findall(r"^FAIL (.*)$", out.stdout, re.M)
        row["dirt"] = len(fails)
        row["dirt_note"] = " | ".join(fails)[:400]
    if a.mode == "race":
        rep = os.path.join(dst, "selftest_report.csv")
        verdicts = []
        if os.path.exists(rep):
            import csv
            with open(rep, encoding="utf-8", errors="replace", newline="") as fh:
                for r in csv.DictReader(fh):
                    if r.get("kind") == "R":
                        verdicts.append("%s=%s" % (r.get("name"), r.get("status")))
        row["rows"] = " ".join(verdicts) if verdicts else "NO-REPORT"
        notes = re.findall(r"^.*fd\d-[\w-]+: (.*) -> (PASS|FAIL)\s*$", race, re.M)
        row["note"] = notes[-1][0][:300] if notes else ""
        thp = os.path.join(dst, "tickhash.csv")
        th = re.findall(r"^# end race \d+ row=(\S+) ticks=(\d+) final=([0-9A-F]+)",
                        open(thp, encoding="utf-8", errors="replace").read(), re.M) if os.path.exists(thp) else []
        row["tick_hash"] = " ".join("%s:%s@%s" % (r, f, t) for r, t, f in th) if th else "-"
    ok = (row["strip_audit"] == 0 and row["net_audit"] == 0 and row["ra_island"] == 0 and row["sp_fail"] == 0
          and row["dirt"] == 0 and row["ra_mouth"] == 0 and rc in (0, "0")
          and (not a.grade_gate or row["grade_over"] == 0))
    if a.mode == "race":
        ok = ok and "FAIL" not in row.get("rows", "") and row.get("rows") != "NO-REPORT"
    row["status"] = "PASS" if ok else "FAIL"
    print("[%d/%d] seed %s %s (rc=%s %ds forks=%d left=%d guard=%d water=%d net=%s strip=%s raisl=%s ramouth=%d sp=%d spfail=%d "
          "spgap=%s det=%d/%d sc=%d save=%s signs=%d dirt=%d grade_over=%d gmax=%s sky=%s %s %s)" % (
        idx, total, seed, row["status"], rc, dt, row["forks"], row["left"], row["guard_rej"],
        row["water_rej"], row["net_audit"], row["strip_audit"], row["ra_island"], row["ra_mouth"], row["sp_n"], row["sp_fail"],
        row["sp_mingap"], row["detours"], row["detour_cancel"], row["sc"], row["sc_save"] or "-", row["sc_signs"],
        row["dirt"], row["grade_over"], row["grade_max"], row["sky"], row.get("rows", ""),
        row.get("tick_hash", "")), flush=True)
    return row


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--seeds", required=True)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--tag", default="run")
    ap.add_argument("--mode", choices=("gen", "race"), default="gen")
    ap.add_argument("--rows", default="")
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--ticks", type=int, default=30)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--runroot", default="", help="run the exe in this folder (its own log/ and level090), not the tree")
    ap.add_argument("--arg", action="append", default=[], help="extra CLI arg for the exe (repeatable)")
    ap.add_argument("--grade-gate", action="store_true",
                    help="[round I IC item 8] FAIL a seed with any span over its per-biome grade cap (default: report only)")
    a = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    extra = dict(kv.split("=", 1) for kv in a.env)
    seeds = [s for s in a.seeds.split(",") if s]
    os.makedirs(a.out, exist_ok=True)
    rows = []
    for i, s in enumerate(seeds):
        rows.append(run_seed(root, s, a.out, extra, a, i + 1, len(seeds)))
    keys = list(rows[0].keys()) if rows else []
    with open(os.path.join(a.out, "%s_summary.tsv" % a.tag), "w", encoding="utf-8") as f:
        f.write("\t".join(keys) + "\n")
        for r in rows:
            f.write("\t".join(str(r.get(k, "")) for k in keys) + "\n")
    npass = sum(1 for r in rows if r["status"] == "PASS")
    print("summary: %d/%d PASS -> %s" % (npass, len(rows), os.path.join(a.out, "%s_summary.tsv" % a.tag)))
    return 0 if npass == len(rows) else 1


if __name__ == "__main__":
    sys.exit(main())
