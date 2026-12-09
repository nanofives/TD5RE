#!/usr/bin/env python3
"""order_leak_check.py -- round I IA: a selftest row's result must not depend on what ran before it.

For each pair BEFORE>ROW: run ROW alone and run BEFORE,ROW in one process (TD5RE_SELFTEST_ROWS, tick hashes on),
then compare ROW's first-tick hash and final hash. Any difference is state leaking from one race into the next.
With --dump, the first sim tick of ROW is dumped in both runs and the differing actor fields are printed
(verify/tick_hash_diff.py dumpdiff).

  py -3.12 verify/order_leak_check.py --pairs "race-r7-lane-assist>race-r8-drag,race-r2-stress-max>mp-drag-2p" [--dump]

Rows must run in table order inside one process, so BEFORE must come before ROW in k_races (the script says so
when it does not). One line per pair: "[N/M] BEFORE>ROW PASS|FAIL first a/b final a/b". Exit 1 on any FAIL.
Launch through the machine test slot (proyectos_test_slot.py).
"""
import argparse
import os
import subprocess
import sys

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUN = [sys.executable, "-u", os.path.join(WT, "verify", "selftest_rows.py")]


def run(rows, tag, dump_race=None):
    th = os.path.join("log", f"th_ol_{tag}.csv")
    env = ["--env", "TD5RE_TICK_HASH=1", "--env", f"TD5RE_TICK_HASH_FILE={th}"]
    if dump_race is not None:
        env += ["--env", f"TD5RE_TICK_HASH_DUMP={dump_race}:0"]
    subprocess.run(RUN + ["--tag", f"ol_{tag}", "--rows", rows] + env, cwd=WT,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return os.path.join(WT, th)


def row_hashes(path, row):
    first = final = None
    race = None
    cur = None
    if not os.path.exists(path):
        return None, None, None
    with open(path) as f:
        for ln in f:
            if ln.startswith("# race"):
                toks = ln.split()
                cur = next((t[4:] for t in toks if t.startswith("row=")), None)
                if cur == row:
                    race = int(toks[2])
            elif ln.startswith("# end race") and cur == row:
                final = ln.split("final=")[-1].strip()
            elif cur == row and first is None and ln[:1].isdigit():
                first = ln.strip().split(",")[-1]
    return race, first, final


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pairs", required=True)
    ap.add_argument("--dump", action="store_true")
    a = ap.parse_args()
    pairs = [p.split(">") for p in a.pairs.split(",") if ">" in p]
    bad = 0
    for i, (before, row) in enumerate(pairs, 1):
        alone = run(row, f"{i}a", 0 if a.dump else None)
        both = run(f"{before},{row}", f"{i}b", 1 if a.dump else None)
        ra, fa, za = row_hashes(alone, row)
        rb, fb, zb = row_hashes(both, row)
        if rb == 0:
            print(f"[{i}/{len(pairs)}] {before}>{row} SKIP {before} comes after {row} in the table", flush=True)
            continue
        ok = fa is not None and fa == fb and za == zb
        bad += not ok
        print(f"[{i}/{len(pairs)}] {before}>{row} {'PASS' if ok else 'FAIL'} first {fa}/{fb} final {za}/{zb}", flush=True)
        if not ok and a.dump:
            subprocess.run([sys.executable, os.path.join(WT, "verify", "tick_hash_diff.py"), "dumpdiff",
                            alone + ".dump0_0.bin", both + ".dump1_0.bin"], cwd=WT)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
