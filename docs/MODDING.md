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

## Scripts (Lua)

A mod can run a Lua 5.4 script during races. Name it in `mod.json`:

```json
{ "id": "my_mod", "script": "race.lua", "script_scope": "race" }
```

`script_scope` is `race` (default: the script may change the race) or `cosmetic` (it may only
read the race and draw text; the race-changing calls are refused). A `race` script counts in the
multiplayer mod check; a `cosmetic` one does not. Examples: `docs/examples/mods/catchup_boost`
(race) and `docs/examples/mods/final_lap_banner` (cosmetic).

Every race the file runs once in a fresh state, then the game calls the functions it defines.
Events run at the game's 30 Hz simulation ticks, in mod load order, then car order:

| Function | When |
|---|---|
| `on_race_start()` | at GO |
| `on_lap(slot, lap)` | a car starts lap 2, 3, ... of a circuit race |
| `on_checkpoint(slot, n)` | a car passes checkpoint n of a point-to-point race |
| `on_position(slot, old, new)` | a car's place changes (1 = first) |
| `on_finish(slot, place, ticks)` | a car finishes |
| `on_collision(a, b, impact)` | car a hits car b (b >= 6 is traffic, impact = force), or a wall (b = -1, impact = km/h) |
| `on_input(slot, action, pressed)` | a human presses or releases `horn`, `handbrake`, `gear_up`, `gear_down` |
| `on_timer(id)` | a timer set with `timer(id, ticks)` runs out |
| `on_tick(t)` | every 6 ticks (t = ticks since GO) |

Read: `tick()`, `laps()` (0 on point-to-point), `track()`, `reverse()`, `game_type()`, `racers()`,
`player([screen])`, and per car slot: `place`, `lap`, `speed` (km/h), `span`, `is_player`, `is_ai`,
`car` (car number), `finished`.

Change the race (`race` scope only, clamped, written to the log):
- `boost(slot, pct, ticks)`: drive force 50..150 % for up to 300 ticks (10 s)
- `grip(slot, pct, ticks)`: tyre grip 50..150 % for up to 300 ticks
- `ai_aggression(slot, level)`: -2..2, how hard an AI car pushes
- `add_time(slot, ms)`: checkpoint-timer races, -30 000..30 000 ms
- `end_race()`: same as END RACE NOW in the pause menu

Any scope: `timer(id, ticks)`, `hud_text(text [, ticks])`, `log(...)` / `print(...)` (to
`log/engine.log`, 40 lines per race), `math.random` (the same numbers on every PC in a race).

What a script cannot do: open files, use the network, read the clock, load code (`load`,
`require`, `dofile` and bytecode are gone), use `io`, `os`, `debug`, `coroutine`, `collectgarbage`,
`string.dump`, or `__gc` metamethods. Limits: 2 MB of memory per mod, 20 000 Lua instructions per
event tick (200 000 for the first run of the file), pattern functions on strings up to 4096 bytes
with at most 2 repetitions (`*`, `+`, `-`, `?`). A script that breaks a limit or raises an error
is switched off for the rest of the session; the race goes on and the MODS screen shows why.
`TD5RE_SCRIPTS=0` starts the game with every script off.

## Load order and conflicts

1. Mods listed in `modlist.ini` `Order=` come first, in that order (the MODS screen writes it).
2. New mods follow, sorted by `priority`, then by `id`.
3. `load_after` moves a mod after the ids it names, even when the MODS screen put it earlier
   (the screen then says "STILL LOADS AFTER (ITS LOAD_AFTER RULE): <id>").
   Hints that form a cycle are logged and those mods keep their place.

The LAST mod in the order wins a file, and every mod wins over the base game. Each conflict is
written to `log/engine.log` (`mods: conflict re/assets/...`) and the MODS screen shows how many
of a mod's files a later mod overrides.

Three files merge instead of replacing:
- `levels/custom_tracks.json` and the manifest `tracks`: every mod's tracks are added; a later
  entry with the same `slot` replaces the earlier one.
- `frontend/lang/<language>.txt`: each line adds or replaces one string. Ship only the lines you
  change. `frontend/lang/en.txt` rewords the English text (`OPTIONS=SETTINGS`); the game itself
  ships no en.txt, so without a mod English is unchanged.
- `balance`: every enabled mod's entries apply in load order, after the game's own corrections.

## Safety rules

A mod that breaks a rule is turned off with a message (MODS screen, `log/engine.log`). The game
still starts.
- No path may leave the mod folder: no `..`, no drive letter, no leading slash, no `:`.
- No links or junctions anywhere inside a mod.
- Limits: `mod.json` 64 KB, 4096 files, 512 MB per mod, 64 MB per file, 64 mods.
- A mod script runs sandboxed (see Scripts above): no files, no network, no clock.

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
