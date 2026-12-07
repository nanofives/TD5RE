/* td5_replay.c -- full ghost-state "View Replay" recorder (PORT-ONLY).
 *
 * Records the actual per-tick transform of every actor (player, AI opponents,
 * traffic) during the real race and poses them straight back on "View Replay",
 * with the sim (AI/physics/traffic-spawn) fully disabled so the replay cannot
 * deviate. See td5_replay.h for the full rationale and lifecycle.
 */
#include "td5_types.h"          /* g_traffic_slot_base, TD5_MAX_* */
#include "td5_platform.h"       /* TD5_LOG_* */
#include "td5_race_state.h"     /* td5_game_get_actor, td5_game_get_total_actor_count */
#include "td5_ai.h"             /* td5_ai_traffic_get_draw_alpha, td5_ai_traffic_replay_force */
#include "td5_damage.h"         /* td5_damage_smoke_tier (recorded for replay smoke) */
#include "td5_config.h"         /* td5_env_flag_on */
#include "td5_replay.h"
#include "td5_roam_mode.h"     /* [round F FB] roam replay: world origin */
#include "td5_roam_race.h"     /* [round F FB] roam replay: race state + GO serial */
#include "td5_roam_traffic.h"  /* [round F FB] roam replay: traffic alpha / parked */
#include "td5_roam_cops.h"     /* [round F FB] roam replay: light bar + siren */
#include "td5_roam_stream.h"   /* [round F FB] roam replay: the tiles under the posed car */
#include "td5_roam_tvcam.h"    /* [round G GE] the TV-style street cameras */
#include "../../../re/include/td5_actor_struct.h"  /* TD5_Actor field layout */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#define LOG_TAG "replay"

/* Safety cap on recorded live sub-ticks (~20 min at the 30 Hz fixed tick).
 * A full snapshot is ~130 bytes/actor; 12 actors * 36000 ticks ~= 56 MB worst
 * case. Real races are a fraction of this; recording freezes (stops growing)
 * once the cap is hit rather than allocating without bound. */
#define TD5_REPLAY_MAX_TICKS  36000

/* Per-actor per-tick snapshot. Plain struct (internal buffer -- no on-disk
 * layout, so natural alignment is fine). Carries the pose plus the cosmetic
 * fields the renderer derives per frame (wheels, taillights, tire spin) so a
 * posed car looks alive, not frozen. */
typedef struct {
    TD5_Vec3_Fixed    world_pos;            /* +0x1FC */
    TD5_Vec3_Float    render_pos;           /* +0x144 */
    TD5_Mat3x3        rotation_matrix;      /* +0x120 */
    TD5_EulerAccum    euler_accum;          /* +0x1F0 */
    TD5_DisplayAngles display_angles;       /* +0x208 */
    int32_t           longitudinal_speed;   /* +0x314 (engine audio / HUD speed) */
    int16_t           slip_x;               /* +0x340 accumulated_tire_slip_x */
    int16_t           slip_z;               /* +0x342 accumulated_tire_slip_z */
    int16_t           slip_metric;          /* +0x33C current_slip_metric */
    int16_t           traffic_alpha;        /* recorded draw-alpha; -1 = racer/not traffic */
    /* Track-position block (+0x080..0x08C). Normally produced each tick by the
     * physics/track walker -- which ghost replay SKIPS -- so it must be recorded
     * and restored or it freezes on the countdown-end value. The span-keyed
     * cinematic trackside replay camera (SelectTracksideCameraProfile reads
     * actor+0x80) then never cuts between shots, and race-order / lap / minimap
     * read stale span data. */
    int16_t           track_span_raw;         /* +0x080 span the replay camera keys on */
    int16_t           track_span_normalized;  /* +0x082 */
    int16_t           track_span_accumulated; /* +0x084 */
    int16_t           track_span_high_water;  /* +0x086 race-order sort key */
    int16_t           track_contact_vertex_A; /* +0x088 */
    int16_t           track_contact_vertex_B; /* +0x08A */
    uint8_t           track_sub_lane_index;   /* +0x08C */
    uint8_t           wheel_display_angles_pad;/* keep the 16-short array 2-aligned */
    int16_t           wheel_display_angles[16]; /* +0x210 (4 wheels x 4 shorts) */
    uint8_t           current_gear;         /* +0x36B */
    uint8_t           brake_flag;           /* +0x36D */
    uint8_t           handbrake_flag;       /* +0x36E */
    /* [REPLAY WRECK SMOKE 2026-07-22] The wreck plume + tiered damage smoke are
     * driven by live sim state (g_actor_broken_down[] / the hidden damage-health
     * meter). A ghost replay SKIPS the sim, so that state resets to 0 and broken
     * cars stop smoking on playback. Record the derived flags per tick and let
     * the render smoke dispatch read them back during replay. */
    uint8_t           broken_down;          /* td5_ai_actor_is_broken_down(slot) */
    uint8_t           damage_tier;          /* td5_damage_smoke_tier(slot) 0..3 */
    uint8_t           _pad;
} TD5_ReplaySnap;

/* ---- Recorder / player state (process-lifetime; buffer survives the gap
 * between the recorded race ending and the View-Replay race starting) ------- */
static int             s_ghost_init;        /* env flag resolved yet? */
static int             s_ghost_enabled;     /* cached TD5RE_GHOST_REPLAY */
static TD5_ReplaySnap *s_buf;               /* flat [frame*actor_count + slot] */
static int             s_actor_count;       /* actors captured per frame */
static int             s_frame_count;       /* frames captured */
static int             s_frame_capacity;    /* frames allocated */
static int             s_recording;         /* armed for record this race */
static int             s_capped_logged;     /* one-shot cap warning */

/* [REPLAY WRECK SMOKE 2026-07-22] The frame posed on the current tick + its
 * actor count, so td5_replay_actor_broken / _smoke_tier can hand the recorded
 * wreck/damage state back to the render smoke dispatch (the sim that produces
 * it live is skipped during a ghost replay). Set each tick in pose_tick. */
static const TD5_ReplaySnap *s_pose_frame;
static int                    s_pose_count;

int td5_replay_actor_broken(int slot)
{
    if (!s_pose_frame || slot < 0 || slot >= s_pose_count) return 0;
    return s_pose_frame[slot].broken_down;
}

int td5_replay_actor_smoke_tier(int slot)
{
    if (!s_pose_frame || slot < 0 || slot >= s_pose_count) return 0;
    return s_pose_frame[slot].damage_tier;
}

int td5_replay_ghost_enabled(void)
{
    if (!s_ghost_init) {
        s_ghost_enabled = td5_env_flag_on("TD5RE_GHOST_REPLAY");  /* default ON */
        s_ghost_init = 1;
        TD5_LOG_I(LOG_TAG, "ghost-state replay %s (TD5RE_GHOST_REPLAY)",
                  s_ghost_enabled ? "enabled" : "disabled (legacy input re-sim)");
    }
    return s_ghost_enabled;
}

int td5_replay_is_recording(void) { return s_recording; }
int td5_replay_frame_count(void)  { return s_frame_count; }
size_t td5_replay_buffer_bytes(void)
{
    return s_buf ? (size_t)s_frame_capacity * (size_t)s_actor_count * sizeof(TD5_ReplaySnap) : 0u;
}

int td5_replay_playback_at_end(uint32_t sim_tick)
{
    return (s_frame_count > 0) && ((int)sim_tick >= s_frame_count);
}

/* Grow the frame buffer to hold at least `frames` frames (doubling). Returns 1
 * on success, 0 if allocation failed (recording then freezes). */
static int replay_reserve(int frames)
{
    int new_cap;
    TD5_ReplaySnap *nb;
    if (frames <= s_frame_capacity) return 1;
    new_cap = s_frame_capacity ? s_frame_capacity : 512;
    while (new_cap < frames) new_cap *= 2;
    nb = (TD5_ReplaySnap *)realloc(s_buf,
             (size_t)new_cap * (size_t)s_actor_count * sizeof(TD5_ReplaySnap));
    if (!nb) {
        TD5_LOG_E(LOG_TAG, "replay buffer realloc failed at %d frames -- recording stops", frames);
        return 0;
    }
    s_buf = nb;
    s_frame_capacity = new_cap;
    return 1;
}

void td5_replay_begin_record(void)
{
    if (!td5_replay_ghost_enabled()) return;
    s_actor_count = td5_game_get_total_actor_count();
    if (s_actor_count <= 0 || s_actor_count > TD5_MAX_TOTAL_ACTORS)
        s_actor_count = TD5_MAX_TOTAL_ACTORS;
    /* Reset the buffer for a fresh recording. Keep any prior allocation only if
     * the actor count matches; otherwise the per-frame stride changed, so free
     * and start over. */
    free(s_buf);
    s_buf = NULL;
    s_frame_capacity = 0;
    s_frame_count = 0;
    s_capped_logged = 0;
    s_pose_frame = NULL;
    s_pose_count = 0;
    s_recording = 1;
    TD5_LOG_I(LOG_TAG, "recording begin: actors/frame=%d", s_actor_count);
}

void td5_replay_discard(void)
{
    free(s_buf);
    s_buf = NULL;
    s_frame_capacity = 0;
    s_frame_count = 0;
    s_capped_logged = 0;
    s_pose_frame = NULL;
    s_pose_count = 0;
    s_recording = 0;
    TD5_LOG_I(LOG_TAG, "recording off for this race (no View Replay), buffer freed");
}

void td5_replay_begin_playback(void)
{
    if (!td5_replay_ghost_enabled()) return;
    s_recording = 0;
    if (s_frame_count <= 0 || !s_buf) {
        TD5_LOG_W(LOG_TAG, "playback begin: no recorded frames -- replay will pose nothing");
        return;
    }
    TD5_LOG_I(LOG_TAG, "playback begin: frames=%d actors/frame=%d", s_frame_count, s_actor_count);
}

/* Snapshot one actor into `dst`. */
static void replay_capture_actor(TD5_ReplaySnap *dst, const TD5_Actor *a, int slot)
{
    dst->world_pos          = a->world_pos;
    dst->render_pos         = a->render_pos;
    dst->rotation_matrix    = a->rotation_matrix;
    dst->euler_accum        = a->euler_accum;
    dst->display_angles     = a->display_angles;
    dst->longitudinal_speed = a->longitudinal_speed;
    dst->slip_x             = a->accumulated_tire_slip_x;
    dst->slip_z             = a->accumulated_tire_slip_z;
    dst->slip_metric        = a->current_slip_metric;
    dst->current_gear       = a->current_gear;
    dst->brake_flag         = a->brake_flag;
    dst->handbrake_flag     = a->handbrake_flag;
    dst->broken_down        = (uint8_t)(td5_ai_actor_is_broken_down(slot) ? 1 : 0);
    { int t = td5_damage_smoke_tier(slot); dst->damage_tier = (uint8_t)(t < 0 ? 0 : (t > 3 ? 3 : t)); }
    dst->_pad               = 0;
    dst->track_span_raw         = a->track_span_raw;
    dst->track_span_normalized  = a->track_span_normalized;
    dst->track_span_accumulated = a->track_span_accumulated;
    dst->track_span_high_water  = a->track_span_high_water;
    dst->track_contact_vertex_A = a->track_contact_vertex_A;
    dst->track_contact_vertex_B = a->track_contact_vertex_B;
    dst->track_sub_lane_index   = a->track_sub_lane_index;
    dst->wheel_display_angles_pad = 0;
    memcpy(dst->wheel_display_angles, a->wheel_display_angles,
           sizeof(dst->wheel_display_angles));
    /* Traffic slots record their exact per-tick draw alpha so fade-in/out and
     * despawn (alpha 0 = invisible) reproduce without running the spawner. */
    if (slot >= g_traffic_slot_base)
        dst->traffic_alpha = (int16_t)td5_ai_traffic_get_draw_alpha(slot);
    else
        dst->traffic_alpha = -1;
}

void td5_replay_record_tick(uint32_t sim_tick)
{
    int slot;
    TD5_ReplaySnap *frame;
    if (!s_recording) return;
    if ((int)sim_tick >= TD5_REPLAY_MAX_TICKS) {
        if (!s_capped_logged) {
            TD5_LOG_W(LOG_TAG, "recording hit cap %d ticks -- freezing buffer", TD5_REPLAY_MAX_TICKS);
            s_capped_logged = 1;
        }
        return;
    }
    if (!replay_reserve((int)sim_tick + 1)) { s_recording = 0; return; }

    frame = s_buf + (size_t)sim_tick * (size_t)s_actor_count;
    for (slot = 0; slot < s_actor_count; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        if (!a) { memset(&frame[slot], 0, sizeof(frame[slot])); frame[slot].traffic_alpha = -1; continue; }
        replay_capture_actor(&frame[slot], a, slot);
    }
    if ((int)sim_tick + 1 > s_frame_count)
        s_frame_count = (int)sim_tick + 1;
}

/* Wrap a 12-bit display-angle delta into the shortest signed path [-2048,2047].
 * display_angles are masked to 0..4095 (full circle 0x1000), so a naive
 * next-minus-cur across the wrap boundary yields ~+/-4096 instead of the small
 * true per-tick step. */
static int replay_wrap_angle_delta(int d)
{
    if (d >  2048) d -= 4096;
    if (d < -2048) d += 4096;
    return d;
}

/* Pose one actor from a snapshot `src`. Writes the transform and restores the
 * cosmetic derived fields.
 *
 * [REPLAY SUB-TICK SMOOTHING 2026-07-27] Rather than zeroing the velocities,
 * reconstruct them from the delta to the NEXT recorded frame (`nxt`, or NULL on
 * the final frame). The renderer extrapolates the mesh pose per render frame by
 * `world_pos + linear_velocity * g_subTickFraction` (position) and
 * `display_angles + angular_velocity * g_subTickFraction/256` (rotation), so
 * feeding it per-tick deltas makes replay motion as smooth as the live render
 * fps instead of stepping once per 30 Hz recorded frame. With velocities zeroed
 * the extrapolation added nothing, so cars visibly stuttered at 30 Hz while the
 * FPS overlay reported the true (higher) render rate -- the "replay framerate
 * doesn't match the overlay" report. On the final frame (nxt==NULL) velocities
 * stay 0 so playback freezes cleanly on the last pose. */
static void replay_pose_actor(TD5_Actor *a, const TD5_ReplaySnap *src,
                              const TD5_ReplaySnap *nxt, int slot)
{
    a->world_pos          = src->world_pos;
    a->render_pos         = src->render_pos;
    a->rotation_matrix    = src->rotation_matrix;
    a->euler_accum        = src->euler_accum;
    a->display_angles     = src->display_angles;
    a->longitudinal_speed = src->longitudinal_speed;
    a->accumulated_tire_slip_x = src->slip_x;
    a->accumulated_tire_slip_z = src->slip_z;
    a->current_slip_metric     = src->slip_metric;
    a->current_gear       = src->current_gear;
    a->brake_flag         = src->brake_flag;
    a->handbrake_flag     = src->handbrake_flag;
    /* Restore the track-position block so the span-keyed trackside replay camera
     * cuts between shots as the recorded car advances, and race-order / lap /
     * minimap track the played-back run instead of freezing at the grid span. */
    a->track_span_raw         = src->track_span_raw;
    a->track_span_normalized  = src->track_span_normalized;
    a->track_span_accumulated = src->track_span_accumulated;
    a->track_span_high_water  = src->track_span_high_water;
    a->track_contact_vertex_A = src->track_contact_vertex_A;
    a->track_contact_vertex_B = src->track_contact_vertex_B;
    a->track_sub_lane_index   = src->track_sub_lane_index;
    memcpy(a->wheel_display_angles, src->wheel_display_angles,
           sizeof(a->wheel_display_angles));
    /* Reconstruct per-tick velocities from the delta to the next recorded frame
     * so the renderer's sub-tick extrapolation smooths playback (see the header
     * comment). No `nxt` (final frame) => zero => the pose freezes exactly. */
    if (nxt) {
        /* Position: linear_velocity is the per-tick world_pos (24.8) step the
         * renderer adds as `world_pos + linear_velocity * frac`. */
        a->linear_velocity_x = nxt->world_pos.x - src->world_pos.x;
        a->linear_velocity_y = nxt->world_pos.y - src->world_pos.y;
        a->linear_velocity_z = nxt->world_pos.z - src->world_pos.z;
        /* Rotation: the renderer adds `angular_velocity * frac/256` to the
         * 12-bit display_angles, so angular_velocity == per-tick display-angle
         * step * 256. Wrap the delta to the shortest signed path so a car
         * crossing the 4095->0 boundary doesn't spin for one tick. */
        a->angular_velocity_roll  = replay_wrap_angle_delta(
            nxt->display_angles.roll  - src->display_angles.roll)  * 256;
        a->angular_velocity_yaw   = replay_wrap_angle_delta(
            nxt->display_angles.yaw   - src->display_angles.yaw)   * 256;
        a->angular_velocity_pitch = replay_wrap_angle_delta(
            nxt->display_angles.pitch - src->display_angles.pitch) * 256;
    } else {
        a->angular_velocity_roll  = 0;
        a->angular_velocity_yaw   = 0;
        a->angular_velocity_pitch = 0;
        a->linear_velocity_x = 0;
        a->linear_velocity_y = 0;
        a->linear_velocity_z = 0;
    }
    /* Manually drive traffic visibility from the recorded alpha instead of the
     * (now-disabled) spawn/fade state machine. */
    if (slot >= g_traffic_slot_base && src->traffic_alpha >= 0)
        td5_ai_traffic_replay_force(slot, src->traffic_alpha);
}

void td5_replay_pose_tick(uint32_t sim_tick)
{
    int slot, count;
    const TD5_ReplaySnap *frame;
    const TD5_ReplaySnap *next_frame;   /* NULL on the final recorded frame */
    int idx;
    if (s_frame_count <= 0 || !s_buf) return;

    /* Clamp: if the replay runs longer than the recording, freeze on the final
     * recorded pose. */
    idx = (int)sim_tick;
    if (idx >= s_frame_count) idx = s_frame_count - 1;
    frame = s_buf + (size_t)idx * (size_t)s_actor_count;
    /* The next frame supplies the per-tick velocity deltas the renderer uses to
     * smooth sub-tick motion (see replay_pose_actor). None past the last frame,
     * so playback freezes on the final pose. */
    next_frame = (idx + 1 < s_frame_count)
                     ? s_buf + (size_t)(idx + 1) * (size_t)s_actor_count
                     : NULL;

    count = td5_game_get_total_actor_count();
    if (count > s_actor_count) count = s_actor_count;
    /* Publish this frame so the render smoke dispatch can read the recorded
     * broken-down / damage-tier state back (see td5_replay_actor_broken). */
    s_pose_frame = frame;
    s_pose_count = count;
    for (slot = 0; slot < count; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        if (!a) continue;
        replay_pose_actor(a, &frame[slot], next_frame ? &next_frame[slot] : NULL, slot);
    }
}

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_replay_world_shift(int32_t sx, int32_t sz)
{
    long i, n;
    if (!s_buf || s_frame_count <= 0 || s_actor_count <= 0) return;
    n = (long)s_frame_count * (long)s_actor_count;
    for (i = 0; i < n; i++) {
        s_buf[i].world_pos.x += (sx) * 256;
        s_buf[i].world_pos.z += (sz) * 256;
        s_buf[i].render_pos.x += (float)sx;
        s_buf[i].render_pos.z += (float)sz;
    }
}

/* ===================================================================================================
 * [round F FB item 1] VIEW REPLAY of a FREE-ROAM race (TD5RE-only). Contract in td5_replay.h; plan in
 * docs/plans/ROUND_F_FB_replays.md. Separate from the strip recorder above (which stays as it was).
 * =================================================================================================== */

#define RR_MAX_SLOTS      TD5_ROAM_MAX_SLOTS   /* the roam per-slot tables (td5_roam_mode.h): 16 + 24 + 8 = 48 */
#define RR_CHUNK_SNAPS    4096               /* snapshots per chunk */
#define RR_MAX_BYTES      ((size_t)256u << 20)   /* hard cap: recording freezes past it */
#define RR_M              430                /* place / world units per metre */

typedef struct {
    TD5_ReplaySnap s;
    uint8_t        slot;
    uint8_t        glow;      /* td5_roam_cops_glow at record time */
    uint8_t        siren;     /* 1 = a pursuing cop (siren) */
    uint8_t        _pad;
} RoamSnap;

typedef struct {
    int32_t  ox, oz;          /* world origin (PLACE units) the frame was taken in */
    uint32_t first;           /* index of its first snapshot */
    uint32_t hash;            /* FNV of the frame's slots' PLACE-frame positions (audit) */
    uint8_t  n;               /* snapshots in the frame */
    uint8_t  _pad[3];
} RoamFrame;

typedef struct { int kind, k_last, k_end, kf, side, cut; int64_t eye[3]; } RoamCam;

static struct {
    int        init, enabled, cam_enabled;
    int        recording;     /* armed for this roam session (not a replay) */
    int        playing;       /* a View Replay roam session */
    int        go_serial;     /* the GO the frames belong to (0 = none yet) */
    int        finished;      /* the recording reached the race's FINISHED (the menus offer it) */
    int        capped;
    RoamFrame *fr;
    int        nfr, capfr;
    RoamSnap **chunk;
    int        nchunk, capchunk;
    uint32_t   nsnap;
    int        play_idx;      /* next frame to pose */
    int        play_wait;     /* ticks with nothing posed since the playback session began */
    int        pose_idx;      /* frame posed this tick (-1 = none) */
    int        audit_k;       /* last frame audited (-1 = none) */
    int32_t    last_rec_ox, last_rec_oz, last_play_ox, last_play_oz;
    TD5_ReplayRoamStats st;
    RoamCam    cam[4];
} RR;

static uint32_t rr_fnv(uint32_t h, int64_t v)
{
    int i;
    for (i = 0; i < 8; i++) { h ^= (uint32_t)(v & 0xFF); h *= 16777619u; v >>= 8; }
    return h;
}

int td5_replay_roam_enabled(void)
{
    if (!RR.init) {
        RR.init = 1;
        RR.enabled = td5_env_int("TD5RE_ROAM_REPLAY", 1, 0, 1);
        RR.cam_enabled = td5_env_int("TD5RE_ROAM_REPLAY_CAM", 2, 0, 2);   /* [round G GE] 2 = TV-style (td5_roam_tvcam.h) */
        TD5_LOG_I(LOG_TAG, "roam replay %s, street cameras %s (TD5RE_ROAM_REPLAY / TD5RE_ROAM_REPLAY_CAM)",
                  RR.enabled ? "ON" : "OFF (no View Replay after a city race)",
                  RR.cam_enabled == 2 ? "TV (corners + kerbs)" : RR.cam_enabled ? "SIDE (round F FB)" : "OFF");
    }
    return RR.enabled;
}

static void rr_free(void)
{
    int i;
    for (i = 0; i < RR.nchunk; i++) free(RR.chunk[i]);
    free(RR.chunk);
    free(RR.fr);
    RR.chunk = NULL; RR.nchunk = RR.capchunk = 0;
    RR.fr = NULL; RR.nfr = RR.capfr = 0;
    RR.nsnap = 0;
    RR.go_serial = 0;
    RR.finished = 0;
    RR.capped = 0;
    memset(&RR.st, 0, sizeof RR.st);
}

static size_t rr_bytes(void)
{
    return (size_t)RR.capfr * sizeof(RoamFrame) + (size_t)RR.nchunk * RR_CHUNK_SNAPS * sizeof(RoamSnap)
         + (size_t)RR.capchunk * sizeof(RoamSnap *);
}

static RoamSnap *rr_snap(uint32_t i)
{
    return &RR.chunk[i / RR_CHUNK_SNAPS][i % RR_CHUNK_SNAPS];
}

/* room for `more` snapshots and one frame; 0 = out of memory / over the cap (recording freezes) */
static int rr_reserve(int more)
{
    if (RR.nfr + 1 > RR.capfr) {
        int nc = RR.capfr ? RR.capfr * 2 : 1024;
        RoamFrame *nf = (RoamFrame *)realloc(RR.fr, (size_t)nc * sizeof(RoamFrame));
        if (!nf) return 0;
        RR.fr = nf; RR.capfr = nc;
    }
    while (RR.nsnap + (uint32_t)more > (uint32_t)RR.nchunk * RR_CHUNK_SNAPS) {
        RoamSnap *c;
        if (rr_bytes() + RR_CHUNK_SNAPS * sizeof(RoamSnap) > RR_MAX_BYTES) return 0;
        if (RR.nchunk + 1 > RR.capchunk) {
            int nc = RR.capchunk ? RR.capchunk * 2 : 64;
            RoamSnap **np = (RoamSnap **)realloc(RR.chunk, (size_t)nc * sizeof(RoamSnap *));
            if (!np) return 0;
            RR.chunk = np; RR.capchunk = nc;
        }
        c = (RoamSnap *)malloc(RR_CHUNK_SNAPS * sizeof(RoamSnap));
        if (!c) return 0;
        RR.chunk[RR.nchunk++] = c;
    }
    return 1;
}

static int rr_slot_count(void)
{
    int n = td5_game_get_total_actor_count();
    if (n > RR_MAX_SLOTS) n = RR_MAX_SLOTS;
    return n < 0 ? 0 : n;
}

/* the slot is on the road this tick: racers always, traffic / cops while drawn */
static int rr_slot_live(int slot, int *alpha)
{
    int a = 255;
    if (slot >= g_traffic_slot_base) {
        a = td5_roam_traffic_alpha(slot);
        if (a < 0) a = 0;
        if (td5_roam_traffic_parked(slot) == 1) a = 0;
    }
    if (alpha) *alpha = a;
    return a > 0;
}

void td5_replay_roam_begin_record(void)
{
    if (!td5_replay_roam_enabled()) return;
    rr_free();
    RR.recording = 1;
    RR.playing = 0;
    RR.pose_idx = -1;
    TD5_LOG_I(LOG_TAG, "roam replay: armed for this session (frames start at the race's GO; %d B a slot, %d B a frame)",
              (int)sizeof(RoamSnap), (int)sizeof(RoamFrame));
}

void td5_replay_roam_begin_playback(void)
{
    if (!td5_replay_roam_enabled()) return;
    RR.recording = 0;
    RR.playing = 1;
    RR.play_idx = 0;
    RR.play_wait = 0;
    RR.pose_idx = -1;
    RR.st.played = 0;
    RR.st.play_hash = 2166136261u;
    RR.st.audit_rec_hash = 2166136261u;
    RR.st.audited = 0;
    RR.audit_k = -1;
    RR.st.play_mismatch = 0;
    RR.st.play_rebases = 0;
    RR.st.cam_shots = 0;
    RR.st.tile_missing = 0;
    RR.st.glow_answers = RR.st.siren_answers = 0;
    memset(RR.cam, 0, sizeof RR.cam);
    td5_roam_tvcam_reset();   /* [round G GE] */
    td5_roam_world_origin(&RR.last_play_ox, &RR.last_play_oz);
    TD5_LOG_I(LOG_TAG, "roam replay: playback begin, %d frame(s) of race GO #%d (%s)", RR.nfr, RR.go_serial,
              RR.finished ? "finished race" : "UNFINISHED recording");
}

void td5_replay_roam_session_end(void)
{
    if (RR.playing)
        TD5_LOG_I(LOG_TAG, "roam replay: playback end, %d/%d frame(s) posed, %ld audited: place hash %08X (recorded %08X), "
                  "mismatching %ld, rebases %d (recorded %d), camera shots %ld, ticks over a missing tile %ld, light-bar / siren answers %ld / %ld",
                  RR.st.played, RR.nfr, RR.st.audited, (unsigned)RR.st.play_hash, (unsigned)RR.st.audit_rec_hash,
                  RR.st.play_mismatch,
                  RR.st.play_rebases, RR.st.rec_rebases, RR.st.cam_shots, RR.st.tile_missing,
                  RR.st.glow_answers, RR.st.siren_answers);
    else if (RR.recording && RR.nfr > 0)
        TD5_LOG_I(LOG_TAG, "roam replay: recording end, %d frame(s) (%.1f s), %ld snapshot(s), max %d slot(s) a frame, "
                  "%.2f MB held = %.2f MB a minute of race, rebases %d, place hash %08X, traffic+cops max %d, siren frames %ld",
                  RR.nfr, RR.nfr / 30.0, RR.st.snaps, RR.st.max_slots, rr_bytes() / 1048576.0,
                  rr_bytes() / 1048576.0 * 1800.0 / RR.nfr, RR.st.rec_rebases, (unsigned)RR.st.rec_hash,
                  RR.st.traffic_max, RR.st.siren_frames);
    RR.recording = 0;
    RR.playing = 0;
    RR.pose_idx = -1;
}

int td5_replay_roam_playing(void)   { return RR.playing; }
int td5_replay_roam_posing(void)    { return RR.playing && RR.pose_idx >= 0; }
int td5_replay_roam_frames(void)    { return RR.nfr; }
int td5_replay_roam_available(void) { return td5_replay_roam_enabled() && RR.nfr > 0 && RR.finished; }

int td5_replay_roam_at_end(void)
{
    if (!RR.playing) return 0;
    if (RR.nfr <= 0) return 1;
    if (RR.play_idx >= RR.nfr) return 1;
    if (RR.play_idx == 0 && RR.play_wait > 30 * 120) return 1;   /* the replay's race never reached GO in 2 min */
    return 0;
}

static uint32_t rr_hash_actor(uint32_t h, int slot, const TD5_Actor *a, int32_t ox, int32_t oz)
{
    h = rr_fnv(h, slot);
    h = rr_fnv(h, (int64_t)a->world_pos.x + (int64_t)ox * 256);
    h = rr_fnv(h, (int64_t)a->world_pos.y);
    h = rr_fnv(h, (int64_t)a->world_pos.z + (int64_t)oz * 256);
    return h;
}

void td5_replay_roam_record_tick(void)
{
    int slot, n, live = 0, rs;
    int32_t ox, oz;
    RoamFrame *f;
    uint32_t fh = 2166136261u;
    if (!RR.recording || !td5_roam_active()) return;
    rs = td5_roam_race_state();
    if (rs != TD5_RRACE_RACING && rs != TD5_RRACE_FINISHED) return;
    if (td5_roam_race_go_serial() != RR.go_serial) {
        const int serial = td5_roam_race_go_serial();
        if (RR.nfr > 0)
            TD5_LOG_I(LOG_TAG, "roam replay: a new GO (#%d) drops the %d frame(s) of GO #%d", serial, RR.nfr, RR.go_serial);
        rr_free();
        RR.go_serial = serial;
        RR.st.go_serial = serial;
        RR.st.rec_hash = 2166136261u;
        td5_roam_world_origin(&RR.last_rec_ox, &RR.last_rec_oz);
    }
    if (rs == TD5_RRACE_FINISHED) RR.finished = 1;
    if (RR.capped) return;
    if (RR.nfr >= TD5_REPLAY_MAX_TICKS || !rr_reserve(RR_MAX_SLOTS)) {
        RR.capped = 1;
        TD5_LOG_W(LOG_TAG, "roam replay: recording frozen at %d frame(s), %.1f MB", RR.nfr, rr_bytes() / 1048576.0);
        return;
    }
    td5_roam_world_origin(&ox, &oz);
    if (ox != RR.last_rec_ox || oz != RR.last_rec_oz) {
        RR.st.rec_rebases++;
        RR.last_rec_ox = ox; RR.last_rec_oz = oz;
    }
    f = &RR.fr[RR.nfr];
    f->ox = ox; f->oz = oz;
    f->first = RR.nsnap;
    n = rr_slot_count();
    {
        int tr = 0, sir = 0;
        for (slot = 0; slot < n; slot++) {
            TD5_Actor *a = td5_game_get_actor(slot);
            RoamSnap *s;
            int alpha, g;
        if (!a || !rr_slot_live(slot, &alpha)) continue;
        s = rr_snap(RR.nsnap);
        replay_capture_actor(&s->s, a, slot);
        s->s.traffic_alpha = (int16_t)(slot >= g_traffic_slot_base ? alpha : -1);
        s->slot = (uint8_t)slot;
        g = td5_roam_cops_glow(slot);
        s->glow = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
        s->siren = (uint8_t)(td5_roam_cops_pursuing(slot) ? 1 : 0);
        s->_pad = 0;
            fh = rr_hash_actor(fh, slot, a, ox, oz);
#ifndef TD5RE_RELEASE
            {   /* DEV: TD5RE_ROAM_REPLAY_CSV=<path> dumps every recorded slot in the PLACE frame (rebase A/B) */
                static FILE *s_csv; static int s_csv_init;
                if (!s_csv_init) { const char *e = getenv("TD5RE_ROAM_REPLAY_CSV"); s_csv_init = 1;
                    if (e && e[0]) { s_csv = fopen(e, "w"); if (s_csv) fprintf(s_csv, "k,slot,px,py,pz,vx,vy,vz,yaw,pitch,roll,speed,ox,oz,w0x,w0y,w0z,w1x,w1y,w1z,w2x,w2y,w2z,w3x,w3y,w3z,p0x,p0y,p0z,p1x,p1y,p1z,p2x,p2y,p2z,p3x,p3y,p3z,s0,s1,s2,s3,h0x,h0y,h0z,h1x,h1y,h1z,h2x,h2y,h2z,h3x,h3y,h3z,rx,rz,srx,srz\n"); } }
                if (s_csv)
                    fprintf(s_csv, "%d,%d,%lld,%d,%lld,%d,%d,%d,%d,%d,%d,%d,%d,%d", RR.nfr, slot,
                            (long long)a->world_pos.x + (long long)ox * 256, (int)a->world_pos.y,
                            (long long)a->world_pos.z + (long long)oz * 256, (int)a->linear_velocity_x,
                            (int)a->linear_velocity_y, (int)a->linear_velocity_z, (int)a->euler_accum.yaw,
                            (int)a->euler_accum.pitch, (int)a->euler_accum.roll, (int)a->longitudinal_speed, ox, oz);
                if (s_csv) {
                    const TD5_Vec3_Fixed *pr[4] = { &a->probe_FL, &a->probe_FR, &a->probe_RL, &a->probe_RR };
                    int w;
                    /* place frame for the 24.8 world points; the hires points are written in both units:
                     * printed raw with the origin so the analyser can tell */
                    for (w = 0; w < 4; w++)
                        fprintf(s_csv, ",%lld,%d,%lld", (long long)a->wheel_contact_pos[w].x + (long long)ox * 256,
                                (int)a->wheel_contact_pos[w].y, (long long)a->wheel_contact_pos[w].z + (long long)oz * 256);
                    for (w = 0; w < 4; w++)
                        fprintf(s_csv, ",%lld,%d,%lld", (long long)pr[w]->x + (long long)ox * 256, (int)pr[w]->y,
                                (long long)pr[w]->z + (long long)oz * 256);
                    for (w = 0; w < 4; w++) fprintf(s_csv, ",%d", (int)a->wheel_suspension_pos[w]);
                    for (w = 0; w < 4; w++)
                        fprintf(s_csv, ",%d,%d,%d", (int)a->wheel_world_positions_hires[w].x, (int)a->wheel_world_positions_hires[w].y,
                                (int)a->wheel_world_positions_hires[w].z);
                    fprintf(s_csv, ",%.6f,%.6f,%.6f,%.6f\n", (double)a->render_pos.x + ox, (double)a->render_pos.z + oz,
                            (double)a->saved_render_pos.x + ox, (double)a->saved_render_pos.z + oz);
                }
            }
#endif
            if (slot >= g_traffic_slot_base) tr++;
            if (s->siren) sir = 1;
            RR.nsnap++;
            live++;
        }
        if (tr > RR.st.traffic_max) RR.st.traffic_max = tr;
        if (sir) RR.st.siren_frames++;
    }
    f->n = (uint8_t)live;
    f->hash = fh;
    RR.st.rec_hash = rr_fnv(RR.st.rec_hash, fh);
    RR.st.snaps += live;
    if (live > RR.st.max_slots) RR.st.max_slots = live;
    RR.nfr++;
    RR.st.frames = RR.nfr;
}

/* the snapshot of `slot` in frame k, NULL when absent (snapshots are stored in slot order) */
static const RoamSnap *rr_find(int k, int slot)
{
    const RoamFrame *f;
    uint32_t i;
    if (k < 0 || k >= RR.nfr) return NULL;
    f = &RR.fr[k];
    for (i = 0; i < f->n; i++) {
        const RoamSnap *s = rr_snap(f->first + i);
        if (s->slot == slot) return s;
        if (s->slot > slot) break;
    }
    return NULL;
}

/* The audit, called by td5_game.c at the top of the sim block (after this tick's rebase, before frame k is
 * posed): the slots of frame k-1 against the actors as they stand, in the PLACE frame. */
void td5_replay_roam_audit_tick(void)
{
    int32_t ox, oz;
    const int k = RR.play_idx - 1;
    const RoamFrame *f;
    uint32_t i, h = 2166136261u;
    if (!RR.playing || k < 0 || k >= RR.nfr || k == RR.audit_k) return;   /* each posed frame once */
    RR.audit_k = k;
    td5_roam_world_origin(&ox, &oz);
    f = &RR.fr[k];
    for (i = 0; i < f->n; i++) {
        const RoamSnap *s = rr_snap(f->first + i);
        const TD5_Actor *a = td5_game_get_actor(s->slot);
        if (a) h = rr_hash_actor(h, s->slot, a, ox, oz);
    }
    RR.st.play_hash = rr_fnv(RR.st.play_hash, h);
    RR.st.audit_rec_hash = rr_fnv(RR.st.audit_rec_hash, f->hash);
    RR.st.audited++;
    if (h != f->hash && RR.st.play_mismatch++ < 5) {
        TD5_LOG_W(LOG_TAG, "roam replay: frame %d as it stands %08X, recorded %08X", k, (unsigned)h, (unsigned)f->hash);
        for (i = 0; i < f->n; i++) {   /* name the slots that moved (place frame, world units) */
            const RoamSnap *sn = rr_snap(f->first + i);
            const TD5_Actor *a = td5_game_get_actor(sn->slot);
            int64_t dx, dy, dz;
            if (!a) continue;
            dx = ((int64_t)a->world_pos.x + (int64_t)ox * 256) - ((int64_t)sn->s.world_pos.x + (int64_t)f->ox * 256);
            dy = (int64_t)a->world_pos.y - (int64_t)sn->s.world_pos.y;
            dz = ((int64_t)a->world_pos.z + (int64_t)oz * 256) - ((int64_t)sn->s.world_pos.z + (int64_t)f->oz * 256);
            if (dx || dy || dz)
                TD5_LOG_W(LOG_TAG, "roam replay:   slot %d moved by (%.2f, %.2f, %.2f) world units (origin rec %d,%d now %d,%d)",
                          sn->slot, dx / 256.0, dy / 256.0, dz / 256.0, f->ox, f->oz, ox, oz);
        }
    }
}

void td5_replay_roam_pose_tick(void)
{
    int slot, n, rs, k;
    int32_t ox, oz;
    const RoamFrame *f;
    RR.pose_idx = -1;
    if (!RR.playing || !td5_roam_active()) return;
    rs = td5_roam_race_state();
    if (rs != TD5_RRACE_RACING && rs != TD5_RRACE_FINISHED) {
        if (RR.play_idx == 0) RR.play_wait++;
        return;
    }
    if (RR.play_idx >= RR.nfr) return;   /* td5_game.c fades out (td5_replay_roam_at_end) */
    td5_roam_world_origin(&ox, &oz);
    if (ox != RR.last_play_ox || oz != RR.last_play_oz) {
        RR.st.play_rebases++;
        RR.last_play_ox = ox; RR.last_play_oz = oz;
    }
    k = RR.play_idx;
    f = &RR.fr[k];
    n = rr_slot_count();
    for (slot = 0; slot < n; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        const RoamSnap *s, *nx;
        TD5_ReplaySnap cur, nxt;
        int32_t dx, dz;
        if (!a) continue;
        s = rr_find(k, slot);
        if (!s) continue;   /* not on the road: td5_replay_roam_alpha answers 0 */
        cur = s->s;
        dx = f->ox - ox; dz = f->oz - oz;
        cur.world_pos.x += dx * 256; cur.world_pos.z += dz * 256;
        cur.render_pos.x += (float)dx; cur.render_pos.z += (float)dz;
#ifndef TD5RE_RELEASE
        {   /* DEV: TD5RE_ROAM_REPLAY_SKEW=k moves slot 0 by 1 world unit at frame k (the audit must catch it) */
            static int s_skew = -2;
            if (s_skew == -2) s_skew = td5_env_int("TD5RE_ROAM_REPLAY_SKEW", -1, -1, 1 << 30);
            if (s_skew >= 0 && k == s_skew && slot == 0) cur.world_pos.x += 256;
        }
#endif
        nx = rr_find(k + 1, slot);
        if (nx) {
            const RoamFrame *g = &RR.fr[k + 1];
            const int32_t ex = g->ox - ox, ez = g->oz - oz;
            nxt = nx->s;
            nxt.world_pos.x += ex * 256; nxt.world_pos.z += ez * 256;
        }
        replay_pose_actor(a, &cur, nx ? &nxt : NULL, -1);   /* -1: never the strip traffic table */
        if (slot == 0 && td5_roam_stream_point_missing(a->world_pos.x, a->world_pos.z)) RR.st.tile_missing++;
    }
    RR.pose_idx = k;
    RR.play_idx = k + 1;
    RR.st.played = RR.play_idx;
}

int td5_replay_roam_alpha(int slot)
{
    const RoamSnap *s;
    if (!RR.playing) return -1;
    s = rr_find(RR.pose_idx >= 0 ? RR.pose_idx : RR.play_idx - 1, slot);
    if (!s) return 0;
    return s->s.traffic_alpha < 0 ? 255 : s->s.traffic_alpha;
}

int td5_replay_roam_glow(int slot)
{
    const RoamSnap *s;
    if (!RR.playing) return -1;
    s = rr_find(RR.pose_idx >= 0 ? RR.pose_idx : RR.play_idx - 1, slot);
    if (s && s->glow) RR.st.glow_answers++;
    return s ? s->glow : 0;
}

int td5_replay_roam_siren(int slot)
{
    const RoamSnap *s;
    if (!RR.playing) return -1;
    s = rr_find(RR.pose_idx >= 0 ? RR.pose_idx : RR.play_idx - 1, slot);
    if (s && s->siren) RR.st.siren_answers++;
    return s ? s->siren : 0;
}

/* ---- street replay camera ------------------------------------------------------------------------ */
#define RRC_CHASE_TICKS   180    /* 6 s on the chase camera */
#define RRC_LEAD_TICKS     90    /* the trackside eye sits where the car will be 3 s later */
#define RRC_PAST_TICKS     60    /* ... and cuts 2 s after the car passed it */
#define RRC_SIDE_M        4.0
#define RRC_UP_M          2.5

/* PLACE-frame 24.8 position of `slot` in frame k; 0 when absent */
static int rr_place_pos(int k, int slot, int64_t p[3])
{
    const RoamSnap *s = rr_find(k, slot);
    if (!s) return 0;
    p[0] = (int64_t)s->s.world_pos.x + (int64_t)RR.fr[k].ox * 256;
    p[1] = (int64_t)s->s.world_pos.y;
    p[2] = (int64_t)s->s.world_pos.z + (int64_t)RR.fr[k].oz * 256;
    return 1;
}

int td5_replay_roam_place_pos(int k, int slot, int64_t p[3])
{
    if (k < 0 || k >= RR.nfr || slot < 0 || slot >= RR_MAX_SLOTS) return 0;
    return rr_place_pos(k, slot, p);
}

int td5_replay_roam_camera(int view, int slot, int eye[3], int target[3])
{
    int k;
    int32_t ox, oz;
    int64_t c[3];
    RoamCam *C;
    if (!RR.playing || !RR.cam_enabled || view < 0 || view >= 4) return 0;
    k = RR.pose_idx >= 0 ? RR.pose_idx : RR.play_idx - 1;
    if (k < 0 || !rr_place_pos(k, slot, c)) return 0;
    C = &RR.cam[view];
    if (RR.cam_enabled == 2) {   /* [round G GE item 1] TV-style: corners and kerbs from the street graph */
        int64_t e[3];
        int cut = 0;
        const int on = td5_roam_tvcam_solve(view, slot, k, RR.nfr, e, &cut);
        if (cut) C->cut = 1;
        if (!on) return 0;
        if (cut) RR.st.cam_shots++;
        td5_roam_world_origin(&ox, &oz);
        eye[0] = (int)(e[0] - (int64_t)ox * 256);
        eye[1] = (int)e[1];
        eye[2] = (int)(e[2] - (int64_t)oz * 256);
        target[0] = (int)(c[0] - (int64_t)ox * 256);
        target[1] = (int)(c[1] + (int64_t)(0.6 * RR_M * 256.0));
        target[2] = (int)(c[2] - (int64_t)oz * 256);
        return 1;
    }
    if (C->k_last != k + 1) {   /* the shot plan advances once per posed frame */
        C->k_last = k + 1;
        if (C->kind == 0 && C->k_end == 0) C->k_end = k + RRC_CHASE_TICKS;
        if (C->kind == 1 && k > C->kf + RRC_PAST_TICKS) {
            C->kind = 0;
            C->cut = 1;
            C->k_end = k + RRC_CHASE_TICKS;
        }
        if (C->kind == 0 && k >= C->k_end) {
            const int kf = k + RRC_LEAD_TICKS;
            int64_t p[3], a[3], b[3];
            if (kf + 6 < RR.nfr && rr_place_pos(kf, slot, p) && rr_place_pos(kf - 6, slot, a) &&
                rr_place_pos(kf + 6, slot, b)) {
                const double dx = (double)(b[0] - a[0]), dz = (double)(b[2] - a[2]);
                const double L = sqrt(dx * dx + dz * dz);
                if (L > 256.0 * RR_M * 0.5) {   /* moving at least 0.5 m in 12 ticks */
                    const int side = (C->side ^= 1) ? 1 : -1;
                    const double sx = dz / L * side, sz = -dx / L * side;
                    C->eye[0] = p[0] + (int64_t)(sx * RRC_SIDE_M * RR_M * 256.0);
                    C->eye[1] = p[1] + (int64_t)(RRC_UP_M * RR_M * 256.0);
                    C->eye[2] = p[2] + (int64_t)(sz * RRC_SIDE_M * RR_M * 256.0);
                    C->kf = kf;
                    C->kind = 1;
                    C->cut = 1;
                    RR.st.cam_shots++;
                } else {
                    C->k_end = k + 30;   /* standing still: ask again in 1 s */
                }
            } else {
                C->k_end = RR.nfr + 1;   /* the end is near: stay on the chase camera */
            }
        }
    }
    if (C->kind != 1) return 0;
    td5_roam_world_origin(&ox, &oz);
    eye[0] = (int)(C->eye[0] - (int64_t)ox * 256);
    eye[1] = (int)C->eye[1];
    eye[2] = (int)(C->eye[2] - (int64_t)oz * 256);
    target[0] = (int)(c[0] - (int64_t)ox * 256);
    target[1] = (int)(c[1] + (int64_t)(0.6 * RR_M * 256.0));
    target[2] = (int)(c[2] - (int64_t)oz * 256);
    return 1;
}

int td5_replay_roam_camera_take_cut(int view)
{
    int c;
    if (view < 0 || view >= 4) return 0;
    c = RR.cam[view].cut;
    RR.cam[view].cut = 0;
    return c;
}

void td5_replay_roam_stats(TD5_ReplayRoamStats *out)
{
    if (!out) return;
    *out = RR.st;
    out->frames = RR.nfr;
    out->bytes = rr_bytes();
}

/* ===================================================================================================
 * [round F FB item 2] TIME TRIAL GHOST. Contract in td5_replay.h.
 * =================================================================================================== */

#define GHOST_MAGIC   0x54534847u   /* "GHST" */
#define GHOST_VERSION 1u

typedef struct {
    int32_t        ox, oz;      /* origin of the frame */
    TD5_ReplaySnap s;           /* slot 0 */
} GhostFrame;

static struct {
    int         init, enabled;
    GhostFrame *f;
    int         n;
    int         k;              /* next frame to pose */
    int         go_serial;      /* the GO the run belongs to */
    int         slot;           /* posed this frame, -1 none */
    TD5_ReplayGhostStats st;
    int         fixed;          /* the pool slot this run borrows (chosen at GO: the first parked one), -1 none */
    int         rk;             /* frame shown this frame (render), -1 none */
    int         rendering;      /* 1 between render_begin and render_end: the actor holds the ghost pose */
    TD5_Actor   saved;          /* the borrowed actor as the sim left it */
} GH;   /* zeroed; td5_replay_ghost_clear sets the -1s before any use */

int td5_replay_tt_ghost_enabled(void)
{
    if (!GH.init) {
        GH.init = 1;
        GH.enabled = td5_env_int("TD5RE_ROAM_TT_GHOST", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "time trial ghost %s (TD5RE_ROAM_TT_GHOST)", GH.enabled ? "ON" : "OFF");
    }
    return GH.enabled;
}

void td5_replay_ghost_clear(void)
{
    free(GH.f);
    GH.f = NULL;
    GH.n = 0;
    GH.k = 0;
    GH.go_serial = 0;
    GH.slot = -1;
    GH.fixed = -1;
    GH.rk = -1;
    memset(&GH.st, 0, sizeof GH.st);
    GH.st.slot = -1;
}

int td5_replay_ghost_save(const char *path)
{
    FILE *fp;
    uint32_t hdr[4];
    int k, n = 0;
    if (!path || !td5_replay_tt_ghost_enabled() || RR.nfr <= 0) return 0;
    for (k = 0; k < RR.nfr; k++) if (rr_find(k, 0)) n++; else break;   /* slot 0 is in every frame */
    if (n <= 0) return 0;
    fp = fopen(path, "wb");
    if (!fp) { TD5_LOG_W(LOG_TAG, "ghost: cannot write %s", path); return 0; }
    hdr[0] = GHOST_MAGIC; hdr[1] = GHOST_VERSION; hdr[2] = (uint32_t)n; hdr[3] = (uint32_t)sizeof(TD5_ReplaySnap);
    fwrite(hdr, sizeof hdr, 1, fp);
    for (k = 0; k < n; k++) {
        GhostFrame g;
        g.ox = RR.fr[k].ox; g.oz = RR.fr[k].oz;
        g.s = rr_find(k, 0)->s;
        fwrite(&g, sizeof g, 1, fp);
    }
    fclose(fp);
    TD5_LOG_I(LOG_TAG, "ghost: saved %d frame(s) (%.1f s, %ld bytes) -> %s", n, n / 30.0,
              (long)(sizeof hdr + (size_t)n * sizeof(GhostFrame)), path);
    return n;
}

int td5_replay_ghost_load(const char *path)
{
    FILE *fp;
    uint32_t hdr[4];
    GhostFrame *f;
    td5_replay_ghost_clear();
    if (!path || !td5_replay_tt_ghost_enabled()) return 0;
    fp = fopen(path, "rb");
    if (!fp) return 0;
    if (fread(hdr, sizeof hdr, 1, fp) != 1 || hdr[0] != GHOST_MAGIC || hdr[1] != GHOST_VERSION ||
        hdr[3] != (uint32_t)sizeof(TD5_ReplaySnap) || hdr[2] == 0 || hdr[2] > TD5_REPLAY_MAX_TICKS) {
        fclose(fp);
        TD5_LOG_W(LOG_TAG, "ghost: %s is not a ghost of this build (ignored)", path);
        return 0;
    }
    f = (GhostFrame *)malloc((size_t)hdr[2] * sizeof(GhostFrame));
    if (!f || fread(f, sizeof(GhostFrame), hdr[2], fp) != hdr[2]) {
        free(f);
        fclose(fp);
        TD5_LOG_W(LOG_TAG, "ghost: %s is short (ignored)", path);
        return 0;
    }
    fclose(fp);
    GH.f = f;
    GH.n = (int)hdr[2];
    GH.st.loaded = GH.n;
    TD5_LOG_I(LOG_TAG, "ghost: loaded %d frame(s) (%.1f s) <- %s", GH.n, GH.n / 30.0, path);
    return GH.n;
}

/* the ghost pose of frame k in the CURRENT world frame (rebase-safe) */
static void gh_pose_of(int k, TD5_ReplaySnap *cur, TD5_ReplaySnap *nxt, int *has_nxt)
{
    int32_t ox, oz;
    const GhostFrame *g = &GH.f[k];
    td5_roam_world_origin(&ox, &oz);
    *cur = g->s;
    cur->world_pos.x += (g->ox - ox) * 256; cur->world_pos.z += (g->oz - oz) * 256;
    cur->render_pos.x += (float)(g->ox - ox); cur->render_pos.z += (float)(g->oz - oz);
    *has_nxt = k + 1 < GH.n;
    if (*has_nxt) {
        const GhostFrame *h = &GH.f[k + 1];
        *nxt = h->s;
        nxt->world_pos.x += (h->ox - ox) * 256; nxt->world_pos.z += (h->oz - oz) * 256;
    }
}

/* Once per sim tick after td5_roam_race_tick: which frame the ghost shows (never written into an actor here: the
 * borrowed actor holds the ghost pose only inside the render pass, td5_replay_ghost_render_begin / _end). */
void td5_replay_ghost_pose_tick(void)
{
    int rs, k;
    TD5_Actor *pl;
    TD5_ReplaySnap cur, nxt;
    int has_nxt;
    GH.slot = -1;
    GH.rk = -1;
    if (!GH.n || !td5_roam_active() || td5_replay_roam_playing()) return;
    rs = td5_roam_race_state();
    if (rs != TD5_RRACE_RACING && rs != TD5_RRACE_FINISHED) return;
    if (td5_roam_race_go_serial() != GH.go_serial) {   /* a new run of the route: the ghost starts again */
        GH.go_serial = td5_roam_race_go_serial();
        GH.k = 0;
        GH.fixed = -1;
        GH.st.posed = 0; GH.st.same = 0; GH.st.max_gap_m = 0.0; GH.st.skipped = 0;
        {   /* borrow the first parked slot of the traffic pool (a car from before the race may still be fading out) */
            const int pool = td5_roam_traffic_pool();
            int s;
            for (s = g_traffic_slot_base; s < g_traffic_slot_base + pool; s++)
                if (td5_roam_traffic_parked(s) == 1 && td5_game_get_actor(s)) { GH.fixed = s; break; }
            TD5_LOG_I(LOG_TAG, "ghost: run %d borrows slot %d for drawing (pool %d)", GH.go_serial, GH.fixed, pool);
        }
    }
    if (GH.k >= GH.n) return;   /* the best run is over: the ghost is gone */
    if (GH.fixed < 0 || td5_roam_traffic_parked(GH.fixed) != 1) {
        /* [round G GE item 5] a time trial may have traffic now: the borrowed car left the park, so borrow another parked
         * one for drawing (render-only: the choice reads the pool, nothing in the sim reads the choice) */
        const int pool = td5_roam_traffic_pool();
        int s;
        GH.fixed = -1;
        for (s = g_traffic_slot_base; s < g_traffic_slot_base + pool; s++)
            if (td5_roam_traffic_parked(s) == 1 && td5_game_get_actor(s)) { GH.fixed = s; GH.st.reborrows++; break; }
        if (GH.fixed < 0) { GH.st.skipped++; GH.k++; return; }
    }
    k = GH.k;
#ifndef TD5RE_RELEASE
    {   /* DEV: TD5RE_ROAM_TT_GHOST_LEAD=<ticks> shows the ghost that far ahead in its run (a frame check of its look) */
        static int s_lead = -1;
        if (s_lead < 0) s_lead = td5_env_int("TD5RE_ROAM_TT_GHOST_LEAD", 0, 0, 3000);
        if (s_lead > 0) k = GH.k + s_lead < GH.n ? GH.k + s_lead : GH.n - 1;
    }
#endif
    gh_pose_of(k, &cur, &nxt, &has_nxt);
    /* the player at the same race tick (the recorder takes this tick's frame later in the same tick) */
    if ((pl = td5_game_get_actor(0)) != NULL) {
        const int64_t dx = (int64_t)pl->world_pos.x - cur.world_pos.x, dz = (int64_t)pl->world_pos.z - cur.world_pos.z;
        const int64_t dy = (int64_t)pl->world_pos.y - cur.world_pos.y;
        const double m = sqrt((double)dx * dx + (double)dz * dz) / (256.0 * RR_M);
        if (!dx && !dy && !dz) GH.st.same++;
        if (m > GH.st.max_gap_m) GH.st.max_gap_m = m;
    }
    GH.rk = k;
    GH.slot = GH.fixed;
    GH.st.slot = GH.fixed;
    GH.st.posed++;
    GH.k++;
}

void td5_replay_ghost_render_begin(void)
{
    TD5_Actor *a;
    TD5_ReplaySnap cur, nxt;
    int has_nxt;
    if (GH.rendering || GH.rk < 0 || GH.slot < 0 || GH.rk >= GH.n || !td5_roam_active()) return;
    if (!(a = td5_game_get_actor(GH.slot))) return;
    memcpy(&GH.saved, a, sizeof GH.saved);
    gh_pose_of(GH.rk, &cur, &nxt, &has_nxt);
    replay_pose_actor(a, &cur, has_nxt ? &nxt : NULL, -1);
    {   /* [round G GE item 5] it wears the player's car: the player's car definition too (wheel size), restored at _end */
        TD5_Actor *pl = td5_game_get_actor(0);
        if (pl) a->car_definition_ptr = pl->car_definition_ptr;
    }
    GH.rendering = 1;
}

void td5_replay_ghost_render_end(void)
{
    TD5_Actor *a;
    if (!GH.rendering) return;
    GH.rendering = 0;
    if ((a = td5_game_get_actor(GH.slot)) != NULL) memcpy(a, &GH.saved, sizeof GH.saved);
}

int td5_replay_ghost_slot(void) { return GH.slot; }

int td5_replay_ghost_reserved(int slot)
{
    return GH.rendering && slot == GH.slot;
}

int td5_replay_ghost_render_alpha(int slot)
{
    if (!GH.rendering || slot != GH.slot) return -1;   /* only inside the render pass */
    return TD5_GHOST_ALPHA;
}

void td5_replay_ghost_stats(TD5_ReplayGhostStats *out)
{
    if (out) *out = GH.st;
}
