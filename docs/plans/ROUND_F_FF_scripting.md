# Round F FF feature 2: SCRIPTING for mods (PLAN ONLY, waiting for Mariano's pick)

Basis: `re/analysis/modding_strategy.md` Phase 5. TD5RE-only. Nothing is vendored or built
until an option is picked. Builds on feature 1 (`td5_mods.c`, `docs/MODDING.md`).

## Goal
A mod can react to race events (start, lap, collision, position, timer, input) and change a
small, bounded part of the race, with no file or network access, deterministic under the
pinned seed (tick hash), and part of the netplay mod hash when it affects the sim.

## Options

| | A. Lua 5.4, vendored as source | B. Small purpose-built event language | C. Data-only event tables (JSON) |
|---|---|---|---|
| What a mod writes | `script.lua`: functions per event, loops, tables, local state | `script.td5s`: `on lap: if lap == 2 and place > 3 then boost(self, 110%, 5s)` (if/else, integer math, a few variables, no loops) | `mod.json` `"events": [{"on":"lap","if":{"lap":2,"place_gt":3},"do":[{"boost":110,"secs":5}]}]` |
| Code added | ~24k lines of C (Lua core + parser, no stdlib except string/table/math subset) + ~1.2k lines of binding | ~2.5 to 3.5k lines (lexer, parser, tree-walk interpreter, binding) | ~0.8 to 1.2k lines (JSON matcher + action table) |
| Exe size | +~250 KB | +~40 KB | +~15 KB |
| Licence | MIT (copyright notice must ship with the source and the release) | ours | ours |
| Power | full language: counters, state machines, custom game rules | rules with conditions and a few variables; no loops, no functions | fixed trigger -> action pairs; no state beyond a few named counters |
| Safety | needs a sandbox: drop io/os/package/debug/load/dofile/require/collectgarbage, `string.rep` capped, custom allocator with a hard cap, instruction-count hook for CPU | safe by construction: no loops means every handler ends in bounded steps | safe by construction |
| Determinism | needs care: fixed string-hash seed (`luai_makeseed` = constant, else `pairs()` order differs per run), our own RNG (no `math.random` time seed), integers only for sim values (5.4 has 64-bit ints), no wall clock, GC never observable | easy: integer-only, ordered evaluation | easy |
| Error handling | `lua_pcall` per handler; error -> script disabled, message on the MODS screen, race goes on | parse errors at load (line:col), runtime errors impossible except div by 0 (-> 0, logged) | schema errors at load |
| Who can write it | anyone who knows a bit of Lua (big ecosystem, editors, docs) | needs our own docs; new syntax to learn | anyone who can edit JSON, but awkward past a few rules |
| Maintenance | upstream Lua is stable (5.4.x bugfix releases); we own only the binding | we own a language forever (docs, error messages, edge cases) | small, but every new idea needs C |

Considered and dropped: WebAssembly (wasm3, MIT, ~20k lines): strong sandbox but modders need a
compiler toolchain. A tiny Lisp/Forth: smaller than Lua, nobody writes it.

## Events (fired on the main thread at the SIM tick, in slot order, after the per-car update)
`race_start` (GO), `race_finish(slot, place, time)`, `lap(slot, lap)`, `checkpoint(slot, index)`,
`collision(a, b, speed)` (b = -1 for a wall; V2V/V2W in `td5_physics_collision.c`),
`position_change(slot, old, new)`, `timer(id)` (scheduled N ticks ahead by the script),
`input(slot, action, pressed)` (decoded from the sim input word, so replays and netplay see it),
`tick` (optional, every N ticks, N >= 6, to keep the cost bounded).
Hooks go in `td5_game_tick` (`td5_game.c:1578`) and the existing finish / lap / checkpoint paths,
read through `td5_race_state.h` queries (never raw actor pokes).

## API surface (bounded)
Read (any time): race tick, lap count, track id, reverse, game type, per slot: place, lap,
checkpoint, speed (km/h int), span, is_player, is_ai, car code, damage %, finished.
Change (sim-affecting, clamped, logged once per race):
- `boost(slot, pct 50..150, ticks <= 300)`: top-speed / torque scale for a while
- `grip(slot, pct 50..150, ticks <= 300)`
- `ai_aggression(slot, -2..2)`
- `add_time(slot, ms)` on checkpoint-timer races, `end_race()` (force finish)
- `timer(id, ticks)`, `set_counter(name, int)` (per race, reset at race init)
Presentation only (never sim, never in the hash): `hud_text(text, ticks)`, `play_sound(name)`
(a mod's own WAV through the asset layer), `camera_shake(ticks)`.
No file, network, process, clock, or global-state access. No access to other mods' state.

## Budgets
Per tick: 20 000 VM instructions for all scripts together (Lua count hook; B/C are bounded by
construction), 2 MB memory per mod (allocator cap). Over budget: the handler is aborted, the
script is disabled for the rest of the session, message on the MODS screen. A script that changes
the sim adds its source bytes to `td5_mods_sim_hash()` (already covers non-cosmetic files: `.lua`
/ `.td5s` count). Scripts with only presentation calls still count (no static proof they stay
presentation-only), unless they declare `"script_scope": "cosmetic"`, in which case the
sim-changing calls are refused at run time.

## Determinism
Handlers run at sim ticks only, in a fixed order (mod load order, then slot order). No render-frame,
wall-clock, or worker-thread input. All values crossing into the sim are integers. Own RNG seeded
from the race seed. Per-race state reset at race init. Check: the tick hash of a row with a script
repeats 3 times; the hash with the script layer off equals master.

## Two example scripts (shown in Lua; B and C examples go in the doc of the picked option)
1. `catchup.lua` (sim): rubber band for humans.
```lua
function on_lap(slot, lap)
  if is_player(slot) and place(slot) >= 4 then boost(slot, 110, 150) hud_text("CATCH-UP BOOST", 60) end
end
```
2. `lap_banner.lua` (cosmetic): banner and sound on the last lap, fastest-lap callout.
```lua
local best = {}
function on_lap(slot, lap)
  if is_player(slot) and lap == laps() then hud_text("FINAL LAP", 90) play_sound("final_lap.wav") end
  local t = lap_time(slot, lap - 1)
  if t > 0 and (best[slot] == nil or t < best[slot]) then best[slot] = t end
end
```

## Recommendation
**A, Lua 5.4**, sandboxed as above. It is the only option that lets a mod hold real state (the
second example), the licence is MIT, the 250 KB is small next to the 9 MB exe, and the work that is
ours is the binding and the sandbox, not a language. B is the fallback if Mariano wants no
third-party code; C is enough only if mods stay at "trigger -> one effect". Effort after the pick:
A ~3 days, B ~4 days, C ~1.5 days (binding, events, budgets, rows, docs).

## Rows (after the pick)
`ff-script-events` (each event fires once with the right args), `ff-script-budget` (an endless
loop is cut, the script disabled, the race goes on), `ff-script-sandbox` (io/os/load absent),
`ff-script-determinism` (3 runs, same tick hash; layer off = master), `ff-script-error`
(runtime error -> disabled with a message).

## Out of scope
The game-mode registry (Mariano excluded it), scripts outside a race (frontend), hot reload,
a debugger.
