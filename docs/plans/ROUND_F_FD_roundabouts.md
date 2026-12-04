# Round F FD feature 4: roundabouts

## Constraint
The race road is one strip on a single progress axis; it cannot loop (AUTOTRACK_ELEMENT_CATALOG.md: "strip cannot
loop; fake as a parallel split around an island mesh"). A roundabout on the race route is therefore a SPLIT around a
round island: the road divides at the entry arm, each half follows a semicircle round the island, they rejoin at the
exit arm.

## Design
- A planned fork kind `TG_FORK_ROUNDABOUT` in the fork plan ladder (city / suburb biomes; count rolled per seed),
  placed like every planned fork, so the walk knows its window in advance (`tg_span_in_fork_run`).
- WALK: inside a planned roundabout window the walk does not straighten; it bends the MAIN centreline through a
  semicircle of radius `Rr` to one side (entry tangent, half circle, exit tangent on the original heading). Nothing
  downstream needs a per-span main shift: the main carriageway IS the bowed road.
- BRANCH: the corridor rides the bypass lateral model (`s_bypass_lat`): lateral `2 * bulge(k)` to the other side of
  the main nodes, so it traces the mirror semicircle. Island = the disc between the two halves.
- ISLAND: a kerbed round mesh (grass; monument/trees per choice 5), the existing island-fork divider conventions for the
  kerb, no rail across either half.
- Arms (choice 3): 2-3 scenery streets join the ring through the network's mouth table, give-way paint at the arms.
- Knobs: `TD5RE_TG_ROUNDABOUTS` (0 = off until accepted, -1 = rolled 0..2), `TD5RE_TG_ROUNDABOUT_R` (island radius),
  `TD5RE_TG_ROUNDABOUT_BOTH` (both halves drivable vs circulation side only), `TD5RE_TG_ROUNDABOUT_ARMS`.

## Play choices sent to Mariano (2026-12-04)
1 both halves drivable / circulation side only / wrong-way half with oncoming traffic; 2 island radius 15 / 30 m /
rolled; 3 side arms or none; 4 where and how many; 5 island dressing.

## Tests
99991 bytes unchanged with the knob at 0. 40-seed sweep: roundabouts built, audits (planarity, street-off-road, strip),
timed-out seeds 0, wet spans without a deck 0. Rows: a full field through a roundabout (both halves used, no stall);
frames from the driver's seat at the entry, inside the ring, and a top view.
