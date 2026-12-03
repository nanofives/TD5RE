"""round_z_ze.py -- round Z child ZE: A/B runs of selftest rows (actor order, finish time).

    py -3.12 -I verify/round_z_ze.py run --tag o1_moscow --rows ze1-order-moscow [--arg --SmartAI=0]
           [--extra TD5RE_ACTOR_ORDER_FAITHFUL=0] [--extra TD5RE_RACE_SEED=7] [--n 3]
    py -3.12 -I verify/round_z_ze.py table --tags a,b,c        # verdict + final tick hash per row
    py -3.12 -I verify/round_z_ze.py summary --tags a,b,c      # finish order + stall counts from race.log

Same launch contract as verify/round_y_yk_det.py (windowed, sent to the back, unique title, every
inherited TD5RE_* cleared, only our own PID killed), plus extra command-line args (--arg) and
TD5RE_PROGRESS_WATCH=1 on every run so stalls are counted. Output: verify/out/round_z_ze/<tag>/.
Launch through the machine test slot (proyectos_test_slot.py).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "round_z_ze")
sys.path.insert(0, os.path.join(WT, "verify"))
import round_y_yk_det as yk  # noqa: E402

LOGS = ("selftest_report.csv", "selftest_report.md", "race.log", "engine.log", "frontend.log")


def one_run(tag, rows, hashmode, extra, args_extra, timeout, exe):
    rd = os.path.join(OUT, tag)
    if os.path.isdir(rd):
        shutil.rmtree(rd)
    os.makedirs(rd)
    log = os.path.join(WT, "log")
    os.makedirs(log, exist_ok=True)
    for f in LOGS:
        try:
            os.remove(os.path.join(log, f))
        except OSError:
            pass
    title = "TD5RE ze " + tag
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update({"TD5RE_WINDOW_TITLE": title, "TD5RE_TICK_HASH": str(hashmode),
                "TD5RE_TICK_HASH_FILE": os.path.join(rd, "tickhash.csv"),
                "TD5RE_PROGRESS_WATCH": "1", "TD5RE_SELFTEST_ROWS": rows})
    for kv in extra:
        k, v = kv.split("=", 1)
        env[k] = v
    args = [os.path.join(WT, exe), "--SelfTest=1", "--Windowed=1"] + list(args_extra)
    t0 = time.time()
    p = subprocess.Popen(args, cwd=WT, env=env)
    sent = killed = False
    while p.poll() is None:
        time.sleep(0.5)
        if not sent:
            sent = yk.send_to_back(title)
        if time.time() - t0 > timeout:
            p.kill()          # our own PID only
            killed = True
            time.sleep(2)
            break
    for f in LOGS:
        src = os.path.join(log, f)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(rd, f))
    with open(os.path.join(rd, "cmd.txt"), "w") as fh:
        fh.write(" ".join(args) + "\n" + "\n".join(extra) + "\n")
    print(f"[run] {tag} {'KILLED(timeout)' if killed else 'exit ' + str(p.returncode)} "
          f"after {int(time.time() - t0)} s", flush=True)
    return rd


FIN = re.compile(r"Actor finish: slot=(\d+) mode=(\S+).*?timer=(-?\d+)")
STALL = re.compile(r"progress_watch: STALL tick=\d+ slot=(\d+) kind=(\S+)")
SUB = re.compile(r"finish_subtick: slot=(\d+) sub_progress=(-?\d+) denom=(-?\d+) subtick=(-?\d+)")
F1K = re.compile(r"finish_time_1000: slot=(\d+) ticks=(-?\d+) subtick=(-?\d+) value=(-?\d+)")
SHOW = re.compile(r"results_time_1000: slot=(\d+) value=(-?\d+) text=(\S+)")


def summary(tags):
    for t in tags:
        rd = os.path.join(OUT, t)
        p = os.path.join(rd, "race.log")
        fins, stalls = [], {}
        extra = []
        if os.path.exists(p):
            with open(p, errors="replace") as fh:
                for line in fh:
                    m = FIN.search(line)
                    if m:
                        fins.append(f"{m.group(1)}@{m.group(3)}")
                    m = STALL.search(line)
                    if m:
                        stalls[m.group(2)] = stalls.get(m.group(2), 0) + 1
                    for rx in (SUB, F1K):
                        m = rx.search(line)
                        if m:
                            extra.append(line.strip().split("] ", 1)[-1][:160])
        fp = os.path.join(rd, "frontend.log")
        if os.path.exists(fp):
            with open(fp, errors="replace") as fh:
                for line in fh:
                    if SHOW.search(line):
                        extra.append(line.strip().split("] ", 1)[-1][:160])
        v = yk.verdicts(rd)
        print(f"{t}: verdicts={ {k: s for k, (s, _) in v.items()} } finish_order={' '.join(fins)} "
              f"stalls={stalls or 0}")
        for e in extra:
            print("    " + e)


def check(tags):
    """item 2: recompute the exe's drag value and its mm:ss.mmm text from the logged ticks + sub-tick
    (0x0040A13B: ticks*1000 - (int)(sub*1000)/256, truncation toward zero; 0x00422248 divisors)."""
    bad = 0
    for t in tags:
        rd = os.path.join(OUT, t)
        vals, shown = {}, {}
        for fn, rx, dst in (("race.log", F1K, vals), ("frontend.log", SHOW, shown)):
            p = os.path.join(rd, fn)
            if os.path.exists(p):
                with open(p, errors="replace") as fh:
                    for line in fh:
                        m = rx.search(line)
                        if m:
                            dst[int(m.group(1))] = m.groups()[1:]
        if not vals:
            print(f"{t}: no finish_time_1000 lines")
            bad += 1
            continue
        for slot, (ticks, sub, value) in sorted(vals.items()):
            ticks, sub, value = int(ticks), int(sub), int(value)
            x = sub * 1000
            exp = ticks * 1000 - int(x / 256)          # C truncation toward zero
            v = exp & 0xFFFFFFFF
            mn, r = divmod(v, 1800000)
            sc, r2 = divmod(r, 30000)
            text = f"{mn:02d}:{sc:02d}.{r2 // 30:03d}"
            got = shown.get(slot)
            ok = (value == exp) and got is not None and got[1] == text and int(got[0]) == exp
            bad += not ok
            print(f"{t}: slot {slot} ticks={ticks} sub={sub} value={value} expected={exp} "
                  f"text_expected={text} shown={got[1] if got else None} -> {'OK' if ok else 'MISMATCH'}")
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("run", "table", "summary", "check"))
    ap.add_argument("--tag")
    ap.add_argument("--tags")
    ap.add_argument("--rows", default="")
    ap.add_argument("--n", type=int, default=1)
    ap.add_argument("--hash", type=int, default=1)
    ap.add_argument("--extra", action="append", default=[])
    ap.add_argument("--arg", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--exe", default="td5re.exe")
    a = ap.parse_args()
    if a.mode == "table":
        yk.OUT = OUT
        yk.table(a.tags.split(","))
        return 0
    if a.mode == "summary":
        summary(a.tags.split(","))
        return 0
    if a.mode == "check":
        return 1 if check(a.tags.split(",")) else 0
    tags = []
    for i in range(a.n):
        t = f"{a.tag}_{i}" if a.n > 1 else a.tag
        one_run(t, a.rows, a.hash, a.extra, a.arg, a.timeout, a.exe)
        tags.append(t)
    if len(tags) > 1:
        yk.OUT = OUT
        yk.table(tags)
    summary(tags)
    return 0


if __name__ == "__main__":
    sys.exit(main())
