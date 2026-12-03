# Round F FE, feature 3: the parked SET PIECES in the free-roam city

TD5RE-only. RE basis: N/A.

## Goal

Put the shipped Moscow set pieces (`td5_tg_prefab_data.h`) back into the free-roam city. They go in parks, chosen
by a rule over the map data, never by hard-coded coordinates. The only pieces allowed are those that pass the
parking audit (GEO_LANDMARKS.md 6.1): the 8 usable today (lm01 lm03 lm04 lm07 lm10 lm11 lm15 lm20) plus lm00,
lm02 and lm17, which the feature 2 fills close.

## What exists today

- Free roam stamps no set piece: `TD5RE_ROAM_LM_PREFAB=0` (round IB) turned off the Tier C fallback on landmark
  footprints.
- `tg_prefab_write_piece` (td5_tg_prefab.c) writes one piece, with its J7 quads and fills, into a mesh buffer.
- `sc_emit_plazas` (td5_roam_scenery.c) lays every owned plaza's lawn, then its trees.

## Design: the rule

- **Site:** an owned AREAS / PARK_RELATIONS polygon of kind PARK (leisure=park / village_green / common) of
  1200 m2 or more. Not a stadium ground, not a painted pitch.
- **Gate:** `hash(area id) % 100 < TD5RE_ROAM_SETPIECE_PCT` (default 35), so roughly one park in three hosts a
  piece.
- **Piece:** every pool piece's best spot is searched; among the pieces that fit, those within 25 % of the biggest
  footprint are the candidates and the hash picks one (the generator's `tg_prefab_fit` rule): a big park gets a grand
  piece.
- **Standalone (added after the first frames):** the parking audit is not enough for a piece that stands ALONE.
  lm10 is a 5 m deep facade sheet; lm04 and lm15 carry a block that floated on an L23 building (54-58 m2 at 11 /
  25 m). The rule is depth 8 m or more and no unsupported part of 20 m2 or more over the floor, measured by
  `re/tools/tg_prefab_fill.py` into `k_pfcity_ok[]` (`TD5RE_ROAM_SETPIECE_STANDALONE=0` drops it).
  City pool: lm00 lm01 lm02 lm03 lm07 lm11 lm17 lm20.
- **Designed squares are left out:** a park whose outline holds a mapped statue / monument / memorial / fountain
  (PLAZA_FURNITURE.JSON). The first frames had put lm10 in Plaza Moreno.
- **Spot:** a 3 m grid over the polygon (coarser past 1500 points). Yaw is the polygon's minimum-area-box axis
  or a quarter turn, with the 180-degree flip from the hash. A spot is valid when all of these hold:
  - the piece's rectangle plus a 3 m margin lies inside the polygon, with no polygon vertex inside it;
  - it does not touch the drivable surface;
  - no mapped footway or path, real footprint of the 3x3 or plaza furniture item is within the 3 m margin.

  The valid spot farthest from the polygon's edge wins; ties are broken by grid order.
- **Base:** the plaza lawn's height under the piece (lowest sample), else the drawn ground.
- **Trees:** the rectangle keeps plaza trees off (checked in `sc_emit_trees`) and street / lot trees off (the
  trunk ring list).
- Knobs: `TD5RE_ROAM_SETPIECES` (default 1, 0 = round F feature 2 bytes), `TD5RE_ROAM_SETPIECE_PCT`.
  `TD5_ROAM_SCENERY_RULES` goes 24 -> 25.

## What could break

The scenery bytes of tiles with a hosting park. The scenery stays visual only (no collision), so the sim is
untouched. The strip generator's parking is untouched: the city pool is its own (`tg_prefab_city_ok`).

## Rows

- `fe-setpiece-census`: `--RoamBuildScenery=casco` once (where they land, guard_overlaps 0), then 3 runs over the
  tiles that host a piece with the same hash, plus the worker thread in reverse order.
- `roam` row hash unchanged.
- One framedump tour per placed piece (verify/roam/fe_lmlib_tour.py), read by hand.

## Out of scope

- Placement outside parks (squares, roundabouts).
- A "front" for set pieces (they have no tagged facing).
- Pieces still parked (the 12 that feature 2 could not close).
