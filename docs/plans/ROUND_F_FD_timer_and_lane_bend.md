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
