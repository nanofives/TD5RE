/**
 * td5_ai.c -- AI routing, rubber-banding, traffic, script VM
 *
 * Reimplementation of:
 *   0x434FE0  UpdateActorTrackBehavior
 *   0x4340C0  UpdateActorSteeringBias
 *   0x4370A0  AdvanceActorTrackScript (12-opcode bytecode VM)
 *   0x434900  UpdateActorTrackOffsetBias
 *   0x4337E0  FindActorTrackOffsetPeer
 *   0x434AA0  UpdateActorRouteThresholdState
 *   0x432D60  ComputeAIRubberBandThrottle
 *   0x432E60  InitializeRaceActorRuntime
 *   0x434DA0  UpdateSpecialTrafficEncounter
 *   0x434BA0  UpdateSpecialEncounterControl
 *   0x4353B0  RecycleTrafficActorFromQueue
 *   0x435940  InitializeTrafficActorsFromQueue
 *   0x435E80  UpdateTrafficRoutePlan
 *   0x433680  FindNearestRoutePeer
 *   0x436A70  UpdateRaceActors (master dispatcher)
 */

#include "td5_ai.h"
#include "td5_police.h"   /* [round H HH] the pursuit layer of the normal races */
#include "td5_vfx.h"        /* [round G GC item 2] td5_weather_grip_pct */
#include "td5_ai_line.h"    /* [round Z ZC] SMART racing line + line-radius corner speed */
#include "td5_bytes.h"
#include "td5_math_util.h"
#include "td5_track.h"
#include "td5_physics.h"
#include "td5_platform.h"
#include "td5_sound.h"
#include "td5_trace.h"
#include "td5_game.h"   /* td5_game_get_wanted_target_slot, td5_game_is_wanted_mode */
#include "td5_hud.h"    /* g_wanted_msg_timer/index -- chase-event HUD banner */
#include "td5_net.h"    /* td5_net_is_slot_active -- net-race slot gate */
#include "td5_save.h"   /* td5_save_get_catchup_assist — CATCHUP level (S06) */
#include "td5re.h"
#include "td5_config.h"  /* td5_env_int/float/flag_* — TD5RE_* knob helpers */
#include "td5_render.h"  /* [round Y YB] CosFixed12bit / SinFixed12bit: the original int trig LUT */
#include "td5_trackgen.h"  /* [GEO CORNERS] td5_trackgen_is_auto_slot */
#include <string.h>
#include <math.h>
#include <limits.h>
#include <stdlib.h>   /* getenv/atoi — TD6 AI steering-damping knob */

#define LOG_TAG "ai"

#include "td5_ai_internal.h"
#include "td5_roam_mode.h"   /* [GEO FREE ROAM F3-B] td5_roam_active: one-actor roam layout */
#include "td5_script.h"   /* [round F FF item 2] mod script effects / events */
#include <stdio.h>         /* [round H HA] snprintf */

int32_t *g_route_state_base;     /* 0x4AFB60 */
char    *g_actor_base = NULL;    /* 0x4AB108 -- the one definition; declared in td5_ai.h */
const uint8_t *g_route_tables[2];
size_t         g_route_table_sizes[2];

/* ------------------------------------------------------------------------
 * Route-table HANDLES (x64 Stage 2)
 *
 * RS_ROUTE_TABLE_PTR used to hold a truncated pointer to g_route_tables[N].
 * The route-state array is int32_t (it mirrors the original's DAT layout,
 * stride 0x47 dwords) so a real pointer cannot live there on x86_64. A small
 * handle can, and every peer/self comparison becomes an honest integer
 * compare instead of a compare between two truncated addresses.
 *
 * Handle 0 stays "none", so existing `!= 0` tests and `= 0` resets are
 * unchanged. Handles are 1-based over g_route_tables[].
 *
 * IMPORTANT: the handle is stored INDEPENDENTLY of RS_ROUTE_TABLE_SELECTOR
 * and they are ALLOWED TO DISAGREE. PATH 2b in ProcessActorRouteState sets
 * selector=0 while deliberately leaving the table handle UNCHANGED. Deriving
 * the table from the selector re-introduces a fixed bug (slot 0 loses
 * RIGHT.TRK, hdelta misses its trigger window, the recovery script never
 * fires) -- see the comment block at PATH 1/2a/2b below. Do not "simplify"
 * this by folding the two slots together.
 * ------------------------------------------------------------------------ */
/* ROUTE_TABLE_* handle values + ROUTE_TABLE_HANDLE() live in
 * td5_ai_internal.h so td5_ai_traffic.c shares them. */
const uint8_t *td5_ai_route_table(int32_t handle)
{
    if (handle <= ROUTE_TABLE_NONE || handle >= ROUTE_TABLE_COUNT)
        return NULL;
    return g_route_tables[handle - 1];
}

/* [round Z ZC] Opponent-AI mode + personalities (the DRIVER model's authored
 * speed feed td5_ai_route_speed_hint was removed with that model). */
int td5_ai_mode(void)
{
    /* [round Z ZC] CLASSIC or SMART. The retired DRIVER value 2 (old INIs,
     * TD5RE_AI_MODEL=2) runs SMART, silently. Env override for quick A/B. */
    int mode = g_td5.ini.ai_model;
    int ov = td5_env_int_opt("TD5RE_AI_MODEL", 0, 2, -1);
    if (ov >= 0) mode = ov;
    return (mode <= 0) ? TD5_AI_MODE_CLASSIC : TD5_AI_MODE_SMART;
}

const char *td5_ai_mode_name(int mode)
{
    return (mode == TD5_AI_MODE_CLASSIC) ? "CLASSIC" : "SMART";
}

/* Deterministic integer hash for the personalities (no runtime RNG). */
static uint32_t ai_persona_hash(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
static float ai_persona_clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void td5_ai_persona(int slot, int tier, float *skill, float *aggression,
                    float *consistency, float *line_bias)
{
    float base = (tier <= 0) ? 0.42f : (tier == 1 ? 0.63f : 0.86f);
    uint32_t h = ai_persona_hash((uint32_t)slot * 2654435761u + (uint32_t)(tier + 1) * 40503u);
    float sk = ai_persona_clamp(base + ((float)(h & 0xFFFF) / 65535.0f - 0.5f) * 0.24f, 0.12f, 0.99f);
    *skill      = sk;
    *aggression = 0.25f + (float)((h >> 16) & 0xFF) / 255.0f * 0.70f;
    /* consistency correlates with skill (aces make fewer mistakes) */
    *consistency = ai_persona_clamp(
        (0.55f + (float)((h >> 8) & 0xFF) / 255.0f * 0.40f) * 0.6f + sk * 0.4f, 0.40f, 0.97f);
    *line_bias  = ((float)((h >> 1) & 0x3FF) / 1023.0f - 0.5f) * 2.0f;
}

static int32_t  g_route_state_storage[TD5_MAX_TOTAL_ACTORS * RS_STRIDE_DWORDS];

/* Public accessor used by td5_physics.c */
int32_t *td5_ai_get_route_state(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS || !g_route_state_base)
        return NULL;
    return route_state(slot);
}

int td5_ai_trace_route_fields(int slot, int32_t out[4]) {
    int32_t *rs = td5_ai_get_route_state(slot);
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!rs) return 0;
    out[0] = rs[RS_FORWARD_TRACK_COMP];
    out[1] = rs[RS_TRACK_PROGRESS];
    out[2] = rs[RS_TRACK_OFFSET_BIAS];
    out[3] = rs[RS_ROUTE_TABLE_SELECTOR];
    return 1;
}


/* ========================================================================
 * Globals
 * ======================================================================== */

/* Rubber-band parameters (4 globals at 0x473D9C-0x473DA8) */
static int32_t g_rb_behind_scale;       /* 0x473D9C */
static int32_t g_rb_ahead_scale;        /* 0x473DA0 */
static int32_t g_rb_behind_range;       /* 0x473DA4 */
static int32_t g_rb_ahead_range;        /* 0x473DA8 */

/* Default throttle table (0x473D64, 14 int32 entries).
 * [CONFIRMED @ memory_read 0x473D64]: raw bytes are
 *   { 0x100, 0x100, 0x140, 0x118, 0x122, 0x140, 0, 0, 0, 0x2bc, 0, 0, 0, 0 }
 * Index 9 = 0x2bc (700) is NON-ZERO: it is the special-encounter cop slot
 * (slot 9). The cop is hijacked from traffic to racer-AI, and its forward
 * throttle comes ONLY from this seed (the rubber-band recompute @0x00432D60
 * covers slots 0-5 only). The prior port table zeroed index 9, so the cop
 * steered toward the player but never accelerated. [FIX 2026-06-01 cops-traffic] */
int32_t g_default_throttle[TD5_MAX_TOTAL_ACTORS] = {
    /* 0-5: faithful original racer seeds [CONFIRMED @ 0x473D64] */
    0x0100, 0x0100, 0x0140, 0x0118, 0x0122, 0x0140,
    /* 6-8: traffic in the legacy layout (0); racer seeds for big fields */
    0x0140, 0x0140, 0x0140,
    /* 9: special-encounter cop seed (0x2bc) in the legacy 6+6 layout — MUST
     * stay for the faithful cop chase; harmless as a big-field racer seed
     * (rubber-band recompute @0x432D60 overwrites AI throttle each tick) */
    0x2bc,
    /* 10-15: racer seeds for >6-racer split-screen fields */
    0x0140, 0x0140, 0x0140, 0x0140, 0x0140, 0x0140,
    /* 16-21: traffic slots (no AI race throttle) */
    0, 0, 0, 0, 0, 0
};

/* Live throttle table (0x473D2C) -- copied from default each tick,
 * then rubber-band-modified per slot */
int32_t g_live_throttle[TD5_MAX_TOTAL_ACTORS];

/* Per-actor throttle bias output consumed by route threshold */
static int32_t g_actor_route_steer_bias[TD5_MAX_TOTAL_ACTORS];

/* Per-actor forward track component */
int32_t g_actor_forward_track_component[TD5_MAX_TOTAL_ACTORS];

/* Slot state: 0x00=AI, 0x01=player, 0x02=finished/dead */
int32_t g_slot_state[TD5_MAX_TOTAL_ACTORS];

/* Total active actor count (6=no traffic, 12=with traffic, 2=time trial) */
int32_t g_active_actor_count;

/* Traffic recovery stage per slot (0=normal, 1-7=recovering) */
int32_t g_traffic_recovery_stage[TD5_MAX_TOTAL_ACTORS];

/* Lateral avoidance direction toggle (0x4B08B0): 0=push negative, 1=push positive.
 * Persistent; flips only when peer reaches a lane boundary (sub_lane==0 or ==lane_count). */
static int32_t g_lateral_avoidance_direction;

/* Track script program banks (hardcoded .rdata at 0x473CD4-0x473D18) */

/* Program A @ 0x473CD4: stop, set offset -32, steer-left, stop, terminate */
static const int32_t g_script_program_a[] = {
    8, 2, (int32_t)0xFFFFFFE0, 5, 8, 0
};

/* Program B @ 0x473CEC: stop, set offset +64, steer-right, terminate */
static const int32_t g_script_program_b[] = {
    8, 2, 0x40, 6, 0
};

/* Program C @ 0x473D00: stop, set offset -32, steer-right, stop, terminate */
static const int32_t g_script_program_c[] = {
    8, 2, (int32_t)0xFFFFFFE0, 6, 8, 0
};

/* Program D @ 0x473D18: stop, set offset +64, steer-left, terminate */
static const int32_t g_script_program_d[] = {
    8, 2, 0x40, 5, 0
};

/* Initial recovery script (0x473CC8): stop, auto-select, terminate */
static const int32_t g_script_init_recovery[] = { 8, 9, 0 };

/* ------------------------------------------------------------------------
 * Script-program HANDLES (x64 Stage 2)
 *
 * RS_SCRIPT_BASE_PTR is a slot in the int32_t route-state array, whose layout
 * mirrors the original's DAT block. It used to hold a truncated POINTER to one
 * of the banks above. That is a latent bug even on i686 and a guaranteed
 * behaviour break on x86_64: the rotation below compared a sign-extended
 * 32-bit slot against full-width pointers, so on x64 no branch could ever
 * match and the program rotation would silently stop -- no crash, just wrong
 * AI. Storing a small handle instead keeps the slot int32_t (so the RS stride
 * 0x47 and the original-mirroring layout are untouched) and makes every
 * compare an integer compare.
 *
 * Handle 0 stays "none" so the existing `!= 0` / `= 0` tests keep working
 * unchanged. Order is arbitrary but must stay stable: it is persisted only in
 * memory, never serialized (RS slots are not traced -- see td5_trace.c -- and
 * diff_replay_frames.py already buckets them process-local/impl-divergent).
 * ------------------------------------------------------------------------ */
enum {
    SCRIPT_PROG_NONE = 0,
    SCRIPT_PROG_A,
    SCRIPT_PROG_B,
    SCRIPT_PROG_C,
    SCRIPT_PROG_D,
    SCRIPT_PROG_INIT_RECOVERY,
    SCRIPT_PROG_COUNT
};

static const int32_t *const g_script_programs[SCRIPT_PROG_COUNT] = {
    NULL,                       /* SCRIPT_PROG_NONE */
    g_script_program_a,
    g_script_program_b,
    g_script_program_c,
    g_script_program_d,
    g_script_init_recovery
};

/* Handle -> program bank. Returns NULL for NONE or any out-of-range value
 * (defensive: the slot is zeroed on reset and by opcode 0). */
static const int32_t *script_program_from_handle(int32_t handle)
{
    if (handle <= SCRIPT_PROG_NONE || handle >= SCRIPT_PROG_COUNT)
        return NULL;
    return g_script_programs[handle];
}

/* Current script bank index per-actor for round-robin */
static int g_script_bank_index[TD5_MAX_TOTAL_ACTORS];
static int32_t g_last_logged_opcode[TD5_MAX_TOTAL_ACTORS];

/* [RECOVERY HYSTERESIS 2026-08-15] Per-actor latch for the heading-misalignment
 * recovery gate. 1 = the actor is currently considered misaligned, so the gate
 * has already fired and must not re-fire until the heading comes back inside
 * the ALIGNED band. See the recovery-trigger site for the rationale. */
static uint8_t g_recovery_armed[TD5_MAX_TOTAL_ACTORS];

/* [RECOVERY WATCHDOG 2026-10-08] Consecutive ticks the INITIAL RECOVERY program
 * has been running for this actor. See the watchdog at the script-dispatch site:
 * that one program never rotates out, and its flag-0x04 / flag-0x08 arms wait on
 * an alignment a stationary car cannot produce, so it needs a time bound. */
static int16_t g_recovery_ticks[TD5_MAX_TOTAL_ACTORS];

/* Special encounter globals */
int32_t g_encounter_tracked_handle = -1;    /* -1 = none */
int32_t g_encounter_enabled;                 /* master gate */
static int32_t g_encounter_cooldown;                /* counts down from 300 */
static int32_t g_encounter_active[TD5_MAX_TOTAL_ACTORS];
static int encounter_leak_fix_enabled(void);   /* [R1026 K] defined above cop_end_chase */
static int32_t g_encounter_control_active_latch;
static int32_t g_encounter_steer_bias_latch;
static int32_t g_encounter_phase_flag;              /* 0=acquisition, !0=tracking */

/* ========================================================================
 * Police chase rewrite (2026-06-19) — multi-cop, deterministic, MP-safe.
 *
 * A cop is a TRAFFIC vehicle (any traffic slot) flagged at spawn: every
 * CopRatio-th regular spawn becomes a cop. It cruises as normal traffic
 * (COP_IDLE) until a racer passes it, then chases that ONE racer (no two
 * cops on the same car) at up to CopCatchup% of the chased car's speed with
 * no top-speed cap, following it through branches, until it overtakes it
 * (COP_PULLOVER -> forces the target to a full stop), loses it (traffic
 * despawn distance), or the target breaks down.
 *
 * Every array below is written ONLY inside the sim tick from replicated
 * actor state (positions, spans, speeds, g_slot_state) -> identical on every
 * lockstep peer. The chase/branch decisions consume NO RNG; any cop spawn
 * randomness uses the private seeded LCG trf_dyn_rand(). The cosmetics
 * (glow / siren / smoke) read this state through the public API and run in
 * the per-frame render path, after the sim loop. ====================== */
/* COP_IDLE/COP_CHASING/COP_PULLOVER enum now in td5_ai_internal.h (shared
 * with td5_ai_traffic.c). */
uint8_t g_cop_is_cop[TD5_MAX_TOTAL_ACTORS];        /* 1 = this traffic slot is a cop car */
uint8_t g_cop_phase[TD5_MAX_TOTAL_ACTORS];         /* COP_IDLE / COP_CHASING / COP_PULLOVER */
int8_t  g_cop_target[TD5_MAX_TOTAL_ACTORS];        /* racer slot being chased, or -1 */
/* [MULTI-COP 2026-06-29] g_actor_pursued_by[] (a single pursuer slot per target)
 * was REMOVED. A car may now be chased by several cops at once, so a one-cop
 * field can't represent it. td5_ai_actor_is_pursued() scans the cops instead. */
uint8_t g_actor_broken_down[TD5_MAX_TOTAL_ACTORS]; /* 1 = crashed/disabled: parked + smoking */
int16_t g_actor_broken_ticks[TD5_MAX_TOTAL_ACTORS];/* remaining broken-down ticks */
static int16_t g_cop_glow_phase[TD5_MAX_TOTAL_ACTORS];    /* steady strobe intensity ramp per cop */
static int16_t g_cop_cooldown[TD5_MAX_TOTAL_ACTORS];      /* ticks before a cop may re-acquire after a chase */
/* [round TB item 6] the car the cooldown is about: the cop's last target. The cooldown keeps THIS cop off THAT car
 * only; a pursuit of any other car can be joined at once (it used to bar every acquire for 5 s). */
static int8_t  g_cop_cool_target[TD5_MAX_TOTAL_ACTORS];
int32_t s_cop_spawn_counter;                       /* deterministic 1:CopRatio cop cadence */
/* [R3-12 COP NO-PROGRESS WATCHDOG 2026-06-19] Per-cop chase progress tracker:
 * the best (smallest) main-ring |gap| this cop has achieved toward its current
 * target, and how many consecutive ticks it has gone WITHOUT improving on that
 * best. A cop that loops a branch corridor keeps moving (own span advances) but
 * never closes on the target, so the overtake / too-far / target-down end
 * conditions never fire and it circles forever. When no-progress exceeds
 * COP_STALL_TICKS the chase is abandoned (-> IDLE), and the cop resumes ordinary
 * traffic driving, whose route plan walks it back onto the main ring. Reset on
 * every (re)acquire. Pure function of replicated span state -> lockstep-safe. */
static int32_t s_cop_best_gap[TD5_MAX_TOTAL_ACTORS];      /* smallest |gap| to target seen this chase */
static int16_t s_cop_stall_ticks[TD5_MAX_TOTAL_ACTORS];   /* ticks since |gap| last improved */
/* [#4 SUSTAINED OVERTAKE 2026-06-20] Consecutive ticks this cop has held a lead
 * (gap <= -COP_OVERTAKE_MARGIN) over its target. The pull-over brake only fires
 * once the cop has STAYED ahead for COP_OVERTAKE_HOLD_TICKS (~1s) — a momentary
 * draw-level on a swerve no longer instantly stops the target, and the cop keeps
 * chasing through the hold instead of giving up the moment it noses ahead. Any
 * tick the target is level/ahead again resets it to 0. */
static int16_t s_cop_overtake_ticks[TD5_MAX_TOTAL_ACTORS];
/* [#6 CHASE SPIN-UP 2026-06-20] Ticks since this cop's chase began. For the
 * first COP_CHASE_SPINUP_TICKS the cop drives as an ordinary AI racer (corner
 * speed-easing + route-line settling intact) BEFORE the 1.5x catch-up throttle
 * is force-pinned. Without it a cop floored from a slow cruise (or a
 * velocity-zeroed oncoming flip) the instant a chase started and overshot the
 * first corner straight into a wall. Reset on acquire / chase-end. */
static int16_t s_cop_chase_ticks[TD5_MAX_TOTAL_ACTORS];
/* [MP COP CHASE RAM 2026-06-23] Per-cop ramming oscillator: once the cop reaches a
 * suspect it can't just sit alongside, so it REVERSES to open a gap then LUNGES
 * forward to crash in — repeating until the suspect is arrested. */
static uint8_t s_cop_ram_phase[TD5_MAX_TOTAL_ACTORS];   /* COP_RAM_APPROACH/BACKUP/LUNGE */
static int16_t s_cop_ram_timer[TD5_MAX_TOTAL_ACTORS];   /* ticks left in the current phase */
/* Stuck detection (e.g. wedged against a wall): count ticks with ~no world-position
 * movement; once stuck, reverse out with a hard wiggling steer to escape. */
static int16_t s_cop_ram_stuck[TD5_MAX_TOTAL_ACTORS];
static int32_t s_cop_ram_lastx[TD5_MAX_TOTAL_ACTORS];
static int32_t s_cop_ram_lastz[TD5_MAX_TOTAL_ACTORS];
/* [#3 NO-INSTANT-RE-CHASE 2026-06-21] After a cop SUCCESSFULLY pulls a car over
 * (a chase that ran to COMPLETE) it leaves THAT car alone for a while: it won't
 * re-acquire the same target until the cooldown lapses, so the same cop doesn't
 * instantly turn around and re-grab you. A DIFFERENT cop can still chase you
 * immediately, and the same cop becomes eligible again after the cooldown — so
 * chases never stop for the whole race (the over-aggressive permanent block did,
 * because slot 9 is the preferred recurring cop). Per-cop: the most-recent
 * busted target + ticks remaining. Replicated (deterministic) -> netplay-safe. */
static int8_t  s_cop_rebust_target[TD5_MAX_TOTAL_ACTORS];
static int16_t s_cop_rebust_ticks [TD5_MAX_TOTAL_ACTORS];

/* Chase tuning (spans / fixed-point speed). All in the same units the
 * surrounding AI uses; gaps are computed on the folded main ring so they are
 * branch-safe. */
/* "Passed by" window: a cop always spawns AHEAD of every racer, so the first
 * time a racer's along-track gap goes positive it has genuinely overtaken the
 * cop. The window is wide so a fast racer that jumps several spans in one 30Hz
 * tick is still caught (the original ==2 single-span test missed fast passes). */
#define COP_TRIGGER_LO       0   /* alongside counts as a pass */
#define COP_TRIGGER_HI      15   /* up to 15 spans ahead still counts as "just passed" */
#define COP_OVERTAKE_MARGIN  1   /* cop ahead of target by >=this many spans = overtaken */
/* COP_STOP_SPEED now defined in td5_ai.h (exported for td5_input.c parity). */
#define COP_FULL_THROTTLE 0x0200 /* forward drive command while catching up (gentler accel) */
/* [MP COP CHASE RAM 2026-06-23] Aggressive ram-the-suspect steering for the AI
 * cop. Within COP_RAM_SPAN_RANGE spans of the target the cop steers straight at
 * it (over the racing line); within COP_RAM_LUNGE_SPAN it punches the throttle
 * through any brake to land the hit. COP_RAM_GAIN is the steering gain on the
 * heading error (high = sharp turns; the route brain caps |cmd| at 0x18000). */
#define COP_RAM_SPAN_RANGE 30     /* within this many spans -> ram oscillation zone (fwd/rev);
                                   * beyond it -> navigate-and-catch-up. Wide so a momentum
                                   * overshoot during a fwd->rev flip doesn't escape to "far". */
#define COP_RAM_LUNGE_SPAN 5      /* force forward throttle (close the final gap) */
#define COP_RAM_GAIN       0x08   /* GENTLE proportional bias (a full-lock slam spun the cop) */
#define COP_RAM_MAX        0x6000 /* max ram bias added to the route steer (1/4 of full lock 0x18000) */
#define COP_RAM_DEADBAND   0x40   /* ignore tiny heading errors -> no jitter, leave the route steer */
#define COP_ALIGNED_DEV    0x200  /* |heading error| within this = suspect dead ahead */
#define COP_BEHIND_DEV     0x500  /* |heading error| beyond this (~112deg) = suspect is BEHIND
                                   * (cop overshot / suspect passed) -> brake + turn back */
/* [MP COP CHASE RAM] Ramming oscillator: reach the suspect, REVERSE to open a gap,
 * then LUNGE forward to crash in — repeat until it's arrested. */
/* Ramming cycle (per user spec 2026-06-23): LUNGE at FULL speed into the suspect,
 * let the COLLISION (or a wall) stop the cop, then REVERSE for a run-up and lunge
 * again — repeating constantly until the suspect is arrested. */
enum { COP_RAM_LUNGE = 0, COP_RAM_BACKUP = 1 };
#define COP_RAM_BACKUP_TICKS 26     /* reverse ~0.85s for a run-up */
#define COP_RAM_REVERSE      0xFC00 /* firm reverse throttle (~ -1024) */
#define COP_LUNGE_MIN        16     /* min lunge ticks before a collision triggers the next backup */
#define COP_STOPPED_TICKS    8      /* low-movement ticks during a lunge = collided/wedged -> reverse */
#define COP_STUCK_MOVE       0x1000 /* world-units/tick (24.8) below which the cop counts as "not moving" */
#define COP_SLOW_SPEED       0x4000 /* below this speed the steer may reach full lock (tight turns) */
#define COP_RAM_CLOSE        4      /* gap at/under which the cop BULLDOZES (constant full throttle into
                                     * the suspect) instead of coast/brake -> kills the accel/brake jitter */
#define COP_RETARGET_MARGIN  5      /* switch to a different suspect only if it's this many spans CLOSER
                                     * (dynamic proximity targeting, with hysteresis to avoid flip-flop) */
#define COP_RECHASE_COOLDOWN 150 /* ~5s a cop cruises normally before it may re-acquire after a chase */
/* [R3-12] No-progress watchdog: a chasing cop that fails to shrink its |gap| to
 * the target by >= COP_STALL_IMPROVE spans for COP_STALL_TICKS consecutive ticks
 * (~7s at 30Hz) is looping / stuck (typically a branch corridor) -> end the
 * chase. Generous so a cop merely pacing a same-speed target (gap steady, not
 * growing) is NOT dropped: a real pace holds gap ~constant but the overtake path
 * still closes it over time; only a genuine no-closure loop trips this. */
#define COP_STALL_TICKS    210   /* ~7s of zero net closure -> abandon the chase */
#define COP_STALL_IMPROVE    2   /* spans of |gap| reduction that counts as progress */
/* [#4] Hold time the cop must stay overtaken (gap <= -margin) before the target
 * is forced to brake. 30 ticks = ~1s at 30Hz. Tunable via TD5RE_COP_OVERTAKE_HOLD
 * (ticks); 0 restores the old instant-on-overtake behaviour. */
#define COP_OVERTAKE_HOLD_TICKS 30

/* [integ round Z] cop_state_reset() was reached only at boot and from the dynamic-traffic seeding
 * (td5_ai_traffic_dynamic_race_init), so a race WITHOUT ambient traffic (free roam, traffic off)
 * inherited the last race's cop marks, cop phases, broken-down flags and cooldowns: t6-cops-join
 * (5 police recruited from traffic slots) then t3-laps-roam gave the roam session cops on slot 8
 * and the player never finished the lap (also on master). Called at the start of every race init;
 * the per-race arming (dynamic seeding, the MP AI cop, the roam cop pool) all comes after.
 * TD5RE_COP_STATE_RACE_RESET=0 = old. */
void td5_ai_race_reset_police_state(void)
{
    const int on = td5_env_flag_on("TD5RE_COP_STATE_RACE_RESET");
    TD5_LOG_I(LOG_TAG, "race init: police per-slot state reset (TD5RE_COP_STATE_RACE_RESET=%d)", on);
    if (on) cop_state_reset();
}

/* Reset all police-chase per-slot state (global init + per-race). */
 void cop_state_reset(void) {
    memset(g_cop_is_cop, 0, sizeof(g_cop_is_cop));
    memset(g_cop_phase, 0, sizeof(g_cop_phase));
    memset(g_actor_broken_down, 0, sizeof(g_actor_broken_down));
    memset(g_actor_broken_ticks, 0, sizeof(g_actor_broken_ticks));
    memset(g_cop_glow_phase, 0, sizeof(g_cop_glow_phase));
    memset(g_cop_cooldown, 0, sizeof(g_cop_cooldown));
    memset(g_cop_cool_target, 0xFF, sizeof(g_cop_cool_target));
    /* [R1026 K] The pull-over latch is police-chase per-race state like the rest of
     * this block; a stale 1 here brakes the next race's human car forever. */
    if (encounter_leak_fix_enabled()) {
        int stale = 0;
        for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) stale += (g_encounter_active[i] != 0);
        if (stale)
            TD5_LOG_W(LOG_TAG, "cop_state_reset: cleared %d STALE pull-over latch(es) carried from the previous race", stale);
        memset(g_encounter_active, 0, sizeof(g_encounter_active));
    }
    memset(s_cop_ram_phase, 0, sizeof(s_cop_ram_phase));
    memset(s_cop_ram_timer, 0, sizeof(s_cop_ram_timer));
    memset(s_cop_ram_stuck, 0, sizeof(s_cop_ram_stuck));
    memset(s_cop_ram_lastx, 0, sizeof(s_cop_ram_lastx));
    memset(s_cop_ram_lastz, 0, sizeof(s_cop_ram_lastz));
    memset(s_cop_stall_ticks, 0, sizeof(s_cop_stall_ticks));
    memset(s_cop_overtake_ticks, 0, sizeof(s_cop_overtake_ticks));
    memset(s_cop_chase_ticks, 0, sizeof(s_cop_chase_ticks));
    memset(s_cop_rebust_ticks, 0, sizeof(s_cop_rebust_ticks));
    memset(s_cop_rebust_target, -1, sizeof(s_cop_rebust_target));
    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
        g_cop_target[i]       = -1;
        s_cop_best_gap[i]     = 0x7FFFFFFF;   /* [R3-12] no progress baseline yet */
    }
    s_cop_spawn_counter = 0;
}

/* [R1026 K 2026-10-12] Mariano: "after one or two races joystick works but can't
 * accelerate". g_encounter_active[slot] is the POLICE pull-over latch: while it is
 * 1 the human input path (td5_input_update_player_control) overrides the player's
 * throttle/brake with a forced stop and leaves STEERING alone -- a car that steers
 * but never accelerates, on any input device. The latch was only ever cleared by
 * the scheduler's own end-of-chase branches and by td5_ai_init (module boot), so
 * any end that skipped them left it at 1 for good: a pulling cop recycled /
 * despawned mid pull-over (cop_release -> cop_end_chase), a race ended or aborted
 * during the pull-over, or an invalid target. cop_state_reset() (the per-race reset)
 * did not touch it either, so the stale 1 rode into the next race, where no cop
 * exists any more to ever clear it. Knob TD5RE_ENCOUNTER_LEAK_FIX (default ON; 0 =
 * the previous behaviour, for A/B). */
static int encounter_leak_fix_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_ENCOUNTER_LEAK_FIX");
        TD5_LOG_I(LOG_TAG, "encounter latch leak fix: %s (TD5RE_ENCOUNTER_LEAK_FIX)",
                  s ? "ON" : "off");
    }
    return s;
}

/* End the chase a cop is running: release its target's "pursued-by" lock and
 * return the cop to COP_IDLE — but it STAYS a cop (g_cop_is_cop kept) so it can
 * acquire the next car that passes it. */
static void cop_end_chase(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    /* [R1026 K] A cop ending a PULLOVER must let go of the car it was holding,
     * whatever the reason it ends (despawn/recycle, invalid target, race over). */
    if (g_cop_phase[slot] == COP_PULLOVER && encounter_leak_fix_enabled()) {
        int t = g_cop_target[slot];
        if (t >= 0 && t < TD5_MAX_TOTAL_ACTORS && g_encounter_active[t]) {
            g_encounter_active[t] = 0;
            TD5_LOG_I(LOG_TAG, "cop_end_chase: cop=%d releases pull-over hold on slot %d", slot, t);
        }
    }
    /* [MULTI-COP 2026-06-29] No per-target pursuer lock to clear anymore — a car
     * can be chased by several cops at once; td5_ai_actor_is_pursued() scans cops. */
    g_cop_cool_target[slot] = g_cop_target[slot];   /* [round TB item 6] the car the re-chase cooldown is about */
    g_cop_target[slot] = -1;
    g_cop_phase[slot]  = COP_IDLE;
    g_cop_glow_phase[slot] = 0;
    /* [R3-12] Clear the no-progress watchdog so a re-acquire starts fresh. */
    s_cop_best_gap[slot]   = 0x7FFFFFFF;
    s_cop_stall_ticks[slot] = 0;
    /* [#4] Clear the sustained-overtake hold so the next chase starts fresh. */
    s_cop_overtake_ticks[slot] = 0;
    /* [#6] Clear the chase spin-up timer for the next acquire. */
    s_cop_chase_ticks[slot] = 0;
    /* Cruise normally for a while before this cop may re-acquire — stops the
     * "same cop chases me again the instant the last chase ends" loop. */
    g_cop_cooldown[slot] = COP_RECHASE_COOLDOWN;
}

/* [COP CATCH-UP 2026-06-29] How far (spans) a cop trails its target before giving
 * up. Was tied to traffic_dyn_despawn (65) — the cop abandoned the chase the
 * instant the player opened a straight-line lead ("the police can't catch up").
 * A longer leash keeps the cop on the player so it can close the gap when they
 * slow for the next corner / crash / traffic. The no-progress stall watchdog
 * (COP_STALL_TICKS) still ends a chase a cop genuinely can't close, so this never
 * strands a hopeless cop forever. TD5RE_COP_CHASE_GAP overrides (spans). */
static int cop_chase_max_gap(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_COP_CHASE_GAP", 110, 20, 400);
    }
    return v;
}

/* [R3-12] A/B knob: end a chase when the cop makes no net progress toward the
 * target for COP_STALL_TICKS (the looping-cop recovery). TD5RE_COP_STALL_END=0
 * restores the prior unbounded chase. Default on. */
static int cop_stall_end_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_COP_STALL_END");
    }
    return s;
}

/* [#4] Ticks the cop must hold its overtake before the target is forced to brake.
 * TD5RE_COP_OVERTAKE_HOLD overrides COP_OVERTAKE_HOLD_TICKS (ticks @30Hz); 0 =
 * instant-on-overtake (the old behaviour). Clamped to a sane range. */
static int cop_overtake_hold_ticks(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_COP_OVERTAKE_HOLD", COP_OVERTAKE_HOLD_TICKS, 0, 300);
    }
    return v;
}

/* [#6] Chase spin-up window: for this many ticks after a chase begins, a cop
 * drives as a plain AI racer (which eases for corners and settles onto the
 * racing line) BEFORE the 1.5x catch-up throttle is force-pinned. 20 ticks
 * (~0.67s @30Hz) is enough to align + get rolling without letting the player
 * escape. TD5RE_COP_CHASE_SPINUP overrides it; 0 = instant sprint (old, crashy)
 * behaviour. Clamped. */
#define COP_CHASE_SPINUP_TICKS 20
static int cop_chase_spinup_ticks(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_COP_CHASE_SPINUP", COP_CHASE_SPINUP_TICKS, 0, 300);
    }
    return v;
}

/* [MP COP CHASE RAM] Knob: TD5RE_COP_RAM=0 disables the aggressive ram-steering
 * (cop reverts to the road-safe pursuit). Default ON. */
static int cop_ram_enabled(void) {
    static int v = -1;
    if (v < 0) { v = td5_env_flag_on("TD5RE_COP_RAM"); }
    return v;
}

/* [#3] A/B knob: after a successful pull-over a cop leaves THAT car alone for a
 * cooldown instead of instantly re-chasing it. Default ON; TD5RE_COP_NO_RECHASE=0
 * restores the old behaviour (re-acquire any passer once the short generic
 * cooldown lapses). */
static int cop_no_rechase_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_COP_NO_RECHASE"); }
    return s;
}

/* [#3] How long (ticks @30Hz) a cop ignores a car it just busted. Default 1800
 * (~60s): long enough that the cop visibly "moved on", short enough that chases
 * resume. TD5RE_COP_REBUST_COOLDOWN overrides; clamped. Other cops are unaffected
 * (they can chase the same car immediately). */
#define COP_REBUST_COOLDOWN 1800
static int cop_rebust_cooldown(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_COP_REBUST_COOLDOWN", COP_REBUST_COOLDOWN, 0, 32000);
    }
    return v;
}

/* [FIX 2026-07-07] Cop ACQUIRE window. Diag proved the faithful window [0,15]
 * spans + full cop_min_speed made chases fire only on a spawn coincidence
 * (329/330 idle rejects failed the gap gate at 250-290 spans; the one in-window
 * case failed the speed gate by ~5%). These widen the acquire window and relax
 * the acquire-speed so a cop that the player passes actually locks on. Chase
 * MAINTENANCE (leash cop_chase_max_gap, stall watchdog) is unchanged, so a
 * hopeless chase still ends. cgap>0 = player ahead of cop (just passed); <0 =
 * player still approaching from behind. */
static int cop_trigger_lo(void) {
    /* Default 0: the cop only acquires once the player is alongside/ahead of it
     * (a genuine "pass"), NEVER while still approaching from behind — otherwise
     * the cop starts already-ahead and instantly triggers its overtake/pull-over
     * brake, an unavoidable bust the player can't evade. Only widen the HI side. */
    static int v = 0x7fffffff;
    if (v == 0x7fffffff) v = td5_env_int("TD5RE_COP_TRIGGER_LO", 0, -60, 15);
    return v;
}
static int cop_trigger_hi(void) {
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_COP_TRIGGER_HI", 60, 15, 300);
    return v;
}
/* Acquire-speed gate as a percent of cop_min_speed (100 = faithful). Default 85
 * so a car a touch under the speeding threshold still draws a cop. */
static int cop_trigger_speed_pct(void) {
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_COP_TRIGGER_SPEED_PCT", 85, 10, 100);
    return v;
}

/* Fully strip a slot's cop identity (called when the traffic slot is recycled
 * / despawned so a future ordinary spawn doesn't inherit cop-ness). */
 void cop_release(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    cop_end_chase(slot);
    g_cop_is_cop[slot] = 0;
    s_cop_rebust_target[slot] = -1;   /* [#3] a recycled cop is a fresh car */
    s_cop_rebust_ticks[slot]  = 0;
}

/* Age the broken-down state once per sim tick (deterministic): count each
 * timer down and clear the flag at zero. The actual PARKING of a broken
 * traffic/cop slot happens in ai_update_single_traffic (so the per-slot drive
 * doesn't overwrite it); racer slots keep control (the flag there only ends a
 * chase + emits smoke). Called every tick from td5_ai_update_race_actors,
 * independent of the POLICE gate so ordinary broken traffic still smokes. */
static void cop_tick_broken_down(void) {
    for (int s = 0; s < TD5_MAX_TOTAL_ACTORS; s++) {
        if (!g_actor_broken_down[s]) continue;
        /* [#5 2026-06-20] ticks < 0 = a PERMANENT wreck: it never self-recovers;
         * it stays parked + smoking until td5_ai_recycle_traffic_actor reclaims
         * the slot by distance. Only the (legacy A/B) timed mode counts down. */
        if (g_actor_broken_ticks[s] < 0) continue;
        if (g_actor_broken_ticks[s] > 0) g_actor_broken_ticks[s]--;
        if (g_actor_broken_ticks[s] <= 0)
            g_actor_broken_down[s] = 0;
    }
}

/* AI physics template (128 bytes at 0x473DB0 in TD5_d3d.exe) — verbatim
 * copy of the original binary's global AI tuning data. Used by the
 * UpdateAIVehicleDynamics bicycle solve for all AI slots; the port
 * previously pointed AI slots' tuning_data_ptr at per-slot carparam.dat,
 * which gave DIFFERENT Wf/Wr/I values and flipped the sign of
 * D = (Wf*Wr - I) >> 10 in the bicycle solve. That flipped the sign of
 * front_lat at v≈0 with saturated steer, which is what drove the
 * positive-feedback yaw spin symptom. */
static uint8_t g_ai_physics_template[128] = {
    0xA0, 0x00, 0xC0, 0x00, 0xD8, 0x00, 0xE0, 0x00,  /* +0x00 torque curve */
    0xE4, 0x00, 0xE8, 0x00, 0xEC, 0x00, 0xF0, 0x00,  /* +0x08 */
    0xF4, 0x00, 0xF8, 0x00, 0xFC, 0x00, 0x00, 0x01,  /* +0x10 */
    0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01,  /* +0x18 */
    0x20, 0xBF, 0x02, 0x00, 0xC0, 0x5D, 0x00, 0x00,  /* +0x20 I=180000 half_wb=24000 */
    0x90, 0x01, 0x90, 0x01, 0xAC, 0x0D, 0xF0, 0x0A,  /* +0x28 Wf=400 Wr=400 grip=3500 */
    0x00, 0x00, 0xC4, 0x09, 0x3A, 0x07, 0x5A, 0x05,  /* +0x30 gear ratios */
    0xF2, 0x03, 0xEE, 0x02, 0x26, 0x02, 0x0F, 0x27,  /* +0x38 */
    0x00, 0x00, 0x64, 0x19, 0x64, 0x19, 0x64, 0x19,  /* +0x40 */
    0x64, 0x19, 0x64, 0x19, 0x0F, 0x27, 0x0F, 0x27,  /* +0x48 */
    0x00, 0x00, 0x00, 0x00, 0xCC, 0x10, 0xCC, 0x10,  /* +0x50 */
    0xCC, 0x10, 0xCC, 0x10, 0xCC, 0x10, 0x32, 0x00,  /* +0x58 */
    0x28, 0x00, 0x1E, 0x00, 0x00, 0x20, 0x18, 0x00,  /* +0x60 */
    0x64, 0x00, 0x2C, 0x01, 0xB8, 0x0B, 0x58, 0x02,  /* +0x68 steer=0x100 brake=0x2C1? speedlim=0x0BB8 */
    0x58, 0x02, 0xE8, 0x1C, 0x2A, 0x04, 0x03, 0x00,  /* +0x70 */
    0x50, 0x00, 0xA0, 0x00, 0xA0, 0x00, 0x00, 0x00,  /* +0x78 */
};

/* Difficulty tier (0/1/2) mirrors gRaceDifficultyTier @ 0x00463210.
 * Written by ConfigureGameTypeFlags @ 0x00410CA0 (port: td5_frontend.c:2675)
 * from game_type: 1/2→0, 3/4/5→1, 6/7→2.
 * Pre-2026-05-14: this file-static was *never written* in the port — every
 * race used tier=0 regardless of game type, which produced systematic AI
 * under-performance on tier-1/2 races (pool11 0x00432D60 audit blocker #1).
 * The fix routes through g_td5.difficulty_tier instead — keep this static
 * removed and rely on the global TD5 state.
 *
 * static int32_t g_race_difficulty_tier;  -- REMOVED 2026-05-14 (precise-00432E60)
 */

/* Traffic queue pointer and base */
const uint8_t *g_traffic_queue_base;
const uint8_t *g_traffic_queue_ptr;

/* Frame counter for misc timing */
uint32_t g_ai_frame_counter;

/* Wanted-mode damage state table (mirrors gWantedDamageStateTable @ 0x4BEAD4).
 * int16[6], one per racer slot. Initialized to 0x1000 per slot.
 * Decremented on player<->cop collision by 0x200 (impact<=20000) or 0x400 (impact>20000)
 * [CONFIRMED @ AwardWantedDamageScore 0x43D690]. When slot reaches 0, cop is arrested
 * and its AI is frozen [CONFIRMED @ UpdateRaceActors 0x436E1D gate]. */
int16_t g_wanted_damage_state[TD5_MAX_RACER_SLOTS];

/* [COP CHASE HUD 2026-06-27] Per-suspect "last material collision" sim-tick.
 * Written by td5_ai_wanted_cop_hit on every qualifying cop<->suspect crash;
 * read by td5_hud_update_wanted_damage_indicator so the bust ARROW only shows
 * over a suspect for a short window right after you crash into it (user: the
 * arrow used to show over EVERY suspect at once). Sentinel TD5_AI_NO_HIT_TICK
 * means "never hit this race". */
#define TD5_AI_NO_HIT_TICK (-1000000)
int32_t g_wanted_hit_tick[TD5_MAX_RACER_SLOTS] = {
    TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK,
    TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK,
};
/* [COP CHASE SIREN GATE 2026-06-27] Per-cop "rammed a suspect with the siren
 * OFF" sim-tick. Set by td5_ai_wanted_cop_hit when a cop crashes a suspect
 * without its siren on (no arrest credited); read by td5_hud_draw_status_text
 * to flash a "TURN ON YOUR SIREN" reminder on that cop's pane. */
int32_t g_cop_siren_warn_tick[TD5_MAX_RACER_SLOTS] = {
    TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK,
    TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK, TD5_AI_NO_HIT_TICK,
};

/* [R3-10] Anti-pileup persistent escape-lane state. Declared here (not in the
 * smart-traffic block below) because td5_ai_smart_traffic_lane — defined earlier
 * in the file — reads it to bias the jam-escape car toward its cleared lane.
 * Written by traffic_collision_escape; reset in td5_traffic_smart_reset. */
int8_t   s_traffic_escape_lane[TD5_MAX_TOTAL_ACTORS];    /* cleared-lane side (-1/0/+1)     */
int16_t  s_traffic_escape_lane_ttl[TD5_MAX_TOTAL_ACTORS];/* ticks the lane bias persists    */

/* ========================================================================
 * Forward declarations (internal helpers)
 * ======================================================================== */

static void ai_update_single_racer(int slot);
static void ai_update_single_traffic(int slot);

uint8_t *td5_ai_get_physics_template(void) {
    return g_ai_physics_template;
}

static int32_t ai_cos_fixed12(int32_t angle);
static int32_t ai_sin_fixed12(int32_t angle);
static void td5_ai_refresh_route_state_slot(int slot);
 int32_t ai_angle_from_vector(int32_t dx, int32_t dz);

/* Pre-loop helpers for the per-slot bias-clamp/boundary chain ported from
 * UpdateRaceActors @ 0x00436A70. Gated behind g_td5.ini.experimental_bias_clamp. */
static void td5_ai_update_actor_track_bounds(int slot);
static int  td5_ai_classify_track_offset_clamp_v2(int slot, int track_offset_bias);
static int  td5_ai_remap_for_classify(int span_normalized);

/* ---- Smart opponent AI overhaul (non-faithful; gated by [GameOptions]SmartAI).
 * Defined in the "SMART OPPONENT AI" section below; forward-declared here
 * because td5_ai_compute_rubber_band / td5_ai_init_race_actor_runtime sit
 * earlier in the file than the section. ------------------------------------ */
 int   td5_ai_smart_active(void);          /* race-level master gate */
static void  td5_ai_smart_race_init(void);       /* per-race skill + seeds */
 float td5_ai_smart_skill(int slot);       /* continuous 0..1 competence */
static void  td5_ai_smart_lane_bias(int slot);   /* writes RS_TRACK_OFFSET_BIAS */
static void  td5_ai_smart_speed(int slot);       /* post-modulates throttle/brake */
static void  ai_smart_line_race_init(void);      /* [round Z ZC] racing line build */
static void  ai_crest_race_init(void);           /* [round I ID item 1] crest speed limit */
static void  td5_ai_smart_branch(int slot);      /* strategic junction selector */
 int   td5_ai_smart_traffic_lane(int slot, int target_span,
                                        int lane_count, int base_sub_lane,
                                        int polarity);
static int   td5_ai_smart_leash_modifier(int slot, int32_t delta,
                                          int32_t *out_modifier);

static int32_t ai_cos_fixed12(int32_t angle) {
    /* Use standard math — the quadratic approximation was catastrophically
     * wrong at quadrant boundaries (sin(0) returned -4096 instead of 0). */
    double rad = (double)(angle & 0xFFF) * (2.0 * 3.14159265358979323846 / 4096.0);
    return (int32_t)(cos(rad) * 4096.0);
}

static int32_t ai_sin_fixed12(int32_t angle) {
    double rad = (double)(angle & 0xFFF) * (2.0 * 3.14159265358979323846 / 4096.0);
    return (int32_t)(sin(rad) * 4096.0);
}

/* ========================================================================
 * AngleFromVector12 -- atan2-based angle computation (0x40A720 equivalent)
 *
 * Returns angle in 0..4095 (12-bit), matching original's table-based LUT.
 * Original uses 1024-entry atan LUT at 0x463214; we use atan2f for precision.
 *
 * Coordinate system: 0=north(+Z), 0x400=east(+X), 0x800=south(-Z), 0xC00=west(-X)
 * ======================================================================== */

/* AngleFromVector12Full (0x00433FC0). L5 promotion sweep audit (2026-05-18).
 * [ARCH-DIVERGENCE @ 0x00433FC0] Orig calls AngleFromVector12 (0x0040A720)
 *   which indexes a 12-bit atan2 LUT at DAT_00463214. Port uses libm
 *   atan2(double) scaled to 12-bit modular units. Cosmetically equivalent:
 *   same +Z-axis-clockwise-positive convention, same 0..0xFFF output range,
 *   matches orig within +/-1 LSB.
 */
 int32_t ai_angle_from_vector(int32_t dx, int32_t dz) {
    if (dx == 0 && dz == 0) return 0;
    /* atan2(dx, dz) gives angle from +Z axis, clockwise = positive */
    double angle_rad = atan2((double)dx, (double)dz);
    /* Convert from [-pi, pi] to [0, 4096) */
    int32_t angle = (int32_t)(angle_rad * (4096.0 / (2.0 * 3.14159265358979323846)));
    return angle & 0xFFF;
}

/* Compute route heading from route table for a given actor span.
 * Matches inline computation at 0x43503A in the original, which reads
 * span_normalized (+0x82), NOT span_raw (+0x80). Post-junction-remap the
 * two diverge by thousands (e.g. 499→2790 on Moscow); indexing the route
 * table with raw returns heading bytes for the wrong ring position and
 * makes the recovery-misalignment check at 0x00434FE0 fire at every
 * branch entry — the visible symptom is the AI braking into the turn. */
/* [CRASH FIX 2026-06-15 Scotland/level016] Bounds-checked route-table byte read
 * (lane at k=0, heading at k=1). Returns 0 (safe default) when the span lies past
 * the route table: some TD6-converted tracks ship LEFT/RIGHT.TRK SHORTER than the
 * strip's span count, so an in-ring span (Scotland span 3092 vs a shorter table)
 * exceeded the table and OOB-crashed (0xC0000005 — #20 Newcastle class). `table`
 * must be g_route_tables[0] or [1]. Pure safety bound: identical result for any
 * in-range span, only the crashing out-of-range read is replaced with 0. */
/* [R1016 K] corridor-aware AI on for this race (see ai_corr_race_init). */
static int s_corr_on = 0;
static int s_corr_exit_aim = -1;                          /* [round F FD] TD5RE_AI_CORR_EXIT_AIM */
static int s_left_fork_early = 1;                         /* [round F FD] TD5RE_AI_LEFT_FORK_EARLY */
static int16_t s_corr_exit_logged[TD5_MAX_TOTAL_ACTORS];  /* [round F FD] last corridor end logged per slot */
/* [round Z ZA] SMART lane brain on a branch span (span_raw past the ring): size the
 * road frame by the BRANCH span the car is on, not the parallel MAIN span (norm).
 * u_self/u_tgt are fractions of the branch road, so a main-span width scaled the bias
 * 2-3x past the branch's own wall (Pelton pit lane: bias -9094..-9661 on a 5800 wide
 * branch, main 15000). TD5RE_AI_BRANCH_FRAME=0 restores the main-span frame. */
static int s_branch_frame_on = -1;   /* -1 = not read yet (za_knobs) */
static int s_branch_frame_with_line = 0;   /* [integ round Z] TD5RE_AI_BRANCH_FRAME_WITH_LINE (za_knobs) */
/* [round Z ZA] TD6 branch route line (PORT-ONLY, TD6 tracks). The original reads the
 * lane byte for a branch aim point from RIGHT.TRK at the MAIN row (norm + 4) and samples
 * it on the remapped BRANCH span [CONFIRMED @ 0x00434FE0: SampleTrackTargetPoint(iVar4
 * = jump-remapped span, RIGHT[(norm+4)*3])], and switches to RIGHT.TRK while span_raw is
 * past the ring [CONFIRMED @ 0x00436A70]. Stock TD5 RIGHT.TRK carries the branch's own
 * line in those rows; a converted TD6 RIGHT.TRK carries the main road's laneB (TD6's
 * spline covers the ring only), which on a 2-lane branch is the far rail (London rev
 * 2442-2454: rb 210-226 = u 0.82-0.88 of a 3400 wide road). The port also uses TD6's
 * LEFT/RIGHT as the main road's drivable band, so the rows cannot be rewritten for the
 * branch without moving that band. TD5RE_TD6_BRANCH_ROUTE:
 *   2 (default) the HEADING of a car on a branch is the branch's own (ai_td6_branch_heading);
 *     lane bytes stay the table's.
 *   1 also: a byte sampled on a branch span is the branch centre (128), a car aiming past the
 *     exit gets the byte of the branch mouth, SMART's u_base is 0.5. Measured worse than 2
 *     (19 vs 15 branch stalls on 9 runs: the centre aims at the inside of the exit bends).
 *   0 the table's bytes and heading (master). */
static int s_td6_branch_route_on = -1;
/* [round Z ZA] TD6 branch SIGHT LINE (also on the approach: a car whose aim is already in the
 * branch must enter it through the mouth, not across the gore: London 252 -> 2163 hit the
 * branch's left rail at 29 deg and 219 units/tick). London's branches are long spans (~2200 units) on tight
 * bends (2247-2265 turns 61 deg): the +4 span aim (~10000 units ahead) lies across the inside
 * of the bend, so the line to it runs through the inner wall and the car drives into it (slot 5
 * at 2248, 9 ticks after the fork). On a TD6 branch, when the line from the car to the aim point
 * crosses a span edge outside 5..95% of the road, aim at the centre of that edge instead.
 * TD5RE_TD6_BRANCH_SIGHT=0 keeps the +4 aim. */
static int s_td6_branch_sight_on = -1;
/* the three knobs, read once per process at first use (env knobs are fixed for a run), so no
 * caller sees a compiled default before the race init that logs them */
static void za_knobs(void)
{
    if (s_td6_branch_route_on >= 0) return;
    s_branch_frame_on     = td5_env_int("TD5RE_AI_BRANCH_FRAME", 1, 0, 1);
    s_td6_branch_route_on = td5_env_int("TD5RE_TD6_BRANCH_ROUTE", 2, 0, 2);
    s_td6_branch_sight_on = td5_env_int("TD5RE_TD6_BRANCH_SIGHT", 1, 0, 1);
    s_branch_frame_with_line = td5_env_int("TD5RE_AI_BRANCH_FRAME_WITH_LINE", 0, 0, 1);
    TD5_LOG_I(LOG_TAG, "branch frame: TD5RE_AI_BRANCH_FRAME=%d, with the racing line on a TD5 track %s "
              "(TD5RE_AI_BRANCH_FRAME_WITH_LINE=%d)", s_branch_frame_on,
              s_branch_frame_with_line ? "too" : "off", s_branch_frame_with_line);
}
/* [round H HA item 2] The branch frame WITH the racing line on a TD5 track, per track. Round Z switched it off there
 * for Newcastle. Measured again (3 seeds x traffic 0 / 3, verify/zc_smart_line.py, stalls summed, line on in both):
 * Blue Ridge forward 19 -> 10 stalls with the frame (time -10.5% / 0.0%; without it the cars that take the branch at
 * 299 sit on its left wall at u 0.18 aiming at u 0.78), Newcastle forward 10 -> 5, Newcastle REVERSE 66 -> 90
 * (+11.8% with traffic), Tokyo REVERSE 33 -> 42 (+9.4%). So it is a list of the tracks where it measured better:
 * TD5RE_AI_BRANCH_FRAME_LINE_TRACKS, the racing line's key format ("3", "5r"), default "3" (Blue Ridge forward);
 * "none" = no track (round Z), TD5RE_AI_BRANCH_FRAME_WITH_LINE=1 still means every track. */
static int ai_branch_frame_line_track(void)
{
    static int s_key = -1, s_val = 0;
    const int key = (int)g_td5.track_index * 2 + (g_td5.reverse_direction ? 1 : 0);
    if (key != s_key) {
        const char *list = getenv("TD5RE_AI_BRANCH_FRAME_LINE_TRACKS");
        char want[16];
        size_t wl;
        const char *p;
        if (!list || !*list) list = "3";
        snprintf(want, sizeof want, "%d%s", (int)g_td5.track_index, g_td5.reverse_direction ? "r" : "");
        wl = strlen(want);
        s_key = key; s_val = 0;
        for (p = list; *p; ) {
            while (*p == ',' || *p == ' ') p++;
            if (!*p) break;
            if (strncmp(p, want, wl) == 0 && (p[wl] == ',' || p[wl] == ' ' || p[wl] == 0)) { s_val = 1; break; }
            while (*p && *p != ',') p++;
        }
        TD5_LOG_I(LOG_TAG, "branch frame with the racing line: track %s %s (TD5RE_AI_BRANCH_FRAME_LINE_TRACKS=%s)",
                  want, s_val ? "ON" : "off", list);
    }
    return s_val;
}
static int ai_td6_branch_rb(const char *actor, int sample_span, int row, int rb)
{
    int ring, raw;
    za_knobs();
    if (s_td6_branch_route_on != 1 || g_active_td6_level <= 0) return rb;   /* 2 = heading only */
    ring = td5_track_get_ring_length();
    if (ring <= 0) return rb;
    /* row = the route-table row the byte came from. Past the ring it is not a branch read
     * but classify_v2's wrap by the PHYSICAL span count (pre-existing; the original wraps
     * by the ring): the last 4 spans before the line sample span ring+1.. with byte 0.
     * Leave that as it was. */
    if (row < 0 || row >= ring) return rb;
    raw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    if (sample_span > ring) return 128;
    if (raw > ring) return td5_track_td6_branch_mouth_rb(raw, sample_span, rb);
    return rb;
}
/* [round Z ZA] the route heading of a car on a TD6 branch: the branch's own direction
 * (stock RIGHT.TRK carries it in the main rows beside a branch; TD6's carry the main
 * road, up to 61 deg off on London's turning branches). -1 = keep the table heading. */
static int ai_td6_branch_heading(const char *actor)
{
    int ring, raw;
    za_knobs();
    if (!s_td6_branch_route_on || g_active_td6_level <= 0) return -1;
    ring = td5_track_get_ring_length();
    raw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    if (ring <= 0 || raw <= ring) return -1;
    if (!g_actor_base || (int)((actor - g_actor_base) / 0x388) >= g_traffic_slot_base)
        return -1;                                   /* racers only; traffic keeps the table */
    return td5_track_td6_branch_heading(raw);
}

static int ai_route_byte(const uint8_t *table, int span, int k) {
    if (!table || span < 0) return 0;
    size_t sz  = (table == g_route_tables[1]) ? g_route_table_sizes[1]
                                              : g_route_table_sizes[0];
    size_t off = (size_t)(unsigned)span * 3u + (unsigned)k;
    if (off >= sz) {
        /* Out-of-range span: return the safe default (0) instead of reading
         * past the route table. One-shot WARN so a field occurrence is visible
         * without per-tick spam. This is the central guard for the
         * Courmayeur/Italy (level027) route-table OOB crash: that track's
         * LEFT/RIGHT.TRK are 1800 bytes (600 rows) while a branch-remapped
         * span_normalized can transiently exceed the table, and the original
         * tolerated the OOB read only because its route tables sit inside one
         * big game heap (no guard page). */
        static int s_route_oob_warned = 0;
        if (!s_route_oob_warned) {
            s_route_oob_warned = 1;
            TD5_LOG_W(LOG_TAG,
                "ai_route_byte: span=%d k=%d off=%lu past route table sz=%lu "
                "-> returning 0 (route-table OOB guard)",
                span, k, (unsigned long)off, (unsigned long)sz);
        }
        return 0;
    }
    return (int)table[off];
}

/* [STALE SPAN GUARD 2026-10-09] Would ai_route_byte(table, span, *) have to
 * clamp? Same size selection as ai_route_byte, so the two can never disagree.
 * Lets a call site emit its own, more specific diagnostic before taking the
 * safe default. A NULL table is NOT "out of range" here -- ai_route_byte
 * already returns 0 for it and that case has its own meaning (no route data). */
static int route_table_row_out_of_range(const uint8_t *table, int span) {
    size_t sz;
    if (!table) return 0;
    if (span < 0) return 1;
    sz = (table == g_route_tables[1]) ? g_route_table_sizes[1]
                                      : g_route_table_sizes[0];
    return ((size_t)(unsigned)span * 3u >= sz);
}

/* Public form of the guard above, for modules outside td5_ai.c that index a
 * route table directly (td5_physics_suspension.c's traffic heading delta). */
int td5_ai_route_span_valid(int32_t handle, int span) {
    const uint8_t *t = td5_ai_route_table(handle);
    if (!t) return 0;
    return !route_table_row_out_of_range(t, span);
}

/* [R1016 K] The route-table row an actor's heading is read from. The original
 * indexes it by the NORMALIZED span, i.e. the MAIN span a corridor runs beside; on
 * a generated track the table also carries one row per corridor span (the
 * corridor's own heading, tg_emit_routes), and a corridor that turns away from
 * the main road (a plaza's far arc) is exactly where the main row is wrong. */
static int16_t ai_route_row_for_actor(const char *actor) {
    int16_t sp = ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
    if (s_corr_on) {
        int raw  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int ring = td5_track_get_ring_length();
        if (ring > 0 && raw > ring) return (int16_t)raw;
    }
    return sp;
}

static int32_t ai_route_heading_for_actor(const int32_t *rs, const char *actor) {
    const uint8_t *rb = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
    int16_t sp = ai_route_row_for_actor(actor);
    if (rb && sp >= 0) {
        const int bh = ai_td6_branch_heading(actor);   /* [round Z ZA] */
        if (bh >= 0) return bh;
        return (((int)ai_route_byte(rb, sp, 1) * 0x102C) >> 8) & 0xFFF;
    }
    return 0;
}

/* ========================================================================
 * Module lifecycle
 * ======================================================================== */

int td5_ai_init(void) {
    memset(g_live_throttle, 0, sizeof(g_live_throttle));
    memset(g_route_state_storage, 0, sizeof(g_route_state_storage));
    memset(g_actor_route_steer_bias, 0, sizeof(g_actor_route_steer_bias));
    memset(g_actor_forward_track_component, 0, sizeof(g_actor_forward_track_component));
    memset(g_slot_state, 0, sizeof(g_slot_state));
    memset(g_traffic_recovery_stage, 0, sizeof(g_traffic_recovery_stage));
    memset(g_encounter_active, 0, sizeof(g_encounter_active));
    memset(g_script_bank_index, 0, sizeof(g_script_bank_index));
    memset(g_recovery_armed, 0, sizeof(g_recovery_armed));
    memset(g_recovery_ticks, 0, sizeof(g_recovery_ticks));
    memset(g_last_logged_opcode, 0xFF, sizeof(g_last_logged_opcode));
    g_encounter_tracked_handle = -1;
    g_encounter_cooldown = 0;
    g_encounter_enabled = 0;
    g_encounter_control_active_latch = 0;
    g_encounter_steer_bias_latch = 0;
    g_encounter_phase_flag = 0;
    cop_state_reset();
    g_active_actor_count = 6;
    g_lateral_avoidance_direction = 0;
    g_ai_frame_counter = 0;
    g_rb_behind_scale = 0x80;
    g_rb_ahead_scale = 0x80;
    g_rb_behind_range = 0x80;
    g_rb_ahead_range = 0x80;
    g_route_state_base = g_route_state_storage;
    g_actor_base = NULL;
    g_route_tables[0] = NULL;
    g_route_tables[1] = NULL;
    g_route_table_sizes[0] = 0;
    g_route_table_sizes[1] = 0;
    return 1;
}

void td5_ai_shutdown(void) {
    /* nothing to free -- all static */
}

/* Per-slot encounter latch accessor [CONFIRMED @ 0x00403180].
 * Original UpdatePlayerVehicleControlState gates the encounter-control branch
 * on a per-slot field at gActorSpecialEncounterActive[slot * 0x11c], NOT on
 * the global g_wantedModeEnabled. Without this distinction, the port routed
 * every Cop Chase frame into td5_ai_update_encounter_control, blocking the
 * player's throttle write to actor+0x33E. */
int td5_ai_is_encounter_active(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    return g_encounter_active[slot] != 0;
}

/* ========================================================================
 * Police chase — public API for the cosmetic layer (render/sound).
 *
 * These read the deterministic sim state computed in the AI tick. They are
 * pure queries (no sim writes) and are safe to call from the per-frame
 * render/audio path; the values are identical on every peer for any given
 * sim tick, but the consumers may further weight them by the LOCAL camera
 * (e.g. siren distance), which is purely cosmetic. ====================== */

/* 1 when `slot` is a cop currently engaged in a chase (pursuing or pulling a
 * caught target over). Gated by the POLICE option at the call sites. */
int td5_ai_cop_is_chasing(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    return g_cop_is_cop[slot] &&
           (g_cop_phase[slot] == COP_CHASING || g_cop_phase[slot] == COP_PULLOVER);
}

/* Steady strobe intensity for the cop-light glow over a chasing cop. The
 * marker's quad radii scale linearly with this, so 0x1000 is the wanted-mode
 * full size; cops use a larger value so the lights read clearly from a
 * distance (env TD5RE_COP_GLOW overrides). Stays steady (no decay) for the
 * whole chase. */
int td5_ai_cop_glow_intensity(int slot) {
    static int s_glow = -1;
    if (s_glow < 0) {
        const char *e = getenv("TD5RE_COP_GLOW");
        s_glow = e ? atoi(e) : 0x3000;     /* 3x the wanted-mode size */
        if (s_glow < 0x400)  s_glow = 0x400;
        if (s_glow > 0x8000) s_glow = 0x8000;
        TD5_LOG_I(LOG_TAG, "cop_glow intensity = 0x%X (env TD5RE_COP_GLOW)", s_glow);
    }
    /* [round H HH] a roadblock car keeps its light bar on (siren off: it never chases) */
    if (!td5_ai_cop_is_chasing(slot) && !td5_police_block_lit(slot)) return 0;
    return s_glow;
}

/* [round H HH] The racer `slot` is being chased (or pulled over) by cop `slot`'s chase: its target, else -1. */
int td5_ai_cop_target(int slot) {
    if (!td5_ai_cop_is_chasing(slot)) return -1;
    return g_cop_target[slot];
}

/* 1 when `slot` (racer OR traffic/cop) is in the broken-down state set by a
 * hard collision in td5_physics.c — used to emit smoke + keep it parked. */
int td5_ai_actor_is_broken_down(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    return g_actor_broken_down[slot] != 0;
}

/* 1 when `slot` is currently the target of some cop's chase. td5_physics.c uses
 * this so a hard crash by a chased racer flags it broken-down (ending the
 * pursuit) without flagging ordinary racers who merely bumped something. */
int td5_ai_actor_is_pursued(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    /* [MULTI-COP 2026-06-29] A target may be pursued by MORE THAN ONE cop at once
     * now (the single g_actor_pursued_by[] slot was removed). Scan the cops so this
     * stays correct regardless of how many are chasing: pursued == ANY cop is
     * actively chasing / pulling over this slot.
     *
     * Scoped to TRAFFIC-slot cops (>= g_traffic_slot_base) — exactly the set the
     * removed g_actor_pursued_by[] tracked. The MP cop-chase mode uses player-slot
     * cops that never set that field, so they were never reported pursued here;
     * keeping the lower bound preserves that (no change to the MP cop path). */
    for (int k = g_traffic_slot_base; k < TD5_MAX_TOTAL_ACTORS; k++) {
        if (g_cop_is_cop[k] &&
            (g_cop_phase[k] == COP_CHASING || g_cop_phase[k] == COP_PULLOVER) &&
            g_cop_target[k] == slot)
            return 1;
    }
    return 0;
}

/* 1 when `slot` is a cop car (any phase, incl. idle-cruising). td5_render.c
 * uses this to draw the dedicated police mesh over the slot so cops look like
 * cops in traffic, not ordinary cars. */
int td5_ai_actor_is_cop(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    return g_cop_is_cop[slot] != 0;
}

/* [#5 2026-06-20] Wrecks are PERMANENT by default: a totalled traffic/cop car
 * never drives itself again — it sits and smokes until the slot is recycled out
 * by distance (td5_ai_recycle_traffic_actor clears the flag). Set
 * TD5RE_WRECK_PERMANENT=0 to restore the old timed recovery (cop_smoke_ticks
 * then drives again). */
static int wreck_permanent_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_WRECK_PERMANENT");
    }
    return s;
}

/* [FIX 2026-07-07] A COP that crashes must NOT become a permanent wreck. Under
 * the permanent-wreck rule a cop that rams the player and crashes (the common
 * case) parks forever and the chase dies with no re-engage ("police get broken
 * down"). Default ON: cop slots get a self-clearing recovery timer (like racers)
 * instead of ticks=-1, so a crashed cop recovers and can chase again. Regular
 * (non-cop) traffic keeps the faithful permanent wreck. TD5RE_COP_WRECK_RECOVER=0
 * restores the old permanent-cop behaviour. */
static int cop_wreck_recover_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_COP_WRECK_RECOVER"); }
    return s;
}
/* Ticks (@30Hz) a wrecked cop stays down before self-recovering. Default 150
 * (~5s), overridable via TD5RE_COP_WRECK_TICKS. */
static int cop_wreck_recover_ticks(void) {
    static int v = -1;
    if (v < 0) { v = td5_env_int("TD5RE_COP_WRECK_TICKS", 150, 30, 900); }
    return v;
}

/* Flag an actor as broken down (a wreck). Called from the physics collision
 * response on a hard V2V / wall impact for traffic and cop slots. Idempotent
 * while already broken. Player/AI racer slots are left to the existing crash-fx
 * path (this is for traffic/cops; for a pursued racer it only ends the chase).
 * Permanent by default (ticks = -1); see wreck_permanent_enabled(). */
void td5_ai_mark_actor_broken_down(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    g_actor_broken_down[slot] = 1;
    /* [COP RE-CHASE FIX 2026-06-27] A RACER/PLAYER slot must NEVER be flagged a
     * PERMANENT wreck. For a racer this flag's only job is to END an in-progress
     * cop chase (the scheduler ends the pursuit when g_actor_broken_down[tgt]
     * is set); racers are never parked/smoked/immobilised by it (see
     * cop_tick_broken_down). But racer slots are never recycled by distance
     * (only traffic >= g_traffic_slot_base is), and cop_tick_broken_down never
     * decrements a negative (permanent) timer — so a permanent flag here would
     * stay set for the WHOLE race, and the acquire loop's
     * `if (g_actor_broken_down[c]) continue;` would then make EVERY future cop
     * skip that car. Result: a player who crashes hard while being chased gets
     * pursued exactly once, then no cop ever chases them again (the reported
     * MP-splitscreen "first cop chase then no more" bug; the cop's own ramming
     * makes a crash-during-chase the common case). Give racers a short
     * self-clearing timer (cop_smoke_ticks) so the chase ends, then the car is
     * chaseable again. Traffic/cops keep the permanent-until-recycled wreck. */
    if (slot < g_traffic_slot_base) {
        g_actor_broken_ticks[slot] = (int16_t)g_td5.ini.cop_smoke_ticks;
        TD5_LOG_I(LOG_TAG,
                  "mark_broken_down: RACER slot=%d -> transient %d ticks "
                  "(chase ends, re-chaseable after timer; never a permanent wreck)",
                  slot, g_td5.ini.cop_smoke_ticks);
        return;
    }
    if (g_cop_is_cop[slot] && cop_wreck_recover_enabled()) {
        /* [FIX 2026-07-07] Cop -> self-clearing recovery timer (never permanent),
         * so a crashed cop rejoins the chase instead of parking for the race. */
        g_actor_broken_ticks[slot] = (int16_t)cop_wreck_recover_ticks();
    } else {
        g_actor_broken_ticks[slot] = wreck_permanent_enabled()
            ? (int16_t)-1
            : (int16_t)g_td5.ini.cop_smoke_ticks;
    }
    /* [DIAG 2026-07-07] A traffic/cop slot just wrecked. For a COP this is the
     * "police get broken down and the chase dies" symptom — log the slot, its
     * chase phase at the moment it wrecked, and whether the wreck is permanent
     * (never self-recovers; only distance-recycling frees the slot) or timed. */
    TD5_LOG_I(LOG_TAG,
              "mark_broken_down: %s slot=%d -> %s wreck (ticks=%d)%s",
              (g_cop_is_cop[slot] ? "COP" : "TRAFFIC"), slot,
              (g_actor_broken_ticks[slot] < 0 ? "PERMANENT" : "timed-recover"),
              (int)g_actor_broken_ticks[slot],
              (g_cop_is_cop[slot] && g_cop_phase[slot] != COP_IDLE)
                  ? " [WHILE CHASING -> chase ends; recovers + can re-engage]" : "");
}

/* [RESET-CAR REPAIR 2026-06-29] Clear the broken-down/parked state for `slot`.
 * Called by the manual stuck-recovery (reset-car) path so a knocked-out racer is
 * no longer treated as wrecked by the cop-chase scheduler / render smoke. Health
 * itself is restored separately in td5_damage_repair_actor — both are needed to
 * fully un-stick a knocked-out car. */
void td5_ai_clear_actor_broken_down(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (!g_actor_broken_down[slot] && g_actor_broken_ticks[slot] == 0) return;
    g_actor_broken_down[slot]  = 0;
    g_actor_broken_ticks[slot] = 0;
    TD5_LOG_I(LOG_TAG, "clear_broken_down: slot=%d (manual reset recovery)", slot);
}

/* [ROUND 1024 H] Drop `slot`'s scripted recovery program (the blind steer-lock / reverse-forward
 * shuffle) and release the wheel. Used when a wedged AI car is put back on the road, so it does
 * not resume the dead script on the next tick. */
void td5_ai_cancel_recovery_script(int slot)
{
    int32_t *rs;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    rs = td5_ai_get_route_state(slot);
    if (!rs) return;
    rs[RS_SCRIPT_BASE_PTR] = 0;
    rs[RS_SCRIPT_IP]       = 0;
    rs[RS_SCRIPT_FLAGS]    = 0;
    g_recovery_ticks[slot] = 0;
}

/* [round Z ZB] see td5_ai.h. The numbers are the roam driver's (F7): RA_STEER_CLAMP 0x18000, reverse -0xC0. */
int32_t td5_ai_command_reverse_out(TD5_Actor *a, int herr12)
{
    const int32_t sc = herr12 > 0 ? -0x18000 : 0x18000;
    a->steering_command       = sc;
    a->encounter_steering_cmd = (int16_t)(-0xC0);
    a->brake_flag = 0; a->handbrake_flag = 0; a->throttle_state = 0;
    return sc;
}

/* Nearest chasing cop to the given listener world position (24.8 fixed), or
 * -1 if none. td5_sound.c uses this to drive the (single) siren channel from
 * the closest active chase, then attenuates by that cop's distance. */
int td5_ai_nearest_chasing_cop(int32_t listener_x, int32_t listener_z) {
    int best = -1;
    int64_t best_d2 = 0;
    if (!g_actor_base) return -1;
    for (int s = 0; s < TD5_MAX_TOTAL_ACTORS; s++) {
        if (!td5_ai_cop_is_chasing(s)) continue;
        /* [#R12 2026-06-19] Only sound the siren when a cop is chasing a HUMAN
         * player's car, not an AI opponent — otherwise the player heard a siren
         * "despite not being on a chase" (a cop was pursuing a nearby AI).
         * g_slot_state[tgt]==1 marks a human racer slot; cop targets are always
         * racer slots (< TD5_MAX_RACER_SLOTS). */
        int tgt = g_cop_target[s];
        if (tgt < 0 || tgt >= TD5_MAX_RACER_SLOTS || g_slot_state[tgt] != 1)
            continue;
        char *a = actor_ptr(s);
        int64_t dx = (int64_t)ACTOR_I32(a, ACTOR_WORLD_POS_X) - listener_x;
        int64_t dz = (int64_t)ACTOR_I32(a, ACTOR_WORLD_POS_Z) - listener_z;
        int64_t d2 = dx * dx + dz * dz;
        if (best < 0 || d2 < best_d2) { best = s; best_d2 = d2; }
    }
    return best;
}

/* [FIX 2026-05-24 OVERSIGHT: missing-gates-and-arrest-counter; orig 0x0043D690
 * AwardWantedDamageScore]
 * [FIX 2026-05-24 wanted-scoring-writer; orig 0x0043D329 / 0x0043D6A0]
 *
 * Mirror port of DAT_004bf518 — orig "wanted-damage scoring suppressed" flag.
 * Ghidra writer audit (TD5_d3d.exe, pool1, 2026-05-24): the variable has
 * exactly ONE writer (InitializeWantedHudOverlays @ 0x0043D329 writing 0)
 * and ONE reader (this gate @ 0x0043D6A0 testing `== 0`). No code path in
 * the orig binary ever sets it to 1, so the gate is permanently open and
 * the variable is effectively a vestigial debug/cheat-disable hook.
 *
 * Port semantic: 1 = scoring ENABLED (gate open, default), 0 = suppressed.
 * Default 1 mirrors orig's "always-on" runtime behaviour byte-for-byte.
 * Kept as a named static so future debug toggles can flip it; no writer to
 * wire from orig because none exists. */
static int s_wanted_scoring_enabled = 1;

/* Slot whose damage bar the HUD currently shows — mirrors
 * g_wantedDamageHudOverlayCount @ 0x004bf504 (orig .data init -1, reset to -1
 * by InitializeWantedHudOverlays). Set to the last-rammed suspect on first
 * contact and used as the first-hit-vs-rehit discriminator. The HUD reads it
 * via td5_ai_get_wanted_overlay_slot() to float the DAMAGE bar over that car.
 *
 * [FIX 2026-05-30 cop-chase] Previously a function-local static here that the
 * HUD never saw (hud_wanted_active_slot() hardcoded 0), so the damage bar only
 * tried to render over slot 0 (the player/cop) — which never takes ram damage
 * — and therefore never appeared. Promoted to file scope + exposed. */
static int s_wanted_hud_overlay_slot = -1;

/* Accessor for the HUD damage-bar gate. Returns the last-rammed suspect slot
 * (1..5) or -1 when none has been hit yet. */
int td5_ai_get_wanted_overlay_slot(void) { return s_wanted_hud_overlay_slot; }

/* Reset per-race cop-chase transient state (mirrors the -1 reset in
 * InitializeWantedHudOverlays @ 0x0043D2D0). */
void td5_ai_reset_wanted_state(void) {
    s_wanted_hud_overlay_slot = -1;
    /* [COP CHASE HUD 2026-06-27] Clear the per-suspect collision-arrow and the
     * per-cop siren-warning timestamps so a stale tick from a previous race
     * can't flash an arrow / reminder at the next race's start. */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        g_wanted_hit_tick[i]       = TD5_AI_NO_HIT_TICK;
        g_cop_siren_warn_tick[i]   = TD5_AI_NO_HIT_TICK;
    }
}

/* Award damage to a cop slot on player<->cop collision.
 * Mirrors AwardWantedDamageScore @ 0x43D690 [CONFIRMED]:
 *   - Multiple early-out gates (impact_mag, scoring-enabled flag, target tracker)
 *   - First-hit vs re-hit branching:
 *       first hit → reset message timer, choose random message, no decrement
 *       re-hit   → decrement state, increment arrest counter, bump timer
 *   - Decrement: 0x400 if impact_mag > 20000, else 0x200.
 *   - Clamp to [0, 0x1000].
 *   - When state reaches 0, cop AI is frozen (arrested).
 * Called from td5_physics.c when player (slot 0) collides with a cop. */
/* [COP CHASE ARREST 2026-06-25] Returns 1 when THIS hit completed the arrest (the
 * suspect's wanted damage just reached 0), else 0. The physics caller uses it to
 * fire the strong short arrest jolt on both the cop and the busted suspect.
 * `suspect_slot` is the rammed SUSPECT; `cop_slot` the COP that rammed it — the
 * arrest is credited to the actual ramming cop (per-cop tally in multi-cop) and
 * the suspect's arrest time stamped. [MP COP CHASE results 2026-06-25] */
int td5_ai_wanted_cop_hit(int cop_slot, int suspect_slot, int32_t impact_mag) {
    int16_t dec, cur;
    char *actor;

    /* `suspect_slot` is the rammed SUSPECT; `cop_slot` is the COP that rammed it
     * (the caller in td5_physics.c resolves which is which). Crediting the actual
     * ramming cop — rather than the single representative cop — is what makes a
     * MULTI-cop chase award each cop their OWN arrest tally (the cop-chase
     * results screen lists per-cop arrests). [MP COP CHASE results 2026-06-25] */
    /* [TRAFFIC GATE DRIFT 2026-08-20] Racer slots only — g_traffic_slot_base,
     * not the stale TD5_MAX_RACER_SLOTS (see td5_game_cop_chase_is_suspect).
     * Belt-and-braces: the caller's is_cop/is_suspect pair now rejects traffic,
     * but this is the single entry point that mutates wanted damage/score state,
     * so it validates its own indices too. */
    if (suspect_slot < 0 || suspect_slot >= g_traffic_slot_base) return 0;
    if (cop_slot < 0 || cop_slot >= g_traffic_slot_base) return 0;

    /* Gate 1 [orig 0x0043D690 entry]: impact must be material (> 9999). */
    if (impact_mag <= 9999) return 0;

    /* Gate 2 [orig 0x0043D6A0 test on DAT_004bf518]: scoring-enabled flag. */
    if (s_wanted_scoring_enabled == 0) return 0;

    /* Gate 3 [orig 0x0043D6B4]: never damage a cop. The caller already passes a
     * non-cop suspect, but guard against a cop-vs-cop accidental collision. */
    if (td5_game_cop_chase_is_cop(suspect_slot)) return 0;

    /* [COP CHASE HUD 2026-06-27] Record this material crash so the bust ARROW
     * shows over THIS suspect for a short window. The indicator is otherwise
     * hidden (user: the arrow should only appear when you crash into a car, not
     * persistently over every suspect). Set on first-hit AND re-hit, and BEFORE
     * the siren gate below so the arrow appears on a crash even when the siren
     * is off (it just won't make arrest progress). */
    g_wanted_hit_tick[suspect_slot] = g_td5.simulation_tick_counter;

    /* [COP CHASE SIREN GATE 2026-06-27, PORT-ONLY] In LOCAL MP cop chase a cop
     * can only ARREST a suspect while its SIREN is ON. If the ramming cop's
     * siren is off, credit no damage/arrest and flash a "TURN ON YOUR SIREN"
     * reminder on that cop's pane instead. The original arrest path has NO siren
     * check [CONFIRMED @ 0x0043D690]; this is a requested gameplay rule scoped to
     * MP cop chase so SP wanted mode + netplay keep faithful behaviour. */
    {
        int mp_cop_chase = (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE &&
                            !g_td5.network_active);
        if (mp_cop_chase && !td5_sound_cop_siren_is_on(cop_slot)) {
            g_cop_siren_warn_tick[cop_slot] = g_td5.simulation_tick_counter;
            TD5_LOG_I(LOG_TAG,
                      "wanted_no_siren: cop=%d rammed suspect=%d siren OFF — no "
                      "arrest, siren reminder shown", cop_slot, suspect_slot);
            return 0;
        }
    }

    /* [round VC 2026-11-09] Count the ram for the cop-chase results ("who you
     * rammed"): every material hit past the siren gate, first hit included. */
    td5_game_add_wanted_ram(suspect_slot);

    /* First-hit-vs-rehit branch [orig 0x0043D6D8]: if the HUD overlay was
     * NOT pointing at this suspect last frame, this is a "first hit" — reset
     * the wanted-message banner, choose a random message, and return
     * WITHOUT applying any damage decrement. */
    if (s_wanted_hud_overlay_slot != suspect_slot) {
        s_wanted_hud_overlay_slot = suspect_slot;
        g_wanted_msg_timer        = 0;
        /* Orig picks rand() & 7 over the 8 wanted-message pairs (table
         * @ 0x474038) [CONFIRMED @ 0x0043D6F? — DAT_004bf508 = rand() & 7]. */
        g_wanted_msg_index = rand() & 7;
        TD5_LOG_I(LOG_TAG,
                  "wanted_first_hit: suspect=%d cop=%d msg_idx=%d impact=%d",
                  suspect_slot, cop_slot, g_wanted_msg_index, (int)impact_mag);
        return 0;
    }

    /* Re-hit path [orig 0x0043D6F8 onward]: only a suspect with health left
     * can take damage. Light hit (force 10k..20k) = -0x200 + 10 pts; heavy
     * hit (>20k) = -0x400 + 20 pts; the hit that depletes health adds the
     * +50 kill bonus and bumps the bust counter. Score accrues to the
     * ramming cop. */
    if (g_wanted_damage_state[suspect_slot] <= 0) {
        /* Already busted — no further damage/score (orig gate `health > 0`). */
        return 0;
    }
    dec = (impact_mag > 20000) ? (int16_t)0x400 : (int16_t)0x200;
    int points = (dec == (int16_t)0x200) ? 10 : 20;
    cur = g_wanted_damage_state[suspect_slot] - dec;
    int killed = 0;
    if (cur <= 0) {
        cur = 0;
        points += 50;          /* kill bonus [orig 0x0043D720] */
        killed = 1;
    }
    if (cur > 0x1000) cur = 0x1000;   /* upper clamp [orig] */
    g_wanted_damage_state[suspect_slot] = cur;

    /* Award ram points + (on bust) the kill to the COP that did the ramming so
     * the HUD score and the per-cop arrests column populate. */
    td5_game_add_wanted_score(cop_slot, points);
    if (killed) {
        td5_game_add_wanted_kill(cop_slot);
        /* Stamp this suspect's time of arrest for the cop-chase results screen
         * (shown there as '-' if a suspect never gets stamped). */
        td5_game_set_arrest_time(suspect_slot);
    }

    TD5_LOG_I(LOG_TAG,
              "wanted_damage: suspect=%d cop=%d new_state=%d dec=%d impact=%d "
              "pts=%d killed=%d",
              suspect_slot, cop_slot, (int)cur, (int)dec, (int)impact_mag, points, killed);

    if (killed) {
        /* Suspect busted: freeze AI — matches original gate at 0x436E1D */
        actor = actor_ptr(suspect_slot);
        if (actor) {
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
            ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
        }
        TD5_LOG_I(LOG_TAG, "wanted_arrest: suspect slot=%d arrested by cop=%d", suspect_slot, cop_slot);
        /* [MP COP CHASE INFECT 2026-06-25] In INFECT mode the bust still scores
         * above, but the suspect is then CONVERTED into a cop (random police car)
         * rather than staying parked. Queue it; the heavy car-swap runs at a safe
         * point next frame (td5_game_process_pending_infections). No-op when the
         * INFECT toggle is off, so the classic park-on-arrest path is unchanged. */
        td5_game_infect_request(suspect_slot);
    }
    return killed;
}

void td5_ai_bind_actor_table(void *actor_base) {

    g_actor_base = (char *)actor_base;
    g_route_state_base = g_route_state_storage;
    g_route_data = g_route_state_base;
}

/* [STALE SPAN FIX 2026-10-09] Drop every actor's per-track position when the
 * span space changes (a new STRIP.DAT is loaded).
 *
 * An actor's track fields (+0x80 span_raw, +0x82 span_normalized, +0x84 accum,
 * +0x86 high-water, +0x8C sub-lane) are INDICES into the CURRENT track's
 * per-span tables, and nothing in the race-init order invalidates them when the
 * track underneath changes:
 *
 *   td5_game.c:3506  step 4  td5_asset_load_level()      <- new track installed
 *   td5_game.c:4094  step 11 memset(s_actor_memory,...)  <- actors finally zeroed
 *
 * Between those two steps the actors still carry the PREVIOUS race's spans, and
 * the loader itself consumes them: td5_track_load_routes() installs the new
 * LEFT/RIGHT.TRK and td5_ai_set_route_tables() immediately runs
 * td5_ai_refresh_route_state() over every slot, which reaches
 * td5_ai_classify_track_offset_clamp_v2() and indexes the NEW route table with
 * the OLD span. The byte-faithful wrap there subtracts the span count exactly
 * ONCE (`if (count > 0 && count <= i) i = i - count + 4;`), so a span that is
 * more than one track-length out of range never comes back inside it.
 *
 * Field case (round 1011): race 1 on Blue Ridge (level017, 3109-span ring) left
 * an actor at span 2647; race 2 on the La Plata geo track (level091, 1246 spans,
 * a 3738-byte route table) wrapped that to row 1405 and read route_bytes[4215]
 * -> 0xC0000005 at td5_ai.c:3429, during the load, before step 11 could run.
 *
 * Called from td5_track_load_strip() — the exact point where every previously
 * valid span becomes meaningless, and the one place every track-load path
 * (race init, auto track, geo BUILD, the placeholder load) goes through.
 *
 * On the FIRST load of a session this is a no-op: g_actor_base is still NULL
 * (td5_ai_bind_actor_table runs at init step 11) and the actor pool is a
 * zero-initialised static either way, so nothing observable changes and the
 * golden traces are unaffected. g_active_actor_count is deliberately LEFT
 * ALONE: the load-time refresh keeps running exactly as before, it just reads
 * span 0 instead of a stale span. */
void td5_ai_invalidate_actor_track_state(void) {
    int slot;
    int cleared = 0;
    int max_seen = 0;

    if (!g_actor_base) return;   /* nothing bound yet -> nothing stale */

    for (slot = 0; slot < TD5_MAX_TOTAL_ACTORS; ++slot) {
        char *actor = actor_ptr(slot);
        {
            int span = (int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
            if (span > max_seen) max_seen = span;
            if (span != 0 || ACTOR_I16(actor, ACTOR_SPAN_RAW) != 0) cleared++;
        }
        ACTOR_I16(actor, ACTOR_SPAN_RAW)        = 0;
        ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED) = 0;
        ACTOR_I16(actor, ACTOR_SPAN_ACCUM)      = 0;
        ACTOR_I16(actor, ACTOR_SPAN_HIGH_WATER) = 0;
        ACTOR_I8 (actor, ACTOR_SUB_LANE_INDEX)  = 0;
    }

    if (cleared > 0) {
        TD5_LOG_I(LOG_TAG,
                  "track load: invalidated stale track state on %d actor slot(s) "
                  "(highest stale span_normalized=%d)", cleared, max_seen);
    }
}

void td5_ai_set_route_tables(const uint8_t *left_route, size_t left_size,
                             const uint8_t *right_route, size_t right_size) {
    g_route_tables[0] = left_route;
    g_route_table_sizes[0] = left_size;
    g_route_tables[1] = right_route;
    g_route_table_sizes[1] = right_size;
    td5_ai_refresh_route_state();
}

/**
 * Correct an AI actor's spawn heading to match the LEFT.TRK route byte.
 *
 * Problem: td5_track_compute_heading writes a geometry-derived heading that
 * is ~1050 angle units off from what the LEFT.TRK route byte expects.  This
 * causes td5_ai_update_track_behavior to enter the recovery-script loop on
 * every tick from the very first frame because hdelta > 0x320 (800 decimal)
 * is immediately true.  With v=0 the bicycle model cannot generate yaw
 * torque, so the script never successfully turns the car, and the recovery
 * fires forever → throttle stays 0 → cop never moves.
 *
 * Fix: after compute_heading seeds the yaw accumulator from geometry, re-seed
 * it from the route-byte heading instead.  route_bytes[span*3+1] encodes the
 * expected 12-bit heading as route_heading = (rb * 0x102C) >> 8.  Writing
 * that value to ACTOR_YAW_ACCUM (shift left 8 to match the 20-bit accum
 * convention) places the car at exactly the heading the route cascade expects,
 * suppressing the recovery check.
 *
 * Called from td5_game.c immediately after td5_track_compute_heading() for
 * AI racer slots (state == 0).  Only acts when the route table is available.
 *
 * [CONFIRMED need @ race.log "recovery: slot=1 hdelta=0x41A heading=0xB90
 *  route=0xFAA" — same delta for every tick of the race, car never moves]
 */
void td5_ai_correct_spawn_heading(int slot) {
    int32_t *rs;
    const uint8_t *route_bytes;
    int16_t span;
    int32_t rb, route_heading;
    char *actor;

    if (slot < 0 || slot >= g_traffic_slot_base || !g_route_state_base)
        return;

    rs = route_state(slot);
    if (!rs) return;

    actor = actor_ptr(slot);
    span = ACTOR_I16(actor, ACTOR_SPAN_RAW);
    if (span < 0) return;

    route_bytes = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
    rb = ai_route_byte(route_bytes, span, 1);

    if (route_bytes && rb >= 4) {
        /* Primary path: derive the spawn heading from the route byte.
         * Same formula as ai_route_heading_for_actor [CONFIRMED @ td5_ai.c:305]:
         * route_heading = (rb * 0x102C) >> 8.  (rb < 4 is a junction-zone
         * sentinel that can't encode a heading; route_bytes==NULL is a track
         * that shipped without LEFT/RIGHT.TRK — both fall through below.) */
        route_heading = ((rb * 0x102C) >> 8) & 0xFFF;

        TD5_LOG_I(LOG_TAG,
                  "correct_spawn_heading: slot=%d span=%d rb=%d geom_yaw=%d route_yaw=%d",
                  slot, (int)span, (int)rb,
                  (ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8) & 0xFFF,
                  route_heading);

        /* Write route heading to the 20-bit yaw accumulator (<<8 = 12→20 bit) */
        ACTOR_I32(actor, ACTOR_YAW_ACCUM) = route_heading << 8;
        return;
    }

    /* [S21 DEFENSIVE FALLBACK 2026-06-05] No usable route byte (route-less
     * track, or a junction-sentinel span where rb < 4).  Previously this
     * returned early and left the geometry yaw from td5_track_compute_heading,
     * which on TD6 tracks lands ~90° off the real travel direction (TD6's
     * in-span vertex layout differs from TD5's) — the AI then accelerates
     * sideways into a wall and stalls "in the middle of the road".  Instead,
     * derive the heading from the track CENTERLINE TANGENT: sample the
     * centerline world XZ at the spawn span and 4 spans ahead and take atan2 of
     * the delta.  The tangent is layout-independent, so the car faces down-track
     * regardless of vertex layout or missing route data.
     *
     * Yaw convention: ACTOR_YAW_ACCUM stores heading12 << 8 with NO baseline.
     * Every reader masks and compares it bare — physics body-frame projection
     * (td5_physics.c forward = (sin h, cos h)), the cop heading error at
     * td5_ai.c:7043, and all three hdelta sites, where the paired -0x800 terms
     * cancel mod 0x1000 (td5_ai.c:5867-5869).  The route_heading path above
     * likewise writes route_heading << 8 with no offset.
     *
     * [+0x800 REMOVED 2026-08-15] This fallback used to write (tangent+0x800),
     * on the belief that storage carried a +0x800 baseline.  It does not: the
     * dx/dz here is ALREADY the forward centreline delta (span s0 -> s0+4
     * below), unlike td5_track_compute_heading, whose +0x800 legitimately flips
     * a BACKWARD-pointing vertex-row difference into the travel direction.  So
     * the old code seeded every fallback car 180 deg backward.  Confirmed by
     * the Edinburgh evidence recorded at td5_game.c:4245-4250 (level016 STRIPB
     * spans 53-119 rb=0, geom 0x000 = north/correct, fallback yielded 0x800 =
     * south); that was worked around by EXCLUDING native P2P-reverse tracks at
     * the call site rather than by fixing the offset. */
    {
        int span_count = td5_track_get_span_count();
        int s0 = (int)span;
        int s1, x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        if (span_count <= 1) return;
        s1 = (s0 + 4) % span_count;     /* 4 spans ahead, matching AI lookahead */
        if (td5_track_sample_target_point(s0, 128, &x0, &z0, 0) &&
            td5_track_sample_target_point(s1, 128, &x1, &z1, 0)) {
            int32_t dx = (int32_t)(x1 - x0) >> 8;   /* 24.8 FP -> integer */
            int32_t dz = (int32_t)(z1 - z0) >> 8;
            int32_t tangent = ai_angle_from_vector(dx, dz) & 0xFFF;
            int32_t yaw12   = tangent;
            TD5_LOG_I(LOG_TAG,
                      "correct_spawn_heading: slot=%d span=%d TANGENT fallback "
                      "(rb=%d no usable route byte) geom_yaw=%d tangent_yaw=%d dx=%d dz=%d",
                      slot, (int)span, (int)rb,
                      (ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8) & 0xFFF, yaw12, dx, dz);
            ACTOR_I32(actor, ACTOR_YAW_ACCUM) = yaw12 << 8;
        }
    }
}


int td5_ai_traffic_route_chain_on(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_ROUTE_CHAIN");
        TD5_LOG_I(LOG_TAG, "traffic route chain: TD5RE_TRAFFIC_ROUTE_CHAIN=%d (%s)", s,
                  s ? "every actor, as UpdateRaceActors 0x00436A70" : "racers only (2026-05-16 gate)");
    }
    return s;
}

void td5_ai_refresh_route_state(void) {
    int slot_count = g_active_actor_count;

    if (!g_route_state_base || !g_actor_base) {
        return;
    }

    if (slot_count < 0) {
        slot_count = 0;
    }
    if (slot_count > TD5_MAX_TOTAL_ACTORS) {
        slot_count = TD5_MAX_TOTAL_ACTORS;
    }

    for (int slot = 0; slot < slot_count; ++slot) {
        td5_ai_refresh_route_state_slot(slot);
    }
}

/* ========================================================================
 * UpdateActorTrackBounds @ 0x004366E0 (port byte-faithful)
 *
 * Samples the actor's four wheel-contact probe positions (+0x90 .. +0xB7,
 * stride 0x0C) against the actor's current span_raw, stores the four progress
 * dwords into route_state scratch slots 10..13, computes min/max into RS[5]
 * and RS[6], copies RS[7]=RS[11] / RS[8]=RS[10], and caches signed offsets
 * (computed against both LEFT and RIGHT route tables at the min/max progress)
 * into RS_RIGHT_BOUNDARY_A/B (0x10/0x11) and RS_RIGHT_EXTENT_A/B (0x12/0x13).
 *
 * The min/max + four signed-offset writes are consumed by the per-slot
 * bias-clamp chain at 0x00436BFE-0x00436E50 and ultimately drive the four
 * boundary writebacks (RS_LEFT/RIGHT_BOUNDARY + RS_ACTIVE_LOWER/UPPER_BOUND).
 * ======================================================================== */
static void td5_ai_update_actor_track_bounds(int slot) {
    int32_t *rs;
    char *actor;
    int span_raw;
    int span_norm;
    int32_t progress[4];
    int32_t min_p, max_p;
    const uint8_t *left_table  = g_route_tables[0];
    const uint8_t *right_table = g_route_tables[1];

    if (!g_route_state_base || !g_actor_base ||
        slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) {
        return;
    }

    rs    = route_state(slot);
    actor = actor_ptr(slot);
    span_raw  = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    span_norm = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);

    /* Four wheel-contact probe ComputeTrackSpanProgress calls.
     * [CONFIRMED @ 0x004366E0-0x00436749] — actor+0x90, +0x9C, +0xA8, +0xB4. */
    {
        const int probe_offsets[4] = {
            ACTOR_PROBE_FL_BASE, ACTOR_PROBE_FR_BASE,
            ACTOR_PROBE_RL_BASE, ACTOR_PROBE_RR_BASE
        };
        for (int i = 0; i < 4; ++i) {
            int32_t *probe = (int32_t *)(actor + probe_offsets[i]);
            int64_t prog64 = td5_track_compute_span_progress(span_raw, probe);
            progress[i] = (int32_t)(uint32_t)(prog64 & 0xFFFFFFFFu);
            rs[10 + i] = progress[i];  /* RS scratch 10..13 = g_rs_probe_progress_slot0_p0 (0x004afb88..94) */
        }
    }

    /* min/max scan + copy [CONFIRMED @ 0x00436798-0x004367DD]:
     *   min  = clamp init 0x10000, max = init -0x10000
     *   RS[5] = min, RS[6] = max
     *   RS[7] = RS[11] (probe_FR progress)
     *   RS[8] = RS[10] (probe_FL progress) */
    min_p =  0x10000;
    max_p = -0x10000;
    for (int i = 0; i < 4; ++i) {
        if (progress[i] < min_p) min_p = progress[i];
        if (progress[i] > max_p) max_p = progress[i];
    }
    rs[5] = min_p;
    rs[6] = max_p;
    rs[7] = progress[1];
    rs[8] = progress[0];

    /* Four signed-offset writes [CONFIRMED @ 0x004367E0-0x00436878]:
     *   RS[0x10] = signed_offset(span_raw, min, LEFT[span_norm*3])
     *   RS[0x11] = signed_offset(span_raw, max, LEFT[span_norm*3])
     *   RS[0x12] = signed_offset(span_raw, min, RIGHT[span_norm*3])
     *   RS[0x13] = signed_offset(span_raw, max, RIGHT[span_norm*3])
     *
     * NB: the route_byte read is keyed on span_normalized (not span_raw)
     * — the original reads actor->field_0x82, never +0x80, in this block. */
    {
        int route_byte_left  = 0;
        int route_byte_right = 0;
        /* [CRASH FIX 2026-06-14 #20] Bound the route-table index. The original
         * relied on span_norm always being normalized into the ring (< route rows);
         * a malformed / mis-offset branch jump table could leak an out-of-ring span
         * here and read past the ring-sized LEFT/RIGHT.TRK tables. Clamp like the
         * other route-table reads (see ~lines 4122/6659). */
        if (left_table && span_norm >= 0 &&
            (size_t)(unsigned)span_norm * 3u < g_route_table_sizes[0]) {
            route_byte_left  = (int)left_table[(size_t)(unsigned)span_norm * 3u];
        }
        if (right_table && span_norm >= 0 &&
            (size_t)(unsigned)span_norm * 3u < g_route_table_sizes[1]) {
            route_byte_right = (int)right_table[(size_t)(unsigned)span_norm * 3u];
        }
        rs[RS_RIGHT_BOUNDARY_A] =
            td5_track_compute_signed_offset(span_raw, min_p, route_byte_left);
        rs[RS_RIGHT_BOUNDARY_B] =
            td5_track_compute_signed_offset(span_raw, max_p, route_byte_left);
        rs[RS_RIGHT_EXTENT_A] =
            td5_track_compute_signed_offset(span_raw, min_p, route_byte_right);
        rs[RS_RIGHT_EXTENT_B] =
            td5_track_compute_signed_offset(span_raw, max_p, route_byte_right);
    }
}

/* ========================================================================
 * ClassifyTrackOffsetClamp @ 0x004368A0 (port byte-faithful)
 *
 * Samples the planned look-ahead position 4 spans forward (with
 * junction-table remapping when self is on the RIGHT route) and projects it
 * onto the next span. Returns:
 *   0 = both samples in-range (no clamp)
 *   1 = first sample (cardef+8 offset) projects past the span end → clamp
 *   2 = second sample (cardef+0 offset) projects backwards → clamp
 * Used to pick which side of the bounding box should re-seed the bias on
 * the next sim_tick.
 *
 * NB: this is a probe — it does NOT mutate route state. The caller
 * (td5_ai_refresh_route_state_slot) then rewrites RS_TRACK_OFFSET_BIAS
 * accordingly.
 * ======================================================================== */
static int td5_ai_remap_for_classify(int span_normalized) {
    /* Replicates the inline junction walk at 0x004368C8-0x00436954.
     *   iVar5 = span_normalized + 4
     *   if (g_trackTotalSpanCount <= iVar5):
     *     iVar5 = (span_normalized - g_trackTotalSpanCount) + 4
     *   walk g_trackStripBlobAliasJunction jump table for a matching entry; remap inline.
     * The port's td5_track_branch_to_junction implements the same lookup
     * (post-wrap) for span indices >= ring_length. */
    int ring = td5_track_get_ring_length();
    int remapped = span_normalized + 4;
    if (ring > 0 && ring <= remapped) {
        remapped = (span_normalized - ring) + 4;
    }
    /* If post-wrap span is inside the branch range, fold back into main road
     * (same as the original's loop body at 0x004368F0-0x00436950). */
    if (ring > 0 && remapped >= ring) {
        int folded = td5_track_branch_to_junction(remapped);
        if (folded >= 0) {
            remapped = folded;
        }
    }
    return remapped;
}

static int td5_ai_classify_track_offset_clamp(int slot, int track_offset_bias) {
    int32_t *rs;
    char *actor;
    int span_norm;
    int sample_span;      /* iVar5: junction-remapped OR simple-wrap */
    int route_byte_idx;   /* iVar4: ALWAYS simple-wrap span_norm+4 */
    int route_byte;
    int target_x = 0;
    int target_z = 0;
    int sample_progress;
    int64_t prog64;
    int16_t *cardef;
    int cardef0, cardef8;

    if (!g_route_state_base || !g_actor_base ||
        slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) {
        return 0;
    }

    rs    = route_state(slot);
    actor = actor_ptr(slot);
    span_norm = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
    cardef = (int16_t *)ACTOR_PTR(actor, ACTOR_CAR_DEF_PTR);
    if (!cardef) {
        return 0;
    }
    cardef0 = (int)cardef[0];   /* bounds_lo (LEFT-side extent) */
    cardef8 = (int)cardef[4];   /* bounds_hi (RIGHT-side extent), at byte +0x08 */

    /* Two parallel span computations. Match the original's iVar5/iVar4 split:
     *   iVar4 = ALWAYS simple wrap of span_norm + 4
     *   iVar5 = junction-remapped iff RIGHT-selector AND inside branch range,
     *           else simple wrap (same as iVar4)
     * [CONFIRMED @ 0x004368B6-0x004368FB + LAB_0043699B] */
    {
        int ring = td5_track_get_ring_length();
        route_byte_idx = span_norm + 4;
        if (ring > 0 && ring <= route_byte_idx) {
            route_byte_idx = (span_norm - ring) + 4;
        }
        if (route_byte_idx < 0) route_byte_idx = 0;
    }
    {
        const uint8_t *self_table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        if (self_table == g_route_tables[0]) {
            sample_span = route_byte_idx;  /* LEFT route — use simple-wrap */
        } else {
            sample_span = td5_ai_remap_for_classify(span_norm);
            if (sample_span < 0) sample_span = route_byte_idx;
        }
    }
    if (sample_span < 0) sample_span = 0;

    /* First sample: cardef[4] (bounds_hi) + track_offset_bias offset
     * [CONFIRMED @ 0x004369C4-0x004369F2]
     *   route_byte = *piVar1[iVar4 * 3]    ← simple-wrap idx, NOT sample_span
     *   SampleTrackTargetPoint(sample_span=iVar5, route_byte, ...) */
    {
        const uint8_t *table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        if (!table) return 0;
        route_byte = ai_route_byte(table, route_byte_idx, 0);
        route_byte = ai_td6_branch_rb(actor, sample_span, route_byte_idx, route_byte);   /* [round Z ZA] */
        if (!td5_track_sample_target_point(sample_span, route_byte,
                                           &target_x, &target_z,
                                           cardef8 + track_offset_bias)) {
            return 0;
        }
    }
    {
        int32_t pos_vec[3];
        pos_vec[0] = target_x;
        pos_vec[1] = 0;
        pos_vec[2] = target_z;
        prog64 = td5_track_compute_span_progress(sample_span, pos_vec);
        sample_progress = (int)(int32_t)(uint32_t)(prog64 & 0xFFFFFFFFu);
    }
    /* (int)lVar7 < 0xff → return 1 [CONFIRMED @ 0x00436A0C] */
    if (sample_progress < 0xFF) {
        return 1;
    }

    /* Second sample: cardef[0] (bounds_lo) + track_offset_bias offset
     * [CONFIRMED @ 0x00436A12-0x00436A38]
     * Note original recomputes iVar3 (span_norm) here and rebuilds iVar4 from
     * scratch — equivalent to our cached route_byte_idx since span_norm didn't
     * change in between. */
    {
        const uint8_t *table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        route_byte = ai_route_byte(table, route_byte_idx, 0);
        route_byte = ai_td6_branch_rb(actor, sample_span, route_byte_idx, route_byte);   /* [round Z ZA] */
        if (!td5_track_sample_target_point(sample_span, route_byte,
                                           &target_x, &target_z,
                                           cardef0 + track_offset_bias)) {
            return 0;
        }
    }
    {
        int32_t pos_vec[3];
        pos_vec[0] = target_x;
        pos_vec[1] = 0;
        pos_vec[2] = target_z;
        prog64 = td5_track_compute_span_progress(sample_span, pos_vec);
        sample_progress = (int)(int32_t)(uint32_t)(prog64 & 0xFFFFFFFFu);
    }
    /* `(0 < (int)lVar7) - 1) & 0x200000002` → 2 if positive, 0 otherwise
     * [CONFIRMED @ 0x00436A4D] */
    if (sample_progress > 0) {
        return 2;
    }
    return 0;
}

/* [round Y YB item 3] UpdateActorSteeringBias 0x004340C0, fine band (deviation
 * < 0x100): the original calls SinFixed12bit 0x0040A700, i.e. the ROUNDED int LUT
 * [CONFIRMED @ 0x00434175 left, 0x00434227 right]. ai_sin_fixed12 is libm sin()*4096
 * TRUNCATED: 1 off on 132 of the 256 angles of that band. Every AI model reaches
 * this cascade (CLASSIC and SMART's faithful execution layer; DRIVER where it does
 * not own the car). Logged once.
 * [integ round Y] OPT-IN, default OFF (0 = the libm sine, as before round Y): on the
 * one Moscow seed YB measured, the faithful sine made most AI cars slower (slot 4
 * 206 spans behind), and one seed is not enough to change how every AI drives.
 * TD5RE_AI_STEER_SIN_FAITHFUL=1 = the original's LUT sine, for the A/B. */
static int32_t ai_steer_sin(int32_t angle) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_off("TD5RE_AI_STEER_SIN_FAITHFUL");
        TD5_LOG_I(LOG_TAG, "steering bias: TD5RE_AI_STEER_SIN_FAITHFUL=%d (%s)", s,
                  s ? "orig LUT SinFixed12bit @0x004340C0" : "previous libm sine");
    }
    return s ? (int32_t)SinFixed12bit(angle) : ai_sin_fixed12(angle);
}

/* [round Y YB item 1] TD5RE_AI_FWD_COMP_FAITHFUL (default 1): forward track
 * component with the original's int trig LUT and chopped sqrt divisor (see the
 * use site). Resolved once per process, logged once. */
static int ai_fwd_comp_faithful(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_AI_FWD_COMP_FAITHFUL");
        TD5_LOG_I(LOG_TAG, "route state: TD5RE_AI_FWD_COMP_FAITHFUL=%d (%s)", s,
                  s ? "orig LUT trig + chopped sqrt divisor @0x00436B43"
                    : "previous libm trig + rounded divisor");
    }
    return s;
}

/* ========================================================================
 * [round Y YA item 2] RenderTrackSegmentNearActor @ 0x00433CE0 (port).
 *
 * Despite the Ghidra name this is SIM code: UpdateRaceActors @ 0x00436A70
 * calls it for EVERY actor (racers and traffic, loop bound = total actor
 * count) right after ComputeTrackSpanProgress and before
 * UpdateActorTrackBounds [CONFIRMED @ 0x00436A70]. It is the ONLY writer of
 * route state +0xDC / +0xE0: a scan of every instruction in the exe finds
 * one store `MOV [ECX+0xDC],EAX` in a route-state context, at 0x00433F75.
 * The five absolute references to 0x004AFC3C are reads (0x00409EB8,
 * 0x0040A062, 0x0040A371, 0x004364DC, 0x0043663C), and the traffic TTC also
 * reads its own copy through [EBX+0xDC] with EBX = the route-state pointer
 * (0x00436509 / 0x00436669). The 2026-05-18 "dead write" note (Step 5 in
 * td5_ai_refresh_route_state_slot) missed those reads.
 *
 * Math [CONFIRMED @ 0x00433CE0-0x00433F8A]: strip span = span_raw (+0x80),
 * lane = (signed char) actor+0x8C, row0 = vertex[left_vertex_index],
 * row1 = vertex[right_vertex_index] (the two cross-sections of the span).
 * By span_type (byte +0, jump table 0x00433F98, types 1..7):
 *   1,2,5 : A = row0[lane],   F = row1[lane]   - A, L = row0[lane+1] - A
 *   3,4   : lane = max(lane,1); A = row0[lane-1], F = row1[lane] - A,
 *           L = row0[lane] - A
 *   6,7   : lane = max(lane,1); A = row0[lane],   F = row1[lane-1] - A,
 *           L = row0[lane+1] - A
 *   P = (world_pos >> 8) - A - span origin. Every difference is /2
 *   (CDQ; SUB; SAR 1 = truncate toward zero).
 *   det = L.z*F.x - L.x*F.z;  if det != 0:
 *     RS[0x37] = ((L.z*P.x - L.x*P.z) << 8) / det     (forward fraction)
 *     RS[0x38] = ((P.z*F.x - P.x*F.z) << 8) / det     (lateral fraction)
 *   32-bit IMUL / SHL / IDIV: products wrap like the exe.
 * Any other type (0, > 7) reaches 0x00433F3C, which loads the SAME stale
 * stack slots into both operands of each product, so det = 0 and nothing
 * is written: the previous value stays [CONFIRMED @ 0x00433F3C-0x00433F5E].
 * ======================================================================== */
static int32_t ts_half(int32_t v) { return v / 2; }   /* CDQ; SUB EAX,EDX; SAR EAX,1 */
static int32_t ts_mul(int32_t a, int32_t b) { return (int32_t)((uint32_t)a * (uint32_t)b); }

static void td5_ai_compute_track_sub_progress(int32_t *rs, char *actor)
{
    int span_i = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    const TD5_StripSpan *sp = td5_track_get_span(span_i);
    if (!sp) return;
    int lane = (int)(int8_t)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
    int row0 = (int)sp->left_vertex_index, row1 = (int)sp->right_vertex_index;
    int i_a, i_f, i_l;                     /* vertex indices: A, F end, L end */
    switch (sp->span_type) {
    case 1: case 2: case 5:
        i_a = row0 + lane;     i_f = row1 + lane;     i_l = row0 + lane + 1; break;
    case 3: case 4:
        if (lane == 0) lane = 1;
        i_a = row0 + lane - 1; i_f = row1 + lane;     i_l = row0 + lane;     break;
    case 6: case 7:
        if (lane == 0) lane = 1;
        i_a = row0 + lane;     i_f = row1 + lane - 1; i_l = row0 + lane + 1; break;
    default:
        return;                            /* det = 0 in the exe: no write */
    }
    const TD5_StripVertex *va = td5_track_get_vertex(i_a);
    const TD5_StripVertex *vf = td5_track_get_vertex(i_f);
    const TD5_StripVertex *vl = td5_track_get_vertex(i_l);
    if (!va || !vf || !vl) return;
    int32_t ax = va->x, az = va->z;
    int32_t fx = ts_half((int32_t)vf->x - ax), fz = ts_half((int32_t)vf->z - az);
    int32_t lx = ts_half((int32_t)vl->x - ax), lz = ts_half((int32_t)vl->z - az);
    int32_t px = ts_half((ACTOR_I32(actor, ACTOR_WORLD_POS_X) >> 8) - ax - sp->origin_x);
    int32_t pz = ts_half((ACTOR_I32(actor, ACTOR_WORLD_POS_Z) >> 8) - az - sp->origin_z);
    int32_t det = ts_mul(lz, fx) - ts_mul(lx, fz);
    if (det == 0) return;
    int32_t n0 = (int32_t)((uint32_t)(ts_mul(lz, px) - ts_mul(lx, pz)) << 8);
    int32_t n1 = (int32_t)((uint32_t)(ts_mul(pz, fx) - ts_mul(px, fz)) << 8);
    if (det == -1 && (n0 == INT32_MIN || n1 == INT32_MIN)) return;   /* would be IDIV #DE */
    rs[RS_TRACK_SUB_PROGRESS] = n0 / det;
    rs[RS_TRACK_SUB_LATERAL]  = n1 / det;
#ifndef TD5RE_RELEASE
    /* DEV-ONLY: TD5RE_SUBPROG_LOG=<slot> logs that slot every AI tick (off by default). */
    {
        static int s_log_slot = -2;
        if (s_log_slot == -2) s_log_slot = td5_env_int("TD5RE_SUBPROG_LOG", -1, -1, 63);
        if (s_log_slot >= 0 && rs[RS_SLOT_INDEX] == s_log_slot)
            TD5_LOG_I(LOG_TAG, "subprog: slot=%d span=%d type=%d lane=%d sub=%d lat=%d",
                      s_log_slot, span_i, (int)sp->span_type, lane,
                      (int)rs[RS_TRACK_SUB_PROGRESS], (int)rs[RS_TRACK_SUB_LATERAL]);
    }
#endif
}

int32_t td5_ai_get_track_sub_progress(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS || !g_route_state_base) return 0;
    return route_state(slot)[RS_TRACK_SUB_PROGRESS];
}

int td5_ai_track_sub_progress_enabled(void)
{
    static int s_en = -1;
    if (s_en < 0) {
        s_en = td5_env_flag_on("TD5RE_TRACK_SUB_PROGRESS");
        TD5_LOG_I(LOG_TAG, "track_sub_progress: TD5RE_TRACK_SUB_PROGRESS=%d "
                  "(1=finish tie-break + traffic TTC read gActorTrackSubProgress @ 0x004AFC3C)", s_en);
    }
    return s_en;
}

static void td5_ai_refresh_route_state_slot(int slot) {
    int32_t *rs;
    char *actor;
    const uint8_t *route_table;
    size_t route_count;
    int16_t span;
    int32_t route_heading;
    int32_t forward_heading;

    if (!g_route_state_base || !g_actor_base ||
        slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) {
        return;
    }

    rs = route_state(slot);
    actor = actor_ptr(slot);

    /* gActorTrackSubProgress (RS[0x37]/RS[0x38]) for every actor, racers and
     * traffic alike, as UpdateRaceActors @ 0x00436A70 calls 0x00433CE0 for all
     * of them. Nothing in this function reads it; the consumers are the finish
     * tie-break (td5_game.c) and the traffic TTC (td5_ai_traffic.c). */
    td5_ai_compute_track_sub_progress(rs, actor);

    /* Per-tick branch-vs-main selector update [CONFIRMED @ 0x00436AAD..0x00436C9B].
     *
     * Orig UpdateRaceActors has THREE paths for the selector/ptr write:
     *
     *   PATH 1  (span_raw > total_span_count):
     *     selector := 1, ptr := RIGHT.TRK
     *
     *   PATH 2a (junction match — span_norm in entry main-road range AND
     *            branch_lo - main_target + span_norm != -1):
     *     selector := 0, ptr := LEFT.TRK
     *
     *   PATH 2b (default — no junction match):
     *     selector := 0, ptr UNCHANGED   ← KEY DIVERGENCE FROM PRIOR PORT
     *
     * Prior port wrote rs[RS_ROUTE_TABLE_PTR] = g_route_tables[selector]
     * UNCONDITIONALLY. That meant slot 0 (initialized to RIGHT.TRK by
     * td5_ai_initialize_runtime via `selector = (slot & 1) ? 0 : 1`) had
     * its ptr force-rewritten to LEFT.TRK on every tick where span_raw <=
     * total. In orig, slot 0 keeps RIGHT.TRK in PATH 2b → route_byte read
     * via that table → hdelta computed against RIGHT-relative heading →
     * recovery-script trigger fires when hdelta in (0x320, 0xCE0).
     *
     * On Moscow at sub_tick=1, this is what drove RS[0x3D] (script_flags)
     * and RS[0x45] (script_countdown) to stay at 0 in port: with LEFT.TRK
     * substituted, hdelta misses the trigger window, script_base_ptr stays
     * 0, AdvanceActorTrackScript never runs, and the two RS fields never
     * pick up their script-driven values (0x10 / 0x96).
     *
     * Fix (this commit): only write rs[RS_ROUTE_TABLE_PTR] when the orig
     * writes it (PATH 1 or PATH 2a). PATH 2b leaves the ptr alone — it
     * keeps whatever value was set during td5_ai_initialize_runtime (LEFT
     * for odd slots, RIGHT for even slots). */
    {
        int ring_len = td5_track_get_ring_length();
        int span_raw_val = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int span_norm_val = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);

        if (ring_len > 0 && span_raw_val > ring_len) {
            /* PATH 1: span_raw > total → selector=1, ptr=RIGHT
             * [orig 0x436ab4 CMP EAX,ECX / JLE 0x436adb — fall-through on >]. */
            rs[RS_ROUTE_TABLE_SELECTOR] = 1;
            rs[RS_ROUTE_TABLE_PTR] = ROUTE_TABLE_RIGHT;
        } else if (td5_track_route_junction_path2a_match(span_norm_val)) {
            /* PATH 2a: junction match → selector=0, ptr=LEFT */
            rs[RS_ROUTE_TABLE_SELECTOR] = 0;
            rs[RS_ROUTE_TABLE_PTR] = ROUTE_TABLE_LEFT;
        } else {
            /* PATH 2b: default → selector=0, ptr UNCHANGED */
            rs[RS_ROUTE_TABLE_SELECTOR] = 0;
        }
    }

    /* route_table now derived from rs[RS_ROUTE_TABLE_PTR] which may have been
     * left UNCHANGED in PATH 2b, OR forcibly set in PATH 1/2a. Downstream
     * branches read rs[RS_ROUTE_TABLE_SELECTOR] directly. To keep downstream
     * code byte-equivalent we still cache route_table = the resolved ptr, but
     * we read from rs (not g_route_tables) so PATH 2b's preserved ptr wins. */
    route_table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
    /* For route_count, prefer the size that matches the actual ptr. If the
     * stored ptr equals g_route_tables[1] use selector=1's size; otherwise
     * use selector=0's size (covers PATH 2b where ptr keeps initial value). */
    route_count = (route_table == g_route_tables[1])
                  ? (g_route_table_sizes[1] / 3u)
                  : (g_route_table_sizes[0] / 3u);

    /* rs[RS_ROUTE_TABLE_PTR] write is now path-gated above; no fall-through
     * unconditional write here. */
    if (!route_table || route_count == 0u) {
        rs[RS_FORWARD_TRACK_COMP] = 0;
        g_actor_forward_track_component[slot] = 0;
        /* Even without route data, run the bias-clamp Step-12 boundary
         * writebacks (lines 1017-1018 / 1044-1045) using whatever values
         * RS_RIGHT_BOUNDARY_A/B + RS_RIGHT_EXTENT_A/B currently hold (e.g.
         * from replay-injected orig state). Orig's per-tick AI runs this
         * writeback unconditionally; absent it, port's RS_ACTIVE_*_BOUND
         * fields are stale relative to the injected RS[0x10..0x13] values
         * that the replay harness puts in place. This is a port-only fallback
         * for the missing-route-tables scenario (Honolulu level zip is
         * sometimes built without LEFT/RIGHT.TRK in the assets bundle); when
         * route data IS loaded, the gated block below handles the writeback
         * via the same lines, so behaviour is preserved. */
        {
            int slot_is_racer = (slot < g_traffic_slot_base);
            int slot_is_encounter_9 =
                (slot == 9 && g_encounter_tracked_handle != -1);
            int racer_or_encounter = slot_is_racer || slot_is_encounter_9;
            /* Selector-driven branch: SELECTOR==0 → LEFT/main route (matches
             * line 1017-1018 in the gated block); SELECTOR==1 → RIGHT route
             * (matches line 1044-1045). */
            if ((rs[RS_ROUTE_TABLE_SELECTOR] & 1) == 0) {
                /* LEFT route: ACTIVE_UPPER=BOUND_A, ACTIVE_LOWER=BOUND_B.
                 * Racer LEFT-side writeback: RS_LEFT_BOUNDARY_A <- bias. */
                if (racer_or_encounter) {
                    rs[RS_LEFT_BOUNDARY_A] = rs[RS_TRACK_OFFSET_BIAS];
                }
                rs[RS_ACTIVE_UPPER_BOUND] = rs[RS_RIGHT_BOUNDARY_A];
                rs[RS_ACTIVE_LOWER_BOUND] = rs[RS_RIGHT_BOUNDARY_B];
            } else {
                /* RIGHT route: ACTIVE_UPPER=EXTENT_A, ACTIVE_LOWER=EXTENT_B.
                 * Racer RIGHT-side writeback: RS_LEFT_BOUNDARY_B <- bias. */
                if (racer_or_encounter) {
                    rs[RS_LEFT_BOUNDARY_B] = rs[RS_TRACK_OFFSET_BIAS];
                }
                rs[RS_ACTIVE_UPPER_BOUND] = rs[RS_RIGHT_EXTENT_A];
                rs[RS_ACTIVE_LOWER_BOUND] = rs[RS_RIGHT_EXTENT_B];
            }
        }
        return;
    }

    /* Original UpdateActorTrackBehavior @ 0x00435022/0x00435039 reads
     * actor->span_normalized (+0x82), NOT span_raw (+0x80). span_norm is the
     * wrapped-but-not-branch-remapped index consistent with the route-table
     * layout; using span_raw picks up the post-remap jump (e.g. 499→2790 at
     * Moscow's first branch), which clamps to the tail of the route table and
     * reads a heading ~180° off the car's motion — flipping fwd_comp sign and
     * triggering the emergency-brake path post-branch. */
    span = ai_route_row_for_actor(actor);
    if (span < 0) {
        span = 0;
    } else if ((size_t)span >= route_count) {
        span = (int16_t)(route_count - 1u);
    }

    /* Route-byte → 12-bit angle: (byte * 0x102C) >> 8 [CONFIRMED @ 0x434FFB] */
    route_heading = (((int32_t)route_table[(size_t)span * 3u + 1u] * 0x102C) >> 8) & 0xFFF;
    {
        const int bh = ai_td6_branch_heading(actor);   /* [round Z ZA] */
        if (bh >= 0) route_heading = bh;
    }

    forward_heading = route_heading;
    /* Polarity at dword 0x3F = gActorRouteDirectionPolarity (0x004afc5c) per
     * UpdateTrafficRoutePlan @ 0x00435ef4 / UpdateSpecialEncounterControl
     * teardown @ 0x00434d40. Prior port read dword 0x25 (byte 0x94) which has
     * NO references in the original — the mirror branch was effectively dead. */
    if (rs[RS_ROUTE_DIRECTION_POLARITY] != 0) {
        forward_heading = (forward_heading + 0x800) & 0xFFF;
    }

    /* Project world-frame velocity onto route heading direction.
     * [CONFIRMED @ 0x436B43-0x436BC4: RS[0x18] = (vx*sin + vz*cos) / sqrt(sin² + cos²)]
     *
     * Original uses an FPU-computed sqrt-magnitude divisor instead of a
     * fixed 4096 shift, because ai_sin/cos_fixed12 use float-to-int
     * truncation which gives `sin² + cos²` slightly below 4096² for
     * non-axis angles. The actual divisor is ~4094..4096 depending on
     * which 12-bit angle bucket the heading falls in.
     *
     * Prior port used `(num) >> 12` which introduces a +1 LSB drift on
     * any non-axis heading. Slot 2 sustained this on 142/186 captured
     * countdown rows (orig=3 vs port=4) — quantified via pool13 paired
     * diff and identified via Ghidra disasm of UpdateRaceActors per-slot
     * body. See memory/reference_fwd_track_comp_sqrt_divisor_2026-05-21.md. */
    {
        int32_t vx = ACTOR_I32(actor, ACTOR_LIN_VEL_X) >> 8;
        int32_t vz = ACTOR_I32(actor, ACTOR_LIN_VEL_Z) >> 8;
        int32_t cos_r, sin_r, mag2;
        /* [round Y YB item 1, D3] Faithful form, every AI model (CLASSIC, SMART,
         * DRIVER) and traffic: this is the shared route state of UpdateRaceActors,
         * not a decision of either AI layer.
         *   sin/cos: SinFixed12bit 0x0040A700 / CosFixed12bit 0x0040A6E0, i.e. the
         *     int LUT g_sinCosLut_fixed12 [CONFIRMED @ 0x00436B79 / 0x00436B81].
         *     ai_sin/cos_fixed12 are libm cos()*4096 TRUNCATED, and the LUT is
         *     ROUNDED (BuildSinCosLookupTables 0x0040A650): they differ by 1 on
         *     2008 of the 4096 angles.
         *   divisor: FILD, FSQRT, __ftol 0x0044817C, which sets RC = chop
         *     (`or ah,0xc`) [CONFIRMED @ 0x00436B98..0x00436B9E, 0x0044818B], so
         *     the divisor is the TRUNCATED root: 4095 on 2060 angles, 4096 on
         *     2036. lrintf(sqrtf()) below rounds instead: with the libm trig it
         *     picked a different divisor on 3140 of 4096 angles.
         * TD5RE_AI_FWD_COMP_FAITHFUL=0 restores the previous formula for A/B. */
        if (ai_fwd_comp_faithful()) {
            cos_r = CosFixed12bit((unsigned int)forward_heading);
            sin_r = SinFixed12bit(forward_heading);
            mag2  = sin_r * sin_r + cos_r * cos_r;
            {
                int32_t divisor = (int32_t)sqrt((double)mag2);   /* chop, as __ftol */
                int32_t num = vx * sin_r + vz * cos_r;
                int32_t fwd_comp = (divisor != 0) ? (num / divisor) : 0;
                rs[RS_FORWARD_TRACK_COMP] = fwd_comp;
                g_actor_forward_track_component[slot] = fwd_comp;
            }
            goto fwd_comp_done;
        }
        cos_r = ai_cos_fixed12(forward_heading);
        sin_r = ai_sin_fixed12(forward_heading);
        mag2  = sin_r * sin_r + cos_r * cos_r;
        /* lrintf matches orig's FILD/FSQRT/__ftol (CRT _ftol on the FPU
         * with PC=64 + RC=RDN). For positive sqrt results the difference
         * between lrintf (round-nearest) and floor (RC=RDN) is at most
         * 1 LSB; in practice the squared sum sits just below 4096² so
         * sqrt rounds to 4095 in both. If a future probe shows a
         * remaining LSB drift, swap to (int32_t)floorf(sqrtf((float)mag2))
         * for byte-faithfulness with the shipped FPU RC=RDN. */
        int32_t divisor = (int32_t)lrintf(sqrtf((float)mag2));
        int32_t num = vx * sin_r + vz * cos_r;
        int32_t fwd_comp = (divisor != 0) ? (num / divisor) : 0;
        rs[RS_FORWARD_TRACK_COMP] = fwd_comp;
        g_actor_forward_track_component[slot] = fwd_comp;
    }
fwd_comp_done:;

    /* ===================================================================
     * Pre-loop ClassifyTrackOffsetClamp chain (feature-gated)
     *
     * Port of the per-slot body at 0x00436B43-0x00436E50 in
     * UpdateRaceActors. Without this block, RS_TRACK_OFFSET_BIAS follows a
     * different trajectory across the 160 countdown sub-ticks, leaving the
     * port with ~-1280 more bias at sim_tick=1. That delta cascades into
     * the steering-2x family (steering_command, angular_velocity_yaw,
     * linear_velocity_x/z, euler_accum_yaw, world_pos.x/z) plus the
     * wheel/center suspension state.
     *
     * Gated behind [Trace] ExperimentalBiasClamp=1 so the change is opt-in
     * per session (it can be reverted instantly by flipping the flag).
     *
     * 2026-05-15: unconditional enable for the replay-diff measurement —
     * snapshot-replay isolates per-tick error so the prior trajectory-diff
     * regression (21 → 30 labeled) doesn't reproduce. Per-tick the
     * boundary/bias-clamp writes track orig within ~30-200 units instead of
     * compounding for 160 sub-ticks.
     *
     * 2026-05-16 (Round 3 Wave 1, F1 follow-up): gated to slots 0..5 only.
     * Traffic actors (slots 6..11) use a DIFFERENT init flow
     * (RecycleTrafficActorFromQueue @ 0x004353B0 — see memory
     * reference_arch_recycle_heading_collapse.md) and don't expect these
     * RS_ACTIVE_LOWER/UPPER_BOUND / RS_TRACK_OFFSET_BIAS writes. Running
     * the clamp for traffic slots was corrupting their spawn pose, route-
     * table indexing, and V2V eligibility -- causing the regression in
     * memory todo_traffic_through_ground_no_motion_no_collision_2026-05-16.md
     * (traffic vehicles spawning underground, idle, no collision).
     *
     * [round Z ZE item 1] That diagnosis was the memory's "most likely cause", never measured
     * (todo_traffic_through_ground_no_motion_no_collision_2026-05-16.md: "Diagnostic path
     * (deferred)"). The original runs this chain for EVERY actor [UpdateRaceActors 0x00436A70,
     * loop bound = actor count], and what it writes for traffic is read by racer AI:
     * FindActorTrackOffsetPeer 0x004337E0 compares a traffic peer's RS[0x14]/RS[0x15] (active
     * lower/upper bound) with the racer's planned band and takes the chosen peer's midpoint
     * for the avoidance side [0x00433968, 0x004339D8]. With the gate those bounds stay at their
     * spawn values, so racers judged traffic overlap against stale lateral extents. The
     * original's traffic planner itself reads none of these fields (UpdateTrafficRoutePlan
     * 0x00435E80 reads sub-progress, forward component and the route selector only), nor do the
     * port's traffic driver and spawn code (td5_ai_traffic.c writes RS_TRACK_PROGRESS /
     * RS_TRACK_OFFSET_BIAS at recycle and never reads them). TD5RE_TRAFFIC_ROUTE_CHAIN=1
     * (default) runs it for traffic; =0 = the 2026-05-16 racers-only gate. */
    if (slot < g_traffic_slot_base || td5_ai_traffic_route_chain_on()) {
        int span_raw_i = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int span_norm_i = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);

        /* Step 3-4: span_progress + cache in RS_TRACK_PROGRESS
         * [CONFIRMED @ 0x00436B80-0x00436BCC] */
        {
            int32_t pos_vec[3];
            pos_vec[0] = ACTOR_I32(actor, ACTOR_WORLD_POS_X);
            pos_vec[1] = 0;
            pos_vec[2] = ACTOR_I32(actor, ACTOR_WORLD_POS_Z);
            int64_t prog64 = td5_track_compute_span_progress(span_raw_i, pos_vec);
            rs[RS_TRACK_PROGRESS] = (int32_t)(uint32_t)(prog64 & 0xFFFFFFFFu);
        }

        /* Step 5: RenderTrackSegmentNearActor @ 0x00433CE0 writes RS[0x37]
         * (gActorTrackSubProgress) and RS[0x38]. Ported as
         * td5_ai_compute_track_sub_progress, called at the top of this
         * function for every slot (the original runs it for racers AND
         * traffic, not only inside this racer-gated block). RS[0x37] is read
         * by the finish tie-break and the traffic TTC [round Y YA item 2]. */

        /* Step 6: UpdateActorTrackBounds — caches min/max progress + signed
         * offsets that feed the boundary writebacks below. */
        td5_ai_update_actor_track_bounds(slot);

        /* Step 7-9: ClassifyTrackOffsetClamp + bias rewrite
         * [CONFIRMED @ 0x00436BFE-0x00436CFE] */
        {
            int classify = td5_ai_classify_track_offset_clamp_v2(
                slot, rs[RS_TRACK_OFFSET_BIAS]);
            int16_t *cardef = (int16_t *)ACTOR_PTR(actor, ACTOR_CAR_DEF_PTR);
            const uint8_t *table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
            int route_byte_now = 0;
            if (table && span_norm_i >= 0) {
                route_byte_now = ai_route_byte(table, span_norm_i, 0);
            }
            if (classify == 1 && cardef) {
                int32_t off = td5_track_compute_signed_offset(
                    span_raw_i, 0x100, route_byte_now);
                rs[RS_TRACK_OFFSET_BIAS] = (int)cardef[0] + off - 0x20;
            } else if (classify == 2 && cardef) {
                int32_t off = td5_track_compute_signed_offset(
                    span_raw_i, 0, route_byte_now);
                rs[RS_TRACK_OFFSET_BIAS] = (int)cardef[4] + off + 0x20;
            }
        }

        /* Step 10: surface_type > 0x0F → zero bias
         * [CONFIRMED @ 0x00436D29-0x00436D67]
         *
         * Inline GetTrackSegmentSurfaceType @ 0x0042F100 against the actor's
         * own span_raw + sub_lane_index (NOT body_probes[0] which port's
         * td5_track_get_surface_type uses — those are bounding-box corners
         * which can lag span_raw by a frame). High nibble + 0x10 sentinel
         * → original returns >= 0x10, so the >0x0F check fires whenever the
         * sub_lane bit is set in the strip's lane_bitmask. */
        {
            TD5_StripSpan *sp = td5_track_get_span(span_raw_i);
            if (sp) {
                uint8_t sub_lane = ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
                uint8_t lane_mask = sp->pad_02[0]; /* lane_bitmask at +0x02 */
                int surface;
                if ((lane_mask & (1u << (sub_lane & 0x1F))) != 0u) {
                    surface = (sp->surface_attribute >> 4) | 0x10;
                } else {
                    surface = sp->surface_attribute & 0x0F;
                }
                if (surface > 0x0F) {
                    rs[RS_TRACK_OFFSET_BIAS] = 0;
                }
            }
        }

        /* Step 11: track_contact_flag in {1, 2} → zero bias
         * [CONFIRMED @ 0x00436D77-0x00436D9C] */
        {
            uint8_t tcf = ACTOR_U8(actor, ACTOR_TRACK_CONTACT_FLAG);
            if (tcf == 1 || tcf == 2) {
                rs[RS_TRACK_OFFSET_BIAS] = 0;
            }
        }

        /* Step 12: boundary writebacks — selector and slot-class dependent.
         * [CONFIRMED @ 0x00436DA9-0x00436E50] */
        {
            const uint8_t *self_table =
                td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
            int slot_is_racer = (slot < g_traffic_slot_base);
            int slot_is_encounter_9 =
                (slot == 9 && g_encounter_tracked_handle != -1);
            /* [round Z ZE] a chasing police car drives with the racer AI (cop_drive), the port's
             * counterpart of the slot-9 encounter car: it keeps its AI bias like the original's
             * slot 9 [0x00436DB5: slot < 6 || (slot == 9 && encounter tracked)]. */
            int racer_or_encounter = slot_is_racer || slot_is_encounter_9 ||
                                     td5_ai_cop_is_chasing(slot);

            if (self_table == g_route_tables[0]) {
                /* Selector == LEFT (g_activeRouteTablePtrA_left):
                 *   racer    : RS_LEFT_BOUNDARY_A   = RS_TRACK_OFFSET_BIAS
                 *   traffic  : RS_TRACK_OFFSET_BIAS = signed_offset(LEFT)
                 *              RS_LEFT_BOUNDARY_A   = same
                 *   both     : RS_LEFT_BOUNDARY_B   = signed_offset(RIGHT)
                 *              RS_ACTIVE_UPPER      = RS_RIGHT_BOUNDARY_A
                 *              RS_ACTIVE_LOWER      = RS_RIGHT_BOUNDARY_B
                 * NB: original's `&g_rs_active_lower_bound_slot0` / `&g_rs_active_upper_bound_slot0` writes are
                 *     RS[0x15] / RS[0x14] in port-index land:
                 *     0x4afbb4 - 0x4afb60 = 0x54 → dword 0x15 = ACTIVE_UPPER_BOUND
                 *     0x4afbb0 - 0x4afb60 = 0x50 → dword 0x14 = ACTIVE_LOWER_BOUND */
                if (racer_or_encounter) {
                    rs[RS_LEFT_BOUNDARY_A] = rs[RS_TRACK_OFFSET_BIAS];
                } else if (g_route_tables[0] && span_norm_i >= 0) {
                    int route_byte_left =
                        ai_route_byte(g_route_tables[0], span_norm_i, 0);
                    int32_t offL = td5_track_compute_signed_offset(
                        span_raw_i, rs[RS_TRACK_PROGRESS], route_byte_left);
                    rs[RS_TRACK_OFFSET_BIAS] = offL;
                    rs[RS_LEFT_BOUNDARY_A]   = offL;
                }
                if (g_route_tables[1] && span_norm_i >= 0) {
                    int route_byte_right =
                        ai_route_byte(g_route_tables[1], span_norm_i, 0);
                    rs[RS_LEFT_BOUNDARY_B] = td5_track_compute_signed_offset(
                        span_raw_i, rs[RS_TRACK_PROGRESS], route_byte_right);
                }
                rs[RS_ACTIVE_UPPER_BOUND] = rs[RS_RIGHT_BOUNDARY_A];
                rs[RS_ACTIVE_LOWER_BOUND] = rs[RS_RIGHT_BOUNDARY_B];
            } else {
                /* Selector == RIGHT (g_activeRouteTablePtrB_right):
                 *   racer    : RS_LEFT_BOUNDARY_B   = RS_TRACK_OFFSET_BIAS
                 *              [CONFIRMED @ 0x00436DC4: g_rs_track_offset_for_right_route_slot0 write]
                 *   traffic  : RS_TRACK_OFFSET_BIAS = signed_offset(RIGHT)
                 *              RS_LEFT_BOUNDARY_B   = same
                 *   both     : RS_LEFT_BOUNDARY_A   = signed_offset(LEFT)
                 *              RS_ACTIVE_UPPER      = RS_RIGHT_EXTENT_A
                 *              RS_ACTIVE_LOWER      = RS_RIGHT_EXTENT_B */
                if (racer_or_encounter) {
                    rs[RS_LEFT_BOUNDARY_B] = rs[RS_TRACK_OFFSET_BIAS];
                } else if (g_route_tables[1] && span_norm_i >= 0) {
                    int route_byte_right =
                        ai_route_byte(g_route_tables[1], span_norm_i, 0);
                    int32_t offR = td5_track_compute_signed_offset(
                        span_raw_i, rs[RS_TRACK_PROGRESS], route_byte_right);
                    rs[RS_TRACK_OFFSET_BIAS] = offR;
                    rs[RS_LEFT_BOUNDARY_B]   = offR;
                }
                if (g_route_tables[0] && span_norm_i >= 0) {
                    int route_byte_left =
                        ai_route_byte(g_route_tables[0], span_norm_i, 0);
                    rs[RS_LEFT_BOUNDARY_A] = td5_track_compute_signed_offset(
                        span_raw_i, rs[RS_TRACK_PROGRESS], route_byte_left);
                }
                rs[RS_ACTIVE_UPPER_BOUND] = rs[RS_RIGHT_EXTENT_A];
                rs[RS_ACTIVE_LOWER_BOUND] = rs[RS_RIGHT_EXTENT_B];
            }
        }
    }
}

/* [round Z ZE item 1] td5_ai_tick is split into begin / per-slot / end so td5_game.c can run
 * the original's per-car order (AI(i) then physics(i), UpdateRaceActors 0x00436A70: the
 * UpdateActorTrackBehavior call at 0x00436F0F and UpdateVehicleActor at 0x00436F23 sit in ONE
 * slot loop). td5_ai_tick() = begin + every slot + end, unchanged. */
static int s_tick_has_traffic;   /* set by td5_ai_tick_begin: the traffic loop + encounter/police run */
static void ai_race_actors_begin(void);
static void ai_race_actors_end(void);

static void ai_tick_head(void) {
    td5_ai_compute_rubber_band();
    /* [dynamic-traffic] fades, despawn checks and spawn cadence — once per
     * sim tick, before the per-actor loop (no-op when Dynamic=0). NOTE: this
     * lives here, NOT in td5_ai_pre_tick — pre_tick has no callers in the
     * port's game loop; td5_ai_tick is the live per-tick AI entry. */
    td5_ai_traffic_dynamic_tick();
#ifndef TD5RE_RELEASE
    td5_ai_progress_watch_tick();   /* [round Y YE] DEV stall watch (TD5RE_PROGRESS_WATCH) */
#endif
    if ((g_ai_frame_counter % 60u) == 0u) {
        int racer_count = g_traffic_slot_base;
        if (g_active_actor_count < racer_count)
            racer_count = g_active_actor_count;
        for (int i = 0; i < racer_count; i++) {
            if (g_slot_state[i] == 0) {
                TD5_LOG_D(LOG_TAG,
                          "Rubber band: slot=%d throttle=%d steer_bias=%d",
                          i, g_live_throttle[i], g_actor_route_steer_bias[i]);
            }
        }
    }
}

void td5_ai_tick(void) {
    ai_tick_head();
    td5_ai_update_race_actors();
    g_ai_frame_counter++;
}

void td5_ai_tick_begin(void) {
    ai_tick_head();
    ai_race_actors_begin();
}

void td5_ai_tick_slot(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (slot < g_traffic_slot_base) {
        if (slot < td5_ai_tick_racer_count()) {
            td5_ai_line_stats_tick(slot);   /* [round Z ZC] DEV read-only stats (TD5RE_AI_LINE_STATS=1) */
            ai_update_single_racer(slot);
        }
    } else if (slot < td5_ai_tick_traffic_end()) {
        ai_update_single_traffic(slot);
    }
}

void td5_ai_tick_end(void) {
    ai_race_actors_end();
    g_ai_frame_counter++;
}

/* ========================================================================
 * Rubber-Band System  (0x432D60  ComputeAIRubberBandThrottle)
 *
 * Per-tick: copies default throttle -> live throttle, then for each AI
 * slot computes: modifier = (scale * delta) / range
 *                live_bias[slot] = 0x100 - modifier
 *
 * When AI is behind player: delta < 0, range > 0 ->
 *   modifier = (scale * negative) / positive = negative
 *   bias = 0x100 - negative > 0x100 (catch-up boost)
 * When AI is ahead: delta > 0, range > 0 ->
 *   modifier = (scale * positive) / positive = positive
 *   bias = 0x100 - positive < 0x100 (slow down)
 *
 * NOTE: the denominator is always the POSITIVE range value for both branches.
 * An earlier port error used (-g_rb_behind_range) in the behind branch, which
 * made the modifier positive and throttled down AI that should be boosted.
 * ======================================================================== */

/* ========================================================================
 * Pool11 pilot trace integration (0x00432D60).
 *
 * The pilot snapshot mirrors the function inputs read by Frida from the
 * original. Collector lives here so it can read the static slot-state
 * array + the public actor pointer. */


/* ========================================================================
 * CATCHUP / rubber-band assist controls (S06 2026-06-04)
 *
 * Restores the CATCHUP setting removed in the 2026-06-04 input revamp and
 * exposes it as a tunable gate over the AI rubber-band:
 *   - Effective level resolved from the td5re.ini override (>=0 wins) else the
 *     persisted value (S05 Multiplayer Options toggle, default 1 = on).
 *   - level 0  -> catchup OFF: rubber-band modifier forced to 0, so each AI runs
 *                 on its plain difficulty-tier throttle (no player-distance
 *                 boost/cut). bias = 0x100 (neutral), same as the network branch.
 *   - level >0 -> catchup ON, but the modifier is softened by
 *                 K_CATCHUP_STRENGTH_PCT/256 so it assists without yo-yoing the
 *                 player (the user-reported "too aggressive" symptom).
 * ======================================================================== */

/* Softening applied to the rubber-band modifier when catchup is ON. 256 = full
 * original strength; 176 (~0.69) tames the over-correction / yo-yo. Still used
 * for the AHEAD (trim) half of the band. */
#define K_CATCHUP_STRENGTH_PCT 176

/* [CATCHUP LEVELS 2026-09-29] The row is OFF / LOW / MEDIUM / HIGH = 0..3 and
 * the BEHIND (boost) half of the rubber band is now an explicit function of the
 * gap to the nearest HUMAN AHEAD instead of the faithful uncapped delta to slot
 * 0. Per level, the boost reaches its ceiling at K_CATCHUP_FULL_GAP_SPANS and
 * ramps linearly below it; the ceiling is a PERCENTAGE of the per-race
 * g_rb_behind_scale, so a mode that already zeroes the scale (time trial) still
 * gets no boost and the band can never exceed the original's own strength.
 * The INI/CLI override ([GameOptions]CatchupAssist / --CatchupAssist) keeps its
 * full 0..9 range; 4..9 all resolve to the 100% ceiling. */
#define K_CATCHUP_FULL_GAP_SPANS 200

static int catchup_boost_pct_for_level(int level) {
    switch (level) {
    case 0:  return 0;      /* OFF */
    case 1:  return 25;     /* LOW    */
    case 2:  return 50;     /* MEDIUM */
    default: return 100;    /* HIGH (and any power-user 4..9) */
    }
}

int td5_ai_set_slot_driver(int slot, int human) {
    int old;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    old = g_slot_state[slot];
    if (old == 3) return old;                 /* disabled slot: nothing drives it */
    if (human) g_slot_state[slot] = 1;
    else if (old == 1) g_slot_state[slot] = 0;
    return old;
}

int td5_ai_get_catchup_level(void) {
    int ini = g_td5.ini.catchup_assist;     /* -1 = use persisted; 0..9 override */
    if (ini >= 0) return ini;
    return td5_save_get_catchup_assist();    /* persisted; default 1 = LOW */
}

/* Progress of the closest HUMAN ahead of `slot`, as a positive span gap, or 0
 * when this car leads every human (nothing to catch up to). Measured on
 * track_span_high_water so the gap matches the race standings. Pure function of
 * replicated actor state -> lockstep-safe. */
static int32_t catchup_gap_to_human_ahead(int slot, int racer_count) {
    int32_t mine, best = 0;
    int j;
    if (!g_actor_table_base) return 0;
    mine = (int16_t)ACTOR_I16(actor_ptr(slot), ACTOR_SPAN_HIGH_WATER);
    for (j = 0; j < racer_count; j++) {
        int32_t gap;
        if (j == slot) continue;
        if (g_slot_state[j] != 1) continue;    /* humans only (0 = AI slot) */
        gap = (int32_t)(int16_t)ACTOR_I16(actor_ptr(j), ACTOR_SPAN_HIGH_WATER) - mine;
        if (gap <= 0) continue;                /* that human is behind us */
        if (best == 0 || gap < best) best = gap;   /* NEAREST human ahead */
    }
    return best;
}

void td5_ai_compute_rubber_band(void) {
    int i, racer_count;
    int32_t player0_span, ai_span, delta, modifier;
    int catchup = td5_ai_get_catchup_level();   /* 0 = off; >0 = on (softened) */


    /* [0x00432D6B-7A] MOVSD.REP ECX=14: unconditional default→live copy */
    memcpy(g_live_throttle, g_default_throttle, sizeof(g_live_throttle));

    /* [0x00432D60-7C] TEST g_networkRaceActive; JZ → rubber-band loop.
     * Fall-through here = network ACTIVE → write 0x100 bias for AI slots. */
    if (g_td5.network_active) {
        /* [0x00432D7E-DC2] network-active branch.
         * Original re-reads g_racerCount each iter (CMP ESI,0x6 with ESI cached);
         * effective cap = min(g_racerCount, 6). */
        racer_count = g_traffic_slot_base;
        if (g_active_actor_count < racer_count)
            racer_count = g_active_actor_count;
        for (i = 0; i < racer_count; i++) {
            /* [0x00432D9F-A8] state byte at gRaceSlotStateTable.slot[i].state */
            if (g_slot_state[i] == 0) { /* AI slot */
                /* [0x00432DAA] g_perSlotRubberBandThrottleLive[i] = 0x100 (live throttle override) */
                g_live_throttle[i] = 0x100;
                /* [0x00432DB5] gActorDefaultRouteSteerBias[i*0x47] = 0x100 */
                g_actor_route_steer_bias[i] = 0x100;
            }
            /* [0x00432DBC] ADD EDX,0x11C unconditional (handled by [i] indexing) */
        }
        return;
    }

    /* [0x00432DC4-E4B] rubber-band branch.
     *
     * Per pilot_00432D60_audit.md: original reads actor+0x84 (span_accum) as
     * signed 16-bit, computes delta = ai - player0. Behind branch has a DEAD
     * upper-clamp at +behind_range (never fires for negative delta); there is
     * NO lower-clamp at -behind_range — earlier port over-approximated this.
     * Ahead branch has an ACTIVE upper-clamp at +ahead_range.
     *
     * IDIV truncates toward zero (signed); C's `/` operator since C99 matches. */

    /* [0x00432DF1] MOVSX EAX, word ptr [0x4ab18c] — actor[0].+0x84 read once
     * (constant address in original; player0 span_accum). */
    player0_span = (int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_ACCUM);

    /* [0x00432DD5-E4B] g_racerCount re-read at loop top each iteration in
     * original. We cache here — the function is single-threaded with no
     * callees, so g_racerCount cannot change within this call. Equivalent. */
    racer_count = g_traffic_slot_base;
    if (g_active_actor_count < racer_count)
        racer_count = g_active_actor_count;

    for (i = 0; i < racer_count; i++) {
        /* [0x00432DE8-EC] CMP byte [EBP],0x0; JNZ skip — non-AI slots leave
         * gActorDefaultRouteSteerBias[i] untouched. */
        if (g_slot_state[i] != 0)
            continue;

        /* [0x00432DEE] MOVSX ECX, word ptr [ESI] — actor[i].+0x84 */
        ai_span = (int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_ACCUM);
        /* [0x00432DF8] SUB ECX,EAX — signed 32-bit delta */
        delta = ai_span - player0_span;
        int32_t delta0 = delta;   /* SmartAI leash needs the unclamped delta */

        /* [0x00432DFA] JNS — sign of delta selects branch */
        if (delta < 0) {
            /* [0x00432DFC-16] AI BEHIND player: catch-up boost.
             *   MOV  EAX, [0x473da4]    ; behind_range (positive)
             *   CMP  ECX, EAX           ; delta vs +range
             *   JLE  skip_clamp         ; always true (delta<0 < range>0)
             *   MOV  ECX, EAX           ; DEAD — never executes
             * skip_clamp:
             *   MOV  EAX, [0x473d9c]    ; behind_scale
             *   IMUL EAX, ECX
             *   CDQ
             *   IDIV [0x473da4]         ; / behind_range, trunc-to-zero
             * Faithful port: keep the dead upper-clamp for byte parity with
             * the listing's branch shape; do NOT add any lower-clamp. */
            if (delta > g_rb_behind_range)
                delta = g_rb_behind_range;  /* dead path; mirrors 0x00432E01-05 */
            modifier = (g_rb_behind_scale * delta) / g_rb_behind_range;
        } else {
            /* [0x00432E18-32] AI AHEAD or tied: throttle reduction.
             *   MOV  EAX, [0x473da8]    ; ahead_range
             *   CMP  ECX, EAX
             *   JLE  skip_clamp
             *   MOV  ECX, EAX           ; ACTIVE — clamp delta to +ahead_range
             *   MOV  EAX, [0x473da0]    ; ahead_scale
             *   IMUL EAX, ECX
             *   CDQ
             *   IDIV [0x473da8] */
            if (delta > g_rb_ahead_range)
                delta = g_rb_ahead_range;
            modifier = (g_rb_ahead_scale * delta) / g_rb_ahead_range;
        }

        /* CATCHUP gate (S06 2026-06-04, levelled 2026-09-29).
         *
         * OFF -> modifier 0 so the AI runs on its plain difficulty-tier throttle
         * (bias = 0x100, neutral).
         *
         * ON  -> the AHEAD (trim) half keeps the softened faithful curve, but the
         * BEHIND (boost) half is REPLACED by the level-driven ramp: max boost
         * 25 / 50 / 100 % of g_rb_behind_scale, reached linearly at
         * K_CATCHUP_FULL_GAP_SPANS spans of gap to the nearest HUMAN ahead. Two
         * things change versus the faithful band: the reference is the closest
         * human ahead rather than slot 0 unconditionally (so an AI leading every
         * human gets NO boost, and a 4-human split-screen race paces off whoever
         * is actually in front), and the boost is bounded instead of growing with
         * an uncapped negative delta. A negative modifier is the boost direction
         * (bias = 0x100 - modifier, so bias > 0x100). */
        if (catchup <= 0) {
            modifier = 0;
        } else if (delta0 < 0) {
            int32_t gap = catchup_gap_to_human_ahead(i, racer_count);
            if (gap <= 0) {
                modifier = 0;                    /* ahead of every human */
            } else {
                int32_t pct = catchup_boost_pct_for_level(catchup);
                int32_t ceiling = (g_rb_behind_scale * pct) / 100;
                if (gap > K_CATCHUP_FULL_GAP_SPANS) gap = K_CATCHUP_FULL_GAP_SPANS;
                modifier = -((ceiling * gap) / K_CATCHUP_FULL_GAP_SPANS);
            }
        } else {
            modifier = (modifier * K_CATCHUP_STRENGTH_PCT) / 256;
        }

        /* SmartAI: replace the faithful (asymmetric, uncapped-behind) rubber
         * band with a gentle SYMMETRIC leash — behind→small boost, ahead→small
         * trim, capped to a narrow band so the catch-up never feels rigged.
         * Independent of CatchupAssist; off when SmartAILeash=0 (pure skill). */
        if (td5_ai_smart_active()) {
            int32_t smod;
            if (td5_ai_smart_leash_modifier(i, delta0, &smod))
                modifier = smod;
        }

        /* [0x00432E32-39] MOV ECX,0x100; SUB ECX,EAX; MOV [EDI],ECX
         * [round F FF item 2] + a MOD SCRIPT's ai_aggression (0 unless a live script set one). */
        g_actor_route_steer_bias[i] = 0x100 - modifier + td5_script_ai_bias_delta(i);
    }
}

/* ========================================================================
 * Race Actor Runtime Initialization  (0x432E60)
 *
 * Configures rubber-band parameters via a decision tree over:
 *   difficulty (easy/normal/hard)
 *   circuit vs point-to-point
 *   traffic enabled
 *   difficulty tier (0/1/2)
 *   game mode (pitbull, time-trial, etc.)
 *
 * Also applies difficulty scaling to the AI physics template and sets
 * the active actor count (6/12/2).
 * ======================================================================== */

/* [round Y YJ item 2] The AI physics template for THIS race: restore the pristine copy, then the dynamics and the
 * mode/circuit/traffic/tier layers of InitializeRaceActorRuntime @ 0x00432E60 (moved here unchanged from
 * td5_ai_init_race_actor_runtime). The exe copies the PRISTINE g_aiVehicleTuningTemplate into each AI slot's row
 * and scales that row in the same function [CONFIRMED @ 0x00432E60: 0x20-dword copy, then the per-slot
 * multiplies]; the port binds the slots (td5_physics_init_vehicle_runtime) BEFORE this ran, so an AI car drove on
 * the template as the PREVIOUS race left it (the first race of a session on the unscaled one): measured
 * 2026-12-02, police-smoke alone bound slot 1 with dt=100 top=1066, after race-r2-stress-max dt=87 top=929. */
static void ai_prepare_physics_template(int tier, int is_circuit, int has_traffic, int is_cop_chase, int is_time_trial)
{
    /* --- First layer: DYNAMICS (arcade/sim) scaling on AI physics template ---
     * Mirrors InitializeRaceActorRuntime [@ 0x00432F2F..0x00432FEC]. The original
     * gates this block on the dynamics globals gDifficultyHard @0x004AAF80 /
     * gDifficultyEasy @0x004AAF84 — NOT on the user difficulty selector
     * (gRaceDifficultyTier @0x00463210 is only read AFTER it, @0x00432FFD).
     * gDifficultyEasy = gDynamicsConfigShadow (the ARCADE/SIMULATION toggle);
     * gDifficultyHard has NO writers, so its HARD 4-field branch never executes
     * and is omitted here (matching runtime). Live three-way collapses to:
     *   ARCADE     (Easy==0): steer *= 0x168/256, grip *= 0x12C/256  [@0x432FBC..0x432FEC]
     *   SIMULATION (Easy!=0): no scaling                             [@0x432FBA skip]
     *
     * Previously keyed on g_td5.difficulty — a documented deviation (see the
     * note at ConfigureGameTypeFlags, td5_frontend.c). Now keyed on the dynamics
     * flag via td5_physics_get_dynamics() (0=ARCADE, 1=SIMULATION == gDifficultyEasy),
     * matching the player path (td5_physics_init_vehicle_runtime, 0x42F140).
     *
     * Template field offsets:  +0x2C grip (short), +0x68 steer (short).
     */
    /* [DEGRADATION FIX 2026-08-09] The block below scales g_ai_physics_template
     * IN PLACE (drive-torque +0x68 x1.406, grip +0x2C x1.172, then a tier/mode
     * factor) every race init. The template is a persistent file-scope static
     * that is otherwise NEVER reset, so those multipliers COMPOUND across races:
     * race 1 ~x1.4, race 2 ~x2.0, race 3 ~x2.8 -> AI drive torque balloons and
     * cars over-accelerate (longitudinal_speed ~2040 vs ~640) -- the "cars fly on
     * repeated races" degradation (1st race clean, every repeat worse). Restore
     * the pristine template (snapshot once, before any scaling) at the top of
     * every race init so the scaling always starts from base. */
    {
        static uint8_t s_ai_template_pristine[sizeof(g_ai_physics_template)];
        static int     s_ai_template_saved = 0;
        if (!s_ai_template_saved) {
            memcpy(s_ai_template_pristine, g_ai_physics_template,
                   sizeof(s_ai_template_pristine));
            s_ai_template_saved = 1;
        }
        memcpy(g_ai_physics_template, s_ai_template_pristine,
               sizeof(g_ai_physics_template));
    }
    {
        int16_t *steer = (int16_t *)(g_ai_physics_template + 0x68);
        int16_t *grip  = (int16_t *)(g_ai_physics_template + 0x2C);

        /* [ARCADE/SIM CONSOLIDATION 2026-06-26] Apply the arcade template
         * scaling (steer*0x168/256, grip*300/256) in BOTH dynamics modes so AI
         * cars get the same grip/steer values the player cars now get in both
         * modes (player path: td5_physics_init_vehicle_runtime). Previously this
         * was gated `get_dynamics()==0` (arcade only); SIMULATION skipped it,
         * leaving AI on raw template values. The user's consolidation makes
         * SIMULATION use arcade stats too, so the AI must match. */
        {
            /* [@ 0x00432FBC..0x00432FEC]: steer*0x168/256, grip*300/256. */
            *steer = (int16_t)(((int32_t)*steer * 0x168) >> 8);
            *grip  = (int16_t)(((int32_t)*grip  * 0x12C) >> 8); /* 0x12C = 300 */
        }
    }

    /* --- Second layer: mode/circuit/traffic/tier decision tree ---
     *
     * Mirrors [@ 0x00432FF0..0x004334E1] verbatim.
     *
     * Every leaf writes: steer (+0x68), grip (+0x2C), brake (+0x6E)=1000,
     *                    lspd_brake (+0x70)=1000, top_speed (+0x74)=branch_const
     * plus the rubber-band tuples: rb_behind_scale, rb_behind_range,
     *                              rb_ahead_scale, rb_ahead_range.
     */
    {
        int16_t *steer = (int16_t *)(g_ai_physics_template + 0x68);
        int16_t *grp   = (int16_t *)(g_ai_physics_template + 0x2C);
        int16_t *brake = (int16_t *)(g_ai_physics_template + 0x6E);
        int16_t *lspdb = (int16_t *)(g_ai_physics_template + 0x70);
        int16_t *spd   = (int16_t *)(g_ai_physics_template + 0x74);

        if (is_time_trial) {
            /* [@ 0x00432F01-1F] Time-Trial path — skip all template scaling,
             * write rb_*=0/0x40/0/0x40 only. No brake/spd writes. */
            g_rb_behind_scale = 0;
            g_rb_behind_range = 0x40;
            g_rb_ahead_scale  = 0;
            g_rb_ahead_range  = 0x40;
        } else if (!is_circuit) {
            /* [@ 0x00432FF7 JZ 0x00433178] !circuit branch */
            if (is_cop_chase) {
                /* [@ 0x00433181..0x004331F0] g_raceOverlayPresetMode == 4 (Cop Chase) */
                *steer = (int16_t)(((int32_t)*steer * 0x91) >> 8);   /* [@ 0x00433185-99] */
                *brake = 1000;                                       /* [@ 0x004331B3] */
                *lspdb = 1000;                                       /* [@ 0x004331B7] */
                *spd   = 0x3A1;                                      /* [@ 0x004331BB] */
                *grp   = (int16_t)(((int32_t)*grp   * 0xB9) >> 8);   /* [@ 0x004331A1-C4] */
                g_rb_behind_scale = 0x8C;                            /* [@ 0x004331C8] */
                g_rb_behind_range = 0x64;                            /* [@ 0x004331D2] */
                g_rb_ahead_scale  = 0xC0;                            /* [@ 0x004331DC] */
                g_rb_ahead_range  = 0x40;                            /* [@ 0x004331E6] */
            } else if (!has_traffic) {
                /* [@ 0x004331F5-FA reads gTrafficActorsEnabled; 0x004331FC
                 * loads gRaceDifficultyTier; 0x00433201 JNZ → traffic-on path.
                 * Fall through: P2P no-traffic tier dispatch. */
                switch (tier) {
                case 0:
                    /* [@ 0x00433300..0x00433370 tier-0] */
                    *steer = (int16_t)(((int32_t)*steer * 0xAA) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x3A1;
                    *grp   = (int16_t)(((int32_t)*grp * 0x100) >> 8); /* [@ 0x00433324] */
                    g_rb_behind_scale = 0xA0;                          /* [@ 0x00433345] */
                    g_rb_behind_range = 0x64;                          /* [@ 0x0043334F] */
                    g_rb_ahead_scale  = 0x96;                          /* [@ 0x00433359] */
                    g_rb_ahead_range  = 0x50;                          /* [@ 0x00433363] */
                    break;
                case 1:
                    /* [@ 0x00433299..0x004332FB] */
                    *steer = (int16_t)(((int32_t)*steer * 0xB4) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x3A1;                                   /* [@ 0x004332D2] */
                    *grp   = (int16_t)(((int32_t)*grp * 0x100) >> 8); /* [@ 0x004332B7] */
                    g_rb_behind_scale = 0xC8;                          /* [@ 0x004332DD] */
                    g_rb_behind_range = 0x4B;                          /* [@ 0x004332E7] */
                    g_rb_ahead_scale  = 0xC0;                          /* [@ 0x004332EC] */
                    g_rb_ahead_range  = 0x4B;                          /* [@ 0x004332F6] */
                    break;
                default: /* tier 2 */
                    /* [@ 0x0043321E..0x00433294] */
                    *steer = (int16_t)(((int32_t)*steer * 0xDC) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x433;                                   /* [@ 0x0043325F] */
                    *grp   = (int16_t)(((int32_t)*grp * 0x10E) >> 8);
                    g_rb_behind_scale = 0x10E;                         /* [@ 0x0043326C] */
                    g_rb_behind_range = 0x41;                          /* [@ 0x00433276] */
                    g_rb_ahead_scale  = 0x96;                          /* [@ 0x00433280] */
                    g_rb_ahead_range  = 0x50;                          /* [@ 0x0043328A] */
                    break;
                }
            } else {
                /* [@ 0x00433372..0x004334DF] P2P WITH traffic */
                switch (tier) {
                case 0:
                    /* [@ 0x00433478..0x004334DF] */
                    *steer = (int16_t)(((int32_t)*steer * 0xB4) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x3A1;
                    *grp   = (int16_t)(((int32_t)*grp * 0x100) >> 8);
                    g_rb_behind_scale = 0xB4;
                    g_rb_behind_range = 0x4B;
                    g_rb_ahead_scale  = 0xBE;
                    g_rb_ahead_range  = 0x64;
                    break;
                case 1:
                    /* [@ 0x00433402..0x00433476] note unique top_spd=0x3B9 */
                    *steer = (int16_t)(((int32_t)*steer * 0xBE) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x3B9;                                   /* [@ 0x00433441] */
                    *grp   = (int16_t)(((int32_t)*grp * 0x10E) >> 8);
                    g_rb_behind_scale = 0xC8;
                    g_rb_behind_range = 0x3C;
                    g_rb_ahead_scale  = 0xBE;
                    g_rb_ahead_range  = 0x64;
                    break;
                default: /* tier 2 */
                    /* [@ 0x00433389..0x004333FD] */
                    *steer = (int16_t)(((int32_t)*steer * 0xDC) >> 8);
                    *brake = 1000;
                    *lspdb = 1000;
                    *spd   = 0x433;
                    *grp   = (int16_t)(((int32_t)*grp * 0x122) >> 8);
                    g_rb_behind_scale = 0xDC;
                    g_rb_behind_range = 0x3C;
                    g_rb_ahead_scale  = 0x64;
                    g_rb_ahead_range  = 0x40;
                    break;
                }
            }
        } else {
            /* [@ 0x00432FFD..0x00433173] CIRCUIT branch — tier dispatch */
            switch (tier) {
            case 0:
                /* [@ 0x00433104..0x00433173] */
                *steer = (int16_t)(((int32_t)*steer * 0x91) >> 8);
                *brake = 1000;
                *lspdb = 1000;
                *spd   = 0x3A1;                                       /* [@ 0x0043313E] */
                *grp   = (int16_t)(((int32_t)*grp * 0xC8) >> 8);
                g_rb_behind_scale = 0x8C;                              /* [@ 0x0043314B] */
                g_rb_behind_range = 0x64;                              /* [@ 0x00433155] */
                g_rb_ahead_scale  = 0xC8;                              /* [@ 0x0043315F] */
                g_rb_ahead_range  = 0x37;                              /* [@ 0x00433169] */
                break;
            case 1:
                /* [@ 0x0043308C..0x004330FF] */
                *steer = (int16_t)(((int32_t)*steer * 0xA0) >> 8);
                *brake = 1000;
                *lspdb = 1000;
                *spd   = 0x3A1;                                       /* [@ 0x004330CA] */
                *grp   = (int16_t)(((int32_t)*grp * 0xEC) >> 8);
                g_rb_behind_scale = 0x96;                              /* [@ 0x004330D7] */
                g_rb_behind_range = 0x64;                              /* [@ 0x004330E1] */
                g_rb_ahead_scale  = 0xC0;                              /* [@ 0x004330EB] */
                g_rb_ahead_range  = 0x40;                              /* [@ 0x004330F5] */
                break;
            default: /* tier 2 */
                /* [@ 0x00433015..0x00433087] circuit tier-2 leaf */
                *steer = (int16_t)(((int32_t)*steer * 0xC3) >> 8);
                *brake = 1000;
                *lspdb = 1000;
                *spd   = 0x433;                                       /* [@ 0x00433052] */
                *grp   = (int16_t)(((int32_t)*grp * 0x104) >> 8);
                g_rb_behind_scale = 0xC8;                              /* [@ 0x0043305F] */
                g_rb_behind_range = 0x64;                              /* [@ 0x00433069] */
                g_rb_ahead_scale  = 0x78;                              /* [@ 0x00433073] */
                g_rb_ahead_range  = 0x40;                              /* [@ 0x0043307D] */
                break;
            }
        }
    }
}

void td5_ai_prepare_physics_template(void)
{
    ai_prepare_physics_template(g_td5.difficulty_tier, g_td5.track_type == TD5_TRACK_CIRCUIT, g_td5.traffic_enabled,
                                g_td5.wanted_mode_enabled, g_td5.time_trial_enabled);
}

/* [integ round Z] the traffic lane-commit table's one-time init, re-armed every race: it was
 * initialised once per PROCESS, so a race inherited the last race's committed lanes and cooldowns. */
static int s_ai_commit_init = 0;

void td5_ai_init_race_actor_runtime(void) {
    /* [S20 smart-traffic] reset per-actor smart-traffic state once per race
     * (route assignments, PRNG seeds, lane biases). Cheap; harmless when the
     * feature is disabled. */
    td5_traffic_smart_reset();
    /* [integ round Z] Per-race AI state that lived for the whole PROCESS: the AI tick counter
     * (every % 30 / % 60 / % 300 gate and the traffic re-strand windows key on it; td5_ai_init sets
     * it once at boot) and the traffic lane-commit table. A selftest row ran differently alone and
     * after other rows. TD5RE_AI_RACE_COUNTER_RESET=0 keeps the old carry-over (A/B). */
    if (td5_env_flag_on("TD5RE_AI_RACE_COUNTER_RESET")) {
        g_ai_frame_counter = 0;
        s_ai_commit_init = 0;
    }
    TD5_LOG_I(LOG_TAG, "ai race init: frame counter + lane-commit table reset (TD5RE_AI_RACE_COUNTER_RESET=%d)",
              td5_env_flag_on("TD5RE_AI_RACE_COUNTER_RESET"));
    /* [SmartAI overhaul] derive per-car skill + per-car branch tie-breaks once
     * per race (cheap; only consumed when SmartAI is on). Must run after
     * g_td5.difficulty_tier is set for this race. */
    /* SmartAI per-car skill: seeded whenever the mode isn't CLASSIC (not gated
     * on the legacy smart_ai flag). [round Z ZC] The DRIVER model is gone. */
    za_knobs();
    if (g_active_td6_level > 0)
        TD5_LOG_I(LOG_TAG, "td6_branch_route: %s (TD5RE_TD6_BRANCH_ROUTE), sight line %s (TD5RE_TD6_BRANCH_SIGHT)",
                  s_td6_branch_route_on == 2 ? "branch heading" :
                  s_td6_branch_route_on == 1 ? "branch heading + centre + mouth" : "route table bytes",
                  s_td6_branch_sight_on ? "on" : "off");
    /* [round F FD] the corridor-exit aim (ai_corr_exit_rb) is part of the SHARED aim, so it is armed for CLASSIC
     * too, unlike the SMART-only corridor AI (ai_corr_race_init runs inside the SMART init) */
    s_corr_exit_aim = (td5_trackgen_is_generated_slot(g_td5.track_index) && td5_track_corridor_count() > 0)
                    ? td5_env_int("TD5RE_AI_CORR_EXIT_AIM", 1, 0, 2) : 0;
    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) s_corr_exit_logged[i] = -1;
    TD5_LOG_I(LOG_TAG, "corr_exit_aim: %d (TD5RE_AI_CORR_EXIT_AIM: 1 both sides, 2 left corridors, 0 off; generated tracks)",
              s_corr_exit_aim);
    if (td5_ai_mode() != TD5_AI_MODE_CLASSIC) td5_ai_smart_race_init();
    ai_smart_line_race_init();   /* [round Z ZC] after the smart init; clears in CLASSIC */
    ai_crest_race_init();        /* [round I ID item 1] */
    td5_ai_line_stats_reset();
    /* [CONFIRMED @ InitializeRaceActorRuntime 0x00432E60 reads gRaceDifficultyTier
     * @ 0x00463210 throughout the Layer-2 decision tree.] The port previously
     * read a file-static `g_race_difficulty_tier` that was never written —
     * route through g_td5.difficulty_tier (which ConfigureGameTypeFlags writes
     * at td5_frontend.c:2675 mirroring the original's switch at 0x00410CA0). */
    int tier = g_td5.difficulty_tier;
    int is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    int has_traffic = g_td5.traffic_enabled;
    /* [@ 0x00432FF0] Cop Chase ("wanted mode") branch — original gates on
     *   [0x00466e94] gTrackIsCircuit==0 && [0x004aaf74] g_raceOverlayPresetMode==4.
     * g_raceOverlayPresetMode=4 is set ONLY by ConfigureGameTypeFlags case 8
     * (Cop Chase). The port's previous `is_pitbull = race_rule_variant==4`
     * was misnamed AND wrong: race_rule_variant=4 is set by case 6 (Ultimate),
     * not Cop Chase. */
    int is_cop_chase = g_td5.wanted_mode_enabled;
    int is_time_trial = g_td5.time_trial_enabled;
    int racer_count;

    if (!g_route_state_base) {
        g_route_state_base = g_route_state_storage;
    }

    /* --- Active actor count --- */
    if (is_time_trial) {
        g_active_actor_count = (g_td5.split_screen_mode > 0) ? 2 : 1;
    } else if (td5_roam_active()) {
        /* [GEO FREE ROAM F3-B] roam spawns one actor (td5_game.c, set just before this
         * call): keep its count, or the 6-slot default below brings back the five
         * zeroed decoration slots with no car definition behind them */
        g_active_actor_count = g_td5.total_actor_count > 0 ? g_td5.total_actor_count : 1;
    } else if (g_traffic_slot_base > TD5_LEGACY_RACE_SLOTS) {
        /* [PORT ENHANCEMENT] big split-screen field. Traffic (if enabled) spawns
         * at g_traffic_slot_base..+TD5_MAX_TRAFFIC_SLOTS, so the active-actor
         * count must reach those slots; otherwise it's just the racers. */
        if (has_traffic) {
            g_active_actor_count = g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS;
        } else {
            int total = g_td5.num_human_players + g_td5.num_ai_opponents;
            if (total < 1) total = 1;
            if (total > TD5_MAX_RACER_SLOTS) total = TD5_MAX_RACER_SLOTS;
            g_active_actor_count = total;
        }
    } else if (has_traffic) {
        g_active_actor_count = TD5_LEGACY_RACE_SLOTS + TD5_MAX_TRAFFIC_SLOTS;  /* 12 */
    } else {
        g_active_actor_count = TD5_LEGACY_RACE_SLOTS;  /* 6 */
    }
    g_td5.total_actor_count = g_active_actor_count;
    racer_count = is_time_trial
                  ? ((g_td5.split_screen_mode > 0) ? 2 : 1)
                  : TD5_MAX_RACER_SLOTS;

    memset(g_route_state_storage, 0, sizeof(g_route_state_storage));
    memset(g_actor_forward_track_component, 0, sizeof(g_actor_forward_track_component));
    memset(g_actor_route_steer_bias, 0, sizeof(g_actor_route_steer_bias));
    memset(g_slot_state, 0, sizeof(g_slot_state));

    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; ++i) {
        int32_t *rs = route_state(i);
        int selector = 0;

        rs[RS_SLOT_INDEX] = i;
        rs[RS_ENCOUNTER_HANDLE] = -1;
        rs[RS_DEFAULT_THROTTLE] = g_default_throttle[i];
        /* [CONFIRMED @ InitializeRaceActorRuntime 0x00433526]: the original
         * seeds gActorDefaultRouteSteerBias[i] = live_throttle[i] for ALL 12
         * actors (MOV [EAX+0x10], live[i]; loop covers the full actor pool),
         * NOT just racers 0-5. UpdateActorRouteThresholdState reads this bias
         * (port mirror g_actor_route_steer_bias[]) and writes it to the actor's
         * throttle word (+0x33E) in its fallback branch. The per-tick rubber-band
         * recompute (@0x00432D60) overwrites only slots 0-5, so the seed for the
         * encounter-cop slot 9 (= g_default_throttle[9] = 0x2bc) must be planted
         * here or the hijacked cop has zero throttle. The port previously left
         * g_actor_route_steer_bias[] memset to 0 and only the rubber-band (0-5)
         * populated it, starving slot 9. [FIX 2026-06-01 cops-traffic] */
        g_actor_route_steer_bias[i] = g_default_throttle[i];
        if (g_default_throttle[i] != 0 && i >= g_traffic_slot_base) {
            TD5_LOG_I(LOG_TAG,
                      "init_actor_runtime: encounter-cop slot=%d seeded "
                      "route_steer_bias=live_throttle=%d (0x%X)",
                      i, g_default_throttle[i], g_default_throttle[i]);
        }
        rs[RS_RECOVERY_STAGE] = 0;
        rs[RS_ROUTE_DIRECTION_POLARITY] = 0;

        /* [CONFIRMED via InitializeRaceActorRuntime @ 0x00432e60 decomp]
         * Route-table selection is by slot parity, not sub_lane:
         *   (slot & 1) == 1 (odd)  → LEFT.TRK  (selector 0, canonical)
         *   (slot & 1) == 0 (even) → RIGHT.TRK (selector 1, junction remap active)
         *
         * 2026-05-18 BlueRidge regression follow-up — track-aware override:
         *
         * Orig's UpdateRaceActors @ 0x00436A70 runs PATH 2b (selector=0, ptr
         * UNCHANGED) when span_norm < junction main_target. The Moscow agent's
         * 2412baf port correctly mirrors this — even slots keep init RIGHT in
         * PATH 2b. This matches orig on Moscow / Edinburgh / Sydney / Jarash /
         * Honolulu where even slots remain RIGHT at sub_tick=0 capture.
         *
         * BUT snapshot evidence on BlueRidge shows orig has ALL slots reading
         * the SAME route_table_ptr (LEFT) at sub_tick=0 — meaning orig writes
         * LEFT to even slots somewhere between init and sub_tick=0 capture via
         * a path not visible in the static disassembly audited (UpdateRaceActors
         * + InitializeRaceActorRuntime + InitializeTrafficActorsFromQueue all
         * checked — only PATH 1 and PATH 2a write the ptr field). Likely an
         * earlier UpdateRaceActors call with different span_norm, or another
         * init function we haven't traced.
         *
         * Empirical discriminator: smallest junction main_target falls in the
         * window [200, 400):
         *   - BlueRidge:  smallest mt=301 → IN window → force LEFT
         *   - Honolulu:   smallest mt=156 → BELOW → keep parity (orig=RIGHT)
         *   - Moscow:     smallest mt=500 → ABOVE → keep parity (orig=RIGHT)
         *   - Edinburgh:  smallest mt=741 → ABOVE → keep parity
         *   - Sydney:     smallest mt=510 → ABOVE → keep parity
         *   - Jarash:     no junctions   → keep parity
         *
         * Honolulu's low mt=156 means PATH 2a *could* fire there for spans near
         * 156, but slot 0 spawns at ~102 — so orig keeps even=RIGHT (PATH 2b).
         * Moscow's mt=500 means PATH 2a never fires for typical spawn spans.
         * BlueRidge's mt=301 is the sweet spot where orig somehow ends up at
         * LEFT for all slots — mechanism unclear, empirically validated.
         *
         * Sweep results pre-fix → post-fix (sub_tick=1 filtered):
         *   blueridge_ai_viper:   33 → 18 (-15)  ✓ matches pre-2412baf baseline
         *   blueridge_ai_viper sub3: 17 → 5 (-12) bonus
         *   honolulu_ai_viper:    49 → 49 (no change)
         *   honolulu_hum_viper:   37 → 37 (no change)
         *   actual_moscow_ai:     20 → 20 (no change — Moscow agent's -14 held)
         *   edinburgh_ai_viper:   61 → 61 (no change)
         *   sydney_ai_viper:      28 → 28 (no change)
         *   jarash_ai_viper:      40 → 40 (no change) */
        /* Data-swap: for SoloAISlot=N, give slot 0 the parity-based
         * selector that slot N would have. Lets us A/B test the AI on
         * either route-table (LEFT vs RIGHT) within solo mode without
         * touching the camera/render pipeline. Only applies to slot 0
         * itself (the camera target); other slots keep natural parity. */
        int effective_parity = i;
        if (g_td5.solo_mode_synth && i == 0 && g_td5.split_screen_mode == 0) {
            int N = g_td5.ini.solo_ai_slot;
            if (N >= 0 && N < TD5_MAX_RACER_SLOTS) effective_parity = N;
        }
        selector = (effective_parity & 1) ? 0 : 1;
        if (selector == 1) {
            int junction_count = td5_track_get_junction_count();
            const uint8_t *jt   = td5_track_get_junction_entries();
            if (jt && junction_count > 0) {
                int smallest_mt = INT_MAX;
                for (int j = 0; j < junction_count; j++) {
                    int mt = (int)(*(const uint16_t *)(jt + j * 6 + 4));
                    if (mt > 0 && mt < smallest_mt) smallest_mt = mt;
                }
                if (smallest_mt >= 200 && smallest_mt < 400) {
                    selector = 0;
                }
            }
        }
        rs[RS_ROUTE_TABLE_SELECTOR] = selector;
        rs[RS_ROUTE_TABLE_PTR] = ROUTE_TABLE_HANDLE(selector);
        g_last_logged_opcode[i] = -1;
    }

    /* Player-as-AI: leave slot 0 at 0 so td5_ai_update_race_actors drives
     * it and td5_ai_compute_rubber_band treats it as an AI racer. Mirrors
     * the original attract-mode slot-state write at 0x0042ACCF. */
    if (!g_td5.ini.player_is_ai) {
        g_slot_state[0] = 1;
    } else {
        TD5_LOG_I(LOG_TAG,
                  "player_is_ai=1 -> AI slot_state[0]=0 (autopilot active)");
    }
    if (g_td5.split_screen_mode > 0 && racer_count > 1 && !g_td5.ini.player_is_ai) {
        /* [PORT ENHANCEMENT] mark slots 1..num_human_players-1 as human (N-way).
         * Skipped when player_is_ai so every local slot stays AI autopilot.
         * Under others_ai, slots 1..N-1 are AI (0) instead so only slot 0 is
         * human — the AI's g_slot_state MUST agree with td5_game.c's
         * s_slot_state or the AI skips those slots (player state) AND no input
         * drives them, leaving them parked. */
        int humans = g_td5.num_human_players;
        int human_state = g_td5.ini.others_ai ? 0 : 1;
        if (humans > TD5_MAX_VIEWPORTS) humans = TD5_MAX_VIEWPORTS;
        for (int k = 1; k < humans && k < g_traffic_slot_base; k++)
            g_slot_state[k] = human_state;
        if (g_td5.ini.others_ai)
            TD5_LOG_I(LOG_TAG,
                      "others_ai=1 -> AI g_slot_state[1..%d]=0 (slot 0 = human)",
                      (humans < g_traffic_slot_base ? humans : g_traffic_slot_base) - 1);
    }
    /* [MP AI TEST PLAYERS 2026-06-25] Simulated AI players occupy human-pool slots
     * but are AI-driven. This g_slot_state[] table is SEPARATE from td5_game.c's
     * s_slot_state[] (see the split-screen + network notes), so the InitRace
     * mp_ai_player_mask flip does NOT reach here — without this the masked slots
     * stay g_slot_state==1 (human) and ai_update_single_racer skips them, leaving
     * the cars parked. Mirror the InitRace per-slot flip so the AI drives them. */
    if (g_td5.mp_ai_player_mask) {
        int humans = g_td5.num_human_players;
        if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
        for (int k = 1; k < humans; k++)
            if (((g_td5.mp_ai_player_mask >> k) & 1u) && g_slot_state[k] == 1)
                g_slot_state[k] = 0;   /* AI test-player drives itself */
        TD5_LOG_I(LOG_TAG,
                  "mp_ai_player_mask=0x%X -> AI g_slot_state simulated slots = 0",
                  g_td5.mp_ai_player_mask);
    }
    /* [ITEM 2 2026-06-19] Network race: the AI's g_slot_state MUST agree with
     * td5_game.c's s_slot_state (see the split-screen note above) or the AI
     * drives a human's car. Mark every roster-occupied slot human -- the roster
     * is replicated identically on every peer, so this is deterministic. Without
     * it, a joining client's own slot stayed g_slot_state=0 and the AI overwrote
     * its controls every tick ("player is AI" on the client). s_slot_state alone
     * (td5_game.c) was NOT enough -- the AI reads THIS array. */
    if (g_td5.network_active) {
        int k;
        for (k = 0; k < g_traffic_slot_base; k++)
            if (td5_net_is_slot_active(k))
                g_slot_state[k] = 1;
    }
    /* Wanted mode (cop chase): slots 2-5 are inactive (no AI, no physics dispatch).
     * Mirrors gRaceSlotStateTable init at 0x42ABF8 for non-zero game types. */
    if (g_td5.wanted_mode_enabled) {
        /* MP cop chase keeps the human suspects + the AI-cop slot (the cop sits at
         * slot num_human_players, AI-driven via g_slot_state==0); SP wanted keeps
         * the faithful slots 0-1. MUST match td5_game.c's s_slot_state field. */
        int keep = td5_game_cop_chase_field();
        if (keep <= 0) keep = 2;
        for (int k = keep; k < g_traffic_slot_base; k++)
            g_slot_state[k] = 3;
        TD5_LOG_I(LOG_TAG, "wanted_mode: g_slot_state[%d..] = 3 (inactive, field=%d)", keep, keep);
    }
    /* Drag race: slots 2..5 are decoration (no AI dispatch). Mirrors the
     * same override in td5_game.c:849-857 so the two parallel slot-state
     * tables stay consistent. Without this, the synthetic drag driver in
     * ai_update_single_racer case 0x00 fires for slots 2..5 too — and
     * those slots have no spawned actor, so the drive command lands on
     * uninitialized memory. */
    if (g_td5.drag_race_enabled) {
        /* [CHUNK 2 fix] Keep g_slot_state active for EVERY drag racer, not a
         * hardcoded 2. This table is separate from td5_game.c's s_slot_state,
         * which uses td5_game_drag_active_racers() (td5_game.c:2759); the old
         * `k=2` here disabled every drag racer past slot 1 in the AI table, so
         * MP drag AI-player slots got no synthetic throttle and never launched
         * (and slot 1 vs slot 0 diverged). Mirror the game table's count. */
        int keep = td5_game_drag_active_racers();
        if (keep < 2) keep = 2;
        for (int k = keep; k < g_traffic_slot_base; k++)
            g_slot_state[k] = 3;
        TD5_LOG_I(LOG_TAG, "drag_race: g_slot_state[%d..] = 3 (inactive, active=%d)",
                  keep, keep);
    }

    /* Solo mode synth (Time Trial mapped to gt=0 — see ConfigureGameTypeFlags
     * case 7): slots 1..5 inactive. Mirrors td5_game.c:1215-1222. */
    if (g_td5.solo_mode_synth && g_td5.split_screen_mode == 0) {
        for (int k = 1; k < g_traffic_slot_base; k++)
            g_slot_state[k] = 3;
        TD5_LOG_I(LOG_TAG, "solo_mode_synth: g_slot_state[1..5] = 3 (inactive)");
    }

    /* Single race / Quick Race reduced field [PORT ENHANCEMENT]: disable racer
     * slots beyond the configured total (humans + AI opponents) so the AI does
     * NOT drive the dropped opponents. MUST mirror the same override in
     * td5_game.c InitRace — the AI's g_slot_state[] is a SEPARATE table from
     * the game's s_slot_state[], and without this the dropped slots stay
     * g_slot_state==0 (AI) and get driven (they were seen spawning + circling).
     * Guarded on num_human_players>=1 so an un-configured launch keeps the grid. */
    if (!is_time_trial && !g_td5.drag_race_enabled && !g_td5.wanted_mode_enabled &&
        !(g_td5.solo_mode_synth && g_td5.split_screen_mode == 0) &&
        g_td5.num_human_players >= 1) {
        int total = g_td5.num_human_players + g_td5.num_ai_opponents;
        if (total < 1) total = 1;
        if (total > TD5_MAX_RACER_SLOTS) total = TD5_MAX_RACER_SLOTS;
        for (int k = total; k < g_traffic_slot_base; k++)
            g_slot_state[k] = 3;
        TD5_LOG_I(LOG_TAG, "single-race: g_slot_state[%d..5] = 3 (humans=%d opponents=%d)",
                  total, g_td5.num_human_players, g_td5.num_ai_opponents);
    }

    /* [round Y YJ item 2] the template restore + both scaling layers live in ai_prepare_physics_template, which
     * td5_game.c also runs BEFORE td5_physics_init_vehicle_runtime binds the AI slots (idempotent: it restarts
     * from the pristine copy). Re-run here so a caller that skips the early call keeps the old result. */
    ai_prepare_physics_template(tier, is_circuit, has_traffic, is_cop_chase, is_time_trial);

    /* Cop Chase (wanted_mode): initialize gWantedDamageStateTable proxy.
     * Original: InitializeWantedHudOverlays @ 0x43D2FC sets all 6 int16 entries
     * to 0x1000, but ONLY when g_wantedModeEnabled != 0 [CONFIRMED @ orig
     * decomp 0x0043D2D0]. Port was missing this gate, leaving wanted_damage
     * = 0x1000 in non-cop-chase races. Inert in wanted_mode=0 (no consumers
     * read it), but visible as a diff vs orig in pool13 captures. */
    if (g_td5.wanted_mode_enabled) {
        for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++)
            g_wanted_damage_state[i] = 0x1000;
        td5_ai_reset_wanted_state();   /* overlay slot -> -1 (orig @ 0x0043D2FC) */
        TD5_LOG_I(LOG_TAG,
                  "Cop Chase: g_wanted_damage_state[0..5]=0x1000 "
                  "(mirrors gWantedDamageStateTable init @ 0x0043D2FC)");
    }

    /* Initialize encounter globals */
    g_encounter_tracked_handle = -1;
    g_encounter_cooldown = 0;
    g_encounter_enabled = g_td5.special_encounter_enabled;

    /* Initialize traffic actors from queue if traffic is enabled */
    if (g_active_actor_count > g_traffic_slot_base) {
        td5_ai_init_traffic_actors();
    }

    td5_ai_refresh_route_state();

    for (int i = 0; i < g_active_actor_count; ++i) {
        TD5_LOG_I(LOG_TAG,
                  "Init AI runtime: slot=%d tier=%d mode=%d rb_behind=(scale=%d range=%d) rb_ahead=(scale=%d range=%d)",
                  i,
                  tier,
                  g_slot_state[i],
                  g_rb_behind_scale,
                  g_rb_behind_range,
                  g_rb_ahead_scale,
                  g_rb_ahead_range);
    }
}

/* ========================================================================
 * AI Steering Bias  (0x4340C0  UpdateActorSteeringBias)
 *
 * 4-layer steering pipeline:
 *   Layer 1: Route heading (computed externally, passed as heading delta)
 *   Layer 2: Offset bias (lateral avoidance from UpdateActorTrackOffsetBias)
 *   Layer 3: Threshold state (from UpdateActorRouteThresholdState)
 *   Layer 4: Steering bias (this function)
 *
 * Speed-dependent with 3 deviation bands:
 *   < 0x400: direct steering delta (sin-scaled if < 0x100)
 *   0x400-0x7FF: ramp-up with accumulator (0x40/tick, max 0x100)
 *   >= 0x800: emergency snap (0x4000/tick)
 *
 * param route_state: pointer to this actor's route state dword array
 * param steer_weight: 0x10000 (braking), 0x20000 (coasting), 0x4000 (script)
 *
 * [CONFIRMED @ 0x004340C0] Byte-faithful with orig UpdateActorSteeringBias.
 * L5 audit 2026-05-18 (TD5_pool0 read-only):
 *   - Field offsets match: longitudinal_speed +0x314, rear_axle_slip +0x320,
 *     steering_cmd +0x30C, steering_ramp_accum +0x33A, slot_index +0xD4 (RS[0x35]).
 *   - RS[0x16]/[0x17] = LEFT/RIGHT_DEVIATION (param_1+0x58/+0x5C).
 *   - abs(longitudinal_speed >> 8) via XOR-sign idiom matches.
 *   - rate cap iVar2 = 0xC0000 / ((|v|*0x400)/(slip²+0x400) + 0x40) match.
 *   - cap iVar3 = 0x1800000 / ((|v|*0x10000)/(slip²+0x10000) + 0x100) match.
 *   - NESTED cascade structure (LEFT<0x800 → LEFT<0x401 → param_2==0 OR
 *     LEFT<0x100 OR 0x100<=LEFT<0x401; ELSE 0x401<=LEFT<0x800 +0x4000;
 *     ELSE RIGHT<0x401 mirror; ELSE -0x4000) all branches walked.
 *   - Script-ramp branch: ramp += 0x40 if <0x100; bias = curr + sar_rz(iVar2*ramp, 8);
 *     write bias FIRST, then conditional overwrite to iVar3 (LEFT) or -iVar3 (RIGHT).
 *     The RIGHT mirror uses `iVar4 <= iVar7` (skip overwrite) vs port
 *     `param_2 <= bias` — semantically identical.
 *   - Sin-fine branch uses sar_rz with 0xFFF mask (n=12). Match.
 *   - Final clamp ±0x18000 match (orig 0xfffe8000 == -0x18000).
 *   - ai_sin_fixed12 uses libm sin*4096 truncate vs original's int LUT; both
 *     yield int32 (same integer values within FPU precision). Pre-existing
 *     known class — see float-LUT trig commit 4e71a88.
 * ======================================================================== */

/* Pilot tracing — per-function entry/exit emitter for pool10 / 0x004340C0. */

/* Thread-local-style call-site hint. Set by each port caller immediately
 * before invoking td5_ai_update_steering_bias() so the trace probe can
 * attribute rows to "track_behavior", "traffic_plan", or "script_advance"
 * (mirroring the Frida probe's return-address classification). */


/* [task#19 2026-06-12] TD6 AI steering damping.
 * The faithful cascade (td5_ai_update_steering_bias) adds a FLAT ±steer_weight
 * per tick whenever the heading deviation is in the mid band (0x100..0x401).
 * For RACERS the weight is 0x20000 — LARGER than the ±0x18000 saturation clamp —
 * so a single mid-band tick snaps the steering to full lock; when the heading
 * error flips sign (which it does every few ticks on TD6's curvy converted
 * routes + pulsing-lane_count geometry that scrapes the rails) the car slams
 * full-lock the other way => the reported violent zig-zag, wall scrapes and lost
 * speed. The original never hits the mid band on its hand-authored TD5 routes,
 * so this is a TD6-data problem, fixed by ramping the steering over several
 * ticks instead of snapping. Scale the weight down on TD6 only (native TD5 is
 * byte-faithful and untouched). Knob TD5RE_TD6_AI_STEER = percent of the
 * faithful weight (default 30; 100 = faithful, clamped 5..100). */
/* [task#19] A/B knob for the TD6 drivable-band clamp in smart_lane_bias
 * (TD5RE_TD6_AI_BAND=0 disables; default on). */
static int td6_ai_band_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_TD6_AI_BAND"); }
    return s;
}

/* [task#19] TD6 proportional+self-centering steering law (port of TD6.exe's
 * FUN_0043a290). TD6 (a later engine build) REWROTE the 1999 TD5 steering
 * cascade we ported: TD5 uses BANDED flat slams (±0x8000/±0x20000 per tick in
 * the mid deviation band) and NO centering (holds the last value), which limit-
 * cycles on TD6's curvy converted routes. TD6 instead ramps the steering toward
 * a PROPORTIONAL target (|deviation|*gain) at the speed-scaled rate cap, and
 * SELF-CENTERS (decays toward 0) when aligned. TD5RE_TD6_AI_PROP=0 disables
 * (back to the faithful banded cascade). */
static int td6_prop_steer_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_TD6_AI_PROP"); }
    return s;
}

/* Proportional gain: steer cap = |signed_deviation| * gain (deviation is a
 * 12-bit angle 0..0x800). TD6's per-car gain is iVar3/8 in [0..0x100]; 0x80 is a
 * stable midpoint. Knob TD5RE_TD6_AI_GAIN (clamped 0x10..0x100). */
static int32_t td6_steer_gain(void) {
    static int g = -1;
    if (g < 0) {
        g = td5_env_int("TD5RE_TD6_AI_GAIN", 0x80, 0x10, 0x100);
    }
    return g;
}

 int32_t td5_ai_td6_steer_weight(int32_t w) {
    static int s_pct = -1;
    if (s_pct < 0) {
        s_pct = td5_env_int("TD5RE_TD6_AI_STEER", 100, 5, 100);   /* default OFF: weight-damping alone didn't help */
    }
    if (g_active_td6_level <= 0 || s_pct >= 100) return w;
    return (int32_t)(((int64_t)w * (int64_t)s_pct) / 100);
}

void td5_ai_update_steering_bias(int *route_state, int32_t steer_weight) {
    /* Literal translation of UpdateActorSteeringBias @ 0x4340C0.
     *
     * NESTED cascade (NOT parallel left/right):
     *   if (LEFT < 0x800) left-side branches
     *   else if (RIGHT < 0x401) right-side small branches
     *   else -0x4000
     *
     * This prevents the aligned case (LEFT=0xFFF, RIGHT=0) from
     * incorrectly firing the LEFT-emergency path and saturating steer_cmd.
     *
     * param_2 == 0 path is SCRIPT mode (uses actor ramp accumulator +0x33A
     * and iVar2-rate-limited update with clamp to iVar3).
     * param_2 != 0 path is NORMAL mode (uses SinFixed12bit for fine bands
     * and direct param_2 addition for mid bands).
     * Clamp at end is always ±0x18000.
     */
    int   slot       = route_state[RS_SLOT_INDEX];
    char *actor      = actor_ptr(slot);
    int32_t iVar6    = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    int32_t sign_mask = iVar6 >> 31;
    int32_t iVar4    = ACTOR_I32(actor, ACTOR_REAR_AXLE_SLIP) >> 8;
    int32_t iVar2, iVar3;
    int32_t left_dev, right_dev;
    int32_t bias;
    int32_t param_2 = steer_weight;

    iVar4 = iVar4 * iVar4;                           /* rear_slip_excess_shifted² */
    iVar6 = ((iVar6 >> 8) ^ sign_mask) - sign_mask;  /* abs(longitudinal_speed >> 8) */

    /* iVar2 = per-tick rate cap (small-band script path) */
    iVar2 = 0xC0000 / (((iVar6 * 0x400) / (iVar4 + 0x400)) + 0x40);

    /* iVar3 = absolute steering cap (small-band script path) */
    iVar3 = 0x1800000 / (((iVar6 * 0x10000) / (iVar4 + 0x10000)) + 0x100);

    left_dev  = route_state[RS_LEFT_DEVIATION];
    right_dev = route_state[RS_RIGHT_DEVIATION];

    /* [task#19 2026-06-12] TD6 proportional + self-centering steering law
     * (port of TD6.exe FUN_0043a290 @0x0043a290). Replaces the banded TD5 slam
     * on TD6 tracks for normal driving (param_2 != 0). Derive the SIGNED angular
     * deviation from our RIGHT deviation (RIGHT in [0,0x800] = steer right by
     * that much; (0x800,0xFFF] wraps to a left error): sdev = +right..-left,
     * matching TD6's `((target-heading-0x800)&0xfff)-0x800`. Then: ramp the
     * steering command toward a proportional cap (|sdev|*gain) at the speed-
     * scaled rate cap, decelerating through zero on a reversal, and DECAY toward
     * 0 (self-centre, 4x rate) when aligned — exactly TD6's three branches
     * (flags&1 / flags&2 / flags&3==0). The steering-ramp accumulator (+0x33A)
     * eases the correction in, as in TD6. */
    if (param_2 != 0 && g_active_td6_level > 0 && td6_prop_steer_enabled()) {
        int32_t cur   = ACTOR_I32(actor, ACTOR_STEERING_CMD);
        int16_t ramp  = ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM);
        int32_t sdev  = (right_dev < left_dev) ? -right_dev : left_dev;  /* + = steer positive (cascade sign) */
        int32_t inner = (iVar6 * 0x40) / (iVar4 + 0x40);          /* speed/slip term */
        int32_t rate  = (int32_t)(0xC0000 / (inner + 0x40));      /* TD6 per-tick rate cap */
        int32_t mag   = (sdev < 0) ? -sdev : sdev;
        int32_t cap   = mag * td6_steer_gain();                   /* proportional target */
        if (cap > 0x18000) cap = 0x18000;

        if (sdev > 0x40) {                       /* steer RIGHT toward +cap */
            if (ramp < 0x100) ramp += 0x40;
            if (cur < 0) cur += rate * 2;        /* decel through zero on reversal */
            else         cur += ((int32_t)ramp * rate) >> 8;
            if (cur > cap) cur = cap;
        } else if (sdev < -0x40) {               /* steer LEFT toward -cap */
            if (ramp < 0x100) ramp += 0x40;
            if (cur > 0) cur -= rate * 2;
            else         cur -= ((int32_t)ramp * rate) >> 8;
            if (cur < -cap) cur = -cap;
        } else {                                 /* aligned: SELF-CENTRE (decay to 0) */
            if (ramp > 0) ramp -= 0x40;
            int32_t dec = rate * 4;
            if (cur > dec)       cur -= dec;
            else if (cur < -dec) cur += dec;
            else                 cur = 0;
        }
        if (cur > 0x18000)       cur = 0x18000;
        else if (cur < -0x18000) cur = -0x18000;

        ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM) = ramp;
        ACTOR_I32(actor, ACTOR_STEERING_CMD)        = cur;
        if ((g_ai_frame_counter % 60u) == 0u)
            TD5_LOG_I(LOG_TAG, "td6_prop_steer: slot=%d sdev=%d cap=%d rate=%d out=%d",
                      slot, sdev, cap, rate, cur);
        return;
    }

    if (left_dev < 0x800) {
        if (left_dev < 0x401) {
            if (param_2 == 0) {
                /* Script mode: ramp-accumulated delta, clamp to +iVar3 */
                int16_t ramp = ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM);
                if (ramp < 0x100) {
                    ramp += 0x40;
                    ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM) = ramp;
                }
                iVar2 = (int32_t)ramp * iVar2;
                bias = ACTOR_I32(actor, ACTOR_STEERING_CMD)
                     + ((iVar2 + ((iVar2 >> 31) & 0xFF)) >> 8);
                ACTOR_I32(actor, ACTOR_STEERING_CMD) = bias;
                if (iVar3 < bias) {
                    ACTOR_I32(actor, ACTOR_STEERING_CMD) = iVar3;
                }
                goto clamp_end;
            }
            if (left_dev < 0x100) {
                /* Normal mode, fine deviation: proportional correction.
                 * [CONFIRMED @ 0x4340C0 via 0x0040a700, and LUT init
                 * BuildSinCosLookupTables @ 0x0040a650]
                 * Original calls FUN_0040a700(raw_deviation) = SinFixed12bit.
                 * g_sinCosLut_fixed12 is a COSINE table (init stores cos(i*step)*4096),
                 * so LUT[(arg - 0x400) & 0xFFF] = cos(arg - π/2) = +sin(arg).
                 * For small deviation the return is ≈ arg, producing a
                 * proportional correction. sin(0) = 0 → aligned car (left=0xFFF
                 * right=0 fires this branch via the right mirror) stays put. */
                int32_t t   = ai_steer_sin(left_dev);   /* [round Y YB] SinFixed12bit @ 0x00434175 */
                int32_t mul = t * param_2;
                ACTOR_I32(actor, ACTOR_STEERING_CMD) =
                    ACTOR_I32(actor, ACTOR_STEERING_CMD)
                    + ((mul + ((mul >> 31) & 0xFFF)) >> 12);
                TD5_LOG_I(LOG_TAG, "cascade_left_fine: slot=%d L=%d w=%d t=%d",
                          slot, left_dev, param_2, t);
                goto clamp_end;
            }
            /* 0x100 <= left_dev < 0x401: direct add param_2 */
            param_2 = ACTOR_I32(actor, ACTOR_STEERING_CMD) + param_2;
        } else {
            /* 0x401 <= left_dev < 0x800: fixed +0x4000 */
            param_2 = ACTOR_I32(actor, ACTOR_STEERING_CMD) + 0x4000;
        }
    } else if (right_dev < 0x401) {
        if (param_2 == 0) {
            /* Script mode mirror: subtract, clamp to -iVar3 */
            int16_t ramp = ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM);
            if (ramp < 0x100) {
                ramp += 0x40;
                ACTOR_I16(actor, ACTOR_STEERING_RAMP_ACCUM) = ramp;
            }
            iVar2 = (int32_t)ramp * iVar2;
            bias = ACTOR_I32(actor, ACTOR_STEERING_CMD)
                 - ((iVar2 + ((iVar2 >> 31) & 0xFF)) >> 8);
            param_2 = -iVar3;
            ACTOR_I32(actor, ACTOR_STEERING_CMD) = bias;
            if (param_2 <= bias) {
                goto clamp_end;
            }
            /* fall through: write -iVar3 as new bias */
        } else {
            if (right_dev < 0x100) {
                /* +sin via FUN_0040a700 mirror — see left fine-band comment.
                 * Aligned car (delta=0) -> LEFT=0xFFF, RIGHT=0: this path
                 * fires with sin(0)=0 → no correction → car stays aligned. */
                int32_t t   = ai_steer_sin(right_dev);  /* [round Y YB] SinFixed12bit @ 0x00434227 */
                int32_t mul = t * param_2;
                ACTOR_I32(actor, ACTOR_STEERING_CMD) =
                    ACTOR_I32(actor, ACTOR_STEERING_CMD)
                    - ((mul + ((mul >> 31) & 0xFFF)) >> 12);
                TD5_LOG_I(LOG_TAG, "cascade_right_fine: slot=%d R=%d w=%d t=%d",
                          slot, right_dev, param_2, t);
                goto clamp_end;
            }
            /* 0x100 <= right_dev < 0x401: direct sub param_2 */
            param_2 = ACTOR_I32(actor, ACTOR_STEERING_CMD) - param_2;
        }
    } else {
        /* LEFT >= 0x800 AND RIGHT >= 0x401: emergency snap -0x4000 */
        param_2 = ACTOR_I32(actor, ACTOR_STEERING_CMD) + -0x4000;
    }
    ACTOR_I32(actor, ACTOR_STEERING_CMD) = param_2;

clamp_end:
    if (ACTOR_I32(actor, ACTOR_STEERING_CMD) > 0x18000) {
        ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0x18000;
    } else if (ACTOR_I32(actor, ACTOR_STEERING_CMD) < -0x18000) {
        ACTOR_I32(actor, ACTOR_STEERING_CMD) = -0x18000;
    }

    TD5_LOG_I(LOG_TAG, "steer_bias: slot=%d L=%d R=%d w=%d out=%d",
              slot, left_dev, right_dev, steer_weight,
              ACTOR_I32(actor, ACTOR_STEERING_CMD));

}

/* ========================================================================
 * Route Threshold State  (0x434AA0  UpdateActorRouteThresholdState)
 *
 * Byte-faithful port of TD5_d3d.exe @ 0x00434AA0..0x00434B95
 * (TD5_pool6, Ghidra read_only=true, 2026-05-14).
 *
 * Throttle/brake controller operating on the route speed-threshold byte.
 * Consumes the rubber-band-modified throttle bias.
 *
 * Returns: 1 only on the emergency-brake branch (threshold==0 AND
 *          fwd_comp>0x80 AND speed<0x10000); 0 on all other paths
 *          including the slot-9 special-encounter early-exit.
 *
 * Listing structure (post-prologue at 0x00434ACF):
 *
 *   [SPECIAL-ENCOUNTER EARLY-EXIT @ 0x00434AAD-0x00434ACE]
 *     if (slot == 9
 *         && gSpecialEncounterTrackedActorHandle != -1
 *         && gActorSpecialEncounterActive[tracked * 0x47] != 0)
 *       goto early_out;            ; JNZ 0x00434B8F → ret 0, NO writes
 *
 *   [MAIN BODY @ 0x00434ACF-0x00434B7B]
 *     span      = (int16_t)actor[+0x82]    ; SPAN_NORMALIZED, MOVSX
 *     rt        = RS[0]                    ; ROUTE_TABLE_PTR
 *     bias      = RS[4]                    ; DEFAULT_THROTTLE / steer bias
 *     threshold = (uint8_t)rt[span*3 + 2]
 *     if (threshold == 0) goto T0;
 *     ; --- scaled-threshold branch ---
 *     scaled = ((threshold << 10) * 0x80808081_signed) added/SAR(7)
 *            = (threshold * 0x400) / 255          ; signed magic div
 *     if (fwd_comp >= scaled) {            ; JL fallthrough
 *       actor[+0x33E] = 0;
 *       actor[+0x36D] = 0;
 *       actor[+0x36F] = 0;
 *       return 0;
 *     }
 *     goto fallback;
 *   T0:
 *     if (fwd_comp <= 0x80) goto fallback; ; JLE
 *     if (speed   >= 0x10000) goto fallback; ; JGE
 *     actor[+0x33E] = 0xFF00;
 *     actor[+0x36D] = 1;
 *     actor[+0x36F] = 1;
 *     return 1;
 *   fallback:                              ; 0x00434B7C
 *     actor[+0x33E] = (int16_t)bias;
 *     actor[+0x36D] = 0;
 *     actor[+0x36F] = 0;
 *   early_out:                             ; 0x00434B8F
 *     return 0;
 *
 * Span source: MOVSX EAX, word [ECX + 0x4ab18a] at 0x00434AE8 with
 * ECX = slot * 0x388. Base 0x4ab18a = g_actorRuntimeState + 0x82, so the
 * reader uses actor[+0x82] = ACTOR_SPAN_NORMALIZED, NOT the raw +0x80.
 * On junction-remap spans (Moscow ~498, Newcastle wrap) the wrong field
 * triggered spurious emergency-brake / scaled-throttle gates — the
 * normalized field is the only one safe for route-table lookups.
 *
 * Special-encounter early-exit: the original gates the whole writer
 * behind the slot-9 race/traffic hijack flag so a hijacked slot 9 does
 * not stomp the racer-AI encounter_steer / brake outputs while
 * UpdateSpecialEncounterControl is also writing them. Port mirrors this
 * gate exactly using g_encounter_tracked_handle / g_encounter_active[]
 * which are this module's analogs of gSpecialEncounterTrackedActorHandle
 * / gActorSpecialEncounterActive[slot * 0x11c]. */

int td5_ai_update_route_threshold(int slot) {
    /* --- Special-encounter early-exit (slot 9 only) --------------------
     * Listing 0x00434AAD-0x00434ACE: if (slot==9 && tracked!=-1 &&
     * gActorSpecialEncounterActive[tracked*0x47]!=0) ret 0 without writing.
     * FIXME: port indexes g_encounter_active[] per-slot; original indexes
     * gActorSpecialEncounterActive at stride 0x11c. Both are "is slot N
     * currently in a special encounter?" with the same non-zero semantics. */
    if (slot == 9
        && g_encounter_tracked_handle != -1
        && g_encounter_active[g_encounter_tracked_handle] != 0) {
        return 0;
    }

    int32_t *rs    = route_state(slot);
    char    *actor = actor_ptr(slot);

    int32_t fwd_comp = g_actor_forward_track_component[slot]; /* RS[24] mirror */
    int32_t speed    = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED); /* +0x31C */
    int32_t bias     = g_actor_route_steer_bias[slot];        /* RS[4] mirror */

    /* MOVSX EAX, [actor+0x82] @ 0x00434AE8 — sign-extended int16. */
    int32_t span = (int32_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);

    /* MOV AL, [EDI + EDX + 2] with EDI = span*3, EDX = rt; threshold is
     * a zero-extended byte (XOR EAX,EAX before MOV AL).
     *
     * PORT-ONLY NULL GUARD (KEEP): original 0x00434AFB dereferences
     * RS[0]=route_table unconditionally. Upstream invariant in original is
     * "RS[0] is bound to a LEFT.TRK / RIGHT.TRK throttle table during
     * BindActorRouteState at race-start" (race-init path 0x00435F60). Port
     * runs this AI tick from td5_game.c's menu-state benchmark path with
     * unbound RS slots, so a NULL would fault. Behaving as "no limit"
     * (threshold=0xFF) maps to the bias-fallback exit in original. */
    int32_t threshold;
    {
        const uint8_t *route_table = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        size_t rt_sz = (route_table == g_route_tables[1]) ? g_route_table_sizes[1]
                                                          : g_route_table_sizes[0];
        if (route_table && span >= 0 &&
            ((size_t)(unsigned)span * 3u + 2u) < rt_sz) {
            threshold = (int32_t)route_table[(size_t)(unsigned)span * 3u + 2u];
        } else {
            /* NULL table OR span past the route table -> no-limit fallback
             * (0xFF), matching the original's bias-fallback exit. The added
             * bound prevents the Courmayeur-class OOB read at
             * route_table[span*3+2] when a branch-remapped span exceeds the
             * 600-row LEFT/RIGHT.TRK table. */
            threshold = 0xFF;
        }
    }

    TD5_LOG_D(LOG_TAG, "route_threshold: slot=%d span_norm=%d thr=0x%02X",
              slot, (int)span, (unsigned)threshold);

    if (threshold == 0) {
        /* T0 branch @ 0x00434B45 */
        if (fwd_comp > 0x80 && speed < 0x10000) {
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
            return 1;
        }
        /* fall through to fallback */
    } else {
        /* Scaled-threshold branch @ 0x00434B0B-0x00434B29.
         * Magic-divide of (threshold << 10) by 0xFF:
         *   IMUL EDI by 0x80808081 (signed) → high 32 bits → ADD EDX,EDI → SAR 7
         *   → ADD signed-bit correction. Equivalent to signed (a/255).
         * Since threshold ∈ [1,255] and (threshold<<10) ∈ [0x400,0x3FC00],
         * (threshold * 0x400) / 0xFF reproduces the result on any modern compiler.
         * At threshold==0xFF this yields 0x400 (not skipped). */
        int32_t scaled = (threshold * 0x400) / 0xFF;
        {   /* [round G GC2 item 7, PORT-ONLY] RAIN AI PACE: when the wet grip applies (td5_weather_grip_pct < 100) the
             * authored coast gate is scaled by TD5RE_RAIN_AI_PACE percent: the AI aims for that share of the authored
             * speeds, its engine untouched (round G GC item 2 scaled the throttle instead: it gained stalls on the
             * climbs and recoveries). 100 = the original's gate. Integer: tick-exact. */
            static int s_pace = -1;
            if (s_pace < 0) {
                /* 91: measured (verify/gc_rain_pace.py, docs/plans/ROUND_G_GC2_rain_rule.md): the one value with no new AI
                 * stalls or spins (all-AI races, dry vs rain) that also narrows a careful human's rain gap */
                s_pace = td5_env_int("TD5RE_RAIN_AI_PACE", 91, 50, 100);
                TD5_LOG_I(LOG_TAG, "rain_ai_pace: TD5RE_RAIN_AI_PACE=%d%% (the AI's authored coast gate in the rain)", s_pace);
            }
            if (s_pace < 100 && td5_weather_grip_pct() < 100) scaled = (scaled * s_pace) / 100;
        }

        if (fwd_comp >= scaled) {
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 0;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 0;
            return 0;
        }
        /* fall through to fallback */
    }

    /* fallback @ 0x00434B7C: MOV word [...], BP — write low 16 bits of bias. */
    ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)bias;
    ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 0;
    ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 0;
    return 0;
}

/* ========================================================================
 * Track Offset Bias / Peer Avoidance
 *   0x4337E0  FindActorTrackOffsetPeer
 *   0x434900  UpdateActorTrackOffsetBias
 * ======================================================================== */

/**
 * FindActorTrackOffsetPeer (precise-004337E0): byte-faithful port of the
 * original at 0x004337E0. Replaces the prior simplified single-pass scan.
 *
 * TWO-PASS structure [CONFIRMED @ disassembly 0x004337E0-0x00433CDE]:
 *
 * Pass 1 (TRAFFIC slots): gated on `g_racerCount > 6`. Iterates slots 6..N-1.
 *   - Compares self vs each traffic slot. Uses peer.field_0x82 (span_normalized)
 *     for the proximity test (self.field_0x82 <= peer.field_0x82).
 *   - Cross-route is NOT a separate branch in this pass — same body executes
 *     for both. The route-table swap happens inline (rs[0]==g_activeRouteTablePtrA_left chain).
 *   - Range gate: target_offset_at_clamp must lie within peer's RS[0x14],RS[0x15].
 *   - dist gate (final): `0 < local_c && local_c < 0x28` and best != self.
 *
 * Pass 2 (RACER slots): always runs. Iterates slots 0..min(g_racerCount,6)-1,
 *   skipping i==self.
 *   - Extra gate: peer.RS[0x18] - 0x10 <= self.RS[0x18]
 *     (RS_FORWARD_TRACK_COMP forward-track-component proximity).
 *   - Cross-route inline swap (same code as pass 1).
 *   - dist gate (final): `-1 < local_c && local_c <= 0x28` and best != self.
 *
 * Both passes use ClassifyTrackOffsetClamp + ComputeSignedTrackOffset (port:
 * td5_ai_classify_track_offset_clamp, module-level helper) to produce the
 * lateral target offset used in the range-gate against peer's RS[0x14]/RS[0x15].
 *
 * Direction formula [CONFIRMED @ 0x00433A11-0x00433A4D and 0x00433C84-0x00433CBE]:
 *   mid = (g_rs_active_lower_bound_slot0[best*0x47] + g_rs_active_upper_bound_slot0[best*0x47]) / 2
 *     -- these are RS[0x14]/RS[0x15] of the BEST peer (signed CDQ-divide /2,
 *        which equals C99 signed div for nonneg arg). Pass uses SAR 1 after
 *        CDQ — the original adds the sign bit before SAR, so >>1 with signed
 *        is equivalent to /2 with truncation toward -infinity for negatives
 *        (different from C /2 which truncates toward zero). We match SAR 1.
 *   abs_r = abs((peer_cardef_hi - mid) + 0x20 + offset_at_clamp)
 *   abs_l = abs((peer_cardef_lo - mid) - 0x20 + offset_at_clamp)
 *   g_lateralAvoidanceDirection = (abs_r >= abs_l)  -- note: SETGE means right >= left,
 *     which differs from prior port's "abs_r <= abs_l" by sign convention.
 *   ** Bounds source [CONFIRMED @ 0x00433C92]: cardef pointer comes from
 *     g_actorRuntimeState.slot[self_slot].field_0x1b8 (SELF's cardef), NOT
 *     the peer's. The EAX*0x8 arithmetic resolves to self_slot*0x388+0x1b8.
 *
 * Returns: best peer slot (int), or self_slot when nothing in range. Also
 * writes g_lateralAvoidanceDirection (g_lateral_avoidance_direction) when a peer is found
 * AND the direction formula executed.
 *
 * [CONFIRMED @ disassembly 0x004337E0-0x00433CDE — full pool14 audit].
 */

/* td5_ai_classify_track_offset_clamp_v2: byte-faithful port of
 * ClassifyTrackOffsetClamp @ 0x004368A0. Returns 0,1,2 to select which side's
 * cardef offset to apply in the target-offset formula.
 *   0 = in range (both samples produce span_progress >= 0xFF on first try
 *       OR second sample's progress > 0).
 *   1 = clamp against the "hi-bound" path (first sample produced progress
 *       >= 0xFF — early-exit with low32 = 1).
 *   2 = clamp against the "lo-bound" path (second sample's progress <= 0).
 *
 * Original control flow [CONFIRMED @ 0x004368A0-0x00436A65]:
 *   if (rs[0] == g_activeRouteTablePtrA_left)             -- primary route
 *       iVar3 = span_norm                  -- NO walker; fall through
 *   else                                   -- secondary route
 *       iVar3 = span_norm
 *       iVar5 = (iVar3 + 4) wrapped
 *       walk g_trackStripBlobAliasJunction jump table:
 *           if a row matches iVar5: iVar5 = remap; goto LAB_0043699b
 *   fall-through (primary OR secondary that did NOT match walker):
 *   iVar5 = (iVar3 + 4) wrapped            -- unconditional default
 *   LAB_0043699b:
 *     sample using iVar5 and iVar4 (= iVar3+4 wrapped)
 *
 * Prior port double-applied the walker remap (called
 * td5_track_apply_target_span_remap twice in succession on the secondary
 * route), which could produce the wrong iVar5 if the helper is not
 * idempotent on already-remapped spans. The original applies it ONCE.
 */
/* [integ round Z item c] The span count the AI's +2/+4 look-ahead wraps by. The original wraps by
 * g_trackTotalSpanCount [CONFIRMED @ 0x004368A0, all four sites of ClassifyTrackOffsetClamp], which
 * BindTrackStripRuntimePointers sets from STRIP.DAT header word 1 [CONFIRMED @ 0x00444070]: the main
 * RING (g_td5.track_span_ring_length = hdr[1], td5_track.c). The port wrapped by g_strip_span_count,
 * the PHYSICAL count (ring + appended branch spans), so on every branched track the last 4 ring spans
 * before the line sampled branch span ring+k with route byte 0. TD5RE_AI_RING_WRAP=0 = the old wrap. */
static int ai_ring_wrap_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_AI_RING_WRAP");
        TD5_LOG_I(LOG_TAG, "ai ring wrap: TD5RE_AI_RING_WRAP=%d (%s)", s,
                  s ? "look-ahead wraps by the ring, as 0x004368A0" : "wraps by the physical span count (old)");
    }
    return s;
}

static int ai_wrap_count(void)
{
    const int ring = td5_track_get_ring_length();
    if (ai_ring_wrap_on() && ring > 0 && ring <= g_strip_span_count) return ring;
    return g_strip_span_count;
}

static int td5_ai_classify_track_offset_clamp_v2(int param_1, int param_2) {
    int32_t *rs = route_state(param_1);
    char *self = actor_ptr(param_1);
    int iVar3 = (int)ACTOR_I16(self, ACTOR_SPAN_NORMALIZED);
    int iVar5;
    int iVar4;
    int local_c[3] = {0, 0, 0};
    int64_t lVar7;
    const uint8_t *route_bytes = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
    int16_t *self_cd;
    int walker_matched = 0;
    const int wrap_n = ai_wrap_count();   /* [integ round Z item c] the ring, as 0x004368A0 */

    /* Secondary-route walker remap: ONLY on secondary, ONLY once.
     * On primary (rs[0] == g_route_tables[0]) skip the walker entirely. */
    if (rs[RS_ROUTE_TABLE_PTR] != ROUTE_TABLE_LEFT) {
        int iVar5_pre = iVar3 + 4;
        if (wrap_n > 0 && wrap_n <= iVar5_pre) {
            iVar5_pre = (iVar3 - wrap_n) + 4;
        }
        {
            int remapped = td5_track_apply_target_span_remap(iVar5_pre, /*is_canonical=*/0);
            if (remapped != iVar5_pre && remapped != -1) {
                iVar5 = remapped;
                walker_matched = 1;
            } else {
                iVar5 = iVar5_pre; /* fall through to LAB_0043699b default */
            }
        }
    } else {
        iVar5 = 0; /* placeholder; set below in fall-through */
    }

    /* LAB_0043699b fall-through: when walker did not match (or on primary
     * route), iVar5 = (iVar3 + 4) wrapped. */
    if (!walker_matched) {
        iVar5 = iVar3 + 4;
        if (wrap_n > 0 && wrap_n <= iVar5) {
            iVar5 = (iVar3 - wrap_n) + 4;
        }
    }

    iVar4 = iVar3 + 4;
    if (wrap_n > 0 && wrap_n <= iVar4) {
        iVar4 = (iVar3 - wrap_n) + 4;
    }

    self_cd = (int16_t *)ACTOR_PTR(self, ACTOR_CAR_DEF_PTR);
    if (!route_bytes || !self_cd) return 0;

    /* SampleTrackTargetPoint(iVar5, route_bytes[iVar4*3], local_c,
     *                         cardef[+0x08] + param_2) */
    {
        /* [STALE SPAN GUARD 2026-10-09] SECOND LINE behind
         * td5_ai_invalidate_actor_track_state(). The wrap above is the original's
         * and subtracts the span count exactly ONCE, so a span more than one
         * track-length out of range still lands past this track's route table.
         * ai_route_byte() returns the identical byte for any in-range row and a
         * safe 0 (never a fault) past the end; the one-shot WARN here names the
         * slot and the span so a field occurrence is attributable instead of
         * showing up as a bare 0xC0000005. */
        if (route_table_row_out_of_range(route_bytes, iVar4)) {
            static int s_classify_oob_warned = 0;
            if (!s_classify_oob_warned) {
                s_classify_oob_warned = 1;
                TD5_LOG_W(LOG_TAG,
                    "classify_track_offset_clamp: slot=%d span_normalized=%d -> route "
                    "row %d is past the route table (strip spans=%d) -- stale span from "
                    "a previous, longer track? clamping the read to 0",
                    param_1, iVar3, iVar4, g_strip_span_count);
            }
        }
        int route_byte_a = ai_td6_branch_rb(self, iVar5, iVar4, ai_route_byte(route_bytes, iVar4, 0));   /* [round Z ZA] */
        int bias_arg = (int)self_cd[4] + param_2; /* cardef+0x08 = hi bound */
        if (!td5_track_sample_target_point(iVar5, route_byte_a,
                                            &local_c[0], &local_c[2], bias_arg)) {
            return 0;
        }
        lVar7 = td5_track_compute_span_progress(iVar5, local_c);
    }
    if ((int)lVar7 < 0xff) {
        /* Second sample uses cardef[+0x00] (lo bound) + param_2. */
        int span_norm = (int)ACTOR_I16(self, ACTOR_SPAN_NORMALIZED);
        int iVar3c = span_norm + 4;
        int route_byte_b;
        int bias_arg2;
        if (wrap_n > 0 && wrap_n <= iVar3c) {
            iVar3c = (span_norm - wrap_n) + 4;
        }
        /* [STALE SPAN GUARD 2026-10-09] Same single-subtraction wrap as the
         * first sample above -> same exposure. See the WARN there. */
        route_byte_b = ai_td6_branch_rb(self, iVar5, iVar3c, ai_route_byte(route_bytes, iVar3c, 0));   /* [round Z ZA] */
        bias_arg2 = (int)self_cd[0] + param_2;
        if (!td5_track_sample_target_point(iVar5, route_byte_b,
                                            &local_c[0], &local_c[2], bias_arg2)) {
            return 0;
        }
        lVar7 = td5_track_compute_span_progress(iVar5, local_c);
        /* (0 < lVar7) - 1 → 0 when lVar7>0, -1 (=0xFFFFFFFF) when lVar7<=0.
         * Mask & 0x200000002 keeps only bit 1: net low32 = (lVar7 > 0) ? 0 : 2. */
        return (((int)lVar7 > 0) ? 0 : 2);
    }
    /* CONCAT44((int)((ulonglong)lVar7 >> 0x20), 1) -> low32 = 1 */
    return 1;
}

static int s_peer_skip_parked = -1;   /* [integ round Z] read once per process, below */

int td5_ai_find_offset_peer(int *route_state_ptr) {
    if (s_peer_skip_parked < 0) {
        s_peer_skip_parked = td5_env_flag_on("TD5RE_PEER_SKIP_PARKED");
        TD5_LOG_I(LOG_TAG, "find_offset_peer: TD5RE_PEER_SKIP_PARKED=%d (despawned traffic %s)",
                  s_peer_skip_parked, s_peer_skip_parked ? "is not a peer" : "counts as a peer (old)");
    }
    int slot = route_state_ptr[RS_SLOT_INDEX];
    char *self = actor_ptr(slot);
    int self_slot = slot;
    int32_t self_field82 = (int32_t)ACTOR_I16(self, ACTOR_SPAN_NORMALIZED);
    int32_t self_field80 = (int32_t)ACTOR_I16(self, ACTOR_SPAN_RAW);
    int32_t self_fwd_track = route_state_ptr[RS_FORWARD_TRACK_COMP];
    int racer_count = g_active_actor_count;
    int32_t best_slot;
    int32_t best_dist;
    int i;
    int32_t offset_at_clamp = route_state_ptr[RS_TRACK_OFFSET_BIAS];

    (void)self_field80; /* read below per-peer */

    /* ----------------------------------------------------------------
     * Pass 1: TRAFFIC slots [g_traffic_slot_base .. racer_count-1].
     * Gated on racer_count > g_traffic_slot_base (i.e., traffic mode active).
     * [CONFIRMED @ 0x004337E8/0x00433807/0x00433815: dual cmp,jl/jle].
     * [PORT: N-way] "6" is the racer/traffic boundary; legacy => 6. */
    best_slot = self_slot;
    best_dist = 0x2ee00;
    if (racer_count > g_traffic_slot_base) {
        for (i = g_traffic_slot_base; i < racer_count; i++) {
            int32_t *peer_rs = route_state(i);
            char *peer_actor = actor_ptr(i);
            int32_t peer_field82 = (int32_t)ACTOR_I16(peer_actor, ACTOR_SPAN_NORMALIZED);
            int32_t peer_field80 = (int32_t)ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
            int32_t classify, offset_a, offset_b;
            int classify_result;
            int16_t *peer_cd;
            int32_t bound_lo_q, bound_hi_q;
            int32_t dist;

            /* [PER-VIEWPORT TRAFFIC] skip other-partition peers so a car's lateral
             * avoidance ignores its cross-partition twin (gated; no-op when off). */
            if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;
            /* [integ round Z] a DESPAWNED dynamic-traffic slot (faded out, parked in place and
             * invisible: a retired wreck, round Z ZB, or any recycled car) is not on the road. With
             * the route chain on traffic (round Z ZE) its bounds stay current at the parking spot, so
             * a racer steered around a car nobody can see. The original has no despawn (no dynamic
             * spawner); SMART already skips these (ai_peer_is_present). TD5RE_PEER_SKIP_PARKED=0 = old. */
            if (s_peer_skip_parked && td5_ai_traffic_dynamic_parked(i)) continue;
            /* Route-id match: rs[3] [CONFIRMED @ 0x00433832] */
            if (route_state_ptr[3] != peer_rs[3]) continue;
            /* self.field_0x82 <= peer.field_0x82 [CONFIRMED @ 0x00433851] */
            if (self_field82 > peer_field82) continue;

            /* Cross-route swap [CONFIRMED @ 0x0043385C-0x0043388A] */
            if (route_state_ptr[RS_ROUTE_TABLE_PTR] != peer_rs[RS_ROUTE_TABLE_PTR]) {
                if (route_state_ptr[RS_ROUTE_TABLE_PTR] == ROUTE_TABLE_LEFT) {
                    /* On primary: rs[0x0F]→rs[9], ptr ← g_activeRouteTablePtrB_right
                     *   [g_activeRouteTablePtrB_right = g_route_tables[1] / RIGHT route] */
                    route_state_ptr[RS_TRACK_OFFSET_BIAS] = route_state_ptr[RS_LEFT_BOUNDARY_B];
                    route_state_ptr[RS_ROUTE_TABLE_PTR]   = ROUTE_TABLE_RIGHT;
                } else {
                    /* On secondary (or other): rs[0x0E]→rs[9], ptr ← g_activeRouteTablePtrA_left */
                    route_state_ptr[RS_TRACK_OFFSET_BIAS] = route_state_ptr[RS_LEFT_BOUNDARY_A];
                    route_state_ptr[RS_ROUTE_TABLE_PTR]   = ROUTE_TABLE_LEFT;
                }
            }
            /* Bounds writeback [original 0x00433887-0x004338A8].
             *
             * Direction inverted vs the prior port comment: empirical replay
             * data (Honolulu sub_tick=0 → sub_tick=1) shows orig writes
             *   RS_ACTIVE_LOWER (RS[0x14]) = RS_RIGHT_BOUNDARY_B (RS[0x11])
             *   RS_ACTIVE_UPPER (RS[0x15]) = RS_RIGHT_BOUNDARY_A (RS[0x10])
             * across all 6 racer slots — matching the bias-clamp Step-12
             * writeback at lines 1017-1018 / 1044-1045. The previous port
             * comment ("rs[0x14]←rs[0x10]") was wrong; Ghidra mislabeled the
             * dst indices. Aligning find_offset_peer with the bias-clamp
             * direction keeps both writers consistent. */
            if (route_state_ptr[RS_ROUTE_TABLE_PTR] == ROUTE_TABLE_RIGHT) {
                route_state_ptr[RS_ACTIVE_UPPER_BOUND] = route_state_ptr[RS_RIGHT_EXTENT_A];
                route_state_ptr[RS_ACTIVE_LOWER_BOUND] = route_state_ptr[RS_RIGHT_EXTENT_B];
            } else {
                route_state_ptr[RS_ACTIVE_UPPER_BOUND] = route_state_ptr[RS_RIGHT_BOUNDARY_A];
                route_state_ptr[RS_ACTIVE_LOWER_BOUND] = route_state_ptr[RS_RIGHT_BOUNDARY_B];
            }

            classify_result = td5_ai_classify_track_offset_clamp(i, route_state_ptr[RS_TRACK_OFFSET_BIAS]);

            peer_cd = (int16_t *)ACTOR_PTR(self, ACTOR_CAR_DEF_PTR);
            if (!peer_cd) continue;
            offset_a = (int32_t)peer_cd[0];      /* cardef+0x00 */
            offset_b = (int32_t)peer_cd[4];      /* cardef+0x08 */

            if (classify_result == 1) {
                int32_t signed_off = td5_track_compute_signed_offset(
                    /* [STALE SPAN GUARD 2026-10-09] peer_field82 is the PEER's
                     * raw +0x82 -- no wrap, no clamp, and the old expression
                     * also dereferenced td5_ai_route_table() without a NULL
                     * test (it returns NULL for handle 0, which is exactly what
                     * td5_track_load_routes installs while swapping tables). */
                    (int)peer_field80, 0x100,
                    ai_route_byte(td5_ai_route_table(peer_rs[RS_ROUTE_TABLE_PTR]),
                                  (int)peer_field82, 0));
                classify = (int32_t)peer_cd[0] + signed_off - 0x20;
            } else if (classify_result == 2) {
                int32_t signed_off = td5_track_compute_signed_offset(
                    (int)peer_field80, 0,
                    ai_route_byte(td5_ai_route_table(peer_rs[RS_ROUTE_TABLE_PTR]),
                                  (int)peer_field82, 0));
                classify = (int32_t)peer_cd[4] + signed_off - 0x20;
            } else {
                classify = route_state_ptr[RS_TRACK_OFFSET_BIAS];
            }

            /* Self cardef for the range gate at 0x00433968-0x00433988:
             *   bound_lo_q = cardef[0] + classify - 0x20
             *   bound_hi_q = cardef[8] + classify + 0x20
             *   guards: bound_lo_q <= peer.RS[0x14] AND peer.RS[0x15] <= bound_hi_q */
            bound_lo_q = offset_a + classify - 0x20;
            bound_hi_q = offset_b + classify + 0x20;
            if (bound_lo_q > peer_rs[RS_ACTIVE_LOWER_BOUND]) continue;
            if (peer_rs[RS_ACTIVE_UPPER_BOUND] > bound_hi_q) continue;

            dist = peer_field82 - self_field82;
            if (dist < best_dist) {
                best_dist = dist;
                best_slot = i;
                offset_at_clamp = classify; /* piVar5 carried forward */
            }
            (void)peer_field80; /* used inside classify branches */
        }

        /* Pass 1 finalisation [CONFIRMED @ 0x004339D8-0x00433A5D]:
         *   0 < local_c && local_c < 0x28 && piVar11 != piVar3[0x35] */
        if (best_dist > 0 && best_dist < 0x28 && best_slot != self_slot) {
            int32_t *bp_rs = route_state(best_slot);
            int32_t mid;
            int32_t mid_lo = bp_rs[RS_ACTIVE_LOWER_BOUND]; /* g_rs_active_upper_bound_slot0[best*0x47] = RS[0x14] */
            int32_t mid_hi = bp_rs[RS_ACTIVE_UPPER_BOUND]; /* g_rs_active_lower_bound_slot0[best*0x47] = RS[0x15] */
            int32_t mid_sum = mid_hi + mid_lo;
            int16_t *cd_for_dir;
            int32_t val_r, val_l, abs_r, abs_l;

            /* CDQ + SAR ESI,1 → arithmetic shift right (toward -infinity).
             * For non-negative sums this equals /2; for negatives, differs from
             * C99 signed /2 by one when sum is odd. Use shift to match. */
            mid = mid_sum >> 1;

            /* Self cardef at [0x00433957-0x00433968]: arithmetic resolves to
             *   ECX = self.field_0xd4 = RS_SLOT_INDEX
             *   EAX = (ECX*8 - ECX) << 4 + ECX = ECX*0x71 → then SHL 3 → ECX*0x388
             *   EBX = *(DWORD*)(EAX*8 + 0x4ab2c0) = actor[ECX].field_0x1b8 = self_cd
             * I.e. uses SELF's cardef. */
            cd_for_dir = (int16_t *)ACTOR_PTR(self, ACTOR_CAR_DEF_PTR);
            if (cd_for_dir) {
                int32_t cd_lo = (int32_t)cd_for_dir[0]; /* cardef+0x00 */
                int32_t cd_hi = (int32_t)cd_for_dir[4]; /* cardef+0x08 */

                val_r = (cd_hi - mid) + 0x20 + offset_at_clamp;
                val_l = (cd_lo - mid) - 0x20 + offset_at_clamp;
                abs_r = (val_r < 0) ? -val_r : val_r;
                abs_l = (val_l < 0) ? -val_l : val_l;
                /* FIX 2026-05-21: prior port comparison was `(abs_r >= abs_l)`,
                 * but orig at 0x00433A4B is `CMP EAX,EBP` where EAX=abs(val_l),
                 * EBP=abs(val_r), then `SETGE CL` ⇒ dir = (abs_l >= abs_r).
                 * The previous comment misread the operand order. With the
                 * inverted comparison the dir flipped each call, making
                 * UpdateActorTrackOffsetBias oscillate bias between two values
                 * instead of accumulating in one direction. */
                g_lateral_avoidance_direction = (abs_l >= abs_r) ? 1 : 0;
            }
            return best_slot;
        }
        /* fall through: pass 1 found nothing; reset for pass 2 */
    }

    /* ----------------------------------------------------------------
     * Pass 2: RACER slots [0 .. min(racer_count, g_traffic_slot_base)-1],
     * skipping self. [CONFIRMED @ 0x00433A5E-0x00433CD0].
     * [PORT: N-way] racer region is [0, g_traffic_slot_base); legacy => 6.
     * Inactive racer slots are filtered by the span/route checks below, the
     * same way the original handles a <6-car race scanning all 6 slots. */
    {
        int cap = (racer_count >= g_traffic_slot_base) ? g_traffic_slot_base : racer_count;
        best_slot = self_slot;
        best_dist = 0x2ee00;
        offset_at_clamp = route_state_ptr[RS_TRACK_OFFSET_BIAS];
        for (i = 0; i < cap; i++) {
            int32_t *peer_rs;
            char *peer_actor;
            int32_t peer_field82, peer_field80;
            int classify_result;
            int32_t classify;
            int16_t *peer_cd;
            int32_t bound_lo_q, bound_hi_q;
            int32_t dist;

            if (i == self_slot) continue;
            /* [PER-VIEWPORT TRAFFIC] a partition's car avoids only its OWN
             * viewport's player, not the other pane's (gated; no-op when off). */
            if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;
            peer_rs = route_state(i);
            peer_actor = actor_ptr(i);

            /* rs[3] route-id match [CONFIRMED @ 0x00433AA5] */
            if (route_state_ptr[3] != peer_rs[3]) continue;
            peer_field82 = (int32_t)ACTOR_I16(peer_actor, ACTOR_SPAN_NORMALIZED);
            peer_field80 = (int32_t)ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
            /* self.field_0x82 <= peer.field_0x82 [CONFIRMED @ 0x00433AC7] */
            if (self_field82 > peer_field82) continue;
            /* peer.RS[0x18] - 0x10 <= self.RS[0x18] [CONFIRMED @ 0x00433AD0-0x00433AD9] */
            if (peer_rs[RS_FORWARD_TRACK_COMP] - 0x10 > self_fwd_track) continue;

            /* Cross-route inline swap [CONFIRMED @ 0x00433ADF-0x00433B0B] */
            if (route_state_ptr[RS_ROUTE_TABLE_PTR] != peer_rs[RS_ROUTE_TABLE_PTR]) {
                if (route_state_ptr[RS_ROUTE_TABLE_PTR] == ROUTE_TABLE_LEFT) {
                    route_state_ptr[RS_TRACK_OFFSET_BIAS] = route_state_ptr[RS_LEFT_BOUNDARY_B];
                    route_state_ptr[RS_ROUTE_TABLE_PTR]   = ROUTE_TABLE_RIGHT;
                } else {
                    route_state_ptr[RS_TRACK_OFFSET_BIAS] = route_state_ptr[RS_LEFT_BOUNDARY_A];
                    route_state_ptr[RS_ROUTE_TABLE_PTR]   = ROUTE_TABLE_LEFT;
                }
            }
            /* Pass-2 same direction as Pass-1 (see comment above). */
            if (route_state_ptr[RS_ROUTE_TABLE_PTR] == ROUTE_TABLE_RIGHT) {
                route_state_ptr[RS_ACTIVE_UPPER_BOUND] = route_state_ptr[RS_RIGHT_EXTENT_A];
                route_state_ptr[RS_ACTIVE_LOWER_BOUND] = route_state_ptr[RS_RIGHT_EXTENT_B];
            } else {
                route_state_ptr[RS_ACTIVE_UPPER_BOUND] = route_state_ptr[RS_RIGHT_BOUNDARY_A];
                route_state_ptr[RS_ACTIVE_LOWER_BOUND] = route_state_ptr[RS_RIGHT_BOUNDARY_B];
            }

            /* FIX 2026-05-21: was td5_ai_classify_track_offset_clamp (v1),
             * which produces stale clamp result during countdown that makes
             * the AABB gate reject every peer. v2 is the byte-faithful rewrite
             * already used by td5_ai_update_race_actors.
             * See memory/reference_v1_v2_classify_clamp_fix_2026-05-21.md. */
            classify_result = td5_ai_classify_track_offset_clamp_v2(i, route_state_ptr[RS_TRACK_OFFSET_BIAS]);

            peer_cd = (int16_t *)ACTOR_PTR(self, ACTOR_CAR_DEF_PTR);
            if (!peer_cd) continue;

            /* [STALE SPAN GUARD 2026-10-09] peer_field82 is the PEER's raw +0x82
             * with no wrap and no clamp, and the old expression also indexed the
             * result of td5_ai_route_table() without a NULL test. Both reads now
             * go through the bounds-checked accessor: identical byte in range,
             * safe 0 past the end, one-shot WARN either way. */
            if (classify_result == 1) {
                int peer_route_byte = ai_route_byte(
                    td5_ai_route_table(peer_rs[RS_ROUTE_TABLE_PTR]), (int)peer_field82, 0);
                int32_t signed_off = td5_track_compute_signed_offset(
                    (int)peer_field80, 0x100, peer_route_byte);
                classify = (int32_t)peer_cd[0] + signed_off - 0x20;
            } else if (classify_result == 2) {
                int peer_route_byte = ai_route_byte(
                    td5_ai_route_table(peer_rs[RS_ROUTE_TABLE_PTR]), (int)peer_field82, 0);
                int32_t signed_off = td5_track_compute_signed_offset(
                    (int)peer_field80, 0, peer_route_byte);
                classify = (int32_t)peer_cd[4] + signed_off - 0x20;
            } else {
                classify = route_state_ptr[RS_TRACK_OFFSET_BIAS];
            }

            /* Range gate [CONFIRMED @ 0x00433BE6-0x00433C0A]:
             *   bound_lo_q = self_cardef[0] + classify - 0x20
             *   bound_hi_q = self_cardef[8] + classify + 0x20
             *   bound_lo_q <= peer.RS[0x14], peer.RS[0x15] <= bound_hi_q */
            bound_lo_q = (int32_t)peer_cd[0] + classify - 0x20;
            bound_hi_q = (int32_t)peer_cd[4] + classify + 0x20;
            if (bound_lo_q > peer_rs[RS_ACTIVE_LOWER_BOUND]) continue;
            if (peer_rs[RS_ACTIVE_UPPER_BOUND] > bound_hi_q) continue;

            dist = peer_field82 - self_field82;
            if (dist < best_dist) {
                best_dist = dist;
                best_slot = i;
                offset_at_clamp = classify;
            }
        }

        /* Pass 2 finalisation [CONFIRMED @ 0x00433C4B-0x00433CD0]:
         *   -1 < local_c && local_c <= 0x28 && local_8 != piVar3[0x35] */
        if (best_dist > -1 && best_dist <= 0x28 && best_slot != self_slot) {
            int32_t *bp_rs = route_state(best_slot);
            int32_t mid_lo = bp_rs[RS_ACTIVE_LOWER_BOUND];
            int32_t mid_hi = bp_rs[RS_ACTIVE_UPPER_BOUND];
            int32_t mid_sum = mid_hi + mid_lo;
            int32_t mid = mid_sum >> 1;
            int16_t *cd_for_dir = (int16_t *)ACTOR_PTR(self, ACTOR_CAR_DEF_PTR);
            int32_t val_r, val_l, abs_r, abs_l;

            if (cd_for_dir) {
                int32_t cd_lo = (int32_t)cd_for_dir[0];
                int32_t cd_hi = (int32_t)cd_for_dir[4];

                val_r = (cd_hi - mid) + 0x20 + offset_at_clamp;
                val_l = (cd_lo - mid) - 0x20 + offset_at_clamp;
                abs_r = (val_r < 0) ? -val_r : val_r;
                abs_l = (val_l < 0) ? -val_l : val_l;
                /* Same inversion fix as pass-1 finalisation above. */
                g_lateral_avoidance_direction = (abs_l >= abs_r) ? 1 : 0;
            }
            TD5_LOG_I(LOG_TAG,
                      "find_offset_peer: slot=%d peer=%d dist=%d off=%d dir=%d",
                      self_slot, best_slot, best_dist, offset_at_clamp,
                      g_lateral_avoidance_direction);
            return best_slot;
        }
    }

    /* No peer found in either pass: original returns piVar3[0x35] (self_slot).
     * Adapter — UpdateActorTrackOffsetBias treats `peer < 0 || peer == self`
     * as "no peer"; both work. Match listing: return self_slot.
     * The caller's existing branch `if (peer >= 0)` still triggers; the
     * helper distinguishes via `peer != self` semantics elsewhere. To
     * preserve pre-existing port adapter behaviour (peer<0 ⇒ decay path),
     * convert self-return to -1 here.
     *
     * [PORT-DIVERGENCE — caller adapter; intentional, behaviour-equivalent.
     *  See memory/reference_arch_find_offset_peer_return_minus_one.md.
     *  Do not "fix" without auditing every `peer >= 0` check in callers.] */
    return -1;
}

/**
 * UpdateActorTrackOffsetBias — byte-faithful port of 0x00434900.
 *
 * Listing audit (precise-00434900, pool5_00434900):
 *
 *   0x00434900-0x00434923  CALL FindActorTrackOffsetPeer(&rs[slot]).
 *                          Test EAX vs slotIndex: peer == self → no-peer path.
 *
 *   No-peer path (0x00434925-0x0043496c):
 *     bias = rs[RS_TRACK_OFFSET_BIAS]
 *     if (bias < 0) { bias += 8; store; if (bias > 0) bias = 0; store; }
 *     reload bias
 *     if (bias <= 0) return                           // RET via 0x00434a94
 *     bias -= 8; store; if (bias >= 0) return         // RET via 0x00434a94
 *     bias = 0; store; return                         // RET via 0x00434969
 *
 *   Peer path (0x0043496d-0x00434a97):
 *     load direction = g_lateralAvoidanceDirection
 *     if (direction == 1):                            // 0x00434982/0x0043498d
 *       BL = peer_actor.field_0x8C  (ACTOR_SUB_LANE_INDEX)   [@ 0x004349A0]
 *       if (BL == 0):
 *         direction = 0                                       [@ 0x004349AC]
 *         goto LAB_004349b2 (positive push)
 *       else:
 *         goto common_neg (0x00434a24)
 *     else if (direction == 0):                       // 0x004349e4 TEST ECX,ECX
 *       EDX = peer_actor.field_0x80 (SPAN_RAW) * 3            [@ 0x004349FF]
 *       DL  = g_strip_span_base[EDX*8 + 3]                    [@ 0x00434A09]
 *       EDX &= 0xF
 *       BL = peer_actor.field_0x8C  (SUB_LANE_INDEX)          [@ 0x00434A0D]
 *       if (BL != DL):
 *         goto LAB_004349b2 (positive push)
 *       else:
 *         direction = 1                                       [@ 0x00434A1A]
 *         fall through to common_neg
 *     else:                                          // direction not in {0,1}
 *       goto common_neg (no flip)
 *
 *   LAB_004349b2 (positive push):                     [@ 0x004349B2-0x00434A78]
 *     dist = (int)peer_actor.field_0x82 - (int)self_actor.field_0x82
 *     if (dist > 0x28) dist = 0x28
 *     else if (dist < 1) dist = 1
 *     bias += (0x29 - dist); return
 *
 *   common_neg (negative push):                       [@ 0x00434A24-0x00434A97]
 *     dist = (int)peer_actor.field_0x82 - (int)self_actor.field_0x82
 *     if (dist > 0x28) dist = 0x28
 *     else if (dist < 1) dist = 1
 *     bias += (dist - 0x29); return
 *
 *   Field-offset notes (verified against listing):
 *     0x4ab108 = g_actorRuntimeState slot base
 *     0x4ab188 = base + 0x80  → ACTOR_SPAN_RAW (strip-table index, peer-only)
 *     0x4ab18a = base + 0x82  → ACTOR_SPAN_NORMALIZED (distance compare, both)
 *     0x4ab194 = base + 0x8C  → ACTOR_SUB_LANE_INDEX
 *     0x4afb84 = rs[slot] + 0x84 = RS_TRACK_OFFSET_BIAS
 *     0x004c3d9c = g_strip_span_base (g_trackStripRecords in Ghidra)
 *     0x004b08b0 = g_lateral_avoidance_direction
 *
 *   Strip-record stride is 24 bytes (EDX*8 with EDX = span*3). byte+3 is the
 *   geometry_metadata byte; low nibble is the span lane count (0..15).
 *
 * Divergences from the previous (non-faithful) port:
 *   1. Distance used SPAN_RAW (0x80); listing uses SPAN_NORMALIZED (0x82).
 *      The two fields differ at junction-remap spans; using RAW measured the
 *      wrong distance at boundaries.
 *   2. Strip lane count went through td5_track_get_span_lane_count() which
 *      min-clamps to 1; the listing reads the raw nibble (can be 0). For
 *      byte-faithful equality we read it raw here, with a bounds guard so
 *      the port doesn't fault on an out-of-range peer span.
 *   3. Removed port-only ±0x600 saturation clamp; not present in original.
 *      Prior crashes attributed to clamp removal predate the SPAN_RAW fix
 *      and should now be revisited downstream.
 *   4. Negative-push branch is now reached for direction values outside
 *      {0,1} (no flip), matching the JNZ at 0x004349E6 falling through to
 *      common_neg without touching g_lateralAvoidanceDirection.
 */
/* Phantom-peer setup (port-only, 2026-05-22 v2).
 *
 * In TD5_d3d.exe 6-racer mode, find_offset_peer reliably returns a real
 * peer every tick, and the peer-found branch oscillates RS_TRACK_OFFSET_BIAS
 * in a narrow band (orig slot 1 Edinburgh spans 95-130: 462-1176, avg 856).
 * The non-zero bias laterally shifts td5_track_sample_target_point's output,
 * keeping target_angle smooth tick-to-tick, keeping the AI cascade in the
 * fine band, and preventing the ±0x18000 saturation spiral that walks the
 * car into walls.
 *
 * In the port's TT+PlayerIsAI solo mode, slots 1..5 are state==3 and their
 * RS_ACTIVE_LOWER/UPPER are never updated (they stay at init = 0). The AABB
 * gate at line ~2567 always rejects them → find_offset_peer returns -1 → the
 * no-peer decay drives bias to 0 → cascade compounds → walls.
 *
 * This helper sets up an inactive slot (slot 1, or slot 2 if SoloAISlot=1)
 * as a phantom peer just before find_offset_peer is called, with all the
 * RS/actor fields the gates+classify+peer-found branch read. The phantom
 * is configured to mirror self's lane, route_table_ptr, and bounds, and
 * sits a small fixed distance ahead. Then the unmodified orig logic
 * produces emergent per-slot bias dynamics — different self route tables
 * (LEFT vs RIGHT) and boundaries yield different val_r/val_l/abs comparisons
 * in find_offset_peer's finalization, which drive the peer-found branch
 * via g_lateral_avoidance_direction.
 *
 * Gated behind --PhantomPeer (default 1). When disabled, the no-peer path
 * falls back to the v1 solo-emulation push cycle (still slot-0 only).
 *
 * Returns the phantom slot index, or -1 if disabled / unable to set up. */
static int td5_ai_setup_phantom_peer_for_solo0(int32_t *self_rs) {
    if (!g_td5.solo_mode_synth) return -1;
    if (!g_td5.ini.phantom_peer) return -1;
    if (self_rs[RS_SLOT_INDEX] != 0) return -1;

    char *self_actor = actor_ptr(0);
    /* [x64 Stage 3] car_definition_ptr is a POINTER field: read it at pointer
     * width, not as int32. Only truth-tested and copied here, so the type is
     * the whole change. */
    void *self_cd = ACTOR_PTR(self_actor, ACTOR_CAR_DEF_PTR);
    if (!self_cd) return -1;  /* not yet initialized; no peer */

    /* Phantom slot: prefer slot 1; if SoloAISlot=1, use slot 2 so the user's
     * --SoloAISlot=1 data-swap doesn't end up making the phantom equal self
     * in any other observable. (slot 0 IS self; we can't use it.) */
    int phantom_slot = (g_td5.ini.solo_ai_slot == 1) ? 2 : 1;
    int32_t *phantom_rs = route_state(phantom_slot);
    char *phantom_actor = actor_ptr(phantom_slot);

    /* Disable the other inactive slots as candidates by setting their
     * RS_ROUTE_TABLE_SELECTOR to an impossible value. find_offset_peer
     * rejects on rs[3] mismatch before any other read. We do this each
     * tick because nothing else touches these slots in solo mode. */
    for (int k = 1; k < TD5_MAX_RACER_SLOTS; k++) {
        if (k == phantom_slot) continue;
        route_state(k)[RS_ROUTE_TABLE_SELECTOR] = -1;
    }

    /* Phantom span = self.span + 4 (so dist clamps to 4 → push magnitude
     * 0x29-4 = 37 / 4-0x29 = -37, close to orig's measured ±38). Wrap to
     * span_count. */
    int span_count = g_strip_span_count > 0 ? g_strip_span_count : 1;
    int self_span_norm = (int)(int16_t)ACTOR_I16(self_actor, ACTOR_SPAN_NORMALIZED);
    int self_span_raw  = (int)(int16_t)ACTOR_I16(self_actor, ACTOR_SPAN_RAW);
    int phantom_span_norm = (self_span_norm + 4) % span_count;
    int phantom_span_raw  = (self_span_raw  + 4) % span_count;

    /* RS state — mirror self's lane / route / bounds. find_offset_peer +
     * classify_v2 + peer-found branch read these (route_table_ptr, selector,
     * forward_track_comp, active bounds, route_table boundaries). */
    phantom_rs[RS_ROUTE_TABLE_PTR]      = self_rs[RS_ROUTE_TABLE_PTR];
    phantom_rs[RS_ROUTE_TABLE_SELECTOR] = self_rs[RS_ROUTE_TABLE_SELECTOR];
    phantom_rs[RS_FORWARD_TRACK_COMP]   = self_rs[RS_FORWARD_TRACK_COMP];
    phantom_rs[RS_ACTIVE_LOWER_BOUND]   = self_rs[RS_ACTIVE_LOWER_BOUND];
    phantom_rs[RS_ACTIVE_UPPER_BOUND]   = self_rs[RS_ACTIVE_UPPER_BOUND];
    phantom_rs[RS_LEFT_BOUNDARY_A]      = self_rs[RS_LEFT_BOUNDARY_A];
    phantom_rs[RS_LEFT_BOUNDARY_B]      = self_rs[RS_LEFT_BOUNDARY_B];
    phantom_rs[RS_RIGHT_BOUNDARY_A]     = self_rs[RS_RIGHT_BOUNDARY_A];
    phantom_rs[RS_RIGHT_BOUNDARY_B]     = self_rs[RS_RIGHT_BOUNDARY_B];
    phantom_rs[RS_RIGHT_EXTENT_A]       = self_rs[RS_RIGHT_EXTENT_A];
    phantom_rs[RS_RIGHT_EXTENT_B]       = self_rs[RS_RIGHT_EXTENT_B];
    phantom_rs[RS_TRACK_PROGRESS]       = self_rs[RS_TRACK_PROGRESS];
    phantom_rs[RS_TRACK_OFFSET_BIAS]    = 0;  /* not read in peer-found path */
    phantom_rs[RS_SLOT_INDEX]           = phantom_slot;

    /* Actor state — span fields, sub_lane, cardef. The peer-found branch
     * reads SPAN_NORMALIZED (dist), SPAN_RAW (strip nibble lookup when
     * direction==0), and SUB_LANE_INDEX (direction-flip / push-sign tests).
     * classify_v2 reads peer's CAR_DEF_PTR — use self's. */
    ACTOR_I16(phantom_actor, ACTOR_SPAN_NORMALIZED) = (int16_t)phantom_span_norm;
    ACTOR_I16(phantom_actor, ACTOR_SPAN_RAW)        = (int16_t)phantom_span_raw;
    ACTOR_PTR(phantom_actor, ACTOR_CAR_DEF_PTR)     = self_cd;

    /* SUB_LANE_INDEX — set to self's sub_lane so the phantom appears
     * "co-lane" with self. The peer-found branch's direction logic:
     *   - direction==1 && peer.sub_lane==0 → flip dir=0 + positive push
     *   - direction==1 && peer.sub_lane!=0 → negative push (no flip)
     *   - direction==0 && peer.sub_lane!=strip_nibble → positive push
     *   - direction==0 && peer.sub_lane==strip_nibble → flip dir=1 + neg push
     * direction is overwritten each tick by find_offset_peer's geometry-
     * derived finalization (abs_l vs abs_r). So the bias dynamics emerge
     * from self's route/bounds geometry through the unmodified orig path. */
    uint8_t self_sub_lane = ACTOR_U8(self_actor, ACTOR_SUB_LANE_INDEX);
    ACTOR_U8(phantom_actor, ACTOR_SUB_LANE_INDEX) = self_sub_lane;

    return phantom_slot;
}

void td5_ai_update_track_offset_bias(int slot) {
    int32_t *rs = route_state(slot);

    /* Solo-mode phantom-peer setup (port-only, 2026-05-22 v2). Runs ONCE
     * before find_offset_peer so the unmodified orig peer-found logic
     * produces emergent per-slot bias dynamics. See helper comment. */
    (void)td5_ai_setup_phantom_peer_for_solo0(rs);

    int peer = td5_ai_find_offset_peer(rs);

    if (peer < 0) {
        /* Phantom-peer fallback: when --PhantomPeer=0 (or setup couldn't
         * find a valid self car_def_ptr), use the v1 push cycle so solo
         * mode still escapes the no-peer decay-to-zero trap. Slot-0-only,
         * solo_mode_synth-only — does NOT affect 6-racer mode. */
        if (g_td5.solo_mode_synth && slot == 0) {
            /* Solo-mode peer-bias emulation v1 (kept as fallback when
             * phantom_peer is disabled or fails). Frida orig 6-racer slot 1
             * spans 95-130 measured bias hovering at ~1000 via cyclic peer
             * pushes (+38 every ~5 ticks + ∓8 decay). v1 emulates that cycle
             * in the bias's prevailing sign. */
            static uint32_t s_solo_bias_tick = 0;
            int32_t bias = rs[RS_TRACK_OFFSET_BIAS];
            s_solo_bias_tick++;
            int do_push = ((s_solo_bias_tick % 5u) == 0u);
            int simulated_parity = (g_td5.ini.solo_ai_slot >= 0 &&
                                    g_td5.ini.solo_ai_slot < TD5_MAX_RACER_SLOTS)
                                   ? g_td5.ini.solo_ai_slot : 0;
            int default_sign = (simulated_parity & 1) ? 1 : -1;
            int sign = (bias > 16) ? 1 : (bias < -16 ? -1 : default_sign);

            if (do_push) {
                bias += sign * 38;
            } else {
                /* Standard ±8 zero-crossing decay (orig listing path) */
                if (bias < 0) {
                    bias += 8;
                    if (bias > 0) bias = 0;
                } else if (bias > 0) {
                    bias -= 8;
                    if (bias < 0) bias = 0;
                }
            }
            rs[RS_TRACK_OFFSET_BIAS] = bias;
            return;
        }

        /* No-peer path [0x00434925-0x0043496c]. Two-stage zero-crossing
         * decay: if bias <0, +=8 then clamp-at-zero; if (still) >0, -=8
         * then clamp-at-zero. Each store/reload mirrors the listing. */
        int32_t bias = rs[RS_TRACK_OFFSET_BIAS];
        if (bias < 0) {
            bias += 8;
            rs[RS_TRACK_OFFSET_BIAS] = bias;
            if (bias > 0) {
                rs[RS_TRACK_OFFSET_BIAS] = 0;
            }
        }
        bias = rs[RS_TRACK_OFFSET_BIAS];
        if (bias <= 0) {
            return; /* RET @ 0x00434a94 via JLE at 0x0043494c */
        }
        bias -= 8;
        rs[RS_TRACK_OFFSET_BIAS] = bias;
        if (bias >= 0) {
            return; /* RET @ 0x00434a94 via JGE at 0x0043495d */
        }
        rs[RS_TRACK_OFFSET_BIAS] = 0;
        return;
    }

    /* Peer-found path [0x0043496d-0x00434a97]. */
    {
        char *self_actor = actor_ptr(slot);
        char *peer_actor = actor_ptr(peer);
        int  do_positive;
        int32_t dist;
        int32_t direction = g_lateral_avoidance_direction;
        uint8_t peer_sub_lane = ACTOR_U8(peer_actor, ACTOR_SUB_LANE_INDEX);

        if (direction == 1) {
            /* [0x00434982-0x004349AA]: if peer.SUB_LANE_INDEX == 0 then flip
             * direction to 0 and take positive push; else take negative push
             * (no flip). */
            if (peer_sub_lane == 0) {
                g_lateral_avoidance_direction = 0;
                do_positive = 1;
            } else {
                do_positive = 0;
            }
        } else if (direction == 0) {
            /* [0x004349E8-0x00434A1A]: read peer's strip nibble using
             * peer.SPAN_RAW (field_0x80); compare to peer.SUB_LANE_INDEX.
             * Mismatch → positive push (no flip). Match → set direction=1
             * and negative push. */
            uint8_t strip_nibble = 0;
            int16_t peer_span_raw = ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
            const uint8_t *strips = (const uint8_t *)g_strip_span_base;
            /* PORT-ONLY NULL GUARD (KEEP): original 0x00434A09 loads
             * g_trackStripRecords + peer.SPAN_RAW*0x18 + 3 unconditionally.
             * Upstream invariant in original: STRIP.DAT is parsed before
             * any actor is alive (LoadStripFile @ 0x004444A0 from race
             * init). Port may run AI from menu/benchmark probe paths
             * before strips are bound. Once `strips != NULL` the
             * peer.SPAN_RAW index is in-range by the FindActorTrackOffsetPeer
             * contract (peer is an active actor whose SPAN_RAW was set
             * by InitActorTrackSegmentPlacement). Bounds check REMOVED
             * (was port-only insurance) for byte-faithfulness — original
             * has no clamp and trusts the peer-actor invariant. */
            /* [STALE SPAN GUARD 2026-10-09] The invariant quoted above --
             * "peer is an active actor whose SPAN_RAW was set by
             * InitActorTrackSegmentPlacement" -- is exactly what a cross-race
             * stale span breaks: the actor pool is not zeroed until race-init
             * step 11, long after the new, possibly SHORTER strip is installed
             * (see td5_ai_invalidate_actor_track_state). At stride 0x18 the
             * overshoot is 24x the span error. The bound is re-added as a pure
             * safety net: identical nibble for any in-range span, 0 (the
             * already-initialised value) past the end, never a fault. */
            if (strips) {
                int strip_idx = (int)peer_span_raw;
                if (strip_idx < 0 || strip_idx >= g_strip_span_count) {
                    static int s_strip_oob_warned = 0;
                    if (!s_strip_oob_warned) {
                        s_strip_oob_warned = 1;
                        TD5_LOG_W(LOG_TAG,
                            "find_offset_peer: peer span_raw=%d outside the %d-span "
                            "strip -- stale span from a previous track? skipping the "
                            "strip-nibble read", strip_idx, g_strip_span_count);
                    }
                } else {
                    strip_nibble = strips[strip_idx * 0x18 + 3] & 0x0F;
                }
            }
            if (peer_sub_lane != strip_nibble) {
                do_positive = 1;
            } else {
                g_lateral_avoidance_direction = 1;
                do_positive = 0;
            }
        } else {
            /* [0x004349E4-0x004349E6]: direction not in {0,1} falls through
             * to common_neg without touching g_lateralAvoidanceDirection. */
            do_positive = 0;
        }

        /* Distance from SPAN_NORMALIZED [0x004349C0-0x004349CF, 0x00434A3B-0x00434A50].
         * Both branches use field_0x82 (signed 16-bit). */
        {
            int32_t self_sn = (int32_t)ACTOR_I16(self_actor, ACTOR_SPAN_NORMALIZED);
            int32_t peer_sn = (int32_t)ACTOR_I16(peer_actor, ACTOR_SPAN_NORMALIZED);
            dist = peer_sn - self_sn;
        }

        /* Clamp dist to [1, 0x28]; listing orders the test as
         *   if (dist > 0x28) dist = 0x28; else if (dist < 1) dist = 1;
         * The else-if order matters only for unreachable dist values, but
         * is preserved here for clarity. */
        if (dist > 0x28) {
            dist = 0x28;
        } else if (dist < 1) {
            dist = 1;
        }

        if (do_positive) {
            /* Branch A [0x00434A68-0x00434A75]: bias += (0x29 - dist). */
            rs[RS_TRACK_OFFSET_BIAS] += (0x29 - dist);
            TD5_LOG_I(LOG_TAG,
                      "offset_bias: slot=%d pos push=%d dir=%d sub_lane=%u bias=%d",
                      slot, (0x29 - dist), direction, peer_sub_lane,
                      rs[RS_TRACK_OFFSET_BIAS]);
        } else {
            /* Branch B [0x00434A83-0x00434A8E]: bias += (dist - 0x29). */
            rs[RS_TRACK_OFFSET_BIAS] += (dist - 0x29);
            TD5_LOG_I(LOG_TAG,
                      "offset_bias: slot=%d neg push=%d dir=%d sub_lane=%u bias=%d",
                      slot, (dist - 0x29), direction, peer_sub_lane,
                      rs[RS_TRACK_OFFSET_BIAS]);
        }
    }
}

/* ========================================================================
 * RefreshActorTrackProgressOffset (0x004342E0)
 *
 * Seeds RS_TRACK_PROGRESS and RS_TRACK_OFFSET_BIAS for a racer slot at spawn.
 * Reads actor's current span (field_0x80 = ACTOR_SPAN_RAW) and world position
 * (field_0x1FC/0x204 = ACTOR_WORLD_POS_X/Z), computes 8-bit normalised progress
 * along the span via ComputeTrackSpanProgress, then computes the signed lateral
 * offset from the route byte via ComputeSignedTrackOffset.
 * [CONFIRMED @ 0x004342E0]
 * ======================================================================== */
void td5_ai_seed_actor_track_progress_offset(int slot)
{
    int32_t *rs = route_state(slot);
    char *actor = actor_ptr(slot);
    int span_raw  = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    int span_norm = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);

    /* Actor position as int32[3] with [0]=world_x (24.8), [2]=world_z (24.8)
     * [CONFIRMED @ 0x004342F0: param_2 = &field_0x1fc of actor slot] */
    int32_t actor_pos[3];
    actor_pos[0] = ACTOR_I32(actor, ACTOR_WORLD_POS_X);
    actor_pos[2] = ACTOR_I32(actor, ACTOR_WORLD_POS_Z);

    int64_t progress64 = td5_track_compute_span_progress(span_raw, actor_pos);
    int progress = (int)(int32_t)(uint32_t)(progress64 & 0xFFFFFFFF);

    /* Store progress [CONFIRMED @ 0x00434313: gActorTrackSpanProgress[slot*0x47]] */
    rs[RS_TRACK_PROGRESS] = progress;

    /* Route byte from route table at span_norm * 3 [CONFIRMED @ 0x00434327].
     *
     * BUT — at seed time during InitializeRaceSession, the ORIGINAL reads
     * actor->field_0x82 (span_norm) BEFORE it has been populated from the
     * spawn world position. The field still holds its zero/uninitialized
     * value. The port had this field set before this seed runs, causing
     * port to read route_table[286*3]=76 while original reads
     * route_table[0*3]=106 (Frida-confirmed: all 6 slots get
     * route_byte=106 during init).
     *
     * Result of port bug: port's seed for slot 0 produces bias=+443
     * (progress=95 > route_byte=76 → positive); original produces
     * bias=-297 (progress=95 < route_byte=106 → negative). Same sign-flip
     * for slots 2 and 4. The wrong-signed bias shifts the AI's look-ahead
     * target to the wrong side, producing the visible "AI steers slightly
     * left into the wall" symptom on Moscow.
     *
     * Faithful port: read route_table[0] (matches original's
     * uninitialized-span_norm read at seed time).
     * [Frida-confirmed 2026-05-11: 36 init-phase ComputeSignedTrackOffset
     * calls all pass route_byte=106 regardless of span_raw {277..292};
     * port's per-span route_byte 75-79 was the bug.] */
    const uint8_t *route_bytes = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
    int route_byte = 0;
    if (route_bytes) {
        route_byte = (int)route_bytes[0];
    }
    (void)span_norm;

    /* Store signed lateral offset [CONFIRMED @ 0x00434332: g_rs_track_offset_bias_slot0[slot*0x47]] */
    {
        int32_t bias = td5_track_compute_signed_offset(span_raw, progress, route_byte);
        /* Route byte coordinate space is 0=right, 255=left (right_vertex_index base).
         * Route bytes at Moscow spawn spans are 97-145, all less than the actors'
         * lateral progress ~160 — yielding ALL-positive computed biases regardless of
         * route assignment.  The zero-bounds abs-compare in FindActorTrackOffsetPeer
         * maps positive-bias → direction=0 → positive push, negative → direction=1 →
         * negative push.  To get divergence, selector=0 (LEFT.TRK) cars need a
         * NEGATIVE starting bias so the peer-avoidance drives them leftward. */
        /* Bias stored AS-IS, matching original `ComputeSignedTrackOffset @ 0x00434670`
         * which returns the value without negation. The previous port-only
         * `if (selector == 0) bias = -bias;` was a lane-spread enhancement that
         * diverged from the original and produced a sign-flipped lateral target on
         * Moscow TT slot 0 (port dx=-2097 vs original dx=+4722 confirmed via Frida
         * target_probe). Combined with the corrected tangent direction in
         * td5_track_sample_target_point, this restores parity. */
        rs[RS_TRACK_OFFSET_BIAS] = bias;
    }

    TD5_LOG_I("ai", "seed: slot=%d sel=%d span_raw=%d span_norm=%d progress=%d route_byte=%d bias=%d",
              slot, (int)rs[RS_ROUTE_TABLE_SELECTOR], span_raw, span_norm,
              progress, route_byte, (int)rs[RS_TRACK_OFFSET_BIAS]);
}

/* ========================================================================
 * Script VM  (0x4370A0  AdvanceActorTrackScript)
 *
 * 12-opcode bytecode interpreter. Per-actor script state is stored in the
 * route state array. Scripts are executed one opcode per tick, with some
 * opcodes blocking (returning 0) until a condition is met.
 *
 * Returns: 0 = script still running (blocking), 1 = script complete/reset
 * ======================================================================== */


int td5_ai_advance_track_script(int *rs) {
    /* Verbatim port of AdvanceActorTrackScript @ 0x004370A0.
     * Order of operations matches the original byte-for-byte:
     *   1. Countdown decrement + program rotation (A<->B, C<->D)
     *   2. Flag 0x04 XOR Flag 0x08 (mutually exclusive)
     *      ALIGNED branch: recompute LEFT/RIGHT_DEVIATION from combined
     *      (steer_cmd + yaw_accum) and call UpdateActorSteeringBias(0x4000)
     *   3. Flag 0x10 release-or-maintain — returns 0 unconditionally
     *   4. Flag 0x02 brake/accel until speed threshold
     *   5. Opcode switch (cases 0..11)
     *
     * The previous port handled flags in inverse order (0x10 → 0x02 →
     * 0x04 → 0x08 → countdown → switch), skipped the LAB_004372cf
     * deviation recompute, treated flag 4/8 independently, used bilateral
     * aligned-tests, mishandled flag-2 threshold (4× off), did unconditional
     * case-0 terminate, and never zeroed angular_velocity_yaw on terminate.
     * All of those drove yaw rotation away from original. */
    int slot = rs[RS_SLOT_INDEX];
    char *actor = actor_ptr(slot);


    /* ==== 1. Countdown decrement + program rotation [orig prologue] ==== */
    rs[RS_SCRIPT_COUNTDOWN]--;
    if (rs[RS_SCRIPT_COUNTDOWN] < 0) {
        int32_t cur = rs[RS_SCRIPT_BASE_PTR];
        int32_t next = cur;
        if (cur == SCRIPT_PROG_A) {
            next = SCRIPT_PROG_B;
        } else if (cur == SCRIPT_PROG_B) {
            next = SCRIPT_PROG_A;
        } else if (cur == SCRIPT_PROG_C) {
            next = SCRIPT_PROG_D;
        } else if (cur == SCRIPT_PROG_D) {
            next = SCRIPT_PROG_C;
        }
        /* Other base_ptr values (uninitialized / DAT_00473cc8 initial
         * recovery) leave base/ip alone — only countdown resets. */
        if (next != cur) {
            rs[RS_SCRIPT_BASE_PTR] = next;
            rs[RS_SCRIPT_IP]       = 0;
        }
        rs[RS_SCRIPT_COUNTDOWN] = 0x96;
    }

    /* ==== 2. Flag 0x04 / Flag 0x08 — MUTUALLY EXCLUSIVE in orig ==== */
    int32_t flags        = rs[RS_SCRIPT_FLAGS];
    int32_t heading      = ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8;
    int32_t route_heading = ai_route_heading_for_actor(rs, actor);
    int32_t hdelta_raw   = (heading - route_heading) & 0xFFF;
    int32_t hdelta_mirror = (int32_t)((-(int32_t)hdelta_raw) & 0xFFF);
    int aligned_finalize = 0;

    if ((flags & 0x04) == 0) {
        if (flags & 0x08) {
            /* Flag-8 aligned test: orig `0xDFF < mirror`. */
            if (hdelta_mirror > 0xDFF) {
                if ((int32_t)rs[RS_SCRIPT_OFFSET_PARAM] < 0) {
                    ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
                    rs[RS_SCRIPT_FLAGS] ^= 0x08;
                }
                aligned_finalize = 1;
            } else {
                int32_t sc = ACTOR_I32(actor, ACTOR_STEERING_CMD) - 0x4000;
                if (sc < -0x19000) sc = -0x19000;
                ACTOR_I32(actor, ACTOR_STEERING_CMD) = sc;
            }
        }
    } else {
        /* Flag-4 aligned test: listing 0x004371a0-a5 tests `EAX = hd_mir`
         * (CMP EAX,0x200 / JLE → aligned). Sibling flag-8 test above uses
         * `hdelta_mirror > 0xDFF` (listing 0x0043726b-70). Port previously
         * used `hdelta_raw < 0x201`; that fires on +small bias instead of
         * the +/-small bias the mirror semantics require. pool11 D1 fix. */
        if (hdelta_mirror < 0x201) {
            if ((int32_t)rs[RS_SCRIPT_OFFSET_PARAM] < 0) {
                ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
                rs[RS_SCRIPT_FLAGS] ^= 0x04;
            }
            aligned_finalize = 1;
        } else {
            int32_t sc = ACTOR_I32(actor, ACTOR_STEERING_CMD) + 0x4000;
            if (sc > 0x19000) sc = 0x19000;
            ACTOR_I32(actor, ACTOR_STEERING_CMD) = sc;
        }
    }

    if (aligned_finalize) {
        /* LAB_004372cf — recompute RS_LEFT/RIGHT_DEVIATION from combined
         * heading (steer_cmd + yaw_accum) and call steering-bias with
         * weight 0x4000 (script-release path). Original formula:
         *   dev = -((((combined>>8 - target) - 0x800) & 0xFFF) - 0x800) & 0xFFF) & 0xFFF
         * Flow continues to flag-0x10 / flag-0x02 / opcode switch. */
        int32_t combined = ACTOR_I32(actor, ACTOR_STEERING_CMD)
                         + ACTOR_I32(actor, ACTOR_YAW_ACCUM);
        int32_t combined_h = combined >> 8;
        uint32_t d0 = ((uint32_t)(combined_h - route_heading) - 0x800U) & 0xFFF;
        uint32_t d1 = (d0 - 0x800U) & 0xFFF;
        uint32_t dev = ((uint32_t)(-(int32_t)d1)) & 0xFFF;
        rs[RS_LEFT_DEVIATION]  = (int32_t)dev;
        rs[RS_RIGHT_DEVIATION] = (int32_t)(0xFFF - dev);
        td5_ai_update_steering_bias(rs, 0x4000);
    }

    /* Re-fetch flags (flag 4/8 path may have toggled bits). */
    flags = rs[RS_SCRIPT_FLAGS];

    /* ==== 3. Flag 0x10 — stop-and-wait; orig returns 0 on BOTH branches.
     *
     * Reverse-aware extension (port-only, 2026-05-22): when the car is moving
     * BACKWARD (lspd < -0x100), the orig path applies encounter_steer=0xFF00
     * (reverse throttle) + brake_flag=1. That combination stops a forward-
     * moving car, but for a car already reversing it keeps the reverse
     * throttle on while braking — net effect is the car stays in reverse.
     *
     * Edinburgh TT solo PlayerIsAI=1 hit this: AI hits wall → wall response
     * inverts lspd → script fires recovery → flag-0x10 brake never reaches
     * the (-0x100, 0x100) release band → cascade saturates after script
     * times out → loop. Visible as "AI very unstable" with car spending
     * 80%+ of ticks at the ±0x18000 steering clamp.
     *
     * Fix: when lspd is meaningfully negative, apply FORWARD throttle
     * (0x00FF) so brake_flag+throttle work together to decelerate the
     * reverse motion. Once lspd crosses into the near-zero band, the
     * standard release path takes over.
     *
     * The orig was never tested with PlayerIsAI=1 (slot 0 is always
     * human-driven), and the orig's 6-racer AI rarely got into deep reverse
     * because peer-mediated bias damping kept cars off walls. */
    if (flags & 0x10) {
        int32_t lspd = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
        if (lspd < 0x100 && lspd > -0x100) {
            rs[RS_SCRIPT_FLAGS] = flags ^ 0x10;
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            return 0;
        }
        if (lspd <= -0x100) {
            /* Reversing — forward throttle to overcome the reverse motion. */
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0x00FF;
        } else {
            /* Forward (lspd >= 0x100) — orig behavior. */
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        }
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
        return 0;
    }

    /* ==== 4. Flag 0x02 — brake/accel until speed threshold.
     * Orig always writes brake_flag=0 at entry; release zeroes encounter_steer
     * but KEEPS flag set; threshold scale is `(op * 0x40308) >> 8` with
     * sign-rounding (4× the previous port's `<< 8` shorthand). */
    if (flags & 0x02) {
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
        int32_t lspd = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
        int32_t op   = rs[RS_SCRIPT_OFFSET_PARAM];
        int32_t prod = op * 0x40308;
        int32_t thr  = (prod + ((prod >> 31) & 0xFF)) >> 8;
        if (op < 1) {
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
            if (lspd < thr) {
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            }
        } else {
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0x00FF;
            if (thr < lspd) {
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            }
        }
    }

    /* ==== 5. Opcode switch ==== */
    const int32_t *base = script_program_from_handle(rs[RS_SCRIPT_BASE_PTR]);
    if (!base) return 1;
    int ip = rs[RS_SCRIPT_IP];
    int32_t opcode = base[ip];

    if (g_last_logged_opcode[slot] != opcode) {
        TD5_LOG_I(LOG_TAG, "Script opcode change: slot=%d ip=%d opcode=%d flags=0x%X",
                  slot, ip, opcode, rs[RS_SCRIPT_FLAGS]);
        g_last_logged_opcode[slot] = opcode;
    }

    switch (opcode) {
    case 0: {
        /* Mid-band reject: stay in script if heading not aligned within ±0x40
         * of either forward (0) or reverse (0x800). On actual terminate,
         * ZERO angular_velocity_yaw (+0x1C4). */
        uint32_t a0 = ((uint32_t)hdelta_raw - 0x800U) & 0xFFF;
        uint32_t b0 = (a0 - 0x800U) & 0xFFF;
        uint32_t hd_mir = ((uint32_t)(-(int32_t)b0)) & 0xFFF;
        if (hd_mir > 0x3F && hd_mir < 0xFC1) {
            return 0;
        }
        if ((int32_t)rs[RS_SCRIPT_OFFSET_PARAM] < 0) {
            ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
        }
        rs[RS_SCRIPT_BASE_PTR] = 0;
        rs[RS_SCRIPT_FLAGS]    = 0;
        rs[RS_SCRIPT_FIELD_3E] = 0;
        rs[RS_SCRIPT_FIELD_43] = 0;
        ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
        ACTOR_I32(actor, ACTOR_ANG_VEL_YAW) = 0;
        return 1;
    }

    case 1:
        rs[RS_SCRIPT_SPEED_PARAM] = base[ip + 1];
        rs[RS_SCRIPT_FLAGS] |= 0x01;
        rs[RS_SCRIPT_IP] = ip + 2;
        return 0;

    case 2:
        rs[RS_SCRIPT_FLAGS] |= 0x02;
        rs[RS_SCRIPT_OFFSET_PARAM] = base[ip + 1];
        rs[RS_SCRIPT_IP] = ip + 2;
        return 0;

    case 3:
        rs[RS_SCRIPT_FLAGS] |= base[ip + 1];
        rs[RS_SCRIPT_IP] = ip + 2;
        return 0;

    case 4:
        rs[RS_SCRIPT_FLAGS] &= ~base[ip + 1];
        rs[RS_SCRIPT_IP] = ip + 2;
        return 0;

    case 5:
        rs[RS_SCRIPT_FLAGS] |= 0x04;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    case 6:
        rs[RS_SCRIPT_FLAGS] |= 0x08;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    case 7:
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    case 8:
        /* Orig only sets flag 0x10; brake is applied by the flag-0x10
         * block next tick. */
        rs[RS_SCRIPT_FLAGS] |= 0x10;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    case 9: {
        /* Auto-select program from MIRRORED hdelta + strip-half-lane.
         * Strip byte at [strip_base + span_raw*0x18 + 3] >> 1 & 7. */
        rs[RS_SCRIPT_COUNTDOWN] = 0xFA;
        uint32_t hd9 = (uint32_t)hdelta_mirror;
        int16_t span_raw = ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int8_t strip_half = 0;
        if (g_strip_span_base && span_raw >= 0 && (int32_t)span_raw < g_strip_span_count) {
            const uint8_t *rec = (const uint8_t *)g_strip_span_base
                               + (uint32_t)span_raw * 0x18;
            strip_half = (int8_t)((rec[3] >> 1) & 7);
        }
        int8_t sub_lane = (int8_t)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);

        int32_t sel = SCRIPT_PROG_D;
        int chosen = 0;
        if (hd9 > 0x900 && hd9 < 0xF00 && sub_lane <= strip_half) {
            sel = SCRIPT_PROG_A;
            chosen = 1;
        }
        if (!chosen && hd9 > 0x6FF) {
            if (strip_half < sub_lane) {
                sel = SCRIPT_PROG_B;
                chosen = 1;
            } else if (hd9 > 0x700) {
                sel = SCRIPT_PROG_D;
                chosen = 1;
            }
        }
        if (!chosen) {
            if (hd9 > 0xFF && strip_half <= sub_lane) {
                sel = SCRIPT_PROG_C;
            } else {
                sel = SCRIPT_PROG_D;
            }
        }
        rs[RS_SCRIPT_BASE_PTR] = sel;
        rs[RS_SCRIPT_IP] = 0;
        return 0;
    }

    case 10:
        rs[RS_SCRIPT_FLAGS] |= 0x40;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    case 11:
        rs[RS_SCRIPT_FLAGS] |= 0x80;
        rs[RS_SCRIPT_IP] = ip + 1;
        return 0;

    default:
        return 0;
    }
}

/* ========================================================================
 * Actor Track Behavior  (0x434FE0  UpdateActorTrackBehavior)
 *
 * Main AI path-following tick for non-player racers and the encounter actor.
 * ======================================================================== */

/* Forward decl for the pool9_00434FE0 pilot trace (precise-port workflow). */

/* ========================================================================
 * SMART OPPONENT AI OVERHAUL  (non-faithful; [GameOptions] SmartAI, default 1)
 *
 * A from-scratch decision brain for the racing opponents AND background
 * traffic. It does NOT replace the tuned execution layer (waypoint sampling →
 * LEFT/RIGHT deviation → UpdateActorSteeringBias cascade → bicycle physics) —
 * it only computes smarter DECISIONS and feeds them through the SAME levers
 * the faithful code uses:
 *
 *   - lane choice         -> RS_TRACK_OFFSET_BIAS (perpendicular target shift)
 *   - branch choice       -> folded into the lane target near a fork
 *   - speed / following   -> post-modulates ENCOUNTER_STEER / BRAKE_FLAG
 *   - catch-up leash       -> gentle symmetric override in ComputeAIRubberBand
 *   - difficulty          -> a continuous per-car `skill` scales competence
 *
 * Everything here is gated by td5_ai_smart_active(); with SmartAI=0 the AI is
 * byte-faithful to the original. Cop-chase (wanted) and drag modes keep their
 * faithful behaviour. Geometry is read through the existing public track
 * helpers + the raw strip records (g_strip_span_base), so td5_track.c is
 * untouched.
 *
 * Units: lateral position is expressed as `u` in [0,1] across the road
 * (0 = left rail, 1 = right rail). A RS_TRACK_OFFSET_BIAS value is a
 * perpendicular shift in raw track-distance units along the left->right rail
 * axis — exactly what td5_track_sample_target_point consumes — so a target u
 * is reached with bias = (u - u_routeline) * road_width_track.
 * ======================================================================== */

#define SMART_MAX_LANES            32
#define SMART_LANE_FALLBACK_WIDTH  256.0  /* track units if rail geometry missing */

static float   g_smart_skill[TD5_MAX_TOTAL_ACTORS];       /* 0..1 competence */
static int8_t  g_smart_branch_pref[TD5_MAX_TOTAL_ACTORS]; /* -1/+1 per-car tie-break */
static double  g_smart_branch_pull[TD5_MAX_TOTAL_ACTORS]; /* cached fork pull -1..+1 */
static int8_t  g_smart_branch_left[TD5_MAX_TOTAL_ACTORS]; /* [1019 V] the fork the pull belongs to has its corridor on the LEFT */
/* [round F FD feature 5] a committed TAKE: the corridor's lane band as a road fraction, held over the last
 * SMART_FORK_BAND_SPANS spans before the mouth. umax < 1: a LEFT corridor (target u at most umax); umin > 0: a right
 * one (at least umin). 1 / 0 = no band. */
static double  g_smart_branch_umax[TD5_MAX_TOTAL_ACTORS];
static double  g_smart_branch_umin[TD5_MAX_TOTAL_ACTORS];
#define SMART_FORK_BAND_SPANS 10
static double smart_fork_band(int slot, double u)
{
    static int s_on = -1;
    if (s_on < 0) s_on = td5_env_flag_on("TD5RE_AI_FORK_BAND");
    if (!s_on || slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return u;
    if (g_smart_branch_umax[slot] > 0.0 && g_smart_branch_umax[slot] < 1.0 && u > g_smart_branch_umax[slot])
        u = g_smart_branch_umax[slot];
    if (g_smart_branch_umin[slot] > 0.0 && u < g_smart_branch_umin[slot]) u = g_smart_branch_umin[slot];
    return u;
}
/* [1019 V] The lateral anchor of a committed fork choice, as a fraction of the road width (0 = left rail).
 * A RIGHT corridor lies on the high lanes (take 0.86, stay 0.18); a LEFT one is the mirror (take 0.14,
 * stay 0.82). TD5RE_AI_LEFT_ANCHOR=0 keeps the right-hand anchors everywhere (master). */
static double smart_fork_anchor(int slot, double pull)
{
    static int s_on = -1;
    if (s_on < 0) s_on = td5_env_flag_on("TD5RE_AI_LEFT_ANCHOR");
    /* [ROUND 1029 X] "stay" at a SHARED loop mouth (a street opens on both sides): hold the middle of the road */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && g_smart_branch_left[slot] >= 2)
        return g_smart_branch_left[slot] == 2 ? 0.5 : g_smart_branch_left[slot] == 3 ? 0.25 : 0.75;   /* 3/4: main half of a right/left fork */
    if (s_on && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && g_smart_branch_left[slot])
        return (pull < 0.0) ? 0.82 : 0.14;
    return (pull < 0.0) ? 0.18 : 0.86;
}
static double  g_smart_lane_u[TD5_MAX_TOTAL_ACTORS];      /* smoothed target lateral u (road fraction); -1 = uninit */
static int8_t  g_smart_target_lane[TD5_MAX_TOTAL_ACTORS]; /* COMMITTED lane index; -1 = uninit */
static int16_t g_smart_lane_dwell[TD5_MAX_TOTAL_ACTORS];  /* ticks since last committed lane switch */
static int     g_smart_inited = 0;

/* [task#16 2026-06-15] AI branch pre-commitment. When a fork (type-8 fwd / type-11
 * bwd junction span) comes into range the car ROLLS ONCE which way to go and locks
 * the decision until it passes the fork, so it confidently commits to a branch
 * instead of re-deciding every tick and defaulting to the main road (the
 * "AI avoids branches" symptom). g_smart_branch_commit_span[slot] is the fork span
 * the decision is locked to (-1 = no live commitment); _take is 1 to take the
 * branch (high sub-lanes), 0 to hold the main road (low sub-lanes). */
static int16_t g_smart_branch_commit_span[TD5_MAX_TOTAL_ACTORS];
static int8_t  g_smart_branch_commit_take[TD5_MAX_TOTAL_ACTORS];
/* [ROUND 1029 X] SHARED LOOP MOUTHS. A left and a right block loop that open on the same main spans are ONE
 * decision: stay, take the one, take the other. g_smart_loop_pair_key is the lower departure span of the pair
 * the slot has decided (-1 = none), g_smart_loop_pair_pick the departure span D of the loop it takes (-1 =
 * stays on the road). Rolled once (one step of the private branch RNG, like a single fork), held until no
 * fork is in range. Only a track whose SLNK trailer has shared mouths reaches this (td5_track_loop_mate_dep). */
static int16_t g_smart_loop_pair_key[TD5_MAX_TOTAL_ACTORS];
static int16_t g_smart_loop_pair_pick[TD5_MAX_TOTAL_ACTORS];

/* ===== [round H HA step 2] FORK GATE + LANE AIM (PORT-ONLY, SMART racers on shipped tracks) =====
 * MEASURED (g1-branch-london-fwd, 3 seeds, stall dossier): after step 1 every London main-road stall is at a fork or a
 * rejoin. A type-8 fork span is its main road's lanes plus its corridor's lanes side by side (the walker sends
 * sub-lane >= main lanes into the corridor [CONFIRMED @ 0x004440F0]), with a wall nose between them from the next
 * span on. London 156: 4 + 4 of 8 lanes; 438: 2 + 6. Three things put cars on the nose:
 *   - The committed side was a PULL to a fixed fraction of the road (stay 0.18, take 0.86), clamped by the TD6 route
 *     band (LEFT 0.40 .. RIGHT 0.72 at 156, which straddles the nose at 0.50): a "stay" car aimed at 0.40..0.45 and
 *     crossed the split at 0.495 (slot 2, seed 22, into the corridor's divider at 197 u/t).
 *   - The pull lapsed ON the fork span (the scan starts one span ahead), so the racing line (0.478 at 438, the
 *     corridor side) took a "stay" car across the nose in the fork's own span.
 *   - The aim point four spans on is `route byte + bias`, the bias in units of the CAR's span. Past a fork the road
 *     is another frame: slot 5 (RIGHT table, stay at 465) had bias (0.235 - 0.80) * 16013 = -9050 on main span 466
 *     (10734 wide, byte 0.50): an aim 3700 units outside the left rail, and it hit the inside wall at 270 u/t.
 * GATE (TD5RE_AI_FORK_GATE, 0 off, 1 TD6 tracks, 2 every shipped track): from the commitment to the far side of the
 * fork span the target is HELD to the committed side of the lane boundary (700 units clear of it) and is otherwise
 * the car's normal target; no pull to an anchor. A fresh roll that the car cannot reach (more than 0.20 sideways per
 * unit of road left) flips to the side it is on. A type 11 ahead is a rejoin for a car driving forward: no roll, no
 * pull (the scan treated it as a fork and pulled cars to 0.18 / 0.86 of a 2-lane road).
 * LANE AIM (TD5RE_AI_LANE_AIM): when a road junction lies in the four spans ahead of the car (a fork span, a corridor
 * end, a rejoin span), or the car is on a corridor, the aim is the lane brain's own target followed lane by lane down
 * the car's path (td5_track_lane_walk), bias 0. The target itself is carried across a junction the same way. A lane
 * that merely ends or begins keeps the route-byte aim. Shipped tracks only (generated ones have the corridor-aware AI). */
static int     s_fork_gate = -1, s_lane_aim = -1;
static int     s_gate_d0 = 1, s_gate_take_anchor = 0, s_gate_flip = 1, s_gate_r11 = 1;   /* parts of the gate (A/B) */
static int16_t g_gate_fork[TD5_MAX_TOTAL_ACTORS];        /* split fork this car is held to a side of, -1 none      */
static int8_t  g_gate_take[TD5_MAX_TOTAL_ACTORS];
static int8_t  g_gate_main_lanes[TD5_MAX_TOTAL_ACTORS];
static double  g_gate_lo[TD5_MAX_TOTAL_ACTORS], g_gate_hi[TD5_MAX_TOTAL_ACTORS];   /* this tick's band, 0 / 1 = none */
static int16_t s_cu_frame[TD5_MAX_TOTAL_ACTORS];         /* span the lane brain's target is a fraction of, -1 none */
static void ha_knobs(void)
{
    if (s_fork_gate >= 0) return;
    s_fork_gate = td5_env_int("TD5RE_AI_FORK_GATE", 0, 0, 2);   /* measured, NOT shipped: see the note above */
    s_lane_aim  = td5_env_int("TD5RE_AI_LANE_AIM", 1, 0, 2);
    s_gate_d0   = td5_env_int("TD5RE_AI_FORK_GATE_D0", 1, 0, 1);            /* hold the side on the fork's own span */
    s_gate_take_anchor = td5_env_int("TD5RE_AI_FORK_GATE_TAKE_ANCHOR", 0, 0, 1);   /* 1: a taker keeps the old pull to 0.86 */
    s_gate_flip = td5_env_int("TD5RE_AI_FORK_GATE_FLIP", 1, 0, 1);          /* reach test + room at the mouth */
    s_gate_r11  = td5_env_int("TD5RE_AI_FORK_GATE_R11", 1, 0, 1);           /* no roll / pull at a rejoin ahead */
    TD5_LOG_I(LOG_TAG, "fork gate: TD5RE_AI_FORK_GATE=%d, lane aim TD5RE_AI_LANE_AIM=%d (each: 0 off, 1 TD6 tracks, "
              "2 every shipped track)", s_fork_gate, s_lane_aim);
}
/* the gate / lane aim apply on this track (shipped tracks; s_corr_on = a generated track's corridor-aware AI) */
static int ha_gate_track(void)
{
    ha_knobs();
    if (s_fork_gate <= 0 || s_corr_on) return 0;
    return (s_fork_gate >= 2 || g_active_td6_level > 0) ? 1 : 0;
}
static int ha_aim_track(void)
{
    ha_knobs();
    if (s_lane_aim <= 0 || s_corr_on) return 0;
    return (s_lane_aim >= 2 || g_active_td6_level > 0) ? 1 : 0;
}

/* [task#16 netplay determinism 2026-06-15] Private per-car RNG for the branch
 * coin-flip. Seeded at race init from the REPLICATED race seed (decorrelated +
 * mixed with the car's slot index) and advanced ONLY on a sim-tick branch
 * commit — NEVER from the shared CRT rand(), whose stream is also drawn at
 * render rate (td5_sound pitch, td5_vfx particles, td5_camera timers) and so is
 * NOT bit-identical across lockstep peers running at different frame rates. The
 * dynamic-traffic spawner uses the same private-LCG technique (s_trf_dyn_rng /
 * trf_dyn_rand below). Each peer + replay derives the SAME branch choices. */
static uint32_t g_smart_branch_rng[TD5_MAX_TOTAL_ACTORS];

/* [round F FD item 2] TD5RE_AI_BRANCH_RNG_MIX: the six cars' streams are seeded base + slot * 2654435761, so after
 * one LCG step their states still differ by a near-constant amount and the first draws of a fork sit in a narrow
 * band of the 0..99 roll: the field splits far more predictably than six independent coins (auto track, 10 seeds:
 * cars taking per fork {3:15, 4:10, 5:6, 6:7} of 39 against ~{3:3.5, 4:9.6, 5:14, 6:10} for independent choices at
 * the same rate). With the knob on, each step's state goes through an avalanche hash before use: the same stream,
 * the same commit order, so still deterministic for netplay and replays. Read per race (td5_ai_smart_race_init). */
static int s_branch_rng_mix = 0;
static inline uint32_t smart_branch_hash(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
/* Numerical Recipes LCG step; the top bits are the usable (well-mixed) ones. */
static inline uint32_t smart_branch_rand(int slot) {
    g_smart_branch_rng[slot] = g_smart_branch_rng[slot] * 1664525u + 1013904223u;
    if (s_branch_rng_mix) return smart_branch_hash(g_smart_branch_rng[slot]) >> 16;
    return g_smart_branch_rng[slot] >> 16;
}

static inline int smart_iabs(int x) { return td5_iabs(x); }

/* Deterministic integer hash (no runtime RNG — reproducible across replays). */
static inline uint32_t smart_hash_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

/* Race-level master gate: on, and not in a faithful-only mode.
 *
 * [AI MODEL] The opponent-AI mode (g_td5.ini.ai_model) is the authoritative
 * switch, via td5_ai_mode():
 *   CLASSIC -> SmartAI OFF (byte-faithful original AI)
 *   SMART   -> SmartAI ON, faithful execution layer
 *   (DRIVER, 2, retired in round Z: runs SMART; its racing line is SMART's now)
 * The legacy [GameOptions] SmartAI flag is retained in the INI/CLI surface but
 * no longer gates here — the RACE OPTIONS "AI MODEL" row supersedes it. */
 int td5_ai_smart_active(void) {
    int mode = td5_ai_mode();
    if (mode == TD5_AI_MODE_CLASSIC) return 0;
    return !g_td5.drag_race_enabled
        && !g_td5.wanted_mode_enabled;
}

 float td5_ai_smart_skill(int slot) {
    if (!g_smart_inited || slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS)
        return 0.6f;
    return g_smart_skill[slot];
}

/* ===== SECTION: YAW-ACCELERATION LIMITER (round 1017 S) ====================
 * PORT-ONLY, GENERATED TRACKS ONLY (TD5RE_AI_STEER_YAWLIM=2 also shipped tracks).
 * The faithful steering cascade (td5_ai_update_steering_bias) treats the steering command
 * as a HEADING OFFSET: it integrates sin(error) * 0x20000/0x10000 >> 12 per tick
 * (~0.8 angle units of command per angle unit of aim error per tick, no speed term) until
 * yaw + steer points at the aim. At 150 units/tick the car turns into that at once. At
 * 500+ units/tick (generated avenues) the front axle's grip window is ~1 degree of
 * steering SLIP angle, so a 3.4 degree aim step is answered with a steering command twice
 * as large as the front can use. Measured on Diagonal 73 (F=46, raw 1352, seed 33): the
 * lane brain's target u jumps 0.42 -> 0.625, the aim moves 612 units in 2 ticks, the
 * cascade commands -7616 then -15424 (front demand 3232 vs limit 1535, front slip
 * 1697 -> 5861), the car holds the saturated front for 17 ticks while the yaw builds up,
 * then the rear axle (also at its limit, 1650 of 1662) lets go: rear slip 18 -> 54790,
 * yaw 70 degrees off the velocity, speed 506 -> 80, the lane is blocked for the cars behind.
 * Over the fork-harness runs the steering a car can use before its front axle slips
 * is not the absolute angle but the angle MINUS the kinematic one for the yaw rate it
 * already has: steer_kin = L * omega / v (L = 809 units measured from 13488 unsaturated
 * ticks, p20..p80 771..854), and the excess |steer - steer_kin| stays below ~10 units
 * (1 degree) at v >= 400 without front slip (p99 9) and above ~14 with it.
 * This limits the command to steer_kin(omega of the last tick) +- alpha(v), alpha =
 * clamp(A0 / v, AMIN, AMAX) in angle units. Entering a corner the allowed steer rises as
 * the car's own yaw rate builds, so a steady curve is never limited; a step of the aim
 * on a straight is limited to what the front can turn into. Below VMIN (150 units/tick)
 * and while the rear axle slides (counter-steering needs the full lock) it is inert.
 * Knobs: TD5RE_AI_STEER_YAWLIM=0 off / 1 generated tracks (default) / 2 every track,
 * _L (809), _A0 (6000), _AMIN (10), _AMAX (40), _VMIN (150). */
static int s_ylim_mode = 0;
static int s_ylim_on = 0;               /* resolved for this race */
static int s_ylim_on_any = 0;           /* generated track (or mode 2): the [R1017 S] AI changes apply */
static int s_ylim_L = 809, s_ylim_a0 = 6000, s_ylim_amin = 10, s_ylim_amax = 40, s_ylim_vmin = 150;
static int s_main_lane_pad = 14;        /* ...within this many spans of a block-loop mouth */
static int s_main_lane_v0 = 0;          /* [R1020 N] the same v0/v rule on the MAIN road of a generated track, near block-loop mouths only (TD5RE_AI_MAIN_LANE_V0, default 450, 0 = off = master) */
static int s_lane_v0 = 0;               /* [R1017 S] corridor lane-change rate falls as v0/v past this speed (0 = off) */
static int s_gain_v0 = 0;              /* [R1017 S] steering gain schedule: weight *= v0/v past v0 units/tick (0 = off) */
static int s_gain_min = 25;            /* ... never below this percent of the faithful weight */
static int s_avoid_rel = 25;            /* [R1017 S] corridor ray-avoidance RELEASE rate, 1/1000 of the road width per tick (0 = off) */
static double s_avoid_filt[16];        /* filtered avoid_u per racer slot */
static int s_avoid_filt_ok[16];
static int32_t s_ylim_prev_yaw[16];
static uint32_t s_ylim_bind[16];
static int s_ylim_prev_ok[16];
static int s_fork_aim = 1;              /* [R1029 W] TD5RE_AI_FORK_AIM_FRAME: aim frame across a fork mouth (see ai_fork_aim_frame) */
static int s_aim_ref[TD5_MAX_TOTAL_ACTORS];   /* [R1029 W] the span whose frame the lane brain's cu is in (-1 = none / on a corridor) */

static void ai_steer_cap_race_init(void)
{
    s_fork_aim = td5_env_flag_on("TD5RE_AI_FORK_AIM_FRAME");
    { int q; for (q = 0; q < TD5_MAX_TOTAL_ACTORS; q++) s_aim_ref[q] = -1; }
    s_ylim_mode = td5_env_int("TD5RE_AI_STEER_YAWLIM", 0, 0, 2);
    s_ylim_L    = td5_env_int("TD5RE_AI_STEER_YAWLIM_L", 809, 100, 5000);
    s_ylim_a0   = td5_env_int("TD5RE_AI_STEER_YAWLIM_A0", 6000, 100, 200000);
    s_ylim_amin = td5_env_int("TD5RE_AI_STEER_YAWLIM_AMIN", 10, 1, 400);
    s_ylim_amax = td5_env_int("TD5RE_AI_STEER_YAWLIM_AMAX", 40, 1, 400);
    s_ylim_vmin = td5_env_int("TD5RE_AI_STEER_YAWLIM_VMIN", 150, 1, 5000);
    s_lane_v0   = td5_env_int("TD5RE_AI_LANE_V0", 400, 0, 5000);   /* generated tracks only (see s_ylim_on_any) */
    s_main_lane_v0 = td5_env_int("TD5RE_AI_MAIN_LANE_V0", 450, 0, 5000);
    s_main_lane_pad = td5_env_int("TD5RE_AI_MAIN_LANE_PAD", 14, 0, 200);
    s_avoid_rel = td5_env_int("TD5RE_AI_AVOID_RELEASE", 0, 0, 1000);
    s_gain_v0   = td5_env_int("TD5RE_AI_GAIN_V0", 0, 0, 5000);
    s_gain_min  = td5_env_int("TD5RE_AI_GAIN_MIN", 25, 1, 100);
    memset(s_avoid_filt_ok, 0, sizeof(s_avoid_filt_ok));
    s_ylim_on_any = td5_trackgen_is_generated_slot(g_td5.track_index);
    s_ylim_on   = (s_ylim_mode == 2) || (s_ylim_mode == 1 && s_ylim_on_any);
    memset(s_ylim_bind, 0, sizeof(s_ylim_bind));
    memset(s_ylim_prev_ok, 0, sizeof(s_ylim_prev_ok));
    TD5_LOG_I(LOG_TAG, "steer_yawlim: %s (mode=%d L=%d A0=%d amin=%d amax=%d vmin=%d) lane_v0=%d",
              s_ylim_on ? "ON" : "off", s_ylim_mode, s_ylim_L, s_ylim_a0, s_ylim_amin,
              s_ylim_amax, s_ylim_vmin, s_lane_v0);
}

/* Steering gain schedule: the cascade's per-tick weight is a loop gain on a plant whose gain
 * grows with speed (yaw rate = v * steer / L). Past v0 units/tick scale it by v0 / v. */
static int32_t ai_steer_gain_sched(int slot, int32_t w)
{
    int64_t v;
    int pct;
    if (s_gain_v0 <= 0 || !s_ylim_on_any || slot < 0 || slot >= g_traffic_slot_base || w == 0) return w;
    v = (int64_t)ACTOR_I32(actor_ptr(slot), ACTOR_LONGITUDINAL_SPEED) >> 8;
    if (v <= s_gain_v0) return w;
    pct = (int)(100 * (int64_t)s_gain_v0 / v);
    if (pct < s_gain_min) pct = s_gain_min;
    return (int32_t)(((int64_t)w * pct) / 100);
}

/* Clamp a racer's steering command to steer_kin(omega) +- alpha(v). Called right after
 * td5_ai_update_steering_bias on the racer path, once per AI tick per racer. */
static void ai_steer_cap_apply(int slot, int route_state_slot_valid)
{
    char *actor;
    int32_t yaw, cmd, v, om, lo, hi, kin;
    int alpha;
    if (!s_ylim_on || !route_state_slot_valid) return;
    if (slot < 0 || slot >= 16 || slot >= g_traffic_slot_base) return;
    actor = actor_ptr(slot);
    yaw = ACTOR_I32(actor, ACTOR_YAW_ACCUM);
    if (!s_ylim_prev_ok[slot]) {
        s_ylim_prev_yaw[slot] = yaw;
        s_ylim_prev_ok[slot] = 1;
        return;
    }
    /* yaw rate of the last tick in angle units (4096 per turn), wrapped to +-2048 */
    om = (int32_t)((((yaw - s_ylim_prev_yaw[slot]) >> 8) + 2048) & 0xFFF) - 2048;
    s_ylim_prev_yaw[slot] = yaw;
    v = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) >> 8;
    if (v < s_ylim_vmin) return;
    /* A sliding rear axle needs the full lock back (counter-steer): the limiter
     * guards the ENTRY to a slide, never the recovery from one. */
    if (ACTOR_I32(actor, ACTOR_REAR_AXLE_SLIP) > 0) return;
    alpha = s_ylim_a0 / v;
    if (alpha < s_ylim_amin) alpha = s_ylim_amin;
    if (alpha > s_ylim_amax) alpha = s_ylim_amax;
    kin = (int32_t)(((int64_t)om * s_ylim_L * 256) / v);     /* command units (angle units * 256) */
    lo = kin - alpha * 256;
    hi = kin + alpha * 256;
    cmd = ACTOR_I32(actor, ACTOR_STEERING_CMD);
    if (cmd > hi)      ACTOR_I32(actor, ACTOR_STEERING_CMD) = hi;
    else if (cmd < lo) ACTOR_I32(actor, ACTOR_STEERING_CMD) = lo;
    else return;
    if (ACTOR_I32(actor, ACTOR_STEERING_CMD) > 0x18000)  ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0x18000;
    if (ACTOR_I32(actor, ACTOR_STEERING_CMD) < -0x18000) ACTOR_I32(actor, ACTOR_STEERING_CMD) = -0x18000;
    if (s_ylim_bind[slot]++ == 0)
        TD5_LOG_I(LOG_TAG, "steer_yawlim: slot=%d first bind v=%d om=%d alpha=%d cmd=%d -> %d",
                  slot, (int)v, (int)om, alpha, (int)cmd, (int)ACTOR_I32(actor, ACTOR_STEERING_CMD));
}

/* ===== SECTION: CORRIDOR-AWARE AI (round 1016 K) ===========================
 * PORT-ONLY, GENERATED TRACKS ONLY (auto track + geo places). Until now the
 * racer AI read the MAIN road even while a car drove a fork corridor:
 *   - the corner / ray / heading look-ahead stepped `span_raw + d`, which on a
 *     corridor runs off its last span into an UNRELATED corridor, and from the
 *     main road never followed the fork the car had committed to take;
 *   - the route table rows (heading) were indexed by the PARALLEL MAIN span, so
 *     a corridor that turns away from the main road (a plaza's far arc) fed the
 *     throttle controller a heading up to 90 degrees off the way the car goes;
 *   - the lane brain measured the road frame, the lane count and the wall margin
 *     on the parallel main span, and its geo wall margin was skipped on branches;
 *   - the aim point was `norm + 4` remapped through the 1:1 jump record only.
 * Everything below follows the car's PATH instead: span+1, except a committed
 * fork (type 8, link_next) and a corridor end (type 10, link_next).
 * TD5RE_AI_CORRIDOR=0 restores all of it (one knob, read once per race). */
static void ai_corr_race_init(void)
{
    za_knobs();
    TD5_LOG_I(LOG_TAG, "smart_branch_frame: %s (TD5RE_AI_BRANCH_FRAME)",
              s_branch_frame_on ? "branch span" : "main span");
    s_corr_on = td5_env_flag_on("TD5RE_AI_CORRIDOR")
             && td5_trackgen_is_generated_slot(g_td5.track_index)
             && td5_track_corridor_count() > 0;
    TD5_LOG_I(LOG_TAG, "corridor_ai: %s (corridors=%d)",
              s_corr_on ? "ON" : "off", td5_track_corridor_count());
    s_left_fork_early = td5_env_int("TD5RE_AI_LEFT_FORK_EARLY", 1, 0, 1);   /* [round F FD] */
    TD5_LOG_I(LOG_TAG, "left_fork_early: %d (TD5RE_AI_LEFT_FORK_EARLY)", s_left_fork_early);
}

/* Per-race: derive a continuous skill from the difficulty tier plus a small,
 * deterministic per-car spread so the field isn't uniform (some opponents are
 * genuinely faster/cleaner than others). */
static void td5_ai_smart_race_init(void) {
    ai_corr_race_init();
    ai_steer_cap_race_init();
    int tier = g_td5.difficulty_tier;
    float base = (tier <= 0) ? 0.42f : (tier == 1 ? 0.63f : 0.86f);
    /* [task#16] Decorrelate the replicated race seed (cf. td5_game_assign_wheel_
     * styles) for the private per-car branch RNG. Identical on every peer/replay
     * because td5_game_get_race_seed() returns the host-broadcast session seed. */
    uint32_t branch_seed_base = td5_game_get_race_seed() ^ 0x9E3779B9u;
    for (int s = 0; s < TD5_MAX_TOTAL_ACTORS; s++) {
        /* [CUP TEAM SELECT 2026-06-25] Per-opponent difficulty: when an MP cup
         * host set this AI slot's skill on CHOOSE YOUR TEAM, derive THIS car's
         * base competence from its own tier instead of the global one, so a
         * mixed-skill field actually drives at the assigned levels. -1 (the
         * default / human slots) keeps the global tier. */
        int car_tier = tier;
        int per_slot = td5_game_mp_cup_ai_difficulty(s);
        if (per_slot >= 0 && per_slot <= 2) car_tier = per_slot;
        float car_base = (car_tier <= 0) ? 0.42f : (car_tier == 1 ? 0.63f : 0.86f);
        uint32_t h = smart_hash_u32((uint32_t)s * 2654435761u
                                    + (uint32_t)(car_tier + 1) * 40503u);
        float spread = ((float)(h & 0xFFFF) / 65535.0f - 0.5f) * 0.24f; /* +-0.12 */
        float sk = car_base + spread;
        if (sk < 0.12f) sk = 0.12f;
        if (sk > 0.97f) sk = 0.97f;
        g_smart_skill[s] = sk;
        g_smart_branch_pref[s] = (int8_t)(((h >> 17) & 1u) ? 1 : -1);
        g_smart_branch_pull[s] = 0.0;
        g_smart_branch_umax[s] = 1.0; g_smart_branch_umin[s] = 0.0;
        g_smart_branch_left[s] = 0;
        g_smart_lane_u[s] = -1.0;   /* snap to the car's actual u on first sight */
        g_smart_target_lane[s] = -1;
        g_smart_lane_dwell[s] = 0;
        g_smart_branch_commit_span[s] = -1;   /* [task#16] no live fork commitment */
        g_gate_fork[s] = -1; g_gate_take[s] = 0; g_gate_main_lanes[s] = 0;   /* [round H HA step 2] */
        g_gate_lo[s] = 0.0; g_gate_hi[s] = 1.0; s_cu_frame[s] = -1;
        g_smart_branch_commit_take[s] = 0;
        g_smart_loop_pair_key[s] = -1;        /* [1029 X] no shared-mouth decision */
        g_smart_loop_pair_pick[s] = -1;
        /* [task#16] Per-car private branch RNG seed: race seed mixed with the
         * slot index (deterministic, distinct per car). Guard against a 0 state
         * (a degenerate LCG fixed point would never advance). */
        {
            uint32_t bs = branch_seed_base + (uint32_t)s * 2654435761u;
            g_smart_branch_rng[s] = bs ? bs : 0xA5A5A5A5u;
        }
    }
    g_smart_inited = 1;
    s_branch_rng_mix = td5_env_int("TD5RE_AI_BRANCH_RNG_MIX", 1, 0, 1);   /* [round F FD] default ON; 0 = the old draws */
    TD5_LOG_I(LOG_TAG, "branch_rng_mix: %d (TD5RE_AI_BRANCH_RNG_MIX)", s_branch_rng_mix);
    TD5_LOG_I(LOG_TAG, "smart_ai_init: tier=%d base_skill=%.2f aggression=%d leash=%d",
              tier, (double)base, g_td5.ini.smart_ai_aggression,
              g_td5.ini.smart_ai_leash);
}

/* ===== SECTION: SMART RACING LINE (round Z ZC) ==============================
 * PORT-ONLY. The racing line + line-radius corner speed of td5_ai_line.c,
 * moved from the retired DRIVER model. SMART aims its lane brain at the line
 * (td5_ai_smart_lane_bias, the clear-road case: no fork pull, no branch road,
 * ray avoidance still added on top) and takes its corner speed from the line's
 * planned speed (td5_ai_smart_speed: the line speed replaces the authored coast
 * gate and caps the throttle; car following, the wall brake, rubber band and
 * recovery are unchanged). Built here once per race; cleared for CLASSIC, drag
 * and wanted races. TD5RE_AI_SMART_LINE=0 restores SMART exactly as before. */
static void ai_smart_line_race_init(void)
{
    int ring = td5_track_get_ring_length();
    int n, s;
    float *lo = NULL, *hi = NULL, *ref = NULL, *auth = NULL;
    if (!td5_ai_smart_active() ||
        !td5_ai_line_wanted(g_td5.track_index, g_td5.reverse_direction, g_active_td6_level)) {
        td5_ai_line_clear();
        TD5_LOG_I(LOG_TAG, "smart_line: off (smart=%d)", td5_ai_smart_active());
        return;
    }
    if (ring <= 2) ring = td5_track_get_span_count();
    n = ring;
    if (n < 8) { td5_ai_line_clear(); return; }
    ref = (float *)malloc((size_t)n * sizeof(float));
    auth = (float *)malloc((size_t)n * sizeof(float));   /* [round H HB] the authored coast gate of the reference line */
    if (g_active_td6_level > 0 && td6_ai_band_enabled()) {
        lo = (float *)malloc((size_t)n * sizeof(float));
        hi = (float *)malloc((size_t)n * sizeof(float));
    }
    for (s = 0; s < n; s++) {
        int rb = g_route_tables[0] ? ai_route_byte(g_route_tables[0], s, 0) : 128;
        if (ref) ref[s] = (rb >= 0) ? (float)rb / 256.0f : 0.5f;
        if (auth) {   /* [round H HB] route byte 2, scaled like td5_ai_update_route_threshold ((thr * 0x400) / 0xFF);
                       * a span past the table reads as no limit (0xFF), as there */
            int thr = 0xFF;
            if (g_route_tables[0] && (size_t)(unsigned)s * 3u + 2u < g_route_table_sizes[0])
                thr = g_route_tables[0][(size_t)(unsigned)s * 3u + 2u];
            auth[s] = (float)((thr * 0x400) / 0xFF);
        }
        if (lo && hi) {
            /* the TD6 drivable band between the LEFT and RIGHT route lines,
             * shrunk 10% per side (same band as the lane brain's TD6 clamp) */
            const uint8_t *lt = g_route_tables[0], *rtb = g_route_tables[1];
            size_t idx = (size_t)(unsigned)s * 3u;
            float ul = 0.0f, ur = 1.0f;
            if (lt && rtb && idx < g_route_table_sizes[0] && idx < g_route_table_sizes[1]) {
                ul = (float)lt[idx] / 256.0f; ur = (float)rtb[idx] / 256.0f;
                if (ul > ur) { float t = ul; ul = ur; ur = t; }
                { float m = (ur - ul) * 0.10f; ul += m; ur -= m; }
            }
            lo[s] = ul; hi[s] = ur;
        }
    }
    td5_ai_line_build(n, g_td5.track_type == TD5_TRACK_CIRCUIT, lo, hi, ref, auth);
    free(lo); free(hi); free(ref); free(auth);
}

/* Left-rail origin + unit edge vector + road width (all in track units) for a
 * span, from the existing rail-edge helper. Returns 0 if geometry unusable. */
static int smart_span_frame(int span, double *lx, double *lz,
                            double *ex, double *ez, double *width) {
    int rlx = 0, rlz = 0, rrx = 0, rrz = 0;
    int sc = td5_track_get_span_count();
    if (span < 0 || sc <= 0 || span >= sc) return 0;
    /* Use the SAME rail frame the bias consumer (sample_target_point) uses, so
     * a positive bias always shifts toward higher u (sign-consistent). */
    if (!td5_track_get_span_route_frame(span, &rlx, &rlz, &rrx, &rrz))
        return 0;
    double dx = (double)(rrx - rlx), dz = (double)(rrz - rlz);
    double w = sqrt(dx * dx + dz * dz);
    if (w < 1.0) return 0;
    *lx = (double)rlx; *lz = (double)rlz;
    *ex = dx / w; *ez = dz / w; *width = w;
    return 1;
}

/* Lateral fraction u in [0,1] of an actor across the road at `span`. */
static double smart_actor_u(char *actor, int span) {
    double lx, lz, ex, ez, w;
    if (!smart_span_frame(span, &lx, &lz, &ex, &ez, &w)) return 0.5;
    double ax = (double)(ACTOR_I32(actor, ACTOR_WORLD_POS_X) >> 8);
    double az = (double)(ACTOR_I32(actor, ACTOR_WORLD_POS_Z) >> 8);
    double u = ((ax - lx) * ex + (az - lz) * ez) / w;
    if (u < 0.0) u = 0.0;
    if (u > 1.0) u = 1.0;
    return u;
}

/* Forward span gap (wrap-aware): >0 means `to` is ahead of `from`. */
static int smart_span_gap(int from_span, int to_span, int span_count) {
    int g = to_span - from_span;
    if (span_count > 0) {
        while (g >  span_count / 2) g -= span_count;
        while (g < -span_count / 2) g += span_count;
    }
    return g;
}

/* [R3-8 BIG-FIELD PHANTOM-PEER FILTER 2026-06-19] 1 when slot `i` is a real,
 * on-road car that the AI peer-scans should react to; 0 for slots that hold no
 * live car. In a >6-racer field (g_traffic_slot_base==16) the racer region is
 * 0..15 but only `humans+opponents` of those are actually spawned — the rest are
 * marked decoration (g_slot_state==3) and NEVER placed on the track, so their
 * pose fields (span / world-pos / lane) are stale/zero. The peer scans iterate
 * g_active_actor_count (32 with traffic) and previously filtered only FINISHED
 * racers (state 2), so those un-spawned decoration slots showed up as phantom
 * cars clustered at span 0 / the world origin: real racers + traffic braked,
 * swerved and lane-changed to dodge ghosts -> the "cars stutter/glitch with >5
 * opponents" report. Excludes: out-of-range, decoration (state 3), finished
 * racers (state 2), an unbound car_definition_ptr (the same "absent slot" test
 * the dynamic-traffic lead-span scan already uses), and the dynamic-traffic
 * parked (despawned) slots. Pure function of replicated state (g_slot_state +
 * the actor's own bound-ness) -> identical on every lockstep peer. */
 int ai_peer_is_present(int i) {
    char *a;
    if (i < 0 || i >= TD5_MAX_TOTAL_ACTORS) return 0;
    if (i < g_traffic_slot_base) {
        /* racer region: skip finished (2) and decoration/absent (3) slots */
        if (g_slot_state[i] == 2 || g_slot_state[i] == 3) return 0;
    } else if (td5_ai_traffic_dynamic_parked(i)) {
        return 0;   /* despawned traffic: no live pose */
    }
    a = actor_ptr(i);
    if (!a) return 0;
    if (!ACTOR_PTR(a, ACTOR_CAR_DEF_PTR)) return 0;   /* never spawned */
    return 1;
}

typedef struct { double u; int gap; int32_t speed; int slot; } SmartBlocker;

/* Collect actors within [-1 .. lookahead] spans of self (incl. the human in
 * slot 0). Lateral position is the peer's own-span u. */
static int smart_gather_blockers(int self_slot, int self_span, int span_count,
                                 int lookahead, SmartBlocker *out, int max_out) {
    int n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    int cnt = 0;
    for (int i = 0; i < n && cnt < max_out; i++) {
        if (i == self_slot) continue;
        /* [PER-VIEWPORT TRAFFIC] same-partition (+ own player) blockers only. */
        if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;
        if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
        char *a = actor_ptr(i);
        if (!a) continue;
        int peer_span = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
        int gap = smart_span_gap(self_span, peer_span, span_count);
        if (gap < -1 || gap > lookahead) continue;
        out[cnt].u     = smart_actor_u(a, peer_span);
        out[cnt].gap   = gap;
        out[cnt].speed = ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED);
        out[cnt].slot  = i;
        cnt++;
    }
    return cnt;
}


/* ========================================================================
 * RAY-SENSING DECISION LAYER  ([GameOptions] SmartAIRays, default 1)
 *
 * A forward RAY FAN cast from each AI car's nose senses upcoming WALLS (span
 * rails) and CARS, and a curvature scan of the route ahead drives a
 * slow-in/fast-out racing line. The outputs feed the SAME levers the rest of
 * SmartAI uses, so this stays an augmentation, not a rewrite:
 *   - a target lateral fraction u in [0,1]  -> RS_TRACK_OFFSET_BIAS (lane brain)
 *   - a corner speed cap (0..1 of throttle) -> ENCOUNTER_STEER / BRAKE (speed brain)
 *
 * All geometry is read through the existing public track helpers, in the SAME
 * integer track-unit space smart_span_frame()/smart_actor_u() already use
 * (actor world pos >> 8). Math is double precision + deterministic (no rng),
 * matching the existing SmartAI discipline, so it is reusable by both racers
 * and traffic and stays replay-stable. With SmartAIRays=0 none of this runs.
 *
 * Orientation is derived from geometry, never from a guessed angle sign: the
 * forward direction is mid(span)->mid(span+1) and "+u" (toward the right rail)
 * is the left->right rail axis, so left/right decisions are made by dotting a
 * ray against that axis — no coordinate-handedness assumptions.
 * ======================================================================== */

#define SMART_RAY_COUNT     7        /* fan size: centre + 3 each side          */
#define SMART_RAY_SPREAD    0.60     /* +-radians of the outermost rays (~34 deg)*/
#define SMART_RAY_SPANS     8        /* spans of rail tested per ray            */
#define SMART_RAY_FWD_LEAN  0.45     /* |lateral-dot| below this == "forward-ish" */
#define SMART_CORNER_WIN    3        /* span window for the curvature measure    */
#define SMART_CORNER_SHARP  0x2A0    /* heading delta over the window that == 1.0 */
#define SMART_AVOID_GAIN    0.34     /* max road-fraction a wall/car push applies */
#define SMART_RAY_MARGIN    0.06     /* hard backstop: never aim within 6% of rail*/

/* SmartCorner/SmartSense now in td5_ai_internal.h (shared with
 * td5_ai_traffic.c's smart-traffic reactive driving). */

static inline int smart_ang_signed(int a) { a &= 0xFFF; if (a > 0x800) a -= 0x1000; return a; }

/* [CORRIDOR RAY WALK 2026-10-04] PORT-ONLY. The ray sensor built its rail
 * polyline with a plain (span_raw + d) % span_count. Branch corridors are
 * APPENDED after the main ring and packed back to back, so the span one past a
 * corridor's LAST span is the FIRST span of an unrelated corridor somewhere else
 * on the track. With SMART_RAY_SPANS = 8 every car within 8 spans of a corridor
 * end therefore stitched its rails onto foreign geometry and read a phantom wall
 * right at the merge -- measured on Moscow corridor 3012..3105 (rejoin span 954),
 * where traffic braked to a standstill a few spans short of the rejoin and brake
 * onsets piled up at raw 3100..3105.
 *
 * Step through the walker's own link at a corridor end instead.
 * td5_track_traffic_next_span returns -1 for an ordinary span+1 step (and for the
 * main continuation of a fork), so on the main road this is bit-identical to the
 * old modulo walk -- only type-10 corridor ends change.
 * TD5RE_TRAFFIC_RAY_CORRIDOR=0 restores the old walk. */
static int smart_ray_corridor_enabled(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_on("TD5RE_TRAFFIC_RAY_CORRIDOR");
    return s;
}

static int smart_ray_step(int span, int span_count)
{
    if (span_count <= 0) return span;
    if (smart_ray_corridor_enabled()) {
        int nx = td5_track_traffic_next_span(span, 0, 1, NULL);
        if (nx >= 0 && nx < span_count) return nx;
    }
    return ((span + 1) % span_count + span_count) % span_count;
}

/* ---- [R1016 K] path walk (see the CORRIDOR-AWARE AI section) ---------------
 * 1 when this slot's look-ahead should follow its PATH rather than modulo
 * span_raw + d: corridor-aware AI on, and a RACER slot (traffic keeps its own
 * fork handling, see td5_ai_traffic.c). */
static inline int ai_corr_slot_on(int slot)
{
    return s_corr_on && slot >= 0 && slot < g_traffic_slot_base;
}

/* The span a car on `span` reaches next: a corridor's last span (type 10) links
 * on to the main road, a fork span (type 8) links to the corridor when this slot
 * has committed to TAKE it, everything else is span + 1 (a circuit wraps at the
 * ring end, a point-to-point stops there). */
static int ai_path_next(int slot, int span)
{
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    const int sc   = td5_track_get_span_count();
    const int ring = td5_track_get_ring_length();
    uint8_t t;
    int nx;
    if (!strips || sc <= 0 || span < 0 || span >= sc) return span;
    t = strips[(size_t)span * 0x18];
    if (ring > 0 && span > ring) {                       /* on a corridor */
        if (t == 10) {
            nx = (int)*(const int16_t *)(const void *)(strips + (size_t)span * 0x18 + 8);
            if (nx >= 0 && nx < sc) return nx;
        }
        return (span + 1 < sc) ? span + 1 : span;
    }
    if (td5_track_loop_has_shared() && td5_track_loop_in_mouth(span) >= 0) {
        /* [ROUND 1029 X] two loops (or a loop and a real fork's F) may share this span: turn in only into the loop
         * this car took; otherwise fall through to the fork test below (a real fork's F may stand in the opening) */
        if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && g_smart_branch_commit_take[slot]) {
            const int c1 = td5_track_loop_mouth_target_dep(span, g_smart_branch_commit_span[slot]);
            if (c1 >= 0) return c1;
        }
        if (!(t == 8 && td5_track_loop_departure(span, NULL) < 0)) {   /* not a real fork's F: stay on the road */
            nx = span + 1;
            if (ring > 0 && nx >= ring)
                nx = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 0 : ring - 1;
            return nx;
        }
    } else
    if (td5_track_loop_in_mouth(span) >= 0) {
        /* [ROUND 1018 L] inside a block loop's departure mouth: a committed car turns into the street from
         * the middle of the opening (td5_track_loop_mouth_target), never at the type-8 span D itself, which
         * is the opening's first span and would make it cut the upstream corner */
        int dep = -1;
        {
        const int c0 = td5_track_loop_mouth_target(span, &dep);
        if (c0 >= 0 && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
            g_smart_branch_commit_span[slot] == (int16_t)dep && g_smart_branch_commit_take[slot])
            return c0;
        }
        nx = span + 1;
        if (ring > 0 && nx >= ring)
            nx = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 0 : ring - 1;
        return nx;
    }
    if (t == 8 && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
        g_smart_branch_commit_span[slot] == (int16_t)span &&
        g_smart_branch_commit_take[slot]) {
        nx = (int)*(const int16_t *)(const void *)(strips + (size_t)span * 0x18 + 8);
        if (nx >= 0 && nx < sc) return nx;
    }
    nx = span + 1;
    if (ring > 0 && nx >= ring)
        nx = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 0 : ring - 1;
    return nx;
}

/* ps[0..n-1] = the spans a slot's path visits from `span_raw` on. With the
 * knob off (or a traffic slot) this is the old modulo walk, bit for bit. */
static void smart_build_path(int slot, int span_raw, int span_count, int n, int *ps)
{
    int i;
    if (n < 1) return;
    ps[0] = ((span_raw % span_count) + span_count) % span_count;
    if (ai_corr_slot_on(slot)) {
        for (i = 1; i < n; i++) ps[i] = ai_path_next(slot, ps[i - 1]);
    } else if (s_corr_on && slot >= g_traffic_slot_base) {
        /* traffic on a generated track: it has no committed fork to follow, but a
         * corridor's last span links on to the main road instead of running into the
         * next corridor (the same walk smart_sense always did for traffic). */
        for (i = 1; i < n; i++) {
            int nx = td5_track_traffic_next_span(ps[i - 1], 0, 1, NULL);
            ps[i] = (nx >= 0 && nx < span_count) ? nx : ((ps[i - 1] + 1) % span_count);
        }
    } else {
        for (i = 1; i < n; i++)
            ps[i] = (((span_raw + i) % span_count) + span_count) % span_count;
    }
}

#define SMART_PATH_MAX 48

/* [R1016 K] LATERAL CONTINUITY AT A JUNCTION SPAN. The aim point is `left + route_byte *
 * (right - left) + bias`, with the byte and the bias in the frame of the CURRENT road. Where
 * the target span is a fork / rejoin span (type 8 / 11) of another width, that frame moves:
 * a car in the 2-lane main half aiming at the 4-lane rejoin span put its aim at 0.625 of
 * 14 m, i.e. across the gore, and hit the wall (the validation harness: 6 hard hits at the
 * main span before every plaza exit, 0 with the forks off). Express the same lateral
 * position of the current frame in the target span: rb' = (rb * Wc - Lt) / (Rt - Lt),
 * with Lt / Rt the target's rails measured in the current frame. Only for a junction
 * target with a different lane count, so every other aim is untouched. */
static int ai_corr_aim_rb(int slot, int raw, int target_span, int rb)
{
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    int lcx, lcz, rcx, rcz, ltx, ltz, rtx, rtz, tt;
    double ex, ez, wc, lt, rt, wt;
    if (!ai_corr_slot_on(slot) || !strips || raw < 0 || target_span < 0 ||
        raw >= td5_track_get_span_count() || target_span >= td5_track_get_span_count() || raw == target_span)
        return rb;
    tt = strips[(size_t)target_span * 0x18];
    if (tt != 8 && tt != 11) return rb;
    if (td5_track_get_span_lane_count(raw) == td5_track_get_span_lane_count(target_span)) return rb;
    if (!td5_track_get_span_route_frame(raw, &lcx, &lcz, &rcx, &rcz) ||
        !td5_track_get_span_route_frame(target_span, &ltx, &ltz, &rtx, &rtz)) return rb;
    ex = (double)(rcx - lcx); ez = (double)(rcz - lcz);
    wc = sqrt(ex * ex + ez * ez);
    if (wc < 1.0) return rb;
    ex /= wc; ez /= wc;
    lt = ((double)(ltx - lcx)) * ex + ((double)(ltz - lcz)) * ez;
    rt = ((double)(rtx - lcx)) * ex + ((double)(rtz - lcz)) * ez;
    wt = rt - lt;
    if (wt < 1.0) return rb;
    /* the two roads must share an edge, or there is no continuity to keep */
    if (fabs(lt) > 0.3 * wc && fabs(rt - wc) > 0.3 * wc) return rb;
    {
        double v = ((double)rb / 256.0 * wc - lt) / wt * 256.0;
        if (v < -128.0) v = -128.0;
        if (v > 384.0) v = 384.0;
        return (int)v;
    }
}

/* [round F FD item 1] AIM PAST A CORRIDOR'S END. While the car is still on a fork corridor, the aim point a few spans
 * ahead lands on the rejoin span R and the spans after it, and takes THEIR route byte across the full merged road. On a
 * LEFT corridor (it feeds R's low lanes) byte 160 = 0.625 of R lies 2-3 lanes to the right, across a gore that has not
 * closed yet: measured seed 99991 fork 469 (every car forced in, no traffic), the aim swings 33 degrees right in one
 * span (bearing 89 -> 59), the car turns into the corridor's gore-side rail (581 inner-rail hits against 0 on the
 * same fork built on the right) and stalls in the corridor's last three spans; CLASSIC too, since this is the shared
 * aim. ai_corr_aim_rb above does not catch it: the corridor is not yet edge to edge with R there. Here, for a target
 * span R .. R+6 seen from a corridor span, the aim keeps the car's corridor lane: the point at the same fraction of
 * the corridor's EXIT row (its last span's far row), projected onto the target span's rails. Geometric, so a right
 * corridor (which feeds R's high lanes, the aim already close) gets the same rule. TD5RE_AI_CORR_EXIT_AIM: 1 both
 * sides (default), 2 left corridors only, 0 off. Generated tracks with corridors, every AI model (racer slots). */
static int ai_corr_exit_rb(int slot, int raw, int target_span, int rb)
{
    int last = -1, rj = -1, elx, elz, erx, erz, ltx, ltz, rtx, rtz, d;
    double ex, ez, ew, px, pz, tx, tz, tw, v;
    if (s_corr_exit_aim <= 0 || slot < 0 || slot >= g_traffic_slot_base || raw < 0 || target_span < 0) return rb;
    if (!td5_track_corridor_side(raw) || td5_track_corridor_side(target_span)) return rb;
    if (s_corr_exit_aim == 2 && td5_track_corridor_side(raw) != 1) return rb;
    if (!td5_track_corridor_exit(raw, &last, &rj, &elx, &elz, &erx, &erz) || rj < 0) return rb;
    d = target_span - rj;
    if (d < 0 || d > 6) return rb;
    if (!td5_track_get_span_route_frame(target_span, &ltx, &ltz, &rtx, &rtz)) return rb;
    ex = (double)(erx - elx); ez = (double)(erz - elz);
    ew = sqrt(ex * ex + ez * ez);
    tx = (double)(rtx - ltx); tz = (double)(rtz - ltz);
    tw = sqrt(tx * tx + tz * tz);
    if (ew < 1.0 || tw < 1.0) return rb;
    px = (double)elx + ex * ((double)rb / 256.0);               /* the car's lane line at the corridor exit */
    pz = (double)elz + ez * ((double)rb / 256.0);
    v = (((px - (double)ltx) * tx + (pz - (double)ltz) * tz) / tw) / tw * 256.0;
    if (v < -128.0) v = -128.0;
    if (v > 384.0) v = 384.0;
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && s_corr_exit_logged[slot] != (int16_t)last) {
        s_corr_exit_logged[slot] = (int16_t)last;
        TD5_LOG_I(LOG_TAG, "corr_exit_aim: slot=%d corridor end %d (%s) -> R=%d: target %d byte %d -> %d",
                  slot, last, td5_track_corridor_side(raw) == 1 ? "LEFT" : "right", rj, target_span, rb, (int)v);
    }
    return (int)v;
}

/* [ROUND 1029 W item G] THE SAME CONTINUITY ONE SPAN FURTHER: AN AIM PAST THE FORK SPAN.
 * Avenida 13's fork (route B9839962, F=790) took 11 hard hits over 6 seeds, all at the mouth (raw 789..790), on
 * BOTH arms, against 0 with the forks off. Every hit is the same picture: the car sits in its half of the 4-lane
 * fork window at |lat| 0.5 (where the lane brain wants it, cu 0.19 / 0.80), then three spans before F the steering
 * yanks it OUTWARD (steer +-50000, 18-20 degrees of slip) into the outer rail at |lat| 0.8. The aim at raw 787 is
 * span 791 (main) or 1550 (corridor): 2-lane spans PAST the fork span, so ai_corr_aim_rb above (a type 8 / 11
 * target only) does not apply, and the aim is `rb(791) + bias` with the bias computed against the 4-lane route
 * line: u_base 0.625 of 6000 (lat -750) there, 0.375 of the 3000-wide main span (lat +1875) at 791, so the same
 * bias puts the aim ~2600 units further out, behind the wall. Here the aim is the lane brain's own target instead:
 * fraction cu of the span it was computed on (s_aim_ref), re-expressed on the target span's rails (same projection
 * as above), bias 0, kept 8% inside the target's rails. Only when the target lies beyond a fork span (type 8) from
 * that reference, or on a corridor while the reference is on the ring, and the two lane counts differ: every other
 * aim is untouched. Generated tracks (ai_corr_slot_on). TD5RE_AI_FORK_AIM_FRAME=0 restores the old aim. */
static int ai_fork_aim_frame(int slot, int raw, int target_span, int *rb, int32_t *bias)
{
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    const int span_count = td5_track_get_span_count();
    const int ring = td5_track_get_ring_length();
    int ref, crossed = 0, k, s;
    int lrx, lrz, rrx, rrz, ltx, ltz, rtx, rtz;
    double ex, ez, wr, lt, rt, wt, cu, u;
    if (!s_fork_aim || !ai_corr_slot_on(slot) || !strips || slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    ref = s_aim_ref[slot];
    if (ref < 0 || ref >= ring || raw < 0 || raw >= ring || target_span < 0 || target_span >= span_count) return 0;
    if (target_span == ref) return 0;
    k = ref - raw; if (k < 0) k += ring;
    if (k > 4) return 0;                                   /* a stale reference: the lane brain did not run this tick */
    if (td5_track_get_span_lane_count(ref) == td5_track_get_span_lane_count(target_span)) return 0;
    if (target_span >= ring) {
        crossed = 1;                                       /* ring -> corridor */
    } else {
        for (s = ref, k = 0; s != target_span && k < 10; k++) {
            if (strips[(size_t)s * 0x18] == 8) { crossed = 1; break; }
            if (++s >= ring) s = 0;
        }
    }
    if (!crossed) return 0;
    cu = g_smart_lane_u[slot];
    if (!(cu >= 0.0 && cu <= 1.0)) return 0;
    if (!td5_track_get_span_route_frame(ref, &lrx, &lrz, &rrx, &rrz) ||
        !td5_track_get_span_route_frame(target_span, &ltx, &ltz, &rtx, &rtz)) return 0;
    ex = (double)(rrx - lrx); ez = (double)(rrz - lrz);
    wr = sqrt(ex * ex + ez * ez);
    if (wr < 1.0) return 0;
    ex /= wr; ez /= wr;
    lt = ((double)(ltx - lrx)) * ex + ((double)(ltz - lrz)) * ez;
    rt = ((double)(rtx - lrx)) * ex + ((double)(rtz - lrz)) * ez;
    wt = rt - lt;
    if (wt < 1.0) return 0;
    u = (cu * wr - lt) / wt;
    if (u < 0.08) u = 0.08;
    if (u > 0.92) u = 0.92;
    *rb = (int)(u * 256.0);
    *bias = 0;
    return 1;
}


/* ===== SECTION: Smart Opponent AI (smart_*) sensing, branch/lane/speed ===== */

/* Mid-point (track units) of a span's left/right rail. */
static int smart_span_mid(int span, int span_count, double *mx, double *mz) {
    int lx, lz, rx, rz;
    int s = span % span_count; if (s < 0) s += span_count;
    if (!td5_track_get_span_route_frame(s, &lx, &lz, &rx, &rz)) return 0;
    *mx = 0.5 * ((double)lx + (double)rx);
    *mz = 0.5 * ((double)lz + (double)rz);
    return 1;
}

/* Unit forward direction + span length from mid(span)->mid(span+1). */
static int smart_forward_dir(int span, int span_count,
                             double *fx, double *fz, double *len) {
    double ax, az, bx, bz;
    if (!smart_span_mid(span,     span_count, &ax, &az)) return 0;
    if (!smart_span_mid(span + 1, span_count, &bx, &bz)) return 0;
    double dx = bx - ax, dz = bz - az;
    double d = sqrt(dx * dx + dz * dz);
    if (d < 1.0) return 0;
    *fx = dx / d; *fz = dz / d; *len = d;
    return 1;
}

/* [R1016 K] Same, for an explicit (span, next span) pair on the car's path. For an
 * ordinary step this is exactly smart_forward_dir; at a corridor end or a fork the
 * "next" is the span the car really drives into. */
static int smart_forward_dir_p(int span, int next, int span_count,
                               double *fx, double *fz, double *len) {
    double ax, az, bx, bz;
    if (!smart_span_mid(span, span_count, &ax, &az)) return 0;
    if (!smart_span_mid(next, span_count, &bx, &bz)) return 0;
    double dx = bx - ax, dz = bz - az;
    double d = sqrt(dx * dx + dz * dz);
    if (d < 1.0) return 0;
    *fx = dx / d; *fz = dz / d; *len = d;
    return 1;
}

/* Ray O + t*Dir (Dir unit, t in [0,maxd]) vs segment A->B. Returns t, or -1. */
static double smart_ray_seg(double ox, double oz, double dx, double dz, double maxd,
                            double ax, double az, double bx, double bz) {
    double ex = bx - ax, ez = bz - az;
    double det = ex * dz - dx * ez;           /* [[Dx,-Ex],[Dz,-Ez]] determinant */
    if (det > -1e-9 && det < 1e-9) return -1.0; /* parallel */
    double wx = ax - ox, wz = az - oz;
    double t = (-wx * ez + ex * wz) / det;    /* distance along the ray   */
    double s = (dx * wz - dz * wx) / det;     /* parameter along segment  */
    if (t < 0.0 || t > maxd) return -1.0;
    if (s < 0.0 || s > 1.0)  return -1.0;
    return t;
}

/* Ray vs circle (car obstacle). Returns nearest forward t, or -1. */
static double smart_ray_circle(double ox, double oz, double dx, double dz, double maxd,
                               double cx, double cz, double r) {
    double fx = ox - cx, fz = oz - cz;
    double b = fx * dx + fz * dz;             /* D is unit => a == 1       */
    double c = fx * fx + fz * fz - r * r;
    double disc = b * b - c;
    if (disc < 0.0) return -1.0;
    double sq = sqrt(disc);
    double t = -b - sq;
    if (t < 0.0) t = -b + sq;                 /* origin inside the circle  */
    if (t < 0.0 || t > maxd) return -1.0;
    return t;
}

/* Curvature scan + outside-in-outside racing line + slow-in speed cap. */
 void smart_corner_eval(int slot, int span_raw, int span_count,
                              double u_base, float skill, SmartCorner *out) {
    out->turn_dir = 0; out->sharpness = 0.0; out->apex_d = 0;
    out->u_line = u_base; out->speed_cap = 1.0;
    (void)slot;
    if (span_count <= 0) return;

    int D = 4 + (int)(skill * 8.0f);          /* look 4..12 spans ahead */
    int best_turn = 0, apex_d = 0;
    int ps[SMART_PATH_MAX];                   /* [R1016 K] the spans the car will drive */
    if (D + SMART_CORNER_WIN + 2 > SMART_PATH_MAX) D = SMART_PATH_MAX - SMART_CORNER_WIN - 2;
    smart_build_path(slot, span_raw, span_count, D + SMART_CORNER_WIN + 2, ps);
    for (int d = 0; d <= D; d++) {
        int s0 = ps[d];
        int s1 = ps[d + SMART_CORNER_WIN];
        int turn = smart_ang_signed(td5_track_get_primary_route_heading(s1)
                                    - td5_track_get_primary_route_heading(s0));
        int at = turn < 0 ? -turn : turn;
        int ab = best_turn < 0 ? -best_turn : best_turn;
        if (at > ab) { best_turn = turn; apex_d = d; }
    }
    int mag = best_turn < 0 ? -best_turn : best_turn;
    double sharp = (double)mag / (double)SMART_CORNER_SHARP;
    if (sharp > 1.0) sharp = 1.0;
    out->sharpness = sharp;
    out->apex_d    = apex_d;

    /* Slow-in cap: tighter bend -> lower cap; higher skill carries more speed
     * (brakes later, loses less). Floor keeps cars from crawling. Computed even
     * when the racing-line geometry is unusable, so braking is independent of it. */
    double max_loss = 0.50 - (double)skill * 0.22;   /* ~0.47 (rookie) .. 0.29 (ace) */
    double cap = 1.0 - max_loss * sharp;
    if (cap < 0.45) cap = 0.45;
    out->speed_cap = cap;

    if (sharp <= 0.02) return;                /* effectively straight -> no line shift */

    /* Find the INSIDE of the bend GEOMETRICALLY (no heading-sign convention
     * guess): the forward direction rotates toward the inside as the car rounds
     * the corner, so (F_apex - F_here) points into the turn. Dotting that against
     * the +u (left->right) rail axis tells whether the inside is the +u or -u
     * side. This is self-correcting regardless of coordinate handedness; the wall
     * rays are a further backstop. */
    double f0x, f0z, l0, f1x, f1z, l1, ex, ez, w, slx, slz;
    int inside_sign = 0;
    if (smart_forward_dir_p(ps[0], ps[1], span_count, &f0x, &f0z, &l0) &&
        smart_forward_dir_p(ps[apex_d], ps[apex_d + 1], span_count, &f1x, &f1z, &l1) &&
        smart_span_frame(ps[0], &slx, &slz, &ex, &ez, &w)) {
        double cx = f1x - f0x, cz = f1z - f0z;       /* centripetal-ish vector */
        double dot = cx * ex + cz * ez;              /* >0 -> inside is +u side */
        inside_sign = (dot > 0.0) ? 1 : -1;
    }
    out->turn_dir = inside_sign;                     /* +1 = inside on the +u side */
    if (inside_sign == 0) return;

    double appro = (D > 0) ? (1.0 - (double)apex_d / (double)D) : 0.0; /* 0 far..1 near apex */
    if (appro < 0.0) appro = 0.0;
    if (appro > 1.0) appro = 1.0;
    double inside  = (double)inside_sign;        /* apex side  */
    double outside = (double)(-inside_sign);     /* entry/exit side */
    const double ENTRY = 0.30, APEX = 0.34;
    double off = (outside * ENTRY * (1.0 - appro) + inside * APEX * appro) * sharp;
    double u = u_base + off;
    if (u < SMART_RAY_MARGIN)       u = SMART_RAY_MARGIN;
    if (u > 1.0 - SMART_RAY_MARGIN) u = 1.0 - SMART_RAY_MARGIN;
    out->u_line = u;
}

/* Cast the ray fan and reduce it to steering + speed signals for one actor. */
 void smart_sense(int slot, int span_raw, int span_count,
                        float skill, SmartSense *out) {
    out->avoid_u = 0.0; out->danger = 0; out->car_ahead = -1;
    out->front_clear = 1e9; out->wall_imminent = 0; out->span_len = 0.0;
    if (span_count <= 0) return;

    char *self = actor_ptr(slot);
    if (!self) return;
    double ox = (double)(ACTOR_I32(self, ACTOR_WORLD_POS_X) >> 8);
    double oz = (double)(ACTOR_I32(self, ACTOR_WORLD_POS_Z) >> 8);

    double fx, fz, span_len;
    int ps[SMART_PATH_MAX];                   /* [R1016 K] path of a corridor-aware racer */
    const int pathmode = ai_corr_slot_on(slot);
    if (pathmode) smart_build_path(slot, span_raw, span_count, SMART_RAY_SPANS + 2, ps);
    if (pathmode ? !smart_forward_dir_p(ps[0], ps[1], span_count, &fx, &fz, &span_len)
                 : !smart_forward_dir(span_raw, span_count, &fx, &fz, &span_len)) return;
    out->span_len = span_len;

    /* +u (right-rail) lateral axis at the current span. */
    double slx, slz, sex, sez, swidth;
    if (!smart_span_frame(((span_raw % span_count) + span_count) % span_count,
                          &slx, &slz, &sex, &sez, &swidth)) return;

    /* Build the rail polylines once. */
    double Lx[SMART_RAY_SPANS + 2], Lz[SMART_RAY_SPANS + 2];
    double Rx[SMART_RAY_SPANS + 2], Rz[SMART_RAY_SPANS + 2];
    int npts = 0;
    /* [CORRIDOR RAY WALK 2026-10-04] step span-by-span (see smart_ray_step) so a
     * corridor end follows its rejoin link instead of running into the next
     * corridor's unrelated geometry. */
    int s = ((span_raw % span_count) + span_count) % span_count;
    for (int d = 0; d <= SMART_RAY_SPANS; d++) {
        int lx, lz, rx, rz;
        if (pathmode) s = ps[d];
        if (!td5_track_get_span_route_frame(s, &lx, &lz, &rx, &rz)) break;
        Lx[npts] = lx; Lz[npts] = lz; Rx[npts] = rx; Rz[npts] = rz; npts++;
        if (!pathmode) s = smart_ray_step(s, span_count);
    }
    if (npts < 2) return;

    /* Gather nearby cars (world pos) within the ray span window. */
    double Cx[TD5_MAX_TOTAL_ACTORS], Cz[TD5_MAX_TOTAL_ACTORS];
    int    Cslot[TD5_MAX_TOTAL_ACTORS], ncar = 0;
    int lanes = td5_track_get_span_lane_count(((span_raw % span_count) + span_count) % span_count);
    if (lanes < 1) lanes = 1;
    double car_r = 0.35 * swidth / (double)lanes;
    if (car_r < 40.0)  car_r = 40.0;
    if (car_r > 220.0) car_r = 220.0;
    int n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (int i = 0; i < n && ncar < TD5_MAX_TOTAL_ACTORS; i++) {
        if (i == slot) continue;
        /* [PER-VIEWPORT TRAFFIC] ignore cars from OTHER viewports' partitions: a
         * car must not see/dodge its cross-partition twin (same position) nor a
         * player who can't see it — that both desynced the sets and showed traffic
         * "dodging nothing". Within a partition the cars are identical, so the
         * avoidance is identical and the partitions stay in lockstep. */
        if (td5_ai_traffic_pair_blocked(slot, i)) continue;
        if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
        char *a = actor_ptr(i);
        if (!a) continue;
        int gap = smart_span_gap(span_raw, (int)ACTOR_I16(a, ACTOR_SPAN_RAW), span_count);
        if (gap < -1 || gap > SMART_RAY_SPANS) continue;
        Cx[ncar]    = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_X) >> 8);
        Cz[ncar]    = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_Z) >> 8);
        Cslot[ncar] = i;
        ncar++;
    }

    double maxd = span_len * (double)SMART_RAY_SPANS;
    if (maxd < 400.0) maxd = 400.0;

    double open_hi = 0.0, open_lo = 0.0;   /* clearance weighted toward +u / -u */
    double fwd_min = maxd; int fwd_is_car = 0, fwd_slot = -1;
    double step = (SMART_RAY_COUNT > 1)
                  ? (2.0 * SMART_RAY_SPREAD / (double)(SMART_RAY_COUNT - 1)) : 0.0;

    for (int r = 0; r < SMART_RAY_COUNT; r++) {
        double ang = -SMART_RAY_SPREAD + step * (double)r;
        double ca = cos(ang), sa = sin(ang);
        double dx = fx * ca - fz * sa;
        double dz = fx * sa + fz * ca;

        double best = maxd; int is_car = 0; int hit_slot = -1;
        for (int i = 0; i + 1 < npts; i++) {
            double t = smart_ray_seg(ox, oz, dx, dz, best, Lx[i], Lz[i], Lx[i+1], Lz[i+1]);
            if (t >= 0.0 && t < best) { best = t; is_car = 0; hit_slot = -1; }
            t = smart_ray_seg(ox, oz, dx, dz, best, Rx[i], Rz[i], Rx[i+1], Rz[i+1]);
            if (t >= 0.0 && t < best) { best = t; is_car = 0; hit_slot = -1; }
        }
        for (int k = 0; k < ncar; k++) {
            double t = smart_ray_circle(ox, oz, dx, dz, best, Cx[k], Cz[k], car_r);
            if (t >= 0.0 && t < best) { best = t; is_car = 1; hit_slot = Cslot[k]; }
        }

        double lean = dx * sex + dz * sez;        /* >0 leans toward +u (right rail) */
        if (lean > 0.0) open_hi += best * lean;
        else            open_lo += best * (-lean);

        if (lean < SMART_RAY_FWD_LEAN && lean > -SMART_RAY_FWD_LEAN && best < fwd_min) {
            fwd_min = best; fwd_is_car = is_car; fwd_slot = hit_slot;
        }
    }

    out->front_clear = fwd_min;
    /* Steer away from danger toward the more open side. A clear road (large
     * fwd_min) yields ~0 push, so the car holds its racing line. */
    double danger_dist = span_len * 1.8;
    if (danger_dist < 200.0) danger_dist = 200.0;
    if (fwd_min < danger_dist) {
        double strength = (danger_dist - fwd_min) / danger_dist;   /* 0..1 */
        if (strength > 1.0) strength = 1.0;
        double sign = (open_hi >= open_lo) ? 1.0 : -1.0;           /* +1 -> toward +u */
        out->avoid_u = sign * SMART_AVOID_GAIN * strength;
        out->danger  = 1;
    }
    if (fwd_is_car && fwd_min < span_len * 2.5) out->car_ahead = fwd_slot;
    if (!fwd_is_car && fwd_min < span_len * 1.1) out->wall_imminent = 1;
    (void)skill;
}

/* [task#16 2026-06-15] A/B knob for RANDOM AI branch pre-commitment. Default on.
 * TD5RE_AI_BRANCH_RANDOM=0 restores the prior congestion-only "prefer main unless
 * jammed" policy (the AI then rarely takes a fork). Logged once on first read. */
static int td5_ai_branch_random_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_AI_BRANCH_RANDOM");
        TD5_LOG_I(LOG_TAG, "ai_branch_random knob: TD5RE_AI_BRANCH_RANDOM=%d "
                  "(AI pre-picks forks at random %s)", s, s ? "ON" : "OFF");
    }
    return s;
}

/* A branch corridor reachable from this fork is genuinely DRIVABLE: always so on
 * `branch_span` must already be range-checked. (TD6 branches are connected
 * drivable roads, so td5_track_td6_branches_drivable() is always true on a TD6
 * track; the gate is kept for symmetry with native handling.) */
static int td5_ai_branch_takeable(int branch_span, int span_count) {
    if (branch_span < 0 || branch_span >= span_count) return 0;
    if (g_active_td6_level > 0 && !td5_track_td6_branches_drivable()) return 0;
    return 1;
}

/* Strategic branch: scan ahead on the raw strip records for a junction span
 * (type 8 fwd / 11 bwd). At a fork the "branch" route is taken from the HIGH
 * sub-lanes and "main" from the LOW sub-lanes (see td5_track.c junction logic),
 * so we express the preference as a lateral pull (-1 = hug low/main lanes,
 * +1 = hug high/branch lanes) that the lane brain folds into its scoring.
 *
 * [task#16] With TD5RE_AI_BRANCH_RANDOM (default on) the car DECIDES BEFOREHAND:
 * the first time a fork comes into look-ahead range it rolls ONCE and LOCKS the
 * choice (take-branch vs stay-main) for that fork, then commits to it until it
 * is passed. The roll uses the car's PRIVATE per-slot RNG (g_smart_branch_rng,
 * seeded at race init from the replicated race seed) and is advanced ONLY on a
 * sim-tick branch commit — NOT the shared CRT rand(), which is also drawn at
 * render rate (sound/vfx/camera) and so diverges across lockstep peers at
 * different frame rates. Every netplay client and every replay therefore picks
 * the SAME branch (no Date/time/render-rate/local-only state). The result is
 * confident branch-taking instead of the old congestion-only policy that almost
 * always fell back to the main road ("AI avoids branches"). Congestion still
 * tilts the odds — a jammed main road makes the branch more likely — but a clear
 * fork is now a genuine coin-flip, weighted to actually use the branch. */
/* [ROUND 1029 X] SHARED LOOP MOUTHS: decide stay / loop `da` / loop `db` (their departure spans, da < db)
 * for `slot`, once. ONE step of the private branch RNG, exactly as one fork commitment: the take odds are
 * the single-fork rule (45 % threshold, tilted by congestion: main vs the emptier loop), the loop is the
 * emptier one, a tie split by the same roll. The dev force modes divide the field three ways. */
static void smart_loop_pair_decide(int slot, int da, int db, int span_count)
{
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    const int ba = (int)*(const int16_t *)(const void *)(strips + (size_t)da * 0x18 + 8);
    const int bb = (int)*(const int16_t *)(const void *)(strips + (size_t)db * 0x18 + 8);
    const int ta = td5_ai_branch_takeable(ba, span_count), tb = td5_ai_branch_takeable(bb, span_count);
    int cm_ = 0, ca = 0, cb = 0, n = g_active_actor_count, i, pick = -1;
    uint32_t roll;
    int r, thr;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (i = 0; i < n; i++) {
        int psp;
        if (i == slot || !ai_peer_is_present(i)) continue;
        psp = (int)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_RAW);
        if (smart_iabs(psp - (da + 1)) <= 2) cm_++;
        if (ba >= 0 && smart_iabs(psp - ba) <= 2) ca++;
        if (bb >= 0 && smart_iabs(psp - bb) <= 2) cb++;
    }
    roll = smart_branch_rand(slot);
    r = (int)(roll % 100u);
    thr = 45 - (cm_ - (ca < cb ? ca : cb)) * 15;
    if (thr < 15) thr = 15;
    if (thr > 85) thr = 85;
    if ((ta || tb) && r >= thr) {
        if (ta && tb) pick = (ca < cb) ? da : (cb < ca) ? db : (((roll / 100u) & 1u) ? db : da);
        else pick = ta ? da : db;
    }
#ifndef TD5RE_RELEASE
    {   /* the same dev pins as td5_ai_smart_branch (TD5RE_AI_BRANCH_FORCE_P0 / _MODE), three ways */
        const int fp0 = td5_env_int("TD5RE_AI_BRANCH_FORCE_P0", -1, -1, 1);
        const int fmode = td5_env_int("TD5RE_AI_BRANCH_FORCE_MODE", 0, 0, 3);
        const uint32_t ph = smart_hash_u32(td5_game_get_race_seed() + (uint32_t)da * 2246822519u) >> 7;
        if (slot == 0 && fp0 >= 0) pick = fp0 ? (((roll / 100u) & 1u) ? db : da) : -1;
        if (fmode == 1) { const uint32_t w = ((uint32_t)slot + ph) % 3u; pick = (w == 0) ? -1 : (w == 1) ? da : db; }
        else if (fmode == 2) pick = (((uint32_t)slot + ph) & 1u) ? db : da;
        else if (fmode == 3) pick = -1;
        if (pick == da && !ta) pick = -1;
        if (pick == db && !tb) pick = -1;
    }
#endif
    g_smart_loop_pair_key[slot] = (int16_t)da;
    g_smart_loop_pair_pick[slot] = (int16_t)pick;
    TD5_LOG_I(LOG_TAG, "ai_branch_commit: slot=%d fork=%d type=8 take=%d r=%d thr=%d main_c=%d branch_c=%d/%d "
              "SHARED MOUTH pair %d/%d pick=%d", slot, pick >= 0 ? pick : da, pick >= 0 ? 1 : 0, r, thr, cm_, ca, cb, da, db, pick);
}

static void td5_ai_smart_branch(int slot) {
    g_smart_branch_pull[slot] = 0.0;
    g_smart_branch_umax[slot] = 1.0; g_smart_branch_umin[slot] = 0.0;
    const int gate_track = ha_gate_track();                 /* [round H HA step 2] */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) g_gate_fork[slot] = -1;
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    int span_count = td5_track_get_span_count();
    if (!strips || span_count <= 0) {
        if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)
            g_smart_branch_commit_span[slot] = -1;
        return;
    }
    char *actor = actor_ptr(slot);
    int span = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    if (span < 0 || span >= span_count) {
        if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)
            g_smart_branch_commit_span[slot] = -1;
        return;
    }

    float skill = td5_ai_smart_skill(slot);
    /* [branch-lookahead 2026-06-23] Decide a few more spans in advance. The fork
     * is COMMITTED the first tick it enters this range, and the lateral pull
     * (front-loaded below) starts sliding the car toward the chosen arm from that
     * tick — so a wider window = earlier, surer branch entry. Raised the floor
     * 5->7 so even low-skill / fast cars have runway to reach the outer sub-lanes
     * before the at-crossing route test (td5_track.c cases 8/11). */
    int look = 7 + (int)(skill * 8.0f); /* 7..15 spans — react early enough to lane-change before the fork */
    /* [round F FD item 1] A LEFT fork is seen twice as far ahead. The field rides right of centre (route byte 160,
     * u 0.62): taking a right corridor means moving out to the 0.86 anchor (+0.24 of the road), taking a LEFT one
     * means crossing to 0.14 (-0.48), twice the distance in the same 7..15-span ramp. Measured (seed 1035, left fork
     * 467): the crossing became a swerve, 64 degrees of heading in 9 spans at 350 u/tick, and the car spun in the
     * corridor's first spans. Right forks keep `look`. TD5RE_AI_LEFT_FORK_EARLY=0 = the old single horizon. */
    const int look_base = look;
    int look_scan = (s_left_fork_early > 0 && !g_td5.reverse_direction) ? look * 2 : look;

    /* [R1016 K] A corridor-aware racer keeps its pull ON the fork span too
     * (d = 0): scanning from d = 1 dropped the pull on the very span whose
     * crossing decides the corridor, so the lane brain let go of the anchor in
     * the last ticks before the mouth (measured, round 1013 F2b). */
    /* [R1016 K] ...and it walks the car's PATH, not span_raw + d: a car on a
     * corridor sees the fork that follows its rejoin (the round-1015 plaza fork
     * begins one span after Diagonal 73's corridor ends and was never seen in
     * time), and the REJOIN span of the car's own travel direction (type 11 going
     * forward, type 8 going backward) is a merge, not a decision to roll for. */
    const int cm = ai_corr_slot_on(slot);
    const int pair_on = cm && td5_track_loop_has_shared();     /* [1029 X] shared loop mouths on this track */
    int ps_scan[SMART_PATH_MAX];
    if (cm) {
        if (look > SMART_PATH_MAX - 1) look = SMART_PATH_MAX - 1;
        if (look_scan > SMART_PATH_MAX - 1) look_scan = SMART_PATH_MAX - 1;
        smart_build_path(slot, span, span_count, look_scan + 1, ps_scan);
    }
    /* [round H HA step 2] the commitment holds ON a split fork's own span (see the FORK GATE note) */
    const int gate_d0 = gate_track && s_gate_d0 && !cm && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
                        strips[(size_t)span * 0x18] == 8 && g_smart_branch_commit_span[slot] == (int16_t)span &&
                        td5_track_fork_split(span, NULL, NULL);
    for (int d = (cm || gate_d0) ? 0 : 1; d <= look_scan; d++) {
        int s = span + d;
        if (cm) s = ps_scan[d];
        if (cm && d == 0) {   /* [ROUND 1018 L] inside a block loop's departure mouth: the fork is still D */
            int dep = -1;
            if (span < td5_track_get_ring_length()) {
                if (pair_on) {   /* [1029 X] two mouths may cover the span: the loop this car took, else either (it stays) */
                    const int pref_d = (g_smart_loop_pair_key[slot] >= 0 && g_smart_loop_pair_pick[slot] >= 0)
                                       ? g_smart_loop_pair_pick[slot] : g_smart_branch_commit_span[slot];
                    dep = td5_track_loop_in_mouth_pref(span, pref_d);
                } else {
                    dep = td5_track_loop_in_mouth(span);
                }
                if (dep >= 0) s = dep;
            }
        }
        if (s >= span_count) s -= span_count;
        if (s < 0) continue;
        uint8_t stype = strips[(size_t)s * 0x18];
        if (cm) {
            if (stype != (g_td5.reverse_direction ? 11 : 8)) continue;
        } else if (stype != 8 && stype != 11) {
            continue;
        }
        if (gate_track && s_gate_r11 && stype == 11) continue;   /* [round H HA step 2] a rejoin for a car driving forward: no decision */
        /* [round F FD] past the normal horizon only a LEFT fork counts (see look_scan) */
        if (d > look_base && !(stype == 8 && td5_track_fork_is_left(s))) continue;
        /* [ROUND 1029 X] a loop whose departure mouth is SHARED with a loop on the other side: decide the pair as
         * one three-way choice (once), then this scan stands on the loop the car takes. A cop on a chase keeps
         * its own per-fork rule below. */
        int pair_take = -1, pair_fork = -1;
        if (pair_on && cm && !g_td5.reverse_direction && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
            !(g_cop_is_cop[slot] && g_cop_phase[slot] == COP_CHASING)) {
            int mate = td5_track_loop_mate_dep(s);
            if (mate < 0) {   /* a loop paired with a real fork close to its mouth: s is the loop's D or the fork's F */
                if ((mate = td5_track_loop_fork_mate(s)) >= 0) pair_fork = mate;
                else if ((mate = td5_track_fork_loop_mate(s)) >= 0) pair_fork = s;
            }
            if (mate >= 0 && mate < span_count) {
                const int key = s < mate ? s : mate;
                if (g_smart_loop_pair_key[slot] != (int16_t)key)
                    smart_loop_pair_decide(slot, key, key == s ? mate : s, span_count);
                if (g_smart_loop_pair_pick[slot] == (int16_t)mate) s = mate;   /* stand on the loop it takes */
                stype = strips[(size_t)s * 0x18];
                pair_take = (g_smart_loop_pair_pick[slot] == (int16_t)s) ? 1 : 0;
            }
        }

        int main_span = (stype == 8) ? (s + 1) : (s - 1);
        if (main_span >= span_count) main_span -= span_count;
        if (main_span < 0) main_span += span_count;
        int branch_span = (stype == 8)
            ? (int)*(const int16_t *)(const void *)(strips + (size_t)s * 0x18 + 8)
            : (int)*(const int16_t *)(const void *)(strips + (size_t)s * 0x18 + 10);
        int takeable = td5_ai_branch_takeable(branch_span, span_count);

        int cong_main = 0, cong_branch = 0;
        int n = g_active_actor_count;
        if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
        for (int i = 0; i < n; i++) {
            if (i == slot) continue;
            if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
            int psp = (int)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_RAW);
            if (smart_iabs(psp - main_span) <= 2) cong_main++;
            if (branch_span >= 0 && branch_span < span_count &&
                smart_iabs(psp - branch_span) <= 2) cong_branch++;
        }

        double pref;
        if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)       /* [1019 V] which side the corridor of THIS fork lies on */
            g_smart_branch_left[slot] = (int8_t)((stype == 8 && (td5_track_fork_is_left(s) || td5_track_loop_side(s))) ? 1 : 0);
        if (pair_take >= 0) {
            /* [1029 X] the shared-mouth decision is already made (smart_loop_pair_decide): a car that takes a
             * loop leans to that loop's side, a car that stays holds the middle (a street opens on both sides) */
            g_smart_branch_commit_span[slot] = (int16_t)s;
            g_smart_branch_commit_take[slot] = (int8_t)pair_take;
            /* stay: the middle of the road between two loop mouths, or the middle of the MAIN half at a loop + real fork
             * (the fork's lane rule sends the corridor half of the widened road into the corridor) */
            if (!pair_take) g_smart_branch_left[slot] = (int8_t)(pair_fork < 0 ? 2 : td5_track_fork_is_left(pair_fork) ? 4 : 3);
            pref = pair_take ? +1.0 : -1.0;
        } else
        if (g_cop_is_cop[slot] && g_cop_phase[slot] == COP_CHASING &&
            g_cop_target[slot] >= 0 && g_cop_target[slot] < TD5_MAX_TOTAL_ACTORS) {
            /* [POLICE rewrite 2026-06-19] Chase branch policy: take whichever
             * side of the fork (main continuation vs branch) is closer IN WORLD
             * UNITS to the chased car. This makes the cop follow the player onto
             * a branch, and when the player is already past the fork it picks
             * the side that minimizes the unit gap — exactly the requested
             * "choose the branch the player is in / the closest-in-units branch".
             * Deterministic: replicated world positions + track geometry, no RNG. */
            int take = 0;
            if (takeable && branch_span >= 0 && branch_span < span_count) {
                char *cop_tgt = actor_ptr(g_cop_target[slot]);
                int64_t tx = (int64_t)(ACTOR_I32(cop_tgt, ACTOR_WORLD_POS_X) >> 8);
                int64_t tz = (int64_t)(ACTOR_I32(cop_tgt, ACTOR_WORLD_POS_Z) >> 8);
                int blx, blz, brx, brz, mlx, mlz, mrx, mrz;
                if (td5_track_get_span_route_frame(branch_span, &blx, &blz, &brx, &brz) &&
                    td5_track_get_span_route_frame(main_span,   &mlx, &mlz, &mrx, &mrz)) {
                    int64_t bcx = ((int64_t)blx + brx) / 2, bcz = ((int64_t)blz + brz) / 2;
                    int64_t mcx = ((int64_t)mlx + mrx) / 2, mcz = ((int64_t)mlz + mrz) / 2;
                    int64_t db = (bcx - tx) * (bcx - tx) + (bcz - tz) * (bcz - tz);
                    int64_t dm = (mcx - tx) * (mcx - tx) + (mcz - tz) * (mcz - tz);
                    take = (db < dm) ? 1 : 0;
                }
            }
            if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
                g_smart_branch_commit_span[slot] = (int16_t)s;
                g_smart_branch_commit_take[slot] = (int8_t)take;
            }
            pref = take ? +1.0 : -1.0;
        } else if (td5_ai_branch_random_enabled()) {
            /* [task#16] RANDOM PRE-COMMITMENT. Decide once per fork and lock it.
             * The walker routes onto the branch from the HIGH sub-lanes, so a
             * "take" commitment must be made early (while still spans away) for
             * the lane brain to slide the car across in time — hence the decision
             * is taken on the FIRST tick the fork enters range and held. */
            int take;
            if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
                g_smart_branch_commit_span[slot] == (int16_t)s) {
                take = g_smart_branch_commit_take[slot];   /* already locked */
            } else if (!takeable) {
                take = 0;                                  /* branch unusable → main */
                if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
                    g_smart_branch_commit_span[slot] = (int16_t)s;
                    g_smart_branch_commit_take[slot] = 0;
                }
            } else {
                /* Roll the dice with the car's PRIVATE per-slot RNG (seeded at
                 * race init from the replicated race seed; see g_smart_branch_rng).
                 * Base ~55% chance to TAKE a clear, valid branch so forks are
                 * genuinely used; shift the odds by congestion (jammed main → up to
                 * ~85% take; jammed branch → down to ~30%). EXACTLY ONE LCG step
                 * per fork commitment (not per tick — the `== s` branch above short-
                 * circuits re-rolls once committed), so the stream advances only on
                 * sim-tick branch-commit EVENTS.
                 *
                 * Netplay determinism: this stream is derived ONLY from replicated
                 * sim state (race seed + slot index + the sequence of commit events)
                 * and is NEVER the shared CRT rand(), whose sequence is also drawn at
                 * render rate (td5_sound engine pitch, td5_vfx particles, td5_camera
                 * trackside timers) and therefore diverges between peers/replays at
                 * different frame rates. Same seed → same branch choices on every
                 * peer and on replay. (Bounds-guarded: slot must index the per-car
                 * RNG array; an out-of-range slot — which also cannot store a commit
                 * — falls back to ~coin-flip without touching the array.) */
                uint32_t roll = (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)
                                    ? smart_branch_rand(slot) : 0x8000u;
                int r = (int)(roll % 100u);         /* 0..99 */
                int take_threshold = 45;            /* >= threshold → TAKE branch */
                int cong_delta = cong_main - cong_branch;
                take_threshold -= cong_delta * 15;  /* main busier → easier to take */
                if (take_threshold < 15)  take_threshold = 15;
                if (take_threshold > 85)  take_threshold = 85;
                take = (r >= take_threshold) ? 1 : 0;
#ifndef TD5RE_RELEASE
                /* [ROUND 1013 F2] DEV ONLY: pin slot 0's fork choice (0 = stay
                 * main, 1 = take the corridor) so a framedump or a trace can be
                 * taken ON a corridor deterministically. Unset = the roll above,
                 * unchanged. Consumes the same RNG step either way. */
                if (slot == 0) {
                    static int s_force = -2;
                    if (s_force == -2) s_force = td5_env_int("TD5RE_AI_BRANCH_FORCE_P0", -1, -1, 1);
                    if (s_force >= 0) take = s_force;
                }
                /* [ROUND 1016 H] DEV ONLY, fork validation harness: pin EVERY car's
                 * choice so each fork gets traffic on both arms. 1 = alternate by
                 * slot parity, phase from (race seed, fork span): half the field
                 * each way at every fork, 2 = everyone takes the corridor, 3 = everyone
                 * stays on the main road. Unset = the roll above. Same RNG step. */
                {
                    static int s_fmode = -2;
                    if (s_fmode == -2) s_fmode = td5_env_int("TD5RE_AI_BRANCH_FORCE_MODE", 0, 0, 3);
                    if (s_fmode == 1) {
                        /* half the field each way at EVERY fork; which half flips with the
                         * race seed and the fork, so the seeds are not the same race */
                        const uint32_t ph = (smart_hash_u32(td5_game_get_race_seed()
                                              + (uint32_t)s * 2246822519u) >> 7) & 1u;
                        /* [ROUND 1020 N] N-way splits: a fork with other forks just before it (overlapping or chained
                         * windows) decides on the next slot bit, so the cars that stayed on the main road at the first
                         * fork (one parity of slots) still divide between "stay" and "take" at the second. A lone fork
                         * keeps the parity rule (ord 0). */
                        int ord = 0;
                        if (td5_env_flag_on("TD5RE_AI_FORCE_SPREAD")) {
                            const int ring_len = td5_track_get_ring_length();
                            for (int q = s - 90; q < s; q++)
                                if (q >= 0 && q < ring_len && strips[(size_t)q * 0x18] == (g_td5.reverse_direction ? 11 : 8)) ord++;
                            if (ord > 2) ord = 2;
                        }
                        /* ord 1 / 2 use a bit pattern that takes exactly 3 of the 6 slots and covers all four (took, took) combinations
                         * with the parity rule of the first fork: slot*3>>1 = 0 1 1 0 0 1, slot*5>>2 = 0 1 0 1 1 0 */
                        const uint32_t sb = (ord == 0) ? (uint32_t)slot : (ord == 1) ? (((uint32_t)slot * 3u) >> 1) : (((uint32_t)slot * 5u) >> 2);
                        take = (int)((sb + ph) & 1u);
                    }
                    else if (s_fmode == 2) take = 1;
                    else if (s_fmode == 3) take = 0;
                }
#endif
                /* [round F FD feature 3] A SHORTCUT fork (the strip's 'SCUT' trailer): TD5RE_AI_SHORTCUT 0 = the AI never
                 * takes one, 1 (default) = the fork roll above decides as at any fork, 2 = every AI car takes it. Same RNG
                 * step whatever the mode, so the stream of later forks does not move. */
                if (td5_track_span_shortcut(s) == 1) {
                    static int s_sc_mode = -2;
                    if (s_sc_mode == -2) s_sc_mode = td5_env_int("TD5RE_AI_SHORTCUT", 1, 0, 2);
                    if (s_sc_mode == 0) take = 0;
                    else if (s_sc_mode == 2) take = 1;
                    TD5_LOG_I(LOG_TAG, "ai_shortcut_commit: slot=%d fork=%d take=%d mode=%d", slot, s, take, s_sc_mode);
                }
                /* [round I ID item 2] FORK REACH. A fork roll the car cannot reach in the road that is left becomes the
                 * side it is on. MEASURED (stall dossier, g1-branch-london-fwd, 3 seeds, corridor mouths 2156 / 2208 /
                 * 2222 / 2322): London's corridors follow each other 5 spans apart (rejoin 563, fork 568). A car that
                 * comes off one corridor is on the high lanes (u 0.70..0.83 of a 16000-unit road), sees the next fork
                 * only then (the scan is raw span + d: nothing is seen from a corridor), rolls "stay", is pulled to
                 * 0.18, crosses 3400 units in 4 spans (64% sideways per unit ahead, 45 degrees to the road at 240 u/t),
                 * is still right of the divider on the fork span, and the walker puts it in the corridor's left lane
                 * heading into the divider wall: 250 u/t to 4. 4 of the 5 mouth stalls of the dossier are this car.
                 * The same test is one part of round H's fork gate (TD5RE_AI_FORK_GATE_FLIP), which was only measured
                 * together with the gate's hold on the target; here it stands alone, with no hold and no room rule.
                 * TD5RE_AI_FORK_REACH: 0 off, 1 TD6 tracks (default), 2 every shipped track;
                 * TD5RE_AI_FORK_REACH_SLOPE: sideways % per unit of road left that a car can still cross (60).
                 * The slope is measured: the crashed cars needed 64..87%, London reverse 727 (the round H pile-up in
                 * the mouth of 2409) 109..135%; at London reverse 785 cars cross at 50..59% and all get in. At 25 and
                 * 45% the rule also turned those away: za-td6-branch-london-rev entries 17 -> 5 over 3 seeds. */
                {
                    static int s_reach = -1, s_reach_slope = 60;
                    if (s_reach < 0) {
                        s_reach = td5_env_int("TD5RE_AI_FORK_REACH", 1, 0, 2);
                        s_reach_slope = td5_env_int("TD5RE_AI_FORK_REACH_SLOPE", 60, 1, 400);
                        TD5_LOG_I(LOG_TAG, "fork reach: TD5RE_AI_FORK_REACH=%d slope %d%%", s_reach, s_reach_slope);
                    }
                    if (stype == 8 && !s_corr_on && (s_reach >= 2 || (s_reach == 1 && g_active_td6_level > 0))) {
                        int gm = 0;
                        double flx, flz, fex, fez, fw;
                        if (td5_track_fork_split(s, &gm, NULL) && smart_span_frame(span, &flx, &flz, &fex, &fez, &fw) && fw > 1.0) {
                            const double e = td5_track_lane_edge_on(span, s, gm);
                            if (e > 0.0 && e < (double)td5_track_row_lanes(span)) {
                                const double ub = td5_track_lane_to_u(span, e), us = smart_actor_u(actor, span), m = 700.0 / fw;
                                const double need = (take ? (ub + m - us) : (us - (ub - m))) * fw;   /* units sideways */
                                const double left = d > 0 ? (double)d * 1300.0 : 400.0;              /* units of road */
                                if (need > (double)s_reach_slope * 0.01 * left) {
                                    TD5_LOG_I(LOG_TAG, "ai_fork_reach: slot=%d fork=%d rolled %s, %d units across with %d spans to go -> %s",
                                              slot, s, take ? "take" : "stay", (int)need, d, take ? "stays" : "takes");
                                    take = !take;
                                }
                            }
                        }
                    }
                }
                /* [round H HA step 2] a roll the car cannot reach flips to the side it is on */
                if (gate_track && s_gate_flip && stype == 8) {
                    int gm = 0;
                    double flx, flz, fex, fez, fw;
                    if (td5_track_fork_split(s, &gm, NULL) && smart_span_frame(span, &flx, &flz, &fex, &fez, &fw)) {
                        const double e = td5_track_lane_edge_on(span, s, gm);
                        if (e > 0.0 && e < (double)td5_track_row_lanes(span)) {
                            const double ub = td5_track_lane_to_u(span, e), us = smart_actor_u(actor, span), m = 700.0 / fw;
                            const double need = (take ? (ub + m - us) : (us - (ub - m))) * fw;   /* units sideways */
                            const double left = d > 0 ? (double)d * 1300.0 : 400.0;              /* units of road */
                            const double other = (take ? (us - (ub - m)) : (ub + m - us)) * fw;  /* to the other side */
                            static int s_gate_slope = -1, s_gate_cap = -1;
                            if (s_gate_slope < 0) {
                                s_gate_slope = td5_env_int("TD5RE_AI_FORK_GATE_SLOPE", 12, 1, 100);   /* % sideways per unit ahead */
                                s_gate_cap   = td5_env_int("TD5RE_AI_FORK_GATE_CAP", 1, 0, 1);
                            }
                            if (need > (double)s_gate_slope * 0.01 * left) {
                                TD5_LOG_I(LOG_TAG, "ai_fork_gate: slot=%d fork=%d rolled %s, %d units across with %d spans to go -> %s",
                                          slot, s, take ? "take" : "stay", (int)need, d, take ? "stays" : "takes");
                                take = !take;
                            } else if (s_gate_cap && other <= (double)s_gate_slope * 0.01 * left) {
                                /* ROOM AT THE MOUTH: a road of N lanes takes N - 1 cars side by side through its mouth.
                                 * Cars already committed to the same side within 6 spans of this one count; one too
                                 * many and this car goes the other way (when it can reach it). London reverse 727 ->
                                 * 2409 (2 lanes, 2750 wide): 4 of 6 cars rolled "take" and jammed in the mouth. */
                                const int side_lanes = take ? (td5_track_row_lanes(span) - (int)e) : (int)e;
                                const int my_acc = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_ACCUM);
                                int same = 0, q;
                                for (q = 0; q < g_traffic_slot_base && q < TD5_MAX_TOTAL_ACTORS; q++) {
                                    int da;
                                    if (q == slot || !ai_peer_is_present(q)) continue;
                                    if (g_smart_branch_commit_span[q] != (int16_t)s || (g_smart_branch_commit_take[q] != 0) != (take != 0)) continue;
                                    da = (int)(int16_t)ACTOR_I16(actor_ptr(q), ACTOR_SPAN_ACCUM) - my_acc;
                                    if (da >= -6 && da <= 6) same++;
                                }
                                if (same >= (side_lanes > 1 ? side_lanes - 1 : 1)) {
                                    TD5_LOG_I(LOG_TAG, "ai_fork_gate: slot=%d fork=%d rolled %s, %d car(s) already going that way into %d lane(s) -> %s",
                                              slot, s, take ? "take" : "stay", same, side_lanes, take ? "stays" : "takes");
                                    take = !take;
                                }
                            }
                        }
                    }
                }
                if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
                    g_smart_branch_commit_span[slot] = (int16_t)s;
                    g_smart_branch_commit_take[slot] = (int8_t)take;
                }
                TD5_LOG_I(LOG_TAG,
                          "ai_branch_commit: slot=%d fork=%d type=%d take=%d "
                          "r=%d thr=%d main_c=%d branch_c=%d branch=%d",
                          slot, s, stype, take, r, take_threshold,
                          cong_main, cong_branch, branch_span);
            }
            pref = take ? +1.0 : -1.0;
        } else {
            /* Legacy congestion-only policy: hold the main through-route unless it
             * is notably more congested than the branch. */
            if (!takeable)
                pref = -1.0;
            else if (cong_main - cong_branch >= 2)
                pref = +1.0;
            else
                pref = -1.0;
        }
        (void)g_smart_branch_pref;

        /* [branch-lookahead 2026-06-23] FRONT-LOADED commitment. The car only
         * routes onto the branch if it is already in the outer sub-lanes when it
         * CROSSES the fork (the at-crossing sub_lane vs lane_count test in
         * td5_track.c cases 8/11, faithful to orig UpdateActorTrackPosition
         * @ 0x004440F0). Sliding there takes several ticks, so the lateral pull
         * must be substantial for the WHOLE approach, not just at the fork.
         *
         * The OLD ramp `1 - (d-1)/look` was ~0 the instant the fork came into
         * range and only peaked AT the fork: the car committed its decision early
         * but didn't START turning until it was on top of the fork, couldn't reach
         * the outer lanes in time, and fell back to the default (right) arm — the
         * reported "couldn't turn on time" symptom, worst on branch-dense TD6
         * tracks. Now: ~0.6 strength the moment the fork is detected, ramping to
         * full at the fork, so the lane brain begins the slide several spans out.
         * The u-space rate limit downstream still keeps the physical move gentle. */
        const int look_eff = (look_scan > look_base && stype == 8 && td5_track_fork_is_left(s)) ? look_scan : look_base;
        double proximity = (double)(look_eff - d + 1) / (double)look_eff; /* ~1/look far -> 1 at fork */
        double strength = 0.6 + 0.4 * proximity;                  /* 0.6 far -> 1.0 at fork */
        if (strength > 1.0) strength = 1.0;
        g_smart_branch_pull[slot] = pref * strength;
        /* [round F FD feature 5] a committed take of a forward fork: within SMART_FORK_BAND_SPANS of the mouth the
         * target stays inside the corridor's lanes, whatever the racing line or a dodge wants. With one oncoming
         * lane (seed 2015, 5 -> 4 + 1) the dodge took a committed racer out of lane 0 two spans before the mouth and
         * every take fell back to the main road. TD5RE_AI_FORK_BAND=0: no band. */
        g_smart_branch_umax[slot] = 1.0; g_smart_branch_umin[slot] = 0.0;
        /* Divided stretches only: on every fork the band stalled a racer on TD6 London reverse (za-td6-branch-london-rev,
         * slot 4 on a branch at raw 2444); a divided fork's race carriageway carries the 'LDIR' forward run. */
        if (pref > 0.0 && stype == 8 && d <= SMART_FORK_BAND_SPANS && branch_span >= 0 && branch_span < span_count &&
            td5_track_span_lane_dir(s + 1) == 0) {
            const int lf = td5_track_get_span_lane_count(s), lb = td5_track_get_span_lane_count(branch_span);
            if (lf > 0 && lb > 0 && lb < lf) {
                const double band = (double)lb / (double)lf, lw = 1.0 / (double)lf;
                if (g_smart_branch_left[slot] == 1) g_smart_branch_umax[slot] = band - 0.3 * lw;
                else if (g_smart_branch_left[slot] == 0) g_smart_branch_umin[slot] = 1.0 - band + 0.3 * lw;
            }
        }
        /* [round H HA step 2] a split fork: the lane brain holds the target to this side of the lane boundary */
        if (gate_track && stype == 8 && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
            int gm = 0;
            if (td5_track_fork_split(s, &gm, NULL)) {
                g_gate_fork[slot] = (int16_t)s;
                g_gate_take[slot] = (int8_t)(pref > 0.0 ? 1 : 0);
                g_gate_main_lanes[slot] = (int8_t)gm;
            }
        }
        if ((g_ai_frame_counter % 60u) == 0u) {
            TD5_LOG_I(LOG_TAG, "smart_branch: slot=%d fork=%d d=%d type=%d "
                      "main=%d(c%d) branch=%d(c%d) takeable=%d pull=%.2f",
                      slot, s, d, stype, main_span, cong_main,
                      branch_span, cong_branch, takeable, g_smart_branch_pull[slot]);
        }
        return;
    }

    /* No fork in range — drop any stale commitment so the next fork rolls afresh. */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        g_smart_branch_commit_span[slot] = -1;
        g_smart_loop_pair_key[slot] = -1;    /* [1029 X] */
    }
}

/* Lane brain: score candidate lanes (surface, occupancy, wall, racing-line,
 * change-cost, fork pull), pick the best, and steer RS_TRACK_OFFSET_BIAS toward
 * it with a skill-scaled rate limit and an occasional low-skill lapse. */
static void td5_ai_smart_lane_bias(int slot) {
    int32_t *rs = route_state(slot);
    char *actor = actor_ptr(slot);
    int span_count = td5_track_get_span_count();
    int span      = (int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
    int span_raw  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);

    /* A branch-road span is an APPENDED detour (span_raw beyond the main ring,
     * e.g. Moscow-reverse span 2790). These are tight, authored, often
     * wall-lined roads where imposing lane-center targeting drives the car into
     * the boundary — so on them we follow the authored route line instead. */
    int ring_len = td5_track_get_ring_length();
    int on_branch = (ring_len > 0 && span_raw >= ring_len);

    td5_ai_smart_branch(slot);
    if (!on_branch && slot >= 0 && slot < 16) s_avoid_filt_ok[slot] = 0;   /* [R1017 S] new corridor, new filter */

    if (span_count <= 0 || span < 0) {
        int32_t b = rs[RS_TRACK_OFFSET_BIAS];
        if (b > 8) b -= 8; else if (b < -8) b += 8; else b = 0;
        rs[RS_TRACK_OFFSET_BIAS] = b;
        return;
    }

    float skill = td5_ai_smart_skill(slot);
    int lookahead = 4 + (int)(skill * 8.0f);

    /* [R1016 K] ON A CORRIDOR the road frame, the lane count and the wall margin
     * belong to the corridor span the car is on / drives into next, not to the
     * parallel MAIN span (norm), whose half-width road is a different road. */
    const int corr_here = ai_corr_slot_on(slot) && on_branch && span_raw < span_count;
    /* [round Z ZA] the same on any branch span: frame + lane count from the branch.
     * [integ round Z, check 2] ...except on a TD5 track while the racing line (round Z ZC) is on: the
     * line's ON list was measured without this rule, and on Newcastle (forced on in
     * zc-smart-line-newcastle) the two together gave 12 stalls at the end of branch 762-800 (spans
     * 468-470) against 1 without it. ZA measured the rule on TD6 branches (and Moscow, line off),
     * where it stays on. TD5RE_AI_BRANCH_FRAME_WITH_LINE=1 applies it with the line too (A/B). */
    const int frame_line_ok = !(td5_ai_line_aim_on() && g_active_td6_level <= 0) ||
                              s_branch_frame_with_line > 0 || ai_branch_frame_line_track();   /* [round H HA item 2] */
    const int frame_raw = corr_here ||
                          (s_branch_frame_on > 0 && frame_line_ok && on_branch && span_raw < span_count);

    double clx, clz, cex, cez, cwidth;
    if (!smart_span_frame(frame_raw ? span_raw : span, &clx, &clz, &cex, &cez, &cwidth))
        cwidth = SMART_LANE_FALLBACK_WIDTH;
    /* [round H HA step 2] FORK GATE: the committed side of the split fork ahead, as a band of this span's road.
     * gate_fork = a gate fork is in range (no anchor pull even when its boundary is not a lane edge of this span yet). */
    const int fs_span = frame_raw ? span_raw : span;          /* the span this tick's u values are fractions of */
    int gate_fork = 0, gate_on = 0;
    double gate_lo = 0.0, gate_hi = 1.0;
    if (!on_branch && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        g_gate_lo[slot] = 0.0; g_gate_hi[slot] = 1.0;
        if (g_gate_fork[slot] >= 0) {
            const double e = td5_track_lane_edge_on(fs_span, (int)g_gate_fork[slot], (int)g_gate_main_lanes[slot]);
            gate_fork = 1;
            if (e > 0.0 && e < (double)td5_track_row_lanes(fs_span) && cwidth > 1.0) {
                const double ub = td5_track_lane_to_u(fs_span, e);
                double m = 700.0 / cwidth;
                if (g_gate_take[slot]) { if (m > (1.0 - ub) * 0.5) m = (1.0 - ub) * 0.5; gate_lo = ub + m; }
                else                   { if (m > ub * 0.5)         m = ub * 0.5;         gate_hi = ub - m; }
                gate_on = 1;
                g_gate_lo[slot] = gate_lo; g_gate_hi[slot] = gate_hi;
            }
        }
    } else if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        g_gate_lo[slot] = 0.0; g_gate_hi[slot] = 1.0;
    }

    int look_span = span + 2;
    if (look_span >= span_count) look_span -= span_count;
    /* [round Z ZC] span is the ring-normalized span, so span+2 past the ring end
     * belongs to the ring start (the faithful aim wraps lin_span by the ring, not
     * by the span count). Wrapped by span_count it reads the route byte off the
     * end of the table (0) for the last 2 ring spans: u_base drops 0.5 -> 0 there
     * (Newcastle 632-633). Fixed only while the racing line aims, so SMART with
     * the line off stays byte-identical. */
    /* [integ round Z item c] now also with the line off (TD5RE_AI_RING_WRAP, same class as
     * ClassifyTrackOffsetClamp's wrap; SMART is TD5RE-only). */
    if ((td5_ai_line_aim_on() || ai_ring_wrap_on()) && ring_len > 0 && span < ring_len && look_span >= ring_len)
        look_span -= ring_len;
    if (corr_here) {
        int pth[3];
        smart_build_path(slot, span_raw, span_count, 3, pth);
        look_span = pth[2];
    }
    int L = td5_track_get_span_lane_count((frame_raw && !corr_here) ? span_raw : look_span);
    if (L < 1) L = 1;
    if (L > SMART_MAX_LANES) L = SMART_MAX_LANES;

    double u_base = 0.5;
    {
        const uint8_t *rt = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        if (rt) {
            /* [STALE SPAN GUARD 2026-10-09] look_span is wrapped by a SINGLE
             * subtraction above, which cannot fold a span from a longer previous
             * track back into range. Same bounds-checked read the sibling site
             * ~175 lines below already uses. */
            int rb = ai_route_byte(rt, look_span, 0);
            u_base = (double)rb / 256.0;
            if (u_base < 0.0) u_base = 0.0;
            if (u_base > 1.0) u_base = 1.0;
        }
    }

    /* [round Z ZA] on a TD6 branch the aim line is the branch centre (ai_td6_branch_rb),
     * and in the branch frame of fix A that is u = 0.5 to the mouth: u_base must name the
     * same line, or the bias (cu - u_base) * cwidth walks the aim off it. */
    if (on_branch && frame_raw && s_td6_branch_route_on == 1 && g_active_td6_level > 0)
        u_base = 0.5;
    /* [round F FD item D] TD6 BRANCH LANE DROP. On a TD6 branch the lane byte is the MAIN road's (see
     * ai_td6_branch_rb: TD6's RIGHT.TRK covers the ring only), which on Pelton's pit lane is u ~0.7: the RIGHT
     * lane of the 3-lane branch, and that lane ENDS at raw 507 (type 5, the right rail closing ~1000 units a
     * span). Every SMART car that took the pit lane drove into that wall at ~520 (530 -> 43 in one tick); with
     * two cars in the lane the second rear-ended the first and stayed (za-td6-branch-pelton, slot 2 raw 506).
     * When a lane-drop span (type 5 right / 6 left / 7 both) lies within 6 spans ahead on the branch, the base
     * line moves into the centre of the outermost lane that continues. TD5RE_TD6_BRANCH_LANE_DROP=0 = off. */
    /* [round F FD item D] TD6 BRANCH LANE DROP. On a TD6 branch the lane byte is the MAIN road's (see
     * ai_td6_branch_rb: TD6's RIGHT.TRK covers the ring only), which on Pelton's pit lane is u ~0.62..0.7: the
     * RIGHT lane of the 3-lane branch, and that lane ENDS at raw 507 (type 5, the right rail closing ~1000 units
     * a span). Every SMART car that took the pit lane drove into that wall at ~520 (530 -> 43 in one tick); with
     * two cars in the lane the second rear-ended the first and stayed (za-td6-branch-pelton, slot 2 raw 506).
     * When a lane-drop span (type 5 right / 6 left / 7 both) lies within 6 spans ahead on the branch, the TARGET
     * is held inside the centre of the outermost lane that continues (applied with the wall clamp below; the
     * base line is the bias reference and stays the table's). TD5RE_TD6_BRANCH_LANE_DROP=0 = off. */
    double drop_lo = 0.0, drop_hi = 1.0;
    if (on_branch && frame_raw && g_active_td6_level > 0 && L >= 2 && g_strip_span_base) {
        static int s_drop_on = -1;
        if (s_drop_on < 0) s_drop_on = td5_env_flag_on("TD5RE_TD6_BRANCH_LANE_DROP");
        if (s_drop_on) {
            const uint8_t *st = (const uint8_t *)g_strip_span_base;
            int q;
            for (q = span_raw; q <= span_raw + 6 && q < span_count; q++) {
                const int ty = st[(size_t)q * 0x18];
                if (ty == 5 || ty == 7) drop_hi = ((double)L - 1.5) / (double)L;
                if (ty == 6 || ty == 7) drop_lo = 1.5 / (double)L;
                if (ty >= 5 && ty <= 7) break;
            }
        }
    }
    int proj_span = (span_raw >= 0 && span_raw < span_count) ? span_raw : span;
    double u_self = smart_actor_u(actor, proj_span);

    SmartBlocker bl[TD5_MAX_TOTAL_ACTORS];
    int nb = smart_gather_blockers(slot, span_raw, span_count, lookahead,
                                   bl, TD5_MAX_TOTAL_ACTORS);

    int aggression = g_td5.ini.smart_ai_aggression;
    double lane_w = 1.0 / (double)L;

    /* ====================================================================
     * DYNAMIC racing-line correction (no discrete lanes). The target starts
     * ON the authored racing line — so a clear road runs at faithful pace with
     * no lane-to-lane darting — and we add smooth, continuous nudges ONLY for
     * the four things that actually matter: SLOW surface, a BRANCH ahead, a
     * WALL, and other CARS. Positions are road fractions u in [0,1].
     * ==================================================================== */
    const double WALL_MARGIN = 0.11;        /* never aim within 11% of a rail */
    double target_u = u_base;

    /* RAY BRAIN (SmartAIRays): corner racing line + ray wall/car avoidance,
     * feeding the same target_u the rate-limit tail consumes. Replaces the
     * discrete-lane scorer + hard wall clamp; with rays off the old path runs. */
    SmartCorner co; SmartSense se;
    int rays_on = g_td5.ini.smart_ai_rays;
    if (rays_on) {
        smart_corner_eval(slot, span_raw, span_count, u_base, skill, &co);
        smart_sense(slot, span_raw, span_count, skill, &se);
        double bpull = g_smart_branch_pull[slot];
        if (on_branch) {
            double avoid = se.avoid_u;
            /* [R1017 S] On a generated corridor the avoidance RELEASES at the main-road
             * pace instead of in one tick. The ray brain drops avoid_u from -0.2 to 0 the
             * tick the car it dodged is no longer sensed; the corridor's 0.12 of the road
             * width per tick lane rate then moves the aim 612 units in 2 ticks (3.4 degrees
             * per tick), which at 500 units/tick is twice what the front axle can turn
             * into (F=46 raw 1352, see the yaw-limiter section). Engaging stays instant. */
            if (corr_here && s_avoid_rel > 0 && slot >= 0 && slot < 16) {
                double rel = (double)s_avoid_rel / 1000.0;
                double f = s_avoid_filt_ok[slot] ? s_avoid_filt[slot] : avoid;
                if (fabs(avoid) >= fabs(f)) f = avoid;                  /* engage / deepen: now */
                else if (f > avoid + rel) f -= rel;                      /* release toward 0 or a smaller dodge */
                else if (f < avoid - rel) f += rel;
                else f = avoid;
                s_avoid_filt[slot] = f; s_avoid_filt_ok[slot] = 1;
                avoid = f;
            }
            target_u = u_base + avoid;                     /* hold authored branch line + avoid */
        } else if (bpull != 0.0 && (!gate_fork || (s_gate_take_anchor && bpull > 0.0))) {
            /* [branch-lookahead 2026-06-23] Use the SAME proven anchors as the
             * rays-OFF path below (0.86 take / 0.18 stay). The old rays-ON anchors
             * (0.72/0.28) were too gentle: near a fork the route line's own u_base
             * already reaches ~0.78, so a 0.72 take-anchor pulled the car DOWN,
             * BELOW the line and out of the outer sub-lanes the at-crossing route
             * test needs (td5_track.c cases 8/11). A committed "take" then silently
             * fell back to the main arm — observed directly: take=1 cars never left
             * span 499->500 onto branch 2790. 0.86 sits the car decisively in the
             * outer lanes so the fork actually routes onto the branch; 0.18 keeps a
             * "stay" equally decisive below the split threshold. SMART_RAY_MARGIN
             * (0.06) leaves headroom to 0.94, so neither anchor is clamped. */
            double anchor = smart_fork_anchor(slot, bpull);
            double w = (bpull < 0.0) ? -bpull : bpull; if (w > 1.0) w = 1.0;
            target_u = smart_fork_band(slot, u_base * (1.0 - w) + anchor * w + se.avoid_u);
        } else if (td5_ai_line_aim_on() && span_raw < ring_len) {
            /* [round Z ZC] the computed racing line instead of the ray brain's
             * apex shift. The aim point sits on span+4 (lin_span: route byte of
             * span+4 + RS_TRACK_OFFSET_BIAS, a lateral shift in TRACK UNITS), and
             * the bias below is (cu - u_base) * cwidth (this span's width). So the
             * line's offset from this car's own route line at span+4 is turned
             * into track units with span+4's width, then into this span's u.
             * (As fractions alone they double where the road halves in width:
             * Moscow reverse 882-884, 10.9k -> 5.3k units, car parked on the rail.)
             * The line weight (0 near a fork / merge / width jump) blends back to
             * SMART's own target (the ray brain on the car's authored line) there. */
            const int ls = (span + 4) % ring_len;            /* = lin_span of the aim */
            double lu = td5_ai_line_u(ls), rb4 = u_base, w4 = cwidth;
            double flx, flz, fex, fez, fw;
            const uint8_t *rt4 = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
            if (rt4) rb4 = (double)ai_route_byte(rt4, ls, 0) / 256.0;
            if (smart_span_frame(ls, &flx, &flz, &fex, &fez, &fw) && fw > 1.0) w4 = fw;
            /* [round F FF item 3] LANES: one line for the whole field puts every car on the same
             * apex, and the field piles up where it converges (Jarash 239-242, slot 18 at 349,
             * Lake Tahoe 29: 3-5 cars stalled on one span with the line, none without it). A car
             * keeps TD5RE_AI_SMART_LINE_LANES % of its own route line's offset from the
             * reference route the line was built on (g_route_tables[0]), so a RIGHT-table car
             * drives the line shifted by the offset it already had. 0 = one shared line. */
            static int s_line_lanes = -1;
            if (s_line_lanes < 0) {
                s_line_lanes = td5_env_int("TD5RE_AI_SMART_LINE_LANES", 0, 0, 100);
                TD5_LOG_I(LOG_TAG, "smart_line: TD5RE_AI_SMART_LINE_LANES=%d (%% of a car's own route offset kept)",
                          s_line_lanes);
            }
            if (s_line_lanes > 0 && g_route_tables[0]) {
                const double ref4 = (double)ai_route_byte(g_route_tables[0], ls, 0) / 256.0;
                rb4 = rb4 + (ref4 - rb4) * (double)s_line_lanes / 100.0;   /* (lu - rb4) keeps k of (rb4 - ref4) */
            }
            if (lu >= 0.0 && cwidth > 1.0) {
                const double lt = u_base + (lu - rb4) * w4 / cwidth;
                target_u = co.u_line + td5_ai_line_weight(ls) * (lt - co.u_line) + se.avoid_u;
            } else {
                target_u = co.u_line + se.avoid_u;
            }
#ifndef TD5RE_RELEASE
            {   /* [round F FF item 3] DEV: per-tick aim trace of one slot (TD5RE_AI_LINE_TRACE=<slot>) */
                static int s_aim_trace = -2;
                if (s_aim_trace == -2) s_aim_trace = td5_env_int("TD5RE_AI_LINE_TRACE", -1, -1, 15);
                if (slot == s_aim_trace)
                {
                    TD5_Actor *ta = (TD5_Actor *)actor;
                    int yerr = ((((int)ta->euler_accum.yaw >> 8) & 0xFFF) - td5_track_get_primary_route_heading(span)) & 0xFFF;
                    if (yerr > 0x800) yerr -= 0x1000;
                    TD5_LOG_I(LOG_TAG, "line_aim: slot=%d tick=%d span=%d u_self=%.3f tgt=%.3f lu4=%.3f rb4=%.3f "
                              "u_base=%.3f avoid=%.3f w=%.0f w4=%.0f lv=%.0f lR=%.0f fwd=%d yerr=%d steer=%d lat=%d",
                              slot, g_td5.simulation_tick_counter, span, u_self, target_u, lu, rb4, u_base,
                              se.avoid_u, cwidth, w4, td5_ai_line_speed(span), td5_ai_line_radius(span),
                              (int)g_actor_forward_track_component[slot], yerr, (int)ta->steering_command,
                              (int)ta->lateral_speed);
                }
            }
#endif
        } else {
            target_u = co.u_line + se.avoid_u;             /* racing line + ray avoidance */
        }
#ifndef TD5RE_RELEASE
        {   /* [round F FF item 3] DEV: which aim branch ran (TD5RE_AI_LINE_TRACE=<slot>) */
            static int s_br_trace = -2;
            if (s_br_trace == -2) s_br_trace = td5_env_int("TD5RE_AI_LINE_TRACE", -1, -1, 15);
            if (slot == s_br_trace) {
                TD5_Actor *ta = (TD5_Actor *)actor;
                int yerr = ((((int)ta->euler_accum.yaw >> 8) & 0xFFF) - td5_track_get_primary_route_heading(span) - 0x800) & 0xFFF;
                if (yerr > 0x800) yerr -= 0x1000;
                TD5_LOG_I(LOG_TAG, "line_br: slot=%d tick=%d span=%d raw=%d mode=%s bpull=%.2f u_self=%.3f tgt=%.3f "
                          "u_base=%.3f u_line=%.3f fwd=%d herr=%d steer=%d",
                          slot, g_td5.simulation_tick_counter, span, span_raw,
                          on_branch ? "branch" : (bpull != 0.0 ? "fork" :
                          ((td5_ai_line_aim_on() && span_raw < ring_len) ? "line" : "ray")),
                          bpull, u_self, target_u, u_base, co.u_line,
                          (int)g_actor_forward_track_component[slot], yerr, (int)ta->steering_command);
            }
        }
#endif
        if ((g_ai_frame_counter % 60u) == 0u)
            TD5_LOG_I(LOG_TAG, "smart_ray: slot=%d skill=%.2f span=%d u_base=%.2f "
                      "u_line=%.2f avoid=%.2f tgt=%.2f turn=%d sharp=%.2f apex=%d "
                      "cap=%.2f front=%.0f dgr=%d car=%d%s",
                      slot, (double)skill, span, u_base, co.u_line, se.avoid_u,
                      target_u, co.turn_dir, co.sharpness, co.apex_d, co.speed_cap,
                      se.front_clear, se.danger, se.car_ahead,
                      on_branch ? " [branch]" : "");
    } else if (!on_branch) {
        double pull = g_smart_branch_pull[slot];
        if (pull != 0.0 && (!gate_fork || (s_gate_take_anchor && pull > 0.0))) {
            /* BRANCH dominates near a fork: firmly blend the target toward the
             * chosen side (main = low u for pull<0, branch = high u for pull>0),
             * ramping with fork proximity, so the car arrives correctly placed
             * and enters cleanly instead of clipping the branch wall. Surface /
             * overtake nudges are skipped here — getting onto the right road
             * matters more than lane choice for these few spans.
             *
             * [task#16 2026-06-15] The walker routes onto the branch only when the
             * running sub-lane index is >= the post-fork main lane count (see
             * resolve_neighbor in td5_track.c), i.e. the car must be in the OUTER
             * (high-u) lanes. The fork span is wider than the main road, so 0.72
             * sometimes wasn't outer enough to clear next_lanes — a committed
             * "take" then silently fell back to main. Push the take anchor hard to
             * the high rail (0.86, just inside WALL_MARGIN) so the sub-lane reliably
             * lands in the branch range; the "stay" anchor hugs the low lanes (0.18)
             * so a committed main choice is equally decisive. */
            double anchor = smart_fork_anchor(slot, pull);
            double w = (pull < 0.0) ? -pull : pull;   /* 0..1 */
            if (w > 1.0) w = 1.0;
            target_u = smart_fork_band(slot, u_base * (1.0 - w) + anchor * w);
        } else {
            /* SPREAD across the width. Score every lane and CLAIM the one that
             * is clearest of nearby cars, so the field fans out instead of
             * stacking single-file on the (central) racing line and fighting for
             * it. Surface, walls and the racing line are only tiebreaks. The
             * choice is COMMITTED with hysteresis so it never jitters; faster
             * cars (skill-pace) then drive past in their own clear lane, so
             * overtaking emerges naturally without an explicit "pass" state. */
            double lane_score[SMART_MAX_LANES];
            for (int l = 0; l < L; l++) {
                double u_c = (l + 0.5) * lane_w;
                double s = 0.0;
                /* occupancy (PRIMARY): a car in/near this lane (ahead or right
                 * beside) makes it a bad place to be — weighted by how laterally
                 * and longitudinally close it is. */
                for (int k = 0; k < nb; k++) {
                    double du = bl[k].u - u_c; if (du < 0) du = -du;
                    if (du < lane_w * 1.3) {
                        double prox = (lane_w * 1.3 - du) / (lane_w * 1.3);   /* 0..1 lateral */
                        int g = bl[k].gap < 0 ? 0 : bl[k].gap;
                        double lng = (double)(lookahead - g + 1) / (double)(lookahead + 1);
                        if (lng < 0.0) lng = 0.0;
                        s += 5.0 * prox * lng;
                    }
                }
                if (L > 1 &&
                    td5_track_surface_is_slow(td5_track_get_span_lane_surface(look_span, l)))
                    s += 6.0;                                  /* slow surface */
                if (L > 2 && (l == 0 || l == L - 1)) s += 0.8; /* wall-adjacent lane */
                { double dl = u_c - u_base; if (dl < 0) dl = -dl; s += dl * 0.8; } /* racing-line tiebreak */
                lane_score[l] = s;
            }

            int line_lane = (int)(u_base * L);
            if (line_lane < 0) line_lane = 0;
            if (line_lane >= L) line_lane = L - 1;

            int cur_lane = (int)g_smart_target_lane[slot];
            if (cur_lane < 0 || cur_lane >= L) {
                cur_lane = (int)(u_self * L);
                if (cur_lane < 0) cur_lane = 0;
                if (cur_lane >= L) cur_lane = L - 1;
                g_smart_lane_dwell[slot] = 0;
            }
            int best_lane = cur_lane;
            for (int l = 0; l < L; l++)
                if (lane_score[l] < lane_score[best_lane]) best_lane = l;

            /* Hysteresis + dwell: hold the committed lane unless another is
             * clearly better AND we've held this one long enough — OR a car has
             * moved in close (occupied), which we react to at once. */
            int min_dwell = 16 + (int)((1.0f - skill) * 20.0f);   /* ~16..36 ticks */
            int cur_occupied = (lane_score[cur_lane] >= 4.0);
            if (best_lane != cur_lane &&
                lane_score[best_lane] + 1.2 < lane_score[cur_lane] &&
                ((int)g_smart_lane_dwell[slot] >= min_dwell || cur_occupied)) {
                cur_lane = best_lane;
                g_smart_lane_dwell[slot] = 0;
                if ((g_ai_frame_counter % 30u) == 0u)
                    TD5_LOG_I(LOG_TAG, "smart_spread: slot=%d -> lane %d/%d (score %.1f)",
                              slot, cur_lane, L, lane_score[cur_lane]);
            } else if ((int)g_smart_lane_dwell[slot] < 30000) {
                g_smart_lane_dwell[slot]++;
            }
            g_smart_target_lane[slot] = (int8_t)cur_lane;

            /* On the racing-line lane → take the EXACT line (fast); otherwise
             * the lane centre. */
            target_u = (cur_lane == line_lane) ? u_base : (cur_lane + 0.5) * lane_w;
        }
    }
    (void)aggression;

    /* [task#19 2026-06-12] TD6 DRIVABLE-BAND clamp. On wide TD6 city spans only
     * the central route band is paved road; the outer width is plaza/sidewalk,
     * and the rail width PULSES ~6x (a 16000u plaza span next to a 2620u "gate"
     * span). The spread logic above fans cars across the FULL width into the
     * plaza; when the road then narrows to the gate they SLAM the wall -> the
     * reported zig-zag/scrape/slow. Confine the target to the band spanned by the
     * LEFT and RIGHT route lines (the actual drivable road) so the car threads
     * the gates. WALL_MARGIN (0.11 of the full width) is far too loose on a
     * 16000u span (1760u from the rail is still deep in the plaza). Native TD5 is
     * untouched (the whole width is road there). Skipped on branch corridors
     * (handled by the on_branch path). Knob TD5RE_TD6_AI_BAND=0 disables. */
    if (g_active_td6_level > 0 && !on_branch && td6_ai_band_enabled()) {
        const uint8_t *lt  = g_route_tables[0];
        const uint8_t *rtb = g_route_tables[1];
        size_t idx = (size_t)(unsigned)look_span * 3u;
        if (lt && rtb && idx < g_route_table_sizes[0] && idx < g_route_table_sizes[1]) {
            double ul = (double)lt[idx]  / 256.0;
            double ur = (double)rtb[idx] / 256.0;
            if (ul > ur) { double t = ul; ul = ur; ur = t; }
            /* SHRINK the band slightly toward its centre (not widen it): the road
             * width pulses ~6x, so on a wide/plaza span a car sitting at the band
             * EDGE is fine, but when the road narrows to the next "gate" span that
             * same edge IS the wall. Keeping cars inside the route lines (with a
             * little inward bias) lets them thread the gates without scraping. */
            double m = (ur - ul) * 0.10;          /* pull each side inward 10% */
            ul += m; ur -= m;
            if (ur < ul) { double c = (ul + ur) * 0.5; ul = ur = c; }
            if (target_u < ul) target_u = ul;
            if (target_u > ur) target_u = ur;
        }
    }

    /* (4) WALL: never aim within WALL_MARGIN of a rail — the single guard that
     * keeps the car off the boundary whether the authored line hugs a rail, a
     * surface nudge went wide, or we're threading a tight branch. */
    double clamp_margin = rays_on ? SMART_RAY_MARGIN : WALL_MARGIN;
    if (target_u < clamp_margin)       target_u = clamp_margin;
    if (target_u > 1.0 - clamp_margin) target_u = 1.0 - clamp_margin;
    if (target_u > drop_hi) target_u = drop_hi;   /* [round F FD item D] a lane that ends ahead */
    if (target_u < drop_lo) target_u = drop_lo;
    if (gate_on) {                                /* [round H HA step 2] last: nothing may move it across the nose */
        if (target_u < gate_lo) target_u = gate_lo;
        if (target_u > gate_hi) target_u = gate_hi;
        if ((g_ai_frame_counter % 60u) == 0u)
            TD5_LOG_I(LOG_TAG, "ai_fork_gate: slot=%d fork=%d %s band %.3f..%.3f of span %d -> target %.3f (self %.3f)",
                      slot, (int)g_gate_fork[slot], g_gate_take[slot] ? "take" : "stay", gate_lo, gate_hi, fs_span,
                      target_u, u_self);
    }

    double best_u = target_u;

    /* --- Smooth the physical move (rate-limit in u-space) so the car holds a
     * clean line and any correction is one gentle slide, not a jerk. Because
     * target_u is a CONTINUOUS function of the situation (not a discrete lane
     * pick), it doesn't flip tick-to-tick, so no hysteresis/commitment is
     * needed — the rate limit alone keeps it smooth. -------------------------*/
    /* [round H HA step 2] the target is a fraction of fs_span's road; last tick's was a fraction of another span.
     * When the two differ in lanes (a fork behind, a rejoin, a lane that ended) carry it over by its lane. */
    if (ha_aim_track() && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        const int pf = (int)s_cu_frame[slot];
        const double c0 = g_smart_lane_u[slot];
        /* only across a road junction (a fork span behind, a corridor end, onto a rejoin span): a lane that merely
         * ends or begins keeps the fraction, because the route byte the target follows is already the next frame's
         * (carried by lane there, the target sat 1350 units left of its line after Cape reverse 56 and hit the wall) */
        if (pf >= 0 && pf != fs_span && c0 >= 0.0 && c0 <= 1.0 && g_strip_span_base &&
            td5_track_row_lanes(pf) != td5_track_row_lanes(fs_span) &&
            (((const uint8_t *)g_strip_span_base)[(size_t)pf * 0x18] == 8 ||
             ((const uint8_t *)g_strip_span_base)[(size_t)pf * 0x18] == 10 ||
             ((const uint8_t *)g_strip_span_base)[(size_t)fs_span * 0x18] == 11)) {
            double ln = td5_track_u_to_lane(pf, c0);
            int q = pf, k;
            for (k = 0; k < 3 && q >= 0 && q != fs_span; k++) q = td5_track_lane_walk(q, &ln, NULL);
            g_smart_lane_u[slot] = (q == fs_span) ? td5_track_lane_to_u(fs_span, ln) : u_self;
        }
        s_cu_frame[slot] = (int16_t)fs_span;
    }
    double cu = g_smart_lane_u[slot];
    if (cu < 0.0 || cu > 1.0) cu = u_self;     /* first sight / post-reset snap */
    double max_du = 0.022 + skill * 0.028;     /* ~2.2%..5% of road width per tick */
#ifndef TD5RE_RELEASE
    double dbg_cu0 = cu; int dbg_snap = 0;
#endif
    if (on_branch) {
        if (cu > best_u + 0.12 || cu < best_u - 0.12) {
            cu = u_self;                       /* shed a stale wide-road offset */
#ifndef TD5RE_RELEASE
            dbg_snap = 1;
#endif
        }
        max_du = 0.12;                         /* converge onto the branch line fast */
        /* [R1017 S] The aim target is a fixed ~5900 units ahead, so a lateral step of
         * du (fraction of the road width) is a heading error of du * w / 5900 whatever
         * the speed, and the steering cascade answers a heading error in ONE tick with
         * no speed term. 0.12 per tick on a 3000 unit road is 3.5 degrees PER TICK: at
         * 150 units/tick the car turns into it, at 500 the front axle's grip window is
         * ~1.2 degrees of steer and the answer saturates it (F=46 Diagonal 73, raw 1352:
         * the target u jumps 0.42 -> 0.625, the aim moves 612 units in 2 ticks, front
         * slip 0 -> 5000, rear lets go 17 ticks later, spin). Past ai_lane_v0 units/tick
         * the corridor rate falls as v0 / v, never below the main-road rate. */
        if (s_lane_v0 > 0 && s_ylim_on_any) {
            double v = fabs((double)ACTOR_I32(actor_ptr(slot), ACTOR_LONGITUDINAL_SPEED)) / 256.0;
            if (v > (double)s_lane_v0) {
                double main_du = 0.022 + skill * 0.028;
                double du = 0.12 * (double)s_lane_v0 / v;
                max_du = du > main_du ? du : main_du;
            }
        }
    }
    if (!on_branch && s_main_lane_v0 > 0 && s_ylim_on_any && td5_track_loop_near_mouth(span_raw, s_main_lane_pad)) {
        /* [R1020 N] A main-road swing at 600+ units/tick (a route-table swap to dodge a car merging from a loop's arrival lane,
         * u 0.63 -> 0.37) is 0.044 of the width per tick = 130 units sideways per tick: the heading step the corridor rule above
         * was written against. Same v0 / v fall-off, floored at 0.008 so a swap still completes inside a few spans. */
        const double v = fabs((double)ACTOR_I32(actor_ptr(slot), ACTOR_LONGITUDINAL_SPEED)) / 256.0;
        if (v > (double)s_main_lane_v0) {
            double du = max_du * (double)s_main_lane_v0 / v;
            max_du = du > 0.008 ? du : 0.008;
        }
    }
    if (best_u > cu + max_du)      cu += max_du;
    else if (best_u < cu - max_du) cu -= max_du;
    else                           cu = best_u;
    g_smart_lane_u[slot] = cu;
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)
        s_aim_ref[slot] = on_branch ? -1 : look_span;   /* [R1029 W] cu is a fraction of this span's road */

    /* Bias = perpendicular shift from the route line to fraction `cu`. */
    int32_t cur = (int32_t)((cu - u_base) * cwidth);
    rs[RS_TRACK_OFFSET_BIAS] = cur;
#ifndef TD5RE_RELEASE
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {   /* [round H HA] DEV: the stall dossier reads this */
        TD5_HaLaneDbg *d = &g_ha_lane_dbg[slot];
        const double bp = g_smart_branch_pull[slot];
        d->tgt = (int16_t)(best_u * 1000.0); d->cu = (int16_t)(cu * 1000.0); d->base = (int16_t)(u_base * 1000.0);
        d->self = (int16_t)(u_self * 1000.0); d->pull = (int16_t)(bp * 100.0);
        d->mode = (int8_t)(on_branch ? 1 : bp != 0.0 ? 2 : (td5_ai_line_aim_on() && span_raw < ring_len) ? 3 : 4);
        d->avoid = (int16_t)(rays_on ? se.avoid_u * 1000.0 : 0); d->front = (int16_t)(rays_on ? (se.front_clear > 30000.0 ? 30000 : se.front_clear) : -1);
    }
    {   /* DEV [R1017 S]: TD5RE_AI_LANE_DIAG=<slot> logs the lane brain EVERY tick */
        static int s_ld = -2;
        if (s_ld == -2) s_ld = td5_env_int("TD5RE_AI_LANE_DIAG", -1, -1, 15);
        if (s_ld == slot)
            TD5_LOG_I(LOG_TAG, "lane_diag: slot=%d span=%d br=%d cu0=%.3f best=%.3f self=%.3f base=%.3f cu=%.3f maxdu=%.3f snap=%d bias=%d w=%.0f",
                      slot, span, on_branch, dbg_cu0, best_u, u_self, u_base, cu, max_du, dbg_snap, (int)cur, (double)cwidth);
    }
#endif

    if ((g_ai_frame_counter % 60u) == 0u) {
        TD5_LOG_I(LOG_TAG, "smart_lane: slot=%d skill=%.2f span=%d L=%d "
                  "u_self=%.2f u_base=%.2f u_tgt=%.2f u_cur=%.2f bias=%d nb=%d pull=%.2f%s",
                  slot, (double)skill, span, L, u_self, u_base, best_u, cu,
                  (int)cur, nb, g_smart_branch_pull[slot], on_branch ? " [on_branch]" : "");
    }
}

/* ===== [R1016 K] CORRIDOR SPEED GOVERNOR ===================================
 * MEASURED (round 1016 K, La Plata partido, all-AI field): every car reaches the
 * Plaza Azcuenaga corridor at 700..850 units/tick (190..230 km/h) and then meets a
 * 24 m radius 25 spans in. The SMART corner cap (smart_corner_eval) scales the
 * THROTTLE COMMAND by up to ~0.8 and brakes only below a 0.55 cap, which at that
 * speed is no governor at all: the cars understeer into the outside wall at k 8..25
 * (steer at the +-1.0 lock, rear slip 35000..50000), stick there with full lock and
 * throttle for 100..250 ticks, and the whole mouth swerve (a 0.5 half-width lateral
 * jump in 7 spans at 460 units/tick) is the same overspeed trying to follow the
 * corridor's first bend. Grip actually held on this route: ~1.9 g in a 26 m corner
 * (car at 320 units/tick), braking ~1.2 g (5.5 units/tick^2, a 110 tick finish stop).
 *
 * The limit: along the car's PATH (ai_path_next, so it follows the committed fork
 * and the corridor) take the centre-line bend radius R over every 2-span window,
 * v_corner = sqrt(a_lat * R), and the speed allowed NOW is the minimum over the
 * look-ahead of sqrt(v_corner^2 + 2 * a_brake * distance) -- the speed from which
 * the car can still brake down to every corner in time. Over the limit: coast, far
 * over: brake; near it: taper the throttle. It only ever LOWERS the command.
 *
 * A link between two roads (fork F -> corridor, corridor end -> main) is a lateral
 * jog of the centre line, not a bend: those segments take the heading of their
 * neighbour. Racers on generated tracks only; TD5RE_AI_CORR_GOV=0 turns it off,
 * TD5RE_AI_CORR_GOV_SCOPE=0 limits it to paths that touch a corridor (1 = the whole
 * route), TD5RE_AI_GOV_LAT / _BRAKE are in tenths of m/s^2, _LOOK in spans. */
static int    s_gov_inited = 0;
static int    s_gov_on = 1, s_gov_scope = 1, s_gov_look = 36;
static double s_gov_lat_u = 6.69, s_gov_brk_u = 4.69;      /* units/tick^2 */
static double s_gov_floor = 340.0;                          /* units/tick: below this a car has no yaw authority */
static double s_gov_floor_loop = 260.0;                     /* [R1018 L] ... on a block loop's corridor (its corners are R >= 15 m arcs, not 4 m kinks) */
static double s_merge_v = 0.0;                              /* [ROUND 1020 N] REJECTED, default off: units/tick cap through a block loop arrival mouth on the main road (TD5RE_AI_MERGE_V; 340 made the left loop 600..719 WARN with 3 jams in 12 seeds, 420 WARN with 1 stall, off = PASS) */
static double s_gov_vmax = 0.0;                             /* units/tick: straight-line ceiling on a corridor route (0 = none) */

/* ===== [R1022 Q] REJOIN GIVE-WAY ============================================
 * MEASURED (rounds 1020 N / 1021 A, harness + natural choice): a corridor car rejoining the road
 * arrives at 140..420 units/tick among road cars at 500..640, and nothing in the AI knows the
 * other car exists until the contact: the corridor path's car-following scans the corridor's own
 * spans, the road car's scans the road's. Result: a road car hit at the rejoin span by a merging
 * corridor car (F=429 R=638 seed 22: 636 u/t struck at 635 by a car joining at 419, spin, 120
 * ticks stopped), merge crashes at 255..256 on Diagonal 73 (R=253), a jam at 726..733 below the
 * left loop's arrival. Gap acceptance at the merge point, by TIME TO R, one rule for both sides:
 *   t_m = signed distance to the rejoin span / speed of the road car, t_c = path distance of the
 *   corridor car to it / its speed. The car that reaches R first goes first: a corridor car whose
 *   t_c falls in [t_m, t_m + gap) is capped to the speed that puts it gap ticks behind (d_c /
 *   (t_m + gap)); a road car in [t_c, t_c + gap) of a corridor car that is first eases off the same
 *   way (floor higher, it keeps the road). Both sides use the same ordering, so only one yields.
 *   A yielding corridor car creeps (_FLOOR) up to the give-way line _HOLD units before the rejoin
 *   span and stops there (cap 1 unit/tick) until the road car is _CLEAR units past it: a creep floor
 *   all the way to the span put the car under a road car that passed at 570 (measured, forced F=429).
 *   A road car slower than _VSTOP is an obstacle for car-following, not traffic to give way to.
 * Generated tracks only (s_ylim_on_any). TD5RE_AI_MERGE_YIELD=0 and TD5RE_AI_MERGE_MAIN=0 restore
 * the old behaviour; _LOOK (spans), _GAP (ticks), _FLOOR / _FLOOR_MAIN (units/tick). */
static int    s_mg_on = 1, s_mg_main_on = 1, s_mg_look = 26, s_mg_gap = 26;
static double s_mg_floor = 150.0, s_mg_floor_m = 300.0;
static int    s_mg_platoon = 0;         /* TD5RE_AI_MERGE_PLATOON=1: couple a corridor car to a slower corridor car ahead of it (measured, NOT kept: see GEO_REAL_FORKS.md 1022 Q) */
static double s_mg_hold = 3000.0;       /* units before the rejoin span where a yielding corridor car stops (the give-way line) */
static double s_mg_clear = 3500.0;      /* units a road car must be past the rejoin span before a corridor car may enter behind it */
static double s_mg_vstop = 150.0;       /* units/tick: a road car slower than this is an obstacle, not traffic to yield to */

static void ai_gov_read_knobs(void)
{
    if (s_gov_inited) return;
    s_gov_inited = 1;
    s_gov_on    = td5_env_flag_on("TD5RE_AI_CORR_GOV");
    s_gov_scope = td5_env_int("TD5RE_AI_CORR_GOV_SCOPE", 1, 0, 1);
    s_gov_look  = td5_env_int("TD5RE_AI_GOV_LOOK", 36, 8, 44);
    /* m/s^2 -> units/tick^2: 430 units per metre, 30 ticks a second */
    s_gov_lat_u = (double)td5_env_int("TD5RE_AI_GOV_LAT", 140, 40, 400) / 10.0 * 430.0 / 900.0;
    s_gov_brk_u = (double)td5_env_int("TD5RE_AI_GOV_BRAKE", 98, 30, 200) / 10.0 * 430.0 / 900.0;
    s_gov_floor = (double)td5_env_int("TD5RE_AI_GOV_FLOOR", 340, 0, 600);
    s_gov_floor_loop = (double)td5_env_int("TD5RE_AI_GOV_LOOP_FLOOR", 260, 0, 600);
    s_gov_vmax  = (double)td5_env_int("TD5RE_AI_GOV_VMAX", 0, 0, 900);
    s_merge_v   = (double)td5_env_int("TD5RE_AI_MERGE_V", 0, 0, 900);
    s_mg_on       = td5_env_flag_on("TD5RE_AI_MERGE_YIELD");
    s_mg_main_on  = td5_env_flag_on("TD5RE_AI_MERGE_MAIN");
    s_mg_look     = td5_env_int("TD5RE_AI_MERGE_LOOK", 26, 4, 44);
    s_mg_gap      = td5_env_int("TD5RE_AI_MERGE_GAP", 26, 4, 200);
    s_mg_floor    = (double)td5_env_int("TD5RE_AI_MERGE_FLOOR", 150, 0, 900);
    s_mg_floor_m  = (double)td5_env_int("TD5RE_AI_MERGE_FLOOR_MAIN", 300, 0, 900);
    s_mg_platoon  = td5_env_int("TD5RE_AI_MERGE_PLATOON", 0, 0, 1);
    s_mg_hold     = (double)td5_env_int("TD5RE_AI_MERGE_HOLD", 3000, 0, 9000);
    s_mg_clear    = (double)td5_env_int("TD5RE_AI_MERGE_CLEAR", 3500, 0, 9000);
    s_mg_vstop    = (double)td5_env_int("TD5RE_AI_MERGE_VSTOP", 150, 0, 900);
    TD5_LOG_I(LOG_TAG, "rejoin give-way: corridor yield %s, road ease %s, look=%d spans gap=%d ticks floor=%.0f/%.0f u/t",
              s_mg_on ? "ON" : "off", s_mg_main_on ? "ON" : "off", s_mg_look, s_mg_gap, s_mg_floor, s_mg_floor_m);
    TD5_LOG_I(LOG_TAG, "corridor_gov: %s scope=%d look=%d lat=%.2f brake=%.2f units/tick^2 floor=%.0f",
              s_gov_on ? "ON" : "off", s_gov_scope, s_gov_look, s_gov_lat_u, s_gov_brk_u, s_gov_floor);
}

/* Speed (raw 24.8) this racer may carry now, or < 0 when there is nothing to
 * limit it (no path geometry, or out of scope). *out_bend = tightest corner radius
 * (units) found, for the log. */
static int s_gov_dbg_i = 0, s_gov_dbg_span = 0;
static double ai_gov_allowed(int slot, int span_raw, int span_count, double *out_bend)
{
    const int ring = td5_track_get_ring_length();
    const double K12 = 2.0 * 3.14159265358979323846 / 4096.0;
    int n = s_gov_look + 4, ps[SMART_PATH_MAX], hd[SMART_PATH_MAX], lk[SMART_PATH_MAX];
    double mx[SMART_PATH_MAX], mz[SMART_PATH_MAX], ln[SMART_PATH_MAX];
    int i, touch = 0;
    double best = 1e18, cum = 0.0, rmin = 1e18;

    if (n > SMART_PATH_MAX) n = SMART_PATH_MAX;
    smart_build_path(slot, span_raw, span_count, n, ps);
    for (i = 0; i < n; i++) {
        if (!smart_span_mid(ps[i], span_count, &mx[i], &mz[i])) return -1.0;
        hd[i] = td5_track_get_primary_route_heading(ps[i]);
        if (ring > 0 && ps[i] > ring) touch = 1;
    }
    if (!s_gov_scope && !touch) return -1.0;
    /* Heading comes from each span's own quad (a width change at a fork moves the
     * centre line sideways without bending the road). A link between two roads
     * (corridor end -> main, fork -> corridor) keeps its heading step: the median
     * opens at a fixed slope, so each mouth really is a 7 degree kink and two
     * adjacent forks make 14. Across a link the pitch is the nominal span length. */
    for (i = 0; i + 1 < n; i++) {
        const double ddx = mx[i + 1] - mx[i], ddz = mz[i + 1] - mz[i];
        lk[i] = (ps[i + 1] != ps[i] + 1);
        ln[i] = lk[i] ? (double)TD5_TG_SPAN_LENGTH : sqrt(ddx * ddx + ddz * ddz);
        if (ln[i] < 1.0) ln[i] = (double)TD5_TG_SPAN_LENGTH;
    }
    for (i = 0; i + 2 < n; i++) {
        int dh = (hd[i + 2] - hd[i]) & 0xFFF;
        double ang, arc, R, vc, vl;
        if (i >= s_gov_look) break;
        if (dh > 0x800) dh -= 0x1000;
        if (dh < 0) dh = -dh;
        ang = (double)dh * K12;
        arc = ln[i] + ln[i + 1];
        R   = (ang > 1e-4) ? arc / ang : 1e12;      /* a link kink is a real kink for the car */
        if (R < rmin) { rmin = R; s_gov_dbg_i = i; s_gov_dbg_span = ps[i + 1]; }
        vc = sqrt(s_gov_lat_u * R);
        {   /* [ROUND 1018 L] on a block loop's corridor the floor is lower: its corners are real arcs */
            const double fl = (td5_track_loop_of_corridor(ps[i + 1]) >= 0) ? s_gov_floor_loop : s_gov_floor;
            if (vc < fl) vc = fl;                    /* a car below ~220 units/tick cannot rotate:
                                                      * it would stop against the corner's wall */
        }
        vl = sqrt(vc * vc + 2.0 * s_gov_brk_u * (cum + ln[i]));
        cum += ln[i];
        if (vl < best) best = vl;
    }
    if (s_merge_v > 0.0 && ring > 0 && span_raw < ring) {   /* [ROUND 1020 N] a loop's merge lane feeds cars in at ~140 units/tick: pass its mouth slower */
        const int d = td5_track_loop_arrival_dist(span_raw, s_gov_look);
        if (d >= 0) {
            const double vl = sqrt(s_merge_v * s_merge_v + 2.0 * s_gov_brk_u * (double)d * (double)TD5_TG_SPAN_LENGTH);
            if (vl < best) best = vl;
        }
    }
    if (out_bend) *out_bend = rmin;
    if (best > 1e17) return -1.0;
    if (s_gov_vmax > 0.0 && best > s_gov_vmax) best = s_gov_vmax;
    return best * 256.0;
}

/* [R1022 Q] Racer `slot` is on a corridor whose path rejoins the road within s_mg_look spans:
 * *R = the road span it joins, *d = path distance in track units from the car to that span's centre. */
static int ai_merge_probe(int slot, int span_raw, int span_count, int ring, int *R, double *d)
{
    int ps[SMART_PATH_MAX];
    double px, pz, mx, mz, cum;
    int n = s_mg_look + 2, i, hit = -1;
    char *a = actor_ptr(slot);
    if (!a || ring <= 0 || span_raw < ring || span_raw >= span_count) return 0;
    if (n > SMART_PATH_MAX) n = SMART_PATH_MAX;
    smart_build_path(slot, span_raw, span_count, n, ps);
    for (i = 1; i < n; i++)
        if (ps[i - 1] >= ring && ps[i] < ring) { hit = i; break; }
    if (hit < 0) return 0;
    px = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_X) >> 8);
    pz = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_Z) >> 8);
    cum = 0.0;
    for (i = 1; i <= hit; i++) {
        if (!smart_span_mid(ps[i], span_count, &mx, &mz)) return 0;
        cum += sqrt((mx - px) * (mx - px) + (mz - pz) * (mz - pz));
        px = mx; pz = mz;
    }
    *R = ps[hit];
    *d = cum;
    return 1;
}

/* [R1022 Q] Signed distance along the road from the car to the centre of road span R (> 0 = the rejoin is
 * still ahead). Beyond a few spans it is the straight distance, close in it is the projection on the road
 * direction so a car already abreast / past the rejoin goes negative. */
static double ai_merge_dist_to(char *a, int R, int span, int span_count)
{
    double mx, mz, fx, fz, len;
    const double x = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_X) >> 8);
    const double z = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_Z) >> 8);
    if (!smart_span_mid(R, span_count, &mx, &mz)) return 1e9;
    if (R - span > 3 || !smart_forward_dir(R, span_count, &fx, &fz, &len))
        return sqrt((mx - x) * (mx - x) + (mz - z) * (mz - z));
    return (mx - x) * fx + (mz - z) * fz;
}

/* Speed (raw 24.8) this racer may carry through a rejoin, or < 0 when no rejoin involves it. */
static int s_mg_dbg = 0;
static double ai_merge_allowed(int slot, int span_raw, int span_count)
{
    const int ring = td5_track_get_ring_length();
    char *self = actor_ptr(slot);
    const int n = g_active_actor_count > TD5_MAX_TOTAL_ACTORS ? TD5_MAX_TOTAL_ACTORS : g_active_actor_count;
    const double gap = (double)s_mg_gap;
    double best = 1e18;
    int o, R, who = -1;
    double dc;
    if (!s_ylim_on_any || ring <= 0 || !self || span_raw < 0 || span_raw >= span_count) return -1.0;
    if (span_raw >= ring) {
        /* ---- corridor car: yield to a road car that reaches the rejoin first, within `gap` ticks ---- */
        double vc, tc;
        if (!s_mg_on || !ai_merge_probe(slot, span_raw, span_count, ring, &R, &dc)) return -1.0;
        vc = fabs((double)ACTOR_I32(self, ACTOR_LONGITUDINAL_SPEED)) / 256.0;
        tc = dc / (vc > 100.0 ? vc : 100.0);
        for (o = 0; o < n; o++) {
            char *a;
            int so, g;
            double vo, dm, tm, tg, v_a;
            if (o == slot || o >= g_traffic_slot_base || !ai_peer_is_present(o)) continue;
            a = actor_ptr(o);
            if (!a) continue;
            so = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
            if (so < 0 || so >= ring) continue;                       /* another corridor car: car-following's business */
            g = R - so;
            if (g < -3 || g > s_mg_look) continue;
            vo = (double)ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) / 256.0;
            if (vo < s_mg_vstop) continue;                            /* stopped / crawling: an obstacle, not traffic */
            dm = ai_merge_dist_to(a, R, so, span_count);
            tm = dm / vo;
            /* a road car already past the rejoin only has to be `clear` units on (short of that: a gap in ticks) */
            tg = (dm < 0.0 && s_mg_clear / vo < gap) ? s_mg_clear / vo : gap;
            if (tm + tg <= 0.0) continue;                            /* it has cleared the merge */
            if (tm > tc || tc >= tm + tg) continue;                  /* we are first, or far enough behind */
            {
                const double de = dc - s_mg_hold;                     /* distance to the give-way line */
                v_a = (de > 0.0) ? de / (tm + tg) : 1.0;
                if (de > 0.0 && v_a < s_mg_floor) v_a = s_mg_floor;
            }
            if (v_a < best) { best = v_a; who = o; }
        }
        /* PLATOON (TD5RE_AI_MERGE_PLATOON=1, default OFF): corridor cars close behind each other bump when the leader
         * brakes (they react only inside 1..2 spans, and a brake from 550 to 250 takes ~60 ticks). A follower for the
         * same rejoin, 0.2 to 5 spans behind a corridor car that is slower than it, may not out-run that car by more
         * than its spare distance. Measured: no gain on the side-by-side pairs that dominate the corridor hits, and
         * 8 natural-choice crashes against 1 without it (30 seeds), so it is left off. */
        if (s_mg_platoon) {
            for (o = 0; o < n; o++) {
                char *a;
                int so, R2;
                double d2, sep, vo, v_a;
                if (o == slot || o >= g_traffic_slot_base || !ai_peer_is_present(o)) continue;
                a = actor_ptr(o);
                if (!a) continue;
                so = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
                if (so < ring || so >= span_count) continue;
                if (!ai_merge_probe(o, so, span_count, ring, &R2, &d2) || R2 != R) continue;
                sep = dc - d2;                                        /* > 0: that car is ahead of us on the path */
                if (sep < 300.0 || sep > 7500.0) continue;
                vo = (double)ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) / 256.0;
                if (vo < s_mg_vstop || vo >= vc) continue;
                v_a = vo + (sep - 2400.0) * 0.02;
                if (v_a < vo * 0.6) v_a = vo * 0.6;
                if (v_a < s_mg_floor) v_a = s_mg_floor;
                if (v_a < best) { best = v_a; who = o; }
            }
        }
    } else if (s_mg_main_on) {
        /* ---- road car: ease off for a corridor car that reaches the rejoin first, within `gap` ticks ---- */
        double vs = (double)ACTOR_I32(self, ACTOR_LONGITUDINAL_SPEED) / 256.0;
        for (o = 0; o < n; o++) {
            char *a;
            int so, g;
            double vo, dself, ts, tc, v_a;
            if (o == slot || o >= g_traffic_slot_base || !ai_peer_is_present(o)) continue;
            a = actor_ptr(o);
            if (!a) continue;
            so = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
            if (so < ring || so >= span_count) continue;
            if (!ai_merge_probe(o, so, span_count, ring, &R, &dc)) continue;
            g = R - span_raw;
            if (g < 0 || g > s_mg_look) continue;
            vo = fabs((double)ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED)) / 256.0;
            if (vo < s_mg_vstop) continue;                            /* stopped at its give-way line / crawling: it is not merging now */
            tc = dc / vo;
            dself = ai_merge_dist_to(self, R, span_raw, span_count);
            if (dself <= 0.0) continue;
            ts = dself / (vs > 100.0 ? vs : 100.0);
            if (ts <= tc || ts >= tc + gap) continue;                /* we are first, or far enough behind */
            v_a = dself / (tc + gap);
            if (v_a < s_mg_floor_m) v_a = s_mg_floor_m;
            if (v_a < best) { best = v_a; who = o; }
        }
    }
    if (best > 1e17) return -1.0;
    s_mg_dbg = who;
    return best * 256.0;
}

/* Lower the throttle / brake of a racer that is over its allowed speed. */
static void ai_gov_apply(int slot, int span_raw, int span_count)
{
    char *actor = actor_ptr(slot);
    double bend = 0.0, allow, v;
    int16_t thr;
    int mg = 0;
    ai_gov_read_knobs();
    if (!ai_corr_slot_on(slot) || (!s_gov_on && !s_mg_on && !s_mg_main_on)) return;
    allow = s_gov_on ? ai_gov_allowed(slot, span_raw, span_count, &bend) : -1.0;
    {   /* [R1022 Q] rejoin give-way: the stricter of the two caps */
        const double ma = (s_mg_on || s_mg_main_on) ? ai_merge_allowed(slot, span_raw, span_count) : -1.0;
        if (ma > 0.0 && (allow <= 0.0 || ma < allow)) { allow = ma; mg = 1; }
    }
    v   = (double)ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
#ifndef TD5RE_RELEASE
    {   /* DEV: TD5RE_AI_GOV_DIAG=<slot> logs that racer's governor state EVERY tick */
        static int s_dg = -2;
        if (s_dg == -2) s_dg = td5_env_int("TD5RE_AI_GOV_DIAG", -1, -1, 15);
        if (s_dg == slot)
            TD5_LOG_I(LOG_TAG, "gov_diag: slot=%d span=%d v=%.0f allow=%.0f thr=%d Rmin=%.0f at +%d (span %d)",
                      slot, span_raw, v / 256.0, allow / 256.0, (int)thr, bend, s_gov_dbg_i, s_gov_dbg_span);
    }
#endif
    if (allow <= 0.0) return;
    if (v <= 0.0) return;
    if (v > allow * 1.08) {
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
    } else if (v > allow) {
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;           /* lift */
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 0;
    } else if (v > allow * 0.92 && thr > 0) {
        const double k = (allow - v) / (0.08 * allow);         /* 1 at 0.92, 0 at 1.0 */
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)((double)thr * k);
    } else {
        return;
    }
    if ((g_ai_frame_counter % 30u) == 0u)
    {
        if (mg)
            TD5_LOG_I(LOG_TAG, "rejoin_yield: slot=%d span=%d %s v=%.0f allow=%.0f u/tick for slot %d",
                      slot, span_raw, span_raw >= td5_track_get_ring_length() ? "corridor" : "road", v / 256.0, allow / 256.0, s_mg_dbg);
        else
            TD5_LOG_I(LOG_TAG, "corridor_gov: slot=%d span=%d v=%.0f allow=%.0f u/tick Rmin=%.0f at +%d (span %d)",
                      slot, span_raw, v / 256.0, allow / 256.0, bend, s_gov_dbg_i, s_gov_dbg_span);
    }
}

/* ========================================================================
 * [ROUND 1028 S] CAR FOLLOWING MEASURED IN WORLD UNITS  (TD5RE_AI_FOLLOW_DIST)
 *
 * Mariano: "AI racers following each other in a convoy still make contact."
 *
 * The follow rule below (the `nearest_gap` block) measures the gap to the car
 * in front as a COUNT OF TRACK SPANS, and acts only when that count is 1 or 2.
 * Three consequences, all of which put a follower into the leader's bumper:
 *
 *   1. A span is not a distance. On the generated La Plata route spans run from
 *      a few hundred to a few thousand model units, so "gap == 1" is anything
 *      from touching to several car lengths, and the same rule is far too loose
 *      on long spans and far too tight on short ones.
 *   2. gap == 0 -- the leader on the SAME span, i.e. the closest a follower can
 *      possibly be -- is deliberately EXCLUDED (see the [GAP>=1 2026-08-15] note
 *      below). That exclusion is right for two cars level side by side and wrong
 *      for a car sitting on another's rear bumper; the span index cannot tell
 *      those apart.
 *   3. There is no closing-speed term. The ease is gap/(desired+1) with a 0.66
 *      floor, and the brake needs gap <= 1 AND a closing speed over 0x6000
 *      (96 u/tick). A follower closing at 30-80 u/tick inside one span gets no
 *      brake at all and only a mild lift.
 *
 * This block replaces that decision with the one a driver actually makes: the
 * bumper-to-bumper clearance in model units, a desired clearance that grows
 * with speed (a time headway), and a brake when the time-to-contact at the
 * current closing speed drops below a threshold. "In front" and "in my lane"
 * become geometry (longitudinal / lateral offset in the road frame against the
 * two cars' real body half-extents) instead of span arithmetic, which fixes
 * (2) honestly: a car level alongside has lon ~ 0 and is not followed, a car on
 * our bumper has lon ~ one car length and is.
 *
 * Still only ever LOWERS the command, so the faithful throttle ceiling and the
 * corner governor above stay the upper bound. Deterministic (no rng, same
 * doubles the rest of the smart layer already uses) so netplay stays in step.
 * TD5RE_AI_FOLLOW_DIST=0 restores the span-gap rule exactly.
 * ======================================================================== */
static int s_fd_init = 0;
static int s_fd_on = 1;          /* TD5RE_AI_FOLLOW_DIST                       */
static int s_fd_headway = 18;    /* TD5RE_AI_FOLLOW_HEADWAY   ticks of headway */
static int s_fd_min = 400;       /* TD5RE_AI_FOLLOW_MIN       standing gap, units */
/* The lateral window is a PERCENT OF (hwA + hwB), i.e. of the offset at which the
 * two bodies would just touch side by side. 100 % = "we would collide if we were
 * level"; the default 115 % adds a little slack so a leader drifting inside its
 * own lane does not drop in and out of the follow set. It must stay well under a
 * lane width (a 2-lane road is ~1000 units per lane against 632 of car) or a car
 * being overtaken in the NEXT lane would be braked for. */
static int s_fd_lat_pct = 115;   /* TD5RE_AI_FOLLOW_LAT_PCT   % of (hwA+hwB)   */
static int s_fd_brake_ttc = 26;  /* TD5RE_AI_FOLLOW_BRAKE_TTC ticks to contact */
static int s_fd_floor = 45;      /* TD5RE_AI_FOLLOW_FLOOR     % throttle floor */
/* [round H HB] YIELD TO A STOPPED CAR. The time-to-contact brake above is a FOLLOWING rule: at 26 ticks it starts
 * braking 9600 units short of a car standing still in front of a car at 370 u/t, which needs ~17000 to stop at the
 * 4 u/t^2 the line plans its own braking with, and the scan reaches only lookahead spans (3..8) ahead. On Moscow's
 * branch (police row, line on, GC2's pre-rain values) an AI racer saw the stopped, busted player at 3428 units
 * clear closing at 370 u/t (follow_brake ttc=9.2) and hit it at 59 km/h in the BUSTED hold. A car in my lane slower
 * than TD5RE_AI_YIELD_VSTOP u/t is braked for by STOPPING distance, (v^2 - vp^2) / (2 a) + the standing gap, and is
 * looked for as far ahead as that distance reaches. TD5RE_AI_YIELD_STOPPED=0 = off (the TTC rule only). */
static int s_fd_yield = 1;       /* TD5RE_AI_YIELD_STOPPED   1 = on                 */
static int s_fd_yield_vstop = 30;/* TD5RE_AI_YIELD_VSTOP     u/t: "stopped" below   */
static int s_fd_yield_decel = 400;/* TD5RE_AI_YIELD_DECEL    1/100 u/t^2 assumed    */
static int s_fd_yield_racers = 1;/* TD5RE_AI_YIELD_RACERS   1 = only a stopped RACER (traffic: the avoidance) */

static void ai_follow_read_knobs(void)
{
    if (s_fd_init) return;
    s_fd_init     = 1;
    s_fd_on       = td5_env_flag_on("TD5RE_AI_FOLLOW_DIST");
    s_fd_headway  = td5_env_int("TD5RE_AI_FOLLOW_HEADWAY",   18,  0, 200);
    s_fd_min      = td5_env_int("TD5RE_AI_FOLLOW_MIN",      400,  0, 20000);
    s_fd_lat_pct  = td5_env_int("TD5RE_AI_FOLLOW_LAT_PCT",  115, 10, 1000);
    s_fd_brake_ttc= td5_env_int("TD5RE_AI_FOLLOW_BRAKE_TTC", 26,  0, 400);
    s_fd_floor    = td5_env_int("TD5RE_AI_FOLLOW_FLOOR",     45,  0, 100);
    s_fd_yield       = td5_env_int("TD5RE_AI_YIELD_STOPPED", 1, 0, 1);      /* [round H HB] */
    s_fd_yield_vstop = td5_env_int("TD5RE_AI_YIELD_VSTOP",  30, 1, 1024);
    s_fd_yield_decel = td5_env_int("TD5RE_AI_YIELD_DECEL", 400, 50, 4000);
    s_fd_yield_racers = td5_env_int("TD5RE_AI_YIELD_RACERS", 1, 0, 1);
    TD5_LOG_I(LOG_TAG, "ai_follow: TD5RE_AI_YIELD_STOPPED=%d (brake by stopping distance for a car under %d u/t, "
              "decel %.2f u/t^2)", s_fd_yield, s_fd_yield_vstop, s_fd_yield_decel / 100.0);
    TD5_LOG_I(LOG_TAG, "ai_follow_dist: %s (TD5RE_AI_FOLLOW_DIST) headway=%d ticks min=%d "
              "lat=%d%% brake_ttc=%d floor=%d%%",
              s_fd_on ? "ON (bumper gap in world units)" : "OFF (master span-gap rule)",
              s_fd_headway, s_fd_min, s_fd_lat_pct, s_fd_brake_ttc, s_fd_floor);
}

/* Body half-extents of a slot, model units. Falls back to the measured stock car
 * (632 x 1452) when the collision box is not bound yet, so the rule still has a
 * sane scale on the first ticks of a race. */
static void ai_follow_extent(char *actor, double *half_w, double *half_len)
{
    int32_t hw = 0, hl = 0;
    if (actor && td5_physics_actor_body_extent((const TD5_Actor *)actor, &hw, &hl)) {
        *half_w = (double)hw; *half_len = (double)hl;
    } else {
        *half_w = 316.0; *half_len = 726.0;
    }
}

/* The nearest car genuinely IN FRONT of `slot`, measured in the road frame.
 * Writes the bumper-to-bumper clearance (model units, negative when the bodies
 * already overlap) and that car's longitudinal speed. Returns its slot, or -1.
 * Candidates are the same peer set the span-gap rule scans (present, same
 * traffic partition, within [-1 .. lookahead] spans), so this cannot react to a
 * car on an unrelated part of the track. */
static int ai_follow_nearest(int slot, int span_raw, int span_count, int lookahead, int far_la,
                             double *out_clear, int32_t *out_peer_v)
{
    char *self = actor_ptr(slot);
    double fx, fz, flen, lx, lz, ex, ez, w;
    double ox, oz, hw_s, hl_s;
    int ps[SMART_PATH_MAX];
    int best = -1, i, n;
    double best_clear = 0.0;
    const int pathmode = ai_corr_slot_on(slot);

    if (!self || span_count <= 0) return -1;
    if (pathmode) smart_build_path(slot, span_raw, span_count, 4, ps);
    if (pathmode ? !smart_forward_dir_p(ps[0], ps[1], span_count, &fx, &fz, &flen)
                 : !smart_forward_dir(span_raw, span_count, &fx, &fz, &flen)) return -1;
    if (!smart_span_frame(((span_raw % span_count) + span_count) % span_count,
                          &lx, &lz, &ex, &ez, &w)) return -1;

    ox = (double)(ACTOR_I32(self, ACTOR_WORLD_POS_X) >> 8);
    oz = (double)(ACTOR_I32(self, ACTOR_WORLD_POS_Z) >> 8);
    ai_follow_extent(self, &hw_s, &hl_s);

    n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (i = 0; i < n; i++) {
        char *a;
        double px, pz, dx, dz, lon, lat, hw_p, hl_p, clear;
        int gap;
        if (i == slot) continue;
        if (td5_ai_traffic_pair_blocked(slot, i)) continue;
        if (!ai_peer_is_present(i)) continue;
        a = actor_ptr(i);
        if (!a) continue;
        gap = smart_span_gap(span_raw, (int)ACTOR_I16(a, ACTOR_SPAN_RAW), span_count);
        if (gap < -1 || gap > (far_la > lookahead ? far_la : lookahead)) continue;
        if (gap > lookahead) {   /* [round H HB] past the follow scan: only a stopped car (yield) */
            int32_t pv = ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED);
            if (s_fd_yield_racers && i >= g_traffic_slot_base) continue;
            if (pv < 0) pv = -pv;
            if ((double)pv / 256.0 >= (double)s_fd_yield_vstop) continue;
        }
        px = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_X) >> 8);
        pz = (double)(ACTOR_I32(a, ACTOR_WORLD_POS_Z) >> 8);
        dx = px - ox; dz = pz - oz;
        lon = dx * fx + dz * fz;          /* >0: ahead of us along the road */
        lat = dx * ex + dz * ez;          /* across the road                */
        if (lon <= 0.0) continue;         /* level or behind: not ours to follow */
        ai_follow_extent(a, &hw_p, &hl_p);
        if (fabs(lat) > (hw_s + hw_p) * (double)s_fd_lat_pct / 100.0) continue;
        clear = lon - (hl_s + hl_p);
        if (best < 0 || clear < best_clear) { best = i; best_clear = clear; }
    }
    if (best < 0) return -1;
    *out_clear  = best_clear;
    *out_peer_v = ACTOR_I32(actor_ptr(best), ACTOR_LONGITUDINAL_SPEED);
    return best;
}

/* Ease / brake for the car in front. Returns 1 when one was found (whether or
 * not the command changed), 0 when the road ahead is clear -- the same answer
 * the span-gap rule's `have` flag gives, so the caller's early-out is unchanged. */
static int ai_follow_apply(int slot, char *actor, int span_raw, int span_count,
                           int lookahead, int aggression)
{
    double clear = 0.0, v, vp, dv, want, hf, r, f;
    int32_t peer_v = 0, self_speed;
    int16_t thr;
    int far_la = 0, peer;
    self_speed = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    v  = (double)self_speed / 256.0;
    const int yield = s_fd_yield && slot >= 0 && slot < g_traffic_slot_base;   /* [round H HB] racers only */
    if (yield && v > 0.0) {   /* [round H HB] scan as far as my stopping distance reaches (1500-unit spans) */
        const double a = (double)s_fd_yield_decel / 100.0;
        far_la = (int)((v * v / (2.0 * a) + (double)s_fd_min) / 1500.0) + 1;
        if (far_la > 24) far_la = 24;
    }
    peer = ai_follow_nearest(slot, span_raw, span_count, lookahead, far_la, &clear, &peer_v);
    if (peer < 0) return 0;

    vp = (double)peer_v / 256.0;
    dv = v - vp;                                   /* >0 = closing */
    if (v <= 0.0) return 1;                        /* stopped / reversing: nothing to ease */

    /* [round H HB] a stopped car in my lane: brake by stopping distance (see TD5RE_AI_YIELD_STOPPED) */
    if (yield && dv > 0.0 && fabs(vp) < (double)s_fd_yield_vstop &&
        !(s_fd_yield_racers && peer >= g_traffic_slot_base)) {
        const double a = (double)s_fd_yield_decel / 100.0;
        const double stop = (v * v - vp * vp) / (2.0 * a) + (double)s_fd_min;
        if (clear < stop) {
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
            if ((g_ai_frame_counter % 60u) == 0u)
                TD5_LOG_I(LOG_TAG, "follow_yield: slot=%d span=%d peer=%d clear=%.0f stop=%.0f v=%.0f peer_v=%.0f",
                          slot, span_raw, peer, clear, stop, v, vp);
            return 1;
        }
    }

    /* Aggression shortens the headway the same way the span rule shortened
     * `desired`: clean keeps a bigger cushion, aggressive tucks in. */
    hf = (aggression <= 0) ? 1.25 : (aggression >= 2 ? 0.85 : 1.0);
    want = (double)s_fd_min + v * (double)s_fd_headway * hf;
    if (want < 1.0) want = 1.0;

    /* Brake when the bodies would meet within BRAKE_TTC ticks at the current
     * closing speed, or when they already touch and we are still closing. */
    if (dv > 0.0 && (clear <= 0.0 || clear < dv * (double)s_fd_brake_ttc)) {
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
        ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
        if ((g_ai_frame_counter % 60u) == 0u)
            TD5_LOG_I(LOG_TAG, "follow_brake: slot=%d span=%d peer=%d clear=%.0f "
                      "closing=%.0f u/tick ttc=%.1f ticks",
                      slot, span_raw, peer, clear, dv, clear > 0.0 ? clear / dv : 0.0);
        return 1;
    }
    if (clear >= want) return 1;                   /* enough room: leave the throttle alone */

    thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
    if (thr <= 0) return 1;                        /* already coasting/braking */
    r = clear / want;
    if (r < 0.0) r = 0.0;
    if (r > 1.0) r = 1.0;
    f = (double)s_fd_floor / 100.0 + (1.0 - (double)s_fd_floor / 100.0) * r;
    ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)((double)thr * f);
    if ((g_ai_frame_counter % 60u) == 0u)
        TD5_LOG_I(LOG_TAG, "follow_ease: slot=%d span=%d peer=%d clear=%.0f want=%.0f "
                  "v=%.0f peer_v=%.0f thr %d->%d",
                  slot, span_raw, peer, clear, want, v, vp,
                  (int)thr, (int)ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER));
    return 1;
}

/* Speed brain (car-following): after route_threshold sets throttle, if a car
 * we can't yet clear sits ahead in our corridor and we're closing, ease the
 * throttle (or brake when very close). Never raises throttle. */
/* ===== [round Z ZC] LINE SPEED ==============================================
 * The speed the racing line allows at the car's span (td5_ai_line_speed: the
 * line-radius corner speed, planned backwards over the braking distance to
 * every corner ahead), scaled by the car's skill. Compared with the car's speed
 * ALONG the track (fwd_comp, units/tick), the same quantity the authored coast
 * gate (route byte 2, td5_ai_update_route_threshold) uses.
 *   pre:  where the authored gate coasted the car but the line allows more,
 *         restore the faithful throttle command (the rubber-band bias), so the
 *         line, not the authored threshold, decides the corner speed. Speed
 *         mode 0 skips this (cap only).
 *   cap:  runs LAST (after car following and the corridor governor): over the
 *         line speed lift, well over brake, near it taper. Only ever lowers.
 * Ring spans only (a branch road has no line); not while a fork pull holds the
 * car on a fork anchor. */
static int ai_line_owns_speed(int slot, int span_raw)
{
    int ring = td5_track_get_ring_length();
    if (!td5_ai_line_active() || td5_ai_line_speed_mode() == 2) return 0;
    if (slot < 0 || slot >= g_traffic_slot_base) return 0;
    if (ring > 0 && span_raw >= ring) return 0;
    return 1;
}

/* [round G GC item 2] RAIN for the AI. The AI never drives at its grip limit (UpdateAIVehicleDynamics' clamp is
 * never reached on a road), so a wet factor in the physics changes no AI lap: all-AI races gave the same tick hash at
 * 85% and 100%. Like the city's AI (td5_roam_ai.c scales its lateral accel by the grip), the line's corner speeds go
 * down by sqrt(grip) in the rain (v = sqrt(a R)); a span the line lets run at full speed stays at full speed.
 * TD5RE_RAIN_AI_CORNER (1 = on, the default since round G GC2 item 7; 0 = off). */
static double ai_rain_corner_scale(double v)
{
    static int s_on = -1;
    int pct;
    if (s_on < 0) {
        s_on = td5_env_int("TD5RE_RAIN_AI_CORNER", 1, 0, 1);   /* [round G GC2 item 7] on */
        TD5_LOG_I(LOG_TAG, "rain_ai_corner: TD5RE_RAIN_AI_CORNER=%d (1 = the racing line's corner speeds x sqrt(wet grip))", s_on);
    }
    if (!s_on || v >= 1024.0 * 0.99) return v;
    pct = td5_weather_grip_pct();
    if (pct >= 100) return v;
    return v * sqrt((double)pct / 100.0);
}

static double ai_line_allow(int slot)
{
    char *actor = actor_ptr(slot);
    int span = (int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
    double v = td5_ai_line_speed(span);
    if (v <= 0.0) return -1.0;
    v = ai_rain_corner_scale(v);   /* [round G GC item 2] */
    return v * td5_ai_line_skill_scale(td5_ai_smart_skill(slot));
}

static void ai_line_speed_pre(int slot)
{
    char *actor = actor_ptr(slot);
    double allow, fwd;
    if (td5_ai_line_speed_mode() != 1) return;
    if (!ai_line_owns_speed(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW))) return;
    if (ACTOR_U8(actor, ACTOR_BRAKE_FLAG)) return;              /* the authored hard stop (threshold 0) stays */
    if (ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) != 0) return;   /* not coasting */
    allow = ai_line_allow(slot);
    if (allow <= 0.0) return;
    fwd = (double)g_actor_forward_track_component[slot];
    if (fwd < allow * 0.94) {
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)g_actor_route_steer_bias[slot];
        ACTOR_U8(actor, ACTOR_THROTTLE_STATE) = 0;
    }
}

static void ai_line_speed_cap(int slot)
{
    char *actor = actor_ptr(slot);
    double allow, fwd;
    int16_t thr;
    if (!ai_line_owns_speed(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW))) return;
    allow = ai_line_allow(slot);
    if (allow <= 0.0) return;
    fwd = (double)g_actor_forward_track_component[slot];
    thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
    if (fwd > allow * 1.06) {
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
    } else if (fwd > allow) {
        if (thr > 0) ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;     /* lift */
    } else if (fwd > allow * 0.94 && thr > 0) {
        const double k = (allow - fwd) / (0.06 * allow);              /* 1 at 0.94, 0 at 1.0 */
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)((double)thr * k);
    }
}

/* ===== [round I ID item 1] CREST SPEED CAP ==================================
 * The speed td5_ai_crest_speed allows at the car's RAW span (ring and corridors: a corridor has no racing line), so a
 * jump off a crest lands and settles before the next hazard (td5_ai_line.c, CREST SPEED LIMIT). Compared with the
 * car's own forward speed. Runs LAST, after the line cap, and only ever lowers: brake well over, lift over, taper
 * near. The table is built on the first tick of the race, when the race's gravity (difficulty) is set.
 * TD5RE_AI_CREST: 0 = off, 1 = TD6 tracks (default: where it was measured), 2 = every track. */
static int s_crest_mode = -1, s_crest_built = 0;
static void ai_crest_race_init(void)
{
    if (s_crest_mode < 0) s_crest_mode = td5_env_int("TD5RE_AI_CREST", 1, 0, 2);
    s_crest_built = 0;
    td5_ai_crest_clear();
}
static void ai_crest_speed_cap(int slot)
{
    char *actor;
    double allow, v;
    int16_t thr;
    if (s_crest_mode <= 0 || (s_crest_mode == 1 && g_active_td6_level <= 0)) return;
    if (slot < 0 || slot >= g_traffic_slot_base) return;
    if (!s_crest_built) {
        s_crest_built = 1;
        td5_ai_crest_build((int)td5_physics_dbg_get_gravity_constant(), 1);
    }
    actor = actor_ptr(slot);
    allow = td5_ai_crest_speed((int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
    if (allow <= 0.0 || allow >= 1023.0) return;
    v = (double)(ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) >> 8);
    thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
    if (v > allow * 1.06) {
        ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
    } else if (v > allow) {
        if (thr > 0) ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;     /* lift */
    } else if (v > allow * 0.94 && thr > 0) {
        const double k = (allow - v) / (0.06 * allow);                /* 1 at 0.94, 0 at 1.0 */
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)((double)thr * k);
    }
}

static void td5_ai_smart_speed_core(int slot) {
    char *actor = actor_ptr(slot);
    int span_count = td5_track_get_span_count();
    if (span_count <= 0) return;
    int span_raw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);

    float skill = td5_ai_smart_skill(slot);
    int aggression = g_td5.ini.smart_ai_aggression;
    int lookahead = 3 + (int)(skill * 5.0f);

    /* Skill -> PACE. Give higher-skill cars genuinely more speed and lower-skill
     * a touch less (~±8%), so the field has real pace differences. Without this
     * the cars equalize and drive in a fixed formation with nothing to overtake;
     * with it, faster cars catch slower ones and the overtake logic resolves the
     * pass. The gentle leash still keeps the pack from spreading too far. */
    {
        int16_t thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
        if (thr > 0) {
            double f = 0.96 + (double)skill * 0.08;     /* ~±4%: variation, not field-spread */
            /* Do NOT add corner-entry speed: on a sharp bend cap the boost so a
             * fast car can't overcook into the wall (Newcastle span ~137). The
             * low-skill REDUCTION still applies (slower = safer into a corner). */
            if (f > 1.0) {
                int hs = (span_raw + 7) % span_count;
                if (ai_corr_slot_on(slot)) {          /* [R1016 K] the span 7 ahead ON THE PATH */
                    int ps[8];
                    smart_build_path(slot, span_raw, span_count, 8, ps);
                    hs = ps[7];
                }
                int hd = (td5_track_get_primary_route_heading(hs)
                          - td5_track_get_primary_route_heading(span_raw)) & 0xFFF;
                if (hd > 0x800) hd -= 0x1000;
                if (hd < 0) hd = -hd;
                if (hd > 0x140) f = 1.0;            /* ~28° bend ahead → no boost */
            }
            int v = (int)((double)thr * f);
            if (v > 0x7FFF) v = 0x7FFF;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)v;
        }
    }

    /* RAY BRAIN corner governor + wall safety. Only ever LOWERS the command
     * (fast-out is automatic: no bend ahead -> cap 1.0 -> no change), so the
     * faithful throttle ceiling is preserved. */
    if (g_td5.ini.smart_ai_rays) {
        SmartCorner co; SmartSense se;
        smart_corner_eval(slot, span_raw, span_count, 0.5, skill, &co);
        smart_sense(slot, span_raw, span_count, skill, &se);
        int16_t thr0 = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
        int32_t self_speed = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);

        if (se.wall_imminent && self_speed > 0x4000) {
            /* aimed at a wall while moving -> brake to stay off the boundary */
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE)   = 1;
            if ((g_ai_frame_counter % 60u) == 0u)
                TD5_LOG_I(LOG_TAG, "smart_ray_wall: slot=%d brake front=%.0f v=%d",
                          slot, se.front_clear, (int)self_speed);
        } else if (co.speed_cap < 0.999 && thr0 > 0 &&
                   !(td5_ai_line_speed_mode() == 1 && ai_line_owns_speed(slot, span_raw)) &&
                   co.apex_d <= (4 + (int)(skill * 6.0f))) {
            /* slow-in: ease toward the corner cap before the apex */
            int v = (int)((double)thr0 * co.speed_cap);
            /* [round H HA step 1] The cap scales the THROTTLE whatever the speed, so a car that is already crawling
             * (stopped by a wall or a car before a sharp bend) pulls away on 27..60% throttle: London main 454-459,
             * slot 3: 8..15 u/t for 430 ticks at throttle 68..156 of 256. Below TD5RE_AI_CORNER_CAP_MIN_V u/t
             * (100; no corner on a shipped track is slower: the slowest racing-line speed is 160) the cap does
             * not cut the throttle. 0 = always cut (master). TD6 tracks only, where it was measured: it also acts at
             * every race start (cap 0.99 at 0 u/t), and on Newcastle that 1% of launch throttle turned
             * zc-smart-newcastle-shipped from 0 stalls into a 4-car pile-up at 375-388 on the default seed.
             * TD5RE_AI_CORNER_CAP_MIN_V_TD5=1 applies it on TD5 and generated tracks too. */
            static int s_cap_min_v = -1, s_cap_min_td5 = 0;
            if (s_cap_min_v < 0) {
                s_cap_min_v = td5_env_int("TD5RE_AI_CORNER_CAP_MIN_V", 100, 0, 2000);
                s_cap_min_td5 = td5_env_int("TD5RE_AI_CORNER_CAP_MIN_V_TD5", 0, 0, 1);
                TD5_LOG_I(LOG_TAG, "smart_ray_corner: no throttle cut under %d u/t on %s (TD5RE_AI_CORNER_CAP_MIN_V, _TD5=%d)",
                          s_cap_min_v, s_cap_min_td5 ? "every track" : "TD6 tracks", s_cap_min_td5);
            }
            if (s_cap_min_v > 0 && (g_active_td6_level > 0 || s_cap_min_td5) && self_speed >= 0 &&
                (self_speed >> 8) < s_cap_min_v) {
                if ((g_ai_frame_counter % 60u) == 0u)
                    TD5_LOG_I(LOG_TAG, "smart_ray_corner: slot=%d cap=%.2f not applied at %d u/t (crawl)", slot, co.speed_cap,
                              (int)(self_speed >> 8));
                v = (int)thr0;
            }
            if (v < 0) v = 0;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)v;
            if (co.speed_cap < 0.55 && self_speed > 0xA000 && co.apex_d <= 2) {
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG)     = 1;
                ACTOR_U8(actor, ACTOR_THROTTLE_STATE) = 1;
            }
            if ((g_ai_frame_counter % 60u) == 0u)
                TD5_LOG_I(LOG_TAG, "smart_ray_corner: slot=%d cap=%.2f apex=%d sharp=%.2f thr %d->%d",
                          slot, co.speed_cap, co.apex_d, co.sharpness, (int)thr0, v);
        }
    }

    int L = td5_track_get_span_lane_count(span_raw);
    if (L < 1) L = 1;
    double lane_w = 1.0 / (double)L;
    double u_self = smart_actor_u(actor, span_raw);

    SmartBlocker bl[TD5_MAX_TOTAL_ACTORS];
    int nb = smart_gather_blockers(slot, span_raw, span_count, lookahead,
                                   bl, TD5_MAX_TOTAL_ACTORS);
    int nearest_gap = 99; int32_t peer_speed = 0; int have = 0;
    int peer_slot = -1; double peer_du = 0.0;   /* [DIAG 2026-08-15] who / how far abeam */
    for (int k = 0; k < nb; k++) {
        if (bl[k].gap < 0) continue;
        double du = bl[k].u - u_self; if (du < 0) du = -du;
        if (du < lane_w * 0.8 && bl[k].gap < nearest_gap) {
            nearest_gap = bl[k].gap; peer_speed = bl[k].speed; have = 1;
            peer_slot = bl[k].slot; peer_du = du;
        }
    }

    /* Branch-road ADAPT: a car that wandered onto a branch must keep driving it
     * out, not sit there. If the road ahead is clear, override any brake/coast
     * the route-threshold left and commit a forward throttle. (Car-following
     * below still slows it if a peer is genuinely close in the same lane.) */
    {
        int rl = td5_track_get_ring_length();
        if (rl > 0 && span_raw >= rl && (!have || nearest_gap > 2)) {
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE) = 0;
            int16_t thr_b = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);
            if (thr_b <= 0x40) {               /* coasting/braking → drive */
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xA0;
                if ((g_ai_frame_counter % 60u) == 0u)
                    TD5_LOG_I(LOG_TAG, "smart_branch_drive: slot=%d span=%d thr %d->0xA0 (adapt)",
                              slot, span_raw, (int)thr_b);
            }
        }
    }

    /* [ROUND 1028 S] The follow decision: world-unit clearance + closing speed
     * (see the TD5RE_AI_FOLLOW_DIST block above) instead of the span count.
     * Both arms answer the same question -- "is there a car in front of me?" --
     * so the early-out below is the same shape either way. */
    ai_follow_read_knobs();
    if (s_fd_on) {
        if (!ai_follow_apply(slot, actor, span_raw, span_count, lookahead, aggression))
            return;
    } else {

    if (!have) return;

    int32_t self_speed = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    int desired = 2 - aggression;            /* clean=2 realistic=1 aggressive=1 (follow close) */
    if (desired < 1) desired = 1;
    int16_t thr = ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER);

    /* [GAP>=1 2026-08-15] Only ease the throttle for a peer genuinely AHEAD.
     * smart_span_gap returns >0 for "ahead", so gap==0 is a car on the SAME
     * span — level with us, not in front. Easing for it cannot help us past it,
     * and when two cars are level it is mutual: whichever is momentarily faster
     * takes the cut (floor 0.66), drops behind, and then the other takes it, so
     * the pair ratchets each other down. MEASURED on Pelton (TD6 slot 26) with
     * per-peer logging: slots 4<->5 easing off each other continuously, peer_v
     * driven NEGATIVE (-85, -432, -1389) while grinding together.
     *
     * MEASURED EFFECT (Pelton, pinned seed, same 30s window): slot 3 freed
     * outright — avg speed 48148 -> 66297 (+38%), spans reached 410 -> 448,
     * finishing with the leaders (449/449) which were themselves unchanged.
     * Slot 5 avg speed 2520 -> 7121.
     *
     * SCOPE / WHAT THIS IS NOT: the level pair here are in genuine physical
     * contact (V2V fires at ~1096 apart, and their collision half-diagonals sum
     * to ~1502, so they really are overlapping — the collision radius was
     * checked and tracks each car's own box at a ratio of 1.02-1.07, i.e. it is
     * correct). So this does NOT fix the underlying grind, and slots 4/5 still
     * trail. It removes one self-reinforcing throttle cut that was making a real
     * problem worse. Validated on ONE track, one seed; this path is shared with
     * traffic, cop chases and split-screen. */
    if (nearest_gap >= 1 && nearest_gap <= desired && self_speed > peer_speed) {
        if (nearest_gap <= 1 && (self_speed - peer_speed) > 0x6000) {
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG)     = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            ACTOR_U8(actor, ACTOR_THROTTLE_STATE) = 1;
        } else if (thr > 0) {
            double f = (double)nearest_gap / (double)(desired + 1);
            if (f < 0.66) f = 0.66;   /* follow close, keep pace; light contact OK */
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)((double)thr * f);
        }
        if ((g_ai_frame_counter % 60u) == 0u) {
            TD5_LOG_I(LOG_TAG, "smart_follow: slot=%d gap=%d desired=%d "
                      "self_v=%d peer_v=%d thr0=%d peer_slot=%d peer_du=%.3f lane_w=%.3f",
                      slot, nearest_gap, desired,
                      (int)self_speed, (int)peer_speed, (int)thr,
                      peer_slot, peer_du, lane_w);
        }
    }

    }   /* end of the TD5RE_AI_FOLLOW_DIST=0 (master span-gap) arm */
}

/* [R1016 K] The corridor speed governor runs LAST: the branch-road ADAPT block above
 * forces a coasting car on any corridor back to throttle 0xA0 with the brake off, which
 * would silently undo a governor that ran before it. */
static void td5_ai_smart_speed(int slot) {
    ai_line_speed_pre(slot);
    td5_ai_smart_speed_core(slot);
    {
        char *actor = actor_ptr(slot);
        int span_count = td5_track_get_span_count();
        if (span_count > 0)
            ai_gov_apply(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), span_count);
    }
    ai_line_speed_cap(slot);
    ai_crest_speed_cap(slot);   /* [round I ID item 1] */
}

/* Gentle symmetric catch-up leash. Returns 1 and writes *out_modifier to be
 * used in place of the faithful rubber-band modifier; 0x100-modifier becomes
 * the throttle bias, so behind→boost / ahead→trim, capped to a small band. */
static int td5_ai_smart_leash_modifier(int slot, int32_t delta, int32_t *out_modifier) {
    (void)slot;
    /* [CATCHUP LEVELS 2026-09-29] The leash follows the CATCHUP row instead of
     * having a second, invisible strength dial. [GameOptions]SmartAILeash is now
     * an explicit OVERRIDE: -1 (the default) = follow CATCHUP, 0..9 = pin the
     * leash. Level 0..3 maps onto the old 0..9 scale x3, so the shipped default
     * (CATCHUP = LOW = 1) lands on 3 — exactly the value SmartAILeash defaulted
     * to before, i.e. no behaviour change at the default settings. */
    int s = g_td5.ini.smart_ai_leash;
    if (s < 0) {
        s = td5_ai_get_catchup_level() * 3;
        if (s > 9) s = 9;
    }
    if (s <= 0) { *out_modifier = 0; return 1; }   /* leash off → pure skill */
    int32_t range = 0x40;
    int32_t d = delta;
    if (d >  range) d =  range;
    if (d < -range) d = -range;
    int32_t maxmod = (0x30 * s) / 9;               /* up to ~0x30 (~19%) */
    *out_modifier = (d * maxmod) / range;          /* symmetric, signed */
    return 1;
}

/* [DIAG 2026-07-07] Verbose traffic tracing (lane oscillation + freeze onset).
 * Default OFF; set TD5RE_TRAFFIC_DIAG=1 to enable. Zero cost when off. */
 int traffic_diag_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_off("TD5RE_TRAFFIC_DIAG"); }
    return s;
}

/* [FIX 2026-07-07] Lane-change hysteresis. Diag proved the chooser re-scores
 * every tick with no commitment (398 flips; cars alternating lanes every ~2
 * ticks) — the "abrupt lane change" symptom. Default ON: once a car commits to a
 * target lane it HOLDS it until a different lane beats the committed lane's score
 * by MARGIN and a per-slot COOLDOWN has lapsed. Port-only (smart-traffic path);
 * TD5RE_TRAFFIC_LANE_HYST=0 restores the old per-tick behaviour. */
static int traffic_lane_hyst_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_TRAFFIC_LANE_HYST"); }
    return s;
}
static int traffic_lane_hyst_margin(void) {   /* score units a rival lane must win by */
    static int v = -1;
    if (v < 0) { v = td5_env_int("TD5RE_TRAFFIC_LANE_MARGIN", 3, 0, 50); }
    return v;
}
static int traffic_lane_hyst_cooldown(void) { /* ticks between committed changes */
    static int v = -1;
    if (v < 0) { v = td5_env_int("TD5RE_TRAFFIC_LANE_COOLDOWN", 24, 0, 300); }
    return v;
}

/* Traffic lane brain: score lanes by surface, occupancy ahead, wall, and
 * change-cost; return the best, clamped to a ±1 lane step so the change is
 * gradual (a multi-lane jump would slam the steering cascade). */
 int td5_ai_smart_traffic_lane(int slot, int target_span, int lane_count,
                                     int base_sub_lane, int polarity) {
    if (lane_count <= 1) return base_sub_lane;
    if (lane_count > SMART_MAX_LANES) lane_count = SMART_MAX_LANES;

    /* [DRAG RACE 2026-06-30] Drag oncoming traffic never changes lanes — it holds
     * the lane it spawned in (user rule). Clamp + return the spawn lane.
     * [SP DRAG TRAFFIC 2026-08-19] Any drag race, not just MP — SP drag now has a
     * TRAFFIC option and must hold lanes the same way. */
    if (g_td5.drag_race_enabled) {
        int b = base_sub_lane;
        if (b < 0) b = 0;
        if (b >= lane_count) b = lane_count - 1;
        return b;
    }

    char *actor = actor_ptr(slot);
    int self_span  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    int span_count = td5_track_get_span_count();
    float skill = td5_ai_smart_skill(slot);
    int lookahead = 3 + (int)(skill * 4.0f);

    int base = base_sub_lane;
    if (base < 0) base = 0;
    if (base >= lane_count) base = lane_count - 1;

    /* [R3-10] Anti-pileup lane commit: while a recent jam-escape's lane bias is
     * live (set by traffic_collision_escape), shift the reference lane toward the
     * cleared side so the scoring + ±1 step below actually move this car OUT of
     * the lane it kept re-jamming in, instead of the occupancy score settling it
     * right back. Deterministic (replicated escape state). */
    if (s_traffic_escape_lane_ttl[slot] > 0 && s_traffic_escape_lane[slot] != 0) {
        base += (int)s_traffic_escape_lane[slot];
        if (base < 0) base = 0;
        if (base >= lane_count) base = lane_count - 1;
    }

    int occ[SMART_MAX_LANES];
    for (int l = 0; l < lane_count; l++) occ[l] = 0;
    int n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (int i = 0; i < n; i++) {
        if (i == slot) continue;
        if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
        char *a = actor_ptr(i);
        int psp = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
        int gap = smart_span_gap(self_span, psp, span_count);
        if (gap < -1 || gap > lookahead) continue;
        int pl = (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX);
        if (pl >= 0 && pl < lane_count)
            occ[pl] += (lookahead - (gap < 0 ? 0 : gap) + 1);
    }

    double best_score = 1e18; int best = base;
    for (int l = 0; l < lane_count; l++) {
        double score = 0.0;
        if (td5_track_surface_is_slow(td5_track_get_span_lane_surface(target_span, l)))
            score += 6.0;
        score += (double)occ[l] * 1.5;
        if (l == 0 || l == lane_count - 1) score += 0.6;
        /* [AUTHORED LANES 2026-10-04] the designers' own TRAFFIC.BUS says which
         * sub-lanes carry traffic on this kind of road; penalise the ones it
         * never uses (on Moscow's 4-lane stretches that is sub-lane 0, the
         * shoulder). Weighted above the edge penalty but below the slow-surface
         * one, so it is a strong preference, not a ban. */
        if (!td5_ai_traffic_lane_is_authored(target_span, lane_count, polarity, l)) score += 3.0;
        score += (double)smart_iabs(l - base) * (1.4 - skill * 0.7);
        /* [round F FD feature 5] beside a divided stretch the road carries the stretch's split ('LDIR'): a lane of
         * the other direction is barred (seed 2029: an oncoming car waiting at a one-lane side moved into the
         * down-track lane 1 and crossed the rejoin onto the race carriageway). Elsewhere: no change. */
        {
            const int split = td5_track_span_lane_split(target_span);
            if (split >= 0 && ((l < split) != (polarity != 0))) score += 50.0;
        }
        if (score < best_score) { best_score = score; best = l; }
    }
    if (best > base + 1) best = base + 1;
    else if (best < base - 1) best = base - 1;

    /* [FIX 2026-07-07] Hysteresis: hold the previously-committed target lane
     * unless a rival lane beats it by MARGIN and the change cooldown has lapsed.
     * base_sub_lane is stale (never written back), so committing to the last
     * RETURNED lane is the stable reference — this stops the tick-to-tick flip. */
    if (traffic_lane_hyst_enabled() && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        static int      s_commit_lane[TD5_MAX_TOTAL_ACTORS];
        static uint16_t s_commit_cd[TD5_MAX_TOTAL_ACTORS];
        if (!s_ai_commit_init) {   /* [integ round Z] re-armed every race (td5_ai_init_race_actor_runtime) */
            for (int z = 0; z < TD5_MAX_TOTAL_ACTORS; z++) { s_commit_lane[z] = -1; s_commit_cd[z] = 0; }
            s_ai_commit_init = 1;
        }
        int cl = s_commit_lane[slot];
        if (cl < 0 || cl >= lane_count) cl = best;   /* first time / stale -> adopt */
        if (s_commit_cd[slot] > 0) s_commit_cd[slot]--;
        if (best != cl) {
            /* Recompute the committed lane's score from the same terms. */
            double cl_score = 0.0;
            if (td5_track_surface_is_slow(td5_track_get_span_lane_surface(target_span, cl)))
                cl_score += 6.0;
            cl_score += (double)occ[cl] * 1.5;
            if (cl == 0 || cl == lane_count - 1) cl_score += 0.6;
            if (!td5_ai_traffic_lane_is_authored(target_span, lane_count, polarity, cl)) cl_score += 3.0;
            cl_score += (double)smart_iabs(cl - base) * (1.4 - skill * 0.7);
            if (s_commit_cd[slot] > 0 ||
                (cl_score - best_score) < (double)traffic_lane_hyst_margin()) {
                best = cl;                                   /* hold the commit */
            } else {
                s_commit_cd[slot] = (uint16_t)traffic_lane_hyst_cooldown();
            }
        }
        s_commit_lane[slot] = best;
    }

    if (best != base && (g_ai_frame_counter % 90u) == 0u)
        TD5_LOG_I(LOG_TAG, "smart_traffic_lane: slot=%d base=%d -> %d "
                  "(lanes=%d tspan=%d)", slot, base, best, lane_count, target_span);

    /* [DIAG] Lane-oscillation tracker: the chooser re-scores every tick with no
     * hysteresis, and base_sub_lane is stale (never written back), so the chosen
     * lane can flip tick-to-tick. Log every flip with a running per-slot count —
     * a rapidly climbing 'flips' number over a short window IS the "abrupt lane
     * change" symptom. Includes the occupancy vector so the driving score is
     * visible. */
    if (traffic_diag_enabled() && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        static int      s_last_lane[TD5_MAX_TOTAL_ACTORS];
        static uint32_t s_lane_flips[TD5_MAX_TOTAL_ACTORS];
        static int      s_ll_init = 0;
        if (!s_ll_init) {
            for (int z = 0; z < TD5_MAX_TOTAL_ACTORS; z++) s_last_lane[z] = -1;
            s_ll_init = 1;
        }
        if (s_last_lane[slot] >= 0 && s_last_lane[slot] != best) {
            s_lane_flips[slot]++;
            TD5_LOG_I(LOG_TAG,
                "traffic_diag LANE-FLIP: slot=%d %d->%d flips=%u base=%d(stale) "
                "lanes=%d occ=[%d,%d,%d,%d] tspan=%d",
                slot, s_last_lane[slot], best, s_lane_flips[slot], base, lane_count,
                (lane_count > 0 ? occ[0] : 0), (lane_count > 1 ? occ[1] : 0),
                (lane_count > 2 ? occ[2] : 0), (lane_count > 3 ? occ[3] : 0),
                target_span);
        }
        s_last_lane[slot] = best;
    }
    return best;
}

/* Traffic car-following: scale the cruise throttle down when a car sits close
 * ahead in the same lane. Returns a 0..256 fixed-point scale. */
 int td5_ai_smart_traffic_cruise_scale(int slot) {
    char *actor = actor_ptr(slot);
    int span_count = td5_track_get_span_count();
    int self_span = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    int self_lane = (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
    int n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    int nearest = 99;
    for (int i = 0; i < n; i++) {
        if (i == slot) continue;
        if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
        char *a = actor_ptr(i);
        if ((int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX) != self_lane) continue;
        int gap = smart_span_gap(self_span, (int)ACTOR_I16(a, ACTOR_SPAN_RAW), span_count);
        if (gap >= 0 && gap < nearest) nearest = gap;
    }
    if (nearest <= 1) return 96;    /* ~0.375x */
    if (nearest == 2) return 176;   /* ~0.69x  */
    if (nearest <= 4) return 224;   /* ~0.875x */
    return 256;                     /* clear   */
}

void td5_ai_update_track_behavior(int slot) {
    int32_t *rs = route_state(slot);
    char *actor  = actor_ptr(slot);
    int32_t heading, route_heading, hdelta;
    int threshold_result;
    int32_t steer_weight;

    /* Pool9 pilot capture: entry snapshot before any state mutation. */

    /* Calls-trace probe: capture entry state per slot per tick.
     * Hooks YAML: re/trace-hooks/tick0_ai_chain.yaml
     * Original RVA: 0x00434FE0 UpdateActorTrackBehavior
     * Args layout: slot, steer_cmd, yaw_accum, span_norm, vlong, encounter_steer, throttle_byte, brake_flag */
    TD5_TRACE_CALL_ENTER("ai_track_behavior",
        slot,
        ACTOR_I32(actor, ACTOR_STEERING_CMD),
        ACTOR_I32(actor, ACTOR_YAW_ACCUM),
        (int32_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED),
        ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED),
        (int32_t)ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER),
        (int32_t)ACTOR_U8(actor, ACTOR_THROTTLE_STATE),
        (int32_t)ACTOR_U8(actor, ACTOR_BRAKE_FLAG));

    /* Time trial used to skip AI track behavior entirely (slot 0 was assumed
     * human). With PlayerIsAI=1 we deliberately route slot 0 through the AI,
     * so the gate is removed — racer_count is already 1 in TT, so only slot 0
     * reaches this function anyway. */

    /* AI probe (debug-level): state matching frida_ai_probe.js for side-by-side
     * diff. Keep at TD5_LOG_D to avoid flooding INFO logs. Match fields with
     * tools/frida_ai_probe.js UAB onLeave sample. */
    TD5_LOG_D(LOG_TAG, "ai_probe: slot=%d yaw=%d steer=%d wx=%d wz=%d lspd=%d ld=%d rd=%d",
              slot,
              ACTOR_I32(actor, ACTOR_YAW_ACCUM),
              ACTOR_I32(actor, ACTOR_STEERING_CMD),
              ACTOR_I32(actor, offsetof(TD5_Actor, world_pos.x)),
              ACTOR_I32(actor, offsetof(TD5_Actor, world_pos.z)),
              ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED),
              rs[RS_LEFT_DEVIATION], rs[RS_RIGHT_DEVIATION]);

    /* [STALL DIAG 2026-10-08] DEV-ONLY, env-gated, zero cost when off. A car
     * that sits at the +-0x18000/0x19000 steering clamp forever can mean two
     * very different things: a LIVE script holding it there, or a STALE value
     * that nothing rewrites any more. The first is a latch to bound, the second
     * is a missing write -- and guessing between them has already cost one
     * wrong attribution this round. This prints, for any slow car, who is
     * holding the wheel: the script program + flags + countdown alongside the
     * steering command seen on ENTRY. No lines for a slot at all means this
     * function is not running for it. TD5RE_STALL_DIAG=1. */
#ifndef TD5RE_RELEASE
    {
        static int s_sd = -1;
        if (s_sd < 0) s_sd = td5_env_flag_off("TD5RE_STALL_DIAG");
        if (s_sd) {
            int32_t lsp = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
            int32_t alsp = lsp < 0 ? -lsp : lsp;
            if (alsp < 0x1800 && (g_ai_frame_counter % 30u) == 0u) {
                TD5_LOG_I(LOG_TAG, "stall_diag: slot=%d span=%d lspd=%d "
                          "steer_in=%d prog=%d flags=0x%X cdn=%d enc=%d brk=%d",
                          slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), (int)lsp,
                          (int)ACTOR_I32(actor, ACTOR_STEERING_CMD),
                          (int)rs[RS_SCRIPT_BASE_PTR], (unsigned)rs[RS_SCRIPT_FLAGS],
                          (int)rs[RS_SCRIPT_COUNTDOWN],
                          (int)ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER),
                          (int)ACTOR_U8(actor, ACTOR_BRAKE_FLAG));
            }
        }
    }
#endif

    /* No countdown pre-seed: the original at 0x00434FE0 has NO countdown
     * gate and NO paused-branch write of encounter_steering_cmd (+0x33E) /
     * brake_flag (+0x36D) — the cascade below reaches
     * td5_ai_update_route_threshold which writes the same
     * g_actor_route_steer_bias[slot] → encounter_steering_cmd on the
     * coasting/normal branch (see td5_ai.c:968-969). Keeping an explicit
     * pre-seed here was redundant with the original and raced with the
     * cascade output during countdown. */

    /* --- Game-type gate: scripts + misalignment-recovery only fire in SINGLE_RACE ---
     *
     * Original FUN_00434FE0 @ 0x00434FE0 has an outer
     *   if (g_selectedGameType == 0) { script-or-trigger }
     * gate at the function entry. Disassembly:
     *   0x00434FE0  MOV EAX, [0x004aaf6c]    ; g_selectedGameType
     *   0x00434FE8  TEST EAX, EAX
     *   0x00434FF2  JNZ  0x004350a5          ; jump past both inner branches
     *
     * SINGLE_RACE = 0 in TD5_GameType. For modes != SINGLE_RACE
     * (CHAMPIONSHIP, MASTERS, TT, COP_CHASE, DRAG_RACE, ...) the original
     * skips both the script-execution path and the heading-misalignment
     * recovery-script-set path, falling straight through to normal track
     * following. Without this gate, AI in non-SINGLE_RACE modes was
     * receiving recovery scripts the original never sets — the +0x4000
     * per-tick steering ramp produced wall-leaning behaviour for ~150
     * ticks regardless of contact state.
     * [CONFIRMED via Ghidra disassembly + decompilation @ 0x00434FE0]. */
    /* SmartAI: detect a branch-road span (appended detour, span_raw beyond the
     * main ring). On a branch we make the car ADAPT and drive it rather than
     * run the faithful heading-misalignment recovery, which otherwise brakes a
     * car that wandered onto a branch into a standstill — the "refuses to drive
     * the branch it entered by mistake" report (Hong Kong). */
    int smart_on_branch = 0;
    if (td5_ai_smart_active()) {
        int sr_b = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int rl_b = td5_track_get_ring_length();
        smart_on_branch = (rl_b > 0 && sr_b >= rl_b);
    }

    if (g_td5.game_type == TD5_GAMETYPE_SINGLE_RACE) {
        /* SmartAI on a branch: cancel any active recovery/brake script and skip
         * the misalignment trigger below, so the normal path drives the branch
         * route forward instead of freezing. */
        if (smart_on_branch && rs[RS_SCRIPT_BASE_PTR] != 0) {
            rs[RS_SCRIPT_BASE_PTR] = 0;
            rs[RS_SCRIPT_IP] = 0;
        }
        /* [RECOVERY WATCHDOG 2026-10-08] PORT-ONLY. Bound the INITIAL RECOVERY
         * program in time. The countdown prologue rotates A<->B and C<->D every
         * 0x96 ticks, but INIT_RECOVERY is explicitly left alone, so that one
         * program only ends when its own alignment test passes -- and its
         * flag-0x04 arm ramps STEERING_CMD by +0x4000 per tick to a hard
         * +0x19000 while it waits. At a standstill the bicycle model generates
         * no yaw torque, so the test can never pass and the car sits at full
         * lock forever. This is the same self-sustaining shape the 2026-08-15
         * arming hysteresis addressed on the ENTRY side; the hysteresis only
         * gates arming, it gives an already-armed script no way out.
         *
         * MEASURED on La Plata (geo slot 61 / level091, difficulty 0, 5
         * opponents, traffic OFF, 5303 sim ticks): slot 4 armed at span ~55,
         * then held steer=+0x19000 / throttle 255 / brake 0 with |speed|
         * oscillating 40..768 for the rest of the race -- 80.7% of its ticks at
         * the clamp -- and never passed span 200. Slot 3 spent 59.5% the same way.
         *
         * After the cap, cancel the script and release the steering. The
         * g_recovery_armed latch is deliberately LEFT SET: it only clears when
         * the heading returns inside the aligned band, so a car that is still
         * misaligned cannot immediately re-arm the same dead script, while a car
         * that genuinely recovers can arm again later.
         * TD5RE_AI_RECOVERY_MAX=0 restores the unbounded behaviour. */
        {
            static int s_rec_max = -1;
            int32_t lspd_wd  = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
            int32_t alspd_wd = lspd_wd < 0 ? -lspd_wd : lspd_wd;
            /* The latch is the FLAGS, not the program identity. MEASURED with
             * TD5RE_STALL_DIAG on the failing run: slot 4 sat at span 164 with
             * prog=1 (SCRIPT_PROG_A, NOT INIT_RECOVERY), flags=0x6, countdown
             * cycling 186->156->126->96->66, steering pinned at 102400. The
             * prologue keeps rotating A<->B so the script never ends, while
             * flag 0x04 re-slams the wheel to the clamp every tick. */
            int armed_ramp = (rs[RS_SCRIPT_BASE_PTR] != 0) &&
                             (rs[RS_SCRIPT_FLAGS] & 0x0C) != 0;
            if (s_rec_max < 0)
                s_rec_max = td5_env_int("TD5RE_AI_RECOVERY_MAX", 150, 0, 20000);
            if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
                /* Count only while BOTH hold: a ramp arm is set AND the car is
                 * below a crawl. That is the unsatisfiable case -- at a
                 * standstill the bicycle model makes no yaw torque, so the
                 * alignment test the arm waits on can never pass. An authored
                 * script arm on a MOVING car is left completely alone, which is
                 * what keeps shipped-track scripts out of scope. */
                if (armed_ramp && alspd_wd < 0x1800) {
                    if (g_recovery_ticks[slot] < 30000) g_recovery_ticks[slot]++;
                } else {
                    g_recovery_ticks[slot] = 0;
                }
                if (s_rec_max > 0 && g_recovery_ticks[slot] > s_rec_max) {
                    TD5_LOG_I(LOG_TAG, "recovery: slot=%d script ABORTED after %d "
                              "stalled ticks (watchdog, span=%d lspd=%d steer=%d "
                              "prog=%d flags=0x%X)",
                              slot, (int)g_recovery_ticks[slot],
                              (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), (int)lspd_wd,
                              (int)ACTOR_I32(actor, ACTOR_STEERING_CMD),
                              (int)rs[RS_SCRIPT_BASE_PTR],
                              (unsigned)rs[RS_SCRIPT_FLAGS]);
                    rs[RS_SCRIPT_BASE_PTR] = 0;
                    rs[RS_SCRIPT_IP]       = 0;
                    rs[RS_SCRIPT_FLAGS]    = 0;
                    ACTOR_I32(actor, ACTOR_STEERING_CMD) = 0;
                    ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)   = 0;
                    g_recovery_ticks[slot] = 0;
                }
            }
        }

        /* --- Script check: if a script is active, run it --- */
        if (rs[RS_SCRIPT_BASE_PTR] != 0) {
            int result = td5_ai_advance_track_script(rs);
            if (result == 0) {
                /* Script still running (blocking). Original 0x00435095-0x004350A3
                 * recomputes RS_TRACK_PROGRESS + RS_TRACK_OFFSET_BIAS from the
                 * actor's CURRENT span/world-pos before returning, so they don't
                 * go stale during long brake-wait or recovery scripts. */
                int span_raw  = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_RAW);
                int span_norm = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
                int32_t pos_vec[3];
                pos_vec[0] = ACTOR_I32(actor, ACTOR_WORLD_POS_X);
                pos_vec[1] = 0;
                pos_vec[2] = ACTOR_I32(actor, ACTOR_WORLD_POS_Z);
                int64_t prog64 = td5_track_compute_span_progress(span_raw, pos_vec);
                int progress = (int)(int32_t)(uint32_t)(prog64 & 0xFFFFFFFFu);
                rs[RS_TRACK_PROGRESS] = progress;
                const uint8_t *route_bytes = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
                int route_byte = 0;
                if (route_bytes && span_norm >= 0) {
                    route_byte = ai_route_byte(route_bytes, span_norm, 0);
                }
                rs[RS_TRACK_OFFSET_BIAS] =
                    td5_track_compute_signed_offset(span_raw, progress, route_byte);
                return;
            }
            /* result == 1: script complete, fall through to normal AI */
        }

        /* --- Heading misalignment trigger: start recovery script --- */
        heading = ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8;

        /* Compute route heading inline from route byte, matching original @ 0x43503A. */
        route_heading = ai_route_heading_for_actor(rs, actor);

        /* Formula: uVar3 = -(((heading - route_heading - 0x800U & 0xFFF) - 0x800 & 0xFFF) & 0xFFF) */
        {
            uint32_t adjusted = (((uint32_t)(heading - route_heading) - 0x800U) & 0xFFF);
            adjusted = (adjusted - 0x800U) & 0xFFF;
            hdelta = (int32_t)(-(int32_t)adjusted) & 0xFFF;

            /* [CONFIRMED @ 0x00434FE0] decomp: if ((800 < uVar3) && (uVar3 < 0xce0))
             * — 800 is DECIMAL (= 0x320), upper is strict <.
             *
             * Suppress the recovery-script set when route data is absent.
             * Without LEFT.TRK/RIGHT.TRK, ai_route_heading_for_actor returns
             * a hard-coded 0, which makes hdelta a function purely of actor
             * yaw + 0x800. A car spawned roughly aligned with the world axes
             * trivially falls inside (0x320, 0xCE0), firing a spurious
             * recovery-script set on the first sub-tick. orig with route data
             * loaded computes a meaningful route_heading and does NOT enter
             * recovery. */
            /* [TICK-0 SPAN-NORMALISATION GUARD 2026-08-15] Also suppress the
             * set on the very first sim tick. ai_route_heading_for_actor keys
             * off ACTOR_SPAN_NORMALIZED (+0x82), which the track walker has NOT
             * populated yet at tick 0 — it still reads 0 while ACTOR_SPAN_RAW
             * already holds the real spawn span. So the route heading is
             * sampled from span 0 instead of the car's actual span, and any
             * track whose span-0 heading differs from its grid heading trips
             * this gate on tick 0 for the whole field.
             *
             * [CONFIRMED @ Pelton (TD6 level010, slot 26), instrumented run:
             *  "recovery: slot=1 hdelta=0xB33 heading=0xE87 route=0x9BA
             *   span_norm=0 span_raw=306 tick=0" — all 5 AI, every one with
             *  span_norm=0 and a correct span_raw. Pelton's span-0 route
             *  heading is 0x9BA (2490) vs 0xE87 (3719) at span 306, so
             *  hdelta = (2490-3719)&0xFFF = 0xB32, inside (0x320,0xCE0). The
             *  recovery script latched from tick 0 and the field crawled at
             *  ~3% of racing speed. Track geometry and LEFT.TRK are both clean
             *  there (0 of 450 spans deviate >200 units), so this was never a
             *  data problem.]
             *
             * Nothing is lost by skipping tick 0: the car has not moved yet, so
             * a genuine misalignment is still caught on tick 1 with a correct
             * normalised span. The legitimate mid-race firing observed at
             * tick=605 (span_norm=299 span_raw=299) is unaffected. */

            /* [RECOVERY HYSTERESIS 2026-08-15] The original gate is a bare
             * window test, so a car hovering at the EDGE of it latches into a
             * recovery it cannot escape. Measured on Pelton: slot 4 entered at
             * hdelta=0x323 (THREE units past the 0x320 lower bound) and slot 5
             * at 0xCDE (TWO units under the 0xCE0 upper bound). Both then spent
             * ~66% of the race at full steering lock (steer=+/-73728) with speed
             * oscillating negative, while a healthy car (slot 1) never ran the
             * track script at all. The latch is self-sustaining for the reason
             * already documented on td5_ai_correct_spawn_heading: at v~0 the
             * bicycle model cannot generate yaw torque, so the script can never
             * satisfy the very condition that started it.
             *
             * Fix: two-level hysteresis. ARMING (entering recovery) needs the
             * misalignment to clear the original bounds by RECOVERY_MARGIN;
             * DISARMING only happens once the heading returns inside the
             * original aligned band. A marginal wobble can no longer trigger,
             * and while armed the gate cannot re-fire every tick. The original
             * 0x320/0xCE0 bounds still define "aligned", so a genuinely
             * spun-round car (hdelta near 0x800) arms exactly as before. */
            {
            const int32_t RECOVERY_MARGIN = 0xA0;   /* 160 units ~ 14 degrees */
            int armed_slot = (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) ? slot : -1;
            int misaligned = (hdelta > 0x320 && hdelta < 0xCE0);
            int arming     = (hdelta > (0x320 + RECOVERY_MARGIN) &&
                              hdelta < (0xCE0 - RECOVERY_MARGIN));
            /* [round I ID item 2] SIDEWAYS AT SPEED is not a spin. MEASURED (g1-branch-london-fwd, 3 seeds, dossier
             * + the "recovery:" lines): 21 of the 34 recovery scripts of the three races start on spans 484 and 688,
             * both rejoin spans (type 11). Span 484 is 279 units long and the road narrows 1107 units across it, so
             * its authored heading byte (0xDB5) is 87 degrees off the road (the cars' heading there: 0x176..0x1F6).
             * A car that comes off corridor 2264 at 380 u/t reads hdelta 0xBAA..0xC3F, the script freezes its
             * steering for 48 ticks and it drives into the right wall at 494: the "cars on the right wall after
             * rejoin 484" of round H (7 of the 12 main-road stalls left). A spinning car's speed ALONG ITS OWN
             * NOSE is near zero when it is square to the road; a car doing 150+ u/t nose-first while the table says
             * it is 56..124 degrees off the road is on a span whose heading byte is wrong. Such a reading does not
             * arm the script. Facing backwards (within 56 degrees of 0x800) arms as before at any speed.
             * TD5RE_AI_RECOVERY_SIDEWAYS: 0 = the original test alone [CONFIRMED @ 0x00434FE0], 1 = TD6 tracks
             * (default: their route tables are converted data), 2 = every track. */
            if (arming) {
                static int s_side = -1;
                int back = hdelta - 0x800;
                if (s_side < 0) {
                    s_side = td5_env_int("TD5RE_AI_RECOVERY_SIDEWAYS", 1, 0, 2);
                    TD5_LOG_I(LOG_TAG, "recovery: TD5RE_AI_RECOVERY_SIDEWAYS=%d (1 = TD6 tracks: sideways at 150+ u/t does not arm)", s_side);
                }
                if (back < 0) back = -back;
                if ((s_side >= 2 || (s_side == 1 && g_active_td6_level > 0)) && back > 0x280 &&
                    (ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) >> 8) > 150) {
                    arming = 0;
                    if ((g_td5.simulation_tick_counter % 30u) == 0u)
                        TD5_LOG_I(LOG_TAG, "recovery: slot=%d hdelta=0x%X at %d u/t on span %d: sideways at speed, not armed",
                                  slot, hdelta, (int)(ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) >> 8),
                                  (int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
                }
            }

            /* Leave the misaligned band -> clear the latch so a LATER genuine
             * misalignment can arm again. */
            if (armed_slot >= 0 && !misaligned)
                g_recovery_armed[armed_slot] = 0;

            if (rs[RS_ROUTE_TABLE_PTR] != 0 && arming
                && !smart_on_branch && g_td5.simulation_tick_counter > 0
                && (armed_slot < 0 || !g_recovery_armed[armed_slot])) {
                if (armed_slot >= 0) g_recovery_armed[armed_slot] = 1;
                TD5_LOG_I(LOG_TAG, "recovery: slot=%d hdelta=0x%X heading=0x%X route=0x%X gt=%d "
                          "span_norm=%d span_raw=%d tick=%u",
                          slot, hdelta, heading & 0xFFF, route_heading & 0xFFF,
                          (int)g_td5.game_type,
                          (int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED),
                          (int)ACTOR_I16(actor, ACTOR_SPAN_RAW),
                          (unsigned)g_td5.simulation_tick_counter);
                /* [PRECISE-PORT D1 narrowed 2026-05-14, pool9_00434FE0]:
                 * the original at 0x00435094-0x0043509F writes ONLY the two
                 * pointer fields, both with the same recovery-script pointer
                 * (DAT_00473cc8). The four extra writes (FLAGS, FIELD_3E,
                 * FIELD_43, COUNTDOWN) had no counterpart in the listing and
                 * may have over-aggressive interactions with the script VM
                 * (AdvanceActorTrackScript) which is responsible for stepping
                 * those fields itself.
                 *
                 *   MOV [EDI + 0x4afc48], 0x473cc8   ; RS_SCRIPT_BASE_PTR
                 *   MOV [EDI + 0x4afc4c], 0x473cc8   ; RS_SCRIPT_IP
                 *
                 * IMPORTANT semantic divergence vs original RS_SCRIPT_IP:
                 * the original at 0x00437405-0x0043740B dispatches opcodes via
                 *   MOV EAX, [ESI + 0xec]   ; ip = raw pointer to opcode dword
                 *   MOV ECX, [EAX]          ; *ip  (pointer-deref)
                 * so writing the program-base pointer into rs[+0xEC] means
                 * "ip points at opcode[0]". The PORT implements ip as an
                 * INTEGER INDEX and dispatches via `base[ip]` (see line ~2435).
                 * The index-equivalent of "start of program" is 0. Writing the
                 * pointer value (0x473cc8 / ~5M) here was treated as an index
                 * and crashed AdvanceActorTrackScript's `mov (%edx,%ebp,4),%eax`
                 * with EBP=ip=0x5194D8, walking off into the .rdata texture
                 * table at 0x49D1A4. Reverted to ip=0 to match port semantics. */
                rs[RS_SCRIPT_BASE_PTR] = SCRIPT_PROG_INIT_RECOVERY;
                rs[RS_SCRIPT_IP]       = 0;
                return;
            }
            }   /* recovery-hysteresis scope */
        }
    } else {
        /* Suppress compiler warnings for unused locals when the gate is closed. */
        (void)heading; (void)route_heading; (void)hdelta;
    }

    /* --- Normal AI path following --- */

    /* 1. Lateral offset targeting.
     *    SmartAI: replace the faithful nearest-peer nudge with the lane brain
     *    (surface/occupancy/wall/racing-line/branch scoring). Off → faithful. */
    if (td5_ai_smart_active()) {
        td5_ai_smart_lane_bias(slot);
    } else {
        td5_ai_update_track_offset_bias(slot);
    }

    /* 2. Look-ahead waypoint sampling + deviation computation
     *    [CONFIRMED @ 0x43523D-0x435372]
     *
     *    Original pipeline:
     *      a) Compute target span = current + 4 (wrapped by span count)
     *      b) SampleTrackTargetPoint -> world XZ of target point
     *      c) dx = (target_x - actor_x) >> 8, dz = (target_z - actor_z) >> 8
     *      d) target_angle = AngleFromVector12(dx, dz) with 4-quadrant expansion
     *      e) actor_heading = ((yaw_accum + steering_cmd) >> 8) & 0xFFF
     *      f) delta = actor_heading - target_angle
     *      g) Decompose into LEFT_DEVIATION / RIGHT_DEVIATION
     */
    {
        /* Original at 0x00435243 reads MOVSX EAX, word ptr [actor+0x82] —
         * track_span_NORMALIZED, NOT track_span_raw [CONFIRMED via Frida +
         * Ghidra round-15 audit 2026-05-03]. Port had been reading
         * +0x80 (RAW) which on Honolulu sim_tick=1 produces target_span=106
         * vs orig's 97 — a 9-span gap that drives port's 3.4× over-steer
         * and yaw_torque overshoot, and is the root cause of the
         * Honolulu rollover residual after the engine-pin fix. */
        int16_t span = ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED);
        int span_count = td5_track_get_span_count();
        /* [BRANCH AI-CRAWL FIX 2026-08-13] The +N look-ahead must wrap by the RING
         * length, NOT the physical span count. Native wraps by g_trackTotalSpanCount
         * = strip header word[1] = the RING (main racing line), while td5_track_get_
         * span_count() = s_span_count is PHYSICAL (ring + appended branch corridors).
         * On an UNbranched track physical==ring so this was invisible; on a BRANCHED
         * track physical>ring, so a car at the finish band [ring-4, ring-1] wraps to
         * ring+3 (a corridor span) instead of lap-start span 3 -> its steer target is
         * a corridor point far off-line -> the whole field crawls at the start/finish.
         * Byte-faithful to UpdateActorTrackBehavior @ 0x00434fe0. [child branch_fix.md] */
        int ring_len = td5_track_get_ring_length();
        if (ring_len <= 0) ring_len = span_count;   /* unbranched: identical */
        if (span_count > 0 && span >= 0) {
            /* (a) Target span: 4 spans ahead, then remap through junction
             * table when the actor is NOT on the LEFT.TRK (canonical) route.
             * [CONFIRMED @ 0x00435180-0x00435260] Original walks
             * g_trackStripBlobAliasJunction (= STRIP.DAT +0x14/+0x18) to jump across track
             * junctions to a physically-farther span; without this, the AI
             * target_angle is computed against a too-close point, producing
             * tiny first-tick deviations that land outside the cascade's
             * direct-add band and prevent the port from reaching the
             * saturated→wrap→stable oscillation regime the original uses.
             *
             * `is_canonical_route` = rs[RS_ROUTE_TABLE_SELECTOR] == 0
             * which the init path at td5_ai.c:573 maps to g_route_tables[0]
             * (LEFT.TRK). Original gates on pointer equality to g_activeRouteTablePtrA_left
             * (LEFT.TRK blob ptr) — same intent. */
            int is_canonical = (rs[RS_ROUTE_TABLE_SELECTOR] == 0);
            int lin_span = ((int)span + 4) % ring_len;
            int target_span = td5_track_apply_target_span_remap(lin_span, is_canonical);
            /* [R1016 K] Aim 4 spans down the car's PATH when that is not just
             * raw + 4: on a corridor (the 1:1 remap only knew the parallel main
             * span) or on the main road with a committed fork inside the window
             * (the aim now crosses into the corridor with the car). */
            if (ai_corr_slot_on(slot)) {
                int pth[10];
                int raw_i = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
                if (raw_i >= 0 && raw_i < span_count) {
                    /* 4 spans of 1500 units = 6000 units ahead; a free corridor's spans
                     * can be 2.5x longer and the aim must not jump a whole corner. */
                    int n = 0;
                    double cum = 0.0;
                    smart_build_path(slot, raw_i, span_count, 10, pth);
                    if (raw_i <= ring_len) n = 4, cum = 5900.0;   /* main road: always 4 spans */
                    while (n < 8 && cum < 5900.0) {
                        double ax, az, bx, bz;
                        if (pth[n + 1] != pth[n] + 1 ||
                            !smart_span_mid(pth[n], span_count, &ax, &az) ||
                            !smart_span_mid(pth[n + 1], span_count, &bx, &bz))
                            cum += (double)TD5_TG_SPAN_LENGTH;
                        else
                            cum += sqrt((bx - ax) * (bx - ax) + (bz - az) * (bz - az));
                        n++;
                    }
                    if (n < 1) n = 1;
                    if (raw_i > ring_len || pth[n] != raw_i + n || n != 4)
                        target_span = pth[n];
                }
            }

            /* Adaptive lookahead (solo_mode_synth slot 0 only, 2026-05-22 v2).
             *
             * Root cause from [[target-angle-wobble-finding-2026-05-22]]: in
             * dense-span curve sections (Edinburgh spans 95-99) the +4
             * lookahead lands so close to the actor that atan2 wobbles 150°+
             * tick-to-tick. Cascade hits mid-band, slams ±0x18000, car spins.
             *
             * Two-threshold design — KEY DIFFERENCE from earlier reverted
             * "Solo-mode short-span guard" which extended until dist >= 1500
             * (overshot curves, slot 0 regressed to stuck-at-span-98):
             *   - TRIGGER 200: only extend when first sample is *very* close
             *   - RELEASE 600: stop extending as soon as distance is workable
             * Narrow extension window prevents overshooting the curve.
             *
             * Probe uses lateral_bias=0 so the trigger is independent of the
             * peer-bias emulation cycle; sample for steering downstream still
             * applies the real bias. */
            if (g_td5.solo_mode_synth && slot == 0) {
                enum { TD5_ADAPTIVE_LOOKAHEAD_TRIGGER = 200,
                       TD5_ADAPTIVE_LOOKAHEAD_RELEASE = 600,
                       TD5_ADAPTIVE_LOOKAHEAD_MAX_EXTEND = 6 };
                const uint8_t *rt_probe = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
                int probe_rb = 128;
                /* [STALE SPAN GUARD 2026-10-09] lin_span is ring-modulo'd, so a
                 * stale span cannot reach here -- but the ring is the STRIP's
                 * length and some TD6-converted tracks ship LEFT/RIGHT.TRK
                 * SHORTER than the strip (Scotland/level016: 2661 rows vs 2756
                 * spans). Read through the accessor like the rest of the file. */
                if (rt_probe) probe_rb = ai_route_byte(rt_probe, lin_span, 0);
                int32_t actor_x_chk = ACTOR_I32(actor, ACTOR_WORLD_POS_X);
                int32_t actor_z_chk = ACTOR_I32(actor, ACTOR_WORLD_POS_Z);
                int target_x_probe = 0, target_z_probe = 0;
                int triggered = 0;
                if (td5_track_sample_target_point(target_span, probe_rb,
                                                   &target_x_probe, &target_z_probe, 0)) {
                    int32_t ddx = (target_x_probe - actor_x_chk) >> 8;
                    int32_t ddz = (target_z_probe - actor_z_chk) >> 8;
                    int32_t adx = ddx < 0 ? -ddx : ddx;
                    int32_t adz = ddz < 0 ? -ddz : ddz;
                    if (adx + adz < TD5_ADAPTIVE_LOOKAHEAD_TRIGGER) triggered = 1;
                }
                if (triggered) {
                    int extended = 0;
                    for (int e = 0; e < TD5_ADAPTIVE_LOOKAHEAD_MAX_EXTEND; e++) {
                        lin_span = (lin_span + 1) % ring_len;
                        target_span = td5_track_apply_target_span_remap(lin_span, is_canonical);
                        /* [STALE SPAN GUARD 2026-10-09] lin_span is ring-modulo'd, so a
                 * stale span cannot reach here -- but the ring is the STRIP's
                 * length and some TD6-converted tracks ship LEFT/RIGHT.TRK
                 * SHORTER than the strip (Scotland/level016: 2661 rows vs 2756
                 * spans). Read through the accessor like the rest of the file. */
                if (rt_probe) probe_rb = ai_route_byte(rt_probe, lin_span, 0);
                        extended = e + 1;
                        if (!td5_track_sample_target_point(target_span, probe_rb,
                                                            &target_x_probe, &target_z_probe, 0))
                            break;
                        int32_t ddx = (target_x_probe - actor_x_chk) >> 8;
                        int32_t ddz = (target_z_probe - actor_z_chk) >> 8;
                        int32_t adx = ddx < 0 ? -ddx : ddx;
                        int32_t adz = ddz < 0 ? -ddz : ddz;
                        if (adx + adz >= TD5_ADAPTIVE_LOOKAHEAD_RELEASE) break;
                    }
                    TD5_LOG_I(LOG_TAG, "adaptive_lookahead: slot=%d span=%d lin=%d tspan=%d ext=%d",
                              slot, (int)span, lin_span, target_span, extended);
                }
            }

            /* [PRECISE-PORT D4 removed 2026-05-14, pool9_00434FE0]: original
             * 0x00434FE0 does NOT write rs[RS_TRACK_PROGRESS] in the normal-AI
             * branch — that field is only written in the script-completed
             * sub-branch via ComputeTrackSpanProgress + ComputeSignedTrackOffset.
             * The port's extra td5_track_compute_spline_position(...) call here
             * corrupted RS_TRACK_PROGRESS every tick (e.g. -2081 vs orig 95 at
             * sim_tick=0), and cascaded into downstream callers that read this
             * field. The verbatim listing path simply does NOT touch it in this
             * branch. */

            /* (b) Get target world position via SampleTrackTargetPoint
             * [CONFIRMED @ 0x434800: 2-vertex interpolation with route_byte + lateral bias]
             * route_byte from route table controls left-right interpolation (0-255).
             * lateral_bias from RS_TRACK_OFFSET_BIAS applies perpendicular peer avoidance. */
            {
                int target_x = 0, target_z = 0;
                int route_byte = 128; /* default: center of span */
                int lateral_bias = rs[RS_TRACK_OFFSET_BIAS];

                /* Route byte uses PRE-junction-remap span (lin_span =
                 * current_span + 4 wrapped), NOT the post-remap target_span.
                 * [CONFIRMED @ 0x00435260-0x00435280 in FUN_00434FE0]:
                 *
                 *   iVar4 = *local_14 + 4;            // PRE-remap
                 *   if (DAT_004c3d90 <= iVar4)
                 *     iVar4 = (*local_14 - DAT_004c3d90) + 4;
                 *   FUN_00434800(iVar10,              // GEOMETRY = post-remap
                 *                (uint)*(byte *)(iVar4*3 + *piVar1),
                 *                ...);                // ROUTE_BYTE = pre-remap
                 *
                 * Geometry is sampled from the junction-aware span; lateral
                 * lane interpolation is read from the unremapped table. Using
                 * target_span here aimed the AI at the wrong lane offset on
                 * junction spans. */
                const uint8_t *route_bytes = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
                if (route_bytes) {
                    /* [STALE SPAN GUARD 2026-10-09] see the rt_probe reads above. */
                    route_byte = ai_route_byte(route_bytes, lin_span, 0);
                }
                route_byte = ai_td6_branch_rb(actor, target_span, lin_span, route_byte);   /* [round Z ZA] */
                route_byte = ai_corr_aim_rb(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), target_span, route_byte);
                route_byte = ai_corr_exit_rb(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), target_span, route_byte);   /* [round F FD] */
                (void)ai_fork_aim_frame(slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), target_span,
                                        &route_byte, &lateral_bias);          /* [R1029 W] */
                /* [round H HA step 2] LANE AIM: the lane brain's target followed lane by lane down the car's path
                 * (see the FORK GATE + LANE AIM note). Plain same-lanes road ahead on the ring keeps the aim above. */
                int lane_aimed = 0;
                ha_knobs();
                if (ha_aim_track() && td5_ai_smart_active() && slot >= 0 &&
                    slot < TD5_MAX_TOTAL_ACTORS && slot < g_traffic_slot_base) {
                    const int raw_a = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
                    double cu_a = g_smart_lane_u[slot];
                    if (raw_a >= 0 && raw_a < span_count && (int)s_cu_frame[slot] == raw_a && cu_a >= 0.0 && cu_a <= 1.0) {
                        double ln, cum = 0.0;
                        int q = raw_a, k, ch = 0, c = 0, take_lost = 0;
                        const int on_corr = raw_a >= ring_len;
                        /* A car COMMITTED to take the fork in the reach whose target lane is not in the corridor's
                         * lanes yet: followed by lane it aims down the main road and stays there unless its target
                         * gets across in time (the walker decides by sub-lane anyway). Pelton 59: pit-lane entries
                         * 4 / 4 / 2 over 3 seeds became 2 / 2 / 0. TD5RE_AI_LANE_AIM_KEEP_TAKE=1 keeps the old aim for
                         * such a car (into the corridor, the TD6 sight rule below): the entries come back (4 / 5 / 2)
                         * and so do the late swerves into corridor mouths: 7 rows x 3 seeds, branch stalls 12 -> 21,
                         * racer stall ticks 8555 -> 13579. Default 0. */
                        static int s_keep_take = -1;
                        if (s_keep_take < 0) s_keep_take = td5_env_int("TD5RE_AI_LANE_AIM_KEEP_TAKE", 0, 0, 1);
                        const int take_fork = (s_keep_take && g_smart_branch_commit_take[slot])
                                              ? (int)g_smart_branch_commit_span[slot] : -1;
                        if (cu_a < g_gate_lo[slot]) cu_a = g_gate_lo[slot];
                        if (cu_a > g_gate_hi[slot]) cu_a = g_gate_hi[slot];
                        ln = td5_track_u_to_lane(raw_a, cu_a);
                        for (k = 0; k < 4 && q >= 0; k++) {
                            const int p = q;
                            double ax, az, bx, bz;
                            q = td5_track_lane_walk(q, &ln, &c);
                            ch |= c;
                            if (q < 0) break;
                            if (p == take_fork && q == p + 1) take_lost = 1;
                            /* a corridor's spans can be half as long again as the ring's: stop at the ring's 4-span reach */
                            if (on_corr && smart_span_mid(p, span_count, &ax, &az) && smart_span_mid(q, span_count, &bx, &bz)) {
                                cum += sqrt((bx - ax) * (bx - ax) + (bz - az) * (bz - az));
                                if (k >= 1 && cum >= 5900.0) { k++; break; }
                            }
                        }
                        /* a road junction inside the reach, or the car is on a corridor; a lane that ends or begins
                         * on the ring keeps the route-byte aim (its byte is the next frame's own) */
                        if (q >= 0 && q < span_count && !take_lost && ((ch & 1) || on_corr)) {
                            int rb = (int)(td5_track_lane_to_u(q, ln) * 256.0);
                            if (rb < 10) rb = 10;
                            if (rb > 246) rb = 246;
                            target_span = q; route_byte = rb; lateral_bias = 0;
                            lane_aimed = 1;
                        }
                    }
                }
                za_knobs();
                if (s_td6_branch_sight_on && g_active_td6_level > 0) {   /* [round Z ZA] */
                    const int ring_s = td5_track_get_ring_length();
                    const int raw_s  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
                    int sx = 0, sz = 0;
                    /* A SMART car committed to TAKE the fork ahead aims INTO the branch (the
                     * jump-remapped span, its centre), as a RIGHT-table car does in the
                     * original (0x00434FE0 remaps when the table is not LEFT). Its lane pull
                     * alone aims at the high side of the MAIN span ahead and crosses the fork
                     * at the divider (London 252 -> 2163: sub-lane 3.49 of a 3-lane split).
                     * The lateral bias is a main-road offset, so it is not applied there. */
                    if (!lane_aimed && ring_s > 0 && raw_s <= ring_s && target_span <= ring_s &&
                        td5_ai_mode() != TD5_AI_MODE_CLASSIC && slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS &&
                        g_smart_branch_commit_take[slot] && g_smart_branch_commit_span[slot] >= raw_s &&
                        g_strip_span_base) {
                        const int fork = (int)g_smart_branch_commit_span[slot];
                        const int link = (int)*(const int16_t *)(const void *)
                                         ((const uint8_t *)g_strip_span_base + (size_t)fork * 0x18 + 8);
                        const int t2 = td5_track_apply_target_span_remap(lin_span, /*is_canonical=*/0);
                        if (link > ring_s && t2 >= link && t2 <= link + 8) {
                            target_span = t2; route_byte = 128; lateral_bias = 0;
                        }
                    }
                    if (ring_s > 0 && (target_span > ring_s || raw_s > ring_s) &&
                        td5_track_sample_target_point(target_span, route_byte, &sx, &sz, lateral_bias)) {
                        const int j = td5_track_td6_branch_sight(raw_s, target_span,
                                          ACTOR_I32(actor, ACTOR_WORLD_POS_X), ACTOR_I32(actor, ACTOR_WORLD_POS_Z), sx, sz);
                        if (j > ring_s && (j <= target_span || target_span <= ring_s)) { target_span = j; route_byte = 128; }
                    }
                }
                TD5_LOG_I(LOG_TAG, "route_byte_pick: slot=%d lin=%d tspan=%d rb=%d",
                          slot, lin_span, target_span, route_byte);

                if (td5_track_sample_target_point(target_span, route_byte,
                                                   &target_x, &target_z, lateral_bias)) {
                    /* [POLICE rewrite 2026-06-19] A chasing cop drives the ROUTE
                     * like a fast AI racer (NOT homing on the target's exact
                     * position — that snapped its heading into the target's rear
                     * and DISCARDED the SmartAI lane/ray avoidance, so it rammed
                     * instead of overtaking). Route-following + SmartAI
                     * avoidance + the branch-follow override + the 1.5x catch-up
                     * throttle make it close in and OVERTAKE naturally, the way
                     * an AI opponent passes a slower car. */
                    /* (c) Delta vector: target - actor, shift from 24.8 FP to integer
                     * [CONFIRMED @ 0x4352A1-0x4352C8] */
                    int32_t actor_x = ACTOR_I32(actor, ACTOR_WORLD_POS_X);
                    int32_t actor_z = ACTOR_I32(actor, ACTOR_WORLD_POS_Z);
                    int32_t dx = (target_x - actor_x) >> 8;
                    int32_t dz = (target_z - actor_z) >> 8;

                    /* target_probe: AI look-ahead target per tick.
                     * Upgraded to INFO for /fix session 1776736681 — diagnoses
                     * Moscow spin-out (dx ~5000 vs orig ~80000). Revert to
                     * TD5_LOG_D once the 15× symptom is understood. */
                    TD5_LOG_I(LOG_TAG, "target_probe: slot=%d span=%d lin=%d tspan=%d rb=%d tx=%d tz=%d dx=%d dz=%d sel=%d actor=(%d,%d)",
                              slot, (int)span, lin_span, target_span, route_byte,
                              target_x, target_z, dx, dz, (int)rs[RS_ROUTE_TABLE_SELECTOR],
                              actor_x, actor_z);

                    /* (d) Compute target angle using atan2 equivalent
                     * [CONFIRMED @ 0x4352CB-0x435336: no +0x800 on target]
                     * The yaw_accum convention (angle+0x800)<<8 creates a delta
                     * baseline of ~0x800 for aligned cars. The steering bands at
                     * 0x4340C0 are designed around this offset — L~0x7FF enters
                     * the moderate-left band which turns the car slowly, matching
                     * the original's behavior. */
                    int32_t target_angle = ai_angle_from_vector(dx, dz) & 0xFFF;
#ifndef TD5RE_RELEASE
                    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {   /* [round H HA] DEV: stall dossier */
                        g_ha_lane_dbg[slot].tang = (int16_t)target_angle; g_ha_lane_dbg[slot].tspan = (int16_t)target_span;
                    }
#endif

                    /* Solo-mode target_angle smoothing (port-only, 2026-05-22).
                     *
                     * On dense-span curves the actor frequently sits within one
                     * tick's motion of the +4 lookahead target. atan2(dx,dz) is
                     * hyper-sensitive to small position changes when dx²+dz² is
                     * small → target_angle wobbles 150°+ between consecutive
                     * ticks at the same tspan (Frida-traced Edinburgh slot 1
                     * spans 95-97: ta 0x966→0x28F→0x98E→0x2B0). The cascade
                     * can't track those swings and saturates at ±clamp.
                     *
                     * In orig 6-racer mode peer interactions shift the lateral
                     * target each tick, masking the wobble. Solo PlayerIsAI has
                     * no peers (even with the phantom-peer bias emulation
                     * above the geometry-side wobble remains), so we IIR-filter
                     * target_angle here. Wrap-aware diff handles the 0xFFF↔0
                     * crossing; alpha=1/4 is heavily smoothed (response
                     * timescale ~4 ticks @ 30Hz = ~130 ms).
                     *
                     * Strictly gated to solo_mode_synth slot 0 — 6-racer mode
                     * keeps byte-fidelity with orig 0x4352CB-0x435336.
                     */
                    if (g_td5.solo_mode_synth && slot == 0) {
                        static int32_t s_smoothed_ta = -1;
                        /* Conditional near-target smoothing. Only smooth when
                         * |dx|+|dz| < 600 in post->>8 fixed-point units. Far-
                         * target atan2 is already stable; smoothing there
                         * adds lag at sharp turns. Near-target is where the
                         * wobble cascade fires (Edinburgh slot 1 spans 95-97
                         * Frida trace). Re-entering the near band: reset
                         * smoother to current raw so we don't snap-back. */
                        int32_t abs_dx = (dx < 0) ? -dx : dx;
                        int32_t abs_dz = (dz < 0) ? -dz : dz;
                        int near_target = (abs_dx + abs_dz) < 600;

                        if (s_smoothed_ta < 0 || !near_target) {
                            s_smoothed_ta = target_angle;
                        } else {
                            int32_t diff = target_angle - s_smoothed_ta;
                            if (diff >  0x800) diff -= 0x1000;
                            if (diff < -0x800) diff += 0x1000;
                            s_smoothed_ta = (s_smoothed_ta + (diff >> 2)) & 0xFFF;
                            TD5_LOG_D(LOG_TAG, "ta_smooth: slot=%d raw=0x%X smooth=0x%X dxz=%d",
                                      slot, target_angle, s_smoothed_ta, abs_dx + abs_dz);
                            target_angle = s_smoothed_ta;
                        }
                    }

                    /* (e) Actor heading: (yaw_accum + steering_cmd) >> 8
                     * [CONFIRMED @ 0x435338-0x43534C] */
                    int32_t yaw = ACTOR_I32(actor, ACTOR_YAW_ACCUM);
                    int32_t steer = ACTOR_I32(actor, ACTOR_STEERING_CMD);
                    int32_t actor_heading = ((yaw + steer) >> 8) & 0xFFF;

                    /* (f) Delta = actor_heading - target_angle
                     * [CONFIRMED @ 0x435352] */
                    int32_t delta = actor_heading - target_angle;

                    /* (g) Decompose into left/right deviation
                     * [CONFIRMED @ 0x435354-0x435372 — formula verified
                     * faithful via raw disasm 2026-05-12]
                     *
                     * [PRECISE-PORT D2 removed 2026-05-14, pool9_00434FE0]:
                     * the prior `abs_delta < 64` clamp was an explicit
                     * workaround comment to mask a seed-progress 1-unit
                     * divergence in td5_track_compute_span_progress. The
                     * original at 0x00435354-0x00435372 has NO such clamp —
                     * the listing decomposes into the two branches below
                     * directly. Per re/analysis/precise_port_workflow.md and
                     * feedback_precise_port_over_approximation: remove the
                     * over-approximation, let the upstream divergence
                     * surface so it can be fixed at source. */
                    int32_t abs_delta = delta < 0 ? -delta : delta;
                    if (delta >= 0) {
                        rs[RS_LEFT_DEVIATION]  = 0xFFF - abs_delta;
                        rs[RS_RIGHT_DEVIATION] = delta;
                    } else {
                        rs[RS_LEFT_DEVIATION]  = abs_delta;
                        rs[RS_RIGHT_DEVIATION] = delta + 0xFFF;
                    }

                    TD5_LOG_D(LOG_TAG, "deviation: slot=%d tspan=%d ta=0x%X "
                              "hd=0x%X delta=%d L=%d R=%d",
                              slot, target_span, target_angle,
                              actor_heading, delta,
                              rs[RS_LEFT_DEVIATION], rs[RS_RIGHT_DEVIATION]);
                }
            }
        }
    }

    /* 3. Throttle/brake decision */
    threshold_result = td5_ai_update_route_threshold(slot);

    /* 3b. SmartAI: car-following speed control. Runs AFTER route_threshold has
     *     written the throttle, and only eases / brakes (never raises it), so
     *     the corner-speed governor stays the upper bound. */
    if (td5_ai_smart_active()) {
        td5_ai_smart_speed(slot);
    }

    /* 5. Steering: band-based steering-command controller.
     *
     * Faithful port of UpdateActorSteeringBias @ 0x004340C0. Writes to
     * actor+0x30C (STEERING_CMD) only, never to +0x1C4 (angular_velocity_yaw).
     * Original dispatches on threshold result:
     *   threshold != 0 → weight = 0x10000  [CONFIRMED @ 0x00435392]
     *   threshold == 0 → weight = 0x20000  [CONFIRMED @ 0x0043539F]
     *
     * Omega is NOT touched here. Angular velocity evolves from the bicycle
     * model in UpdateAIVehicleDynamics @ 0x00404EC0, which at v=0 produces
     * ~0 torque and therefore ~0 omega, so the countdown grid-hold period
     * naturally leaves actors still. */
    steer_weight = (threshold_result != 0) ? 0x10000 : 0x20000;
    steer_weight = td5_ai_td6_steer_weight(steer_weight);  /* [task#19] TD6: damp mid-band slam */
    steer_weight = ai_steer_gain_sched(slot, steer_weight); /* [R1017 S] speed-scaled loop gain */
    td5_ai_update_steering_bias(rs, steer_weight);
    ai_steer_cap_apply(slot, 1);   /* [R1017 S] speed-scaled steering authority */
    TD5_LOG_I(LOG_TAG, "track_behavior: slot=%d thr=%d weight=0x%X",
              slot, threshold_result, steer_weight);
}

/* ========================================================================
 * Special Encounter System
 *
 *   0x434DA0  UpdateSpecialTrafficEncounter
 *   0x434BA0  UpdateSpecialEncounterControl
 *
 * Slot 9 promotion: traffic slot 9 is "hijacked" when encounter conditions
 * are met. It switches from traffic AI to full racer AI.
 *
 * Lifecycle: spawn -> approach -> active -> teardown, 300-frame cooldown.
 * ======================================================================== */

/* ------------------------------------------------------------------
 * Byte-faithful port of 0x00434DA0 UpdateSpecialTrafficEncounter.
 *
 * Tracks acquisition and release of the special actor-9 traffic
 * encounter (cop / police chase NPC) in modes gated by DAT_0046320c.
 * This path is distinct from the wanted-mode flag DAT_004aaf68
 * (ENC_WANTED_MODE), which only suppresses the engine-audio
 * Start/Stop calls inside this function.
 *
 * Original-symbol mapping (TD5_d3d.exe @ 0x004XXXXX):
 *   DAT_004b05d8  gSpecialEncounterTrackedActorHandle  → g_encounter_tracked_handle
 *   DAT_004b055c  gSpecialEncounterRouteTable          (never wired to a port var; unused)
 *   DAT_004b05c0  gSpecialEncounterTrackProgress       (never wired to a port var; unused)
 *   DAT_004b0580  gSpecialEncounterSignedTrackOffset   (never wired to a port var; unused)
 *   DAT_004b05e4  encounter phase flag (0=ACQUIRE)     → g_encounter_phase_flag
 *   DAT_004b064c  g_specialEncounterCooldown           → g_encounter_cooldown
 *   DAT_004b0658  teardown secondary flag              (never wired to a port var; unused)
 *   DAT_004b0568  encounter route-table-selector ref   (never wired to a port var; unused)
 *   DAT_004afbe0  gActorSpecialEncounterActive (RS+0x80, stride 0x11c)
 *                                                       → g_encounter_active[slot]
 *   DAT_004ab18a  actor[0].span_normalized  (+0x82)
 *   DAT_004ab41c  actor[0].longitudinal_speed (+0x314)
 *   g_specialTrafficEncounter_lastSlot  actor[9].span_raw         (+0x80)
 *   g_specialTrafficEncounter_pendingFlag  actor[9].span_normalized  (+0x82)
 *   DAT_004ad2cc  actor[9].world_pos_x      (+0x1fc)  — ComputeTrackSpanProgress reads [x,_,z]
 *   DAT_004ad449  actor[9].vehicle_mode     (+0x379)
 *   DAT_004ad0d0  actor[9] base
 *   DAT_004afbc0  route_state[0][RS_FORWARD_TRACK_COMP] (slot 0)
 *   DAT_004afb6c  route_state[0][RS_ROUTE_TABLE_SELECTOR]
 *   DAT_004afb60  route_state[0][RS_ROUTE_TABLE_PTR]
 *   DAT_004aaf68  ENC_WANTED_MODE
 *
 * The port keeps g_encounter_active[] as a parallel int32 array (this
 * is what the rest of the port reads via td5_ai_is_encounter_active).
 * The original stores it inside the route_state row at RS+0x80; the
 * write effect is preserved logically.
 *
 * g_encounter_enabled is a port-only master gate fed from
 * g_td5.special_encounter_enabled. The original has no equivalent
 * gate at the function entry; the function is unconditionally called
 * by 0x00436A70 UpdateRaceActors, and the encounter system is
 * effectively idle when DAT_0046320c / DAT_004aaf68 are zero (no
 * cop slot configured). Keeping the gate here is a no-op when the
 * port mirrors the original's idle state but lets us hard-disable
 * encounters from frontend config.
 * ------------------------------------------------------------------ */

/* External symbols mapped from absolute addresses in the disassembly. */
/* DAT_004aaf68 ENC_WANTED_MODE mirror in the port lives at
 * g_td5.wanted_mode_enabled (int). Wrap it for byte-faithful naming. */
#define ENC_WANTED_MODE  (g_td5.wanted_mode_enabled)

/* Audio Start/Stop hooks — wire to ported StartTrackedVehicleAudio
 * (0x00440AB0) / StopTrackedVehicleAudio (0x00440AE0) in td5_sound.c. */
static inline void td5_enc_start_tracked_audio(int arg) {
    TD5_LOG_I(LOG_TAG, "enc_audio_start: arg=%d", arg);
    td5_sound_start_tracked_vehicle_audio(arg);
}

static inline void td5_enc_stop_tracked_audio(void) {
    TD5_LOG_I(LOG_TAG, "enc_audio_stop");
    td5_sound_stop_tracked_vehicle_audio();
}

/* Forward declaration: the deterministic-sim crash-recovery state reset
 * for actor[9]. Original is ResetVehicleActorState @ 0x00405d70.
 * Port: td5_physics.c:td5_physics_reset_actor_state(TD5_Actor *). */

/**
 * UpdateSpecialTrafficEncounter — byte-faithful port of 0x00434DA0.
 * Called from UpdateRaceActors (0x00436A70) at end of traffic loop.
 */
/* ========================================================================
 * Multi-cop chase scheduler (rewrite 2026-06-19) — replaces the original
 * single-cop, slot-9 `UpdateSpecialTrafficEncounter`. Runs once per sim tick
 * after the racer + traffic loops; deterministic (no RNG, only replicated
 * actor state) so it is lockstep-safe in netplay.
 *
 * Per cop (any traffic slot flagged at spawn):
 *   IDLE     -> acquire the first un-pursued racer that just passed it.
 *   CHASING  -> drive at the target (cop_drive); end on overtake / too-far /
 *               target-broke-down. (Driving is in ai_update_single_traffic.)
 *   PULLOVER -> force the overtaken target to brake to a full stop, then end.
 * The "force the target to a stop" is signalled via g_encounter_active[target]
 * (consumed by the human input path + the AI racer path).
 * ======================================================================== */
#ifndef TD5RE_RELEASE
void td5_ai_dev_plant_encounter(int slot) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    g_encounter_active[slot] = 1;
    TD5_LOG_W(LOG_TAG, "DEV: planted a pull-over latch on slot %d with no cop behind it", slot);
}
#endif

/* [R1026 K 2026-10-12] Safety net for the pull-over latch: g_encounter_active[slot]
 * may only be 1 while some cop is in COP_PULLOVER with that slot as its target. Any
 * other 1 is an orphan (see encounter_leak_fix_enabled) and is cleared, with a log
 * line, so a car can never be held braked by a cop that no longer exists. */
static void td5_ai_encounter_sweep_orphans(void) {
    /* [R1028 Q 2026-10-13] Transition log, OUTSIDE the leak-fix knob and ahead of
     * the sweep: every 0->1 / 1->0 of the pull-over latch, with the cop that owns
     * it and the phase it is in. The latch is written from six different sites, so
     * this one place is the only way to read its whole history from a log.
     * Grep: "pullover latch". */
    {
        static uint8_t s_prev[TD5_MAX_TOTAL_ACTORS];
        for (int slot = 0; slot < TD5_MAX_TOTAL_ACTORS; slot++) {
            uint8_t now = g_encounter_active[slot] ? 1u : 0u;
            if (now == s_prev[slot]) continue;
            s_prev[slot] = now;
            {
                int owner = -1, ophase = -1;
                for (int k = 0; k < TD5_MAX_TOTAL_ACTORS; k++)
                    if (g_cop_is_cop[k] && g_cop_target[k] == slot) { owner = k; ophase = g_cop_phase[k]; break; }
                TD5_LOG_I(LOG_TAG,
                          "pullover latch slot=%d -> %s (cop=%d phase=%d)%s",
                          slot, now ? "HELD (throttle forced off, steering still live)" : "released",
                          owner, ophase,
                          (now && owner < 0) ? "  <-- NO COP OWNS THIS LATCH" : "");
            }
        }
    }
    if (!encounter_leak_fix_enabled()) return;
    for (int slot = 0; slot < TD5_MAX_TOTAL_ACTORS; slot++) {
        int live = 0;
        if (!g_encounter_active[slot]) continue;
        for (int k = 0; k < TD5_MAX_TOTAL_ACTORS; k++) {
            if (g_cop_is_cop[k] && g_cop_phase[k] == COP_PULLOVER && g_cop_target[k] == slot) {
                live = 1;
                break;
            }
        }
        if (!live) {
            g_encounter_active[slot] = 0;
            TD5_LOG_W(LOG_TAG, "encounter latch ORPHAN cleared: slot=%d was held braked with no cop pulling it over", slot);
        }
    }
}

/* [R1028 Q 2026-10-13] Unconditional per-race clear of the pull-over latch.
 *
 * R1026 K put the clear inside cop_state_reset(), which is only ever reached from
 * td5_ai_traffic_dynamic_race_init() -- i.e. only when BOTH [Traffic] Dynamic and
 * the race's traffic option are on, and only when the race actually has traffic
 * slots (td5_ai_init_traffic_actors returns early otherwise). A race with traffic
 * OFF therefore never ran the per-race clear at all, and leaned entirely on the
 * per-tick orphan sweep. The sweep does catch it, but one tick late and only while
 * TD5RE_ENCOUNTER_LEAK_FIX is on; this makes the race-start state unconditional.
 * Called from InitializeRaceSession. Same knob, so knob=0 is still the old code. */
void td5_ai_race_reset_pullover_latches(void) {
    int stale = 0;
    if (!encounter_leak_fix_enabled()) return;
    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) stale += (g_encounter_active[i] != 0);
    if (stale)
        TD5_LOG_W(LOG_TAG,
                  "race start: cleared %d STALE pull-over latch(es) carried from the previous race "
                  "(that car would have steered but never accelerated)", stale);
    memset(g_encounter_active, 0, sizeof(g_encounter_active));
}

/* [DEBUG 2026-06-24] Cops normally chase HUMAN players only (state 1). This
 * default-OFF knob also lets a chase trigger on AI-driven racers (state 0) so
 * the chase/dodge/durability behaviour can be exercised headlessly (PlayerIsAI
 * runs, where slot 0 is AI). Never enabled in normal play. */
static int cop_chase_ai_debug(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_off("TD5RE_COP_CHASE_AI"); }
    return s;
}
/* [DIAG 2026-07-07] Verbose cop-acquire tracing. Default OFF (set TD5RE_COP_DIAG=1
 * to enable). When on, an idle cop that fails to acquire a target logs the raw
 * gate inputs (slot state, gap window, speed, section, forward motion) for each
 * candidate racer every ~30 ticks, so "why won't a chase fire" is answerable
 * from race.log alone. Zero cost when off. */
static int cop_diag_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_off("TD5RE_COP_DIAG"); }
    return s;
}
void td5_ai_update_special_encounter(void) {
    int span_count, ring_len, t_base, t_end, racer_n;
    static uint32_t s_diag_tick = 0;   /* [DIAG] throttle counter, one/call */
    s_diag_tick++;

    /* POLICE option off -> no chases (and the cosmetic siren/glow gate on the
     * same g_td5.special_encounter_enabled, so cops are silent + invisible). */
    if (!g_encounter_enabled) {
        if (cop_diag_enabled() && (s_diag_tick % 120) == 0)
            TD5_LOG_I(LOG_TAG, "cop_diag: scheduler OFF "
                      "(g_encounter_enabled=0 -> POLICE option not armed; no cop will ever chase)");
        return;
    }
    if (!g_actor_base) return;

    span_count = td5_track_get_span_count();
    ring_len   = td5_track_get_ring_length();
    if (ring_len <= 0) ring_len = span_count;

    t_base = g_traffic_slot_base;
    t_end  = g_active_actor_count;
    if (t_end > t_base + TD5_MAX_TRAFFIC_SLOTS) t_end = t_base + TD5_MAX_TRAFFIC_SLOTS;
    if (t_end > TD5_MAX_TOTAL_ACTORS) t_end = TD5_MAX_TOTAL_ACTORS;

    /* Racer candidate slots = players + AI opponents (0 .. traffic base). */
    racer_n = g_traffic_slot_base;
    if (racer_n > g_active_actor_count) racer_n = g_active_actor_count;
    if (racer_n > TD5_MAX_TOTAL_ACTORS) racer_n = TD5_MAX_TOTAL_ACTORS;

    for (int k = t_base; k < t_end; k++) {
        char *cop;
        int   cop_main, phase, tgt, gap;

        if (!g_cop_is_cop[k]) continue;
        /* [#3] Age the per-cop re-chase cooldown (deterministic; one tick/cop). */
        if (s_cop_rebust_ticks[k] > 0) s_cop_rebust_ticks[k]--;
        if (td5_ai_traffic_dynamic_parked(k)) continue;   /* not on the road */
        if (td5_police_block_slot(k)) continue;           /* [round H HH] a roadblock car: held, never chases */

        /* A cop that itself broke down (crashed) abandons its chase + releases
         * any pull-over hold on its target. */
        if (g_actor_broken_down[k]) {
            if (g_cop_phase[k] != COP_IDLE) {
                int bt = g_cop_target[k];
                if (g_cop_phase[k] == COP_PULLOVER &&
                    bt >= 0 && bt < TD5_MAX_TOTAL_ACTORS)
                    g_encounter_active[bt] = 0;
                cop_end_chase(k);
            }
            continue;
        }

        cop = actor_ptr(k);
        /* Fold branch-corridor spans onto the main ring so cop/target gaps are
         * comparable even when one of them is on a branch. */
        cop_main = td5_track_branch_to_main_span((int)ACTOR_I16(cop, ACTOR_SPAN_RAW));
        phase    = g_cop_phase[k];

        if (phase == COP_IDLE) {
            /* Cruise normally during the post-chase cooldown (don't immediately
             * re-acquire the car it just chased). [round TB item 6] Only that car:
             * the cooldown no longer stops this cop joining a pursuit of another
             * car (it skipped the whole acquire for 5 s). */
            if (g_cop_cooldown[k] > 0) g_cop_cooldown[k]--;
            /* Acquire the FIRST (lowest-slot = deterministic) racer that just
             * passed this cop and isn't already pursued by another cop. */
            int chosen = -1, joined = 0;
            for (int c = 0; c < racer_n; c++) {
                char *cand;
                int   st, cgap;
                /* [MULTI-COP 2026-06-29] (removed) The old
                 *   `if (g_actor_pursued_by[c] != -1) continue;  // no double-chase`
                 * guard let only ONE cop chase a given car. It is gone now: pass
                 * a cluster of cops and they ALL acquire you. A target carries as
                 * many pursuers as there are cops in range. */
                /* [#3] This cop busted this car recently -> leave it alone until
                 * its re-chase cooldown lapses (a DIFFERENT cop can still acquire
                 * it immediately, and this cop resumes after the cooldown). */
                if (cop_no_rechase_enabled() && s_cop_rebust_ticks[k] > 0 &&
                    s_cop_rebust_target[k] == (int8_t)c)
                    continue;
                /* [round TB item 6] the post-chase cooldown: this cop leaves the car
                 * it just let go alone for COP_RECHASE_COOLDOWN ticks, nothing else. */
                if (g_cop_cooldown[k] > 0 && g_cop_cool_target[k] == (int8_t)c)
                    continue;
                st = g_slot_state[c];
                /* Cops chase HUMAN players only (state 1), never AI opponents.
                 * TD5RE_COP_CHASE_AI (debug, default off) also allows AI racers
                 * (state 0) so the chase is observable headlessly. */
                if (st != 1 && !(cop_chase_ai_debug() && st == 0)) continue;
                if (g_actor_broken_down[c]) continue;
                cand = actor_ptr(c);
                /* Line of sight: a cop can't START a chase across a fork. If the
                 * player is on a branch corridor and the cop is on the main road
                 * (or vice-versa) the cop can't see them, so don't acquire. (An
                 * already-running chase still follows the player onto branches.)
                 * Branch corridor spans are >= the main-ring length. */
                if (((int)ACTOR_I16(cop,  ACTOR_SPAN_RAW) >= ring_len) !=
                    ((int)ACTOR_I16(cand, ACTOR_SPAN_RAW) >= ring_len))
                    continue;
                cgap = smart_span_gap(cop_main,
                          td5_track_branch_to_main_span((int)ACTOR_I16(cand, ACTOR_SPAN_RAW)),
                          ring_len);
                /* [round H HH] The pursuit layer (td5_police.c) first: a car in its
                 * BUSTED hold / grace is left alone, a car already in a pursuit is
                 * joined at any speed. STOCK (always, with the layer off) = the
                 * stock trigger below, unchanged. */
                {
                    const int pg = td5_police_acquire_gate(k, c, cgap);
                    if (pg == TD5_POLICE_GATE_SKIP) continue;
                    if (pg == TD5_POLICE_GATE_JOIN) { chosen = c; joined = 1; break; }
                }
                /* "passed by" = now just ahead of the cop (1..COP_TRIGGER_HI
                 * spans), moving forward, above the speeding threshold. */
                if (cgap < cop_trigger_lo() || cgap > cop_trigger_hi()) continue;
                {
                    int spd_gate = (int)(((int64_t)g_td5.ini.cop_min_speed *
                                          cop_trigger_speed_pct()) / 100);
                    if (ACTOR_I32(cand, ACTOR_LONGITUDINAL_SPEED) <= spd_gate) continue;
                }
                if (g_actor_forward_track_component[c] <= 0) continue;
                chosen = c;
                break;
            }
            if (chosen >= 0) {
                g_cop_target[k]            = (int8_t)chosen;
                /* [MULTI-COP 2026-06-29] No pursuer lock written — multiple cops
                 * may target the same car; td5_ai_actor_is_pursued() scans cops. */
                g_cop_phase[k]             = COP_CHASING;
                /* [R3-12] Arm the no-progress watchdog for this fresh chase. */
                s_cop_best_gap[k]          = 0x7FFFFFFF;
                s_cop_stall_ticks[k]       = 0;
                /* [#6] Start the chase spin-up: drive as a normal AI racer first
                 * (corner-safe) before the catch-up sprint, so the cop doesn't
                 * floor itself into a wall the instant the chase begins. */
                s_cop_chase_ticks[k]       = 0;
                /* If the cop was ONCOMING traffic (facing the wrong way), swing
                 * it around to the race direction so it gives chase cleanly
                 * instead of doing a reverse-arc: clear the oncoming polarity and
                 * re-seed its heading forward from the track. Forward-facing cops
                 * are left untouched. */
                if (route_state(k)[RS_ROUTE_DIRECTION_POLARITY] != 0) {
                    route_state(k)[RS_ROUTE_DIRECTION_POLARITY] = 0;
                    td5_track_compute_heading((TD5_Actor *)cop);
                    /* Drop the backward (oncoming) momentum so it accelerates
                     * forward cleanly instead of sliding backward while facing
                     * forward. */
                    ACTOR_I32(cop, ACTOR_LIN_VEL_X) = 0;
                    ACTOR_I32(cop, ACTOR_LIN_VEL_Z) = 0;
                }
                TD5_LOG_I(LOG_TAG, "cop_chase START: cop=%d target=%d%s", k, chosen, joined ? " (joins the pursuit)" : "");
                td5_police_on_acquire(k, chosen, joined);   /* [round H HH] */
            } else if (cop_diag_enabled() && (s_diag_tick % 30) == 0) {
                /* [DIAG] No acquire this tick — dump the raw gate inputs for
                 * every candidate racer so the blocking gate is readable. Order
                 * matches the acquire loop above; the FIRST failing condition is
                 * the one that killed the acquire. */
                for (int c = 0; c < racer_n; c++) {
                    char *cd;
                    int   st, c_raw, p_raw, samesect, cgap, spd;
                    st = g_slot_state[c];
                    cd = actor_ptr(c);
                    c_raw = (int)ACTOR_I16(cop, ACTOR_SPAN_RAW);
                    p_raw = (int)ACTOR_I16(cd,  ACTOR_SPAN_RAW);
                    samesect = ((c_raw >= ring_len) == (p_raw >= ring_len));
                    cgap = smart_span_gap(cop_main,
                              td5_track_branch_to_main_span(p_raw), ring_len);
                    spd  = ACTOR_I32(cd, ACTOR_LONGITUDINAL_SPEED);
                    TD5_LOG_I(LOG_TAG,
                        "cop_diag: cop=%d IDLE no-acquire racer=%d st=%d(need 1) "
                        "broken=%d cop_span=%d p_span=%d gap=%d(win %d..%d) "
                        "spd=%d(gate=%d) fwd=%d samesect=%d cooldown=%d rebust=%d",
                        k, c, st, g_actor_broken_down[c],
                        c_raw, p_raw,
                        cgap, cop_trigger_lo(), cop_trigger_hi(),
                        spd, (int)(((int64_t)g_td5.ini.cop_min_speed *
                                    cop_trigger_speed_pct()) / 100),
                        g_actor_forward_track_component[c], samesect,
                        (int)g_cop_cooldown[k], (int)s_cop_rebust_ticks[k]);
                }
            }
            continue;
        }

        /* CHASING or PULLOVER — validate the target, then maintain. */
        tgt = g_cop_target[k];
        if (tgt < 0 || tgt >= racer_n) { cop_end_chase(k); continue; }

        /* End: the chased car broke down (crashed into traffic/car/wall).
         * [round H HH] Not with the pursuit layer on: a crash in a pursuit is
         * where the cops catch you (the bust rules decide), never an escape. */
        if (g_actor_broken_down[tgt] && !td5_police_active()) {
            if (phase == COP_PULLOVER) g_encounter_active[tgt] = 0;
            TD5_LOG_I(LOG_TAG, "cop_chase END (target broke down): cop=%d target=%d", k, tgt);
            cop_end_chase(k);
            continue;
        }
        {
            char *tactor   = actor_ptr(tgt);
            int   tgt_main = td5_track_branch_to_main_span((int)ACTOR_I16(tactor, ACTOR_SPAN_RAW));
            gap = smart_span_gap(cop_main, tgt_main, ring_len);  /* >0 = target ahead of cop */

            /* End: target escaped. [COP CATCH-UP 2026-06-29] Was the 65-span
             * traffic-despawn metric, which made a cop quit the moment the player
             * opened a straight-line lead. cop_chase_max_gap() (default 110 spans)
             * gives the cop room to stay on the player and close on the next
             * corner. The no-progress stall watchdog below still ends a chase the
             * cop truly can't close. */
            if (smart_iabs(gap) > cop_chase_max_gap()) {
                if (phase == COP_PULLOVER) g_encounter_active[tgt] = 0;
                TD5_LOG_I(LOG_TAG, "cop_chase END (too far): cop=%d target=%d gap=%d", k, tgt, gap);
                cop_end_chase(k);
                continue;
            }

            if (phase == COP_CHASING) {
                /* [R3-12] No-progress watchdog: track the smallest |gap| achieved
                 * toward the target. Each tick that betters the best by
                 * COP_STALL_IMPROVE spans resets the stall timer; otherwise it
                 * counts up. A cop looping a branch keeps driving but never closes
                 * -> the timer runs out and the chase is abandoned (the cop's
                 * ordinary route plan then walks it back onto the main ring). This
                 * is in ADDITION to the too-far end above, which only catches a
                 * cop falling behind, not one orbiting at a fixed distance. */
                if (cop_stall_end_enabled()) {
                    int agap = smart_iabs(gap);
                    if (agap <= s_cop_best_gap[k] - COP_STALL_IMPROVE) {
                        s_cop_best_gap[k]    = agap;
                        s_cop_stall_ticks[k] = 0;
                    } else if (++s_cop_stall_ticks[k] >= COP_STALL_TICKS) {
                        TD5_LOG_I(LOG_TAG,
                            "cop_chase END (no progress %d ticks, looping/stuck): "
                            "cop=%d target=%d gap=%d best=%d",
                            (int)s_cop_stall_ticks[k], k, tgt, gap, s_cop_best_gap[k]);
                        cop_end_chase(k);
                        continue;
                    }
                }
                /* Overtake: the cop must STAY ahead (gap <= -margin) for a sustained
                 * window before it forces the target to pull over. A brief draw-level
                 * on a swerve no longer instantly brakes the target, and the cop keeps
                 * pursuing through the hold rather than giving up the moment it noses
                 * ahead. The counter resets whenever the target is level/ahead again,
                 * so only a held lead counts. [#4 2026-06-20] */
#ifndef TD5RE_RELEASE
                if (td5_police_dev_slow()) s_cop_overtake_ticks[k] = 0;   /* [round H HH] DEV hold: no pull-over */
#endif
                if (gap <= -COP_OVERTAKE_MARGIN) {
                    if (++s_cop_overtake_ticks[k] >= cop_overtake_hold_ticks()) {
                        g_cop_phase[k]          = COP_PULLOVER;
                        g_encounter_active[tgt] = 1;
                        s_cop_overtake_ticks[k] = 0;
                        TD5_LOG_I(LOG_TAG,
                            "cop_chase OVERTAKE (held %d ticks): cop=%d target=%d -> PULLOVER",
                            cop_overtake_hold_ticks(), k, tgt);
                    }
                } else {
                    s_cop_overtake_ticks[k] = 0;   /* target level/ahead again -> reset hold */
                }
                continue;
            }

            /* COP_PULLOVER: hold the target braked until it is fully stopped. */
            {
                int32_t tspeed = ACTOR_I32(tactor, ACTOR_LONGITUDINAL_SPEED);
                int32_t tabs   = tspeed < 0 ? -tspeed : tspeed;
                g_encounter_active[tgt] = 1;     /* keep forcing the stop */
                if (tabs <= COP_STOP_SPEED) {
                    g_encounter_active[tgt] = 0;
                    /* [#3] Successful bust ("execution done correctly"): this cop
                     * leaves THIS car alone for the re-chase cooldown. */
                    if (cop_no_rechase_enabled() && tgt >= 0) {
                        s_cop_rebust_target[k] = (int8_t)tgt;
                        s_cop_rebust_ticks[k]  = (int16_t)cop_rebust_cooldown();
                    }
                    TD5_LOG_I(LOG_TAG, "cop_chase COMPLETE (target stopped): cop=%d target=%d rebust_cd=%d", k, tgt, (int)s_cop_rebust_ticks[k]);
                    cop_end_chase(k);
                    /* [round H HH] with the pursuit layer on, a completed pull-over is a BUST (3 s hold) */
                    td5_police_on_pullover_stopped(k, tgt);
                } else if (gap > COP_OVERTAKE_MARGIN) {
                    /* Target slipped back ahead of the cop -> resume the pursuit. */
                    g_encounter_active[tgt] = 0;
                    g_cop_phase[k] = COP_CHASING;
                }
            }
        }
    }
}

/**
 * UpdateSpecialEncounterControl  (0x00434BA0)
 *
 * Byte-faithful port of the original __cdecl function at 0x00434BA0.
 *
 * Two yaw-delta computations:
 *   Block 1: uses gActorTrackReferenceSlot[slot*0x47] which == slot (set
 *            by InitializeRaceActorRuntime via rs[RS_SLOT_INDEX] = i), so
 *            it reads YAW/SPAN_NORMALIZED from actor_ptr(slot) and the
 *            route table from rs[RS_ROUTE_TABLE_PTR] of the slot.
 *   Block 2: uses g_specialEncounterTrackedActorHandle (typically the
 *            player target, slot 0) and the cached gSpecialEncounterRouteTable
 *            pointer (updated each tick by UpdateSpecialTrafficEncounter).
 *
 * Each angle delta is folded to a 12-bit modular value via the orig idiom:
 *     d = (((diff - 0x800) & 0xFFF) - 0x800) & 0xFFF
 *     uVarN = (-d) & 0xFFF
 * The 0x400 < uVarN <= 0xC00 alignment band is symmetric around the route
 * heading: any angle inside the band counts as "facing the wrong way" and
 * forces teardown.
 *
 * Fast-path writes target actor_ptr(slot), NOT actor_ptr(9). g_specialTrafficEncounter_pendingFlag
 * is the player's SPAN_NORMALIZED snapshot — it gates the brake band.
 */
/* Pull-over control (rewrite 2026-06-19): when the multi-cop scheduler has
 * flagged `slot` as being pulled over (g_encounter_active[slot] != 0, set when
 * a cop overtakes it), force that car to brake to a full stop. Called for
 * HUMAN players from the input path (td5_input.c); AI-racer targets get the
 * same stop applied in ai_update_single_racer. No-op otherwise. Replaces the
 * faithful single-cop heading/brake control (the legacy path was removed 2026-07-01). */
void td5_ai_update_encounter_control(int slot) {
    char *actor_self;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (!g_encounter_active[slot]) return;
    actor_self = actor_ptr(slot);
    /* Stop command: brake on, drive command = idle/brake (0xFF00), throttle
     * off, wheel centred. Physics decays the speed to rest (mirrors
     * ai_apply_stop_command / the finished-slot brake set). */
    ACTOR_U8(actor_self,  ACTOR_BRAKE_FLAG)      = 1;
    ACTOR_I16(actor_self, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
    ACTOR_U8(actor_self,  ACTOR_THROTTLE_STATE)  = 0;
    ACTOR_I32(actor_self, ACTOR_STEERING_CMD)    = 0;
}

/* ========================================================================
 * Master Dispatcher  (0x436A70  UpdateRaceActors)
 *
 * Called every simulation tick. Iterates all active actor slots and
 * dispatches to the appropriate update function based on slot type:
 *
 *   Slots 0-5: Racers
 *     - state 0x00 (AI):       UpdateActorTrackBehavior + UpdateVehicleActor
 *     - state 0x01 (player):   skip AI (handled by input/physics)
 *     - state 0x02 (finished): brake behavior
 *
 *   Slots 6-11: Traffic
 *     - slot 9 with encounter: UpdateActorTrackBehavior (hijacked to racer AI)
 *     - all others:            UpdateTrafficRoutePlan + UpdateTrafficActorMotion
 *
 *   After traffic loop: UpdateSpecialTrafficEncounter
 * ======================================================================== */

/* [CONFIRMED @ 0x00436A70] L5 promotion sweep audit (2026-05-18).
 *
 * UpdateRaceActors — 1569 bytes / 450 instructions / 270 decompiled lines.
 * Master per-sub-tick dispatcher with FOUR contiguous regions:
 *   A: rubber-band call → ComputeAIRubberBandThrottle (0x00432D60).
 *   B: per-racer track-state loop (branch detection + forward component +
 *      span progress + offset-clamp + deviation write).
 *   C/C': non-drag vs drag-mode racer dispatch (state==0/2/3 branches).
 *   D/D': non-drag vs drag-mode traffic dispatch (slots 6-11 + slot-9
 *      special-encounter handling + UpdateSpecialTrafficEncounter call).
 *
 * SHIPPED FIXES (in master):
 *   - 3-path route_table_ptr selector (commit 2412baf, 1a95b4c):
 *     PATH 1 (selector=1, ptr=RIGHT), PATH 2a (selector=0, ptr=LEFT),
 *     PATH 2b (default — ptr UNCHANGED). Closes Moscow 34→20 (sub_tick=1).
 *   - F1 traffic bias-clamp slot gate (commit 79023df).
 *   - Steering pre-AI clear placement (commit 79023df / e6622f2 cluster).
 *   - State-2 finished encounter_steer = (int16_t)0xFF00 — bit-equivalent
 *     to orig's WORD 0xFF00 (D5 audited MATCH).
 *
 * KNOWN DIVERGENCES (re/analysis/pilot_00436A70_audit.md):
 *   D1     CLOSED (round Y YB, 2026-12-01). The branch-table walker over
 *          g_trackStripBlobAliasJunction (+0x14 count, 6-byte records from
 *          +0x18) is ported in td5_track_route_junction_path2a_match: same
 *          range test (main <= span_norm <= main - 1 + hi - lo), same -1
 *          sentinel, same break, PATH 1 on span_raw > STRIP dword 1
 *          [CONFIRMED @ 0x00436AAD..0x00436B41, 0x00444070]. The only extra
 *          term is the [R1016 K] variable-length corridor bound, which needs
 *          a CMRP trailer that no shipped track has.
 *   D2     CLOSED (round Y YB). The per-actor chain (span progress,
 *          UpdateActorTrackBounds, ClassifyTrackOffsetClamp, surface and
 *          contact-flag zeroing, deviation writes) runs inline in
 *          td5_ai_refresh_route_state_slot, called below BEFORE the racer and
 *          traffic dispatch, from the pose of the previous tick's physics:
 *          the original's order. No sub-tick lag (the function the old note
 *          named never existed in code). Remaining CONFIRMED differences, kept:
 *          (a) the chain runs for racers only; the original also runs it for
 *          traffic (rewrites its offset bias), gated off 2026-05-16 (F1);
 *          (b) the original interleaves UpdateActorTrackBehavior(i) and
 *          UpdateVehicleActor(i) in one per-slot loop [0x00436F0F, 0x00436F23]; the port
 *          runs all AI, then td5_physics_tick for all slots.
 *   D3     CLOSED (round Y YB item 1): int LUT trig + chopped FSQRT divisor,
 *          see td5_ai_refresh_route_state_slot (TD5RE_AI_FWD_COMP_FAITHFUL).
 *          The port-only polarity flip of the heading (traffic only, racers
 *          have polarity 0) is NOT in the original [0x00436B43..0x00436B81];
 *          the port's traffic TTC (td5_ai_traffic.c) was rewritten around a
 *          positive forward component, so it stays.
 *   D4     CLOSED: the state-2 (finished) 5-byte cluster at +0x371..+0x376
 *          is written below (the "precise-port D4 fix" block).
 *   D6-D8  Loop / slot iteration LOW-impact differences (audited).
 *
 * KNOWN TODO CHAIN OWNERS:
 *   - todo_cascade_unwind_2026-05-17.md (RS_TRACK_PROGRESS quotient/
 *     remainder cluster).
 *
 * Audit reference: re/analysis/pilot_00436A70_audit.md (pool13, 2026-05-14).
 * Effective level: L4 (D1-D4 closed; D2 (a)/(b) are the kept differences).
 */
int td5_ai_tick_racer_count(void) {
    int racer_count = g_traffic_slot_base;
    if (g_active_actor_count < racer_count)
        racer_count = g_active_actor_count;
    return racer_count < 0 ? 0 : racer_count;
}

int td5_ai_tick_traffic_end(void) {
    int traffic_max;
    if (g_active_actor_count <= g_traffic_slot_base) return 0;
    traffic_max = g_active_actor_count;
    if (traffic_max > TD5_MAX_TOTAL_ACTORS)
        traffic_max = TD5_MAX_TOTAL_ACTORS;
    return traffic_max;
}

/* Everything UpdateRaceActors runs before its slot loop (route chain for every actor). */
static void ai_race_actors_begin(void) {
    int i;

    /* Age broken-down traffic/cops (parks them + drives the smoke) every tick,
     * independent of the POLICE gate. */
    cop_tick_broken_down();

    /* --- Step 1: Rubber-band already computed in td5_ai_tick --- */
    td5_ai_refresh_route_state();

    if ((g_ai_frame_counter % 60u) == 0u) {
        for (i = 0; i < g_active_actor_count; i++) {
            char *actor = actor_ptr(i);
            TD5_LOG_D(LOG_TAG,
                      "AI state: slot=%d steering=%d throttle=%d route_span=%d mode=%d",
                      i,
                      ACTOR_I32(actor, ACTOR_STEERING_CMD),
                      g_live_throttle[i],
                      ACTOR_I16(actor, ACTOR_SPAN_RAW),
                      g_slot_state[i]);
        }
    }
    s_tick_has_traffic = (g_active_actor_count > g_traffic_slot_base);
}

/* Everything UpdateRaceActors runs after its traffic loop (UpdateSpecialTrafficEncounter at
 * the tail of 0x00436A70) plus the port's police layer and orphan sweep. */
static void ai_race_actors_end(void) {
    if (s_tick_has_traffic) {
        /* --- Step 4: Special encounter check --- */
        td5_ai_update_special_encounter();
        /* [round H HH] the pursuit layer of the normal races: heat, bust, escape,
         * roadblocks (self-gated: a race with POLICE off never gets here with it on) */
        td5_police_tick();
    }

    /* [R1026 K] Runs even when no traffic/cop scheduler is active (POLICE off, no
     * traffic): a latch left at 1 with no cop pulling that car over is an orphan. */
    td5_ai_encounter_sweep_orphans();
}

void td5_ai_update_race_actors(void) {
    int i;
    ai_race_actors_begin();

    /* --- Step 2: Update racers (slots 0 through min(count, 6)) --- */
    {
        int racer_count = td5_ai_tick_racer_count();
        for (i = 0; i < racer_count; i++) {
            td5_ai_line_stats_tick(i);   /* [round Z ZC] DEV read-only stats (TD5RE_AI_LINE_STATS=1) */
            ai_update_single_racer(i);
        }
    }

    /* --- Step 3: Update traffic (slots 6-11) if active --- */
    if (s_tick_has_traffic) {
        int traffic_max = td5_ai_tick_traffic_end();
        for (i = g_traffic_slot_base; i < traffic_max; i++) {
            ai_update_single_traffic(i);
        }
    }

    ai_race_actors_end();
}

/* [item#2 2026-06-15] A/B knob: stop AI cars once a CIRCUIT race is over.
 * On a circuit the race ends when every human has finished; unfinished AI no
 * longer block (td5_game.c check_race_completion) and were left in slot-state 0,
 * so td5_ai_update_track_behavior kept driving them around the loop during the
 * post-finish fade / results hold (user: "on circuit track AI should stop when
 * completing the lap"). With TD5RE_AI_FINISH_STOP on, an AI racer still in
 * state 0 cuts throttle and brakes the moment the race is complete on a circuit,
 * so it coasts to rest instead of continuing to lap. (AI that finished its own
 * laps already flips to slot-state 2, which brakes via the case below — this
 * covers the cars that DIDN'T finish before the race ended.) Off → byte-identical
 * (AI keeps lapping). Only affects AI actors, only on circuit tracks, only after
 * the race-end latch. Logged once on first read. */
static int ai_finish_stop_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_AI_FINISH_STOP");
        TD5_LOG_I(LOG_TAG, "ai_finish_stop knob: TD5RE_AI_FINISH_STOP=%d "
                  "(stop AI on circuit race finish %s)", s, s ? "ON" : "OFF");
    }
    return s;
}

/* True when the current race is a finished CIRCUIT race — the post-finish latch
 * (race_end_fade_state > 0) is set and the track is a closed loop. AI racers
 * that are still driving (slot-state 0) should brake to a stop here. */
static int ai_circuit_race_finished(void)
{
    return ai_finish_stop_enabled() &&
           g_track_is_circuit &&
           g_td5.race_end_fade_state > 0;
}

/* Coast an AI racer to a stop: cut throttle, brake on, centre the wheel. Mirrors
 * the finished-slot (state 2) brake command set so the physics integrator decays
 * the speed to rest. Physics reads encounter_steering_cmd (+0x33E) as the drive
 * command (0xFF00 = -0x100 = brake/idle, cf. case 0x02 / route-threshold T0). */
static void ai_apply_stop_command(char *actor)
{
    ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
    ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)      = 1;
    ACTOR_U8(actor,  ACTOR_THROTTLE_STATE)  = 0;
    ACTOR_I32(actor, ACTOR_STEERING_CMD)    = 0;
}

static void cop_drive(int slot);            /* defined below */
static void mp_cop_pick_target(int cop_slot); /* defined below */

/**
 * Dispatch a single racer slot based on its state.
 */
/* [round Y YH item 7] The original keeps ONE slot-state table (gRaceSlotStateTable
 * 0x004AADF4): CheckRaceCompletionState @ 0x00409E80 writes 2 into it when a racer
 * finishes, and UpdateRaceActors @ 0x00436A70 reads the same bytes, so a finished AI
 * car takes the state-2 brake. The port split it: td5_game.c's s_slot_state gets the
 * 2, this file's g_slot_state never did, so finished AI kept racing at full throttle
 * past the line (Edinburgh forward: two AI finished at ~224 km/h, held it for ~40
 * ticks, read route row 0 past the table end and hit the strip-end wall at ~90 km/h,
 * tumbling). Mirror the finish into the AI table. TD5RE_AI_FINISH_SYNC=0 = old.
 * Cop chase is left alone (its suspects/cops have their own port-only lifecycle). */
static void ai_sync_finished_slot(int slot)
{
    static int s_on = -1;
    static uint8_t s_logged[TD5_MAX_RACER_SLOTS];
    if (s_on < 0) {
        s_on = td5_env_flag_on("TD5RE_AI_FINISH_SYNC");
        TD5_LOG_I(LOG_TAG, "ai_finish_sync knob: TD5RE_AI_FINISH_SYNC=%d", s_on);
    }
    if (!s_on || slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    if (g_slot_state[slot] != 0 || g_td5.wanted_mode_enabled) return;
    if (td5_game_get_slot_state(slot) != 2) {
        s_logged[slot] = 0;   /* racing: re-arm the one-shot log for the next finish */
    } else {
        g_slot_state[slot] = 2;
        if (!s_logged[slot]) {
            s_logged[slot] = 1;
            TD5_LOG_I(LOG_TAG, "ai_finish_sync: slot=%d finished -> AI state 2 (brake)", slot);
        }
    }
}

static void ai_update_single_racer(int slot) {
    char *actor = actor_ptr(slot);
    ai_sync_finished_slot(slot);
    int state = g_slot_state[slot];

    /* [MP COP CHASE 2026-06-23] An AI-driven cop racer (g_cop_is_cop, COP_CHASING)
     * hunts the suspects via the dedicated cop driver (aggressive ram steering)
     * instead of the normal racer AI. The live per-tick loop (td5_ai_update_race_
     * actors) calls THIS function for racer slots, so the dispatch MUST live here —
     * td5_ai_update_actor (where it used to be) is never called. This is why the
     * cop drove like a regular racer. */
    if (g_cop_is_cop[slot] && g_cop_phase[slot] == COP_CHASING &&
        g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active) {
        mp_cop_pick_target(slot);
        cop_drive(slot);
        return;
    }

    switch (state) {
    case 0x00: /* AI racer */
        /* [POLICE rewrite] An AI racer being pulled over by a cop (the scheduler
         * set g_encounter_active[slot]) is forced to brake to a stop, the same
         * way the human input path forces a human target via
         * td5_ai_update_encounter_control. */
        if (g_encounter_active[slot]) {
            ai_apply_stop_command(actor);
            return;
        }
        /* Wanted mode gate [CONFIRMED @ UpdateRaceActors 0x436E1D]:
         * Original: run UpdateActorTrackBehavior only when
         *   (g_wantedModeEnabled == 0) || (gWantedDamageStateTable[slot] != 0)
         * Slot 0 is the player and uses a separate path in the original, so
         * skip only cop slots (slot != 0) to keep PlayerIsAI working. */
        if (g_td5.wanted_mode_enabled && slot != 0 &&
            g_wanted_damage_state[slot] == 0) {
            return; /* cop arrested — AI frozen */
        }

        /* Drag race: synthetic full-throttle straight-line driver.
         *
         * Original [CONFIRMED @ 0x0042AC85-AC97 + 0x00436FA0..0x0043703F]:
         * spawns slots 1..5 as state=3 (decoration) and the drag-mode
         * dispatcher in UpdateRaceActors skips UpdateVehicleActor for
         * state==3. So the original has no AI driver in drag — slots
         * 1..5 are static cosmetic cars at the strip start.
         *
         * Port diverges at td5_game.c:849-857 (decoration_start=2) to give
         * SP a real 2-car race. That leaves slot 1 at state=0 (AI), so
         * physics ticks but no command writer runs (UpdateActorTrackBehavior
         * is gated off here to mirror original drag mode). Physics reads
         * encounter_steering_cmd (+0x33E) as throttle [CONFIRMED @
         * td5_physics.c:830] — left at 0, slot idles.
         *
         * Drag strip is a single straight span: pin full throttle, zero
         * steer, no brake. Once slot 1 crosses the finish, state flips
         * to 0x02 (finished) and the brake branch below takes over. */
        if (g_td5.drag_race_enabled) {
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF;
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
            /* [DRAG AI LANE-HOLD 2026-08-19] The zero-steer stub above was written
             * when the drag field was always 2 cars sitting near the strip centre
             * ("Drag strip is a single straight span"). That premise broke once the
             * SP OPPONENTS row let the field widen to 8: the widener re-derives each
             * span's centre (td5_track.c center_e/center_x), so the strip is not
             * perfectly straight, lanes 0 and field-1 sit hard against the rails,
             * and a dead-straight integration from the spawn lane walks the outer
             * cars into a wall (the reported "AI hitting the walls").
             *
             * Minimal lateral controller: aim at the CENTRE OF THE LANE THE CAR IS
             * CURRENTLY OVER, a few spans ahead, and steer proportionally. Using the
             * current sub_lane rather than a latched spawn lane keeps this stateless
             * (nothing to go stale across races) and is inherently self-correcting —
             * it always pulls toward a valid lane centre, i.e. away from the rails.
             *
             * SIGN [derived, not guessed]: the script-release path builds
             * `combined = ACTOR_STEERING_CMD + ACTOR_YAW_ACCUM` and compares
             * combined>>8 against a heading (see aligned_finalize above), so
             * STEERING_CMD is an additive heading offset in the SAME sense and units
             * (angle<<8) as the yaw accumulator. A POSITIVE command therefore
             * increases heading, so the command tracks the signed target-minus-
             * heading deviation directly.
             *
             * Gain is deliberately well under unity (0x100 would fully cancel the
             * deviation in one tick and ring); the clamp is a third of the engine's
             * ±0x18000 steering limit so a bad geometry read can never slam the
             * cascade. TD5RE_DRAG_AI_STEER=0 restores the old zero-steer stub. */
            int32_t steer_cmd = 0;
            if (td5_env_int("TD5RE_DRAG_AI_STEER", 1, 0, 1)) {
                int lookahead = td5_env_int("TD5RE_DRAG_AI_LOOKAHEAD", 6, 1, 32);
                int gain      = td5_env_int("TD5RE_DRAG_AI_STEER_GAIN", 0x60, 0, 0x200);
                int clamp     = td5_env_int("TD5RE_DRAG_AI_STEER_CLAMP", 0x8000, 0, 0x18000);
                int span      = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
                int span_cnt  = td5_track_get_span_count();
                int aim_span  = span + lookahead;
                int lane      = (int)ACTOR_I8(actor, ACTOR_SUB_LANE_INDEX);
                int lane_cnt;
                int tx = 0, ty = 0, tz = 0;
                if (span_cnt > 0 && aim_span >= span_cnt) aim_span = span_cnt - 1;
                lane_cnt = td5_track_span_lane_count_at(aim_span);
                if (lane_cnt > 0) {
                    if (lane < 0)         lane = 0;
                    if (lane >= lane_cnt) lane = lane_cnt - 1;
                    if (td5_track_get_span_lane_world(aim_span, lane, &tx, &ty, &tz)) {
                        int32_t dx = tx - ACTOR_I32(actor, ACTOR_WORLD_POS_X);
                        int32_t dz = tz - ACTOR_I32(actor, ACTOR_WORLD_POS_Z);
                        if (dx || dz) {
                            int32_t tgt  = ai_angle_from_vector(dx, dz) & 0xFFF;
                            int32_t head = (ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8) & 0xFFF;
                            int32_t sdev = (int32_t)(((uint32_t)(tgt - head) + 0x800U) & 0xFFF) - 0x800;
                            steer_cmd = sdev * gain;
                            if (steer_cmd >  clamp) steer_cmd =  clamp;
                            if (steer_cmd < -clamp) steer_cmd = -clamp;
                        }
                    }
                }
            }
            ACTOR_I32(actor, ACTOR_STEERING_CMD) = steer_cmd;
            if ((g_td5.simulation_tick_counter % 60u) == 0u) {
                TD5_LOG_I(LOG_TAG,
                    "drag_ai_drive: slot=%d throttle=0xFF steer=%d brake=0 lane=%d span=%d",
                    slot, (int)steer_cmd, (int)ACTOR_I8(actor, ACTOR_SUB_LANE_INDEX),
                    (int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
            }
            return;
        }

        /* [item#2] Circuit race over: stop this still-driving AI instead of
         * lapping the finished circuit. Gated TD5RE_AI_FINISH_STOP (default on),
         * circuit-only, post-finish only. Slot 0 (PlayerIsAI / a human's empty
         * slot) is included — it's an AI driver here too. */
        if (ai_circuit_race_finished()) {
            ai_apply_stop_command(actor);
            if ((g_td5.simulation_tick_counter % 60u) == 0u) {
                TD5_LOG_I(LOG_TAG,
                    "ai_finish_stop: slot=%d circuit race over -> brake to stop",
                    slot);
            }
            return;
        }

        td5_ai_update_track_behavior(slot);
        /* [AI UNSTICK] If this AI racer is wedged against another car, override
         * the racing-line throttle/steer with a short steer-away burst so it
         * peels off instead of grinding forever. Port-only; no-op when disabled
         * or when the car is making normal forward progress. */
        racer_wall_release(slot);          /* [round H HA step 1] before the car-on-car pass reads this tick's contact flag */
        racer_collision_escape(slot);
        /* UpdateVehicleActor would follow here in the physics module */
        break;

    case 0x01: /* Player: skip AI update */
        break;

    case 0x02: /* Finished/dead: brake behavior
                * [precise-port pool13 0x00436A70: state-2 dispatch] */
        {
            int32_t fwd = g_actor_forward_track_component[slot];
            if (fwd < 0) {
                /* [0x00436EE0-E4] Moving backward: word ptr [ESI] = 0
                 * ESI = &actor.+0x33E. Clear encounter_steer = 0. */
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            } else {
                /* [0x00436ED5-DD] Moving forward: brake_flag = 1,
                 * encounter_steer = 0xFF00 (== (int16_t)-0x100). */
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)(-0x100);
            }
            /* [precise-port D4 fix from pilot_00436A70_audit]
             * Original [0x00436EE5-F5] unconditionally writes a 5-byte
             * cluster after the fwd-comp branch:
             *   MOV byte ptr [ESI+0x36], 0xff  ; actor+0x374
             *   MOV byte ptr [ESI+0x35], 0xff  ; actor+0x373
             *   MOV byte ptr [ESI+0x34], 0xff  ; actor+0x372
             *   MOV byte ptr [ESI+0x33], 0xff  ; actor+0x371
             *   MOV byte ptr [ESI+0x38], 0x00  ; actor+0x376
             * ESI = &actor.+0x33E so +0x33..0x38 = actor offsets 0x371..0x376.
             * Port previously skipped these; the cluster is faithful to the
             * listing's unconditional path (both branches above fall through
             * to it via JMP 0x00436EE5). */
            ACTOR_U8(actor, offsetof(TD5_Actor, tire_track_emitter_FL)) = 0xff;
            ACTOR_U8(actor, offsetof(TD5_Actor, tire_track_emitter_FR)) = 0xff;
            ACTOR_U8(actor, offsetof(TD5_Actor, tire_track_emitter_RL)) = 0xff;
            ACTOR_U8(actor, offsetof(TD5_Actor, tire_track_emitter_RR)) = 0xff;
            ACTOR_U8(actor, offsetof(TD5_Actor, surface_contact_flags)) = 0x00;
        }
        break;
    }
}

/**
 * Dispatch a single traffic slot.
 * Slot 9 is hijacked to racer AI when encounter is active.
 */
/* [#18] A/B knob: TD5RE_TD6_TRAFFIC_ROAD=0 disables the road-lane clamp. */
static int td6_traffic_road_clamp_enabled(void) {
    static int s = -1;
    /* Default OFF: the per-tick lane nudge oscillated traffic near forks and
     * tripped the recovery brake ("most don't move"). Master's lane chooser
     * already avoids slow lanes; =1 re-enables the nudge. */
    if (s < 0) { s = td5_env_flag_off("TD5RE_TD6_TRAFFIC_ROAD"); }
    return s;
}

/* Drive a traffic slot as ordinary traffic: route plan + (TD6) road-lane clamp
 * + jam-escape. Factored out of ai_update_single_traffic so a CHASING cop can
 * reuse the SAME road-following driver (see cop_drive). */
static void traffic_drive_normal(int slot) {
    td5_ai_update_traffic_route_plan(slot);

    if (g_active_td6_level > 0 && td6_traffic_road_clamp_enabled()) {
        char *a = actor_ptr(slot);
        int span = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
        int cur  = (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX);
        int road = td5_track_nearest_road_lane(span, cur);
        if (road != cur)
            ACTOR_U8(a, ACTOR_SUB_LANE_INDEX) = (uint8_t)(cur + (road > cur ? 1 : -1));
    }

    traffic_collision_escape(slot);
}

/* [#6 2026-06-20] A/B knob: TD5RE_COP_RACER_DRIVE=1 restores the old chase
 * driver (the racer AI, td5_ai_update_track_behavior). Default 0 = the
 * road-safe traffic driver. The racer driver assumes the car is already on the
 * racing line; a cop acquired from a traffic lane (often hard against a wall)
 * oversteered off the line into the wall the instant a chase started. The
 * traffic driver KEEPS the cop on the road (idle cops use it and never crash),
 * so a chasing cop now follows the road toward the player and just drives it
 * fast. */
static int cop_racer_drive_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_off("TD5RE_COP_RACER_DRIVE"); }
    return s;
}

/* Drive a CHASING cop. By default it drives as ordinary (road-following)
 * traffic — which provably keeps it on the road — and is simply made FAST: once
 * spun up, the catch-up throttle is forced (full forward while below CopCatchup%
 * of the target's speed, coast at/above it; the physics top-speed cap is removed
 * in td5_physics.c so it can reach 1.5x). The chase scheduler (span-based
 * overtake/pullover) is unaffected. TD5RE_COP_RACER_DRIVE=1 reverts to the old
 * racer-AI driver. Pure function of replicated state -> lockstep-safe. */
/* Steer the cop DIRECTLY at its target suspect (world-space heading), overriding
 * the racing line so it crashes INTO the suspect. High gain => sharp turns. The
 * yaw store is (actual_angle + 0x800) << 8 (see correct_spawn_heading), so the
 * cop's facing angle is (yaw>>8) - 0x800; ai_angle_from_vector gives the heading
 * to the target in the same +Z=0/+X=0x400 clockwise convention. */
static int32_t cop_heading_error(int slot, int tgt) {
    char *cop = actor_ptr(slot), *t = actor_ptr(tgt);
    if (!cop || !t) return 0;
    int32_t dx   = ACTOR_I32(t, ACTOR_WORLD_POS_X) - ACTOR_I32(cop, ACTOR_WORLD_POS_X);
    int32_t dz   = ACTOR_I32(t, ACTOR_WORLD_POS_Z) - ACTOR_I32(cop, ACTOR_WORLD_POS_Z);
    /* ACTOR_YAW_ACCUM>>8 IS the travel direction in the ai_angle_from_vector
     * convention (verified vs the diagnostic: subtracting 0x800 put a suspect that
     * was clearly AHEAD at ~157°, which braked the cop forever). */
    int32_t face = (ACTOR_I32(cop, ACTOR_YAW_ACCUM) >> 8) & 0xFFF;
    int32_t dev  = (ai_angle_from_vector(dx, dz) - face) & 0xFFF;
    if (dev > 0x800) dev -= 0x1000;                  /* signed heading error +right/-left */
    return dev;
}

/* GENTLE proportional steering bias toward the target, ADDED on top of the route
 * steer (the route brain keeps the cop ON the road; the bias leans it into the
 * suspect) and clamped well below full lock — a full-lock slam spun the cop out. */
static void cop_ram_steer(int slot, int32_t dev) {
    char *cop = actor_ptr(slot);
    int32_t spd, maxb, bias, out;
    if (!cop) return;
    if (dev > -COP_RAM_DEADBAND && dev < COP_RAM_DEADBAND) return;  /* aligned -> leave route steer */
    /* Allow a HARD turn when slow (tight U-turn after a hit / repositioning) but keep
     * it gentle at speed so a fast cop doesn't spin out. */
    spd = ACTOR_I32(cop, ACTOR_LONGITUDINAL_SPEED);
    if (spd < 0) spd = -spd;
    /* Full lock when slow (so it can swerve INTO / U-turn onto the suspect); capped
     * at speed so a fast chasing cop doesn't spin out. */
    maxb = (spd < COP_SLOW_SPEED) ? 0x18000 : 0x8000;
    bias = dev * 0x10;
    if (bias >  maxb) bias =  maxb;
    if (bias < -maxb) bias = -maxb;
    out = ACTOR_I32(cop, ACTOR_STEERING_CMD) + bias;
    if (out >  0x18000) out =  0x18000;
    if (out < -0x18000) out = -0x18000;
    ACTOR_I32(cop, ACTOR_STEERING_CMD) = out;
}

/* ====================================================================
 * [COP OVERHAUL 2026-06-29] Catch-up acceleration rubber-band + predictive
 * corner easing.
 *
 * The original binary has NO pursuit AI at all (RE-confirmed: 0 hits for
 * cop/police/pursuit; the racer rubber-band @0x00432D60 touches only racer
 * slots 0..5, never traffic; no wall look-ahead exists @0x00434FE0). So the
 * whole cop-in-races system — and these tweaks — are PORT heuristics, not a
 * faithful port of original behaviour.
 *
 * ROOT CAUSE of "police can't catch up on straights": a chasing cop is a
 * TRAFFIC slot, so it integrates through td5_physics_update_traffic(), whose
 * propulsion is a FIXED throttle force (encounter_steering_cmd*4) with NO
 * engine-power / top-speed term. phys_top_speed_rating()->0x7FFF uncaps only
 * the RACER physics path (MP cop chase), not the traffic cop — so a fast player
 * car out-tops the cop's fixed traffic speed and pulls away. The fix below is a
 * true deterministic acceleration rubber-band: scale the cop's traffic
 * propulsion by a Q8 boost that grows with its speed deficit vs the catch-up
 * cap, then tapers to 1.0 as it reaches the cap (self-limiting, no runaway).
 * Pure function of replicated speeds/spans -> lockstep-safe. ============== */

/* Max propulsion boost (% , 100 = no boost) applied when a chasing cop is far
 * below its catch-up cap. TD5RE_COP_CHASE_ACCEL overrides; clamped [100,500]. */
static int cop_chase_accel_max_pct(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_COP_CHASE_ACCEL", 280, 100, 500);
        TD5_LOG_I(LOG_TAG, "cop_chase_accel: max boost = %d%% (TD5RE_COP_CHASE_ACCEL)", v);
    }
    return v;
}

/* A/B knob: predictive corner easing for a chasing cop. Default ON;
 * TD5RE_COP_CORNER_EASE=0 disables (cop floors the catch-up throttle even into
 * bends — the old crash-prone behaviour). */
static int cop_corner_ease_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_COP_CORNER_EASE"); }
    return s;
}

/* Corner-scan tuning (spans / heading units; same scale as the SmartAI scan). */
#define COP_CORNER_WIN          3       /* heading-delta window (spans) */
#define COP_CORNER_LOOK_MIN     3       /* min spans of look-ahead */
#define COP_CORNER_LOOK_MAX     12      /* max spans of look-ahead */
#define COP_CORNER_LOOK_SPD  0x8000     /* speed / this = extra look-ahead spans */
#define COP_CORNER_SHARP_THRESH 0x180   /* |heading delta| over the window that
                                         * counts as a bend worth easing for
                                         * (~0.59 of SmartAI's ==1.0 value 0x2A0) */

/* 1 when a corner sharp enough to ease for sits within the cop's speed-scaled
 * braking horizon ahead. Used to (a) suppress the catch-up throttle floor in
 * cop_drive and (b) zero the accel-boost, so the cop slows for the bend and
 * lets its route plan steer through instead of flooring into the outside wall.
 * Pure function of replicated span/heading state -> lockstep-safe. */
static int cop_corner_imminent(int slot) {
    char *cop;
    int ring, span, main_span, look, worst, d;
    int32_t spd;
    if (!cop_corner_ease_enabled()) return 0;
    cop = actor_ptr(slot);
    if (!cop) return 0;
    ring = td5_track_get_ring_length();
    if (ring <= 0) return 0;
    span = (int)ACTOR_I16(cop, ACTOR_SPAN_RAW);
    main_span = td5_track_branch_to_main_span(span);
    spd = ACTOR_I32(cop, ACTOR_LONGITUDINAL_SPEED);
    if (spd < 0) spd = -spd;
    look = COP_CORNER_LOOK_MIN + (int)(spd / COP_CORNER_LOOK_SPD);
    if (look > COP_CORNER_LOOK_MAX) look = COP_CORNER_LOOK_MAX;
    worst = 0;
    for (d = 0; d <= look; d++) {
        int s0 = (((main_span + d) % ring) + ring) % ring;
        int s1 = (((main_span + d + COP_CORNER_WIN) % ring) + ring) % ring;
        int turn = smart_ang_signed(td5_track_get_primary_route_heading(s1)
                                    - td5_track_get_primary_route_heading(s0));
        int at = turn < 0 ? -turn : turn;
        if (at > worst) worst = at;
    }
    return worst >= COP_CORNER_SHARP_THRESH;
}

/* [COP OVERHAUL 2026-06-29] Q8 (0x100 = 1.0) propulsion multiplier for a chasing
 * cop, applied to the traffic-integrator throttle in td5_physics_update_traffic.
 * 1.0 (no boost) for non-cops, idle cops, an imminent corner (so the cop eases
 * for the bend), or once the cop has reached its catch-up cap. Below the cap it
 * scales up with the speed deficit so the cop out-accelerates a faster suspect
 * on straights, then tapers back to 1.0 near the cap (self-limiting). Same cap
 * (target_speed * cop_catchup_pct/100, floored at cop_min_speed) the cop_drive
 * catch-up gate uses. Deterministic: replicated speeds/spans + env knob only. */
int td5_ai_cop_chase_throttle_boost_q8(int slot) {
    char *cop, *t;
    int tgt, maxb;
    int32_t cabs, tabs, cap, deficit, boost;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0x100;
    if (!td5_ai_cop_is_chasing(slot)) return 0x100;
    tgt = g_cop_target[slot];
    if (tgt < 0 || tgt >= TD5_MAX_TOTAL_ACTORS) return 0x100;
    if (cop_corner_imminent(slot)) return 0x100;        /* ease for the bend */
    cop = actor_ptr(slot); t = actor_ptr(tgt);
    if (!cop || !t) return 0x100;
    cabs = ACTOR_I32(cop, ACTOR_LONGITUDINAL_SPEED); if (cabs < 0) cabs = -cabs;
    tabs = ACTOR_I32(t,   ACTOR_LONGITUDINAL_SPEED); if (tabs < 0) tabs = -tabs;
    cap = (int32_t)((int64_t)tabs * g_td5.ini.cop_catchup_pct / 100);
    if (cap < g_td5.ini.cop_min_speed) cap = g_td5.ini.cop_min_speed;
    if (cap <= 0 || cabs >= cap) return 0x100;          /* at/above cap -> coast */
    /* deficit fraction (Q8): (cap - cabs)/cap, in [0,0x100]. */
    deficit = (int32_t)((((int64_t)(cap - cabs)) << 8) / cap);
    if (deficit < 0)     deficit = 0;
    if (deficit > 0x100) deficit = 0x100;
    maxb = cop_chase_accel_max_pct();                   /* e.g. 280 */
    /* boost = 1.0 + (maxb/100 - 1.0) * deficit  (all Q8). */
    boost = 0x100 + (int32_t)((((int64_t)((maxb - 100) * 0x100 / 100)) * deficit) >> 8);
    if (boost < 0x100) boost = 0x100;
    return boost;
}

static void cop_drive(int slot) {
    char *cop = actor_ptr(slot);
    int   tgt = g_cop_target[slot];

    /* Run the base driver. A RACER-slot cop (MP cop chase, slot < traffic base)
     * MUST use the RACER AI (route-follow + throttle) — the traffic driver braked
     * a racer slot to a dead stop (the cop never moved). A TRAFFIC-slot cop keeps
     * the traffic driver (keeps it on the paved band). Either sets steering, the
     * BRAKE_FLAG, and a base throttle command; the catch-up + ram layers below
     * then override. */
    if (slot < g_traffic_slot_base || cop_racer_drive_enabled())
        td5_ai_update_track_behavior(slot);
    else
        traffic_drive_normal(slot);

    /* [#6 2026-06-20] Chase spin-up: for the first cop_chase_spinup_ticks() of a
     * fresh chase, DON'T force the catch-up throttle — let the base driver above
     * bring the cop up to speed gently and settle it onto the road before the
     * sprint, so it never floors itself into a wall the instant a chase starts. */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        if (s_cop_chase_ticks[slot] < (int16_t)0x7FFF) s_cop_chase_ticks[slot]++;
        if (s_cop_chase_ticks[slot] <= cop_chase_spinup_ticks())
            return;
    }

    /* [MP COP CHASE — ram oscillator 2026-06-23] Chase the suspect, then crash into
     * it REPEATEDLY: once adjacent the cop REVERSES to open a run-up gap, then
     * LUNGES forward to ram — looping until the suspect is arrested. (Just sitting
     * alongside did no damage; the reverse gives it momentum to hit hard.) */
    if (cop_ram_enabled() && slot < g_traffic_slot_base &&
        g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active &&
        tgt >= 0 && tgt < TD5_MAX_TOTAL_ACTORS) {
        int cop_span = (int)ACTOR_I16(cop, ACTOR_SPAN_RAW);
        int tgt_span = (int)ACTOR_I16(actor_ptr(tgt), ACTOR_SPAN_RAW);
        /* Branch-aware gap: fold branch-corridor spans onto the main ring. Branch
         * (fork) spans are numbered far PAST the main ring, so a raw difference made
         * the cop think the suspect was miles away the instant it took a fork -> the
         * cop went "far" and gave up the chase. smart_span_gap is wrap-aware. */
        int ring_len = td5_track_get_ring_length();
        int cop_main = (ring_len > 0) ? td5_track_branch_to_main_span(cop_span) : cop_span;
        int tgt_main = (ring_len > 0) ? td5_track_branch_to_main_span(tgt_span) : tgt_span;
        int gap = (ring_len > 0) ? smart_iabs(smart_span_gap(cop_main, tgt_main, ring_len))
                                 : smart_iabs(cop_span - tgt_span);
        int32_t dev  = cop_heading_error(slot, tgt);
        int32_t adev = (dev < 0) ? -dev : dev;
        int phase = s_cop_ram_phase[slot];

        /* Stuck detection: if the cop has barely moved for a while it's wedged
         * (typically against a wall) -> reverse out with a hard wiggling steer. */
        {
            int32_t cx = ACTOR_I32(cop, ACTOR_WORLD_POS_X);
            int32_t cz = ACTOR_I32(cop, ACTOR_WORLD_POS_Z);
            int32_t moved = smart_iabs(cx - s_cop_ram_lastx[slot]) +
                            smart_iabs(cz - s_cop_ram_lastz[slot]);
            s_cop_ram_lastx[slot] = cx;
            s_cop_ram_lastz[slot] = cz;
            if (moved < COP_STUCK_MOVE) {
                if (s_cop_ram_stuck[slot] < 0x3FFF) s_cop_ram_stuck[slot]++;
            } else {
                s_cop_ram_stuck[slot] = 0;
            }
        }

        if ((g_ai_frame_counter % 30u) == 0u)
            TD5_LOG_I(LOG_TAG,
                "cop_ram DIAG: slot=%d ramphase=%d tgt=%d cop_span=%d tgt_span=%d "
                "cop_main=%d tgt_main=%d copbr=%d tgtbr=%d gap=%d "
                "adev=%d timer=%d stuck=%d steer_cmd=%d throttle=%d face=%d",
                slot, phase, tgt, cop_span, tgt_span, cop_main, tgt_main,
                (ring_len > 0 && cop_span >= ring_len), (ring_len > 0 && tgt_span >= ring_len),
                gap, (int)adev, (int)s_cop_ram_timer[slot],
                (int)s_cop_ram_stuck[slot],
                (int)ACTOR_I32(cop, ACTOR_STEERING_CMD),
                (int)ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER),
                (int)((ACTOR_I32(cop, ACTOR_YAW_ACCUM) >> 8) & 0xFFF));

        cop_ram_steer(slot, dev);   /* always aim at the suspect (speed-aware) */
        /* FAR -> navigate toward the suspect. */
        if (gap > COP_RAM_SPAN_RANGE) {
            s_cop_ram_phase[slot] = COP_RAM_LUNGE;
            /* If the suspect is BEHIND the cop (it overshot far past), DON'T keep
             * driving forward away from it — brake hard; the low-speed (=hard) steer
             * then U-turns the cop back toward the suspect. This is the "drove off and
             * never came back" fix. */
            if (adev >= COP_BEHIND_DEV) {
                ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
                ACTOR_U8(cop,  ACTOR_BRAKE_FLAG)      = 1;
                return;
            }
            /* Suspect ahead -> catch-up toward it, RESPECTING the base brake so it
             * doesn't fly off a corner. */
            if (ACTOR_U8(cop, ACTOR_BRAKE_FLAG))
                return;
            {
                int32_t tabs = ACTOR_I32(actor_ptr(tgt), ACTOR_LONGITUDINAL_SPEED);
                int32_t cabs = ACTOR_I32(cop, ACTOR_LONGITUDINAL_SPEED);
                int16_t ai_cmd = ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER);
                int32_t cap;
                tabs = tabs < 0 ? -tabs : tabs; cabs = cabs < 0 ? -cabs : cabs;
                cap = (int32_t)((int64_t)tabs * g_td5.ini.cop_catchup_pct / 100);
                if (cap < g_td5.ini.cop_min_speed) cap = g_td5.ini.cop_min_speed;
                if (cabs < cap) {
                    if (ai_cmd >= 0 && (int16_t)COP_FULL_THROTTLE > ai_cmd)
                        ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = (int16_t)COP_FULL_THROTTLE;
                } else if (ai_cmd > 0) {
                    ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = 0;
                }
            }
            return;
        }

        /* CLOSE -> alignment-proportional ram (NO reverse — it was too slow/awkward).
         * The cop only floors while FACING the suspect; the instant the suspect slides
         * off-centre it COASTS (killing the overshoot fast), and if the suspect ends up
         * BEHIND it BRAKES hard so the (hard at low speed) steer whips it through a
         * quick forward U-turn back onto the suspect. A stall kicks it forward. */
        (void)phase;
        if (adev >= COP_BEHIND_DEV) {
            /* Suspect behind (overshot) -> BRAKE hard for a quick steer-driven forward
             * U-turn back onto it (no reverse). */
            ACTOR_U8(cop,  ACTOR_BRAKE_FLAG)      = 1;
            ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        } else if (gap <= COP_RAM_CLOSE || adev < COP_ALIGNED_DEV) {
            /* Right on top of the suspect (BULLDOZE — constant full throttle, the hard
             * steer keeps grinding into it) OR facing it (RAM). No coast/brake here, so
             * the cop doesn't fall into the short accel/brake jitter once it reaches you;
             * it keeps pushing/ramming continuously. */
            ACTOR_U8(cop,  ACTOR_BRAKE_FLAG)      = 0;
            ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = (int16_t)COP_FULL_THROTTLE;
        } else {
            /* Mid-range, suspect off to the side -> COAST so it bleeds speed and the
             * hard steer curves it back on instead of blasting straight past. */
            ACTOR_U8(cop,  ACTOR_BRAKE_FLAG)      = 0;
            ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = 0;
        }
        return;
    }

    /* Not an MP cop chase cop (or ram disabled) -> legacy catch-up driver. */
    if (ACTOR_U8(cop, ACTOR_BRAKE_FLAG))
        return;
    /* [DODGE 2026-06-24] If the road-following brain (traffic_drive_normal above)
     * is actively steering around a car ahead this tick — i.e. it set a lane
     * bias to change lanes for a close peer — DON'T slam the catch-up throttle
     * into the obstacle. Leave the route plan's eased throttle so the cop bleeds
     * speed and completes the lane change instead of rear-ending the peer at
     * 1.5x catch-up speed. This is the core of "the police crashes 80% of the
     * time and never makes it to overtake": the catch-up sprint used to override
     * the dodge and ram the traffic car ahead. Catch-up resumes the instant the
     * lane is clear (bias back to 0). The brake-flag return just above already
     * covers the no-clear-lane case (route plan braked). */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && s_traffic_lane_bias[slot] != 0) {
        if ((g_ai_frame_counter % 30u) == 0u)
            TD5_LOG_I(LOG_TAG, "cop_dodge: slot=%d easing around peer (lane_bias=%d) — no catch-up floor",
                      slot, (int)s_traffic_lane_bias[slot]);
        return;
    }
    /* [COP OVERHAUL 2026-06-29] Predictive corner easing: if a sharp bend sits
     * within the cop's speed-scaled braking horizon, DON'T floor the catch-up
     * throttle — leave the route plan's eased throttle so the cop slows and
     * steers through the corner instead of flooring into the outside wall. The
     * accel rubber-band in td5_physics_update_traffic is likewise zeroed for an
     * imminent corner (cop_corner_imminent), so the eased throttle is not
     * re-amplified. The accel-boost then resumes the instant the road straightens
     * out (this is the wall-avoidance half of the overhaul). */
    if (cop_corner_imminent(slot)) {
        if ((g_ai_frame_counter % 30u) == 0u)
            TD5_LOG_I(LOG_TAG, "cop_corner_ease: slot=%d bend ahead — no catch-up floor", slot);
        return;
    }
    if (tgt >= 0 && tgt < TD5_MAX_TOTAL_ACTORS) {
        int32_t tspd = ACTOR_I32(actor_ptr(tgt), ACTOR_LONGITUDINAL_SPEED);
        int32_t cspd = ACTOR_I32(cop, ACTOR_LONGITUDINAL_SPEED);
        int32_t tabs = tspd < 0 ? -tspd : tspd;
        int32_t cabs = cspd < 0 ? -cspd : cspd;
        int32_t cap  = (int32_t)((int64_t)tabs * g_td5.ini.cop_catchup_pct / 100);
        int16_t ai_cmd = ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER);
        if (cap < g_td5.ini.cop_min_speed) cap = g_td5.ini.cop_min_speed;
        if (cabs < cap) {
            if (ai_cmd >= 0 && (int16_t)COP_FULL_THROTTLE > ai_cmd)
                ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = (int16_t)COP_FULL_THROTTLE;
        } else if (ai_cmd > 0) {
            ACTOR_I16(cop, ACTOR_ENCOUNTER_STEER) = 0;
        }
    }
}

static void ai_update_single_traffic(int slot) {
    /* [round H HH] A police ROADBLOCK car (td5_police.c) is parked across the road:
     * held at its spot, no route plan, no lane follow, never a wreck. */
    if (td5_police_block_slot(slot)) {
        g_actor_broken_down[slot]  = 0;
        g_actor_broken_ticks[slot] = 0;
        td5_police_block_hold(slot);
        return;
    }
    /* Broken-down traffic/cop: park it (brake, no throttle) so it sits and
     * smokes until the timer clears + it is recycled. Skip all driving. */
    if (g_actor_broken_down[slot]) {
        ai_apply_stop_command(actor_ptr(slot));
        return;
    }
    /* [round H HH] Ordinary traffic heading into a police roadblock brakes and
     * waits behind it (it would otherwise drive into the parked cars). */
    if (!g_cop_is_cop[slot] &&
        td5_police_traffic_blocked(slot, (int)(int16_t)ACTOR_I16(actor_ptr(slot), ACTOR_SPAN_NORMALIZED),
                                   route_state(slot)[RS_ROUTE_DIRECTION_POLARITY] != 0)) {
        ai_apply_stop_command(actor_ptr(slot));
        return;
    }

    /* Police: a CHASING cop drives as a racer aimed at its target (cop_drive
     * runs the full racer AI with the aim-point overridden onto the chased car,
     * then forces the catch-up throttle). An IDLE or PULLOVER cop drives as
     * ordinary traffic (so it cruises before a chase and coasts to a halt in
     * front of the target while pulling it over). */
    if (g_cop_is_cop[slot] && g_cop_phase[slot] == COP_CHASING) {
        cop_drive(slot);
#ifndef TD5RE_RELEASE
        /* [round H HH] DEV: the `police` self-test holds the pursuers back: level 1 keeps
         * them 80 m off the target (and the scheduler grants no pull-over), level 2 brakes them */
        if (td5_police_dev_slow() == 2 ||
            (td5_police_dev_slow() == 1 && g_cop_target[slot] >= 0 &&
             smart_iabs(ACTOR_I32(actor_ptr(slot), ACTOR_WORLD_POS_X) - ACTOR_I32(actor_ptr(g_cop_target[slot]), ACTOR_WORLD_POS_X)) / 256 +
             smart_iabs(ACTOR_I32(actor_ptr(slot), ACTOR_WORLD_POS_Z) - ACTOR_I32(actor_ptr(g_cop_target[slot]), ACTOR_WORLD_POS_Z)) / 256 < 80 * 330)) {
            ACTOR_U8(actor_ptr(slot),  ACTOR_BRAKE_FLAG)      = 1;
            ACTOR_I16(actor_ptr(slot), ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;
        }
        if (td5_police_dev_slow() == 1) s_cop_stall_ticks[slot] = 0;   /* a held cop is not a stalled one */
#endif
        return;
    }

    /* Normal traffic update: route plan + (TD6) road-lane clamp + jam-escape.
     * [#18] The road clamp keeps TD6 traffic off sidewalk/shoulder lanes; the
     * collision-escape frees a car jammed too long. (Both now live in
     * traffic_drive_normal, shared with the chasing-cop driver.) */
    traffic_drive_normal(slot);
    /* UpdateTrafficActorMotion(slot) would follow in the physics module */
}

/* ========================================================================
 * Per-frame AI setup — rubber-band + route state refresh.
 * Called once before the interleaved per-actor loop.
 * Matches the top of UpdateRaceActors (0x436A70) before the actor loop.
 * ======================================================================== */
void td5_ai_pre_tick(void) {
    td5_ai_compute_rubber_band();
    td5_ai_refresh_route_state();
    g_ai_frame_counter++;
}

/* ========================================================================
 * Per-actor AI dispatch — call for each slot before physics.
 * Matches the per-actor body of UpdateRaceActors (0x436A70):
 *   racer slots: ai_update_single_racer(slot) [CONFIRMED @ 0x436E1D]
 *   traffic slots: ai_update_single_traffic(slot)
 * ======================================================================== */
/* [MP COP CHASE 2026-06-22] Arm a RACER slot as an AI-driven cop so the chase
 * driver (cop_drive) takes it over in td5_ai_update_actor and phys_top_speed
 * uncaps it (td5_ai_cop_is_chasing). is_ai==0 leaves the slot human-driven. */
void td5_ai_roam_mark_cop(int slot, int is_cop) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    g_cop_is_cop[slot] = (uint8_t)(is_cop ? 1 : 0);
    g_cop_phase[slot]  = COP_IDLE;
    g_cop_target[slot] = -1;
}

/* [round H HH] The pursuit layer (td5_police.c) ends EVERY chase on racer `target`
 * (a bust or an escape): each cop chasing / pulling it over lets go (pull-over hold
 * released, chase cooldown), and leaves that car alone for its re-chase cooldown.
 * The cops stay cops and drive on as traffic. */
void td5_ai_police_end_chases(int target) {
    for (int k = g_traffic_slot_base; k < TD5_MAX_TOTAL_ACTORS; k++) {
        if (!g_cop_is_cop[k] || g_cop_target[k] != target) continue;
        if (g_cop_phase[k] != COP_CHASING && g_cop_phase[k] != COP_PULLOVER) continue;
        if (g_cop_phase[k] == COP_PULLOVER && target >= 0 && target < TD5_MAX_TOTAL_ACTORS)
            g_encounter_active[target] = 0;
        cop_end_chase(k);
        s_cop_rebust_target[k] = (int8_t)target;
        s_cop_rebust_ticks[k]  = (int16_t)cop_rebust_cooldown();
        TD5_LOG_I(LOG_TAG, "cop_chase END (pursuit layer): cop=%d target=%d", k, target);
    }
}

/* [round H HH] Make idle cop `cop` chase racer `target` now (the racer rammed it).
 * Same state the scheduler's acquire writes. Returns 1 when the chase started. */
int td5_ai_police_force_chase(int cop, int target) {
    char *a;
    if (cop < g_traffic_slot_base || cop >= TD5_MAX_TOTAL_ACTORS) return 0;
    if (target < 0 || target >= g_traffic_slot_base) return 0;
    if (!g_cop_is_cop[cop] || g_actor_broken_down[cop] || td5_ai_traffic_dynamic_parked(cop)) return 0;
    if (g_cop_phase[cop] != COP_IDLE) return g_cop_target[cop] == target;
    g_cop_target[cop]          = (int8_t)target;
    g_cop_phase[cop]           = COP_CHASING;
    g_cop_cooldown[cop]        = 0;
    s_cop_best_gap[cop]        = 0x7FFFFFFF;
    s_cop_stall_ticks[cop]     = 0;
    s_cop_chase_ticks[cop]     = 0;
    a = actor_ptr(cop);
    if (route_state(cop)[RS_ROUTE_DIRECTION_POLARITY] != 0) {
        route_state(cop)[RS_ROUTE_DIRECTION_POLARITY] = 0;
        td5_track_compute_heading((TD5_Actor *)a);
        ACTOR_I32(a, ACTOR_LIN_VEL_X) = 0;
        ACTOR_I32(a, ACTOR_LIN_VEL_Z) = 0;
    }
    TD5_LOG_I(LOG_TAG, "cop_chase START (rammed): cop=%d target=%d", cop, target);
    return 1;
}

void td5_ai_cop_chase_setup(int cop_slot, int is_ai) {
    if (cop_slot < 0 || cop_slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (!is_ai) return;
    g_cop_is_cop[cop_slot] = 1;
    g_cop_phase[cop_slot]  = COP_CHASING;
    g_cop_target[cop_slot] = -1;
    TD5_LOG_I(LOG_TAG, "cop_chase_setup: slot=%d AI cop armed", cop_slot);
}

/* [round Y YE item 3] INFECT: keep the current target only while it is still a
 * SUSPECT. Infection resets the converted car's g_wanted_damage_state to 0x1000,
 * so the old keep test (damage > 0 only) held a cop on a car that had just become
 * a fellow cop whenever no other suspect was COP_RETARGET_MARGIN spans closer.
 * TD5RE_COP_KEEP_SUSPECT_ONLY=0 restores the old test. TD5RE-only. */
static int cop_keep_suspect_only(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_COP_KEEP_SUSPECT_ONLY");
        TD5_LOG_I(LOG_TAG, "cop_retarget knob: TD5RE_COP_KEEP_SUSPECT_ONLY=%d", s);
    }
    return s;
}

/* Pick the nearest still-active suspect (by track span) as the AI cop's chase
 * target — gives cop_drive its catch-up speed reference. */
static void mp_cop_pick_target(int cop_slot) {
    char *cop = actor_ptr(cop_slot);
    int cop_span, best = -1, best_d = 0x7FFFFFFF, s;
    /* Suspects are ONLY the active HUMAN players (slots 0..num_human_players-1).
     * Slots beyond that are disabled decoration cars (their g_wanted_damage_state
     * is still 0x1000), so the old loop locked the cop onto a PARKED car and drove
     * into a wall trying to reach it. */
    int nsusp = g_td5.num_human_players;
    int cur, cur_d = 0x7FFFFFFF;
    if (!cop) return;
    if (nsusp > TD5_MAX_RACER_SLOTS) nsusp = TD5_MAX_RACER_SLOTS;
    cop_span = (int)ACTOR_I16(cop, ACTOR_SPAN_RAW);

    /* Dynamic proximity targeting: chase the NEAREST active human suspect, switching
     * to another only when it is clearly closer (COP_RETARGET_MARGIN) so the cop
     * doesn't flip-flop tick to tick. Drops a target that gets arrested. */
    for (s = 0; s < nsusp; s++) {
        char *a; int d;
        if (s == cop_slot) continue;                   /* the (human) cop is not a suspect */
        if (td5_game_cop_chase_is_cop(s)) continue;    /* [MP AI TEST PLAYERS] don't chase fellow cops */
        if (g_wanted_damage_state[s] <= 0) continue;   /* already arrested */
        a = actor_ptr(s);
        if (!a) continue;
        d = (int)ACTOR_I16(a, ACTOR_SPAN_RAW) - cop_span;
        if (d < 0) d = -d;
        if (d < best_d) { best_d = d; best = s; }
    }

    cur = g_cop_target[cop_slot];
    if (cur >= 0 && cur < nsusp && cur != cop_slot && g_wanted_damage_state[cur] > 0 &&
        (!cop_keep_suspect_only() || !td5_game_cop_chase_is_cop(cur))) {
        int cd = (int)ACTOR_I16(actor_ptr(cur), ACTOR_SPAN_RAW) - cop_span;
        cur_d = (cd < 0) ? -cd : cd;
        /* Keep the current suspect unless another is meaningfully closer. */
        if (best < 0 || best == cur || best_d + COP_RETARGET_MARGIN >= cur_d)
            return;
    }
    if (cur >= 0 && cur != best && cur < nsusp && td5_game_cop_chase_is_cop(cur))
        TD5_LOG_I(LOG_TAG, "cop_retarget: cop=%d drops target %d (now a cop) -> %d",
                  cop_slot, cur, best);
    g_cop_target[cop_slot] = best;
}

void td5_ai_update_actor(int slot) {
    if (slot < 0 || slot >= g_active_actor_count)
        return;

    if (slot < g_traffic_slot_base) {
        /* [MP COP CHASE] An AI-driven cop racer slot chases the suspects via the
         * road-safe cop driver (cop_drive) instead of the normal racer AI. */
        if (g_cop_is_cop[slot] && g_cop_phase[slot] == COP_CHASING &&
            g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE) {
            mp_cop_pick_target(slot);
            cop_drive(slot);
            return;
        }
        ai_update_single_racer(slot);
    } else {
        ai_update_single_traffic(slot);
    }
}


/* ============================================================
 * [CITATION-SWEEP 2026-05-21] Phase 1 audit-header refresh
 *
 * The following L3 Ghidra functions are ported (or folded) into
 * this file but were missed by build_confidence_map.py's
 * 2026-05-18 citation scan due to snake_case rename or
 * multi-line comment wraps. Listed here so the next confidence-
 * map run promotes them L3 -> L4 (cited without precision
 * keywords). Per-function audits remain a separate Phase 4 task.
 *
 * Source: re/analysis/l3_triage_2026-05-21.csv +
 *         re/analysis/phase1_manifest_assignment.csv
 *
 *   0x0043D4E0  UpdateWantedDamageIndicator  [ARCH-DIVERGENCE: HUD overlay - not in td5_ai.c; L5 sweep 2026-05-21]
 *     Orig (Ghidra-verified 0x0043D4E0): queues two translucent HUD quads into
 *     QueueTranslucentPrimitiveBatch using gWantedDamageStateTable[slot] and
 *     fixed BGRA constants (0x43000000 fill). The port has no equivalent
 *     because the wanted-mode overlay is rendered through td5_hud.c's generic
 *     HUD primitive path keyed off g_wantedModeEnabled + the table at
 *     td5_ai.c:308. Listed under AI because it reads ai-owned state.
 *   0x0043FB90  ReadCompressedTrackStreamChunk  [ARCH-DIVERGENCE: inflate stream callback removed; L5 sweep 2026-05-21]
 *     Orig (Ghidra-verified 0x0043FB90): tiny fwrite-to-output callback for
 *     the orig binary's streaming zlib inflate (writes g_zipDecompressOutputPtr
 *     to g_zipDecompressOutputFile). Port uses td5_inflate_mem_to_mem in
 *     td5_inflate.c (no streaming callback needed). Not implemented anywhere.
 */

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_ai_world_shift(int32_t sx, int32_t sz)
{
    int i;
    for (i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) { s_cop_ram_lastx[i] += (sx) * 256; s_cop_ram_lastz[i] += (sz) * 256; }
}
