# Round F FD feature 4: roundabouts

## Constraint
The race road is one strip on a single progress axis; it cannot loop (AUTOTRACK_ELEMENT_CATALOG.md: "strip cannot
loop; fake as a parallel split around an island mesh"). A roundabout on the race route is therefore a SPLIT around a
round island: the road divides at the entry, each half runs round the island, they rejoin at the exit.

## Mariano's choices (2026-12-04)
1. Both halves drivable, each car chooses (a fork round an island).
2. Island radius rolled 15..100 m per roundabout, capped by the space available; speed and tapers scale with it.
3. 2-3 side arms with give-way paint; traffic may come out of them (option a: a car is placed on the ring at an arm's
   mouth, in the arm-side lane; knob for "no traffic").
4. Anywhere (country too), 0-2 per seed; country dressing where the biome has no kerb art.
5. Island: monument or trees with a kerb (monument in town, trees and grass scaled on big rings).

## What is built
- PLAN (td5_tg_branch.c): the fork ladder's ISLAND entries become `TG_FORK_ROUNDABOUT` (entry 5 first, then entry 1),
  so the walk knows each window in advance. `tg_roundabout_len` sizes the window for the ROLLED radius.
- WALK (td5_tg_road.c, `tg_walk_push_section`): inside a window the heading follows three arcs off the entry line:
  an entry arc of radius Rt bending away by phi, the ring (Rc = island radius + half a carriageway) bending back by
  2 phi, an exit arc of Rt. Rt = Rc x TAPER/100, so the tapers scale with the ring. At the window's first node
  `tg_roundabout_fit` shrinks the radius in 2 m steps while water or a bank steeper than 1 in 2 lies under either
  half; a smaller ring is centred in the planned window (log: `[ROUNDABOUT] plan N side S radius rolled X m used Y m`).
- CORRIDOR: the exact mirror of the main half across the entry line. A mirrored point is not on the main node's
  normal once the ring turns across the line, so the corridor has its own frame per row (`s_ra_frame`: centre +
  tangent). Every corridor consumer reads it through `tg_fork_corr_node` / `tg_fork_corr_centre`: strip rows, road
  mesh, network painting and the bypass edge, sidewalk, verge, route preview points. Corridor flank scenery (trees,
  buildings) is skipped on a roundabout. Far corridor rows take their own span origin (16-bit vertex offsets).
- ISLAND (`tg_ra_island_span`): a raised top between the two inner edges (biome ground page: grass, or paving in
  town), kerb faces, a pointed tip where the halves part, a flush road fill in the mouth rows. Dressing
  (TD5RE_TG_ROUNDABOUT_DRESS): monument (plinth + obelisk) on a city island up to 35 m, rings of trees otherwise.
- ARMS (`tg_net_roundabout_arms`, td5_tg_network.c): arm 0 off the main half and arm 1 off the corridor at the middle
  row (with entry and exit a four-way junction), arm 2 a quarter round when rolled. Straight out from the island
  centre, marched like a city street (water / steep / another road stop it, under 15 m = no arm), laid as a ribbon
  street (country lane outside town) before the other streets, ground conformed to it. Give-way: two dashed lines.
- RUNTIME: a 'RABT' strip trailer (only when a roundabout is built) with the rings (F, R, corridor span range) and
  the arm mouths (span, side, main span). Traffic (td5_ai_traffic.c): when an arm mouth is inside the spawn window,
  TD5RE_TRAFFIC_RA_ARM_PCT (75) % of placements put the car on that ring span in the arm-side lane; refused when a
  racer is within TD5RE_TRAFFIC_RA_ARM_CLEAR (12) spans or a player is nearer than the window's near edge.

## Knobs
TD5RE_TG_ROUNDABOUTS (0 off until accepted, -1 rolled 0..2, 1, 2), TD5RE_TG_ROUNDABOUT_R (fix the radius, m),
_R_MIN / _R_MAX (15 / 100), _TAPER (100), _DRESS (1), _ARMS (-1 rolled 2..3), _ARM_TRAFFIC (1),
TD5RE_TRAFFIC_RA_ARM_PCT (75), TD5RE_TRAFFIC_RA_ARM_CLEAR (12).

## Tests
- Seed 99991 bytes unchanged with the knob at 0 (MODELS 7C3C2B73, STRIP 41EB277E, TEXTURES 46F49DC9).
- Row fd4-roundabout-race (seed 12, full field + traffic, waits for every car): every racer finishes, both halves used
  on every ring before the finish, a car out of an arm.
- 40-seed sweep with the timer row: rings built, radii rolled / used, audits, timed-out seeds, wet spans without a deck.
- Frames: a small ring, a ~100 m ring, a country ring; driver's seat and top.

## Open
- A thin crack at the island tip on some rings (the first rung after the mouth).
