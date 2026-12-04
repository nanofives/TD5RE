# Round F FC feature 4: LIGHTING tier from a benchmark (RT_OLDER_GPU_PLAN step R5)

TD5RE-only. Child FC, branch `round-FC`, 2026-12-03. Measured on MARIANO-PA (RTX 5070 Ti 16 GB).

## Goal

Pick the LIGHTING tier from what this GPU measures, not from its name (round U's "GPU auto tier",
`td5_perf_rt_class_tier` in main.c), once, at a time the player expects, and never again by surprise.

## Debug-layer scope

Built: no new GPU work. The benchmark renders an ordinary race and reads the existing per-pass GPU timestamps
(the `TD5RE_RT_TIMESTAMPS=2` path: same query heap, same readback buffer, no new state, transition, dispatch or root
signature), switched on only for its measuring windows (`Backend_RTBenchWindow`). Left for the debug layer:
nothing in this feature.

## What existed (master 1cbac380)

- Boot: `td5_auto_perf_preset` (main.c) applies `td5_perf_detect_lighting_tier`: no DXR 1.1 or < 6 GB = LOW, else
  the adapter name: RTX 4070 / 5070 and up = HIGH up to 4.6 MP, the rest MEDIUM.
- PERFORMANCE > AUTO-SELECT re-runs the same name guess.
- Baseline measured with the same race now (`verify/rt_bench.py --preset HIGH --track 0`, 1920x1080): HIGH RT
  p50 5.68 / p95 7.91 ms. Round UA's 3.40 / 4.69 is stale (RT work added since). The name guess gives this card
  HIGH up to 4.6 MP, including 2542x1333 where HIGH measures 8.52 / 10.89 ms.

## Design (as built)

- `td5_rt_bench.c` (new module): a scripted race (Moscow, AI driver, 1 opponent, no traffic, tutorial off) at the
  window size. After the countdown + 60 frames: 240 frames at LIGHTING MEDIUM, switch to HIGH, 40 frames, 240
  frames at HIGH (each window also ends after 6 s on a slow GPU). Pick: HIGH if HIGH's RT p95 <= budget, else
  MEDIUM if MEDIUM's p95 <= budget, else LOW (never ULTRA). Budget `TD5RE_RT_BENCH_BUDGET_MS` = 8.5 ms (about half
  a 60 fps frame). About 10-14 s including the load. The race leaves with QUIT TO MENU (new release-available
  `td5_game_request_race_exit`), the race setup (INI fields and the frontend selections, `td5_frontend_bench_snapshot`)
  is put back, the frontend returns to the screen it came from.
- Where it runs: PERFORMANCE > AUTO-SELECT on a DXR GPU (`TD5RE_RT_BENCH_BUTTON=0` = name guess only). A
  new install keeps the name guess at first boot: the first-boot run is built but OFF by default
  (`TD5RE_RT_BENCH_BOOT=1` turns it on: once, a NEW install with no `AutoPerfChecked` at boot, at the first main
  menu, on a DXR GPU, tier still the auto one, not under a selftest, AutoRace, StartScreen or a command-line
  graphics override), the conservative default until Mariano decides. A new GPU, a driver or a resolution
  change never start it.
- Stores `[Lighting] BenchDone` (1 measured, 2 could not finish), `BenchTier`, `BenchMediumMs`, `BenchHighMs`,
  `BenchRes`, `BenchGpu`. PERFORMANCE shows "LIGHTING MEASURED: <tier> (<medium> / <high> MS)" (es_AR entry).
- A run that cannot finish keeps the previous tier. Dev knob `TD5RE_RT_BENCH_FORCE=1` runs it at the first main
  menu whatever the stored state (tests only, compiled out of RELEASE).

## Results (`verify/fc_bench_e2e.py`, real boots, RTX 5070 Ti)

| window | MEDIUM RT p50 / p95 | HIGH RT p50 / p95 | whole-frame GPU p95 M / H | pick (name guess) |
|---|---|---|---|---|
| 1280x720 | 0.37-0.38 / 1.03-1.27 | 1.63-2.42 / 2.93-3.19 | 1.3 / 3.2-3.6 | HIGH (HIGH) |
| 1920x1080 | 0.80 / 1.77 | 5.68 / 7.44 | 2.44 / 8.89 | HIGH at 8.5 ms (HIGH); MEDIUM at 7 ms |
| 2542x1333 | 1.27 / 2.13 | 8.52 / 10.89 | 3.46 / 12.35 | MEDIUM (HIGH) |

- Boot to BenchDone 9.5-14.3 s (load + countdown + two windows), then back on the main menu (frames read).
- New install with `TD5RE_RT_BENCH_BOOT=1` (then the default): runs once at the main menu. Existing install, and the second boot of that new install: not run
  ("new-install 0" in the log). Button: runs from PERFORMANCE and lands back there with the line drawn (frame read).
- The INI after a button run differs from before only by the Bench keys and Width / Height (see below).

## Rows

`fc4-bench-rules` (new 'D' step): the pick on 7 cases (both, one, none measured, boundary) and the boot gate on
10 cases (each condition alone blocks it), and that the first-boot knob defaults to off. PASS 3/3. The four RT rows, fc1 and fc3-pool-1..5 PASS 3/3 with
identical hashes. The benchmark itself never runs in a selftest (gate), so it is checked by the real-boot runner.

## Out of scope / open

- Budget 7 vs 8.5 ms and whether a first boot of a new install may start a race by itself are Mariano's calls.
- Fixed after review: any options commit wrote the live window size to `[Display] Width/Height`, so a `--Width`
  command-line override was saved. Now pinned like round Z's other overrides (main.c `s_cli_w_given`): while the
  window keeps the size the launch opened at, the persist writes the INI's own value; a window the player resized
  is saved. `cli-override-not-saved` checks it when the run has `--Width`.
- RELEASE build compiles and links; the real-boot runner used the dev build (the force knob is dev-only).
