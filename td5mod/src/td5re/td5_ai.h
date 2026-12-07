/**
 * td5_ai.h -- AI routing, rubber-banding, traffic, script VM
 *
 * 4-layer AI pipeline:
 *   Layer 1: Route selection (LEFT.TRK / RIGHT.TRK)
 *   Layer 2: Target point sampling (SampleTrackTargetPoint)
 *   Layer 3: Heading delta & steering bias (UpdateActorSteeringBias)
 *   Layer 4: Track script override (AdvanceActorTrackScript, 12 opcodes)
 *
 * Original functions:
 *   0x434FE0  UpdateActorTrackBehavior (main AI tick)
 *   0x4340C0  UpdateActorSteeringBias
 *   0x4370A0  AdvanceActorTrackScript (12-opcode bytecode VM)
 *   0x434900  UpdateActorTrackOffsetBias (peer avoidance)
 *   0x4337E0  FindActorTrackOffsetPeer
 *   0x434AA0  UpdateActorRouteThresholdState (throttle/brake control)
 *   0x432D60  ComputeAIRubberBandThrottle
 *   0x432E60  InitializeRaceActorRuntime (AI config, difficulty)
 *   0x434DA0  UpdateSpecialTrafficEncounter (cop chase NPC)
 *   0x434BA0  UpdateSpecialEncounterControl
 *   0x433680  FindNearestRoutePeer (traffic peer search)
 *   0x4353B0  RecycleTrafficActorFromQueue
 *   0x435940  InitializeTrafficActorsFromQueue
 *   0x435E80  UpdateTrafficRoutePlan
 *   0x436A70  UpdateRaceActors (master dispatcher)
 */

#ifndef TD5_AI_H
#define TD5_AI_H

#include <stddef.h>
#include "td5_types.h"

/* --- Module lifecycle --- */
int  td5_ai_init(void);
void td5_ai_shutdown(void);
void td5_ai_tick(void);
/* [round Z ZE] td5_ai_tick split for the per-car order of UpdateRaceActors 0x00436A70:
 * begin (rubber band, traffic spawn, route chain), one call per slot (racer AI or traffic
 * plan), end (special encounter + police + orphan sweep). begin + every slot + end ==
 * td5_ai_tick. */
void td5_ai_tick_begin(void);
void td5_ai_tick_slot(int slot);
void td5_ai_tick_end(void);
int  td5_ai_tick_racer_count(void);   /* racer slots the AI loop covers */
int  td5_ai_tick_traffic_end(void);   /* one past the last traffic slot (0 = no traffic) */
int  td5_ai_traffic_route_chain_on(void);   /* TD5RE_TRAFFIC_ROUTE_CHAIN (default 1) */

/* Per-slot wanted/cop-chase damage state (orig gWantedDamageStateTable
 * @ 0x004bead4). Used by the smoke-spawn gate at td5_render.c that
 * mirrors orig 0x0040C79C: smoke emits only when this is 0. */
extern int16_t g_wanted_damage_state[TD5_MAX_RACER_SLOTS];
/* Per-slot cop-chase / wanted timing state (td5_ai.c), read by the HUD. */
extern int32_t g_cop_siren_warn_tick[TD5_MAX_RACER_SLOTS];
extern int32_t g_wanted_hit_tick[TD5_MAX_RACER_SLOTS];

/* Base of the actor table (orig 0x4AB108). ONE definition, in td5_ai.c; this
 * is its ONE declaration. Bound by td5_ai_bind_actor_table() and also written
 * by td5_game.c (race init) and td5_physics.c (vehicle init). [round X item 8
 * 2026-12-01] It used to be defined twice with different types (void* in
 * td5_game.c, char* in td5_ai.c) and linked only through
 * --allow-multiple-definition. */
extern char *g_actor_base;

/* Returns a pointer to the 128-byte AI physics tuning template (DAT_00473DB0
 * in TD5_d3d.exe). Shared across all AI slots in the original. Used by the
 * physics init to point AI actors' tuning_data_ptr at this instead of each
 * slot's per-car carparam.dat tuning — the original bicycle solve was built
 * around these Wf=400/Wr=400/I=180000 values and flipping to per-car tuning
 * flipped the sign of D in the bicycle-solve matrix. */
uint8_t *td5_ai_get_physics_template(void);
/* [round Y YJ item 2] Restore the AI physics template and scale it for THIS race (as
 * td5_ai_init_race_actor_runtime does, idempotent). InitRace calls it before
 * td5_physics_init_vehicle_runtime so the AI slots bind this race's template, not the
 * last race's (orig 0x00432E60 copies the pristine template per slot, then scales).
 * TD5RE_AI_TEMPLATE_BEFORE_BIND=0: the old order (A/B). */
void td5_ai_prepare_physics_template(void);

/* --- Per-actor AI update --- */
void td5_ai_update_track_behavior(int slot);

/* [AI UNSTICK] Physics calls this from the V2V collision response to tell the
 * AI that `slot` is touching `peer` this tick. The racer unstick uses a leaky
 * accumulator of these to detect a persistent car-vs-car grind. Safe no-op for
 * out-of-range slots; cheap (two field writes). */
void td5_ai_note_v2v_contact(int slot, int peer);
/* [round H HA] Physics wall hook: racer `slot` touched a rail this tick (wall tangent angle, 1 left / 2 right). */
void td5_ai_note_wall_contact(int slot, int wall_angle, int side);
/* [round H HA step 1] racer wall release: per-race counters, and the phase of one slot (0 idle, 1 peel, 2 reverse). */
void td5_ai_wall_release_stats(int *engaged, int *freed, int *gave_up, int *reverses, int *ticks);
int  td5_ai_wall_release_active(int slot);
void td5_ai_update_steering_bias(int *route_state, int32_t steer_weight);
int  td5_ai_update_route_threshold(int slot);
void td5_ai_update_track_offset_bias(int slot);
int  td5_ai_find_offset_peer(int *route_state);
void td5_ai_seed_actor_track_progress_offset(int slot);

/* --- Script VM (12 opcodes) --- */
int  td5_ai_advance_track_script(int *route_state);

/* --- Rubber-band system --- */
void td5_ai_compute_rubber_band(void);

/* Effective CATCHUP / rubber-band assist level (0 = off, 1..9 = on/softened).
 * Resolves the td5re.ini override (>=0 wins) else the persisted S05 toggle
 * value (default 1). [S06 2026-06-04 catchup restore] */
int  td5_ai_get_catchup_level(void);
/* [round G GB item 1] Netplay: hand a racer slot to the AI driver (human=0) or
 * back to its player (human=1) mid-race. Called on every peer at the same
 * lockstep round. A finished AI slot (2) stays finished when the AI takes over;
 * a player taking the car back always gets 1. Returns the old value. */
int  td5_ai_set_slot_driver(int slot, int human);

/* --- Initialization --- */
void td5_ai_bind_actor_table(void *actor_base);
void td5_ai_set_route_tables(const uint8_t *left_route, size_t left_size,
                             const uint8_t *right_route, size_t right_size);
void     td5_ai_refresh_route_state(void);
void     td5_ai_init_race_actor_runtime(void);
/* [STALE SPAN FIX 2026-10-09] Zero every actor's per-track position (span_raw,
 * span_normalized, accum, high-water, sub-lane). Called by td5_track_load_strip()
 * when a new strip replaces the old one, so nothing can index the NEW track's
 * per-span tables with the PREVIOUS track's spans during the load (the actor pool
 * is not zeroed until race-init step 11, long after the track is installed).
 * No-op before the actor table is bound. See the comment on the definition. */
void     td5_ai_invalidate_actor_track_state(void);
/* [STALE SPAN GUARD 2026-10-09] Non-zero when `span` is a real row of the route
 * table named by `handle`. For modules outside td5_ai.c that index a route table
 * directly and need the same bound td5_ai.c's internal accessor applies. */
int      td5_ai_route_span_valid(int32_t handle, int span);
/* [round Y YB] Trace read-out of the UpdateRaceActors per-actor route state:
 * out[0] = forward track component (RS[0x18]), out[1] = span progress (RS[0x19]),
 * out[2] = lateral offset bias (RS[0x09]), out[3] = route selector (RS[0x03]).
 * Returns 0 (out zeroed) when the slot has no route state. */
int      td5_ai_trace_route_fields(int slot, int32_t out[4]);
int32_t *td5_ai_get_route_state(int slot);
/* [round Y YA item 2] gActorTrackSubProgress @ 0x004AFC3C (route state +0xDC):
 * the forward fraction of the actor across its current sub-lane quad, x0x100
 * (0 at the span start, ~256 at its end), refreshed every AI tick for every
 * actor (writer RenderTrackSegmentNearActor @ 0x00433CE0). 0 for a bad slot. */
int32_t td5_ai_get_track_sub_progress(int slot);
/* TD5RE_TRACK_SUB_PROGRESS (default 1): the finish tie-break and the traffic
 * time-to-collision read gActorTrackSubProgress as the original does. 0 = old
 * port (finish: span-axis projection; traffic: sub-progress 0, own sign). */
int td5_ai_track_sub_progress_enabled(void);

/* [x64 Stage 2] RS_ROUTE_TABLE_PTR (slot 0x00) holds a small HANDLE, not a
 * pointer -- the route-state array is int32_t (it mirrors the original's DAT
 * layout, stride 0x47) and a truncated pointer breaks on x86_64. Resolve a
 * stored handle to the LEFT/RIGHT.TRK bytes with this. Returns NULL for the
 * "none" handle (0) or any out-of-range value, so existing `if (!table)`
 * guards keep working. */
const uint8_t *td5_ai_route_table(int32_t handle);

/* Opponent-AI mode ([GameOptions] AIModel, RACE OPTIONS "AI MODEL" row,
 * --AIModel=N, env TD5RE_AI_MODEL). 0 = CLASSIC (byte-faithful), 1 = SMART.
 * The DRIVER model (2) was retired in round Z (2026-12-02): its racing line
 * lives on in SMART (td5_ai_line.c); an INI or env value of 2 runs SMART. */
enum { TD5_AI_MODE_CLASSIC = 0, TD5_AI_MODE_SMART = 1 };
int  td5_ai_mode(void);
const char *td5_ai_mode_name(int mode);   /* "CLASSIC" / "SMART" */
/* A driver's personality, a pure function of (slot, difficulty tier): skill
 * 0.12..0.99, aggression 0.25..0.95, consistency 0.40..0.97, line_bias -1..+1.
 * Read by the free-roam route driver (td5_roam_ai.c). Moved from the retired
 * DRIVER model, unchanged. */
void td5_ai_persona(int slot, int tier, float *skill, float *aggression,
                    float *consistency, float *line_bias);
/* Correct an AI actor's spawn heading to match the LEFT.TRK route byte.
 * Called from td5_game.c after td5_track_compute_heading() for AI slots.
 * Prevents the recovery-script loop that keeps throttle=0 forever. */
void td5_ai_correct_spawn_heading(int slot);

/* --- Traffic --- */
void td5_ai_recycle_traffic_actor(void);
void td5_ai_init_traffic_actors(void);
void td5_ai_update_traffic_route_plan(int slot);
int  td5_ai_find_nearest_route_peer(int *route_state);
/* Bind the per-level traffic spawn queue (TRAFFIC.BUS). 4-byte records:
 * int16 span, u8 flags, u8 lane — terminated by span == -1. The pointer
 * must outlive the race; pass NULL to clear. */
void td5_ai_set_traffic_queue(const uint8_t *data, int size);

/* --- Dynamic (GTA-style) traffic spawner [PORT ENHANCEMENT 2026-06-11] ---
 * Gated by [Traffic] Dynamic + the track-select Traffic volume row.
 * Distance-driven spawn/despawn with render fade; see td5_ai.c module
 * comment. Dynamic=0 keeps the faithful queue init/recycle untouched. */
int  td5_ai_traffic_dynamic_active(void);
/* 1 when `slot` is a traffic slot currently parked (despawned). Consumers
 * (traffic physics, V2V broadphase) skip parked slots entirely. */
int  td5_ai_traffic_dynamic_parked(int slot);
/* Render/audio fade for `slot`: 0 = hidden/parked, 255 = fully visible.
 * Always 255 for racer slots or when dynamic traffic is off. */
int  td5_ai_traffic_get_draw_alpha(int slot);
/* [GHOST REPLAY 2026-07-18] Force a traffic slot's visibility from a recorded
 * draw-alpha during ghost-state replay, bypassing the spawn/fade state machine
 * (which is disabled on playback). alpha<=0 -> despawned/invisible, >0 ->
 * visible at that alpha. No-op for non-traffic slots. See td5_replay.c. */
void td5_ai_traffic_replay_force(int slot, int alpha);
/* [PER-VIEWPORT TRAFFIC] 1 when per-viewport traffic partitioning is active this
 * race (each viewport has its own independent traffic partition). [MP TIME TRIAL
 * removed 2026-07-04] The only mode that ever enabled this was split-screen TIME
 * TRIAL, so this now always returns 0 — kept only because callers still probe it. */
int  td5_ai_traffic_per_viewport_active(void);
/* Viewport that OWNS traffic `slot` (0..viewport_count-1); -1 = shared/no-gating
 * (per-viewport off, or a racer slot). Render uses this to draw each viewport
 * only its own traffic. */
int  td5_ai_traffic_slot_owner_vp(int slot);
/* 1 when a collision between `slot_a` and `slot_b` must be SUPPRESSED for
 * per-viewport isolation (a traffic car only touches its own viewport's player,
 * and cross-partition traffic-traffic pairs never collide). 0 when per-vp off. */
int  td5_ai_traffic_pair_blocked(int slot_a, int slot_b);

/* [AUTHORED LANES 2026-10-04] 1 = the track's shipped TRAFFIC.BUS really uses
 * sub-lane `lane` for this (lane_count, polarity). Permissive (1) when the knob
 * is off, when the track has no queue, or when the combination was never seen.
 * Lets the lane chooser prefer the lanes the designers authored instead of
 * treating every lane on the road as equally valid. */
int  td5_ai_traffic_lane_is_authored(int span, int lane_count, int pol, int lane);
/* [TRAFFIC OFF-ROAD 2026-10-03] Reported once per sim tick per traffic slot by the
 * segment-edge containment (td5_physics_suspension.c). `depth` is how far outside
 * the span's rail the car sits, in world units, and is only non-zero when the
 * PORT-ONLY off-segment clamp DECLINED to push it back (so nothing else is going to
 * bring it home). The traffic route plan counts consecutive reports and recovers the
 * car, which the existing stuck detector cannot do: that one needs SPAN_RAW frozen
 * AND |speed| < 0x1000, and an escaped car usually still creeps or oscillates by a
 * span. Pass depth 0 for "on road" to clear the run. */
void td5_ai_traffic_note_offroad(int slot, int depth);
/* Once-per-sim-tick driver (called from td5_ai_pre_tick). */
void td5_ai_traffic_dynamic_tick(void);
#ifndef TD5RE_RELEASE
void td5_ai_progress_watch_tick(void);   /* [round Y YE] DEV: TD5RE_PROGRESS_WATCH=1 stall lines */
#endif
/* [TRAFFIC BATTLE HWM] Racer's cumulative furthest-progress mark, or -1. */
int  td5_ai_traffic_battle_hwm(int slot);
/* Race-start seeding (called from td5_ai_init_traffic_actors). */
void td5_ai_traffic_dynamic_race_init(void);
void td5_ai_traffic_ra_arm_stats(int *spawns, int *min_racer_gap, int *min_player_dist);   /* [round F FD feature 4] */
int  td5_ai_traffic_div_wait_count(void);   /* [round F FD feature 5] waits on a one-lane oncoming side this race */
int  td5_ai_traffic_slot_polarity(int slot);   /* [round F FD feature 5] 0 down-track, 1 oncoming, -1 not traffic / wreck */

/* --- Wanted mode (cop chase game type 8) --- */
/* Award damage to a SUSPECT on cop<->suspect V2V collision.
 * Mirrors AwardWantedDamageScore @ 0x43D690. Decrements gWantedDamageStateTable
 * by 0x200 (impact<=20000) or 0x400 (impact>20000). When the suspect's state
 * reaches 0 it is arrested (its AI frozen), the arrest is credited to the
 * ramming `cop_slot` (so multi-cop chases score per-cop), and its arrest time
 * is stamped. Returns 1 when THIS hit completed the arrest, else 0 (lets the
 * caller fire the arrest force-feedback jolt for both cop and suspect).
 * Called from td5_physics.c. */
int td5_ai_wanted_cop_hit(int cop_slot, int suspect_slot, int32_t impact_mag);

/* Slot whose DAMAGE bar the HUD shows (last-rammed suspect 1..5, or -1).
 * Mirrors g_wantedDamageHudOverlayCount @ 0x004bf504. Read by td5_hud.c. */
int  td5_ai_get_wanted_overlay_slot(void);
/* Reset per-race cop-chase transient state (overlay slot -> -1). */
void td5_ai_reset_wanted_state(void);

/* --- Special encounter (cop chase) --- */
void td5_ai_update_special_encounter(void);
void td5_ai_update_encounter_control(int slot);
/* Per-slot encounter latch (g_encounter_active[slot] != 0) [CONFIRMED @ 0x00403180].
 * Original gates the player-input encounter-control branch on a per-slot field
 * at stride 0x11c, NOT on the global g_wantedModeEnabled flag. Mirroring that
 * here so the player's throttle write is not blocked for the entire Cop Chase
 * session (only while a tracked encounter is actually engaged). */
int  td5_ai_is_encounter_active(int slot);
/* [R1028 Q 2026-10-13] Unconditional race-start clear of every pull-over latch.
 * Call from InitializeRaceSession BEFORE td5_ai_init_traffic_actors(): R1026 K's
 * clear rides inside cop_state_reset(), which only runs on the dynamic-traffic
 * seeding path, so a traffic-off race never ran it. Gated by the same
 * TD5RE_ENCOUNTER_LEAK_FIX knob. */
void td5_ai_race_reset_pullover_latches(void);
#ifndef TD5RE_RELEASE
/* [R1026 K] DEV/selftest: force the pull-over latch of `slot` to 1 with NO cop behind it,
 * exactly the state a vanished / aborted pull-over leaves. */
void td5_ai_dev_plant_encounter(int slot);
#endif
/* |ACTOR_LONGITUDINAL_SPEED| (raw 24.8 fixed, td5_ai.c) at/under which a
 * pulled-over target counts as stopped and the chase scheduler releases
 * the hold (td5_ai.c: td5_ai_update_special_encounter, COP_PULLOVER phase).
 * Exported so td5_input.c's player-side coast-hold branch uses the SAME
 * "stopped" threshold instead of an independently-hardcoded value — see
 * the 2026-07-02 police-brake-deadzone fix. */
#define COP_STOP_SPEED  0x2000

/* --- Police chase rewrite (2026-06-19) — cosmetic-layer queries ---------
 * The chase logic is deterministic sim state (td5_ai.c); these are read by
 * the per-frame render/audio path. See the "Police chase rewrite" block in
 * td5_ai.c. */
/* 1 when `slot` is a cop currently chasing (or pulling over) a racer. */
int  td5_ai_cop_is_chasing(int slot);
/* [round H HH] the racer a chasing cop `slot` is after, else -1. */
int  td5_ai_cop_target(int slot);
/* [round H HH] the pursuit layer (td5_police.c): end every cop chase on racer `target` (bust / escape), and
 * make idle cop `cop` chase `target` now (a ram). force returns 1 when the chase runs. */
void td5_ai_police_end_chases(int target);
int  td5_ai_police_force_chase(int cop, int target);
/* [round H HH] police ROADBLOCK cars are dynamic traffic slots (td5_ai_traffic.c): free INACTIVE slots, put
 * one on `span` / sub-lane `lane` at world (vertex) xz facing yaw12 as a cop (returns the slot, -1 = none free),
 * fade one out again, and fade out the `n` farthest ordinary cars behind every human to make room. */
int  td5_ai_traffic_police_free_slots(void);
int  td5_ai_traffic_police_block_place(int span, int lane, int32_t wx, int32_t wz, int yaw12);
void td5_ai_traffic_police_block_release(int slot);
void td5_ai_traffic_police_make_room(int n);
int  td5_ai_traffic_police_recruit(int target, int min_spans);   /* [round H HH] a far car ahead becomes a cop */
long td5_ai_traffic_wreck_creeps(void);   /* [round F FD wrecks] creep-into-a-wreck episodes this race */
int  td5_ai_traffic_wreck_held(int slot);   /* [round F FD wrecks] ticks `slot` has been held behind a wreck */
#ifndef TD5RE_RELEASE
int  td5_ai_traffic_police_dev_plant_cop(int spans_ahead);   /* [round H HH] DEV: the `police` self-test */
int  td5_ai_traffic_dev_plant_wreck(int spans_ahead);        /* [round Y YE] DEV: the `ye1-pass-wreck` self-test */
int  td5_ai_traffic_dev_plant_wreck_at(int anchor, int spans_ahead);   /* [round Z ZB] DEV: zb2-wreck-retire */
int  td5_ai_traffic_dev_pick_mover(int lo, int hi);   /* [round F FD wrecks] DEV: fdw1-wreck-push */
void td5_ai_traffic_wreck_retire_stats(int *n, int *last_slot, int *last_age, int *last_near);   /* [round Z ZB] DEV */
#endif
/* [COP OVERHAUL 2026-06-29] Q8 (0x100 = 1.0) propulsion multiplier for a chasing
 * traffic-slot cop, applied to the throttle force in td5_physics_update_traffic
 * so the cop out-accelerates a faster suspect on straights (acceleration
 * rubber-band; the simplified traffic model has no engine/top-speed term). 1.0
 * for non-cops / idle cops / at the catch-up cap / an imminent corner.
 * Deterministic (replicated cop+target speeds) -> lockstep-safe. */
int  td5_ai_cop_chase_throttle_boost_q8(int slot);
/* [MP COP CHASE 2026-06-22] Arm a racer slot as an AI-driven cop (is_ai=0 =
 * human cop, no-op). The chase driver takes the slot over each tick. */
void td5_ai_cop_chase_setup(int cop_slot, int is_ai);
/* [GEO FREE ROAM F10] mark / unmark a roam cop slot (td5_roam_cops.c): the police mesh and the cop collision
 * rules (tough, no lift) follow g_cop_is_cop. Phase stays IDLE: the roam cop driver owns the chase, so the
 * span-based chase boost and corner test never run for it. */
void td5_ai_roam_mark_cop(int slot, int is_cop);
/* Steady strobe intensity (0..0x1000) for the cop-light glow; 0 if not chasing. */
int  td5_ai_cop_glow_intensity(int slot);
/* 1 when `slot` (racer or traffic/cop) is in the broken-down/parked state. */
int  td5_ai_actor_is_broken_down(int slot);
/* 1 when `slot` is currently being chased by a cop (read by td5_physics.c). */
int  td5_ai_actor_is_pursued(int slot);
/* 1 when `slot` is a cop car (any phase) — td5_render.c draws the police mesh. */
int  td5_ai_actor_is_cop(int slot);
/* Flag `slot` broken down for cop_smoke_ticks (called from td5_physics.c on a
 * hard traffic/cop collision). */
void td5_ai_mark_actor_broken_down(int slot);
/* Clear the broken-down/parked flag for `slot` (called by the manual reset-car
 * recovery so a knocked-out racer is no longer treated as wrecked). */
void td5_ai_clear_actor_broken_down(int slot);
/* [ROUND 1024 H] Cancel `slot`'s scripted recovery program (see td5_ai.c). */
void td5_ai_cancel_recovery_script(int slot);
/* [integ round Z] cop_state_reset() for EVERY race (race init step 0): see td5_ai.c. */
void td5_ai_race_reset_police_state(void);
/* [round Z ZB] The REVERSE-OUT command shared by the free-roam route driver's reverse-and-retry (td5_roam_ai.c)
 * and the span-AI wedge reverse (td5_physics_assists.c): full steering lock against `herr12` (the 12-bit heading
 * error, aim angle - car heading), so reversing swings the nose toward the aim; 3/4 reverse throttle, no brakes.
 * Returns the steering command written. */
int32_t td5_ai_command_reverse_out(TD5_Actor *a, int herr12);
/* Nearest chasing cop to a listener world pos (24.8), or -1 — drives the siren. */
int  td5_ai_nearest_chasing_cop(int32_t listener_x, int32_t listener_z);

/* 0x434040: Compute actor route heading delta */
uint32_t td5_compute_heading_delta(void *route_entry);

/* --- Master dispatcher --- */
void td5_ai_update_race_actors(void);

/* --- Per-frame AI setup (rubber-band + route refresh, no per-actor work) --- */
void td5_ai_pre_tick(void);

/* --- Per-actor AI dispatch (call before physics for each slot) --- */
void td5_ai_update_actor(int slot);

/* ========================================================================
 * Route State Array (per-actor, stride 0x47 dwords = 0x11C bytes)
 *
 * Base: 0x4AFB60. Offsets within each entry (dword indices):
 *   [0x00] route_table_ptr      -- pointer to LEFT.TRK or RIGHT.TRK
 *   [0x03] route_table_selector -- 0=LEFT, 1=RIGHT
 *   [0x04] default_throttle     -- copied from live throttle table each tick
 *   [0x09] track_offset_bias    -- lateral offset for peer avoidance
 *   [0x0E] left_boundary_A
 *   [0x0F] left_boundary_B
 *   [0x10] right_boundary_A
 *   [0x11] right_boundary_B
 *   [0x12] right_extent_A
 *   [0x13] right_extent_B
 *   [0x14] active_lower_bound
 *   [0x15] active_upper_bound
 *   [0x16] left_deviation
 *   [0x17] right_deviation
 *   [0x18] forward_track_component
 *   [0x19] track_progress
 *   [0x1B] script_offset_param
 *   [0x1F] encounter_tracked_handle -- -1 = none
 *   [0x22] recovery_stage
 *   [0x25] direction_polarity  -- 0=same, 1=oncoming
 *   [0x35] slot_index
 *   [0x3A] script_base_ptr
 *   [0x3B] script_ip
 *   [0x3C] script_speed_param
 *   [0x3D] script_flags
 *   [0x3E] script_field_3E
 *   [0x43] script_field_43
 *   [0x45] script_countdown
 * ======================================================================== */

/* ========================================================================
 * Actor Runtime State Array (per-actor, stride 0xE2 dwords = 0x388 bytes)
 *
 * Base: 0x4AB108 (same as actor base, recast for field access).
 *
 * Key field offsets used by AI (byte offsets from actor base):
 *   0x080: track_span_raw (short)
 *   0x082: track_span_normalized (short)
 *   0x08C: track_sub_lane_index (byte)
 *   0x1F4: euler_accum.yaw (int)
 *   0x30C: steering_command (int)
 *   0x314: longitudinal_speed (int)
 *   0x33E: encounter_steering_cmd (short)
 *   0x36D: brake_flag (byte)
 *   0x36F: throttle_state (byte)
 *   0x375: slot_index (byte)
 *   0x379: vehicle_mode (byte)
 *   0x384: special_encounter_state (int)
 * ======================================================================== */

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_ai_world_shift(int32_t sx, int32_t sz);

#endif /* TD5_AI_H */
