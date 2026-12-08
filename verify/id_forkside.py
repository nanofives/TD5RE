"""id_forkside.py -- round I ID item 4: on which lanes of a type-8 fork span does each road continue?

    py -3.12 -I verify/id_forkside.py <strip.json> [span ...]     (no span = every type 8 / 11 of the file)

For a type-8 span S: the far row of S, the near row of S+1 (the walker's "main") and of the forward link (the
corridor): prints which far-row vertex of S each road's left vertex sits on. For a type-11 span S: its near row
against the far rows of S-1 and of the backward link. Offline, from the editable strip json (all vertices are in
the span's own origin frame: world = origin + vertex)."""
import json, math, sys


def main():
    obj = json.load(open(sys.argv[1], encoding="utf-8"))
    spans, vt = obj["spans"], obj["vertices"]
    want = [int(x) for x in sys.argv[2:]]

    def row(s, far):
        ty, surf, _r, packed, lvi, rvi, fwd, bwd, ox, oy, oz = spans[s][:11]
        n = packed & 15
        b = rvi if far else lvi
        return [(vt[b + i][0] + ox, vt[b + i][2] + oz) for i in range(n + 1)]

    def nearest(p, r):
        d = [math.hypot(p[0] - q[0], p[1] - q[1]) for q in r]
        i = min(range(len(r)), key=lambda k: d[k])
        return i, round(d[i])

    tot = {}
    for s, sp in enumerate(spans):
        ty = sp[0]
        if ty not in (8, 11) or (want and s not in want):
            continue
        n = sp[3] & 15
        if ty == 8:
            mine = row(s, True); a = row(s + 1, False); link = sp[6]
            b = row(link, False) if link < len(spans) else None
            tag = "fork"
        else:
            mine = row(s, False); a = row(s - 1, True); link = sp[7]
            b = row(link, True) if link < len(spans) else None
            tag = "rejoin"
        ia, da = nearest(a[0], mine)
        ib, db = nearest(b[0], mine) if b else (-1, -1)
        side = "corridor on HIGH lanes" if ib > ia else ("corridor on LOW lanes" if ib < ia else "same")
        tot[(tag, side)] = tot.get((tag, side), 0) + 1
        if want or len(sys.argv) > 2:
            print(f"{tag} {s}: lanes {n}; main span {s + 1 if ty == 8 else s - 1} ({len(a) - 1} lanes) left vertex on my vertex {ia} "
                  f"(d {da}); link {link} ({len(b) - 1 if b else 0} lanes) left vertex on my vertex {ib} (d {db}) -> {side}")
    for k, v in sorted(tot.items()):
        print(f"{k[0]:7s} {k[1]}: {v}")


if __name__ == "__main__":
    main()
