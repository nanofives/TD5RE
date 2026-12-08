"""ga_ab.py -- round G GA: A/B the branch-stall rows over race seeds.

    py -3.12 -I verify/ga_ab.py --tag x --rows a,b --seeds 0,11,22 [--env K=V ...]

Seed 0 = the row's default seed (TD5RE_RACE_SEED unset). Runs each seed as one ga_rows.py launch (sequential, the
selftest writes log/ relative to the cwd), then prints per row and seed: verdict, branch / main stalls (za note) and
the final tick hash, plus totals. Launch through the machine test slot."""
import argparse, os, re, subprocess, sys
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "ga")
sys.path.insert(0, os.path.join(WT, "verify"))
import tick_hash_diff  # noqa: E402
import csv

def rows_of(rd):
    res = {}
    fin = {}
    hp = os.path.join(rd, "tickhash.csv")
    if os.path.exists(hp):
        for r in tick_hash_diff.load(hp):
            fin[r["row"]] = tick_hash_diff.final_of(r)
    p = os.path.join(rd, "selftest_report.csv")
    if not os.path.exists(p):
        return res
    with open(p, newline="", errors="replace") as f:
        rdr = csv.reader(f); hdr = next(rdr)
        ik, iname, ist, inote = hdr.index("kind"), hdr.index("name"), hdr.index("status"), hdr.index("note")
        for r in rdr:
            if len(r) > inote and r[ik] == "R":
                mb = re.search(r"branch stalls (\d+)", r[inote])
                mm = re.search(r"main-road stalls (\d+)", r[inote])
                res[r[iname]] = (r[ist], int(mb.group(1)) if mb else -1, int(mm.group(1)) if mm else -1, fin.get(r[iname], "-"))
    return res

def log_counts(rd):
    """{row: (verdict, branch, main)} from the selftest's own verdict line in the logs. [round H HA] The report CSV cuts
    a row's note at ~120 characters, and a PASS row's note starts with the invariant summary, so its main-road count
    was cut off: rows_of() alone counted main-road stalls of FAILING rows only (master read 29..32 where the full
    count is 50). main() now takes both counts from here; the verdict stays the report's."""
    res = {}
    for f in ("engine.log", "frontend.log", "race.log"):
        p = os.path.join(rd, f)
        if not os.path.exists(p):
            continue
        for ln in open(p, errors="replace"):
            m = re.search(r"\] ([\w-]+): branch stalls (\d+) .*main-road stalls (\d+) -> (PASS|FAIL)", ln)
            if m:
                me = re.search(r"branch entries (\d+)", ln)   # [round I ID] corridor entries, for the 3% rate and the "entries within 10%" rule
                res[m.group(1)] = (m.group(4), int(m.group(2)), int(m.group(3)), int(me.group(1)) if me else -1)
    return res

def stall_ticks(rd):
    """racer stall time: sum of progress_watch END 'after=' for slots 0..5, per row in race order"""
    tot = 0
    for f in ("race.log", "engine.log"):
        p = os.path.join(rd, f)
        if not os.path.exists(p):
            continue
        for ln in open(p, errors="replace"):
            if "progress_watch: END slot=" in ln:
                m = re.search(r"slot=(\d+) after=(\d+)", ln)
                if m and int(m.group(1)) < 6:
                    tot += int(m.group(2))
    return tot

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True); ap.add_argument("--rows", required=True)
    ap.add_argument("--seeds", default="0,11,22"); ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--lane", default=None, help="run each seed from its own exe copy (lane <lane>_s<seed>)")
    a = ap.parse_args()
    tot_b = tot_m = fails = 0
    tot_t = 0
    for sd in a.seeds.split(","):
        tag = f"{a.tag}_s{sd}"
        cmd = [sys.executable, "-u", "-I", os.path.join(WT, "verify", "ga_rows.py"), "--tag", tag, "--rows", a.rows,
               "--env", "TD5RE_PROGRESS_WATCH=1"]
        for e in a.env: cmd += ["--env", e]
        if sd != "0": cmd += ["--env", f"TD5RE_RACE_SEED={sd}"]
        if a.lane: cmd += ["--lane", f"{a.lane}_s{sd}"]
        subprocess.run(cmd, cwd=WT, stdout=subprocess.DEVNULL)
        res = rows_of(os.path.join(OUT, tag))
        lc = log_counts(os.path.join(OUT, tag))
        tot_t += stall_ticks(os.path.join(OUT, tag))
        for row in a.rows.split(","):
            st_, b, m, h = res.get(row, ("MISSING", -1, -1, "-"))
            if row in lc and st_ != "MISSING":
                b, m = lc[row][1], lc[row][2]      # the full counts (see log_counts)
            print(f"[{tag}] {row:28s} {st_:5s} branch {b:3d} main {m:3d} final {h}", flush=True)
            tot_b += max(b, 0); tot_m += max(m, 0); fails += st_ != "PASS"
    print(f"[{a.tag}] TOTAL branch stalls {tot_b} main-road stalls {tot_m} failing rows {fails} racer stall ticks {tot_t}", flush=True)

if __name__ == "__main__":
    sys.exit(main())
