# Round F FC feature 5: the RTX 3070 cold-cache first run (RT_OLDER_GPU_PLAN step R6)

TD5RE-only. Child FC, branch `round-FC`. PLAN ONLY (written 2026-12-03 without a launch; the baseline below is
the first thing the implementation measures).

## Goal

The first race after an install or a driver update (no driver shader cache yet) must not stall on pipeline
compiles. Round Y's warmup traces an 8x8 primary-ray grid on the loading screen and left four things: the first
dispatch of each lighting ray shader (shadow, light, reflection, AO), the G-buffer texture creation, and the cold
pipeline compile.

## What exists (read in code, not measured yet)

- DXR state object: compiled on a worker thread from the first frontend frame (round UA, `Backend_RTPrewarmAsync`),
  joined at first RT use. 177-235 ms WARM (RT_OLDER_GPU_PLAN); cold is unmeasured.
- Loading-screen warmup `Backend_RTWarmupBegin` (d3d12_dxr.c ~:2281): masks (`dxr_ensure_masks`), the three
  composite PSOs and the a-trous denoise PSOs are created there already.
- NOT warmed: the half-res upsample PSOs (`dxr_ensure_upsample_psos`, first used at LIGHTING MEDIUM's first frame);
  the graphics PSOs, built on first draw (`d3d12_forensic` "PSO built MID-FRAME", 13-15 compiles per run, ~3-5 ms
  WARM); the G-buffer texture (`d3d12_backend.c` ~:4163, created at first use / resize); the first DispatchRays of
  rgen_shadow / rgen_light / rgen_refl / rgen_ao (only rgen_smoke + the primary-ray grid run on the loading screen).

## Measuring cold on this PC without wiping the driver's cache

[UNCERTAIN] The exact mechanism, to verify first on this PC (RTX 5070 Ti, driver as installed):
1. `ID3D12Device9::CreateShaderCacheSession` with a private, empty directory and `D3D12_SHADER_CACHE_MODE_DISK`
   (an application-owned cache: whether NVIDIA routes PSO / state-object compiles through it is what must be
   checked, by its file growth and by the compile times), or
2. `ID3D12ShaderCacheControl::SetDeleteOnDestroy` / `ClearCache` on an app-scoped session only. Disabling the
   driver cache device-wide (`D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE`) needs Windows developer mode and affects
   only this process; it is an option if 1 does not work, never a global wipe.
If neither gives a cold compile here, the cold numbers stay "to confirm on the 3070 by hand" and the plan ships
only the reordering below, measured warm.

Baseline to record first (dev build, Moscow, 1920x1080 and 2560x1440, rt_bench + TD5RE_RT_TIMESTAMPS=2): process
start -> first race frame, state-object compile ms, PSO compile count / total / max and how many mid-frame, the
first 60 race frame times, warm vs private-cold.

## Parts and the debug-layer rule

| Part | What | New DispatchRays / root signature / transition? | When |
|---|---|---|---|
| A | Create the upsample PSOs in the loading warmup with the other compute PSOs | no (PSO creation on the existing denoise root signature) | this feature |
| B | Graphics PSO prewarm: create the race's known PSO variants (the 13-15 logged mid-frame) on the frontend worker thread, same descs | no (PSO creation only) | this feature |
| C | `ID3D12PipelineLibrary` (or a shader cache session) for the graphics + compute PSOs, stored next to td5re.ini, keyed by driver version + exe hash, rebuilt on mismatch | no (creation only; no resource state) | this feature, if A+B leave a measurable cold cost |
| D | Create the G-buffer texture at the loading warmup at the race size | [UNCERTAIN] creation only, same initial state as today; any state mismatch with the backend's tracking would be a transition: checked in code before doing it, else parked | this feature if confirmed |
| E | Dispatch rgen_shadow / rgen_light / rgen_refl / rgen_ao once on an 8x8 grid on the loading screen | YES: new DispatchRays | PARKED for the debug layer (Graphics Tools) |
| F | DXR state object into a cache | state objects cannot go in a pipeline library; only via a shader cache session (C's check) | with C |

## Rows / checks planned

- `fc5-warm-psos` (selftest, RT row): PASS = 0 PSO compiles mid-frame during the race (the forensic counter) and
  the upsample PSOs exist before the first race frame. Control: the knob that turns the prewarm off (FAIL).
- Real-boot runner (verify/fc_bench_e2e.py pattern): first-race frame times warm vs private-cold.
- The 4 RT rows, fc1, fc3-pool-1..5, fc4-bench-rules keep passing, 3 runs, identical hashes.

## Out of scope

- E (new dispatches) until the debug layer is installed.
- The 3070 itself: the cold numbers there are for a human (Mariano's downstairs PC): first launch after a driver
  update, LIGHTING MEDIUM and HIGH, time to the first race frame and whether the first seconds stutter.

## As built (2026-12-03)

- **Cold measurement on this PC: not possible.** `TD5RE_D3D_SHADER_CACHE_OFF=1` (new, dev) asks D3D12 to bypass
  the driver's caches for the process (`ID3D12Device9::ShaderCacheControl`, DISABLE, no CLEAR); Windows refuses it
  without developer mode (`hr=0x887A002D`, logged in `log/d3d12_init.log`). Developer mode is off on MARIANO-PA
  and is a system setting, so every number below is WARM. With developer mode on, the same knob gives the cold
  run. C (pipeline library / cache session) was not built: without a cold number there is nothing to justify it.
- **A** upsample PSOs and **D** the G-buffer texture are created in `Backend_RTWarmupBegin` (same calls, same
  desc and initial state; `Backend_SetGBufferEnabled` does its usual first-frame transition).
  `TD5RE_RT_COLD_PREWARM=0` = old.
- **B** draw-PSO prewarm: `Backend_PsoPrewarm` builds a captured key list (`d3d12_pso_prewarm_keys.h`, 21 keys,
  `TD5RE_PSO_KEYS_DUMP` to regenerate) at the end of the race load, every tier; custom (UI) shader ids only when
  that slot holds a shader. The four FX pixel shaders are now created at race load in a fixed order
  (`td5_plat_fx_prewarm`), so their pipelines can be prewarmed and their ids no longer depend on which effect
  is drawn first. `TD5RE_PSO_PREWARM=0` = old. Cost: 13 PSOs in 2 ms on the loading screen (warm).
- **E** (first dispatch of each lighting ray shader) stays parked for the debug layer.

| warm, Moscow, LIGHTING MEDIUM, 1920x1080 | before | after |
|---|---|---|
| pipelines built after the loading screen (fc5) | 10 | 0 |
| mid-frame PSO builds, whole process | 12 (3.1 ms) | 3 (frontend, 1.1 ms) |
| first race frame / second | 12.4 / 9.0 ms | 8.1 / 8.5 ms |
| process start -> first race frame | 1569 ms | 1498 ms |

Rows: `fc5-warm-psos` PASS 3/3 (0 pipelines after the loading screen), control
`TD5RE_PSO_PREWARM=0 TD5RE_RT_COLD_PREWARM=0` FAIL (10). The four RT rows, fc1, fc3-pool-1..5, fc4-bench-rules
and cli-override-not-saved PASS 3/3 with identical hashes.

To confirm on the RTX 3070 by hand (or here with developer mode on + `TD5RE_D3D_SHADER_CACHE_OFF=1`): the first
launch after a driver update, LIGHTING MEDIUM and HIGH, time to the first race frame and whether the first
seconds of the race stutter.
