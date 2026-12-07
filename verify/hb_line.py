"""hb_line.py -- round H HB: the fixed per-configuration measurement for the SMART racing line.

    py -3.12 -u -I verify/hb_line.py run   --tag hb0 --tracks 26,9r [--env-b KNOB=V,...] [--arms A,B] [--jobs 8]
    py -3.12 -u -I verify/hb_line.py verdict --tag hb0 [--tracks 26,9r] [--btag hb1]

Per configuration: verify/zc_smart_line.py, 3 race seeds (default, 11, 22) x traffic 0 and 3, line OFF (arm A:
TD5RE_AI_SMART_LINE=0) vs line ON (arm B: TD5RE_AI_SMART_LINE_EXCLUDE=none, plus --env-b). Both arms pin
TD5RE_AI_MODEL=1 (SMART). Run dirs: verify/out/zc/<tag>{A,B}_{d,11,22}/t<cfg>_tr<T>_d1.

Verdict (the brief's rule): a configuration PASSES when, with the line on, in BOTH traffic settings,
mean time d% <= +3, stall episodes <= the line-off count and spin episodes <= the line-off count
(summed over the 3 seeds, before the common timing point; zc_smart_line.py compare()).
--btag reads arm B from another tag (A stays from --tag), so a fix can be measured without re-running A.
--apre / --bpre compare any two arms by full tag prefix (e.g. the line ON before vs after a change:
  verdict --tag x --apre hbS6baseB --bpre hbS6mB); the verdict column then reads "new vs old".
"""
import argparse
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zc_smart_line as Z  # noqa: E402

SEEDS = [("d", None), ("11", 11), ("22", 22)]
HERE = os.path.dirname(os.path.abspath(__file__))


def cmd_run(a):
    arms = a.arms.split(",")
    for arm in arms:
        env = "AI_MODEL=1," + ("AI_SMART_LINE=0" if arm == "A" else "AI_SMART_LINE_EXCLUDE=none")
        if arm == "B" and a.env_b:
            env += "," + a.env_b
        for sd, seed in SEEDS:
            cmd = [sys.executable, "-u", "-I", os.path.join(HERE, "zc_smart_line.py"), "run",
                   "--tag", f"{a.tag}{arm}_{sd}", "--tracks", a.tracks, "--traffic", "0,3",
                   "--env", env, "--jobs", str(a.jobs)]
            if a.exe:
                cmd += ["--exe", a.exe]
            if seed is not None:
                cmd += ["--seed", str(seed)]
            print(f"[hb] arm {arm} seed {sd}: {env}", flush=True)
            subprocess.call(cmd)


def verdict(atag, btag, tracks=None, apre=None, bpre=None):
    per = {}
    for sd, _ in SEEDS:
        a = f"{apre}_{sd}" if apre else f"{atag}A_{sd}"
        b = f"{bpre}_{sd}" if bpre else f"{btag}B_{sd}"
        for r in Z.compare(Z.load(a), Z.load(b), quiet=True):
            per.setdefault(r["name"], []).append(r)
    cfgs = {}
    for n, rs in per.items():
        tok, tr = n.split("_")[0][1:], n.split("_")[1]
        if tracks and tok not in tracks:
            continue
        ma = sum(r["a"] for r in rs) / len(rs)
        mb = sum(r["b"] for r in rs) / len(rs)
        cfgs.setdefault(tok, {})[tr] = dict(seeds=len(rs), a=ma, b=mb, dp=100.0 * (mb - ma) / ma,
                                            sa=sum(r["sa"] for r in rs), sb=sum(r["sb"] for r in rs),
                                            pa=sum(r["pa"] for r in rs), pb=sum(r["pb"] for r in rs),
                                            per=[round(r["dp"], 1) for r in rs])
    print("| config | tr0 off -> on (d%) | tr0 stalls | tr0 spins | tr3 off -> on (d%) | tr3 stalls | tr3 spins | seeds | verdict |")
    print("|---|---|---|---|---|---|---|---|---|")
    out = {}
    for tok in sorted(cfgs, key=lambda x: (int(x.rstrip("r")), x)):
        c = cfgs[tok]
        why = []
        cells = []
        nseeds = []
        for tr in ("tr0", "tr3"):
            v = c.get(tr)
            if not v:
                cells += ["-", "-", "-"]
                why.append(f"{tr} missing")
                continue
            nseeds.append(v["seeds"])
            cells += [f"{v['a']:.0f} -> {v['b']:.0f} ({v['dp']:+.1f}%)", f"{v['sa']} -> {v['sb']}", f"{v['pa']} -> {v['pb']}"]
            if v["dp"] > 3.0:
                why.append(f"{tr} slower")
            if v["sb"] > v["sa"]:
                why.append(f"{tr} stalls")
            if v["pb"] > v["pa"]:
                why.append(f"{tr} spins")
        ok = not why and all(n == 3 for n in nseeds)
        if not all(n == 3 for n in nseeds):
            why.append("seeds missing")
        out[tok] = ok
        print(f"| {tok} | " + " | ".join(cells) + f" | {'/'.join(map(str, nseeds))} | {'PASS' if ok else 'FAIL: ' + ', '.join(why)} |")
    return out


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--tag", required=True)
    r.add_argument("--tracks", required=True)
    r.add_argument("--arms", default="A,B")
    r.add_argument("--env-b", default="")
    r.add_argument("--exe", default=None)
    r.add_argument("--jobs", type=int, default=8)
    v = sub.add_parser("verdict")
    v.add_argument("--tag", required=True)
    v.add_argument("--btag", default=None)
    v.add_argument("--tracks", default=None)
    v.add_argument("--apre", default=None, help="full tag prefix of the A side (e.g. hbS6baseB): compares any two arms")
    v.add_argument("--bpre", default=None, help="full tag prefix of the B side")
    a = ap.parse_args()
    if a.cmd == "run":
        cmd_run(a)
    else:
        verdict(a.tag, a.btag or a.tag, a.tracks.split(",") if a.tracks else None, a.apre, a.bpre)


if __name__ == "__main__":
    main()
