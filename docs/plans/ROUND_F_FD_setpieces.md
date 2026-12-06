# Round F FD, feature 6: more SET PIECES on the auto track

TD5RE-only. RE basis: N/A.

## Mariano's answers (2026-12-05)

1. Source: BOTH. Pieces lifted from the other shipped tracks, and pieces the generator builds itself
   (lighthouse, windmill, petrol station, water tower, ...).
2. Besides roadside pieces, at most ONE per seed that the road passes under or through (arch, gate, covered
   market). The road narrows to the opening, the walls are solid.
3. Every area, matched to it: church or farm in the country, lighthouse on the coast, chalet in the mountains.
4. Mixed freely across source tracks (no one-theme-per-seed rule).
5. Rolled 3 to 8 per seed. Knob `TD5RE_TG_SETPIECES`: -1 rolled (default once accepted), 0 none (the old
   Moscow-only placement), N forces N.
6. Pages per seed: each seed writes only the pages of the pieces it places, in fixed slots.

Orchestrator conditions on the page slots:
- ONE source of truth for the pages code wears by index (civic facades, worship palette, roam landmark
  palette): an enum, no literal index into the block left anywhere (grep in the report).
- Free roam and geo stay visually identical: per-page hash of the uploaded pages for La Plata before / after,
  and the Museo frames again.
- The page selection is a pure function of seed + knobs (GENSTAMP, netplay).
- Per-seed log: pieces rolled, admitted, left out for pages, pages used of 156.

## Measured (scratchpad lmpages.tsv, pool/)

- The landmark extractor (`td5_geomlib.py`, rarity-seeded segmentation) finds 515 candidates on 29 shipped
  levels (24 per level at most). Pages per piece: median 9, p90 19, max 53.
- `td5_geomlib.py pool` (new): level023 first in its old order, then every other level's pieces that stand
  alone (8 m deep, 4 m tall) and wear at most 20 pages: 438 pieces, 2330 distinct pages.
- Open-geometry audit (`verify/r1015c_prefab_audit.py --raw`): 282 of 438 pass. Their distinct pages: 1574,
  about 7.5 MB of palette + index data. Too much to compile into the exe.
- Free pages under the 800 ceiling: about 4 (the roam plate atlas uses 40 of its 45).

## Design

### Page slots

The 163-page landmark block stays where it is and keeps its size. Its pages are SLOTS:
- 7 FIXED slots, at the local indices code wears today (25, 64, 95, 96, 149, 155, 156), named by
  `TD5_TG_LMFIX_*` in td5_trackgen_internal.h. Every consumer reads the enum.
- 156 FREE slots, the rest.

Per build, a slot map says which pool page each slot holds. The default map is the identity over level023's
163 pages, which is exactly today's block: free roam and geo builds take it and stay byte-identical. An auto
track with feature 6 on builds its own map from the pieces it places: their pages fill free slots in
placement order; a pool page that is one of the fixed pages uses its fixed slot.

Every prefab command, J7 closing quad and authored fill names a POOL page; the writer maps it through the
slot map. A piece whose page has no slot is never written (it was not admitted).

### Where page pixels come from

- level023 pages: the compiled `td5_tg_real_tex_landmarks.h`, as today (roam and geo never read anything new).
- every other level: read at generation time from the shipped level's `re/assets/levels/levelNNN/textures.src`
  (the same source `gen_tg_pages.py` copies verbatim). Only the pages of the admitted pieces are read. Same
  game data on every PC, so the bytes are the same everywhere.

### The pool

- Geometry compiled into `td5_tg_prefab_data.h` (level023 rows 0..23 unchanged, others appended). Curated:
  audit-passing pieces, at most 6 per level, looked at on a contact sheet before they go in.
- Each piece carries its source level, an AREA tag (town / country / coast / mountain / desert / tropical,
  from its source level and its size), and a kind (ROADSIDE or THROUGH).
- Generator-built pieces (lighthouse, windmill, petrol station, water tower) are emitted by code, with their
  own procedural pages taken from the 4 free pages.

### Placement

- Roll 3..8 (hash of the seed, no RNG). Pieces are picked by area match for the stretch of road, mixed across
  source levels, admitted while their pages fit the 156 free slots. Log one line per seed:
  `[SETPIECE] rolled N admitted A left out for pages P pages U/156`.
- Same site rules as today: the on-road guard stays armed (a piece over the carriageway is rejected, not
  forgiven), clearance from the road, no water.
- THROUGH (at most one): an arch, a gate or a covered market straddles the road. The road narrows to the
  opening for its spans, the strip walls follow the piece's inner faces (solid), and the guard exempts only
  that piece's own span window.

## Milestones

1. Slot map + fixed-page enum, default identity (bytes unchanged everywhere), knob off.
2. Pool data + runtime page loader + per-seed selection and log, roadside pieces in every area.
3. Generator-built pieces.
4. The THROUGH piece, AI row through it.
5. Evidence: open-geometry audit per lifted piece, on-road guard, 40-seed sweep with all audits, frames per
   area + the arch from the driver's seat, READY, full suite.

## What is built (2026-12-05)

- M1 2ffd2062: page slots + `TD5_TG_LMFIX_*` (one table, checked every build); identity map for free roam and
  geo (La Plata HOST TEXTURES.DAT identical, Museo frames identical).
- M2: pool = 24 level023 pieces (8 placeable) + 7 lifted (`POOL_PICK` in td5_geomlib.py: Keswick balloons x2,
  Kyoto house, Munich tower house, dome, Edinburgh monument, Blue Ridge house), picked by eye from 282 that pass the
  open-geometry audit (most of the rest are fragments). Per-piece `POOL_DROP` removes parts of another object.
  Placement after the street network: area rule (lifted / built pieces out of town and forest), footprint clear of
  streets, corridors and water, slope <= 2 m (stands on the lowest point), 15 m apart, not in the first / last 24
  spans, 8 m MEASURED from the strip edge for lifted / built pieces (Moscow pieces keep the town setback), pages
  admitted all or nothing. Facades, trees and props keep off a piece's spans; the guard drops any scenery mesh
  inside a standing piece (`verify/sp_footprint_audit.py` checks it; fd_sweep columns sp / spfail / spgap).
- M3 a41086d1: 7 generator-built pieces (`re/tools/tg_built_pieces.py`, Keswick pages): lighthouse, windmill,
  water tower, barn, chapel, cottage, petrol station; 13 pages for all seven.
- M4 d2136276: the road-through arch (see td5_tg_road.c / td5_tg_prefab.c); row `fd6-arch-race`.
- Default ON: `TD5RE_TG_SETPIECES=-1`, `TD5RE_TG_ARCH=-1` (60 %). 40 seeds 2001-2040: 40/40 PASS, 209 of 230
  rolled pieces placed, 0 left out for pages, max 71/156 pages, 0 footprint fails, lifted / built min gap 7.8 m,
  11 arches (mostly 3-4 -> 2 lanes).
- Water rule (after the frame review): a standing piece is refused where its ground lies under a drawn water
  surface: a sea or river class at a footprint sample, below sea level, or within the reach of a span that draws
  water (a bridge's river, sea / side water) whose surface stands above its ground. The previous build drowned 5
  pieces over 40 seeds (2039: a lighthouse under a bridge's plane, the Edinburgh column under another);
  `verify/sp_footprint_audit.py` now fails a drowned piece. Pieces try up to 6 runs of their area. 40 seeds:
  40/40 PASS, 183 of 230 placed (9 seeds under 3: no dry clear site in their areas), max 67/156 pages.
