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
