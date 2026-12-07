"""hand_test_proof.py -- round H HD: run every hand-test launcher once, keep the frame at its Expect moment.

    py -3.12 -u verify/hand_test_proof.py [--only 1,3,7] [--out verify/out/hand_test_proof]

Each entry runs as `hand_test.py <n> --proof <out>/e<n>` (muted, windows sent to the back, a frame every
~60 presents), under the machine test slot. The frame kept for entry n is the last one written at or before
its proof time (the entry table's `proof`, seconds after launch); the contact sheet <out>/contact_sheet.png
labels every entry with its number, name and that time. Prints "[k/M] <n> <name> DONE t=<s> frames=<f>".
Read the sheet yourself: an entry whose frame does not show its Expect is not done.
"""
import argparse
import os
import subprocess
import sys

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, WT)
import hand_test  # noqa: E402

SLOT = r"C:\Users\maria\Desktop\Proyectos\.claude\scripts\testslot\proyectos_test_slot.py"


def pick(edir, secs, win="w0"):
    rows = []
    tp = os.path.join(edir, "times.txt")
    if not os.path.exists(tp):
        return None, []
    for ln in open(tp):
        f, t = ln.split()
        if f.startswith("w") and not f.startswith(win + "_"):
            continue   # netplay: the proof frame is the entry's proof_win window (default the host, w0)
        rows.append((float(t), f))
    rows.sort()
    best = None
    for t, f in rows:
        if t <= secs + 0.5:
            best = (t, f)
    return best, rows


def sheet(items, out):
    from PIL import Image, ImageDraw, ImageFont
    W, H, cols = 480, 270, 4
    rows = (len(items) + cols - 1) // cols
    c = Image.new("RGB", (W * cols, (H + 22) * rows), (20, 20, 20))
    d = ImageDraw.Draw(c)
    try:
        font = ImageFont.truetype("arial.ttf", 15)
    except OSError:
        font = ImageFont.load_default()
    for k, (label, path) in enumerate(items):
        x, y = (k % cols) * W, (k // cols) * (H + 22)
        if path and os.path.exists(path):
            im = Image.open(path).convert("RGB")
            c.paste(im.resize((W, H)), (x, y + 22))
        d.text((x + 4, y + 3), label, fill=(255, 230, 0), font=font)
    c.save(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    ap.add_argument("--out", default=os.path.join(WT, "verify", "out", "hand_test_proof"))
    ap.add_argument("--sheet-only", action="store_true", help="rebuild the contact sheet from the frames already there")
    a = ap.parse_args()
    doc = hand_test.parse_doc()
    specs = list(hand_test.ENTRIES.values())
    todo = [n for n, _, _ in doc if n <= len(specs)]
    if a.only:
        todo = [int(x) for x in a.only.split(",")]
    if a.sheet_only:
        todo = []
    os.makedirs(a.out, exist_ok=True)
    for k, n in enumerate(todo, 1):
        edir = os.path.join(a.out, "e%02d" % n)
        if os.path.isdir(edir):
            for f in os.listdir(edir):
                os.remove(os.path.join(edir, f))
        cmd = [sys.executable, SLOT, sys.executable, "-u", os.path.join(WT, "hand_test.py"), str(n), "--proof", edir]
        subprocess.run(cmd, cwd=WT)
        best, rows = pick(edir, specs[n - 1].get("proof", 20), specs[n - 1].get("proof_win", "w0"))
        print("[%d/%d] %d %s DONE t=%s frames=%d" % (k, len(todo), n, doc[n - 1][1].split("   (")[0],
                                                    "%.1f" % best[0] if best else "-", len(rows)), flush=True)
    items = []
    for n, head, _ in doc:
        if n > len(specs):
            continue
        edir = os.path.join(a.out, "e%02d" % n)
        best, _ = pick(edir, specs[n - 1].get("proof", 20), specs[n - 1].get("proof_win", "w0"))
        label = "%d. %s  @%ss" % (n, head.split("   (")[0], "%.0f" % best[0] if best else "?")
        items.append((label, os.path.join(edir, best[1]) if best else None))
    sheet(items, os.path.join(a.out, "contact_sheet.png"))
    print("contact sheet: %s" % os.path.join(a.out, "contact_sheet.png"), flush=True)


if __name__ == "__main__":
    main()
