#!/usr/bin/env python3
"""ib_fe_frames.py -- round I IB item 4: frontend frames at several RENDER SCALEs, one launch per (scale, screen).

    py -3.12 -u -I verify/ib_fe_frames.py --tag after [--exe td5re.exe] [--scales 100,50] [--screens 5,12,20]

Each launch: windowed 1280x720 (--size), intro skipped, --StartScreen=<screen>, --RenderScale=<scale>, RT off, audio muted,
TD5RE_FRAMEDUMP=verify/out/ib/<tag>_s<scale>_scr<screen>.png (rewritten every 30 presents). Once the dump has been
rewritten twice the window gets WM_CLOSE (clean exit, logs flush); only our own PID is killed, and only on timeout.
Prints each PNG's size and the bounding box of its non-black pixels (the menu's footprint inside the frame).
Run it through the machine test slot.
"""
import argparse, ctypes, os, struct, subprocess, sys, time, zlib
from ctypes import wintypes

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out", "ib")
WM_CLOSE = 0x0010


def find_window(title):
    u = ctypes.windll.user32
    found = []
    proc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(h, _):
        n = u.GetWindowTextLengthW(h)
        if n:
            b = ctypes.create_unicode_buffer(n + 1)
            u.GetWindowTextW(h, b, n + 1)
            if b.value == title:
                found.append(h)
        return True
    u.EnumWindows(proc(cb), 0)
    return found[0] if found else None


def png_rgb(path):
    """Minimal PNG reader (8-bit RGB/RGBA, non-interlaced) -> (w, h, rows of bytes, bpp)."""
    data = open(path, "rb").read()
    pos, w, h, ct, idat = 8, 0, 0, 0, b""
    while pos < len(data):
        ln, typ = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            w, h, bd, ct = struct.unpack(">IIBB", body[:10])
        elif typ == b"IDAT":
            idat += body
        pos += 12 + ln
    bpp = 4 if ct == 6 else 3
    raw = zlib.decompress(idat)
    rows, prev, stride, i = [], bytearray(w * bpp), w * bpp, 0
    for _ in range(h):
        f = raw[i]; line = bytearray(raw[i + 1:i + 1 + stride]); i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line); prev = line
    return w, h, rows, bpp


def footprint(path):
    w, h, rows, bpp = png_rgb(path)
    x0, y0, x1, y1 = w, h, -1, -1
    for y in range(0, h, 2):
        r = rows[y]
        for x in range(0, w, 2):
            o = x * bpp
            if r[o] + r[o + 1] + r[o + 2] > 48:
                if x < x0: x0 = x
                if x > x1: x1 = x
                if y < y0: y0 = y
                if y > y1: y1 = y
    return w, h, (x0, y0, x1, y1)


def one(tag, exe, scale, screen, timeout, size="1280x720"):
    os.makedirs(OUT, exist_ok=True)
    png = os.path.join(OUT, f"{tag}_s{scale}_scr{screen}.png")
    if os.path.exists(png):
        os.remove(png)
    title = f"td5re-ibfe-{os.getpid()}-{scale}-{screen}"
    env = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    env.update(TD5RE_WINDOW_TITLE=title, TD5RE_FRAMEDUMP=png, TD5RE_RT="0")
    sw, sh = size.split("x")
    args = [os.path.join(WT, exe), "--Windowed=1", f"--Width={sw}", f"--Height={sh}", "--SkipIntro=1",
            f"--StartScreen={screen}", f"--RenderScale={scale}", "--SFXVolume=0", "--MusicVolume=0",
            "--RadioVolume=0", "--Lighting=0", "--Quality=0"]
    p = subprocess.Popen(args, cwd=WT, env=env)
    t0, sent_back, writes, last_m = time.time(), False, 0, 0.0
    hwnd = None
    while time.time() - t0 < timeout and p.poll() is None:
        if not sent_back:
            hwnd = find_window(title)
            if hwnd:
                ctypes.windll.user32.SetWindowPos(hwnd, 1, 0, 0, 0, 0, 0x13)
                sent_back = True
        if os.path.exists(png):
            m = os.path.getmtime(png)
            if m != last_m:
                last_m, writes = m, writes + 1
        if writes >= 3:
            break
        time.sleep(0.25)
    if p.poll() is None and hwnd:
        ctypes.windll.user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
        try:
            p.wait(20)
        except subprocess.TimeoutExpired:
            pass
    if p.poll() is None:
        p.kill()
        p.wait()
    if not os.path.exists(png):
        print(f"  s{scale} scr{screen}: NO FRAME", flush=True)
        return
    w, h, bb = footprint(png)
    print(f"  s{scale} scr{screen}: {w}x{h} non-black box x{bb[0]}..{bb[2]} y{bb[1]}..{bb[3]} "
          f"({100.0 * (bb[2] - bb[0] + 1) / w:.0f}% x {100.0 * (bb[3] - bb[1] + 1) / h:.0f}%) {png}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--scales", default="100,50")
    ap.add_argument("--screens", default="5,12,20")
    ap.add_argument("--timeout", type=int, default=90)
    ap.add_argument("--size", default="1280x720", help="window client WxH")
    a = ap.parse_args()
    for sc in [int(x) for x in a.scales.split(",")]:
        for scr in [int(x) for x in a.screens.split(",")]:
            one(a.tag, a.exe, sc, scr, a.timeout, a.size)
    return 0


if __name__ == "__main__":
    sys.exit(main())
