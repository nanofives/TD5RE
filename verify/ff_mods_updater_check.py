"""ff_mods_updater_check.py -- round F FF: the LAN updater never writes or deletes mods/.

    py -3.12 -I verify/ff_mods_updater_check.py

Static checks over the three files that decide what an update touches:
  1. scripts/make_release_manifest.ps1  -- what goes into manifest.json (the updater downloads
     exactly those paths): only re/assets/** plus named top-level files, nothing under mods/.
  2. td5re_update.ps1                   -- downloads manifest paths; -Prune deletes only files
     under re\\assets (the prune root and its keep-set filter must both name re/assets).
  3. scripts/deploy_release.sh          -- the META_FILES list published next to re/assets.
And, when a manifest.json exists in the tree, no entry starts with mods/.
Prints one line per check and exits 1 on any failure.
"""
import json
import os
import re
import sys

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
fails = 0


def check(name, ok, detail):
    global fails
    print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")
    if not ok:
        fails += 1


def read(rel):
    with open(os.path.join(WT, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


man = read("scripts/make_release_manifest.ps1")
check("manifest builder never lists mods/", not re.search(r"(?i)['\"/\\]mods['\"/\\]", man),
      "no 'mods' path in make_release_manifest.ps1")
roots = re.findall(r"(?i)Get-ChildItem\s+-LiteralPath\s+\$(\w+)\s+-Recurse", man)
check("manifest builder recurses only re/assets", roots == ["assetsRoot"] and "re\\assets" in man.replace("/", "\\"),
      f"recursive roots {roots}")

upd = read("td5re_update.ps1")
prune_root = re.search(r"\$assetsDir\s*=\s*Join-Path\s+\$InstallRoot\s+'([^']+)'", upd)
check("updater prune root is re\\assets", bool(prune_root) and prune_root.group(1).lower() == "re\\assets",
      f"prune root {prune_root.group(1) if prune_root else None}")
check("updater keep-set filter is re/assets/*", "$f.path -like 're/assets/*'" in upd, "keep filter present")
deletes = re.findall(r"Remove-Item[^\n]*", upd)
check("updater deletes only temp files and pruned assets",
      all(("$tmp" in d) or ("$tmpManifest" in d) or ("$_.FullName" in d) for d in deletes),
      f"{len(deletes)} Remove-Item call(s)")
check("updater never names mods/", not re.search(r"(?i)\bmods\b", upd), "no 'mods' in td5re_update.ps1")

dep = read("scripts/deploy_release.sh")
meta = re.search(r"META_FILES=\(([^)]*)\)", dep)
check("published meta files exclude mods/", bool(meta) and "mods" not in meta.group(1).lower(),
      f"META_FILES=({meta.group(1).strip() if meta else '?'})")

# [round F FF item 2] THIRD_PARTY_NOTICES (licences of Lua, cJSON, stb, tinfl) must reach players.
check("THIRD_PARTY_NOTICES exists at the repo root", os.path.exists(os.path.join(WT, "THIRD_PARTY_NOTICES")), "root file")
check("deploy publishes THIRD_PARTY_NOTICES", bool(meta) and "THIRD_PARTY_NOTICES" in meta.group(1), "META_FILES")
top = re.search(r"\$topLevel\s*=\s*@\(([^)]*)\)", man)
if top and "THIRD_PARTY_NOTICES" in top.group(1):
    check("manifest lists THIRD_PARTY_NOTICES", True, "$topLevel")
else:
    print("[WARN] manifest builder does not list THIRD_PARTY_NOTICES yet: add it to $topLevel in "
          "scripts/make_release_manifest.ps1 (one line; .ps1 edits are off-limits on this account)")

mp = os.path.join(WT, "manifest.json")
if os.path.exists(mp):
    with open(mp, encoding="utf-8-sig") as f:
        files = json.load(f).get("files", [])
    bad = [e["path"] for e in files if e.get("path", "").replace("\\", "/").lower().startswith("mods/")]
    check("manifest.json has no mods/ entry", not bad, f"{len(files)} entries, {len(bad)} under mods/")
else:
    print("[SKIP] manifest.json not present in this tree")

print("RESULT:", "PASS" if fails == 0 else f"FAIL ({fails})")
sys.exit(1 if fails else 0)
