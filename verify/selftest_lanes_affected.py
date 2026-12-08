"""selftest_lanes_affected.py -- the row selection behind verify/selftest_lanes.py --affected <git range>.

Reads verify/selftest_lanes_map.txt (file glob -> row targets), maps every file changed in the range, prints the
chosen rows and the rule that chose each file, and returns (rows in table order, run_screens) or None = full suite.
"""
import fnmatch
import subprocess


def _load(path):
    groups, rules, sect = {}, [], None
    for raw in open(path, encoding="utf-8"):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if line in ("[groups]", "[rules]"):
            sect = line
            continue
        if sect == "[groups]" and "=" in line:
            k, v = line.split("=", 1)
            groups[k.strip()] = v.split()
        elif sect == "[rules]" and "->" in line:
            g, t = line.split("->", 1)
            rules.append((g.strip(), t.split()))
    return groups, rules


def _expand(targets, groups, rows, depth=0):
    out, screens, full = set(), False, False
    for t in targets:
        if t == "all":
            full = True
        elif t == "none":
            pass
        elif t == "screens":
            screens = True
        elif t.startswith("prefix:"):
            out.update(r for r in rows if r.startswith(t[7:]))
        elif t.startswith("group:") and depth < 4:
            o, s, f = _expand(groups.get(t[6:], []), groups, rows, depth + 1)
            out |= o
            screens |= s
            full |= f
        elif t in rows:
            out.add(t)
    return out, screens, full


def select(rng, rows, named, screens, map_path, wt):
    groups, rules = _load(map_path)
    files = subprocess.run(["git", "diff", "--name-only", rng], cwd=wt, capture_output=True, text=True).stdout.split()
    print(f"[affected] {len(files)} file(s) changed in {rng}", flush=True)
    chosen, run_screens = set(), False
    for f in files:
        rule = next(((g, t) for g, t in rules if fnmatch.fnmatch(f, g)), None)
        if rule is None:
            print(f"[affected] {f}: no rule -> FULL suite", flush=True)
            return None
        o, s, full = _expand(rule[1], groups, rows)
        if full:
            print(f"[affected] {f}: {rule[0]} -> all -> FULL suite", flush=True)
            return None
        print(f"[affected] {f}: {rule[0]} -> {len(o)} row(s){' + screens' if s else ''}", flush=True)
        chosen |= o
        run_screens |= s
    if chosen or run_screens:
        o, _, _ = _expand(["group:smoke"], groups, rows)
        chosen |= o
    sel = [r for r in rows if r in chosen and r not in named]
    print(f"[affected] {len(sel)} row(s){' + the screen walk' if run_screens else ''}: {','.join(sel)}", flush=True)
    return sel, run_screens
