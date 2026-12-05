# Round F FD feature 5: asymmetric carriageways

## What exists
- `TD5_TG_DUAL_LANE` (td5_tg_road.c): a section that WIDENS the one road by 2..4 lanes. Nothing divides it.
- Oncoming traffic shares the race strip: `trf_dyn_lane_direction` (td5_ai_traffic.c) sends the left half of a span's
  lanes oncoming (or a per-lane-count table), whatever the road.
- Fork machinery (td5_tg_branch.c) already lays two carriageways side by side with an UNEQUAL split (`fm` / `fb`,
  `tg_fork_split_lanes`: MAJOR 2+6, SLIP 6+2), a median between them (`tg_emit_avenue_divider`, `tg_emit_gore`), and
  per-row corridor frames (`s_ra_frame`, feature 4) for a corridor that does not follow the main node's normal.
- R21 note: "true asymmetry needs `TG_Node.lat` plus an audit of every `width * 0.5` consumer". The fork shift
  helpers (`tg_fork_main_shift`, `tg_fork_br_shift`) already are that audit for the span range of a fork.

## Feature
A DIVIDED stretch: the race carriageway and the oncoming carriageway apart, with different lane counts, a median
between them, and (rolled) a height step or a short separation of the two alignments.

## Mariano's answers (2026-12-04)
1. BOTH carriageways drivable like a fork: the oncoming carriageway is a drivable corridor, a risky line against
   oncoming traffic. Progress, walker, AI and checkpoints treat it as a fork corridor; the AI takes it by skill (the
   fork-commit roll) and avoids head-ons; no closed median at the mouths; no traffic spawned in a racer's face there.
2. Lanes rolled, never equal: race 2..4, oncoming 1..3.
3. Rolled mix: flat median 3..12 m, split level, occasional parting.
4. 0..3 stretches per seed, mostly country and outskirts, town boulevards allowed.
5. Median dressing by area.
6. Traffic on its proper side.

## As built
- A stretch is a LEFT fork of kind `TG_FORK_DIVIDED` (td5_tg_divided.c `tg_div_plan`, appended after the shortcut
  planner): at the mouth the road's left n_on lanes leave as the corridor, the right n_race lanes go on as the race
  carriageway. The corridor's rows are frames (`s_ra_frame`: centre, tangent, `dy` for the split level) from
  `tg_div_row`, so the strip, meshes and network ride the roundabout corridor code.
- Knobs: `TD5RE_TG_DIVIDED` (-1 rolled 0..3 per seed, default; 0 off; N forced, town or not), `_LEN_MIN/_MAX` (30/120
  spans), `_MEDIAN_MIN/_MAX` (3/12 m), `_STEP` (4 m), `_PART` (60 m), `_TOWN_PCT` (25: a rolled stretch stands in town
  only on that roll), `_TAPER_SCALE` (8: taper = 8 x median / lane width spans, 10..20, about 10 degrees at most; a
  stretch too short for its median's taper gets a narrower median), `_FLANK` (1: tree line and town buildings past the
  oncoming carriageway's outer edge).
- Median: kerb faces, retaining wall on a split level, concrete barrier, trees or lamp posts by style (barrier: split
  level / narrow / country; grass + trees: wide flat median; kerb + lamps: town). MESHTAG kind DIVIDED, guard EXEMPT.
- Left side: the street wall, pavement and tree band of the main road are off on the stretch's left (they would stand
  on the oncoming carriageway); the corridor brings its own pavement or verge, tree line and buildings.
- 'LDIR' strip trailer (td5_track.c `ld_parse`): race carriageway runs forward, corridor runs oncoming, and 16 spans of
  full-width road either side carry the stretch's own split (sub-lanes below n_on oncoming).
- Traffic: a divided fork's choice follows polarity; no oncoming spawn within `TD5RE_TRAFFIC_DIV_CLEAR` (40) spans of a
  racer; no down-track spawn just before a mouth; a car placed or reset on a junction span (types 8..11) gets a road
  heading (`td5_track_compute_heading_traffic`, `TD5RE_TRAFFIC_JUNCTION_HEADING`): the slot-index heading of the
  original's default branch jammed the 99991 corridor mouth.
- One-lane oncoming side (Mariano 2026-12-05, option 1): an oncoming car about to enter it waits on the full-width
  road short of the rejoin while a moving racer is inside or within `TD5RE_TRAFFIC_DIV_WAIT` (30) spans of the mouth;
  no traffic is placed inside one; no parting on one (`TD5RE_TG_DIVIDED_PART_MIN2`). Waiting inside the lane was
  tried and dropped (the waiting car blocked the racer it waited for).
- Beside a stretch the smart traffic lane chooser bars lanes of the other direction (the split runs).
- AI: a committed fork take holds the corridor's lanes over the last 10 spans (`TD5RE_AI_FORK_BAND`), so a racer
  reaches a one-lane oncoming side.
- Checkpoint on a stretch: one gantry over both carriageways, or one per carriageway on a split level / parting
  (`TD5RE_TG_DIVIDED_GANTRY`).
- Audit: verify/ra_island_audit.py fails any non-DIVIDED, non-ground mesh standing on the oncoming carriageway (fully
  separated rows, trimmed 15 % each edge).
- Selftest row `fd5-divided-race` (505): full field + traffic, two stretches forced unless set; PASS = all finish, at
  least one racer on each carriageway, traffic sampled, no traffic the wrong way on either carriageway.

## Play choices as sent
1. Who drives where: racers on their carriageway, the other is oncoming traffic, median closed / both drivable like a
   fork / flush median, crossable.
2. Lane split: rolled, never equal / race side wider / race side narrower.
3. Separation: rolled mix of flat median 3..12 m, split level up to ~4 m, short parting up to ~60 m / flat only /
   split level only.
4. Where and how much: 0..3 stretches per seed, 30..120 spans, mostly country and outskirts, city boulevards with a
   kerbed median / country only / any biome.
5. Median dressing by biome (barrier / grass + trees / kerb + lamps) / one style.
6. Traffic: same direction on the race carriageway, oncoming on the other / as today.

## Tests
Seed 99991 at the default rolls no stretch: bytes unchanged (MODELS DB543601, STRIP BE8DA5BF, TEXTURES 46F49DC9).
40-seed generation sweep 2001-2040 (default roll): 40/40 audits clean, 0 wet spans open, 27 stretches on 22 seeds
(13 seeds roll BRANCHES off). Race sweep with two forced, 27 seeds: 25/27; 2006 and 2016 lose a racer to a traffic
wreck near the finish on the main road (master wreck behaviour, 2016 builds no stretch).
40-seed sweep with every earlier check (audits, timeouts 0, wet spans without a deck 0, island / median audit 0).
Frames: entry, median, oncoming carriageway, rejoin; driver's seat and top.
