# Modding TD5RE

A mod is one folder. Drop it into `mods/` next to `td5re.exe` (or `td5re_release.exe`) and start
the game. OPTIONS > MODS lists every mod found, turns them on and off and sets their order.
Changes made there apply on the next start.

Two working examples: `docs/examples/mods/viper_gold_hubs` (texture replacement) and
`docs/examples/mods/example_car_pack` (a custom car plus a balance table).

## Folder layout

```
mods/
  modlist.ini                 written by the MODS screen (order, which mods are off)
  my_mod/
    mod.json                  the manifest (required)
    assets/                   mirrors re/assets/ : every file here replaces the game's file
      cars/vip/carhub0.png      replaces re/assets/cars/vip/carhub0.png
      cars/custom_my_gt/...     a NEW car (folder name custom_<name>, needs himodel.bin)
      levels/level040/...       a track's files
      levels/custom_tracks.json tracks this mod adds (merged, see below)
      frontend/lang/es_AR.txt   translated strings (merged per line, see below)
      sound/...  frontend/...  static/...
```

The path under `assets/` is the path under `re/assets/`, any letter case.

## mod.json

```json
{
  "format": 1,
  "id": "my_mod",
  "name": "MY MOD",
  "version": "1.0",
  "author": "you",
  "description": "One line for the MODS screen.",
  "priority": 0,
  "load_after": ["other_mod"],
  "provides": ["textures", "cars"],
  "balance": [ { "car": "vip", "field": "top_speed", "value": 800 } ],
  "tracks":  [ { "slot": 70, "level": 70, "name": "MY TRACK", "circuit": true } ]
}
```

| Key | Required | Meaning |
|---|---|---|
| `format` | no (1) | manifest version; this game reads 1 |
| `id` | yes | `a-z 0-9 _ -`, 1 to 48 characters, unique |
| `name`, `version`, `author`, `description` | no | shown on the MODS screen |
| `priority` | no (0) | -1000 to 1000. Higher loads LATER and so wins a shared file |
| `load_after` | no | ids this mod must load after (a hint; ignored when that mod is absent) |
| `assets` | no (`assets`) | the content folder, relative to the mod folder |
| `provides` | no | tags for the MODS screen only |
| `balance` | no | car physics changes: `car` = the car code (`vip`, `custom_my_gt`), `field` (or a raw `offset`), `value` |
| `tracks` | no | entries in the `custom_tracks.json` format: `slot`, `level`, `name`, `circuit`, `start_span`, `finish_span`, `sky_pitch`, `tga` |

Balance fields: `top_speed`, `drive_torque`, `brake_force`, `aero`, `collision_mass` (inverse:
higher is lighter), `lateral_slip`, `front_weight`, `rear_weight`, `drivetrain` (1 RWD, 2 FWD,
3 AWD), `vehicle_inertia`.

## Load order and conflicts

1. Mods listed in `modlist.ini` `Order=` come first, in that order (the MODS screen writes it).
2. New mods follow, sorted by `priority`, then by `id`.
3. `load_after` moves a mod after the ids it names, even when the MODS screen put it earlier.
   Hints that form a cycle are logged and those mods keep their place.

The LAST mod in the order wins a file, and every mod wins over the base game. Each conflict is
written to `log/engine.log` (`mods: conflict re/assets/...`) and the MODS screen shows how many
of a mod's files a later mod overrides.

Three files merge instead of replacing:
- `levels/custom_tracks.json` and the manifest `tracks`: every mod's tracks are added; a later
  entry with the same `slot` replaces the earlier one.
- `frontend/lang/<language>.txt`: each line adds or replaces one string. Ship only the lines you
  change. English strings cannot be changed.
- `balance`: every enabled mod's entries apply in load order, after the game's own corrections.

## Safety rules

A mod that breaks a rule is turned off with a message (MODS screen, `log/engine.log`). The game
still starts.
- No path may leave the mod folder: no `..`, no drive letter, no leading slash, no `:`.
- No links or junctions anywhere inside a mod.
- Limits: `mod.json` 64 KB, 4096 files, 512 MB per mod, 64 MB per file, 64 mods.
- A mod cannot run code, open other files or use the network.

## Multiplayer

Peers must load the same mods that change the race. The game hashes the enabled mods' race-affecting
content in load order (`td5_mods_sim_hash`): every file that is not a picture, a sound, a font or a
string catalog, plus `balance` and `tracks`. Textures, sounds and translations do not count, so
two players with different skins can still race. A game with no race-affecting mod hashes to 0,
the same as an unmodded game.

## Updates

The LAN updater (`update.bat`) only writes the files listed in the server manifest (`re/assets/**`
and the game's own files) and `-Prune` only deletes under `re/assets`. It never touches `mods/`.

## Turning it off

`TD5RE_MODS=0` starts the game without any mod (nothing is scanned). `TD5RE_MODS_DIR=<folder>`
reads mods from another folder.
