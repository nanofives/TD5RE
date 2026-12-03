"""zi_alone.py -- run each selftest row ALONE (one launch per row), spread over lanes, through zi_run.py.
    py -3.12 -I verify/zi_alone.py --prefix TAG --rows a,b,c --lanes 2,3 [--extra K=V ...]
Each row lands in verify/out/zi/<TAG>_<row>/. Compare with `zi_run.py table` or zi_rowdiff.py."""
import argparse, os, subprocess, sys, threading, queue
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ap = argparse.ArgumentParser()
ap.add_argument("--prefix", required=True); ap.add_argument("--rows", required=True)
ap.add_argument("--lanes", default="2,3"); ap.add_argument("--extra", nargs="*", default=[])
ap.add_argument("--hash", default="1"); ap.add_argument("--exe", default="td5re.exe")
a = ap.parse_args()
q = queue.Queue()
for r in a.rows.split(","):
    if r: q.put(r)
def work(lane):
    while True:
        try: r = q.get_nowait()
        except queue.Empty: return
        cmd = [sys.executable, "-I", os.path.join(WT, "verify", "zi_run.py"), "run", "--tag", f"{a.prefix}_{r}",
               "--rows", r, "--lane", lane, "--hash", a.hash, "--exe", a.exe] + (["--extra"] + a.extra if a.extra else [])
        out = subprocess.run(cmd, capture_output=True, text=True).stdout
        print([l for l in out.splitlines() if l.startswith("[run]")] or out[-300:], flush=True)
ts = [threading.Thread(target=work, args=(l,)) for l in a.lanes.split(",")]
[t.start() for t in ts]; [t.join() for t in ts]
