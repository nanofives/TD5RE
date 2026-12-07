"""hc_awning_tiers.py -- round H HC item 2: one frame of the same free-roam pose per lighting tier, and the pixel read.

    py -3.12 -I verify/hc_awning_tiers.py --tag base --exe verify/out/hc/base_td5re.exe [--tiers off,low,med,high]

Pose: the kiosk awning at -34.922529,-57.953433 (La Holanda, Calle 54 x Avenida 13, colour E5BF6A), 15 m out along its
wall normal, 4 m up (found with TD5RE_ROAM_SHOP_LOG=1, ROAM_SHOP_AWNING lines). Each tier is one launch through
verify/roam/hc_awning_tour.py (windowed, sent to the back, audio muted, own PID only). Every launch goes through the
machine test slot, kept local. Frames land in verify/out/hc/aw_<tag>_<tier>.png; prints the mean RGB + hue of each probe
rectangle (awning, road, textured wall) per tier, "[N/M] tier STATUS" as each finishes.
"""
import argparse
import colorsys
import os
import shutil
import subprocess
import sys

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "hc")
SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"
POSE = "p15:-34.922429,-57.953541,4,138.3,0"
SPAWN = ("-34.9225", "-57.9534")
REST = ("--SunShadows=0 --Reflections=0 --WetRoads=0 --StreetLights=0 --CarLights=0 --VFX=0 --WorldBillboards=0 "
        "--FoliageAA=0 --LegacyShadows=0 --CarShadows=0")
TIERS = {
    "off":  "--Lighting=0 --Quality=0 --GIQuality=0 " + REST,
    "low":  "--Lighting=1 --Quality=0 --GIQuality=0 " + REST,
    "med":  "--Lighting=1 --Quality=1 --GIQuality=0 " + REST,
    "high": "--Lighting=1 --Quality=1 --GIQuality=1 " + REST,
    "highfull": "--Lighting=1 --Quality=1 --GIQuality=1 --SunShadows=1 --Reflections=1 --ShadowRays=2 --ReflectionQuality=2",
}
# probe rectangles in the 1280x720 frame (x0, y0, x1, y1), set from the LOW frame of this pose
PROBES = {"fascia": (650, 393, 800, 405), "awning": (650, 416, 800, 434), "road": (620, 600, 1000, 640), "brick": (830, 240, 870, 300)}


def rgb_of(png, box):
    from PIL import Image
    im = Image.open(png).convert("RGB").crop(box)
    px = list(im.getdata())
    n = len(px)
    r = sum(p[0] for p in px) / n
    g = sum(p[1] for p in px) / n
    b = sum(p[2] for p in px) / n
    h, s, v = colorsys.rgb_to_hsv(r / 255, g / 255, b / 255)
    return r, g, b, h * 360.0, s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--tiers", default="off,low,med,high")
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    tiers = a.tiers.split(",")
    env = dict(os.environ, PROYECTOS_TEST_HUB="off")
    for i, t in enumerate(tiers, 1):
        tag = f"hcaw_{a.tag}_{t}"
        args = ["py", "-3.12", SLOT, sys.executable, "-u", os.path.join(WT, "verify", "roam", "hc_awning_tour.py"), "--tag", tag,
                "--lat", SPAWN[0], "--lon", SPAWN[1], "--poses", POSE, "--exe", a.exe, "--rt", "", "--gfx", TIERS[t]]
        if a.extra:
            args += ["--extra", a.extra]
        subprocess.run(args, cwd=WT, env=env, capture_output=True, text=True, errors="replace")
        src = os.path.join(WT, "log", f"f4a_{tag}_p15.png")
        dst = os.path.join(OUT, f"aw_{a.tag}_{t}.png")
        ok = os.path.exists(src)
        if ok:
            shutil.copyfile(src, dst)
            for f in ("engine.log", "race.log"):
                s2 = os.path.join(WT, "log", f"f4a_{tag}_{f}")
                if os.path.exists(s2):
                    shutil.copyfile(s2, os.path.join(OUT, f"aw_{a.tag}_{t}_{f}"))
        print(f"[{i}/{len(tiers)}] {t} {'PASS' if ok else 'FAIL'}", flush=True)
    print(f"\n{a.tag}: probe mean RGB (hue deg, sat)")
    for t in tiers:
        p = os.path.join(OUT, f"aw_{a.tag}_{t}.png")
        if not os.path.exists(p):
            print(t, "no frame")
            continue
        parts = []
        for k, box in PROBES.items():
            r, g, b, h, s = rgb_of(p, box)
            parts.append(f"{k} ({r:.0f},{g:.0f},{b:.0f}) h{h:.0f} s{s:.2f}")
        print(f"{t:8s} " + " | ".join(parts))
    return 0


if __name__ == "__main__":
    sys.exit(main())
