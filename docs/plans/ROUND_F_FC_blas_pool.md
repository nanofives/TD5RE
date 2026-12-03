# Round F FC feature 3: BLAS pool (RT_OLDER_GPU_PLAN step R4)

TD5RE-only. Child FC, branch `round-FC`, 2026-12-03. Measured on MARIANO-PA (RTX 5070 Ti 16 GB).

## Goal

Reuse acceleration-structure memory between races and between roam tiles: fewer driver allocations while loading
and while tiles stream, no new GPU work.

## Debug-layer scope (the D3D12 debug layer is not installed on this PC)

Built: placement only. Same resource states as before (BLAS memory created in RAYTRACING_ACCELERATION_STRUCTURE
with ALLOW_UNORDERED_ACCESS, staging in UPLOAD / GENERIC_READ), no new state transition, no new DispatchRays, no new
root signature. The post-build UAV barrier names the chunk instead of the per-BLAS buffer (a UAV barrier, not a
transition). Left for the debug layer: BLAS compaction (needs a postbuild-info query + a copy pass), refit of roam
tiles instead of rebuild (new build flags), and a GPU-side defragmentation copy.

## What existed (master d66ad119)

`d3d12_dxr.c`: every BLAS = one committed DEFAULT buffer (`dxr_build_pending`), every mesh upload = one committed
UPLOAD buffer (`Backend_RTMeshCreate`), both released through `d3d12_priv_retire`. A new race released all of them
and created them again; the roam feed created and released one pair per chunk as tiles came and went.

Baseline, 5 RT races in a row (rows `fc3-pool-1..5`: tracks 0, 2, 6, 8, 26, 5 s each), `TD5RE_RT_BLAS_POOL=0`,
two launches:

| race | committed BLAS + uploads | their CPU ms | RT warmup ms | load ms (report) | VRAM local |
|---|---|---|---|---|---|
| 1 | 156 + 158 | 56-69 | 54-60 | 1113-1216 | 375 MB |
| 2 | 143 + 145 | 57-84 | 42-47 | 905-949 | 375 MB |
| 3 | 139 + 140 | 42-44 | 56 | 855-864 | 374 MB |
| 4 | 143 + 145 | 55-68 | 51-62 | 915-969 | 376 MB |
| 5 | 116 + 117 | 33-39 | 48-57 | 860-886 | 380 MB |

Roam drive (fc1, RT radius 250 m so tiles leave): 67 + 67 committed creations, 42 ms CPU; feed mean 0.86 ms /
max 1.6 ms per feeding frame.

## Design (as built)

Two arenas of chunks living for the device's lifetime (`d3d12_dxr.c`, "BLAS + staging POOLS"): BLAS chunks of
16 MB (up to 32), staging chunks of 16 MB (up to 8, persistently mapped). First-fit sub-allocation with the
existing range allocator (BLAS at 256-byte alignment). A freed range is reusable once the GPU has passed the
fence of the frame that freed it (`d3d12_priv_fence`, same rule as `d3d12_priv_retire`). A request bigger than a
chunk, or all chunks full, falls back to the old committed resource. Released at device shutdown / device lost.
Counters: `Backend_RTAllocStats` (`td5_plat_rt_alloc_stats`). Knob `TD5RE_RT_BLAS_POOL` (1; 0 = old path).
No save / wire / sim change.

## Results (same rows, `TD5RE_RT_BLAS_POOL=1`, two launches)

| race | committed | pool placements | RT warmup ms | load ms | VRAM local |
|---|---|---|---|---|---|
| 1 | 0 + 0 | 156 + 158 (1 + 1 chunk created) | 27-28 | 1051-1165 | 387 MB |
| 2 | 0 + 0 | 143 + 145 | 21-38 | 870-886 | 387 MB |
| 3 | 0 + 0 | 139 + 140 | 25-26 | 802-805 | 388 MB |
| 4 | 0 + 0 | 143 + 145 | 19-174 (one outlier) | 875-1061 | 388 MB |
| 5 | 0 + 0 | 116 + 117 | 20-22 | 816-838 | 393 MB |

- CPU spent allocating per race: 33-84 ms before, 0.0-0.4 ms after (6 ms on race 1, the two chunks).
- RT warmup on the loading screen: 42-62 ms before, 19-38 ms after (one 174 ms outlier on Sydney, race 4 of
  launch a; the next launch had 19 ms).
- Load ms: 30-80 ms shorter on races 2-5, within launch-to-launch noise on race 1.
- VRAM: +12-13 MB (the 16 MB BLAS chunk; live BLAS is 2-3 MB on these tracks, 18 MB in roam with 2 chunks).
- Roam drive: 0 committed creations (67 + 67 placements), feed mean 0.86 -> 0.22 ms, max 1.6 -> 0.6 ms per
  feeding frame. Wall-clock frame spikes on the drive: no difference measured (34 vs 33 frames over 2x p50).
- Same tick hashes with the pool on and off; frames identical by eye (pixel differences follow the sub-tick
  render moment: the RPM readout differs by 1 between the two dumps).

## Rows

`fc3-pool-1..5` (new, `.fc_check=3`): PASS = RT ran the whole race and, pool on, 0 committed creations. PASS 3/3,
identical hashes; also after `race-r2-stress-max`. Control `TD5RE_RT_BLAS_POOL=0`: FAIL
(committed creations > 0). fc1 and the four RT rows PASS 3/3.
