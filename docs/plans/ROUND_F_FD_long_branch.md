# Round F FD feature 2: long diverging branch (+ two AI fork findings)

## Goal
The R8 long diverging branch (the WIDE fork of the plan ladder at 260 spans, bow ceiling 3.75 widths) as a
default auto-track feature, with scenery along the corridor, and two AI fork findings from feature 1 settled.
TD5RE-only (generator, SMART AI). No original research.

## What exists
- `tg_r8_longbranch_enabled` (td5_tg_branch.c ~:150), `TD5RE_R8_SHAPE_LONGBRANCH` (default OFF). Parked in R8
  for one reason: it repartitions the main ring, so R8's span-referenced user reports would move. Those rounds
  are long closed. Since the topology-first rework the network turns most long forks into a BYPASS
  (`tg_net_bypass_plan`), so the long branch is usually a 260-span planned bypass.
- Corridor scenery: R22 added a tree line (`tg_emit_corridor_flora`); buildings were deferred (main-road facade
  emitters are keyed to centreline nodes, which a corridor span does not have), so a city corridor is bare.
- AI fork choice: SMART commits once per fork from a private per-car LCG (`smart_branch_rand`, td5_ai.c).

## Found (measured)
1. With the long branch on, seeds 99991 and 1050 fail the network audit: an UNDERPASS crossing (a road over the
   main road, arms 12000 out) lands inside the long fork window and cuts the corridor (planarity crossing).
2. City corridors carry no buildings (260 spans of bare verge on the long branch).
3. (a) The six cars' branch streams are seeded `base + slot * 2654435761`; one LCG step later their draws sit in
   a narrow band, so the field splits far more predictably than six independent choices.
4. (b) "Committed cars do not end up on a right fork" (feature 1 report) does NOT reproduce: it came from
   counting a walker log line that only one crossing case writes. A per-car entry census (10 seeds) gives
   159/159 committed TAKEs entered, 0 of 73 committed STAYs.

## Design
- `tg_underpass_run_selected`: no underpass run overlapping a fork window (`TD5RE_TG_UNDERPASS_FORK_CLEAR`,
  default on; inert on the reference seed, which has no overlap).
- `tg_emit_corridor_buildings` (td5_trackgen.c): urban biomes (urbanity >= 2), every second corridor span, one
  block on the corridor's outboard flank in the corridor's own frame (main node + bow, the trees' frame), set
  back past the carriageway + a pavement, ground drop + water veto (`tg_flora_plant`), skipped over any road /
  street / drivable raster cell, and against the previous block of the row recomputed purely (no build-order
  state: streamed and synchronous builds give the same bytes). `TD5RE_TG_CORRIDOR_BUILDINGS`.
- `TD5RE_AI_BRANCH_RNG_MIX`: hash each LCG state before use (same stream, same commit order: deterministic).
- All three OFF by default until the report (`TD5RE_R8_SHAPE_LONGBRANCH` too); then the default flips.

## Tests
`fd1-left-race` census per seed (corridor entries/exits, stalls, finished) with the long branch on; 20+ seeds,
network / strip / guard audits; frames of a long city corridor (tour); fork-choice census (cars taking per
fork) off/on on the auto track and on Moscow (`fd2-forks-moscow`, 10 race seeds via `TD5RE_RACE_SEED`).

## Out of scope
New fork shapes (feature 3 shortcuts), CLASSIC fork choice (route-table driven, no RNG).
