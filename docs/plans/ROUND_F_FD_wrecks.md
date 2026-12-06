# Round F FD: pushable wrecks

Mariano (2026-12-06, "Pushable"): a wrecked car that can't move stays where it is as a physical object that other
cars (racers and traffic) can push out of the way. No fade, no respawn. TD5RE-only.

## Before
- Traffic wreck (`g_actor_broken_down`, ticks -1): ANCHORED, velocity zeroed every tick, except a 45-tick free slide
  after an impact > 0x400. 4x lighter in V2V. Retired by round Z ZB (arm 0x100) once 10 s old, untouched and out of
  every camera's view. Traffic behind it braked and waited.
- Knocked-out racer (CAR DAMAGE health 0): FROZEN, all velocity zeroed every tick, stock V2V mass.

## Now (`TD5RE_WRECK_PUSHABLE`, default 1; 0 = the above)
- `td5_physics_wreck_slide` (td5_physics.c): a wreck is a body with locked wheels. Horizontal speed falls by
  `TD5RE_WRECK_FRICTION` (default 1100, 24.8 units/tick/tick, ~0.6 g) per tick, yaw spin by 1/6 a tick, no roll/pitch
  spin, no drive or tyre forces. V2V contacts add speed. Used for traffic wrecks (update_traffic) and knocked-out
  racers (the freeze branch, racer pose integrator still runs: wall containment and ground snap stay).
- Knocked-out racers get the wreck V2V mass (`TD5RE_WRECK_MASS_PCT`, 400) like traffic wrecks
  (`td5_physics_slot_is_wreck`).
- Traffic held behind a wreck (nearest same-lane peer 0..3 spans ahead) for `TD5RE_TRAFFIC_WRECK_CREEP` ticks
  (default 60) stops braking for it and creeps at ~1.5 m/s (throttle 0xC0): it pushes the wreck or the lane chooser
  takes it round. Not cops.
- The ZB out-of-view retire is off (`TD5RE_TRAFFIC_WRECK_RETIRE=1` turns it back on). The far-distance recycle that
  existed before ZB stays. Battle mode keeps its intangible wrecks and its age despawn.

## Rows
- `fdw1-wreck-push` (601): human parked, traffic VERY HIGH, a traffic wreck 10 spans ahead of a moving traffic car.
  PASS = a traffic car crept into it and pushed it >= 1.5 m or got past, never retired.
- `fdw2-racer-wreck-push` (602): AI slot 0, slot 1 knocked out 10 m ahead on slot 0's line. PASS = slot 1 slid
  >= 1.5 m, still knocked out, slot 0 past it.
- `fdw3-traffic-pushes-racer` (603): slot 1 knocked out 10 spans ahead of a traffic car. PASS = slid >= 1.5 m, ko.
- `zb2-wreck-retire` (403) under pushable: PASS = the wreck arm retired nothing.
- Control `TD5RE_WRECK_PUSHABLE=0`: fdw1/2/3 FAIL, zb2 PASS (old retire). 2026-12-06 on round-FD.
- DEV trace `TD5RE_FDW_TRACE=1`: every car within 3 spans of the wreck in the wreck's frame, every 5 ticks.
