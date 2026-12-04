# Round F FD: auto-track checkpoint timer + lane change in a tight bend

Two fixes on round-FD before feature 3, both on the reference track (seed 99991). TD5RE-only.

## A. Checkpoint timer on the auto track

**Found.** A fresh td5re.ini has CHECKPOINT TIMERS on (stock default). The auto track finishes on its registry
span (`s_td6_finish_span > 0`), and that branch of `advance_pending_finish_state` returns before the LEVELINF
checkpoint crossing, so `checkpoint_index` never moved, no bonus was added, and every car ended by
`p2p-timeout` at the initial 120 s (x1.1 at tier 1 = 132 s), about half way.

**Stock and TD6.** Stock point-to-point tracks carry a record per track (initial time + a bonus per checkpoint,
the last one is the finish, bonus 0) and a STAGE n banner over each intermediate checkpoint. The TD6 tracks (round
Z ZF) synthesize the record from their banner spans and size it from the road: 120 ms per 1000 world units, +30 s
on the first stretch, each value 10..212 s, the timer obeys the option.

**Design.**
- `cp_sized_budget` (td5_game.c): the TD6 stretch loop, factored out; the TD6 block and the auto track both call it.
- `init_race_checkpoints`, after the LEVELINF record: on a registry point-to-point track (not TD6, not a circuit),
  the intermediate LEVELINF checkpoints (all but the last) become drive-through spans (`s_td6_cp_spans`, crossed on
  the same basis as the finish, in reverse mirrored onto STRIPB), the record gets the sized initial time and one
  sized bonus per checkpoint, and keeps the finish as its last entry (bonus 0, the minimap marker).
  `TD5RE_AUTOTRACK_CP_SIZED` (default on). Timer off = splits only, no countdown. Circuit = no timer (stock rule).
- STAGE banners: a gantry over each intermediate checkpoint of a point-to-point track (`tg_emit_fb_track`,
  `TD5RE_AUTOTRACK_STAGE_BANNERS`). Art: the shipped STAGE 1..3 pages of the two word sets the START/FINISH gantry
  uses (level001 349/350/353/362, level003 495/496/471/464, `scripts/gen_trackgen_fdstage_tex.py`); 4 page slots
  (`TD5_TG_PAGE_FD_STAGE`) hold the track's own set (night = Keswick dimmed), because the free-roam plate atlas
  above `TD5_TG_PAGE_COUNT` used 41 of its 47 pages.

**Tests.** `fd3-auto-timer-off` (timer not armed, no time-out, every timer 0x7FFF) and `fd3-auto-timer-budget`
(Hard, full AI field, AI-driven slot 0, run until every car is done: all finish, none timed out, least virtual
time left >= 0), 6 seeds incl. 99991. Control: `TD5RE_AUTOTRACK_CP_SIZED=0`.

## B. Seed 99991, span 1244

**Found (per-tick car trace).** Span 1244 is a type-7 DROP2 (6 -> 4 lanes, one off each side) on the first span of
a block turn (about 12 degrees a span). Its inside (left) edge is 840 units long and steps 1400 units in: a 59
degree funnel wall. Slot 0 came through in lane 2 at speed 289, hit it (289 -> 8 in one tick) and stayed wedged
against it, which is why the other cars, on other lines, passed. Present before round F: with every FD knob off
(round Z bytes) slot 0 stalls at 1195-1209 (the same block-turn zig-zag), so the stall is older than round F; the
long branch moved the span number.

**Fix.** `TD5RE_TG_LANE_BEND_GUARD` (default on, td5_tg_road.c): a lane change is kept only when both sections at
the seam have radius >= 1.25 x the wider road width (the inside edge keeps 60% of the span). Every block turn fails
it. Seed 99991: 14 lane changes (36 before), 27 refused in a tight bend.

## C. No road span open over water

**Found (40 seeds, master cb8a697c, `[WATER OPEN]` log per span).** 260 spans open over water outside fork windows
(6 seeds fail the network audit's water check: 1008, 1030, 1031, 1033, 1035, 1041), 639 more inside fork windows
(the audit exempts those) and 532 wet spans in forced conforms (causeways). Three causes:
1. A PLANNED fork window bans every structure (`tg_road_classify`); the fork is often skipped later (lanes), so the
   ban protected nothing (1031: fork planned at 814, deck cut at 805, 806-817 open, fork skipped).
2. The per-seed BRIDGES roll OFF (12% of seeds) turned every water crossing into a causeway (1008, 1030, 1033).
3. A water crossing longer than the 56-span cap: the walk rejects such sections (20-81 rejects on those seeds) and
   after 20 attempts forces a conform, which drops the deck; where a deck past 56 does survive, the audit fails
   struct-len (1010, 1014, 1034: water decks of 62-66 spans).

**Fix (three knobs, default = new, all three at 0 = the fixes A+B bytes).**
- `TD5RE_TG_WATER_OVER_FORK`: a water deck survives a planned fork window. Fork placement then keeps a fork only
  when its fork proper (first widened span to the rejoin) is free of structures; a deck in the approach moves the
  fork forward past it (up to 16 spans, same lane count, curvature no worse); otherwise the fork is skipped.
  The next fork keeps its planned position.
- `TD5RE_TG_WATER_DECK_ALWAYS`: a wet node takes a deck whatever the BRIDGES roll (the roll governs dry viaducts).
- `TD5RE_TG_BRIDGE_WATER_MAX` (96, 0 = old causeway): HARD RULE, a wet span always carries a deck. A forced conform
  keeps its wet spans decked, as long as the water. 96 is a SOFT cap only: the audit prints a WARN line past it.
  Normal sections keep the 56 cap for every deck, so the walk still prefers to steer round a long crossing. There is
  no hard limit: no array in the bridge code is bounded by a run's length (run bounds, deck height and water level
  iterate the run), the art is per span (a girder every span, piers on the style pitch), and the only bound is the
  track (TD5_TG_MAX_SPANS 3000). Seed 1014 needs 104-118 span crossings.
- NETWORK.JSON carries `bridge_max` / `bridge_water_max` / `tunnel_max` (`tg_road_bridge_caps`), and
  `re/tools/tg_network_audit.py` FAILs a land deck over `bridge_max`, WARNs a water deck over `bridge_water_max`,
  and FAILs any wet span without a deck (fork windows and forced conforms included: the invariant of this item).

## Stall fix: the timeouts on the auto track (fix A follow-up)

**Found (40-seed sweep, fd3-auto-timer-budget at Hard, DEV stall log `TD5RE_SELFTEST_STALL_LOG`).** 6 seeds timed
the player out (1006, 1012, 1013, 1016, 1044, 1049). Leg time does not follow road geometry (correlation of the
slowest car's leg time with length 0.18, climb 0.25, turning 0.39); the 11 legs over twice the median pace are all
the field parked at one spot. Every big stall cluster (1001 986-996, 1004 1259-1268, 1006 286-295 and 457-475, 1012
894-903 and 946-969, 1013 1601-1615 and 1673-1700, 1016 184-212, 1043 1655-1663, 1044 223-290, 1049 several) is a
2-lane road (3000 wide) turning 28-49 degrees a span: an ACUTE block turn, whose radius floor was half the road
width x the curve safety (1500-2500 units on a narrow road). Trace (1001, slot 1): entered at 292 on full lock,
103 degrees in 4 spans, 92 more in the next 4, hit the rail at 992, pinned at speed 0..5 for 100 ticks; the rest
queued behind. A geometry fault: a player meets the same hairpin.

**Fix.** `TD5RE_TG_ACUTE_MIN_RADIUS` (default 6000 units, about 14 m, at most 14 degrees a span; 0 = old) in
`tg_walk_push_section` (td5_tg_road.c). Generator only, no shared AI code. The budget is unchanged.

**Result (40 seeds).** Timed-out seeds 6 -> 0; legs over twice the median pace 11 -> 0 (slowest leg 1.5x median);
1006 and 1012 finish with +53..+60 s for every car. Wet spans without a deck 0 on all 40; audit failures 0 (master: 9).
Seed 99991 lost its left fork (a stream deck lands inside it and the fork cannot move past it), so the fd1 rows race
seed 1036 (left bypasses at 618 and 797, finish 1750).
