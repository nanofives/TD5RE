# Round I IC item 9: `tg_world_occ_near` blind spot

## The defect
`tg_world_occ_near(x, z, r, bits)` (td5_tg_world.c) reads a 1500-unit occupancy cell only when the cell's CENTRE lies
within `r`. Under r ~ 1061 (half a cell's diagonal) a point can read no cell at all, its own included. Fraction of
points whose own cell is read (Monte Carlo, 200 000 points): r=150 3%, r=300 13%, r=500 35%, r=700 68%, r=800 86%,
r=950 98%, r>=1100 100%.

## The knob (default 0, the orchestrator decides)
`TD5RE_TG_OCC_NEAR_CELLS`: 0 = the old read (bytes unchanged), 1 = the old read plus the cell the point lies in
(changes only radii under ~1061, that is the blind spot and nothing else), 2 = every cell any part of which lies within
`r` (also widens large radii by up to half a cell's diagonal). DEV `TD5RE_TG_OCC_NEAR_STATS=1` logs a per-call-site
census at the end of each build: `[OCC NEAR STATS] file:line radius .. calls .. hits old .. own .. touch ..`.

## Every caller, 20 synthetic seeds (99991, 2019, 36, 3, 12, 2039, 2007, 1, 2, 4..11, 13..15)

| Call site | Radius | What it asks | Calls | Hits old | +own (mode 1) | +touch (mode 2) |
|---|---|---|---|---|---|---|
| td5_tg_network.c:211 | 500 (TG_NET_MARGIN) | a street march stops at road / drivable paint | 8 811 | 11 | +18 | +48 |
| td5_tg_network.c:201 | 950..6200 (half + 200) | another street near the kerb | 11 749 | 61 | 0 | +72 |
| td5_tg_network.c:346 | 2000 | back street clear of tarmac | 462 | 73 | 0 | +83 |
| td5_tg_network.c:457 | 1700 | rejoin leg crosses a street | 9 | 0 | 0 | 0 |
| td5_tg_network.c:474/475 | 2000 | loop leg clear | 223 | 0 | 0 | +1 |
| td5_tg_network.c:569 | 1999..5000 | branch flank street | 63 255 | 0 | 0 | 0 |
| td5_tg_branch.c:501/1035 | 1250 (halfb + 500) | shortcut chord crosses a street | 71 382 | 0 | 0 | 0 |
| td5_tg_prefab.c:1033 | 150 | set piece on a road cell (already ORs `tg_world_occ(x,z)`, round F FD) | 13 629 | 0 | 0 | +20 |
| td5_trackgen.c:3641 | 2203..3598 | corridor building clear of roads | 813 | 0 | 0 | +5 |
| td5_tg_network.c:1562/1564 | 1500 (a lane) | underpass arms clear of streets | not reached in 20 seeds | | | |
| td5_tg_network.c:1974, 2199, 2723 | width/2 + 250, w + 1650, hw + 250 | GEO frontage / connector walks | not reached (geo builds only) | | | |
| td5_tg_network.c:2560 | 300 | connector stretch clear of road | not reached in 20 seeds | | | |

Only one caller with a radius under ~1061 is reached on synthetic builds and is actually blind: network.c:211 (r=500).
prefab.c:1033 (r=150) was already patched by reading the point's own cell.

## Bytes
Mode 1 changes MODELS on 2 of 20 seeds (99991, 8). Mode 2 changes 7 of 20 (99991, 3, 2039, 8, 10, 14, 15).
Seed 99991 under mode 1: two bend-continuation streets end 1200 and 600 units (2.9 m, 1.5 m) shorter, short of the
road cells they used to reach into. Seed 8: one side street is refused earlier and the later streets renumber
(+4 nodes, +3 edges).

## Not changed: the writers have the same blind spot
`tg_world_occ_disc` / `tg_world_occ_seg` mark a cell only when its centre lies within the half width of a sample
point. Simulated on 600 random 15 000-unit segments, the share of the cells a street's centreline crosses that are
left UNMARKED: half width 500: 55%, 750: 25%, 1000: 3%, 1250: 0%. A one-lane street (width 1500) leaves a quarter of
its own cells empty, so a reader can be "right" and still miss it. Fixing the writers moves every seed's bytes; it is
a separate decision.
