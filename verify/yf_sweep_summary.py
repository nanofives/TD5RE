#!/usr/bin/env python3
"""[round Y YF] One row per <tag>_<seed> directory of verify/yf_sweep.py output:
water-plane audit summary, strip-plane count, over-water audit totals, the
[YF FURN] lines, MODELS.DAT size and sha256/md5 prefixes.

    py -3.12 verify/yf_sweep_summary.py <sweep dir> [--furn]
"""
import hashlib
import os
import re
import sys


def grab(text, pat):
    m = re.search(pat, text)
    return m.groups() if m else None


def main():
    root = sys.argv[1]
    furn = '--furn' in sys.argv
    for d in sorted(os.listdir(root)):
        p = os.path.join(root, d)
        log = os.path.join(p, 'race.log')
        if not os.path.isfile(log):
            print('%-22s no race.log' % d)
            continue
        t = open(log, encoding='utf-8', errors='replace').read()
        s = grab(t, r'\[YF WDIAG\] summary: (\d+) side planes, (\d+) over a facade '
                    r'\((\d+) pts\), (\d+) over a road edge \((\d+) pts\)')
        w = grab(t, r'\[YF WATER\] (\d+) side water plane')
        ow = grab(t, r'R9BRIDGE over-water found=(\d+) rejected=(\d+)')
        sp = grab(t, r'\[YF WATERAUDIT\] (\d+) mesh\(es\).*?\[([^\]]*)\]')
        m = os.path.join(p, 'MODELS.DAT')
        mh = ''
        if os.path.isfile(m):
            b = open(m, 'rb').read()
            mh = '%9d %s %s' % (len(b), hashlib.sha256(b).hexdigest()[:8].upper(),
                                hashlib.md5(b).hexdigest()[:8].upper())
        print('%-22s planes=%s facade=%s(%s) road=%s(%s) strips=%s overwater=%s spared=%s | %s'
              % (d, *(s or ('-',) * 5), w[0] if w else '-',
                 '/'.join(ow) if ow else '-', ('%s [%s]' % sp) if sp else '-', mh))
        if furn:
            for line in re.findall(r'\[YF FURN\][^\n]*', t):
                print('      ' + line)


if __name__ == '__main__':
    main()
