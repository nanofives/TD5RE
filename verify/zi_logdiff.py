"""zi_logdiff.py ALONE_DIR SEQ_DIR ROW [N] -- diff the race.log of ROW run alone against the same row's
race inside a sequence run (segments start at 'InitRace: N racers'); numbers that are timing noise
(ms, addresses) masked. Prints the first N differing lines (default 40)."""
import re, sys, difflib, os
def races(p):
    L = open(p, errors="replace").read().split("\n")
    st = [i for i, l in enumerate(L) if "InitRace: " in l and "racers /" in l] + [len(L)]
    return [L[st[i]:st[i + 1]] for i in range(len(st) - 1)]
def mask(l):
    return re.sub(r"\d+\.\d+ ?ms|\d+ ?ms\b|0x[0-9A-Fa-f]{9,}|[0-9A-F]{12,}", "#", l)
a_dir, s_dir, row = sys.argv[1:4]
n = int(sys.argv[4]) if len(sys.argv) > 4 else 40
A = races(os.path.join(a_dir, "race.log"))[0]
S = races(os.path.join(s_dir, "race.log"))
# the seq race whose engine.log/selftest step names ROW: pick by matching the first 'scenario' line
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zi_run
order = list(zi_run.verdicts(s_dir).keys())     # R rows in run order
if row not in order:
    sys.exit("row not in the seq report")
idx = order.index(row)
if len(S) != len(order):
    print(f"warning: {len(S)} race segments vs {len(order)} R rows")
B = S[idx]
lim = 3000
d = [l for l in difflib.unified_diff([mask(x) for x in A[:lim]], [mask(x) for x in B[:lim]], lineterm="", n=0)
     if l[:1] in "+-" and not l.startswith(("+++", "---"))]
print(f"seq race {idx}; {len(d)} differing lines in the first {lim}")
for l in d[:n]:
    print(l[:220])
