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

## Play choices (sent 2026-12-04, recommendation first; answers pending)
1. Who drives where: racers on their carriageway, the other is oncoming traffic, median closed / both drivable like a
   fork / flush median, crossable.
2. Lane split: rolled, never equal / race side wider / race side narrower.
3. Separation: rolled mix of flat median 3..12 m, split level up to ~4 m, short parting up to ~60 m / flat only /
   split level only.
4. Where and how much: 0..3 stretches per seed, 30..120 spans, mostly country and outskirts, city boulevards with a
   kerbed median / country only / any biome.
5. Median dressing by biome (barrier / grass + trees / kerb + lamps) / one style.
6. Traffic: same direction on the race carriageway, oncoming on the other / as today.

## Plan (independent of the answers)
- `TD5RE_TG_DIVIDED` (0 off until accepted, -1 rolled, N forced count), `_LEN_MIN/_MAX`, `_MEDIAN_MIN/_MAX` (m),
  `_STEP` (split-level height, m), `_PART` (max parting, m).
- Planned like every fork window (the walk knows the window, keeps it out of fork / roundabout / structure / grid /
  finish run-off windows), so stretches never overlap another feature.
- Geometry rides the fork corridor model: the "other" carriageway is a corridor with its own per-row frame
  (`s_ra_frame`-style), the median is a gore / divider, height step = a per-row y offset on the corridor rows.
- Per-span lane-direction table so traffic follows the stretch's split (answer 6).
- Island audit generalised to medians: nothing but the median's own meshes between the two carriageways.

## Tests
Seed 99991 bytes with the knob at 0 = today's reference (DB543601 with roundabouts on, 7C3C2B73 with all FD knobs at
0). 40-seed sweep with every earlier check (audits, timeouts 0, wet spans without a deck 0, island audit 0). Rows:
a full field through a divided stretch (no stall, the race side used as chosen), traffic on both carriageways.
Frames: entry, median, split level, parting; driver's seat and top.
