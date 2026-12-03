/**
 * td5_rt_bench.h -- LIGHTING tier from a measured ray-tracing benchmark (PORT-ONLY, round F FC item 4,
 * RT_OLDER_GPU_PLAN step R5). Design and numbers: docs/plans/ROUND_F_FC_bench_tier.md.
 *
 * WHAT. A short scripted race (Moscow, the computer drives, one opponent, no traffic) at the player's window
 * size: LIGHTING MEDIUM for ~240 rendered frames, then HIGH for ~240, timing the ray-traced passes on the GPU
 * (the existing per-pass timestamps, see Backend_RTBenchWindow). The highest tier whose 95th-percentile RT time
 * fits TD5RE_RT_BENCH_BUDGET_MS (8.5 ms, about half a 60 fps frame) becomes the LIGHTING tier; neither fits:
 * LOW. Never ULTRA (as the name-based guess before it). About 10 s including the load.
 *
 * WHEN. (1) Whenever the player presses PERFORMANCE > AUTO-SELECT on a DXR GPU (that row probed the adapter
 * name before). (2) Only with TD5RE_RT_BENCH_BOOT=1 (default 0 until Mariano decides): once, the first time the
 * main menu is reached on a NEW install (no [Display] AutoPerfChecked at boot), never benchmarked ([Lighting]
 * BenchDone absent), whose LIGHTING tier is still the auto-selected one, on a DXR GPU. By default a new install
 * keeps the name-based guess. Nothing else starts it: a new GPU, a driver update or a resolution change do not
 * re-run it by surprise.
 *
 * STORES ([Lighting] in td5re.ini): BenchDone (1 measured, 2 could not finish), BenchTier, BenchMediumMs,
 * BenchHighMs (RT p95), BenchRes (WxH), BenchGpu (adapter name). The LIGHTING tier itself is saved like any
 * PERFORMANCE change. A run that cannot finish (the race did not start, RT went away) keeps the tier it had.
 *
 * Rendering-only measurement: the benchmark race is an ordinary AI race the player never sees results of; the
 * race setup it changes (track, game type, opponents, traffic, AI driver) is put back when it ends.
 */
#ifndef TD5_RT_BENCH_H
#define TD5_RT_BENCH_H

/* Ask for a run (the first-boot gate in td5_rt_bench_menu_tick, or the PERFORMANCE button). return_screen:
 * the frontend screen to land on afterwards (-1 = main menu). */
void td5_rt_bench_request(int return_screen);

/* Called once per MENU frame from td5_game_tick, BEFORE the AutoRace check: launches an armed run, finishes
 * one that came back from its race, and arms the first-boot run when td5_rt_bench_boot_check says so. */
void td5_rt_bench_menu_tick(void);

/* Called once per rendered race frame (td5_rt_frame, pane 0): phases, tier switch, measurement, exit. */
void td5_rt_bench_race_frame(void);

/* 1 while a run owns the race (from launch to the frame it is back in the menu). */
int  td5_rt_bench_active(void);

/* Pure helpers (unit-tested by the fc4-bench-rules selftest step). */
/* Tier from the two RT p95 times (ms; < 0 = not measured). -1 = no verdict (keep the current tier). */
int  td5_rt_bench_pick(float medium_p95, float high_p95, float budget_ms);
/* First-boot gate: 1 = run now. */
int  td5_rt_bench_boot_wanted(int knob_on, int fresh_install, int dxr, int bench_done, int tier_now,
                              int tier_auto, int cli_gfx_override, int selftest, int scripted_boot);

/* TD5RE_RT_BENCH_BOOT, default 0 (the first-boot run is off). */
int  td5_rt_bench_boot_knob(void);

/* Last result for the PERFORMANCE screen line: 1 = a stored measurement exists. */
int  td5_rt_bench_last(int *tier, float *medium_p95, float *high_p95);

#endif /* TD5_RT_BENCH_H */
