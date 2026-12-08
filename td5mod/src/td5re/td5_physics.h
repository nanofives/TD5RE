/**
 * td5_physics.h -- Vehicle dynamics, suspension, collision
 *
 * Three physics tiers:
 *   Player: 4-wheel model, 5 surface probes, grip [0x38,0x50]
 *   AI:     2-axle model, 1 surface probe, grip [0x70,0xA0]
 *   Traffic: simplified 2-axle, fixed constants
 *
 * All physics uses integer fixed-point (8.8, 12.12). No float in sim loop.
 *
 * Original functions:
 *   0x404030  UpdatePlayerVehicleDynamics     (~480 lines)
 *   0x404EC0  UpdateAIVehicleDynamics         (~260 lines)
 *   0x4438F0  IntegrateVehicleFrictionForces  (~100 lines, traffic)
 *   0x406650  UpdateVehicleActor              (~170 lines, master dispatcher)
 *   0x405E80  IntegrateVehiclePoseAndContacts (~145 lines)
 *   0x4063A0  UpdateVehiclePoseFromPhysicsState (~80 lines)
 *   0x403720  RefreshVehicleWheelContactFrames (~95 lines)
 *   0x403A20  IntegrateWheelSuspensionTravel  (~75 lines)
 *   0x4057F0  UpdateVehicleSuspensionResponse (~130 lines)
 *   0x405B40  ClampVehicleAttitudeLimits      (~75 lines)
 *   0x405D70  ResetVehicleActorState          (~60 lines)
 *   0x403EB0  ApplyMissingWheelVelocityCorrection (~55 lines)
 *   0x403D90  UpdateVehicleState0fDamping     (~45 lines)
 *   0x403C80  ComputeReverseGearTorque        (~50 lines)
 *   0x42EBF0  ComputeVehicleSurfaceNormalAndGravity (~30 lines)
 *   0x42ED50  UpdateVehicleEngineSpeedSmoothed (~30 lines)
 *   0x42EDF0  UpdateEngineSpeedAccumulator    (~35 lines)
 *   0x42EEA0  ApplySteeringTorqueToWheels     (~12 lines)
 *   0x42EF10  UpdateAutomaticGearSelection    (~40 lines)
 *   0x42F010  ApplyReverseGearThrottleSign    (~5 lines)
 *   0x42F030  ComputeDriveTorqueFromGearCurve (~30 lines)
 *   0x42F140  InitializeRaceVehicleRuntime    (~170 lines)
 *   0x42F6D0  ComputeVehicleSuspensionEnvelope(~90 lines)
 *   0x4437C0  ApplyDampedSuspensionForce      (~35 lines, traffic)
 */

#ifndef TD5_PHYSICS_H
#define TD5_PHYSICS_H

#include "td5_types.h"

/* --- Module lifecycle --- */
int  td5_physics_init(void);
void td5_physics_shutdown(void);
int32_t td5_physics_dbg_get_gravity_constant(void);   /* the race's gravity, 24.8 u/t^2 (td5_physics.c) */
void td5_physics_tick(void);
/* [round Z ZE] td5_physics_tick split (begin returns the slot count, 0 = skip slots + end) for
 * the per-car order of UpdateRaceActors 0x00436A70; see td5_game.c actor_tick_interleaved. */
int  td5_physics_tick_begin(void);
void td5_physics_tick_slot(int slot);
void td5_physics_tick_end(void);
void td5_physics_paused_slot(int slot);   /* one slot of the middle-countdown engine/traffic steps */
void td5_physics_snapshot_prev_world_pos_slot(int slot);
void td5_physics_shift_prev_world_pos(int slot, int32_t dx, int32_t dy, int32_t dz);

/* Paused-branch engine-smoothing helper for countdown sub-ticks where
 * the full td5_physics_tick() is skipped by the td5_game.c gate. Mirrors
 * UpdateVehicleActor @ 0x00406881-0x00406908 (engine RPM + housekeeping
 * portion only — IntegrateVehiclePoseAndContacts intentionally omitted). */
void td5_physics_run_paused_engine_step(void);

/* Traffic-only physics for the skipped middle countdown sub-ticks. Orig runs
 * traffic motion every sub-tick incl. countdown; the port's countdown gate runs
 * the full physics tick only on the first + last 3 paused sub-ticks, so this
 * integrates traffic (slots 6..11) on the middle ones. [FIX 2026-05-26] */
void td5_physics_run_paused_traffic_step(void);

/* --- Sub-tick render interpolation ---
 * The 30 Hz sim tick is decoupled from the render loop (typically 60+ Hz under
 * VSync), so between two ticks the renderer needs a smooth pose for everything
 * anchored to an actor (camera target, HUD speedometer, shadow blob, exhaust /
 * tire smoke, audio panning). The body-mesh draw at td5_render.c:1786 uses
 * world_pos + linear_velocity * g_subTickFraction (faithful to the original
 * @ 0x40C164-0x40C1D4), but actor->render_pos itself was snap-set to
 * world_pos / 256 each tick, leaving every other consumer reading a stale
 * snapped value. That mismatch produces visible rubber-band between the car
 * body and its attached effects.
 *
 * The pattern below is the standard fixed-timestep with interpolation:
 *   1. snapshot world_pos -> prev_world_pos at the top of every sim tick
 *      (BEFORE physics integration moves world_pos)
 *   2. after the sim loop drains and g_subTickFraction is computed, lerp
 *      actor->render_pos = prev + (cur - prev) * frac, then convert /256 to
 *      float. The result is "the position 1 tick ago, advanced forward by
 *      g_subTickFraction of a tick" -- accurate during acceleration and
 *      contact response in a way velocity-extrapolation cannot be.
 *   3. seed prev_world_pos = world_pos at race init so the first interpolated
 *      frame doesn't lerp from a zeroed prev.
 */
void td5_physics_snapshot_prev_world_pos(void);
void td5_physics_seed_prev_world_pos(void);
void td5_physics_apply_render_interpolation(float subtick_fraction);
/* [round Y YK] put back the sim's render_pos X/Z the interpolation pass replaced (top of the sim loop). */
void td5_physics_restore_sim_render_pos(void);

/* --- Per-actor update (master dispatcher) --- */
void td5_physics_update_vehicle_actor(TD5_Actor *actor);

/* --- Player 4-wheel dynamics --- */
void td5_physics_update_player(TD5_Actor *actor);

/* --- AI 2-axle dynamics --- */
void td5_physics_update_ai(TD5_Actor *actor);

/* --- Traffic simplified dynamics --- */
void td5_physics_update_traffic(TD5_Actor *actor);

/* --- Integration --- */
void td5_physics_integrate_pose(TD5_Actor *actor);
void td5_physics_refresh_wheel_contacts(TD5_Actor *actor);
void td5_physics_integrate_suspension(TD5_Actor *actor, int32_t accel_x, int32_t accel_z);
void td5_physics_update_suspension_response(TD5_Actor *actor);

/* --- Attitude / Recovery --- */
void td5_physics_clamp_attitude(TD5_Actor *actor);
void td5_physics_reset_actor_state(TD5_Actor *actor);

/* --- Player stuck-car recovery (PORT ENHANCEMENT 2026-06-15, MANUAL-ONLY) ---
 * Reposition a stuck player's car a few spans back, centred on the track,
 * upright, with linear+angular velocity zeroed and heading aligned to the
 * track's forward direction at that span. `slot` is the actor slot. Safe to call
 * from the deterministic sim tick. Gated by TD5RE_STUCK_RECOVERY (default ON);
 * the number of spans back is TD5RE_RECOVERY_SPANS_BACK (default 3). Returns 1
 * if the car was repositioned, 0 if it could not be (no track / non-racer slot /
 * knob off).
 *
 * The per-tick driver below runs ONLY the MANUAL (R / SELECT) recovery for every
 * local human player (the AUTOMATIC stuck-detection was removed 2026-06-24).
 * Each manual recovery arms a per-player cooldown (TD5RE_RECOVERY_COOLDOWN_TICKS,
 * default 150 = 5 s) before another is honoured. Called from td5_physics_tick;
 * restricted to non-network play for v1. */
int  td5_physics_recover_player(int slot);
void td5_physics_update_stuck_recovery(void);
void td5_physics_update_ai_wedge(void);        /* [ROUND 1024 H] AI wedge reset (TD5RE_AI_WEDGE_RESET) */
void td5_physics_ai_wedge_reset_state(void);
void td5_physics_apply_ai_wedge_controls(void); /* [round Z ZB] reverse-out controls, every racer slot */
void td5_physics_apply_ai_wedge_controls_slot(int slot); /* [integ round Z] one slot, from td5_physics_tick_slot */
void td5_physics_ai_wedge_stats(int *attempts, int *freed, int *resets, int *freed_ticks);
int  td5_physics_ai_wedge_phase(int slot);       /* 0 idle, 1 reversing, 2 forward, 3 watching */
#ifndef TD5RE_RELEASE
int  td5_physics_ai_wedge_dev_plant(int slot, int spans_ahead);   /* [round Z ZB] DEV: zb1-wedge-reverse */
int  td5_physics_wreck_dev_plant_racer(int slot, int anchor, int spans_ahead);   /* [round F FD wrecks] DEV */
#endif
/* [TRAFFIC BATTLE ANTI-REVERSE] Snap a human who reversed past their furthest point
 * back onto the track there (battle mode only). Deterministic; called per sim tick. */
void td5_physics_battle_antireverse_tick(void);
/* [CAR BROKE DOWN 2026-07-10] 1 if racer `slot` is a human (g_race_slot_state). */
int  td5_physics_slot_is_human(int slot);
void td5_physics_missing_wheel_correction(TD5_Actor *actor);
void td5_physics_state0f_damping(TD5_Actor *actor);

/* [ROUND 1028 S] Body half-extents of a car, MODEL units, from the SAME box the
 * vehicle-vs-vehicle narrowphase tests (mesh hitbox when one is loaded, cardef
 * extents otherwise). half_len is max(front_z, -rear_z). Lets the AI measure a
 * real bumper-to-bumper gap instead of counting track spans. Returns 1 on
 * success, 0 (outputs untouched) when the actor has no car bound yet. */
int td5_physics_actor_body_extent(const TD5_Actor *act, int32_t *half_w, int32_t *half_len);

/* --- Scripted-mode recovery animation (vehicle_mode==1) ---
 * Tier 2 port (2026-05-24) — driven from UpdateVehicleActor's vehicle_mode==1
 * branch in td5_physics_update_vehicle_actor. Mirrors orig
 * 0x0042E030 / 0x00409BF0 / 0x00409D20 chain. */
void td5_physics_extract_euler_angles_from_matrix(const float *matrix,
                                                  int16_t *out_roll_yaw_pitch);
void td5_physics_refresh_scripted_vehicle_transforms(TD5_Actor *actor);
void td5_physics_integrate_scripted_motion(TD5_Actor *actor);

/* --- Engine / Transmission --- */
void td5_physics_update_engine_speed(TD5_Actor *actor);
void td5_physics_auto_gear_select(TD5_Actor *actor);
void td5_physics_auto_gear_select_no_kick(TD5_Actor *actor);
int32_t td5_physics_compute_drive_torque(TD5_Actor *actor);
void td5_physics_apply_steering_torque(TD5_Actor *actor);
void td5_physics_reverse_throttle_sign(TD5_Actor *actor);

/* --- Surface / Gravity --- */
void td5_physics_compute_surface_gravity(TD5_Actor *actor);

/* --- Initialization --- */
void td5_physics_init_vehicle_runtime(void);
void td5_physics_compute_suspension_envelope(TD5_Actor *actor, int slot);

/* --- Collision --- */
void td5_physics_set_collisions(int enabled);
int  td5_physics_get_collisions_flag(void);  /* mirror of *0x00463188 — pilot trace use */
void td5_physics_apply_collision_impulse(TD5_Actor *a, TD5_Actor *b);
void td5_physics_resolve_vehicle_contacts(void);

/* --- Acute high-speed crash feedback (PORT-ONLY, item #12) ---
 * On a genuinely high-speed PLAYER crash (impact above an acute threshold,
 * with 3D Collisions enabled), the physics scrubs extra forward speed and
 * records a per-slot crash-fx event behind TD5RE_CRASH_FX (default ON).
 * Other modules (HUD/VFX/audio) poll this every frame to fire a one-shot
 * reaction. Returns the per-slot crash sequence id (0 = no acute crash yet),
 * and fills *out_mag (last acute impact magnitude) and *out_age (sim ticks
 * since the crash; 0 = same tick). Null out-params are tolerated; an out-of-
 * range or non-racer slot returns 0. Safe to call every frame. */
uint32_t td5_physics_get_crash_fx(int slot, int32_t *out_mag, int *out_age);

/* [GENTLE FLIP-RECOVERY 2026-06-21] 1 while `slot` is a local human in the
 * gentle flip-recovery coast (vehicle_mode==1, TD5RE_RECOVERY_GENTLE on); the
 * camera uses it to hold off the (port-only) crash screen shake for the
 * recovery's duration. 0 otherwise. Safe to call every frame. */
int td5_physics_recovery_shake_suppressed(int slot);

/* --- Force-feedback signal getters (FF SIGNALS, #1) ---
 * Per-slot driving-state signals for the force-feedback layer (td5_input.c).
 * All three are refreshed once per fixed-30Hz sim tick by
 * td5_physics_update_ff_signals() (called from td5_physics_tick after the
 * per-actor integration loop) and read per render frame. Deterministic:
 * integer math over replicated/local sim state (body-frame lateral vs
 * longitudinal speed, current_gear at actor +0x36B, engine RPM at actor +0x310
 * vs redline tuning +0x72). All return 0 for out-of-range slots. */
void     td5_physics_update_ff_signals(void);
int      td5_physics_get_drift_level(int slot);   /* 0 = not drifting, else ~1..255 from lateral vs longitudinal slip */
uint32_t td5_physics_gear_change_seq(int slot);   /* increments on each gear change (current_gear at actor +0x36B), sim-tick edge-detected */
int      td5_physics_at_redline(int slot);        /* 1 if engine RPM (actor +0x310) within ~5% of redline (tuning +0x72) */

/* --- Air-time landing event (FF SIGNALS, item #5(4); PORT-ONLY) ---
 * Edge-detected once per fixed-30Hz tick by td5_physics_update_ff_signals():
 * when an actor that was meaningfully airborne (airborne_frame_counter past a
 * floor, all four wheels off the ground) regains ground contact this tick, the
 * downward vertical impact speed (|linear_velocity_y| at the landing frame) is
 * latched and a per-slot landing sequence id is bumped. The FF layer polls this
 * to fire a decaying jolt scaled by the impact. Returns the per-slot landing
 * sequence id (0 = no landing yet); fills *out_impact with the last landing's
 * vertical impact speed (raw 24.8 units, always >= 0). Null out-param tolerated;
 * out-of-range / non-racer slots return 0. Deterministic (replicated sim state).
 * Behind TD5RE_FF_LANDING (default ON); off => never records, getter stays 0. */
uint32_t td5_physics_get_landing_fx(int slot, int32_t *out_impact);

/* --- Wall collision response (FUN_00406980) ---
 * probe_x_fp8 / probe_z_fp8: probe world position in 24.8 fixed point.
 * Required to compute the lever-arm tangential offset that drives the
 * yaw alignment impulse (iVar9 in decomp). */
void td5_physics_wall_response(TD5_Actor *actor, int32_t wall_angle,
                               int32_t penetration, int side,
                               int32_t probe_x_fp8, int32_t probe_z_fp8);

/* --- Pose rebuild callback (UpdateVehiclePoseFromPhysicsState) ---
 * Rebuilds rotation matrix + render_pos + wheel contacts from current
 * euler angles and world_pos. Called after wall push or V2V impulse. */
void td5_physics_rebuild_pose(TD5_Actor *actor);

/* [TRAFFIC BATTLE 2026-06-28] V2V impact magnitude at/above which a hit on a
 * traffic car is "fatal" (TD5RE_NPC_FATAL_MAG). Shared with the battle-mode
 * scoring hook td5_game_battle_note_ram so both use one threshold. */
int32_t td5_physics_npc_fatal_mag(void);
#ifndef TD5RE_RELEASE
/* [roam F8e] DEV: the last V2V contact (seq counts impulses; heavy = scatter branch taken; pct = racer damping) */
void td5_physics_dev_last_v2v(long *seq, int *a, int *b, int32_t *mag, int *heavy, int *pct);
#endif
void td5_physics_set_paused(int paused); /* 1=countdown (RPM only), 0=full sim */
void td5_physics_set_xz_freeze(int freeze); /* 1=freeze XZ pos (countdown), 0=normal */
void td5_physics_set_race_slot_state(int slot, int is_human); /* 1=player, 0=AI */

/* Per-slot championship position (0=leader, 3=trailer). Drives the
 * rubber-banding tuning adjustments in td5_physics_init_vehicle_runtime.
 * Default 0 for all slots (no handicap). Call from the frontend/championship
 * progression code before td5_physics_init_vehicle_runtime(). */
void td5_physics_set_slot_series_position(int slot, int position);

/* Load per-car physics tuning from carparam.dat (268 bytes).
 * Must be called before td5_physics_init_vehicle_runtime(). */
void td5_physics_load_carparam(int slot, const uint8_t *data_268);

/* [round Y YJ item 2] Forget every slot's carparam rows (loaded flag, raw
 * cardef + tuning, bound copies) before a race loads its cars. The rows are
 * file statics; without this a slot the new race leaves unloaded kept the
 * previous race's car (a 10-car field's slots 6..9 became the next legacy
 * race's traffic tuning). Call once per race, before Step 5's vehicle loads.
 * TD5RE_CARPARAM_RACE_RESET=0 keeps the old carry-over (A/B only). */
void td5_physics_reset_carparam_cache(void);

/* Per-slot carparam top speed (tuning +0x74), or -1 if none loaded. Used to
 * derive a per-car traffic cruise throttle. [S06 2026-06-04] */
int  td5_physics_get_carparam_top_speed(int slot);

/* Mirror orig LoadRaceVehicleAssets @ 0x00443280 traffic loop: copy slot 0's
 * loaded cardef into the given traffic slot's s_loaded_cardef row, and mark
 * s_carparam_loaded[slot]=1 so bind_default_vehicle_tuning uses it instead of
 * the all-zero fallback. Required for traffic Y ground-lift (CDEF_S 0x86) and
 * bounding-box reads in process_traffic_route_advance. Call AFTER slot 0's
 * carparam has been loaded and BEFORE td5_physics_init_vehicle_runtime. */
void td5_physics_seed_traffic_cardef_from_player(int traffic_slot);

/* --- 12-bit angle trig utilities --- */
/* 0x40A6A0: Cos from 12-bit angle (4096 = 360 degrees), returns float */
float td5_cos_12bit(uint32_t angle);
/* 0x40A6C0: Sin from 12-bit angle (4096 = 360 degrees), returns float */
float td5_sin_12bit(uint32_t angle);

/* Per-slot near-wall flag set by V2W collision (td5_physics_collision.c),
 * read cross-module (e.g. the camera's wall-proximity easing). */
extern int16_t g_actor_near_wall[TD5_MAX_RACER_SLOTS];

/* --- Shift-quality streak -> earned manual bonus (PORT-ONLY) ---
 * [GEARBOX REWORK 2026-08-20] Driving manual pays a floor bonus
 * (TD5RE_MANUAL_BOOST_PCT, default +20% accel AND top speed); shifting well
 * earns the rest of the way up to TD5RE_MANUAL_MAX_PCT (default +50%).
 * td5_input.c scores each manual upshift with one of the verdicts below (the
 * same rev bands the HUD arrow colours use); td5_hud.c displays the result.
 * Implementation + the netplay caveat: td5_physics_assists.c. */
#define TD5_SHIFT_VERDICT_GREEN 0   /* ideal — in the green band            */
#define TD5_SHIFT_VERDICT_EARLY 1   /* short-shifted below the green band   */
#define TD5_SHIFT_VERDICT_RED   2   /* over-revved "money shift"            */

void td5_physics_shift_quality_note(int slot, int verdict);
void td5_physics_shift_quality_reset(void);
int  td5_physics_shift_quality_streak(int slot);
int  td5_physics_shift_quality_streak_len(void);
/* Effective bonus percent for `slot` (what the physics actually applies). */
int  td5_physics_shift_quality_bonus_pct(int slot);
/* Bonus percent to DISPLAY for `slot`, or -1 when there is nothing to show
 * (automatic gearbox / feature off / no such actor). HUD-facing. */
int  td5_physics_shift_quality_hud_pct(int slot);

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_physics_world_shift(int32_t sx, int32_t sz);

/* [round F FB] 1 = a despawned (parked, invisible) traffic slot that physics passes without the broadphase gate
 * skip (TD5RE_PHYS_SKIP_PARKED, default 1). The slot that gave racer `slot` its slipstream this tick, -1 none. */
int td5_physics_slot_hidden(int slot);
int td5_physics_draft_source(int slot);

/* [round F FD wrecks] PUSHABLE WRECKS (TD5RE_WRECK_PUSHABLE, default 1; see td5_physics_collision.c). slot_is_wreck:
 * a broken-down traffic car, or (pushable) a knocked-out racer. wreck_push_stats: DEV, the pushes since race start
 * (ticks a wreck slid with a car touching it) and the max distance (world units) slot `slot` slid from where it
 * became a wreck. */
int  td5_physics_wreck_pushable(void);
int  td5_physics_slot_is_wreck(int slot);
void td5_physics_wreck_push_stats(int slot, int *push_ticks, int *max_dist);
void td5_physics_wreck_reset_stats(void);

#endif /* TD5_PHYSICS_H */
