/**
 * td5_light.c -- Dynamic light system (foundation) + vehicle headlight emitter
 *
 * See td5_light.h for the RE basis and faithfulness notes. In short: the
 * original engine has only directional lights + scalar ambient and NO point
 * lights or headlights; this is a port-only extension that registers world-space
 * positional lights and lets the existing per-vertex lighting pass accumulate
 * their attenuated contribution (the renderer-side consumer lives in
 * td5_render_compute_vertex_lighting).
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "td5_types.h"                          /* g_traffic_slot_base, TD5_Mat3x3 */
#include "../../../re/include/td5_actor_struct.h" /* full TD5_Actor (world_pos, rotation_matrix) */
#include "td5_race_state.h"  /* [LAYERING 2026-07-06] read-only race queries (was td5_game.h) */
#include "td5_light.h"
#include "td5_platform.h"
#include "td5_track.h"       /* td5_track_probe_height — static per-lamp floor Y */
#include "td5_roam_furniture.h" /* [F4f] td5_roam_night_active */
#include "td5_rt.h"          /* [RT2 P7] td5_rt_active() — HIGH street-lamp default */
#include "td5_render.h"      /* td5_render_actor_display_pose — beams ride the drawn body */
#include "td5re.h"           /* [round Y YI] g_td5.viewport_count: per-pane lamp selection */

#define LOG_TAG "render"   /* routes to engine.log */

/* ---- Registry ---------------------------------------------------------- */
static TD5_DynLight s_lights[TD5_LIGHT_MAX];
static int          s_light_count   = 0;
static int          s_enabled       = 1;   /* master enable (set from INI at boot) */
static int          s_headlights    = 1;   /* manual headlight emitter enable */
static int          s_auto          = 1;   /* auto-enable in poorly-lit environments */
static int          s_env_dark      = 0;   /* set per-frame by the render env-brightness probe (street lamps + single-value fallback) */
/* Per-actor-slot env-dark verdict — split-screen players can be in different
 * lighting simultaneously, so vehicle headlight emission follows THIS array,
 * not the single s_env_dark above (see td5_light_set_env_dark_for_slot). */
static int          s_env_dark_slot[TD5_ACTOR_MAX_TOTAL_SLOTS];
/* [HEADLIGHT DIR FIX 2026-08-13] Per-slot forward-sign for the headlight beam,
 * calibrated from the car's DIRECTION OF TRAVEL (convention-independent). The old
 * rear-lamp-Z heuristic pointed the beam BACKWARD on every tested car, pooling a
 * white patch on the road BEHIND the car (at the chase camera). 0 = uncalibrated. */
static float        s_hl_fwd_sign_slot[TD5_ACTOR_MAX_TOTAL_SLOTS];

/* [GFXOPT] Car-emitted lighting master — see td5_light.h. Separate from
 * s_enabled (which is the whole dynamic-light system, street lamps included) so
 * a user can shed the per-car light cost while keeping lamps/tunnels lit. */
static int          s_car_lights    = 1;

void td5_light_set_enabled(int on)      { s_enabled = on ? 1 : 0; }
int  td5_light_enabled(void)            { return s_enabled; }
void td5_light_set_headlights(int on)   { s_headlights = on ? 1 : 0; }
int  td5_light_headlights_enabled(void) { return s_headlights; }
void td5_light_set_auto(int on)         { s_auto = on ? 1 : 0; }
int  td5_light_auto(void)               { return s_auto; }
void td5_light_set_env_dark(int dark)   { s_env_dark = dark ? 1 : 0; }
void td5_light_set_env_dark_for_slot(int slot, int dark)
{
    if (slot < 0 || slot >= TD5_ACTOR_MAX_TOTAL_SLOTS) return;
    s_env_dark_slot[slot] = dark ? 1 : 0;
}

/* Effective headlight emission for one actor slot: in AUTO mode follow that
 * slot's OWN environment-dark verdict; otherwise (manual mode) follow the
 * global manual headlight toggle, same for every car. */
static int td5_light_headlights_active_for_slot(int slot)
{
    if (!s_enabled) return 0;
    /* [GFXOPT] CAR LIGHTS = OFF strips every car-emitted light, whatever the
     * auto/manual verdict below would have said. Checked here (not at the
     * emit_vehicle_headlights entry) so it is the single per-slot authority. */
    if (!s_car_lights) return 0;
    if (!s_auto) return s_headlights;
    if (slot < 0 || slot >= TD5_ACTOR_MAX_TOTAL_SLOTS) return s_env_dark;
    return s_env_dark_slot[slot];
}

void td5_light_begin_frame(void)
{
    s_light_count = 0;
}

void td5_light_add_point(float x, float y, float z,
                         float range, float intensity,
                         float r, float g, float b)
{
    if (!s_enabled) return;
    if (range <= 0.0f || intensity <= 0.0f) return;
    if (s_light_count >= TD5_LIGHT_MAX) return;

    TD5_DynLight *L = &s_lights[s_light_count++];
    L->x = x; L->y = y; L->z = z;
    L->range = range;
    L->intensity = intensity;
    L->r = r; L->g = g; L->b = b;
    L->dx = L->dy = L->dz = 0.0f; L->cone = -1.0f;   /* omni */
}

void td5_light_add_spot(float x, float y, float z,
                        float dx, float dy, float dz,
                        float range, float intensity, float cone_cos,
                        float r, float g, float b)
{
    if (!s_enabled) return;
    if (range <= 0.0f || intensity <= 0.0f) return;
    if (s_light_count >= TD5_LIGHT_MAX) return;

    float len = (float)sqrt((double)(dx*dx + dy*dy + dz*dz));
    if (len < 1e-6f) { td5_light_add_point(x, y, z, range, intensity, r, g, b); return; }
    float inv = 1.0f / len;

    TD5_DynLight *L = &s_lights[s_light_count++];
    L->x = x; L->y = y; L->z = z;
    L->range = range;
    L->intensity = intensity;
    L->r = r; L->g = g; L->b = b;
    L->dx = dx*inv; L->dy = dy*inv; L->dz = dz*inv;
    L->cone = cone_cos;
}

int td5_light_count(void) { return s_enabled ? s_light_count : 0; }

const TD5_DynLight *td5_light_get(int i)
{
    if (!s_enabled || i < 0 || i >= s_light_count) return NULL;
    return &s_lights[i];
}

const TD5_DynLight *td5_light_list(int *count)
{
    if (!s_enabled || s_light_count <= 0) { if (count) *count = 0; return NULL; }
    if (count) *count = s_light_count;
    return s_lights;
}

/* ---- Tunable headlight geometry (env knobs, read once) -----------------
 * All offsets are in float world units (/256 of the 24.8 world space). The car
 * body's chassis-to-contact lift is ~36 world units and a taillight billboard
 * half-extent is ~40, so a car spans a few hundred world units — the defaults
 * below mount the lamps a couple of car-lengths ahead with a wide range so the
 * pool of light reads as headlights sweeping the road. */
static int   s_knobs_read = 0;
static float s_hl_range     = 11000.0f; /* TD5RE_HEADLIGHT_RANGE  beam reach (world units) */
static float s_hl_intensity = 0.95f;    /* TD5RE_HEADLIGHT_INTENSITY  peak added light 0..1 */
static float s_hl_fwd       = 400.0f;   /* TD5RE_HEADLIGHT_FWD   lamp forward offset (to the front bumper) */
static float s_hl_up        = 60.0f;    /* TD5RE_HEADLIGHT_UP    raise lamp off the road (world +Y is DOWN, so subtract) */
static float s_hl_cone      = 32.0f;    /* TD5RE_HEADLIGHT_CONE  beam half-angle (degrees) */
static float s_hl_tilt      = 0.40f;    /* TD5RE_HEADLIGHT_TILT  downward beam tilt (fraction of forward) */
static float s_hl_fwd_sign  = 0.0f;     /* TD5RE_HEADLIGHT_FWD_SIGN  0 = auto (from car's rear-lamp Z); +/-1 forces it */
static int   s_hl_traffic   = 0;        /* TD5RE_HEADLIGHT_TRAFFIC   1 = traffic cars also get headlights */

static float env_f(const char *name, float def)
{
    const char *e = getenv(name);
    if (!e || !e[0]) return def;
    float v = (float)atof(e);
    return v;
}

static void read_knobs_once(void)
{
    if (s_knobs_read) return;
    s_knobs_read   = 1;
    s_hl_range     = env_f("TD5RE_HEADLIGHT_RANGE",     s_hl_range);
    s_hl_intensity = env_f("TD5RE_HEADLIGHT_INTENSITY", s_hl_intensity);
    s_hl_fwd       = env_f("TD5RE_HEADLIGHT_FWD",       s_hl_fwd);
    s_hl_up        = env_f("TD5RE_HEADLIGHT_UP",        s_hl_up);
    s_hl_cone      = env_f("TD5RE_HEADLIGHT_CONE",      s_hl_cone);
    s_hl_tilt      = env_f("TD5RE_HEADLIGHT_TILT",      s_hl_tilt);
    s_hl_fwd_sign  = env_f("TD5RE_HEADLIGHT_FWD_SIGN",  s_hl_fwd_sign);
    {
        const char *e = getenv("TD5RE_HEADLIGHT_TRAFFIC");
        s_hl_traffic = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    TD5_LOG_I(LOG_TAG,
              "headlights(deferred): range=%.0f intensity=%.2f fwd=%.0f up=%.0f cone=%.0fdeg tilt=%.2f fwd_sign=%.0f traffic=%d",
              (double)s_hl_range, (double)s_hl_intensity, (double)s_hl_fwd,
              (double)s_hl_up, (double)s_hl_cone, (double)s_hl_tilt,
              (double)s_hl_fwd_sign, s_hl_traffic);
}

/* Transform a body-space offset through the actor's body->world rotation matrix
 * (row-major: world.i = sum_j m[3*i+j] * offset_j), matching the convention used
 * by tl_commit_to_render_globals / the per-actor mesh transform in td5_render.c. */
static void body_to_world(const float *m, float ox, float oy, float oz,
                          float *wx, float *wy, float *wz)
{
    *wx = ox * m[0] + oy * m[1] + oz * m[2];
    *wy = ox * m[3] + oy * m[4] + oz * m[5];
    *wz = ox * m[6] + oy * m[7] + oz * m[8];
}

void td5_light_emit_vehicle_headlights(void)
{
    if (!s_enabled) return;
    read_knobs_once();

    int total = td5_game_get_total_actor_count();
    if (total <= 0) return;

    int emitted = 0;
    for (int slot = 0; slot < total; slot++) {
        /* Racers always; traffic only when the knob is set. */
        if (slot >= g_traffic_slot_base && !s_hl_traffic) continue;
        /* [NO-OPPONENT SLOTS 2026-09-12] An empty grid slot (opponents=0 / time
         * trial) has no racer — never emit a headlight pool at its (unused) grid
         * pose. The car mesh + brake/headlight billboards already skip these
         * slots in td5_render_mesh; this is the matching gate for the dynamic
         * light the raster + RT lighting consume. No-op for live racers. */
        if (td5_game_slot_is_empty_racer(slot)) continue;
        /* [AUTO LIGHTS] Per-slot verdict — split-screen players can be in
         * different lighting at once, so each car's headlights follow only
         * its OWN zone/manual state, never a sibling viewport's. */
        if (!td5_light_headlights_active_for_slot(slot)) continue;

        TD5_Actor *a = td5_game_get_actor(slot);
        if (!a) continue;

        /* World centre in float world units (render_pos space = world_pos/256).
         * [HEADLIGHT JITTER FIX 2026-09-28] Use the same sub-tick display pose
         * the car body is drawn with. The raw world_pos/rotation_matrix only
         * advance once per 30 Hz sim tick while the body and camera are
         * extrapolated every frame, so the beams stood still for a tick then
         * jumped a full tick of travel: a flicker proportional to speed. */
        float dpos[3], dmat[9];
        td5_render_actor_display_pose(a, dpos, dmat);
        float cx = dpos[0] * (1.0f / 256.0f);
        float cy = dpos[1] * (1.0f / 256.0f);
        float cz = dpos[2] * (1.0f / 256.0f);

        const float *m = dmat;

        /* Derive the car's forward axis from its REAR taillight hardpoint (the
         * same model-space int16[3] the brake-light renderer reads at
         * car_def+0x60). The front is the opposite Z, so no forward-axis guess is
         * needed. hp gives the lamp height + lateral spacing too. Falls back to a
         * synthetic mount if car_def / the hardpoint is unavailable. */
        const uint8_t *ap = (const uint8_t *)a;
        void *car_def = NULL;
        memcpy(&car_def, &((const TD5_Actor *)ap)->car_definition_ptr, sizeof(void *));

        int16_t hp0[3] = { 150, 0, 200 }, hp1[3] = { -150, 0, 200 };
        if (car_def) {
            memcpy(hp0, (const uint8_t *)car_def + 0x60, 6);   /* left rear lamp  */
            memcpy(hp1, (const uint8_t *)car_def + 0x68, 6);   /* right rear lamp */
        }

        /* [HEADLIGHT DIR FIX 2026-08-13] Pick the forward sign for body +Z from the
         * car's DIRECTION OF TRAVEL, not the rear-lamp-Z guess (that guess pointed
         * the beam BACKWARD on every car -> a white pool behind the car at the
         * camera). body +Z is the model's longitudinal axis on every TD5/TD6 car;
         * only its SIGN (nose vs tail) is model-dependent, so calibrate that sign
         * against world velocity whenever the car is clearly rolling FORWARD
         * (longitudinal_speed > floor -- gated to forward so REVERSE, whose velocity
         * points at the tail, can't flip it), cache it per slot, and reuse it at a
         * standstill. Env TD5RE_HEADLIGHT_FWD_SIGN still forces it; the uncalibrated
         * default is +1 (body +Z = nose), self-corrected the first time it drives. */
        float bzx, bzy, bzz;
        body_to_world(m, 0.0f, 0.0f, 1.0f, &bzx, &bzy, &bzz);   /* body +Z in world */

        float fsign;
        if (s_hl_fwd_sign > 0.5f || s_hl_fwd_sign < -0.5f) {
            fsign = (s_hl_fwd_sign > 0.0f) ? 1.0f : -1.0f;
        } else {
            if (a->longitudinal_speed > (3 << 8)) {   /* clearly rolling FORWARD (8.8) */
                float d = bzx * (float)a->linear_velocity_x
                        + bzz * (float)a->linear_velocity_z;
                s_hl_fwd_sign_slot[slot] = (d >= 0.0f) ? 1.0f : -1.0f;
            }
            fsign = s_hl_fwd_sign_slot[slot];
            if (fsign == 0.0f) fsign = 1.0f;   /* uncalibrated: assume body +Z = nose */
        }

        /* World forward axis (body +Z * calibrated sign), for the beam direction. */
        float ffx = bzx * fsign, ffy = bzy * fsign, ffz = bzz * fsign;
        /* Beam dir = forward, tilted DOWN toward the road (+Y is world down). */
        float bdx = ffx, bdy = ffy + s_hl_tilt, bdz = ffz;

        float cone_cos = (float)cos((double)s_hl_cone * 3.14159265358979 / 180.0);

        /* Two spot lamps at the car's front lamp positions (lateral + height from
         * the car's own hardpoints), each casting a forward+down cone. */
        const int16_t *hp[2] = { hp0, hp1 };
        for (int lamp = 0; lamp < 2; lamp++) {
            float ox = (float)hp[lamp][0];                 /* lateral (X = right)   */
            float oy = (float)hp[lamp][1] - s_hl_up;       /* raise off road (up=-Y) */
            float oz = fsign * s_hl_fwd;                   /* mount at the front bumper */
            float wx, wy, wz;
            body_to_world(m, ox, oy, oz, &wx, &wy, &wz);
            td5_light_add_spot(cx + wx, cy + wy, cz + wz,
                               bdx, bdy, bdz,
                               s_hl_range, s_hl_intensity, cone_cos,
                               1.0f, 1.0f, 1.0f);   /* white headlights */
        }
        emitted++;
    }

    /* One-time confirmation that the emitter is actually feeding the registry. */
    static int s_logged = 0;
    if (!s_logged && emitted > 0) {
        TD5_LOG_I(LOG_TAG, "headlight emitter: %d car(s) -> %d dynamic light(s)",
                  emitted, s_light_count);
        s_logged = 1;
    }
}

/* ---- Street lamps (static world lights) -------------------------------- */

#define TD5_LAMP_MAX 4096

static float   s_lamp_pos[TD5_LAMP_MAX][3];
static uint8_t s_lamp_tunnel[TD5_LAMP_MAX];  /* 1 = tunnel wall lamp: cool-white, tighter range, always-on (bypasses s_env_dark) */
/* [STATIC LAMP Y 2026-08-12] Resolved-once emit Y for a tunnel lamp (see the
 * TD5RE_TUNNEL_LAMP_DROP note below). A tunnel lamp is authored up on the
 * wall/ceiling but must POOL ON THE ROAD, so its emit Y is dropped toward the
 * floor. That drop used to be recomputed every frame against the PLAYER's Y,
 * which made every lamp's height track the car: the pools read as a cluster
 * hugging the player instead of fixtures fixed in the world, and lamps further
 * along a gradient were dragged to the player's elevation rather than to the
 * floor beneath themselves. Now the floor is probed ONCE per lamp, at the
 * lamp's OWN x/z, and cached — so the emitter is world-static. Same
 * resolve-once-and-cache shape as TD6 props' ground_y/ground_done. */
static float   s_lamp_emit_y[TD5_LAMP_MAX];
/* Probed floor Y under the lamp, kept so the BEAM DIRECTION can be derived from
 * geometry rather than from a hardcoded world-up sign. The engine's Y convention
 * is genuinely ambiguous in this area (the headlight emitter documents "up = -Y"
 * in BODY space, while world_pos measurements put the road at a SMALLER Y than
 * the car centre), and guessing wrong would aim the beam at the ceiling and leave
 * the road dark. (floor_y - lamp_y) always points lamp -> road whatever the
 * convention, so the beam is self-correcting. */
static float   s_lamp_floor_y[TD5_LAMP_MAX];
static uint8_t s_lamp_emit_done[TD5_LAMP_MAX];
/* [UNDULATION FIX 2026-08-13] Shared patch->road DROP for tunnel lamps. The tunnel
 * rises and falls, so a lamp's pool must sit below ITS OWN wall patch (which follows
 * the undulation), not at one shared probed height. Resolve this delta ONCE from a
 * real probe (correct sign+magnitude for the tunnel cross-section) and apply it to
 * each lamp's own L[1]. Reset per race. */
static float   s_tlamp_drop_delta    = 0.0f;
static int     s_tlamp_drop_resolved = 0;
static int   s_lamp_count     = 0;
static int   s_street_lights  = 0;   /* OFF by default: parked pending a lamp look-dev session */

void td5_light_lamps_reset(void)          { s_lamp_count = 0; s_tlamp_drop_resolved = 0; }
int  td5_light_lamps_count(void)          { return s_lamp_count; }
void td5_light_set_street_lights(int on)  { s_street_lights = on ? 1 : 0; }
int  td5_light_street_lights(void)        { return s_street_lights; }

void td5_light_set_car_lights(int on)
{
    int want = on ? 1 : 0;
    if (want != s_car_lights) {
        s_car_lights = want;
        TD5_LOG_I(LOG_TAG, "car lights %s", want ? "ON" : "OFF");
    }
}
int  td5_light_car_lights(void)           { return s_car_lights; }

void td5_light_lamps_add(float x, float y, float z)
{
    if (s_lamp_count >= TD5_LAMP_MAX) return;
    s_lamp_pos[s_lamp_count][0] = x;
    s_lamp_pos[s_lamp_count][1] = y;
    s_lamp_pos[s_lamp_count][2] = z;
    s_lamp_tunnel[s_lamp_count] = 0;
    s_lamp_emit_y[s_lamp_count]    = y;   /* until resolved, emit where authored */
    s_lamp_floor_y[s_lamp_count]   = y;   /* == lamp y => no beam dir => stays omni */
    s_lamp_emit_done[s_lamp_count] = 0;
    s_lamp_count++;
}

static void td5_light_lamps_capture_impl(float x, float y, float z, int tunnel)
{
    /* Dedupe: the same halo is captured every frame it is on screen, and the
     * big soft glows are assembled from 2-4 quadrant quads whose centers sit
     * a few hundred units apart — 650 merges a fixture's pieces while staying
     * under the closest real post spacing (~1400). */
    for (int i = 0; i < s_lamp_count; i++) {
        float dx = s_lamp_pos[i][0] - x;
        float dy = s_lamp_pos[i][1] - y;
        float dz = s_lamp_pos[i][2] - z;
        if (dx * dx + dy * dy + dz * dz < 650.0f * 650.0f)
            return;
    }
    int idx = s_lamp_count;
    td5_light_lamps_add(x, y, z);
    if (s_lamp_count > idx)              /* add() may no-op at the cap */
        s_lamp_tunnel[idx] = tunnel ? 1 : 0;
    static int s_cap_log = 0;
    if (s_cap_log < 8) {
        s_cap_log++;
        TD5_LOG_I(LOG_TAG, "lamp capture[%d]%s: (%.0f,%.0f,%.0f)",
                  s_lamp_count - 1, tunnel ? " tunnel" : "", x, y, z);
    }
}

void td5_light_lamps_capture(float x, float y, float z)
{
    td5_light_lamps_capture_impl(x, y, z, 0);
}

/* Tunnel wall "fake-light" patches (e.g. Keswick pages 152/153) → real
 * cool-white point lights. Same shared registry as street lamps, but tagged so
 * the emitter gives them a tighter, cool tint and skips the dark-env gate. */
void td5_light_lamps_capture_tunnel(float x, float y, float z)
{
    td5_light_lamps_capture_impl(x, y, z, 1);
}

/* ---- Content-classified glow pages (per level) --------------------------
 * Generated offline from the extracted texture pages: a page whose image is a
 * bright radial blob with smooth falloff IS a lamp glow (Moscow: 474 post-tip
 * halo + 253..256 big-glow quadrants, eyeball-verified). The capture gate in
 * clip_and_submit_polygon consults this — texture CONTENT is the only signal
 * that survived six rounds of geometry/class heuristics. */
#include "td5_lamp_pages.inc"

static const int *s_halo_pages      = NULL;
static int        s_halo_page_count = 0;

void td5_light_lamps_set_level(int level)
{
    s_halo_pages = NULL;
    s_halo_page_count = 0;
    for (size_t i = 0; i < sizeof(k_lamp_page_table) / sizeof(k_lamp_page_table[0]); i++) {
        if (k_lamp_page_table[i].level == level) {
            s_halo_pages = k_lamp_page_table[i].pages;
            s_halo_page_count = k_lamp_page_table[i].count;
            break;
        }
    }
    TD5_LOG_I(LOG_TAG, "street lamps: level %d has %d classified glow pages",
              level, s_halo_page_count);
}

int td5_light_lamp_page_is_halo(int page)
{
    for (int i = 0; i < s_halo_page_count; i++)
        if (s_halo_pages[i] == page) return 1;
    return 0;
}

/* Lamp look knobs (env, read once): warm sodium-ish pools. */
static int   s_lamp_knobs_read = 0;
static float s_lamp_range      = 2400.0f;  /* TD5RE_LAMP_RANGE      pool radius (world units) */
static float s_lamp_intensity  = 1.00f;    /* TD5RE_LAMP_INTENSITY  peak added light 0..1     */
static int   s_lamp_budget     = 10;       /* TD5RE_LAMP_COUNT      nearest-N promoted/frame  */
static float s_tlamp_range     = 3500.0f;  /* TD5RE_TUNNEL_LAMP_RANGE  fills the tunnel corridor (1200 = tight pools hugging the car) */
static float s_tlamp_intensity = 1.35f;    /* TD5RE_TUNNEL_LAMP_INTENSITY  peak added light (raised so the road/car read) */
/* TD5RE_TUNNEL_LAMP_DROP: the wall/ceiling patches sit ~1600 units ABOVE the road,
 * so a point light left there barely reaches the floor or a passing car (falloff
 * (1-d/range)^2 collapses at that distance). Move each tunnel lamp DOWN toward the
 * road by this fraction of (lamp_y -> floor_y), so the warm pool lands ON the road
 * and lights cars under it. 0 = keep at the ceiling; 1 = at road level.
 * Default 0.6 (mid-tunnel, biased low).
 * floor_y is the TRACK SURFACE under the lamp's own x/z, probed once and cached
 * (s_lamp_emit_y) — NOT the player's Y, which would make the lamp follow the car. */
static float s_tlamp_drop      = 0.60f;
/* TD5RE_TUNNEL_LAMP_STATIC_Y: 1 (default) = resolve each tunnel lamp's emit Y once
 * from the track floor beneath it, so the light is fixed in the world. 0 = the old
 * per-frame drop toward the player's Y (kept as an A/B escape hatch; that path is
 * what made the lamps appear to spawn on top of the car). */
static int   s_tlamp_static_y  = 1;
/* TD5RE_TUNNEL_LAMP_CONE: beam half-angle in DEGREES for the downward tunnel-lamp
 * cone. A real tunnel fixture throws light DOWN at the carriageway; emitting an
 * OMNI point light instead lit the tunnel ROOF as hard as the road (user report:
 * "the roof of the tunnel should not be that bright"). The roof cannot be fixed by
 * the Lambert term alone: ps_light.hlsl gives back-facing surfaces a 0.15 wrap
 * floor, and any surface with no G-buffer normal takes ndotl = 1.0 outright — but
 * `cone` multiplies independently of ndotl, so a downward beam kills roof spill
 * regardless of normals. 0 (or >=180) = omni, i.e. the old behaviour.
 * Default 80 deg: a wide pool on the road, nothing on the ceiling. */
static float s_tlamp_cone_deg  = 80.0f;
/* TD5RE_TUNNEL_LAMP_COUNT: cap on how many tunnel wall lamps promote to real
 * point lights per frame (nearest-first). Measured cost on a fast GPU is ~0 ms
 * for 8 lamps, so the DEFAULT is 8 (light a stretch of the tunnel ahead, not
 * just the nearest few hugging the camera). LOWER it (e.g. 3) as a perf lever on
 * a GPU-bound card. Independent of the street-lamp TD5RE_LAMP_COUNT budget.
 *
 * [POP-IN 2026-08-12] Raised 8 -> 14. A lamp only becomes a real light once it
 * enters the nearest-N set, so if that set spans LESS than the lamp's own range
 * the lamp switches on already contributing light — visible as "lights turn on
 * very close to the camera" (user report). Tunnel lamps sit on BOTH walls ~650u
 * apart, so 8 slots covered only ~2-3 pairs, half of them BEHIND the car. 14
 * slots plus the forward bias below cover ~4500u ahead, comfortably past
 * TD5RE_TUNNEL_LAMP_RANGE (3500), so lamps now fade up through the normal
 * (1-d/range)^2 attenuation instead of popping in. */
static int   s_tlamp_budget    = 14;
/* TD5RE_TUNNEL_LAMP_AHEAD: world units of BEHIND-the-car slack kept when the
 * nearest-N ranking is biased along the direction of travel. Ranking purely by
 * distance spends half the budget on lamps the player has already passed (and
 * cannot see) — biasing forward puts those slots into the corridor ahead, which
 * is what actually removes the pop-in. Some slack is kept so a lamp just passed
 * still lights the road behind. 0 disables the bias (pure nearest-N). */
static float s_tlamp_ahead     = 1200.0f;
/* TD5RE_TUNNEL_LAMP_EDGEFADE: [POP-IN FADE 2026-08-13] fraction of the emit
 * boundary distance over which the OUTERMOST (marginal) tunnel lamps fade up from
 * zero. nearest-N is a hard cap, so a lamp used to SNAP on at full (1-d/range)^2
 * the instant it entered the budget -- "lights turning on close to the camera".
 * With more lamps in range than the budget, that boundary is well inside range, so
 * the falloff alone can't hide it. Fade smoothly over this band ending at the
 * boundary distance so the entering lamp starts at 0 and grows as it nears. 0 = off
 * (old hard cap). Default 0.40. */
static float s_tlamp_edgefade  = 0.40f;
/* Tunnel lamp colour — WARM tungsten (env-tunable while art-directing). */
static float s_tlamp_r         = 1.00f;    /* TD5RE_TUNNEL_LAMP_R */
static float s_tlamp_g         = 0.85f;    /* TD5RE_TUNNEL_LAMP_G */
static float s_tlamp_b         = 0.62f;    /* TD5RE_TUNNEL_LAMP_B */

void td5_light_emit_street_lamps(void)
{
    /* [RT2 P7] HIGH default-ON: with ray-traced lighting the city lamp pools get
     * real occlusion (a car under a lamp casts a lamp shadow), so street lamps
     * default ON in HIGH. LOW keeps s_street_lights (default OFF) untouched —
     * no lamps enter the registry in LOW, so the LOW light system is byte-
     * identical. (The dark-only + nearest-N budget gates below still apply.) */
    int want_lamps = s_street_lights || td5_rt_active() || td5_roam_night_active();   /* [F4f] roam night */
    if (!s_enabled || !want_lamps || s_lamp_count <= 0) return;
    /* Street lamps follow the auto-headlight verdict: on in rain/dusk/dark
     * zones, off in bright daylight. Tunnel lamps live INSIDE a tunnel, so they
     * ignore the sky-based dark probe — if any are registered we keep going and
     * emit only those when the env reads bright. */
    int any_tunnel = 0;
    for (int i = 0; i < s_lamp_count; i++) if (s_lamp_tunnel[i]) { any_tunnel = 1; break; }

    /* [round Y YI item 1] Reference points = the car of EVERY split-screen pane,
     * each with its own dark verdict. The registry is shared by all panes, but
     * before this the ranking and the dark gate used slot 0 only, so a pane far
     * from player 1 got no lamps (and a pane in the dark got none while player
     * 1 drove in daylight). One pane = slot 0 with s_env_dark, exactly as before.
     * TD5RE_LAMP_PER_PANE=0 = the old slot-0-only selection (A/B). */
    static int s_lamp_per_pane = -1;
    if (s_lamp_per_pane < 0) {
        const char *e = getenv("TD5RE_LAMP_PER_PANE");
        s_lamp_per_pane = (e && e[0] == '0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "street lamps: per-pane selection %s (TD5RE_LAMP_PER_PANE)",
                  s_lamp_per_pane ? "ON (every pane's car ranks lamps)" : "OFF (slot 0 only)");
    }
    TD5_Actor *ref_actor[TD5_MAX_VIEWPORTS];
    int   ref_dark[TD5_MAX_VIEWPORTS];
    int   nref = 0, any_dark = 0;
    {
        int nvp = s_lamp_per_pane ? g_td5.viewport_count : 1;
        if (nvp < 1) nvp = 1;
        if (nvp > TD5_MAX_VIEWPORTS) nvp = TD5_MAX_VIEWPORTS;
        for (int v = 0; v < nvp; v++) {
            int slot = (nvp == 1) ? 0 : td5_game_get_player_slot(v);
            TD5_Actor *a = td5_game_get_actor(slot);
            int dup = 0;
            if (!a) continue;
            for (int r = 0; r < nref; r++) if (ref_actor[r] == a) { dup = 1; break; }
            if (dup) continue;
            ref_actor[nref] = a;
            ref_dark[nref]  = (nvp == 1) ? s_env_dark
                            : ((slot >= 0 && slot < TD5_ACTOR_MAX_TOTAL_SLOTS) ? s_env_dark_slot[slot] : s_env_dark);
            any_dark |= ref_dark[nref];
            nref++;
        }
    }
    if (nref == 0) return;
    if (!any_dark && !any_tunnel) return;

    if (!s_lamp_knobs_read) {
        s_lamp_knobs_read = 1;
        s_lamp_range      = env_f("TD5RE_LAMP_RANGE",     s_lamp_range);
        s_lamp_intensity  = env_f("TD5RE_LAMP_INTENSITY", s_lamp_intensity);
        s_tlamp_range     = env_f("TD5RE_TUNNEL_LAMP_RANGE",     s_tlamp_range);
        s_tlamp_intensity = env_f("TD5RE_TUNNEL_LAMP_INTENSITY", s_tlamp_intensity);
        {
            const char *e = getenv("TD5RE_LAMP_COUNT");
            if (e && e[0]) { int v = atoi(e); if (v >= 0 && v <= TD5_LIGHT_MAX) s_lamp_budget = v; }
        }
        {
            const char *e = getenv("TD5RE_TUNNEL_LAMP_COUNT");
            if (e && e[0]) { int v = atoi(e); if (v >= 0 && v <= TD5_LIGHT_MAX) s_tlamp_budget = v; }
        }
        s_tlamp_r = env_f("TD5RE_TUNNEL_LAMP_R", s_tlamp_r);
        s_tlamp_g = env_f("TD5RE_TUNNEL_LAMP_G", s_tlamp_g);
        s_tlamp_b = env_f("TD5RE_TUNNEL_LAMP_B", s_tlamp_b);
        s_tlamp_drop = env_f("TD5RE_TUNNEL_LAMP_DROP", s_tlamp_drop);
        if (s_tlamp_drop < 0.0f) s_tlamp_drop = 0.0f; else if (s_tlamp_drop > 1.0f) s_tlamp_drop = 1.0f;
        {
            const char *e = getenv("TD5RE_TUNNEL_LAMP_STATIC_Y");
            if (e && e[0] == '0') s_tlamp_static_y = 0;
        }
        s_tlamp_cone_deg = env_f("TD5RE_TUNNEL_LAMP_CONE", s_tlamp_cone_deg);
        if (s_tlamp_cone_deg < 0.0f) s_tlamp_cone_deg = 0.0f;
        s_tlamp_ahead = env_f("TD5RE_TUNNEL_LAMP_AHEAD", s_tlamp_ahead);
        if (s_tlamp_ahead < 0.0f) s_tlamp_ahead = 0.0f;
        s_tlamp_edgefade = env_f("TD5RE_TUNNEL_LAMP_EDGEFADE", s_tlamp_edgefade);
        if (s_tlamp_edgefade < 0.0f) s_tlamp_edgefade = 0.0f;
        else if (s_tlamp_edgefade > 1.0f) s_tlamp_edgefade = 1.0f;
        TD5_LOG_I(LOG_TAG, "street lamps: %d registered, range=%.0f intensity=%.2f budget=%d tunnel_budget=%d",
                  s_lamp_count, (double)s_lamp_range, (double)s_lamp_intensity, s_lamp_budget, s_tlamp_budget);
    }
    if (s_lamp_budget <= 0 || s_lamp_intensity <= 0.0f) return;

    /* Reference point 0 (player slot 0 with one pane) drives the tunnel floor
     * probe and the debug log; the ranking below uses every reference. */
    TD5_Actor *p = ref_actor[0];
    float px = (float)p->world_pos.x * (1.0f / 256.0f);
    float py = (float)p->world_pos.y * (1.0f / 256.0f);
    float pz = (float)p->world_pos.z * (1.0f / 256.0f);
    float rpos[TD5_MAX_VIEWPORTS][3];
    for (int r = 0; r < nref; r++) {
        rpos[r][0] = (float)ref_actor[r]->world_pos.x * (1.0f / 256.0f);
        rpos[r][1] = (float)ref_actor[r]->world_pos.y * (1.0f / 256.0f);
        rpos[r][2] = (float)ref_actor[r]->world_pos.z * (1.0f / 256.0f);
    }

    /* Nearest-N selection (insertion into a small sorted list — lamp counts
     * are a few hundred, budget ~10; runs once per frame). FULL 3D distance:
     * Moscow's riverside quay glows sit ~3000 units BELOW the road — with
     * XZ-only ranking they hogged every budget slot while lighting nothing
     * the player can see (the 'only one lit post on the map' bug). In 3D
     * they rank beyond the road-level post halos and lose. */
    int   best_idx[TD5_LIGHT_MAX];
    float best_d2[TD5_LIGHT_MAX];
    int   nbest = 0;
    float cutoff2 = (s_lamp_range * 6.0f) * (s_lamp_range * 6.0f);
    /* The candidate window has to be at least as wide as the TUNNEL budget or the
     * tunnel cap can never be reached: this list is capped at s_lamp_budget (the
     * STREET-lamp budget, 10) and the tunnel emit loop below draws from it. With a
     * 14-lamp tunnel budget the window must grow to match, or the pop-in fix does
     * nothing. Street-lamp-only levels keep the untouched s_lamp_budget window. */
    int   cand_budget = s_lamp_budget;
    if (any_tunnel && s_tlamp_budget > cand_budget) cand_budget = s_tlamp_budget;
    /* [round Y YI] each extra pane brings its own budget, capped by the room the
     * shared registry has left after the headlights (one pane: unchanged). */
    int   tlamp_budget = s_tlamp_budget;
    if (nref > 1) {
        int room = TD5_LIGHT_MAX - s_light_count;
        cand_budget *= nref;
        tlamp_budget *= nref;
        if (room < 1) room = 1;
        if (cand_budget > room) cand_budget = room;
        if (tlamp_budget > room) tlamp_budget = room;
    }
    if (cand_budget > TD5_LIGHT_MAX) cand_budget = TD5_LIGHT_MAX;
    /* Direction of travel, for the forward bias. World-space velocity, so no
     * body/world axis-sign guess is needed; below the speed floor the bias is
     * skipped entirely (parked cars have no meaningful "ahead"). */
    float fwd_x[TD5_MAX_VIEWPORTS], fwd_z[TD5_MAX_VIEWPORTS];
    int   fwd_ok[TD5_MAX_VIEWPORTS];
    for (int r = 0; r < nref; r++) {
        fwd_x[r] = fwd_z[r] = 0.0f; fwd_ok[r] = 0;
        if (s_tlamp_ahead > 0.0f) {
            float vx = (float)ref_actor[r]->linear_velocity_x;
            float vz = (float)ref_actor[r]->linear_velocity_z;
            float vlen = (float)sqrt((double)(vx * vx + vz * vz));
            if (vlen > 64.0f) { fwd_x[r] = vx / vlen; fwd_z[r] = vz / vlen; fwd_ok[r] = 1; }
        }
    }
    /* Per reference car: its own nearest-N list (the single-pane window), with
     * that car's gates: in bright daylight only tunnel lamps emit (street lamps
     * gated off, so they don't consume the nearest-N budget); a vertical gap
     * beyond the light's range can never touch that car's plane (quay glows 3000
     * below the embankment road); and the forward bias drops TUNNEL lamps that
     * car has already driven well past, so their slots go to the corridor ahead.
     * Street lamps stay on pure nearest-N (they ring junctions, where "behind"
     * still matters visually).
     * [round Y YI] The lists are then merged TAKING TURNS (every car's nearest,
     * then every car's second nearest, ...) up to the room the shared list has
     * left after the headlights, so when that room is short every pane keeps its
     * own nearest lamps instead of one crowded spot taking them all. One
     * reference = its list unchanged = exactly as before. */
    int   per_budget = s_lamp_budget;
    if (any_tunnel && s_tlamp_budget > per_budget) per_budget = s_tlamp_budget;
    if (per_budget > TD5_LIGHT_MAX) per_budget = TD5_LIGHT_MAX;
    int   ridx[TD5_MAX_VIEWPORTS][TD5_LIGHT_MAX];
    float rd2[TD5_MAX_VIEWPORTS][TD5_LIGHT_MAX];
    int   rn[TD5_MAX_VIEWPORTS];
    for (int r = 0; r < nref; r++) rn[r] = 0;
    for (int i = 0; i < s_lamp_count; i++) {
        for (int r = 0; r < nref; r++) {
            if (!ref_dark[r] && !s_lamp_tunnel[i]) continue;
            float dx = s_lamp_pos[i][0] - rpos[r][0];
            float dy = s_lamp_pos[i][1] - rpos[r][1];
            float dz = s_lamp_pos[i][2] - rpos[r][2];
            if (dy > s_lamp_range * 1.25f || dy < -s_lamp_range * 1.25f) continue;
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > cutoff2) continue;
            if (fwd_ok[r] && s_lamp_tunnel[i] &&
                (dx * fwd_x[r] + dz * fwd_z[r]) < -s_tlamp_ahead)
                continue;
            int j = rn[r];
            if (rn[r] < per_budget) rn[r]++;
            else if (d2 >= rd2[r][rn[r] - 1]) continue;
            else j = rn[r] - 1;
            while (j > 0 && rd2[r][j - 1] > d2) {
                rd2[r][j] = rd2[r][j - 1]; ridx[r][j] = ridx[r][j - 1]; j--;
            }
            rd2[r][j] = d2; ridx[r][j] = i;
        }
    }
    for (int k = 0; k < per_budget && nbest < cand_budget; k++) {
        for (int r = 0; r < nref && nbest < cand_budget; r++) {
            int dup = 0;
            if (k >= rn[r]) continue;
            for (int q = 0; q < nbest; q++) if (best_idx[q] == ridx[r][k]) { dup = 1; break; }
            if (dup) continue;
            best_idx[nbest] = ridx[r][k];
            best_d2[nbest]  = rd2[r][k];
            nbest++;
        }
    }

    /* [POP-IN FADE 2026-08-13] Distance at the tunnel emit boundary = the
     * s_tlamp_budget-th nearest tunnel lamp. Fade a band ending there so the
     * marginal lamp ramps up from 0 with distance instead of snapping on. Clamped
     * to range; a sparse tunnel (< budget lamps) just keeps the natural falloff. */
    float tlamp_fade_r = s_tlamp_range;
    if (s_tlamp_edgefade > 0.0f) {
        int tc = 0;
        for (int k = 0; k < nbest; k++) {
            if (!s_lamp_tunnel[best_idx[k]]) continue;
            if (++tc == tlamp_budget) {
                float bd = (float)sqrt((double)best_d2[k]);
                if (bd < tlamp_fade_r) tlamp_fade_r = bd;
                break;
            }
        }
    }
    float tlamp_fade_band = tlamp_fade_r * s_tlamp_edgefade;

    int tunnel_emitted = 0;   /* SAFETY CAP: nearest s_tlamp_budget tunnel lamps only */
    for (int k = 0; k < nbest; k++) {
        int li = best_idx[k];
        const float *L = s_lamp_pos[li];
        if (s_lamp_tunnel[li]) {
            /* best_idx is distance-sorted, so this keeps the NEAREST N tunnel
             * lamps and drops farther ones (per-light RT-pass work headroom). */
            if (tunnel_emitted >= tlamp_budget) continue;
            tunnel_emitted++;
            /* Drop the emitter DOWN toward the FLOOR so the pool lands on the road
             * and lights cars under it — the captured patch sits up on the
             * wall/ceiling where falloff starves the road. The floor is probed at
             * the LAMP's own x/z and cached, so the lamp stays put in the world as
             * the player drives past (and under it) rather than riding the car's Y. */
            float ly;
            if (s_tlamp_static_y) {
                if (!s_lamp_emit_done[li]) {
                    /* Resolve the patch->road DROP ONCE (a real probe near the
                     * player, where the seed span is valid), then apply that same
                     * delta to EVERY lamp's own L[1] -- which follows the tunnel's
                     * up/down, so the pools rise and fall WITH the corridor instead
                     * of hanging at one shared height. (Probing each lamp with the
                     * player's span returned the player's floor for all of them.) */
                    if (!s_tlamp_drop_resolved) {
                        int gy = 0, gst = 0;
                        if (td5_track_probe_height((int)(L[0] * 256.0f), (int)(L[2] * 256.0f),
                                                   (int)p->track_span_raw, &gy, &gst)) {
                            s_tlamp_drop_delta    = (float)gy * (1.0f / 256.0f) - L[1];
                            s_tlamp_drop_resolved = 1;
                        }
                    }
                    /* delta = signed patch->road distance; off-mesh fallback keeps the
                     * old player-Y reference so a lamp still lands somewhere sane. */
                    float delta = s_tlamp_drop_resolved ? s_tlamp_drop_delta : (py - L[1]);
                    s_lamp_emit_y[li]    = L[1] + s_tlamp_drop * delta;
                    s_lamp_floor_y[li]   = L[1] + delta;   /* per-lamp local road (beam aim) */
                    s_lamp_emit_done[li] = 1;
                }
                ly = s_lamp_emit_y[li];
            } else {
                ly = L[1] + s_tlamp_drop * (py - L[1]);   /* legacy A/B path */
            }
            /* Warm tungsten fixture, tighter pool — reads as a tunnel lamp.
             * Throw the beam DOWN at the carriageway (see TD5RE_TUNNEL_LAMP_CONE)
             * so the roof stays dark. Beam Y is (floor - lamp), so it aims at the
             * road under whichever sign convention this level uses; if the floor
             * never resolved the delta is 0 and add_spot falls back to omni. */
            /* Edge fade: ramp the marginal (boundary) lamp up from 0 so it doesn't
             * snap on. Smoothstep over the band ending at the boundary distance. */
            float t_int = s_tlamp_intensity;
            if (s_tlamp_edgefade > 0.0f && tlamp_fade_band > 1.0f) {
                float d = (float)sqrt((double)best_d2[k]);
                float f = (tlamp_fade_r - d) / tlamp_fade_band;
                if (f < 0.0f) f = 0.0f; else if (f > 1.0f) f = 1.0f;
                t_int *= f * f * (3.0f - 2.0f * f);   /* smoothstep 0->1 */
            }
            if (t_int <= 0.0f) continue;   /* faded fully out: nothing to add */
            float beam_dy = s_lamp_floor_y[li] - L[1];
            if (s_tlamp_cone_deg > 0.0f && s_tlamp_cone_deg < 180.0f &&
                (beam_dy > 1.0f || beam_dy < -1.0f)) {
                float cone_cos = (float)cos((double)s_tlamp_cone_deg *
                                            3.14159265358979 / 180.0);
                td5_light_add_spot(L[0], ly, L[2],
                                   0.0f, beam_dy, 0.0f,
                                   s_tlamp_range, t_int, cone_cos,
                                   s_tlamp_r, s_tlamp_g, s_tlamp_b);
            } else {
                td5_light_add_point(L[0], ly, L[2],
                                    s_tlamp_range, t_int,
                                    s_tlamp_r, s_tlamp_g, s_tlamp_b);
            }
        } else {
            /* Warm sodium-vapor tint. */
            td5_light_add_point(L[0], L[1], L[2],
                                s_lamp_range, s_lamp_intensity,
                                1.0f, 0.82f, 0.55f);
        }
    }

    static int s_lamp_logged = 0;
    if (!s_lamp_logged && nbest > 0) {
        TD5_LOG_I(LOG_TAG, "street lamps: emitting %d/%d nearest (registry now %d lights)",
                  nbest, s_lamp_count, s_light_count);
        s_lamp_logged = 1;
    }

    /* TD5RE_LAMP_LOG=1: periodic dump of the player position + the nearest
     * emitted lamps (world coords + distance) — position/emission debugging. */
    static int s_lamp_dbg = -1;
    if (s_lamp_dbg < 0) { const char *e = getenv("TD5RE_LAMP_LOG"); s_lamp_dbg = (e && e[0] && e[0] != '0') ? 1 : 0; }
    if (s_lamp_dbg) {
        static int s_tick = 0;
        if ((s_tick++ % 90) == 0) {
            float py = (float)p->world_pos.y * (1.0f / 256.0f);
            /* global nearest lamp, ignoring the cutoff — position debugging */
            int   gi = -1;
            float gd2 = 1e30f;
            for (int i = 0; i < s_lamp_count; i++) {
                float dx = s_lamp_pos[i][0] - px;
                float dz = s_lamp_pos[i][2] - pz;
                float d2 = dx * dx + dz * dz;
                if (d2 < gd2) { gd2 = d2; gi = i; }
            }
            TD5_LOG_I(LOG_TAG, "lamp dbg: player=(%.0f,%.0f,%.0f) emitting=%d "
                      "global-nearest=%d at (%.0f,%.0f,%.0f) dxz=%.0f",
                      px, py, pz, nbest, gi,
                      gi >= 0 ? s_lamp_pos[gi][0] : 0.0f,
                      gi >= 0 ? s_lamp_pos[gi][1] : 0.0f,
                      gi >= 0 ? s_lamp_pos[gi][2] : 0.0f,
                      gi >= 0 ? (double)sqrtf(gd2) : -1.0);
        }
    }
}

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_light_world_shift(int32_t sx, int32_t sz)
{
    int i;
    for (i = 0; i < s_lamp_count; i++) { s_lamp_pos[i][0] += (float)sx; s_lamp_pos[i][2] += (float)sz; }
}
