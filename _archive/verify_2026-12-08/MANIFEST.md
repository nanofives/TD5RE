# verify_2026-12-08: stale scripts parked by round I IB (item 12)

Tracked on purpose (force-added under the gitignored `_archive/`), so the move merges. Each line: what it was, why parked.

| File | Was | Why parked |
|---|---|---|
| verify/stall160_run.ps1 | La Plata geo slot AI race (stall at span 160) | defaults to `-Track 61` + level091, the strip geo build deleted in round S |
| verify/stall160_sweep.ps1 | sweep wrapper of stall160_run | wraps the above |
| verify/stall160_report.py | judges stall160_run output | reads only that output |
| verify/player_laneassist.ps1 | round 1019 V lane-assist probe | defaults to Track 61 (gone) |
| verify/r1024g_gapcover.py | street-quad coverage of level091 MODELS.DAT | level091 only (strip geo build gone) |
| verify/roam/f9b_trace_ab.py | roam mode-off trace A/B | its control arm is track 61 with TD5RE_GEO_STRIP_BUILD (gone) |
| scripts/selftest_pristine.ps1 | selftest at pristine settings | existed for the golden traces (retired 2026-08-07, code removed round X); rows pin their own options now |
| scripts/framedump_ab.py | D3D11 vs D3D12 framedump A/B | the D3D11 backend was retired at the 2026-07-31 cutover |
| scripts/td5re_mcp/TRIAGE_LEDGER.md | 2026-07-22 triage of 303 pending rows | a snapshot; hand tests live in docs/HAND_TESTS.md |
