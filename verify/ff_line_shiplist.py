"""ff_line_shiplist.py -- round F FF item 3: the racing line's ON list from a zc_smart_line agg json.

    py -3.12 -I verify/zc_smart_line.py agg --a A_d,A_11,A_22 --b B_d,B_11,B_22 --json agg.json
    py -3.12 -I verify/ff_line_shiplist.py agg.json [other.json ...]

Rule (round Z, unchanged): a configuration (track + direction) ships ON when, with traffic 0 AND
traffic 3, the line is not slower on average over the seeds (mean d% <= 0) AND adds no stall
episodes (summed B stalls <= summed A stalls). Prints one line per configuration and the list in
k_line_tracks_default form ("7,11r,14").
"""
import json
import re
import sys


def ship(path):
    rows = json.load(open(path))
    per = {}
    for r in rows:
        m = re.match(r"t(\d+r?)_tr(\d+)_d\d+", r["name"])
        if not m:
            continue
        per.setdefault(m.group(1), {})[int(m.group(2))] = r
    on = []
    for key in sorted(per, key=lambda k: (int(k.rstrip("r")), k.endswith("r"))):
        cells, ok = [], True
        for tr in (0, 3):
            r = per[key].get(tr)
            if r is None:
                ok = False
                cells.append(f"tr{tr} missing")
                continue
            good = r["dp"] <= 0.0 and r["sb"] <= r["sa"]
            ok &= good
            cells.append(f"tr{tr} {r['dp']:+5.1f}% st {r['sa']}>{r['sb']} sp {r['pa']}>{r['pb']}{'' if good else ' X'}")
        print(f"{key:>4}  {'ON ' if ok else 'off'}  " + " | ".join(cells))
        if ok:
            on.append(key)
    print(f"ON ({len(on)}): {','.join(on)}")
    return on


if __name__ == "__main__":
    for p in sys.argv[1:]:
        print(f"== {p}")
        ship(p)
