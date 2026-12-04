# Round F FD feature 1: LEFT corridors on the auto track

## Goal
A bypass corridor on the LEFT of the auto track (DefaultTrack 60) works for the player, AI (SMART with and
without the racing line, CLASSIC), traffic and the minimap, so left corridors can be turned on by default.
TD5RE-only (the generator, the walker's port-only fork mirror, the selftest). No original research.

## What exists today
- Generator: `tg_net_bypass_plan` (td5_tg_network.c ~:492) picks the side; LEFT only with `TD5RE_TG_NET_LEFT=1`
  (hash bit 30, so about half the bypasses). Only BYPASS forks can be left. `TG_Fork.side` is carried through
  the strip rows (`tg_fork_main_shift` / `tg_fork_br_shift`), the gore (`tg_emit_gore` + `tg_quads_mirror`),
  the corridor sidewalk / verge / flora emitters, NETWORK.JSON.
- Still right-only in the generator: the median island `tg_emit_avenue_divider` (td5_tg_branch.c ~:1340
  `fs = -1.0`) and its gore-width authority `tg_r12_median_gore_w` (td5_tg_bridge.c ~:2489), read by the
  median placement, the "gore reads as a median" paving and the throat-sliver paving. A left fork's gore width
  came out negative on every span, so a left fork had no median and no median-width paving.
- Engine (td5_track.c): `fork_left_compute` flags left type-8 / type-11 spans; the type-8 / type-11 decision
  in `resolve_neighbor`, `laneassist_step_forward`, the traffic fork helpers (forward) and the AI anchors
  (`g_smart_branch_left`, round 1019 V) are mirrored. NOT mirrored (round Y YE, by reading): the corridor END
  remap `sub_lane += dest_lanes - cur_lanes` [CONFIRMED @ 0x004440F0] at type 10 (corridor end -> rejoin R)
  and type 9 (corridor start -> F, driving backward), in resolve_neighbor cases 0x01/0x02 (type 10) and
  0x04/0x08 (type 9), `laneassist_step_forward` case 10, `td5_track_traffic_next_span`; and the oncoming
  (type 11 backward) traffic helpers answered "no fork" for a left rejoin.

## Design
1. Corridor end on a left fork keeps the lane index: the corridor owns the LOW lanes of F and R (the same
   mirror rule the type-8 / 11 decision uses). One helper `corr_end_keeps_lane(dest)`, knob
   `TD5RE_TRACK_LEFT_CORR_END` (default 1), log line `jend_left:` at the forward decision. Inert on any track
   without a left fork (all shipped tracks).
2. Traffic: forward type 10 / backward type 9 follow the same rule; oncoming at a left rejoin (type 11
   backward) gets the mirrored bands / target (low lanes = corridor), under the existing
   `TD5RE_TRAFFIC_LEFT_FORK` plus the new knob.
3. Generator median: side-aware gore width and island (laterals mirrored, quads re-wound), knob
   `TD5RE_TG_LEFT_MEDIAN` (default 1). Only changes bytes where a left fork exists.
4. Test value `TD5RE_TG_NET_LEFT=2`: every bypass on the left (sweeps see a left corridor on every seed
   with a bypass). `1` is unchanged (the coin), unset = all right.

## Data / wire / save formats
None. STRIP.DAT / MODELS.DAT bytes change only with `TD5RE_TG_NET_LEFT` set. The reference (seed 99991,
knob unset) must stay MODELS sha256 63F4D047 / md5 20E55F6F.

## What could break
Right forks (all shipped + default auto track): guarded by `fork_is_left`, measured by the reference hash
and the right-corridor rejoin count in the row (control). Netplay: the knobs are TD5RE_* env, so peers must
share them like any generation knob.

## Test rows
`fd1-left-race`: auto track, full AI field + traffic, natural finish; builds with `TD5RE_TG_NET_LEFT=1`
unless set. Census: left-corridor entries / exits (racers, traffic), rejoin ticks where the walker's
sub-lane is 2+ lanes from the lane quad the chassis is in (left; right as control), stalls by place, every
racer finished, plus `td5_track_fork_lane_audit` (every lane of every fork / corridor-end span: the lane the
lane-assist look-ahead and the traffic target step to must start where the lane left ends; the walker
itself re-walks the quads inside its tick, so its stored lane hides a wrong remap). Control:
`TD5RE_TRACK_LEFT_CORR_END=0` must fail the lane-jump count. `fd1-left-assist`: the human slot with LANE
ASSIST spawned on seed 99991's left corridor (raw 1957) drives out through the rejoin. Sweep: 20+ seeds with
`TD5RE_TG_NET_LEFT=2` (verify/fd_sweep.py): strip + network audits, on-road guard / over-water / coast
counts vs the right-only build, the row per seed in SMART + line, SMART without the line
(`TD5RE_AI_SMART_LINE=0`), CLASSIC (`--AIModel=0`). Frames: top-down + along-road at a left fork
(verify/geo_tour.ps1 -Track 60), minimap at a left fork.

## Out of scope
Turning the default on (orchestrator, after review: the new reference hash is reported), other fork kinds
on the left (only BYPASS), reverse direction on the auto track, the long diverging branch (feature 2).

## Results (2026-12-03)
- Done: corridor-end lane mapping (walker, lane-assist look-ahead, traffic target; oncoming mirror at a left R),
  left median gore width + island, left verge-tree clearing (`TD5RE_TG_LEFT_FLORA`, found by the sweep: with
  every bypass left the on-road guard rejected tree billboards planted on the corridor, seed 1015 70 vs 29;
  now equal to the right-only build on every seed checked). Rows `fd1-left-race`, `fd1-left-assist`.
- Reference unchanged (seed 99991, knob unset): MODELS 63F4D047 / STRIP 0641EDB7 / TEXTURES 5B4E005A.
  With `TD5RE_TG_NET_LEFT=1`: MODELS sha256 62D00948 md5 8838C5C6, STRIP 4C7B4C8C. With `=2`: MODELS
  FCC84468 md5 E15B4BFE, STRIP B57A19F3.
- Sweep, 22 seeds, every bypass left (`=2`), 19-20 seeds with left forks: 0 lane jumps in 1266-1302
  predictive steps, every racer finished (126/126, 132/132), network / strip audits identical to right-only.
- OPEN (blocks a default flip): the AI stalls about ten times more often per pass on a LEFT corridor than on
  a right one, in all three models: SMART+line 39/224, SMART no line 27/229, CLASSIC 24/170 left-corridor
  passes with a stall (under 2 spans in 90 ticks) against 5/430, 3/438, 6/316 on right corridors (right-only
  build: 12/690). Without traffic and with every car forced into the corridor it remains (seeds 99991 /
  20260901: 3 / 2 left, 0 / 0 right), concentrated in the last 3 spans before the corridor end, cars at
  u 0.8-1.0 of the corridor (its gore-side rail). Ruled out: my lane mapping (old mapping: 4 / 5),
  traffic, oncoming traffic (none), corridor curvature (left corridors are the gentler ones: min radius
  4432 / 5472 vs 1589 / 1483), the geometric collision (`TD5RE_GEO_COLLISION=0`: 3 / 2), mirrored route
  laterals on left corridor rows (tried and reverted: 20 / 7, worse).

## The left-corridor stalls, found and fixed (2026-12-03, part 2)
Instrumented (dev `TD5RE_FD1_WALLDIAG`, `TD5RE_FD1_TRACE`), mirror builds of the same seeds
(`TD5RE_TG_NET_LEFT=2` vs `0`). Forward auto-track walls are the legacy rail code (`geo_active` is reverse-only).
1. **Exit aim (main cause, SMART + CLASSIC).** On a corridor's last spans the shared aim lands on R with R's
   full-width route byte: for a left corridor 2-3 lanes right, across the open gore (aim swings 33 deg in one span,
   581 gore-side rail hits vs 0 mirrored). `ai_corr_exit_rb`: keep the corridor lane line at the exit row
   (`TD5RE_AI_CORR_EXIT_AIM`, both sides, every AI model; its own init: the SMART-only corridor init left it off
   for CLASSIC).
2. **Traffic into a left corridor** from the main band crossed the racers' line (`TD5RE_TRAFFIC_LEFT_BRANCH_IN_BAND`).
3. **Approach**: the keep-right field crosses 0.48 of the road to a left anchor vs 0.24 to a right one; a left fork is
   seen twice as far ahead (`TD5RE_AI_LEFT_FORK_EARLY`).
4. **Bypass bow kinks**: the rate limit alone made V apexes / notches (radius 1294 at a 32-span apex); erode +
   average, never above the plan (`TD5RE_TG_BYPASS_SMOOTH`, left only by default, 2 = both).
Result (31 seeds 1030-1060, every bypass left, traffic on; stalls / corridor passes):
SMART+line left 1/241 vs right 15/620; SMART no line 0/234 vs 13/631; CLASSIC 4/133 vs 11/441 (before:
39/224, 27/229, 24/170 left). Shipped tracks unchanged (race-r2-stress-max tick hash equal with the knobs on/off).
Default flip: `TD5RE_TG_NET_LEFT` default 1 gives seed 99991 MODELS sha256 3B76F808 / md5 6492EC80, STRIP 2EE08DE6.
