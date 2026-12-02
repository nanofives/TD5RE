#!/usr/bin/env python3
"""[round Y YF item 2] Census of MODELS.DAT meshes by their page signature.

Format (tg_emit_models, same as verify/r12geom_dumpmodels.py):
  file:  u32 nentries, nentries x (u32 offset, u32 size), blocks.
  block: u32 nmesh, nmesh x u32 mesh-offset (relative to the block), meshes.
  mesh:  0x38 header (u32 ncmd @0x04, u32 nvtx @0x08, cmdoff @0x2C, vtxoff @0x30)
         cmds ncmd x 16 bytes: u16 dispatch, u16 page, u32, u16 tri, u16 quad, u32

A mesh's SIGNATURE is its tuple of (page, quads) per command. Prints the count
of every signature whose pages fall in --pages (default: the R9 street-furniture
block 497..510), plus MESHTAG.BIN kind per signature when the sidecar is given.

    py -3.12 verify/yf_models_census.py <MODELS.DAT> [--meshtag MESHTAG.BIN]
"""
from __future__ import annotations

import argparse
import collections
import struct


def meshes(b):
    (nent,) = struct.unpack_from('<I', b, 0)
    for e in range(nent):
        eoff, esize = struct.unpack_from('<II', b, 4 + e * 8)
        if esize < 4:
            continue
        (nmesh,) = struct.unpack_from('<I', b, eoff)
        for i in range(nmesh):
            (mo,) = struct.unpack_from('<I', b, eoff + 4 + i * 4)
            m = eoff + mo
            ncmd, nvtx = struct.unpack_from('<II', b, m + 4)
            cmdoff, vtxoff = struct.unpack_from('<II', b, m + 0x2C)
            sig = []
            for c in range(ncmd):
                co = m + cmdoff + c * 16
                _d, page, _z, tri, quad, _z2 = struct.unpack_from('<HHIHHI', b, co)
                sig.append((page, quad, tri))
            yield e, i, tuple(sig), nvtx


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('models')
    ap.add_argument('--meshtag')
    ap.add_argument('--pages', default='497-510')
    a = ap.parse_args()
    lo, hi = (int(x) for x in a.pages.split('-'))
    b = open(a.models, 'rb').read()
    tags = None
    if a.meshtag:
        t = open(a.meshtag, 'rb').read()
        magic, ver, seed, nent, stride = struct.unpack_from('<5I', t, 0)
        tags = (t[20:], stride)
    cnt = collections.Counter()
    kinds = collections.defaultdict(collections.Counter)
    total = 0
    for e, i, sig, nv in meshes(b):
        total += 1
        if not sig or not any(lo <= p <= hi for p, _q, _t in sig):
            continue
        key = ' '.join('p%d:q%d%s' % (p, q, ('t%d' % t) if t else '') for p, q, t in sig)
        cnt[key] += 1
        if tags:
            raw, stride = tags
            idx = e * stride + i
            kinds[key][raw[idx] if idx < len(raw) else -1] += 1
    print('meshes total %d' % total)
    for k, v in sorted(cnt.items(), key=lambda kv: -kv[1]):
        extra = ''
        if tags:
            extra = '  kinds ' + ','.join('%s:%d' % kv for kv in sorted(kinds[k].items()))
        print('%6d  %s%s' % (v, k, extra))


if __name__ == '__main__':
    main()
