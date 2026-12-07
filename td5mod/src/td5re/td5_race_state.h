/* td5_race_state.h -- narrow READ-ONLY race-state query API for leaf modules.
 *
 * [LAYERING 2026-07-06] td5_game.h is the repo's dependency magnet (32
 * includers at baseline): the full race-FSM header couples leaf modules
 * (track/asset/physics/sound/light) to the game core, so any change there
 * ripples everywhere. Most leaf modules only ever needed a handful of
 * read-only queries — this header is exactly that surface and nothing else.
 *
 * RULES:
 *   - Declarations here are a strict SUBSET of td5_game.h (implementations
 *     stay in td5_game.c; signatures must match verbatim — C tolerates the
 *     duplicate declaration when both headers meet in one TU).
 *   - READ-ONLY queries only. If a leaf module needs to MUTATE game state
 *     (see td5_ai.c's cop-chase scoring), it keeps td5_game.h until that
 *     mutation is redesigned — never add a mutator here.
 *   - New leaf modules include THIS, not td5_game.h. The structure lint
 *     (scripts/lint_structure.ps1) fails CI on any new td5_game.h includer.
 *
 * [S7 2026-07-10] td5_sound.c's one mutating call (the sky-rotation-tracker
 * advance on the cop siren) is inverted via td5_sound_take_sky_rotation_advance_request()
 * (see td5_sound.h) instead of calling into td5_game.c directly, so it could
 * drop td5_game.h for this file's read-only subset.
 */

#ifndef TD5_RACE_STATE_H
#define TD5_RACE_STATE_H

#include "td5_types.h"

/* --- Actor roster (read-only) ------------------------------------------ */
TD5_Actor *td5_game_get_actor(int slot);
int  td5_game_get_total_actor_count(void);
/* Racer slot lifecycle state (3 = inactive/empty grid slot). Also declared in
 * td5_game.h; mirrored here so read-only consumers avoid the heavy game header. */
int  td5_game_get_slot_state(int slot);
/* True when racer `slot` is an EMPTY grid slot (racer-range, lifecycle state 3:
 * no player, no AI). The single authority for keeping an opponent-less slot out
 * of every per-slot subsystem (render/lights/physics). 0 for live racers and for
 * traffic/scenery slots. See td5_game.c. */
int  td5_game_slot_is_empty_racer(int slot);
int  td5_game_get_racer_count(void);
int  td5_game_get_player_slot(int viewport);
void td5_game_request_race_exit(void);   /* [round F FC item 4] QUIT TO MENU without the menu (td5_game.c) */
int  td5_game_get_view_pan(int vp);

/* --- Mode queries ------------------------------------------------------- */
int  td5_game_is_replay_active(void);
int  td5_game_is_wanted_mode(void);
int  td5_game_is_pause_menu_active(void);
int  td5_game_resume_countdown_ticks(void);   /* [GEO FREE ROAM F6-B] resume / roam-sprint 3-2-1 ticks left */
/* [GEO FREE ROAM F7] the one roam-only MUTATOR here: slot 0 + n_ai opponents live, the rest parked.
 * No-op (0) outside a roam session. Returns the field size set. */
int  td5_game_roam_set_racer_field(int n_ai);
/* [round G GC item 3] mesh + skins of parked roam opponents below upto_slot that the session deferred; count */
int  td5_game_roam_load_deferred_cars(int upto_slot);
int  td5_game_roam_deferred_cars(void);   /* how many are still deferred */
void td5_game_roam_cop_chase(int on, int mp);   /* [round F FB item 3] the city cop chase mode switch (td5_game.c) */
int  td5_game_cop_chase_is_cop(int slot);
int  td5_game_cop_chase_is_suspect(int slot);
/* Police car by IDENTITY (roster 33-36 TD5, 46-49 TD6 cp1..cp4), not by role. */
int  td5_game_car_index_is_cop_car(int car_index);
/* Roster car index driven by `slot`, or -1 if the slot is out of range. */
int  td5_game_get_slot_car_index(int slot);
int  td5_game_get_slot_driven_car(int slot);          /* [round F FB] names only: a mid-race police-car swap counts */
void td5_game_note_slot_car_swap(int slot, int car_index);
void td5_game_clear_slot_car_swaps(void);
int  td5_game_get_cop_actor_index(void);
int  td5_game_mp_traffic_fair(void);
int  td5_game_battle_mode_active(void);
int  td5_game_drag_mp_active(void);
/* [2026-09-29] Traffic Battle wreck-scoring hook, called from the V2V collision
 * resolver. The ONE write-side entry in this otherwise read-only seam: it used
 * to live in td5_arcade.h (deleted with the power-ups module) and the collision
 * module must not gain a td5_game.h include (structure ratchet). Self-gates on
 * battle mode, so it is a no-op in every other game mode. */
void td5_game_battle_note_ram(int aggressor, int victim, int impact_mag);

/* --- Per-slot car / progress readouts (read-only) ----------------------- */
int     td5_game_get_slot_span(int slot);         /* live folded track span (progress) */
int     td5_game_get_slot_heaviness_q8(int slot); /* car heaviness Q8 (higher=heavier) */
int     td5_game_get_slot_accel(int slot);        /* power-to-weight ACCEL (higher=faster) */
int     td5_game_get_slot_progress(int slot);     /* monotonic lap*ring+span (warp detect) */
int     td5_game_get_slot_climb(int slot);        /* signed per-tick climb rate (>0 uphill) */

/* --- Race progress / results (read-only) -------------------------------- */
int     td5_game_get_player_lap(int slot);
int     td5_game_get_race_order(int pos);         /* slot index at finish position pos */
int     td5_game_slot_is_finished(int slot);      /* 1 if post_finish_metric_base != 0 */
int     td5_game_slot_finished_at_line(int slot); /* 1 ONLY on a genuine finish-line crossing (companion_2==1);
                                                   * excludes DNF timeouts + aggregator pace backfills, which
                                                   * also make slot_is_finished() true. High-score eligibility. */
int     td5_game_slot_finish_place(int slot);     /* 1-based place captured when slot finished (0 = still racing) */
int     td5_game_get_finish_position(int slot);   /* 0-based finish position (0 = 1st), -1 if not set */
int     td5_game_get_highest_position(int slot);  /* best (lowest) race_position seen this race; 0=1st, -1 if invalid */
int32_t td5_game_get_result_top_speed(int slot); /* top speed raw units */
int32_t td5_game_get_result_avg_speed(int slot); /* average speed raw units */
int     td5_game_get_victory_position(void);
int     td5_game_is_countdown_active(void);
/* [CHAOS CO-OP 2026-09-29] Checkpoint records on the active track (0 on a
 * circuit, <=5 elsewhere; synthesized from banner meshes on migrated TD6
 * tracks). td5_chaos.c sizes the "CP n/N" HUD readout with it. Also declared
 * in td5_game.h; signature identical. */
int     td5_game_get_minimap_checkpoint_count(void);

/* --- Drag-strip configuration (read-only) ------------------------------- */
int  td5_game_drag_field_size(void);
int  td5_game_drag_length_repeats(void);

/* --- [round F FF item 2] MOD SCRIPTING (td5_script.c) --------------------------
 * The race seed (scripts' random generator), and the two race-changing calls a script may
 * make. Both are clamped by the caller and logged. */
uint32_t td5_game_script_race_seed(void);
void     td5_game_script_add_time(int slot, int ticks);   /* checkpoint-timer races only */
void     td5_game_script_end_race(void);                   /* = pause menu END RACE NOW */

/* --- Traffic queries (read-only) ----------------------------------------- */
int  td5_game_get_traffic_variant(int traffic_index);

#endif /* TD5_RACE_STATE_H */
