/**
 * td5_script.h -- MOD SCRIPTING: sandboxed Lua 5.4 per mod, run at sim ticks (PORT-ONLY).
 *
 * Round F FF feature 2 (Mariano picked option A of docs/plans/ROUND_F_FF_scripting.md).
 * A mod names a Lua file in its manifest ("script": "race.lua"). Every race, each enabled
 * scripted mod gets a FRESH Lua state in its own 2 MB arena: the file runs once, then its
 * on_* functions are called for race events at SIM ticks (never per rendered frame), in mod
 * load order, then slot order. Contract, API and limits: docs/MODDING.md "Scripts".
 *
 * Determinism: the sim only sees integers the API clamps; scripts get a race-seeded random
 * generator, no clock, no files, no network; pointer hashing is arena-relative
 * (td5_lua_vendor.c). With no scripted mod enabled every hook below is a constant no-op, so the
 * race is tick-identical to a build without this module.
 *
 * Knob: TD5RE_SCRIPTS=0 turns the layer off (mods still load, their scripts do not run).
 */
#ifndef TD5_SCRIPT_H
#define TD5_SCRIPT_H

#include <stdint.h>

/* Race lifecycle (td5_game.c): states built at race init, closed at race release. */
void td5_script_race_begin(void);
void td5_script_race_end(void);
/* Once per RACING sim tick, after the per-car update + race order (td5_game.c). */
void td5_script_tick(void);

/* 1 while at least one script is live in this race. */
int  td5_script_active(void);

/* --- effects read by the sim (each returns the neutral value when no script set one) --- */
int32_t td5_script_drive_q8(int slot);     /* drive-force multiplier, 0x100 = none (boost) */
int32_t td5_script_grip_q8(int slot);      /* grip multiplier, 0x100 = none (grip)        */
int32_t td5_script_ai_bias_delta(int slot);/* AI throttle-bias delta, 0 = none (ai_aggression) */

/* --- event feeds from the sim --- */
void td5_script_note_collision(int slot_a, int slot_b, int32_t impact);   /* V2V, per contact */

/* --- presentation --- */
const char *td5_script_hud_text(void);     /* current hud_text line, or NULL */

#ifndef TD5RE_RELEASE
/* DEV (selftest rows): run `src` as a mod script named `id` in a scratch state with the full
 * sandbox and budget, outside a race. Returns 0 when it ran clean, 1 when it was stopped
 * (error / budget / memory); `out` gets the error or the script's return value as text. */
int  td5_script_dev_run(const char *id, const char *src, char *out, int out_n);
/* DEV: events fired so far this race, as "name:args;..." (ff-script-events). */
const char *td5_script_dev_event_log(void);
#endif

#endif /* TD5_SCRIPT_H */
