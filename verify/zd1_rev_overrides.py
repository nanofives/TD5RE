#!/usr/bin/env python3
"""zd1_rev_overrides.py -- offline proof for round Z ZD item 1 (reverse surface lists on the
port-only reverse circuits).

    py -3.12 -I verify/zd1_rev_overrides.py [path/to/TD5_d3d.exe]

PORT decision layered on original data: the original never runs Cheddar, Jarash, Courmayeur,
Maui, Newcastle, Bez or Montego in reverse (gTrackPoolReverseSpanCountTable 0x00466E3C rows 12..18
are -1), so it has no reverse override list for them. The port's STRIPB for these seven comes from
re/tools/gen_reverse_track.py; this script maps every STRIPB span to the STRIP span it was mirrored
from, checks the mapping against the data, and computes what td5_track.c must write:

  byte +0x01 of reverse span k = the forward list's value at forward span map[k]
                                 (ApplyTrackStripAttributeOverrides 0x0042FB40 run on STRIP)
  byte +0x02 of reverse span k = forward byte +0x02 at map[k], bit-mirrored within the lane
                                 count (STRIPB rows are laterally flipped, so reverse lane L lies
                                 on forward lane lc-1-L; the generator copied the mask unflipped)

Mapping (gen_reverse_track.py reverse_ring / reverse_track):
  ring   k in [0, R]    -> (R - k) mod R            (R = header[1]; span R is the closing span)
  branch corridors, in forward ring order of their departure span D (type 8 with a link), are
  appended from R+1: corridor [E..X] reversed, reverse span base+p -> forward X-p.
Checks per mapped span: same origin (x,y,z) and same RAW byte +0x01 (the generator copies both).

Prints per track: spans, forward-list changes on STRIP, reverse changes on STRIPB, lane-mask
changes, the FNV-1a of byte +0x01 (and +0x02) over STRIPB header +0x10 spans before/after, and the
number of reverse spans whose written byte differs from the forward value at the mapped span (0).
"""
import json, os, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
import gen_strip_overrides as gso  # noqa: E402

T, SURF, RS, PK, LVI, RVI, FWD, BWD, OX, OY, OZ = range(11)
FF = 0xFFFF
TRACKS = [(25, 'Cheddar'), (26, 'Jarash'), (27, 'Courmayeur'), (28, 'Maui'),
          (29, 'Newcastle'), (37, 'Bez'), (39, 'Montego')]
LEVELS = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 're', 'assets', 'levels')


def fnv(vals):
    h = 0x811C9DC5
    for v in vals:
        h = ((h ^ (v & 0xFF)) * 16777619) & 0xFFFFFFFF
    return h


def read_lists(exe):
    pe = gso.PE(exe)
    ptrs = [pe.u32(gso.TABLE_VA + 4 * i) for i in range(gso.N_LISTS)]
    ends = ptrs[1:] + [gso.TABLE_VA]
    out = []
    for a, b in zip(ptrs, ends):
        o = pe.off(a)
        out.append([tuple(int(x) for x in __import__('struct').unpack_from('<ii', pe.d, o + 8 * k))
                    for k in range((b - a) // 8)])
    return out


def apply_list(raw, count, lst):
    """0x0042FB40 on a list of raw bytes: returns the bytes after (spans >= count keep raw)."""
    out = list(raw)
    cur, k = count & 0xFF, 0
    for i in range(count):
        if k < len(lst) and i == lst[k][0]:
            cur = lst[k][1] & 0xFF
            k += 1
        out[i] = cur
    return out


def branches(sp, R):
    out = []
    for i in range(R):
        if sp[i][T] == 8 and sp[i][FWD] != FF:
            E = sp[i][FWD]
            x = E
            while x < len(sp) and sp[x][T] != 10:
                x += 1
            if x < len(sp):
                out.append((i, E, x))
    return out


def mirror_mask(m, lc):
    return sum(1 << (lc - 1 - b) for b in range(lc) if (m >> b) & 1) & 0xFF


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else os.path.join(gso.main_tree(), 'original', 'TD5_d3d.exe')
    lists = read_lists(exe)
    bad_total = 0
    for lv, nm in TRACKS:
        d = os.path.join(LEVELS, 'level%03d' % lv)
        f = json.load(open(os.path.join(d, 'strip.json'), encoding='utf-8'))
        b = json.load(open(os.path.join(d, 'stripb.json'), encoding='utf-8'))
        fs, bs = f['spans'], b['spans']
        R = f['header'][1]
        if b['header'][1] != R:
            print('%s: ring differs fwd %d rev %d' % (nm, R, b['header'][1])); bad_total += 1; continue
        fcount = min(f['header'][4], len(fs))
        rcount = min(b['header'][4], len(bs))
        m = {k: (R - k) % R for k in range(R + 1)}
        base = R + 1
        for D, E, X in branches(fs, R):
            for p in range(X - E + 1):
                m[base + p] = X - p
            base += X - E + 1
        unmapped = [k for k in range(rcount) if k not in m]
        bad_o = [k for k in m if k < len(bs) and bs[k][OX:OZ + 1] != fs[m[k]][OX:OZ + 1]]
        bad_s = [k for k in m if k < len(bs) and bs[k][SURF] != fs[m[k]][SURF]]
        fwd_after = apply_list([s[SURF] for s in fs], fcount, lists[lv - 1])
        fwd_changed = sum(1 for i in range(fcount) if fwd_after[i] != fs[i][SURF])
        rev_raw = [s[SURF] for s in bs[:rcount]]
        rev_after = [fwd_after[m[k]] for k in range(rcount)]
        rev_changed = sum(1 for k in range(rcount) if rev_after[k] != rev_raw[k])
        lane_raw = [s[RS] for s in bs[:rcount]]
        lane_after = [mirror_mask(fs[m[k]][RS], fs[m[k]][PK] & 0x0F) for k in range(rcount)]
        lane_changed = sum(1 for k in range(rcount) if lane_after[k] != lane_raw[k])
        diff = sum(1 for k in range(rcount) if rev_after[k] != fwd_after[m[k]])
        ok = not unmapped and not bad_o and not bad_s and diff == 0
        bad_total += 0 if ok else 1
        print('%-10s level%03d list %2d  STRIP %d spans, %d changed | STRIPB %d spans (ring %d + %d branch), '
              '%d changed, lane masks %d changed | byte+1 fnv %08X -> %08X  byte+2 fnv %08X -> %08X | '
              'unmapped %d, origin mismatch %d, raw byte mismatch %d, written != forward %d  %s'
              % (nm, lv, lv, fcount, fwd_changed, rcount, R + 1, rcount - R - 1, rev_changed, lane_changed,
                 fnv(rev_raw), fnv(rev_after), fnv(lane_raw), fnv(lane_after),
                 len(unmapped), len(bad_o), len(bad_s), diff, 'OK' if ok else 'FAIL'))
    print('all seven OK' if bad_total == 0 else '%d track(s) FAILED' % bad_total)
    return 0 if bad_total == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
