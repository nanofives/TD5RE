"""ha_dos.py -- round H HA: read the stall dossiers (TD5RE_HA_DOSSIER=1) of one run folder.

    py -3.12 -I verify/ha_dos.py verify/out/ga/dos_s11 [--row g1-branch-cape-rev] [--slot 2] [--list]

Splits race.log by race (the selftest's step order from engine.log names each race), then prints every STALL of the
row with its dossier as a table. --list prints one line per stall only."""
import argparse, os, re, sys


def races(rd):
    names = []
    for ln in open(os.path.join(rd, "engine.log"), errors="replace"):
        m = re.search(r"=== step \d+/\d+: ([\w-]+) ===", ln)
        if m:
            names.append(m.group(1))
    out = []; cur = None
    for ln in open(os.path.join(rd, "race.log"), errors="replace"):
        if "InitRace step 1/19" in ln:
            cur = []; out.append(cur)
        if cur is not None:
            cur.append(ln)
    return list(zip(names, out))


KEYS = ("tick raw norm ty sub dl dr v lat herr steer thr brk wall peer unstick script mode self tgt cu base pull avoid "
        "front x z yaw walla tang tspan wcb").split()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("rd"); ap.add_argument("--row"); ap.add_argument("--slot", type=int, default=-1)
    ap.add_argument("--list", action="store_true"); ap.add_argument("--max", type=int, default=99)
    ap.add_argument("--sum", action="store_true", help="one line per stall: the window summary + the last tick")
    a = ap.parse_args()
    for name, lines in races(a.rd):
        if a.row and name != a.row:
            continue
        shown = 0
        buf = []
        for ln in lines:
            if "ha_dos_sum: " in ln:
                summ = ln.split("ha_dos_sum: ")[1].strip()
                continue
            if "ha_dos: " in ln:
                buf.append(ln)
                continue
            m = re.search(r"progress_watch: STALL tick=(\d+) slot=(\d+) kind=racer span_raw=(\d+) span_norm=(\d+)", ln)
            if m:
                buf = []
                tick, slot, raw, norm = (int(x) for x in m.groups())
                cur = (tick, slot, raw, norm)
                continue
            if buf and "ha_dos: " not in ln:
                tick, slot, raw, norm = cur
                if (a.slot < 0 or a.slot == slot) and shown < a.max:
                    shown += 1
                    if a.sum:
                        kv = dict(re.findall(r"(\w+)=(-?[\d/]+)", buf[-1].split("ha_dos:")[1]))
                        d = (int(kv["tang"]) - int(kv["yaw"])) & 0xFFF
                        d = d - 4096 if d > 2048 else d
                        print(f"{name:26s} t{tick:5d} s{slot} raw {raw:4d} ty{kv['ty']:>2s} sub {kv['sub']:>4s} | {summ.split(' ', 2)[2]} | "
                              f"v={kv['v']} steer={kv['steer']} thr={kv['thr']} wall={kv['wall']} peer={kv['peer']} unstick={kv['unstick']} "
                              f"script={kv['script']} mode={kv['mode']} self={kv['self']} tgt={kv['tgt']} aim-yaw={d}")
                        buf = []
                        continue
                    print(f"## {name} STALL tick {tick} slot {slot} raw {raw} norm {norm}")
                    if not a.list:
                        print("   " + " ".join(f"{k:>6s}" for k in KEYS))
                        for b in buf:
                            kv = dict(re.findall(r"(\w+)=(-?[\d/]+)", b.split("ha_dos:")[1]))
                            print("   " + " ".join(f"{kv.get(k, '?'):>6s}" for k in KEYS))
                buf = []


if __name__ == "__main__":
    sys.exit(main())
