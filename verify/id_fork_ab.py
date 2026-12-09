"""id_fork_ab.py -- round I ID item 4: the fork-side A/B on every reverse track that has a fork.

    py -3.12 -u -I verify/id_fork_ab.py run [--tracks 0r,1r,...] [--jobs 6]
    py -3.12 -u -I verify/id_fork_ab.py verdict

Arm K0 = TD5RE_TRACK_FORK_SIDE_DATA=0 (the side by race direction, as before), arm K3 = 3 (the side from the strip).
Per configuration verify/zc_smart_line.py: 3 race seeds (default, 11, 22) x traffic 0 and 3, the shipped AI defaults.
The verdict table is hb_line.py's (time to the common timing point, stall and spin episodes summed over the seeds)."""
import os, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hb_line  # noqa: E402

H = "0r,1r,2r,3r,8r,9r"        # reverse strips the game shipped (corridor on the high lanes)
L = "5r,6r,7r,17r,18r"         # reverse strips the port generated (corridor on the low lanes)


def main():
    a = sys.argv[1:]
    tracks = H + "," + L
    jobs = "6"
    if "--tracks" in a: tracks = a[a.index("--tracks") + 1]
    if "--jobs" in a: jobs = a[a.index("--jobs") + 1]
    if a and a[0] == "run":
        for arm, k in (("K0", "0"), ("K3", "3")):
            for sd, seed in hb_line.SEEDS:
                cmd = [sys.executable, "-u", "-I", os.path.join(HERE, "zc_smart_line.py"), "run", "--tag", f"i4{arm}_{sd}",
                       "--tracks", tracks, "--traffic", "0,3", "--env", f"AI_MODEL=1,TRACK_FORK_SIDE_DATA={k}", "--jobs", jobs]
                if seed is not None: cmd += ["--seed", str(seed)]
                print(f"[i4] arm {arm} seed {sd}", flush=True)
                subprocess.call(cmd)
    hb_line.verdict(None, None, tracks.split(","), apre="i4K0", bpre="i4K3")


if __name__ == "__main__":
    sys.exit(main())
