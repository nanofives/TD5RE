# verify/: reusable checks, and how to run them

Run every launch through the machine test slot:
`py -3.12 C:/Users/maria/Desktop/Proyectos/.claude/scripts/testslot/proyectos_test_slot.py <command>`.
Launch rules (windowed, no focus steal, muted, own PID only) are built into the launchers below.

Status column: **ran** = run in round I IB (2026-12-08) and worked; **read** = nothing it depends on is gone
(checked by reading its source on 2026-12-08), not run then. Everything in `verify/` that is not listed here is a
one-off measurement of a finished round (names like `r12*`, `r1029y_*`, `ga_*`, `hb_*`, `round_*`): kept as a record,
expect it to need updating before it runs. Stale scripts are parked in `_archive/verify_2026-12-08/` (see its
MANIFEST.md).

## Selftest rows and tick hashes

| Script | Status | What | Run |
|---|---|---|---|
| hc_rows.py | ran | selftest rows with extra args / env, outputs kept in verify/out/hc/<tag>_<i>/ | `py -3.12 -u -I verify/hc_rows.py --tag t --rows a,b [--n 3] [--env K=V] [--arg=--RenderScale=50] [--exe x.exe]` |
| zc_rows.py | read | run rows, print report lines | `py -3.12 -I verify/zc_rows.py --rows a,b [--env K=V]` |
| zi_run.py | read | rows in parallel lanes with tick hashes | `py -3.12 -I verify/zi_run.py run --tag T [--rows a,b]` |
| zi_alone.py | read | each row alone over lanes (through zi_run.py) | `py -3.12 -I verify/zi_alone.py --prefix TAG --rows a,b --lanes 2,3` |
| zi_rowdiff.py | read | first differing tick of one row in two tickhash.csv | `py -3.12 -I verify/zi_rowdiff.py a.csv b.csv [row]` |
| zi_logdiff.py | read | race.log of a row alone vs in sequence | `py -3.12 verify/zi_logdiff.py ALONE_DIR SEQ_DIR ROW` |
| zi_ini.py | read | set / dump / diff td5re.ini keys | `py -3.12 verify/zi_ini.py set INI SECTION KEY VALUE` |
| tick_hash_diff.py | ran (via hc_rows) | compare per-tick state hashes | `py -3.12 -I verify/tick_hash_diff.py diff a.csv b.csv` |
| hand_test_proof.py | read | run each hand-test launcher, keep its Expect frame | `py -3.12 -u verify/hand_test_proof.py [--only 1,3]` |
| net_loopback.py | read | loopback netplay harness (host + N clients); network: only when a brief allows it | `py -3.12 -I verify/net_loopback.py --row ffa-ls-clean-2p` |
| zc_smart_line.py | read | SMART racing line evidence runs + report | `py -3.12 -I verify/zc_smart_line.py run --tag base --exe <exe> ...` then `report --a base --b line` |

## Launching and frames

| Script | Status | What | Run |
|---|---|---|---|
| zd_launch.py | ran | launch td5re.exe without stealing focus, env cleared, exit code | `py -3.12 -u verify/zd_launch.py [--env K=V] [--timeout S] -- <td5re args>` |
| ib_fe_frames.py | ran | frontend framedumps per RENDER SCALE x screen, footprint of each | `py -3.12 -u -I verify/ib_fe_frames.py --tag t [--exe x.exe] [--scales 100,50] [--screens 5,12,20] [--size 1280x720]` |
| geo_tour.ps1 | read | fast free-cam tour, many poses in one launch (auto track: `-Track 60`) | `pwsh verify/geo_tour.ps1 -Tag x -Track 60 -Poses file` (knobs only through `-Extra @{...}`) |
| span_capture.py | read | drive a track over the control socket, capture span frames | `python verify/span_capture.py <outdir> [seed] [start_span] [targets]` |
| snap.ps1 | read | window screenshot helper | `pwsh verify/snap.ps1` (see its param block) |
| rt_bench.py | read | frame-time percentiles + GPU per-pass cost for one RT config | `python verify/rt_bench.py --tag t --res 1920x1080 --preset HIGH` |

## Generated (auto) track

| Script | Status | What | Run |
|---|---|---|---|
| geo_tags_identity.ps1 | read | byte-identity gate of the synthetic auto track (move re/assets/geo/SELECTED.TXT aside first) | `pwsh verify/geo_tags_identity.ps1 -Arm synthetic -NoControl` |
| geo_level_identity.py | read | sha256 + md5 of two level dirs, names the input that moved | `python verify/geo_level_identity.py <levelDir> [<other>]` |
| fd_sweep.py | read | auto-track seed sweep, audits + race per seed | `py -3.12 verify/fd_sweep.py --out <dir> --seeds 1,2,3 --tag t` |
| yf_sweep.py / yf_sweep_summary.py | read | generate seeds, copy the level files out / one row per seed | `py -3.12 verify/yf_sweep.py --out <dir> --seeds 99991`, then `py -3.12 verify/yf_sweep_summary.py <dir> [--furn]` |
| geo_lf_poses.py | read | free-cam tour poses at chosen spans of STRIP.DAT | `python verify/geo_lf_poses.py STRIP.DAT 120,131 [--top] > poses.txt` |
| ha_geo.py | read | cross-section of strip spans from strip.json | `py -3.12 -I verify/ha_geo.py <stripb.json> 684 695` |
| ra_island_audit.py | read | roundabout island holds no foreign mesh | `py -3.12 verify/ra_island_audit.py <levelDir> <race.log>` |
| ra_mouth_audit.py | read | no ground hole at roundabout mouths | `py -3.12 verify/ra_mouth_audit.py <levelDir> <race.log>` |
| sc_dirt_audit.py | read | nothing above a shortcut's dirt road | `py -3.12 verify/sc_dirt_audit.py <levelDir>` |
| sp_footprint_audit.py | read | nothing else inside a placed set piece | `py -3.12 verify/sp_footprint_audit.py <levelDir> <race.log>` |
| sp_side_audit.py | read | scenery beside each set piece, per verge | `py -3.12 verify/sp_side_audit.py <levelDir> <race.log>` |
| r1015c_prefab_audit.py | read | is a shipped set piece a closed shell | `python verify/r1015c_prefab_audit.py [--png DIR] [--only N]` |

## Free roam (verify/roam/)

| Script | Status | What | Run |
|---|---|---|---|
| roam/validate_tiles.py | read | structural check of ROAMTILE files | `python -I verify/roam/validate_tiles.py <dir>` |
| roam/audit_coverage.py | read | coverage / seam audit of the casco tiles | `python -I verify/roam/audit_coverage.py [--tiles DIR]` |
| roam/determinism.py | read | ROAMTILE determinism harness | `python -I verify/roam/determinism.py` |
| roam/graph_census.py | read | planner street graph vs road surface | `python -I verify/roam/graph_census.py [--tag NAME]` |
| roam/ground_census.py | read | ground grid vs road surface | `python -I verify/roam/ground_census.py [--tag NAME]` |
| roam/s3d_census.py | read | census of OSM Simple 3D Building tags | `python verify/roam/s3d_census.py --place la_plata_partido` |
| roam/traffic_dir.py | read | roam traffic direction vs the raw OSM ways | `python -I verify/roam/traffic_dir.py <csv> <placeDir>` |

## Small helpers

| Script | Status | What | Run |
|---|---|---|---|
| zd_pending_add.py | read | insert a row at the top of pending_to_test.csv | `py -3.12 -I verify/zd_pending_add.py "<summary>" "<detail>"` |

Not verified either way (they read generated geo levels; the strip geo build they were written for is gone, no hard
reference found): geo_offline_regen.py, r1024f_footpaths.py, r1024f_plot.py.
