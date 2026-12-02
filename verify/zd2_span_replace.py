#!/usr/bin/env python3
"""zd2_span_replace.py -- round Z ZD item 2 check (SPAN OFFSET field replaces on the first key).

    py -3.12 -I verify/zd2_span_replace.py <logdir> [--arm on|off]

Reads frontend.log / race.log copied from a run of inputscripts/zd2_span_replace.txt launched
with --StartSpanOffset=50. Arm on (default): the commits are 137 then 132, the Esc'd "9" is never
committed, and the race starts with offset 132. Arm off (TD5RE_TEXT_SELECT_ALL=0): the old
append behaviour: 9999 (50137 clamped), then 9992 (999 + 2). Prints PASS / FAIL with what it saw.
"""
import os, re, sys


def main():
    d = sys.argv[1]
    arm = 'on'
    if '--arm' in sys.argv:
        arm = sys.argv[sys.argv.index('--arm') + 1]
    fe = open(os.path.join(d, 'frontend.log'), encoding='utf-8', errors='replace').read()
    race = open(os.path.join(d, 'race.log'), encoding='utf-8', errors='replace').read()
    sets = [int(x) for x in re.findall(r'RACE OPTIONS SPAN OFFSET set to (-?\d+)', fe)]
    begins = re.findall(r'RACE OPTIONS SPAN OFFSET edit begin \(current=(-?\d+)\)', fe)
    sel = re.findall(r'Text input: "([^"]*)" (selected|not selected)', fe)
    race_off = re.findall(r'start_span_offset=(-?\d+)', race)
    markers = re.findall(r'ZD2 [a-z0-9 ]+', fe)
    want_sets = [137, 132] if arm == 'on' else [9999, 9992]
    want_race = '132' if arm == 'on' else '9992'
    ok = sets == want_sets and race_off and race_off[0] == want_race and len(begins) == 3
    print('arm %s: edit opens with %s, selection %s, commits %s (want %s), race start_span_offset %s (want %s), '
          'markers %d -> %s' % (arm, begins, sel, sets, want_sets, race_off[:1], want_race, len(markers),
                                'PASS' if ok else 'FAIL'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
