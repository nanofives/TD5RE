# Round F FC feature 1: ray tracing in free roam (RT_OLDER_GPU_PLAN step R3)

TD5RE-only. Child FC, branch `round-FC`, 2026-12-03. Measured on MARIANO-PA (RTX 5070 Ti 16 GB).

## Goal

LIGHTING MEDIUM / HIGH work in free roam: the streamed city tiles are in the ray-traced scene, built when a tile
comes into range, released when it leaves, the world-origin rebase followed, with a per-frame budget and an
automatic fallback to LOW when the budget cannot be met.

## What existed (master 485b8f04)

- `td5_rt.c:243` (`td5_rt_active`): roam forced LOW unless `TD5RE_RT_ROAM=1` (round UA).
- The RT world feed walks MODELS.DAT (`rt_scene_update`) and the strip span table (`td5_rt_level_build`). The roam
  city is neither: its meshes are baked per tile by `td5_roam_render.c` (`RRTile.mesh[]` road/ground/skirt/water,
  `RRTile.smesh[]` scenery), installed / retired on the main thread, shifted by `rr_tile_shift` on a rebase.
- Baseline, `verify/rt_bench.py --row roam-traffic-smoke --env TD5RE_SELFTEST_FF=1 --env TD5RE_FRAME_CAP=0`,
  1920x1080, 12000 frames (~55 s real time):

| config | frame p50 / p99 / max ms | GPU RT mean (p50 / p99) ms | VRAM local peak |
|---|---|---|---|
| LOW (master default in roam) | 4.40 / 5.61 / 38.0 | 0 | 139 MB |
| HIGH, `TD5RE_RT_ROAM=1` (TLAS = cars only) | 4.56 / 5.85 / 39.2 | 1.11 (1.14 / 1.45) | 520 MB |

The 38-39 ms frame is in every config at the same point of the drive (~15 s in): a roam stream frame
(`roam_stream.txt` frame_worst 36.35 ms in LOW), not RT.

## Design (as built)

- `td5_roam_render.c/.h` (hook only): read-only accessors `td5_roam_render_rt_count/_tile/_shift/_pages` and an
  install serial per tile (`RRTile.rt_serial`, seeded per session) so a replaced tile is a new tile.
- `td5_rt.c` "FREE ROAM feed": every resident tile within `TD5RE_RT_ROAM_RADIUS_M` (700) of a player car or the
  pane 0 camera becomes BLAS, nearest first, `TD5RE_RT_ROAM_FEED_VERTS` (160000) per frame, at least one tile a
  frame; released when it leaves the radius + 150 m, is dropped by the stream, or is replaced. Two layers per tile
  (road / ground / water, scenery), split at the u16 limit, triangles grouped by (page, material) so a tile is a few
  dozen geometry ranges. Vertices tile-local (anchor = tile sphere centre at feed time); the instance carries
  `anchor + (shift now - shift at feed)`, so a rebase moves instances only. Billboards (tag 1) are static crossed
  cutout quads as on the race tracks; tag 2 (additive), opcode 4, offset-pointer commands and translucent / additive
  pages are left out. The strip / MODELS feed is skipped in roam (they belong to the host level, not drawn).
- Materials: the roam water page is forced to `TD5_MAT_WATER`, the road pages to `TD5_MAT_WETROAD`
  (`td5_material_force_page_class`, HIGH-only like the texel classifier; `TD5RE_RT_ROAM_MATERIALS=0` = off).
- TLAS: rebuilt every frame as on the tracks (no refit needed: ~0.05 ms).
- Fallback to LOW for the rest of the session, logged once (`free roam RT FALLBACK ...`): a BLAS allocation failed,
  local VRAM over `TD5RE_RT_ROAM_VRAM_PCT` (92) % of the OS budget, or the feed over `TD5RE_RT_ROAM_FEED_MS_MAX`
  (16) ms of CPU in 3 frames. Cleared at the next race init.
- Knobs: `TD5RE_RT_ROAM` (1; 0 = round UA's LOW in roam), `TD5RE_RT_ROAM_GROUND_CAST` (1; 0 = road / ground
  layer receives only), plus the ones above. No save / wire format change. No new dispatch, root signature or
  resource transition: the feed uses the mesh / BLAS / TLAS calls the race tracks use.
- Also: `TD5RE_D3D_DEBUG=1` now says in `log/d3d12_debug.log` when the D3D12 debug layer is not installed
  (it ran with no validation, silently); `TD5RE_FRAMEDUMP_TICKS=a,b,c` dumps one frame per listed sim tick.

## Results

| config (same bench) | frame p50 / p99 / max ms | GPU RT mean (p50 / p95 / p99) ms | VRAM local peak |
|---|---|---|---|
| HIGH, city tiles fed | 4.81 / 6.53 / 38.6 | 1.81 (1.60 / 2.94 / 3.25) | 552 MB |
| MEDIUM, city tiles fed | 4.65 / 6.08 / 37.1 | 0.37 (0.31 / 1.11 / 1.53) | 552 MB |

- Feed CPU: worst frame 1.2-4.2 ms, mean 0.8-1.0 ms on frames that feed (one ~25-40k-vertex tile a frame).
  BLAS build GPU (`rt.blas`) max 2.2 ms. No frame over 33 ms other than the pre-existing stream frame above.
- Steady state: 30-35 tiles, 60-70 BLAS, ~0.9 M vertices / 0.4 M triangles, RT pools 21 MB VB + 2 MB IB;
  VRAM +32 MB over the cars-only TLAS at 1080p. Bounded by the radius (tiles in range), not by distance driven.
- Sim untouched: fc1 final tick hash identical with RT on, RT off (`TD5RE_RT_ROAM=0`) and after a fallback.
- Frames (`verify/out/fc/`): debug overlay (`TD5RE_RT_DEBUGVIEW=1`) after a forced rebase lines up with the raster;
  cars-only vs city: 17-42 % of pixels change (GI, shadows, reflections); with GI and reflections off the city
  shadows facades and the building bases, the sunlit road stays clean (no acne).

## Rows

`fc1-roam-rt` (new, `.fc_check=1`): 45 s real-time roam tour with traffic, RT forced, a rebase every tile plus one
forced at race tick 300. PASS 3/3, identical tick hash; also PASS after `race-r2-stress-max`. Controls:
`TD5RE_RT_ROAM=0` FAIL, `TD5RE_RT_ROAM_FEED_MS_MAX=0` FAIL (fallback fires). Existing RT rows (u1-rt-options,
rt-sydney, v4-tunnel-no-shadow-rt, yi3-rt-warmup) PASS 3/3 with identical hashes.

## Out of scope / open

- The car body darkens under GI in HIGH (its own GI rays hit it: cars are instance mask 0xFE, GI traces 0xFF).
  Same on the race tracks; not changed here.
- The roam sky classifies OVERCAST, so sun shadows are soft and capped at 0.5 by design.
- A frame-time trigger for the fallback is not built: wall-clock frame time is unreliable for an occluded or
  minimised window (13 fps throttle). Question for Mariano below.
- The D3D12 debug layer is not installed on MARIANO-PA (`d3d12SDKLayers.dll` missing), so the debug-layer run was
  not possible. This feature adds no new dispatch / root signature / transition; features 2 and 6 will.
