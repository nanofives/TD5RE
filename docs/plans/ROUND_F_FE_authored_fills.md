# Round F FE, feature 2: AUTHORED FILLS for the shipped set pieces

TD5RE-only. RE basis: N/A.

## Goal

Execute docs/plans/LANDMARK_GEN_HANDOFF.md as far as it still applies: give the shipped Moscow set pieces
(`td5_tg_prefab_data.h`, 24 pieces) the faces they are missing. 15 of them are parked as OPEN by the parking rule
of GEO_LANDMARKS.md 6.1: >= 2 tall free wall ends, or >= 45 m of wall end hanging in the air. Fixing them lets
feature 3 put them back in the city.

## What exists today

- `td5_tg_prefab_close_data.h` (J7, `re/tools/tg_prefab_audit.py`): bounding-box closing quads for 5 pieces,
  appended in `td5_tg_prefab.c` `tg_prefab_write`.
- Parking: `k_pf_parked` (lm02 / lm05 / lm17, Mariano's picks) and `k_pf_parked_audit` (12 by the rule).
  The verdict comes from `verify/r1015c_prefab_audit.py`.
- The handoff's chosen pass ("Claude authoring with web reference", account3) wrote 30 faces for lm00 into
  `re/assets/library/authored_fills.json`. That file is untracked and not on this PC. Its method (a point
  reflection about lm00's tower axis) is in the memory note project_landmark_authored_fills_2026-09-10.
  The studio read it; the game never did.

## Design

The handoff's approach 1, SYMMETRY COMPLETION. It runs on account2 (no web) and copies only existing faces.

- `re/tools/tg_prefab_fill.py` finds each piece's symmetries in XZ: mirror x / z, point reflection, quarter
  turn, and the point reflection that two mirrors compose. Candidates are voted by same-height vertex pairs.
  A candidate counts as a symmetry when 33 % or more of the vertices map onto a vertex within 40 raw.
- The image of a face is ADDED when all of these hold:
  - it is new;
  - it stays in the bounding box;
  - it closes a free edge (its vertices are welded onto the hole boundary);
  - it does not land on an existing coplanar face.
- Page, UVs and light come from the source face, verbatim. A mirror reverses the vertex order.
- Per piece, the SMALLEST set of one or two symmetries that turns the verdict to ok wins. No set closes it:
  no fill. Already ok: no fill.
- Output: `td5_tg_prefab_fill_data.h` (generated, local frame), appended after the J7 quads, one command per face.
  Reviewable JSON: `re/tools/landmark_library/prefab_fills.json`.
- Knob `TD5RE_TG_PREFAB_FILLS` (default 1). Only parked pieces carry fills, so no stamped piece changes. The
  parking tables are untouched: un-parking is feature 3.

## What could break

- Generation bytes of a build that stamps a parked piece (only with `TD5RE_TG_PREFAB_PARK=0`).
- `tg_prefab_write`'s stack buffers grew to 1280 vertices / 160 commands (lm00 + fills = 1151 vertices).

## Checks

- Parking audit with and without fills.
- Tool output identical on 3 runs.
- Synthetic seed 99991 default arm unchanged.
- `TD5RE_TG_PREFAB_PARK=0`: fills on vs off differ, and fills on is identical on 3 runs.
- `roam` row hash unchanged.
- Renders `verify/fe_prefab_fill_render.py`.

## Result (2026-12-03)

| piece | symmetry used | faces | tall free ends | dangling m | verdict |
|---|---|---|---|---|---|
| lm00 (onion domes) | mirror x = 715 | 44 | 2 -> 0 | 66.8 -> 24.3 | OPEN -> ok |
| lm02 | point (1670, -2610) | 17 | 1 -> 0 | 50.0 -> 25.7 | OPEN -> ok |
| lm17 (tiered tower) | point + quarter turn (-4010, 870) | 7 | 5 -> 1 | 59.5 -> 18.3 | OPEN -> ok |
| lm05, lm08, lm14 | symmetric (0.36-0.52), no set closes them | 0 | unchanged | | OPEN |
| lm06, lm09, lm13, lm16, lm18, lm19, lm21, lm22, lm23 | no symmetry found (< 0.33) | 0 | unchanged | | OPEN |

## No longer applies / not done

- The strip geo track (level091) the parked pieces were picked on was deleted in round S.
- Free roam stamps no set piece (`TD5RE_ROAM_LM_PREFAB=0`, round IB) until feature 3.
- Approach 2 (web reference) needs account3. Approach 3 (image-to-3D API) needs keys.
- lm00's 30 hand-authored faces are lost (untracked file, not on this PC). The mirror pass supersedes them.
- "Hole A" (the north drum copies the south chapel's page): still open. A symmetry copy keeps the sibling's page
  by construction, and the true page needs reference imagery.
- The studio preview of `authored_fills.json` (world frame) is unchanged and is not fed by this pass.
