"""tick_hash_diff.py -- round Y YK: compare per-sim-tick state hashes of two (or more) td5re runs.

The dev exe writes them with TD5RE_TICK_HASH=1 (one line per sim tick: the hash of every actor's
sim bytes + race metrics + RNG state) or =2 (also one hash per actor slot), to
TD5RE_TICK_HASH_FILE (default log/tickhash.csv). Format (td5_game.c, "TICK HASH"):

    # race <n> row=<selftest row or -> track=<t> roam=<r> actors=<k>
    <seq>,<sim_tick>,<C|R>,<countdown timer hex>,<rand state hex>,<hash hex>[,<slot hash hex>...]
    # end race <n> row=<row> ticks=<seq count> final=<hash hex>

    py -3.12 -I verify/tick_hash_diff.py summary a.csv [b.csv ...]   # per race: row, ticks, final hash
    py -3.12 -I verify/tick_hash_diff.py diff a.csv b.csv           # per race: first tick that differs
    py -3.12 -I verify/tick_hash_diff.py dumpdiff a.bin b.bin       # actor bytes dumped at one tick
                                                                    # (TD5RE_TICK_HASH_DUMP=<race>:<seq>):
                                                                    # first differing offsets per slot, named
                                                                    # from re/include/td5_actor_struct.h
"""
import os
import re
import sys

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load(path):
    races = []          # list of dict(row, hdr, ticks=[...], end)
    cur = None
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("# race "):
                m = re.match(r"# race (\d+) row=(\S*)(.*)", line)
                cur = {"n": int(m.group(1)), "row": m.group(2), "hdr": m.group(3).strip(), "ticks": [], "end": None}
                races.append(cur)
            elif line.startswith("# end race "):
                if cur is not None:
                    cur["end"] = line
            elif line and not line.startswith("#") and cur is not None:
                cur["ticks"].append(line.split(","))
    return races


def final_of(r):
    if r["end"]:
        m = re.search(r"final=(\S+)", r["end"])
        if m:
            return m.group(1)
    return r["ticks"][-1][5] if r["ticks"] else "-"


def summary(paths):
    runs = [load(p) for p in paths]
    n = max(len(r) for r in runs)
    print("race | row | " + " | ".join(f"run{i} ticks/final" for i in range(len(runs))) + " | same")
    for k in range(n):
        cells = []
        finals = []
        row = "-"
        for rr in runs:
            if k < len(rr):
                r = rr[k]
                row = r["row"]
                cells.append(f"{len(r['ticks'])}/{final_of(r)}")
                finals.append((len(r["ticks"]), final_of(r)))
            else:
                cells.append("missing")
                finals.append(None)
        same = "yes" if all(x == finals[0] for x in finals) and finals[0] is not None else "NO"
        print(f"{k} | {row} | " + " | ".join(cells) + f" | {same}")


def diff(pa, pb):
    ra, rb = load(pa), load(pb)
    for k in range(min(len(ra), len(rb))):
        a, b = ra[k], rb[k]
        n = min(len(a["ticks"]), len(b["ticks"]))
        first = None
        key = lambda t: (t[1], t[2], t[3], t[5])      # rand state (col 4) is logged, not part of the state
        rand_first = next((i for i in range(n) if a["ticks"][i][4] != b["ticks"][i][4]), None)
        for i in range(n):
            if key(a["ticks"][i]) != key(b["ticks"][i]):
                first = i
                break
        tag = (f"race {k} row={a['row']}/{b['row']} ticks {len(a['ticks'])}/{len(b['ticks'])}"
               f" (rand state first differs at seq {rand_first})")
        if first is None:
            print(f"{tag}: identical over {n} ticks" + ("" if len(a["ticks"]) == len(b["ticks"]) else " (lengths differ)"))
            continue
        ta, tb = a["ticks"][first], b["ticks"][first]
        print(f"{tag}: FIRST DIFFERENCE at seq {first} (sim_tick {ta[1]}/{tb[1]} phase {ta[2]}/{tb[2]} "
              f"cd {ta[3]}/{tb[3]} rand {ta[4]}/{tb[4]})")
        if len(ta) > 6 and len(tb) > 6:
            slots = [s for s in range(min(len(ta), len(tb)) - 6) if ta[6 + s] != tb[6 + s]]
            print(f"    slots that differ at that tick: {slots}")
        if first > 0:
            pa_, pb_ = a["ticks"][first - 1], b["ticks"][first - 1]
            print(f"    previous tick equal: rand {pa_[4]} hash {pa_[5]}")


def actor_fields():
    p = os.path.join(WT, "re", "include", "td5_actor_struct.h")
    out = []
    in_actor = False
    with open(p, "r", errors="replace") as f:
        for line in f:
            if re.match(r"\s*(typedef\s+)?struct\s+TD5_Actor\b", line):
                in_actor = True
            if in_actor:
                m = re.match(r"\s*([A-Za-z_][\w ]*?)\s+\**([a-z_][\w]*)\s*(\[[^\]]*\])?\s*;\s*/\*\s*\+0x([0-9A-Fa-f]+)", line)
                if m:
                    out.append((int(m.group(4), 16), m.group(2)))
                if re.match(r"\s*}\s*TD5_Actor\s*;", line):
                    break
    out.sort()
    return out


def name_of(fields, off):
    # the dump is the x86_64 layout: the four void* at +0x1B0 are 8 bytes each there, so every
    # field after them sits 16 bytes later than the +0x.. (x86) offset the header comments give
    if off >= 0x1D0:
        off -= 16
    elif off >= 0x1B0:
        return "ptr block"
    best = "?"
    for o, n in fields:
        if o <= off:
            best = f"{n}+{off - o}" if off != o else n
        else:
            break
    return best


def dumpdiff(pa, pb):
    da, db = open(pa, "rb").read(), open(pb, "rb").read()
    # header: 'TD5HASHDUMP' stride(4) count(4)
    def parse(d):
        assert d[:11] == b"TD5HASHDUMP", "not a tick-hash dump"
        stride = int.from_bytes(d[11:15], "little")
        count = int.from_bytes(d[15:19], "little")
        return stride, count, d[19:]
    sa, ca, ba = parse(da)
    sb, cb, bb = parse(db)
    fields = actor_fields()
    for slot in range(min(ca, cb)):
        x = ba[slot * sa:(slot + 1) * sa]
        y = bb[slot * sb:(slot + 1) * sb]
        offs = [i for i in range(min(len(x), len(y))) if x[i] != y[i]]
        if not offs:
            continue
        named = []
        seen = set()
        for o in offs:
            nm = name_of(fields, o).split("+")[0]
            if nm in seen:
                continue
            seen.add(nm)
            named.append(f"0x{o:03X} {nm}")
        print(f"slot {slot}: {len(offs)} bytes differ; fields: " + ", ".join(named[:24]))


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    mode = sys.argv[1]
    if mode == "summary":
        summary(sys.argv[2:])
    elif mode == "diff":
        diff(sys.argv[2], sys.argv[3])
    elif mode == "dumpdiff":
        dumpdiff(sys.argv[2], sys.argv[3])
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
