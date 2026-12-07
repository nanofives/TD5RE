"""ha_ab.py -- round H HA: the branch-stall A/B, the seeds run IN PARALLEL (one exe lane per seed).

    py -3.12 -I verify/ha_ab.py --tag base [--rows a,b] [--seeds 0,11,22] [--env K=V ...] [--exe td5re.exe]

Same judge as verify/ga_ab.py (its rows_of / stall_ticks), same outputs under verify/out/ga/<tag>_s<seed>/. Each seed
is one ga_rows.py launch through the machine test slot, from its own lane (a copy of the exe), so three seeds take
the time of one. Prints one line per row and seed as the seed finishes, the totals, and where every stall happened
(the selftest's "za: slot N stalled" lines)."""
import argparse, os, re, subprocess, sys, time
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "ga")
sys.path.insert(0, os.path.join(WT, "verify"))
import ga_ab  # noqa: E402

ROWS7 = ("g1-branch-london-fwd,g1-branch-swiss-fwd,g1-branch-swiss-rev,g1-branch-cape-fwd,g1-branch-cape-rev,"
         "za-td6-branch-london-rev,za-td6-branch-pelton")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"


def stall_sites(rd):
    """[(row, slot, raw, 'BRANCH'|'main road', rel)] from the selftest log, in race order"""
    out = []
    row = "?"
    for f in ("frontend.log", "engine.log", "race.log"):
        p = os.path.join(rd, f)
        if not os.path.exists(p):
            continue
        for ln in open(p, errors="replace"):
            m = re.search(r"=== step \d+/\d+: ([\w-]+) ===", ln)
            if m:
                row = m.group(1)
            m = re.search(r"za: slot (\d+) stalled \d+ ticks at raw span (\d+) \((BRANCH|main road)\) rel=(\d+)", ln)
            if m:
                out.append((row, int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4))))
    return out


def log_counts(rd):
    """{row: (verdict, branch, main)} from the selftest's own verdict line (the report CSV cuts a PASS row's note
    before the main-road count, so ga_ab.py counts main-road stalls of failing rows only)"""
    res = {}
    for f in ("engine.log", "frontend.log", "race.log"):
        p = os.path.join(rd, f)
        if not os.path.exists(p):
            continue
        for ln in open(p, errors="replace"):
            m = re.search(r"\] ([\w-]+): branch stalls (\d+) .*main-road stalls (\d+) -> (PASS|FAIL)", ln)
            if m:
                res[m.group(1)] = (m.group(4), int(m.group(2)), int(m.group(3)))
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True); ap.add_argument("--rows", default=ROWS7)
    ap.add_argument("--seeds", default="0,11,22"); ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--exe", default="td5re.exe"); ap.add_argument("--timeout", type=int, default=1500)
    ap.add_argument("--sites", action="store_true", help="list every stall site")
    a = ap.parse_args()
    procs = []
    for sd in a.seeds.split(","):
        tag = f"{a.tag}_s{sd}"
        cmd = ["py", "-3.12", SLOT, "py", "-3.12", "-u", "-I", os.path.join(WT, "verify", "ga_rows.py"), "--tag", tag,
               "--rows", a.rows, "--env", "TD5RE_PROGRESS_WATCH=1", "--lane", f"{a.tag}_s{sd}", "--exe", a.exe,
               "--timeout", str(a.timeout)]
        for e in a.env: cmd += ["--env", e]
        if sd != "0": cmd += ["--env", f"TD5RE_RACE_SEED={sd}"]
        procs.append((sd, tag, subprocess.Popen(cmd, cwd=WT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)))
    t0 = time.time(); left = {sd for sd, _, _ in procs}; done = 0
    tot_b = tot_m = fails = tot_t = 0
    nrows = len(a.rows.split(","))
    hashes = []
    while left:
        time.sleep(5)
        for sd, tag, p in procs:
            if sd in left and p.poll() is not None:
                left.discard(sd)
                rd = os.path.join(OUT, tag)
                res = ga_ab.rows_of(rd)
                lc = log_counts(rd)
                tot_t += ga_ab.stall_ticks(rd)
                for row in a.rows.split(","):
                    st_, b, m, h = res.get(row, ("MISSING", -1, -1, "-"))
                    if row in lc and st_ != "MISSING":
                        b, m = lc[row][1], lc[row][2]      # the full counts; the verdict stays the report's
                    done += 1
                    print(f"[{done}/{nrows * len(procs)}] {tag} {row:26s} {st_:7s} branch {b:3d} main {m:3d} final {h}", flush=True)
                    tot_b += max(b, 0); tot_m += max(m, 0); fails += st_ != "PASS"
                    hashes.append(f"{sd}:{row}:{h}")
                if a.sites:
                    for (row, sl, raw, where, rel) in stall_sites(rd):
                        print(f"      site {tag} {row} slot {sl} raw {raw} {where} rel {rel}", flush=True)
        if left and int(time.time() - t0) % 30 < 5:
            print(f"[wait] {int(time.time() - t0)} s, seeds still going: {sorted(left)}", flush=True)
    print(f"[{a.tag}] TOTAL branch stalls {tot_b} main-road stalls {tot_m} failing rows {fails} of {nrows * len(procs)} "
          f"racer stall ticks {tot_t}  ({int(time.time() - t0)} s)", flush=True)
    with open(os.path.join(OUT, f"{a.tag}_hashes.txt"), "w") as f:
        f.write("\n".join(sorted(hashes)) + "\n")


if __name__ == "__main__":
    sys.exit(main())
