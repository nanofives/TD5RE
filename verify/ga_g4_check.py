"""ga_g4_check.py -- round G GA item 4: car body brightness at LIGHTING HIGH vs MEDIUM, same grid pose.

    py -3.12 -I verify/ga_g4_check.py [--track 0] [--env TD5RE_RT_GI_FACE=0]

Runs verify/ga_frames.py at HIGH (with the given env) and at MEDIUM on the same track and sim tick, then compares the
mean roof brightness of slot 0's car (chase camera, 1280x720, roof box x 600..690, y 440..470). PASS = HIGH roof >= 0.9 x
MEDIUM roof. With TD5RE_RT_GI_FACE=0 (the old GI hemisphere) it FAILS (Moscow 0.55, Sydney 0.58). Exit code 0 / 1.
Launch through the machine test slot."""
import argparse, os, subprocess, sys
from PIL import Image
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FR = os.path.join(WT, "verify", "out", "ga", "frames")

def roof(path):
    im = Image.open(path).convert("RGB"); px = im.load(); s = n = 0
    for y in range(440, 470):
        for x in range(600, 690):
            r, g, b = px[x, y]; s += r + g + b; n += 3
    return s / n

def run(tag, tier, track, envs):
    cmd = [sys.executable, "-u", "-I", os.path.join(WT, "verify", "ga_frames.py"), "--tag", tag, "--tier", tier,
           "--track", str(track), "--ticks", "320"]
    for e in envs: cmd += ["--env", e]
    p = os.path.join(FR, f"{tag}_320.png")
    if os.path.exists(p): os.remove(p)
    subprocess.run(cmd, cwd=WT, stdout=subprocess.DEVNULL)
    return p

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--track", type=int, default=0)
    ap.add_argument("--env", action="append", default=[]); a = ap.parse_args()
    hi = run(f"g4c_t{a.track}_high", "high", a.track, a.env)
    md = run(f"g4c_t{a.track}_medium", "medium", a.track, [])
    if not (os.path.exists(hi) and os.path.exists(md)):
        print("g4 check: FAIL (no frame)"); return 1
    rh, rm = roof(hi), roof(md)
    ok = rh >= 0.9 * rm
    print(f"g4 check: {'PASS' if ok else 'FAIL'} track {a.track} roof HIGH {rh:.1f} MEDIUM {rm:.1f} ratio {rh / rm:.2f} "
          f"env {a.env} frames {hi} {md}", flush=True)
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
