# EXAMPLE CAR PACK

A mod that adds one custom car, `custom_example_gt`, and tunes it with a `balance` table.

The game files of a car (mesh, textures, sounds, physics) come from the original game, so this
example ships only the text files. To make it drivable, copy every file of
`re/assets/cars/custom_preset/` EXCEPT `config.nfo` into
`assets/cars/custom_example_gt/`, then copy this folder into `mods/`.

What each part does:
- `assets/cars/custom_example_gt/` is a car folder. Any folder named `custom_<name>` with a
  `himodel.bin` becomes a new car slot after the stock cars (sorted by name, the same on every PC).
- `config.nfo` line 1 and 2 are the names the car select screen shows.
- `balance` in `mod.json` patches the car's physics at load. Field names: `top_speed`,
  `drive_torque`, `brake_force`, `aero`, `collision_mass` (inverse: higher is lighter),
  `lateral_slip`, `front_weight`, `rear_weight`, `drivetrain` (1 RWD, 2 FWD, 3 AWD),
  `vehicle_inertia`.
