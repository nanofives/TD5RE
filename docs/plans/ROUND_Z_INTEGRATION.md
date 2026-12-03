# Round Z integration (child ZI, 2026-12-02)

Branch `integ-roundZ` from master 39e29e7e. Merged in order ZD, ZF, ZA, ZC, ZB, ZE (`--no-ff`), dev
build after each, then the ZI fixes below. Tools: `verify/zi_run.py` (selftest rows / suites /
AutoRace / plain launches in LANE copies of the runtime tree, muted, through the test slot),
`verify/zi_alone.py`, `verify/zi_rowdiff.py` (first differing tick of one row in two tick-hash
files; `--slots` = countdown + rand state + per-actor hashes only), `verify/zi_logdiff.py`.

## Final verification (exe = build_all of integ head 21cb597a)

| Check | Result |
|---|---|
| build_all | dev + release OK; lint extern_in_c 3/3, game_h_includers 23/23, warnings 83/83 |
| Shader headers | ps_fx_smoke_bytes{,_50,_60}.h identical to round-ZF after the final build; the other regenerated headers restored |
| Smoke suite x3 | 14/14 R rows PASS each run; per-row final tick hash identical in all 3 (0 of 14 differ) |
| Full suite x3 | 162 steps, 132 R rows: 131 PASS, 1 FAIL each run (`zc-smart-line-newcastle`, see below); per-row verdict + final tick hash identical in all 3 (0 of 137 differ). The run before the police reset (3769be4a) had a 2nd failure, `t3-laps-roam` (see check 8) |
| z + y + x12 rows, one launch | 33 PASS, 1 FAIL (`zc-smart-line-newcastle`), list below |
| Generated track, seed 99991 (build of 0828521f; later commits do not touch generation) | MODELS sha256 63F4D04745754CC0 / md5 20E55F6F5F9CD757 (new reference); with TD5RE_AUTOTRACK_RUNOFF_MIN=0 exactly the round Y B3427F8D / FA502CCE; STRIP 0641EDB7, TEXTURES 5B4E005A unchanged |

### z / y / x12 rows (final exe, one launch)

```
yk2-cop-turn-sight         PASS  turn-arounds 2 (longest 260 ticks), sight held 30 ticks, unseen while turning 0
yi1-mt-pane-lights         PASS  panes=4 threaded_frames=2346 hook_runs=9384 (want 9384) with_lights=9384
yi2-soft-smoke             PASS  smoke draws=2224 got scene depth=2224
yi3-rt-warmup              PASS  rt=1 warmup_trace_runs=2 first10_ms: 6.7 7.0 6.8 7.0 6.9 6.9 6.8 7.0 6.9 7.0
zc-smart-line-newcastle    FAIL  zc FAIL: line=1 laps=2 slot0_fin=1 tick=4307 stalls=1 spins=0 (all cars)
zc-smart-line-tokyo        PASS  line=1 slot0_fin=1 finish_tick=8019 (max 8200) stalls=0 spins=0
yc-montego-pool            PASS  track 17: pool 39 (want 39), replay cam profiles 13 (want 13)
zb1-wedge-reverse          PASS  slot 1 planted rel=60 on span 91, ends on span 639
zb2-wreck-retire           PASS  wreck 38 planted rel=1451
ye1-pass-wreck             PASS  wreck slot 8 planted rel=45 at span 121; slot 0 past it
ye3-infect-retarget        PASS  infect at rel=150 victim=3 converted rel=151; cop 1 kept the new target
x12-overrides-fwd          PASS  list 23 (want 23) 1541/3500 spans changed
x12-overrides-rev          PASS  list 7 (want 7) 672/3116 spans changed
yd-rev-p2p                 PASS
yd-rev-circuit             PASS
zd1-overrides-rev-bez      PASS  mirror on: list 37 mirrored=1, 727/727 spans changed
zd1-overrides-rev-cheddar  PASS  mirror on: list 25 mirrored=1, 265/684 spans changed
zd1-overrides-rev-maui     PASS  mirror on: list 28 mirrored=1, 84/831 spans changed
x12-overrides-drag         PASS  list 30 (want 30) 299/301 spans changed
x12-overrides-td6          PASS  no list (TD6 track), 517 spans, 0 changed
x12-overrides-auto         PASS  no list (custom or generated track), 2069 spans, 0 changed
ya2-finish-circuit         PASS  laps asked 1 used 1 finished 1
ya2-finish-p2p             PASS
yh1-roll-damp-axes         PASS  spans 604-618: 100 ticks, 0 roll reversals
yh2-cp-timer-unsigned      PASS  slot 0 timed out at rel -1 (never)
yh2-rome-finish            PASS  ring 2356: s0 fin 2288
yh7-ai-finish-brake        PASS
zf1-td6-timer-off          PASS  600 ticks: timer armed 0, time-outs 0
zf1-td6-timer-budget-rome  PASS  track 34 tier 2: s0 v30 s1 v31 s2 v32 s3 v31 s4 v30 s5 v3x
za-td6-branch-london-rev   PASS  branch stalls 0, branch entries 9
za-td6-branch-pelton       PASS  branch stalls 0, branch entries 3
ze1-order-moscow           PASS
ze2-drag-finish            PASS
ze1-order-newcastle        PASS
```

## Conflicts and resolutions

| Merge | File | Resolution |
|---|---|---|
| ZF | td5_changelog.h, pending_to_test.csv | both sides added at the top: kept both (rewritten later into one Dec 2 block) |
| ZA | td5_changelog.h, pending_to_test.csv, td5_selftest.c (k_races) | union: ZF's zf1 rows and ZA's za rows both kept |
| ZC | td5_ai.c race init | ZA's za_knobs + TD6 branch log kept beside ZC's SMART init + line init; the deleted DRIVER init dropped |
| ZC | td5_game.c TD5RE_RACE_WAIT_ALL_AI | both added it; kept ZF's per-race read (s_wait_all_ai at race init), removed ZC's once-per-process copy (it would have leaked between selftest rows) |
| ZC | td5_selftest.c RaceScenario + verdicts | ZF's z_check and ZC's zc_check fields and both verdict blocks kept |
| ZC | (no conflict) td5_ai.c | ZA's new call td5_ai_driver_mode() renamed td5_ai_mode() (DRIVER module deleted) |
| ZB | td5_selftest.c | ZA u_check 401/402 collided with ZB 401..404 (duplicate case; ZB's census skip of 402 would have skipped za-td6-branch-pelton in the suite): ZA renumbered 411/412 |
| ZE | td5_ai.c racer loop | ZE's begin/slot/end split kept; ZC's td5_ai_line_stats_tick moved into td5_ai_tick_slot and the split-order loop |
| ZE | (semantic) td5_physics.c | ZB's wedge control override moved from the head of td5_physics_tick (now tick_begin, which in the per-car order runs BEFORE each slot's AI) to td5_physics_tick_slot, right before that slot integrates |
| ZE | changelog, pending, selftest rows | union |

## Cross-branch checks

1. **Per-car split vs other hooks.** ZB wedge reverse: per slot in td5_physics_tick_slot, after that
   slot's AI, before its integration (reads only its own pose/span, so the old order writes the same
   controls). ZB wreck retire: in td5_ai_traffic_dynamic_tick, inside ai_tick_head = once per tick
   before the slot loop (both orders). ZA's branch aim and ZC's line: inside the per-slot SMART lane
   brain; ZC's only per-tick precompute is the line build at race init. **Proof with
   TD5RE_ACTOR_ORDER_FAITHFUL=0 and every other round-Z/ZI knob at its old value: CLASSIC Moscow 4161
   ticks and Newcastle 2441 ticks identical every tick (rand, countdown, all actor slots) to master.**
   The comparison build is master + only the rand frame-stream patch: master itself is not repeatable
   in AutoRace mode (two identical master launches gave 4161/A0CAC681 and 4160/437487A6, split at
   countdown tick 20 by per-frame rand draws, see check 8). The total hash differs only because
   ZE added one field to the race-metrics struct the total also covers.
2. **ZA + ZC on branches.** On a branch road ZC does not aim at its line (it holds the authored line),
   so there is no literal double offset. But zc-smart-line-newcastle (line forced on) had 12 stalls at
   the end of Newcastle branch 762-800 (spans 468-470) with ZA's TD5RE_AI_BRANCH_FRAME on, 1 with it
   off. Fix (9e3dd868): on a TD5 track with the line on, ZA's frame rule is off; on TD6 it stays
   (TD5RE_AI_BRANCH_FRAME_WITH_LINE=1 = both). ZA's cells, 3 seeds, traffic 0, all stall episodes:

   | Track | ZA off | as merged (line off there) | line forced on |
   |---|---|---|---|
   | 26 Pelton | 6 stalls, 1609 ticks | 0, 1544 (-4.0%) | 0, 1561 |
   | 36r London rev | 67, 9907 | 40, 8852 (-10.6%) | 33, 8693 |
   | 0 Moscow | 3, 7395 | 6, 7434 (+0.5%) | 9, 7543 |

   No fight on TD6 (line + ZA together has fewer London stalls). Moscow: ZA's rules add stalls in
   this count (all stalls, ZA counted branch stalls only); flagged below.
3. **SMART line ON list re-measured** (3 seeds x traffic 0/3, ZC's runner and rule): 17 -> 8.
   Off: 0, 1r, 2, 4, 9, 10r, 12, 12r, 28. Kept: 7, 11r, 14, 14r, 15, 15r, 16, 60. Table in
   docs/plans/ZC_SMART_LINE_EVIDENCE.md. zc-smart-line-tokyo now forces the line on.
4. **Route chain vs retire.** A retired/faded traffic car is parked in place, invisible; the chain
   refreshes its bounds every tick (after the dynamic tick, so a recycled slot has fresh bounds), but
   the CLASSIC peer finder had no despawn gate, so a racer could steer around it. Fixed (f02c066b,
   TD5RE_PEER_SKIP_PARKED). SMART already skipped them. Round Y's pass-stopped-car is SMART-side.
5. **Order at race init.** ZD's mirror writes strip bytes +1/+2 in the strip load (td5_track.c:4787,
   right after the bind, as 0x0042AEEB), step 4-6; ZC builds the line at step 11 from the route rails
   (td5_track_get_span_route_frame) and the lane-count nibble (byte +3); ZA reads the same geometry.
   The line never reads bytes +1/+2.
6. **Rome gantry / London.** td5_render.c merged cleanly (ZF was built on round Y's getters). Frames:
   the gantry is visible from span ~2200 and hangs across the road at 2269. London after ZA, ZF's
   budget row: every car finishes on the timer; worst virtual margin Easy +2 s (slot 5), Hard +7 s
   (ZF measured +10 / +49 before ZA): positive, but tight.
7. **Text select-all vs InputScripts.** No selftest row uses an InputScript. yd2_span_entry (types
   over 0): commits 137, race start_span_offset=137. zd2_span_replace: 137 then 132, PASS.
8. **State between races.** The race seed IS re-pinned at every race init (srand 0x1A2B3C4D + 12 draws,
   rand state at race begin equal alone and in sequence). Leaks found by first differing tick +
   actor dumps, all fixed in 50d02b70 (+ 1d15853a): per-frame rand draws from the audio mix and the
   smoke spawners moved the sim's CRT stream (now a separate frame stream); the first countdown tick
   never integrated after the first race of a launch; empty grid slots were integrated on the last
   race's per-slot tables (the original skips state 3 [0x00436A70]); suspension per-slot caches;
   the start span read by the first traffic fill; g_ai_frame_counter and the traffic lane-commit /
   stuck-detector / off-road tables (once per process). Result: z/y/x12 rows alone vs in one sequence
   21/34 identical before the last fixes, 24/34 after the counter resets, **30/34 after the police
   reset** (3769be4a: cop_state_reset() ran only at boot and in the dynamic-traffic seeding, so a race
   without ambient traffic, free roam included, inherited the last race's cop marks; t6-cops-join then
   t3-laps-roam gave the roam session a cop on slot 8 from race tick 10 and the player never finished
   the lap. That pair fails on master too; in the full suite it surfaced once round Z changed the rows
   in between). Still differing (open): ye3-infect-retarget, x12-overrides-drag and ze2-drag-finish
   (drag: the parked decoration slots 2-5 start with other wheel-probe bytes at tick 0),
   ya2-finish-p2p. All PASS in both orders.

## Extra items

- **a** (35181857): the selftest pins SFX, music and radio to 0; the INI keeps its values (checked:
  no flags, INI at 80/80/10 -> ran at 0/0/0, INI still 80/80/10).
- **b** (0c84cc08, f9c39cba): RUN-OFF NONE put the finish ON span ring (1800 of 1800), past the end
  wall at ring-3 and not a span (no gantry). Minimum 12 spans (TD5RE_AUTOTRACK_RUNOFF_MIN). Full field
  to the natural finish: NONE 99991 and 11, SHORT 22, STANDARD 33, LONG 55, VERY LONG 9 all reach the
  finish; control (MIN=0, 99991) times out with 0 finishes. Airborne invariant on seeds 11/22/33:
  cause = airborne_frame_counter never resets (race total, not one launch); checker fixed (1d15853a).
  Seed 11 car inside a branch corridor (raw span 1934): not reproduced in these runs (seed 11 finished
  5 cars, no stuck report); not investigated further.
- **c** (1799384d): ClassifyTrackOffsetClamp wraps by g_trackTotalSpanCount [CONFIRMED @ 0x004368A0,
  all four sites] = STRIP header word 1 = ring [CONFIRMED @ 0x00444070]; port wrapped by the physical
  count. Fixed there and in SMART's look_span (TD5RE_AI_RING_WRAP). CLASSIC Moscow: identical for the
  first 4160 ticks (the wrap region is the last 4 ring spans). CLASSIC Newcastle: first difference at
  sim tick 1988 (first lap crossing), slot 0 lap timer 2378 -> 2363.

## zc-smart-line-newcastle (fails, needs a decision)

Deterministic, 1 stall: slot 5 at spans 276-281 on lap 1 (tick 891), 47 ticks under 24 u/t against the
row's 45-tick limit, braking for a sharp corner (corner cap 0.75, throttle 270 -> 204) with no car
ahead. Bisect: with ZA's branch frame on it was 12 stalls (fixed by check 2); what remains comes from
ZE's per-car order (TD5RE_ACTOR_ORDER_FAITHFUL=0 with the frame off: PASS, 0 stalls). Newcastle is off
the line's default list; the row forces the line on. Not loosened. Options: accept the faithful order
and retune the row (or SMART's corner floor), or keep the row failing as a known item.

## Noticed, out of scope

- Graphics CLI overrides (--Lighting=0 --RenderScale=50 --VFX=0 ...) end up saved in td5re.ini (two
  lanes kept RenderScale=50 VFX=0 after plain launches; ZD saw the same).
- The selftest report is written relative to the cwd, the logs next to the exe (ZC).
- zf1/London margins are tight after ZA (Easy worst +2 s).
- The full suite has 162 steps now; a full run takes ~39 min with 7 runs in parallel.

## Follow-up: Mariano's three decisions (2026-12-03)

Final exe = build_all of 175629c3 (lint 3/3, 23/23, 83/83). Full x3: 131 PASS / 1 FAIL each
(`zc-smart-line-newcastle`), 137 rows identical verdict + final tick hash across the 3 runs; smoke x3
14/14, identical; z/y/x12 rows in one launch 33 PASS / 1 FAIL (the same row); seed 99991 MODELS
63F4D047 / 20E55F6F unchanged.

1. **Stall measure** (313535a7). The zc rows (line stats in td5_ai_line.c, also what
   verify/zc_smart_line.py counts) now use the progress watch's rule: the accumulated span (+0x84)
   stays within TD5RE_PROGRESS_WATCH_SPANS (2) spans for TD5RE_PROGRESS_WATCH_TICKS (90) ticks. Old
   rule (< 24 u/t for 45 ticks) behind TD5RE_AI_LINE_STALL_SPEED=1. Other rows that count stalls: the
   za-td6-branch-* rows (already progress-based: 90 ticks with no new furthest span, stricter than the
   watch because rocking back does not count; kept) and the ze rows (read the progress watch itself).
   Controls: planted stop (TD5RE_SELFTEST_ZC_PLANT_STOP) Tokyo slot 0 -> FAIL (2 stalls), Newcastle
   slot 2 -> FAIL (9 stalls); Tokyo line off -> FAIL (8250 ticks > 8200, 2 stalls). Newcastle line off
   fails only on line=0 (0 stalls), so the planted stop is its control.
   **Slot 5 at span 277 was not braking.** TD5RE_AI_LINE_TRACE=5, every 8th tick:

   | tick | span | lspd (u/t) | brake | throttle |
   |---|---|---|---|---|
   | 808 | 274 | 195 | 0 | 191 |
   | 816 | 275 | 217 | 0 | 191 |
   | 824 | 275 | 130 | 0 | 192 |
   | 832 | 276 | 80 | 0 | 201 |
   | 848 | 276 | 19 | 0 | 202 |
   | 856-880 | 276 | 10-14 | 0 | 203-204 |
   | 888 | 277 | 14 | 0 | 221 |
   | 904 | 277 | 57 | 0 | 221 |
   | 960 | 280 | 145 | 0 | 251 |

   Brake off, throttle rising, 48 right-hand wall responses on slot 5 between ticks 810 and 900: it
   hits the right wall at ~217 u/t and grinds along it at 10-14 u/t for ~40 ticks. Both rules count
   it (old: tick 891, new: tick 919). The row still fails; it is a real wall contact under ZE's order
   (old order: 0 stalls).
2. **SMART line ships as measured** (e46f3269): 7 Courmayeur, 11r San Francisco reverse, 14/14r
   Washington, 15/15r Munich, 16 Cheddar Cheese, 60 auto track; named in the changelog bullet and
   ZC's pending row; the evidence doc says extending the list is a later task.
3. **CLI overrides never persisted** (59e67519, 175629c3). See the commit message for the design.
   Writers checked (grep td5_ini_write_): td5_ini_persist_options (all option screens, race options,
   Quick Race OK, paint, pause sliders, the RT opt-version migration) through the pin swap; direct
   td5_ini_write_str: Network Mode (explicit menu pick), Nickname (editor), GamePort / EnableUPnP on
   their own editors (explicit) and on Create Session (now pin-checked), RadioURL (editor),
   Geo TerrainHeight (editor), AutoPerfChecked (internal, not a CLI key). No TD5RE_* env writes an INI
   field. A selftest session saves nothing to the live INI.
   Proof (lane copy, INI seeded 1/1/100, inputscripts/zi3_*.txt): with --Lighting=0 --Quality=0
   --RenderScale=50 (+13 more overrides) 0 of 105 keys changed; one TRAFFIC change in RACE OPTIONS ->
   only GameOptions.Traffic changed; control TD5RE_CLI_PERSIST=1 -> 16 keys took the override values.
   New D row cli-override-not-saved PASS (control FAIL); a smoke run on a normalised INI changes 0 keys.
   Not changed: a fresh INI copied from td5re.ini.default is normalised at first boot (keys added,
   some values rewritten, e.g. Width/Height 2560x1351 -> 640x480) by the load-time migration that runs
   BEFORE the command line is parsed; that is template/reader drift, not a CLI value.

## Final: test what ships (2026-12-03) - GREEN

build_all of 5fc751c7: dev + release OK, lint 3/3, 23/23, 83/83, smoke shader headers unchanged.
Full x3: 133 R rows (168 report rows), **133 PASS / 0 FAIL each**, 138 rows with identical verdict +
final tick hash across the 3 runs. Smoke x3: 14/14 each, identical. z/y/x12 rows in one launch:
35/35 PASS. Seed 99991: MODELS sha256 63F4D047 / md5 20E55F6F.

Rows (c46d151c):
- zc-smart-newcastle-shipped PASS `line=0 laps=2 slot0_fin=1 tick=4457 stalls=0 spins=0`; control
  TD5RE_SELFTEST_ZC1_FORCE_LINE=1 FAIL `line=1 ... tick=4307 stalls=1 spins=0` (slot 5, span 277,
  tick 919: the known issue in ZC_SMART_LINE_EVIDENCE.md).
- zc-smart-line-washington-rev (renamed zc-smart-line-bern-rev in round F FF, now Bern reverse) PASS `line=1 finish_tick=6101 (max 6700) stalls=0 spins=0`; controls
  TD5RE_AI_SMART_LINE=0 FAIL (7316 ticks, 1 stall 1 spin), planted stop FAIL (3 stalls, 6 spins).
- zc-line-forced-tokyo (renamed: forces a config that does not ship) PASS `finish_tick=8019 (max 8200)`;
  control TD5RE_AI_SMART_LINE=0 FAIL (8250).
