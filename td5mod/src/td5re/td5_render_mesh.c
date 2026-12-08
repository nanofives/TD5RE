/* ========================================================================
 * td5_render_mesh.c -- Scene rendering: meshes, actors, spans, texture cache
 *
 * Split out of td5_render.c (P1-C step 2, 2026-07-02). Contents, in original
 * core order:
 *   - Dynamic point lights (port extension) + vertex lighting
 *   - Sphere/mesh frustum visibility tests
 *   - Track span display list walk (+ TD6 reverse banners, drag stadium)
 *   - Prepared mesh dispatch + per-slot vehicle/cop mesh registry
 *   - Actor rendering for a view (racers/traffic/props dispatch)
 *   - Projection configuration (viewport/focal)
 *   - Translucent / projected-bucket / immediate flush pipelines
 *   - Texture cache (reset/ages/bind + page blend presets)
 *   - Environs texture load
 * Cross-TU seam: td5_render_internal.h (PRIVATE).
 * ======================================================================== */

#include "td5_render.h"
#include "td5_rt.h"      /* [RT2 P1] td5_rt_active() gates the probe sun override */
#include "td5_camera.h"
#include "td5_platform.h"
#include "td5_rcmd.h"   /* Phase B render-transform: per-pane CPU command recording */
#include "td5_profile.h"
#include "td5_track.h"
#include "td5_game.h"
#include "td5_pick.h"   /* dev free-cam geometry picker (consider hook) */
#include "td5_input.h"   /* td5_input_is_playback_active */
#include "td5_sound.h"   /* td5_sound_siren_is_enabled */
#include "td5_asset.h"
#include "td5_save.h"
#include "td5_vfx.h"
#include "td5_damage.h"   /* [CAR DAMAGE] per-vertex deformation deltas */
#include "td5_replay.h"   /* [REPLAY SMOKE] recorded wreck/damage-smoke state */
#include "td5_ai.h"
#include "td5_police.h"   /* [round H HH] */
#include "td5_light.h"    /* [DYNAMIC LIGHTS] world-space point-light registry */
#include "td5_light2.h"   /* [LIGHT2] lighting rework mode knob */
#include "td5_material.h" /* [LIGHT2 P3] per-material reflectivity for SSR */
#include "td5_config.h"   /* shared TD5RE_* env-knob accessors */
#include "td5re.h"

#include "../../../re/include/td5_actor_struct.h"

#include "td5_render_internal.h"  /* PRIVATE core<->effects seam */
#include "td5_geo_signals.h"      /* [GEO SIGNALS] lamp tag + live lamp colour */
#include "td5_roam_render.h"       /* [ROAM F2-C] plain road + ground tiles */
#include "td5_roam_cops.h"         /* [ROAM F10] the roam cops' light bar */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <string.h>

/* [perf/log-hygiene] Per-frame render tracing (span display lists, per-vehicle
 * submit, projection, bucket flush) is OFF unless TD5RE_TRACE_RENDER=1. These
 * fire dozens-to-hundreds of times per frame; with [Logging] Enabled=1 the
 * unconditional lines flooded engine.log to ~1 GB and the synchronous per-frame
 * disk I/O stalled the frame loop (measured 287 MB / 50 s in-race). Cached. */
static int render_trace_on(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("TD5RE_TRACE_RENDER"); v = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return v;
}

/* ======== [split] scene/mesh region (moved verbatim from td5_render.c) ======== */
/* ====================== DYNAMIC POINT LIGHTS (port extension) =============
 * The original engine lit vertices with only 3 DIRECTIONAL contributions + a
 * scalar ambient (ComputeMeshVertexLighting @ 0x0043DDF0). The helpers below
 * add an attenuated POSITIONAL N.L term per registered dynamic light (see
 * td5_light.c) into the same per-vertex luminance, before the original's
 * [0x40,0xFF] clamp — the minimum addition that lets a moving light (a
 * headlight) illuminate an area. When no lights are registered, or none reach
 * the mesh, every loop below is fully skipped and lighting is byte-identical to
 * the original. */

/* A dynamic light transformed into the MODEL space of the mesh being lit. */
typedef struct LightModelPt {
    float x, y, z;     /* light position in mesh model space (== vertex space) */
    float inv_range;   /* 1/range, for the linear distance falloff */
    float intensity;   /* peak luminance bump at the surface */
} LightModelPt;

/* Dark-mode config. When on, the ambient + directional luminance is scaled down
 * and the clamp floor is lowered so "very dark areas" read as dark and the
 * additive headlight pool stands out. Headlight bumps are NOT dimmed. Default
 * OFF (set from [Lighting] DarkMode / --DarkMode), so daylight tracks render
 * exactly as before. The scale/floor are env-tunable. */
static int   s_light_dark_mode  = 0;
static int   s_dark_knobs_read  = 0;
static float s_dark_scale       = 0.50f;   /* ambient/directional dim under dark mode */
static int   s_dark_floor       = 0x2A;     /* clamp floor: distant geometry stays dim, not black */

/* [foliage AA type-1 billboards 2026-08-10] When set, td5_render_apply_page_blend_preset
 * promotes a TYPE-1 (colour-key, normally drawn OPAQUE_LINEAR = hard-cut) page to
 * TRANSLUCENT_ANISO, giving it SRCALPHA blend + alpha_ref 0x80 — which the wrapper's
 * foliageAA gate then edge-anti-aliases (SampleFoliageAA). It is set ONLY around
 * billboard (tree/sign) draws, so ordinary type-1 WORLD geometry (walls, chain-link
 * track meshes, ground detail) keeps its faithful hard cutout. On Keswick the big
 * near-field trees are type-1 pages, so the committed type-2 gate never touched them.
 * __thread: parallel pane recording (td5_jobs) must not race on it; the bit is carried
 * through the rcmd RC_BIND_PAGE command (c->b) so it survives record -> replay.
 * Toggle: TD5RE_FOLIAGE_AA_BILLBOARD (default 1; =0 restores the hard cutout). Note the
 * wrapper TD5RE_FOLIAGE_AA must also be on (default) for the AA to render. */
static __thread int s_bb_foliage_aa = 0;
void td5_render_set_billboard_aa(int on) { s_bb_foliage_aa = on ? 1 : 0; }
static int foliage_billboard_aa_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_FOLIAGE_AA_BILLBOARD");
        v = (e && e[0]) ? (atoi(e) != 0) : 1;
    }
    return v;
}
/* [car look] Saturation of the authored zone COLOUR applied to VEHICLE bodies in
 * the Mode>=1 colored path: 1.0 = full authored colour, 0.0 = neutral grey (the
 * original averaged zone light to grey, so 0 == the faithful car look). Warm-lit
 * tracks (e.g. Bern, amber ambient) otherwise cast a red tint on cars; this pulls
 * the car lighting back toward its own luminance while the TRACK keeps full
 * colour. Default 0 = neutral cars (matches the original + the approved look);
 * raise toward 1 to let the authored zone colour tint cars. Env: TD5RE_CAR_ZONE_SAT. */
static float s_car_zone_sat     = 0.0f;

/* [AUTO LIGHTS] Environment-brightness probe, sampled each frame in the actor
 * lighting pass, PER ACTOR SLOT (indexed by td5_render_apply_track_lighting's
 * slot arg) — split-screen players can be in different lighting simultaneously
 * (one in a tunnel, one on open road), so a single shared probe tied to slot 0
 * made every OTHER player's headlights follow player 1's zone [2026-07-04 bug:
 * headlights stuck off in split-screen once P1 cleared a tunnel]. Two
 * components per slot:
 *   s_env_ambient[slot] — the zone ambient scalar (sits at the 0x40 floor even
 *                   on sunny tracks; a poor discriminator ON ITS OWN, which is
 *                   why the old ambient-only term was dead code / threshold 0).
 *   s_env_direct[slot]  — the zone directional ("sun") budget = sum of |vec_world|
 *                   over the enabled light slots. THIS is what separates a
 *                   tunnel (no sun) from an open sunlit road (strong sun) at
 *                   the same ambient floor.
 * scene_luma = s_env_ambient[slot] + AUTO_DIRECT_SCALE*s_env_direct[slot] is the
 * per-zone brightness the auto verdict thresholds against, per slot (see
 * td5_render_env_is_dark_for_slot). */
static float s_env_ambient[TD5_ACTOR_MAX_TOTAL_SLOTS];
static float s_env_direct[TD5_ACTOR_MAX_TOTAL_SLOTS];
static int   s_env_probe_init    = 0;   /* one-time default fill (255/0 = bright/no-sun-yet) */
static int   s_auto_knobs_read   = 0;

static void env_probe_init_once(void)
{
    if (s_env_probe_init) return;
    s_env_probe_init = 1;
    for (int i = 0; i < TD5_ACTOR_MAX_TOTAL_SLOTS; i++) {
        s_env_ambient[i] = 255.0f;
        s_env_direct[i]  = 0.0f;
    }
}
/* Per-zone scene-luma threshold: below this -> "dark zone" (tunnels, very dim
 * stretches). Non-zero by default now that the directional term makes scene_luma
 * a real discriminator. Calibrated on Bern: tunnel scene~48, open road scene~106
 * -> 80 cleanly splits them (tunnels ON, sunlit road OFF). Tunables (env):
 * TD5RE_LIGHT_AUTO_ZONE (alias legacy TD5RE_LIGHT_AUTO_AMBIENT), _AUTO_SKY, _AUTO_HYST. */
static int   s_auto_zone_thr     = 80;
/* Per-track sky-luminance threshold: a track whose average sky brightness is
 * below this reads "dark everywhere" (night/dusk/overcast tracks), so headlights
 * stay on across the whole track regardless of the local zone. Re-calibrated
 * 2026-07-18 against ALL 19 native FORWSKY averages (the old 110 was fit only to
 * Moscow-vs-Bern and wrongly flagged several bright DAYTIME tracks whose sky
 * average lands in the 95-117 band -- Montego 95.6 and Tokyo 104.4 ran
 * headlights all race in broad daylight). The real split is:
 *   genuinely dark : Washington 35.6, Moscow 63.5   -> lights ON
 *   bright daylight: Montego 95.6, Tokyo 104.4, SanFran 113.2, ... -> lights OFF
 * 80 sits at the midpoint of Moscow(63.5) and Montego(95.6), cleanly separating
 * the two groups. */
static int   s_auto_sky_thr      = 80;
/* Hysteresis (scene-luma units) on the dynamic zone term so headlights don't
 * strobe at zone boundaries: once ON they need scene_luma >= thr+hyst to flip OFF.
 * Kept below (open-road - tunnel) so open road always clears (80+15=95 < 106). */
static int   s_auto_hyst         = 15;
/* [DAYTIME WEATHER VETO 2026-07-27] Sky-luma at/above which the track counts as
 * bright DAYLIGHT, so the whole-track RAIN "weather_dark" term is suppressed:
 * a daytime shower is still daylight and must not force headlights on all race.
 * This fixes Paris (TD6 lvl 8), whose converted LEVELINF carries weather_type=0
 * (== rain, which is also the zero-default an un-set field decodes to) while the
 * sky renders bright (luma ~163): rain forced headlights on a plainly sunny
 * track. Set well ABOVE s_auto_sky_thr (80): sky in the 80..day-thr band is
 * genuine dusk/gloom where a rainy track SHOULD keep lights, so the veto only
 * fires on unambiguously bright skies. Tunnels (the per-zone term) are NOT
 * vetoed -- a tunnel on a bright track still darkens locally and lights up.
 * Env: TD5RE_LIGHT_AUTO_DAY (0..255). */
static int   s_auto_day_thr      = 130;
static int   s_env_zone_dark[TD5_ACTOR_MAX_TOTAL_SLOTS];   /* latched zone verdict (hysteresis), per actor slot */
#define AUTO_DIRECT_SCALE 0.25f         /* |vec_world| ~= 4*weight_avg, so /4 to ambient units */

static void light_read_dark_knobs(void)
{
    if (s_dark_knobs_read) return;
    s_dark_knobs_read = 1;
    const char *es = getenv("TD5RE_LIGHT_DARK_SCALE");
    if (es && es[0]) { float v = (float)atof(es); if (v > 0.0f && v <= 1.0f) s_dark_scale = v; }
    const char *ef = getenv("TD5RE_LIGHT_DARK_FLOOR");
    if (ef && ef[0]) { int v = atoi(ef); if (v >= 0 && v <= 0xFF) s_dark_floor = v; }
    const char *em = getenv("TD5RE_LIGHT_DARK_MODE");   /* env override of the INI toggle */
    if (em && em[0]) s_light_dark_mode = (em[0] != '0');
    const char *ecs = getenv("TD5RE_CAR_ZONE_SAT");     /* vehicle zone-colour saturation */
    if (ecs && ecs[0]) { float v = (float)atof(ecs); if (v >= 0.0f && v <= 1.0f) s_car_zone_sat = v; }
    TD5_LOG_I(LOG_TAG, "lighting dark-mode: %s (scale=%.2f floor=0x%02X)",
              s_light_dark_mode ? "ON" : "off", (double)s_dark_scale, s_dark_floor);
}

void td5_render_set_dark_mode(int on)
{
    s_light_dark_mode = on ? 1 : 0;
}

/* [DEFERRED LIGHTS] Run the screen-space light pass for the CURRENT viewport.
 * Copies the world-space dynamic-light registry into the GPU light array and
 * hands it to the backend with this pane's camera params; the backend samples
 * scene depth, reconstructs each pixel's world position, and adds the lights.
 * Call once per viewport AFTER the opaque world (track + actors), BEFORE the
 * translucent VFX / HUD. vp_x/vp_y = this pane's origin in render-target pixels
 * (0,0 for a single full-screen viewport). */
void td5_render_apply_light_pass(int vp_x, int vp_y)
{
    if (!td5_light_enabled()) return;

    int n = 0;
    const TD5_DynLight *L = td5_light_list(&n);
    if (!L || n <= 0) return;
    if (n > TD5_LIGHT_MAX) n = TD5_LIGHT_MAX;

    TD5_LightGPU gpu[TD5_LIGHT_MAX];
    for (int i = 0; i < n; i++) {
        gpu[i].x = L[i].x; gpu[i].y = L[i].y; gpu[i].z = L[i].z; gpu[i].range = L[i].range;
        gpu[i].r = L[i].r; gpu[i].g = L[i].g; gpu[i].b = L[i].b; gpu[i].intensity = L[i].intensity;
        gpu[i].dx = L[i].dx; gpu[i].dy = L[i].dy; gpu[i].dz = L[i].dz; gpu[i].cone = L[i].cone;
    }

    /* camera basis rows are {right, up, forward}; depth_z = (view_z-bias)/scale. */
    float basis9[9];
    for (int i = 0; i < 9; i++) basis9[i] = s_camera_basis[i];
    float cam[3] = { s_camera_pos[0], s_camera_pos[1], s_camera_pos[2] };
    float depth_scale = 1.0f / DEPTH_NORMALIZE_INV;   /* 195000 */

    /* [P2] per-light occlusion march config (Mode>=1 + knob; 0 = off). */
    int occl = (td5_light2_active() && td5_light2_light_occlusion()) ? 12 : 0;

    td5_plat_render_apply_lights(cam, basis9,
                                 s_focal_length, s_center_x, s_center_y,
                                 (float)vp_x, (float)vp_y,
                                 depth_scale, NEAR_DEPTH_OFFSET,
                                 gpu, n,
                                 occl, (float)s_viewport_width, (float)s_viewport_height);
}

/* [LIGHT2 P2] Screen-space ray-marched sun shadows for the CURRENT viewport.
 * The "sun" is the zone table's dominant directional light for this pane
 * (strongest enabled tl_contrib slot, world frame — the same authored data
 * that lights the cars). Shadow strength scales with directional dominance so
 * ambient-only zones (tunnels) cast nothing. Call AFTER the opaque world,
 * BEFORE td5_render_apply_light_pass (headlight pools must not be darkened).
 * March tuning env knobs (dev): TD5RE_SHADOW_STEPS / _DIST / _THICK. */
/* [RT2 P1] TD5RE_SUN_PROBE dev toggle (default on). 0 = ignore the image sun,
 * fall back to the zone-derived sun in HIGH (matches pre-RT2 behaviour). */
static int sun_probe_enabled(void)
{ return td5_rt_opt_sun_probe(); }   /* [round UA] SUN & SKY row, live (env TD5RE_SUN_PROBE still wins) */

/* [CAR SUN 2026-08-03] Sunlit-car brighten gain (car bodywork *= 1+gain in
 * ApplyFogAndAlphaTest). 2026-08-04: default ON in DEV (0.35) so the car reads
 * brighter under open sun — the RT sun-shadow mult composite still darkens the
 * shadowed panels afterward, so the sunlit side pops. RELEASE defaults OFF (0)
 * until the look is signed off; TD5RE_RT_CAR_SUN overrides either way. */
static float td5_render_car_sun_gain(void)
{
    static float v = -1.0f;
    if (v < 0.0f) {
        const char *e = getenv("TD5RE_RT_CAR_SUN");
#ifdef TD5RE_RELEASE
        v = (e && e[0]) ? (float)atof(e) : 0.0f;
#else
        v = (e && e[0]) ? (float)atof(e) : 0.0f;    /* filter dropped; sun-aligned base lighting instead */
#endif
        if (v < 0.0f) v = 0.0f;
        if (v > 4.0f) v = 4.0f;
    }
    return v;
}

/* [RT2 P1] Unified scene-sun derivation shared by the shadow and SSR passes.
 * Fills sun[3] (unit, POSITION space +Y down, toward the sun) and *out_dom (the
 * directional-dominance strength scale, 0..1). Returns the class:
 *   0 = no sun (tunnel / below horizon)  -> caller returns
 *   TD5_SKY_SUNNY(1)    = crisp shadows
 *   TD5_SKY_OVERCAST(2) = soft shadows (caller widens the cone + caps strength)
 * The zone-table sun is the base (strongest directional slot, Y-flipped). In
 * HIGH with the probe on, a SUNNY image swaps in the image sun (which is already
 * position-space — no extra flip), and an OVERCAST image keeps the zone sun but
 * is flagged so the caller softens it. NIGHT / probe-off / LOW keep the zone
 * sun verbatim (LOW is thus byte-identical). */
/* [SUN TEST 2026-08-04] TD5RE_SUN_ELEVATE (0..1): blend the scene sun toward
 * straight overhead (+Y-down zenith = (0,-1,0)) so a test can raise the sun and
 * check it lights the whole car top. 0 = untouched. Applied to every valid-sun
 * output so shadows / glint / reflection / brighten all move together. */
static void sun_elevate(float sun[3])
{
    static float e = -1.0f;
    if (e < 0.0f) {
        const char *s = getenv("TD5RE_SUN_ELEVATE");
        e = (s && s[0]) ? (float)atof(s) : 0.0f;
        if (e < 0.0f) e = 0.0f;
        if (e > 1.0f) e = 1.0f;
    }
    if (e <= 0.0f) return;
    sun[0] *= (1.0f - e);
    sun[1]  = sun[1] * (1.0f - e) + (-1.0f) * e;   /* up = -Y */
    sun[2] *= (1.0f - e);
    float m = sqrtf(sun[0]*sun[0] + sun[1]*sun[1] + sun[2]*sun[2]);
    if (m > 1e-6f) { sun[0] /= m; sun[1] /= m; sun[2] /= m; }
}

static int td5_render_scene_sun(float sun[3], float *out_dom)
{
    float best_mag2 = 0.0f, zsun[3] = { 0.0f, 0.0f, 0.0f };
    for (int s = 0; s < 3; s++) {
        if (!s_tl_contrib[s].enabled) continue;
        const float *v = s_tl_contrib[s].vec_world;
        float m2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (m2 > best_mag2) { best_mag2 = m2; zsun[0] = v[0]; zsun[1] = v[1]; zsun[2] = v[2]; }
    }
    int   zone_valid = 0;
    float zone_dom = 0.0f;
    if (best_mag2 > 1.0f) {
        float mag = sqrtf(best_mag2);
        zsun[0] /= mag; zsun[1] /= mag; zsun[2] /= mag;
        zsun[1] = -zsun[1];                       /* zone Y-flip -> position space */
        if (zsun[1] < -0.05f) {
            zone_valid = 1;
            float dir_lum = mag * 0.25f;
            float amb     = s_ambient_intensity > 0.0f ? s_ambient_intensity : 1.0f;
            zone_dom = dir_lum / (dir_lum + amb);
        }
    }

    if (td5_rt_active() && sun_probe_enabled()) {
        float pdir[3], prgb[3];
        int cls = td5_render_sky_sun(pdir, prgb);
        if (cls == TD5_SKY_SUNNY && pdir[1] < -0.05f) {
            sun[0] = pdir[0]; sun[1] = pdir[1]; sun[2] = pdir[2];
            /* image sun is authoritative -> crisp; keep the zone's dominance if
             * strong, else a healthy default so a weak-zone sunny track still
             * grounds objects. */
            *out_dom = zone_valid ? (zone_dom > 0.75f ? zone_dom : 0.75f) : 0.9f;
            sun_elevate(sun);
            return TD5_SKY_SUNNY;
        }
        if (cls == TD5_SKY_OVERCAST && zone_valid) {
            sun[0] = zsun[0]; sun[1] = zsun[1]; sun[2] = zsun[2];
            *out_dom = zone_dom;
            sun_elevate(sun);
            return TD5_SKY_OVERCAST;
        }
        /* NIGHT or unresolved -> fall through to the zone sun. */
    }

    if (zone_valid) {
        sun[0] = zsun[0]; sun[1] = zsun[1]; sun[2] = zsun[2];
        *out_dom = zone_dom;
        sun_elevate(sun);
        return TD5_SKY_SUNNY;
    }
    return 0;
}

/* [round UE 2026-11-08] Mariano (UC decision b): "shadows follow the visible sun
 * without RT". The sun disc is drawn at s_sky_sun_dir on EVERY lighting level, and
 * RT already casts from that direction (the probe branch above), but with RT off the
 * light2 sun-shadow pass cast from the strongest per-zone light, so on a sunny track
 * the shadows pointed away from the sun on screen (Blue Ridge, Switzerland: the
 * round-UC table moved the disc further from the zone light). On a sky that draws a
 * sun (td5_render_sky_sun SUNNY, above the horizon) the shadow pass now takes that
 * direction. Only the DIRECTION moves: the class and the zone dominance (shadow
 * strength) stay those of the zone light, so a track with no zone sun (tunnel,
 * night) still casts nothing, and vertex / car lighting keep td5_render_scene_sun
 * (the original zone table). TD5RE_SUN_SKY_SHADOWS=0 = the old zone direction. */
static int sun_sky_shadows_enabled(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_SUN_SKY_SHADOWS", 1, 0, 1);
    return v;
}

static int td5_render_shadow_sun(float sun[3], float *out_dom)
{
    int cls = td5_render_scene_sun(sun, out_dom);
    int moved = 0;
    float zone[3] = { sun[0], sun[1], sun[2] };
    if (!td5_rt_active() && cls == TD5_SKY_SUNNY && sun_sky_shadows_enabled()) {
        float pdir[3];
        if (td5_render_sky_sun(pdir, NULL) == TD5_SKY_SUNNY && pdir[1] < -0.05f) {
            sun[0] = pdir[0]; sun[1] = pdir[1]; sun[2] = pdir[2];
            sun_elevate(sun);
            moved = 1;
        }
    }
    {   /* one line per race (the scene sun is fixed for a race): what the shadows use */
        static uint32_t s_logged_race = 0xFFFFFFFFu;
        const uint32_t race = (uint32_t)g_td5.track_index * 2u + (uint32_t)g_td5.reverse_direction;
        if (race != s_logged_race) {
            s_logged_race = race;
            TD5_LOG_I(LOG_TAG, "shadow sun: track=%d rt=%d cls=%d zone=(%.3f,%.3f,%.3f) shadow=(%.3f,%.3f,%.3f) "
                      "from=%s dom=%.3f",
                      g_td5.track_index, td5_rt_active(), cls, zone[0], zone[1], zone[2],
                      sun[0], sun[1], sun[2], moved ? "sky" : (td5_rt_active() ? "rt" : "zone"),
                      (double)*out_dom);
        }
    }
    return cls;
}

/* Test hook for selftest row ue-shadow-sun: the direction the shadow pass casts
 * from this frame (+Y down) and the sky sun the disc is drawn at. Returns the
 * shadow class (0 = none). */
int td5_render_shadow_sun_query(float shadow[3], float sky[3], int *sky_cls)
{
    float dom = 0.0f;
    int c = td5_render_shadow_sun(shadow, &dom);
    int k = td5_render_sky_sun(sky, NULL);
    if (sky_cls) *sky_cls = k;
    return c;
}

/* [RT2 P1] Overcast softening knobs (HIGH-only; RT shadow shader reads params2.w
 * for the cone widen, and the game caps strength here). */
static float sun_overcast_cone(void)
{ static float v = -1; if (v < 0) { const char *e = getenv("TD5RE_SUN_OVERCAST_CONE"); v = (e && e[0]) ? (float)atof(e) : 5.0f; if (v < 1.0f) v = 1.0f; } return v; }
static float sun_overcast_strength(void)
{ static float v = -1; if (v < 0) { const char *e = getenv("TD5RE_SUN_OVERCAST_STRENGTH"); v = (e && e[0]) ? (float)atof(e) : 0.5f; } return v; }

/* [round VB] last roof-probe state per pane, for td5_render_shadow_enclosure_query */
/* [round I IB3 item 5] bumped by td5_render_race_state_reset at every race init: per-race render smoothing (the roof
 * probe's fade) starts over instead of ramping from the last race's value */
static int s_render_race_gen;
static float s_encl_q_frac[TD5_MAX_VIEWPORTS], s_encl_q_fade[TD5_MAX_VIEWPORTS];
static float s_encl_q_strength[TD5_MAX_VIEWPORTS];
static int   s_encl_q_valid[TD5_MAX_VIEWPORTS];
static int   shadow_enclosure_enabled(void);
static int   shadow_encl_log(void);
static int shadow_encl_rt(void)   /* [round VB2] the probe also fades the RT sun shadows */
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_SHADOW_ENCL_RT", 1, 0, 1);
    return v;
}
static float shadow_encl_fraction(float *t_up, float *t_sun);
static float s_encl_sun[3];                         /* defined with the probe (SECTION shadow enclosure probe) */
static int   s_encl_sun_valid;
static __thread uint64_t s_encl_us, s_encl_calls;   /* TD5RE_SHADOW_ENCL_LOG=1: probe CPU time */

int td5_render_shadow_enclosure_query(int vp, float *frac, float *fade, float *strength)
{
    if (vp < 0 || vp >= TD5_MAX_VIEWPORTS || !s_encl_q_valid[vp]) return 0;
    if (frac) *frac = s_encl_q_frac[vp];
    if (fade) *fade = s_encl_q_fade[vp];
    if (strength) *strength = s_encl_q_strength[vp];
    return 1;
}

void td5_render_apply_shadow_pass(int vp, int vp_x, int vp_y)
{
    if (!td5_light2_active() || !td5_light2_sun_shadows()) return;

    float sun[3] = { 0.0f, 0.0f, 0.0f }, dom = 0.0f;
    int sky_cls = td5_render_shadow_sun(sun, &dom);   /* [round UE] sky sun with RT off */
    /* [round VB] the roof probe's sun rays, for the NEXT walk: the shadow sun is +Y-down, the
     * walk's render-float world is +Y-up (as the RT path flips it below). */
    if (sky_cls && !td5_rt_active()) {
        const float m = sqrtf(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
        if (m > 1e-6f) {
            s_encl_sun[0] = sun[0] / m; s_encl_sun[1] = -sun[1] / m; s_encl_sun[2] = sun[2] / m;
            s_encl_sun_valid = 1;
        }
    }
    /* [ROAD-CAST SHADOW FIX 2026-08-03] The unified scene sun (td5_render_scene_sun)
     * is derived in the game's +Y-DOWN world/zone convention (sun.y < 0 = above the
     * horizon). The RT shadow pass, however, casts rays in the DEPTH-RECONSTRUCTED
     * world space (rt_world_from_depth), which is +Y-UP (verified in-race: the chase
     * camera sits at a LARGER y than the car it looks down on, and world.y readouts
     * put the road at ~5870 with buildings ABOVE at larger y). With the raw sun the
     * ray heads BELOW the horizon, into the ground, so it never reaches the sky or
     * any occluder and the road is never shadowed (the long-standing "objects don't
     * cast onto the road" bug). Flip Y into the reconstruction frame for the RT ray
     * cast only; the LOW screen-space shadow shader keeps the untouched sun. */
    if (td5_rt_active()) sun[1] = -sun[1];
    /* [shadow diag] One-shot: capture exactly why (or whether) sun shadows run —
     * sky classification, sun direction (a near-vertical Y => overhead sun =>
     * shadows collapse under objects), dominance and resulting strength.
     * TD5RE_RT_DIAG=1. */
    {
        static int s_sd_logged = 0;
        if (!s_sd_logged && getenv("TD5RE_RT_DIAG")) {
            s_sd_logged = 1;
            TD5_LOG_I(LOG_TAG,
                "[shadowdiag] rt_active=%d light2=%d sun_shadows=%d sky_cls=%d "
                "sun=(%.3f,%.3f,%.3f) dom=%.3f strength_raw=%.3f",
                td5_rt_active(), td5_light2_active(), td5_light2_sun_shadows(),
                sky_cls, sun[0], sun[1], sun[2], dom,
                ((float)td5_light2_shadow_strength() / 100.0f) * dom);
        }
    }
    /* [OVERCAST CONTACT SHADOW 2026-09-12] On tracks with no directional sun
     * (Scotland/DefaultTrack 1 classifies sky_cls=0 — the zone table has no valid
     * sun and the probe reads NIGHT/unresolved) the sun-shadow pass bails here and
     * a car casts NO ground shadow at HIGH; the LOW/MEDIUM colour-buffer contact
     * blob is discarded by the RT deferred composite. Synthesize a ZENITH sun
     * (straight up, reconstruction frame +Y up) with a wide cone and a SHORT
     * shadow-ray throw so the proven road-casting shadow pass (rgen_shadow) darkens
     * the road under and around the car into a soft contact shadow — written into
     * the RT sunvis MULT buffer, which survives the composite (unlike the colour
     * blob). The short TMax means only occluders close overhead (the car) cast, so
     * open road stays bright (no global dimming) and a tunnel ceiling / high bridge
     * does not darken the whole road through this path. SUNNY and real OVERCAST
     * (which already cast a directional soft shadow) are untouched, so those stay
     * byte-identical. TD5RE_RT_CONTACT_SHADOW: 0=off, 1=diffuse/no-sun (default),
     * 2=force every sky (testing). RT/HIGH only, so LOW stays byte-identical. */
    static int   s_cs_mode = -1;
    static float s_cs_str = -1.0f, s_cs_cone = -1.0f, s_cs_dist = -1.0f;
    if (s_cs_mode < 0) {
        const char *e;
        s_cs_mode = ((e = getenv("TD5RE_RT_CONTACT_SHADOW"))   && e[0]) ? atoi(e)        : 1;
        s_cs_str  = ((e = getenv("TD5RE_RT_CONTACT_STRENGTH")) && e[0]) ? (float)atof(e) : 0.40f;
        s_cs_cone = ((e = getenv("TD5RE_RT_CONTACT_CONE"))     && e[0]) ? (float)atof(e) : 40.0f;
        s_cs_dist = ((e = getenv("TD5RE_RT_CONTACT_DIST"))     && e[0]) ? (float)atof(e) : 1500.0f;
        if (s_cs_str  < 0.0f) s_cs_str = 0.0f;
        if (s_cs_str  > 1.0f) s_cs_str = 1.0f;
        if (s_cs_cone < 1.0f) s_cs_cone = 1.0f;
        if (s_cs_dist < 1.0f) s_cs_dist = 1.0f;
        TD5_LOG_I(LOG_TAG, "light2: contact-shadow mode=%d str=%.2f cone=%.0f dist=%.0f",
                  s_cs_mode, (double)s_cs_str, (double)s_cs_cone, (double)s_cs_dist);
    }
    int synth_contact = 0;
    if (td5_rt_active() && s_cs_mode &&
        (s_cs_mode >= 2 || !sky_cls)) {
        sun[0] = 0.0f; sun[1] = 1.0f; sun[2] = 0.0f;   /* zenith (reconstruction +Y up) */
        synth_contact = 1;
    }
    if (!sky_cls && !synth_contact) return;      /* no directional light (tunnel) */

    float strength = ((float)td5_light2_shadow_strength() / 100.0f) * dom;
    float cone_scale = 1.0f;                      /* params2.w: 1 = default ~0.7deg */
    if (sky_cls == TD5_SKY_OVERCAST) {
        cone_scale = sun_overcast_cone();         /* wide penumbra */
        float cap = sun_overcast_strength();
        if (strength > cap) strength = cap;       /* soft, low-contrast */
    }
    if (synth_contact) {
        strength   = s_cs_str;                    /* fixed modest darkening (dom-independent) */
        cone_scale = s_cs_cone;                   /* wide soft contact penumbra */
        /* [round G GD item 3] when the CARS are the ray-traced casters (free roam with RT on: no blob),
         * this contact shadow is the car's only grounding. At 0.40 / cone 40 it was a faint smudge and the
         * car looked to float (frames .gd/out/cmp_contact.png); 0.85 / 20 reads like the LOW blob.
         * TD5RE_RT_CAR_CONTACT_STRENGTH (percent, def 85) / TD5RE_RT_CAR_CONTACT_CONE (def 20);
         * 40 / 40 = before. Race tracks (blob, cars not casting) keep the values above. */
        if (td5_rt_car_shadow_traced()) {
            static float s_ccs = -1.0f, s_ccc = -1.0f;
            if (s_ccs < 0.0f) {
                s_ccs = (float)td5_env_int("TD5RE_RT_CAR_CONTACT_STRENGTH", 85, 0, 100) / 100.0f;
                s_ccc = (float)td5_env_int("TD5RE_RT_CAR_CONTACT_CONE", 20, 1, 90);
                TD5_LOG_I(LOG_TAG, "light2: car contact shadow (RT casters) str=%.2f cone=%.0f", (double)s_ccs,
                          (double)s_ccc);
            }
            strength   = s_ccs;
            cone_scale = s_ccc;
        }
    }
    /* [round VB] Roof probe (see SECTION shadow enclosure probe): fade the sun shadows
     * out under a roof, over ~0.2 s, per pane. RT included (round VB2): the ray-traced
     * sun visibility inside a tunnel is MIXED, not dark. rgen_shadow lifts each shadow
     * ray's origin 64+ units along the sun direction, and on a wall that faces away from
     * the sun that pushes the origin through the wall, where nothing is in the TLAS: the
     * ray escapes and reads lit. Which wall triangles leak depends on how each faces the
     * sun, so at RT strength (dom 0.9) the wall breaks into hard lit / dark triangles
     * (Mariano's frame, RT MEDIUM on a 3070; TD5RE_RT_SHADOW_DEBUG=1 shows the right wall
     * of the Honolulu tunnel sun-visible behind a hard diagonal edge, the road and the
     * ceiling blocked). The RT contact shadow (no-sun tracks) is not faded.
     * TD5RE_SHADOW_ENCL_RT=0 = RT unfaded, for A/B. */
    if ((!td5_rt_active() || (!synth_contact && shadow_encl_rt())) && vp >= 0 && vp < TD5_MAX_VIEWPORTS) {
        static float    s_fade[TD5_MAX_VIEWPORTS];
        static uint32_t s_fade_ms[TD5_MAX_VIEWPORTS];
        static int      s_fade_on[TD5_MAX_VIEWPORTS];
        static int      s_fade_gen = -1;
        float te = 1e30f, ta = 1e30f;
        if (s_fade_gen != s_render_race_gen) {   /* [round I IB3 item 5] a new race: snap, do not ramp from the last one */
            memset(s_fade_on, 0, sizeof s_fade_on);
            s_fade_gen = s_render_race_gen;
        }
        const float frac = shadow_enclosure_enabled() ? shadow_encl_fraction(&te, &ta) : -1.0f;
        const float target = frac > 0.0f ? frac : 0.0f;
        const uint32_t now = td5_plat_time_ms();
        const float dt = (float)(uint32_t)(now - s_fade_ms[vp]) * 0.001f;
        /* [round I IB3 item 5] and before GO: the countdown scene stands still, so the anti-pop smoothing (a wall-clock
         * 0.2 s time constant) only made the fade a function of frame timing: v4-tunnel-no-shadow-rt read 0.85 at its
         * countdown capture after the five fc3-pool RT races, 1.00 alone. TD5RE_SHADOW_ENCL_SNAP_PREGO=0 = smooth then too. */
        static int s_snap_prego = -1;
        if (s_snap_prego < 0) s_snap_prego = td5_env_int("TD5RE_SHADOW_ENCL_SNAP_PREGO", 1, 0, 1);
        if (!s_fade_on[vp] || dt > 0.5f || (s_snap_prego && td5_game_is_countdown_active()))
            s_fade[vp] = target;   /* first frame / after a stall / before GO: snap */
        else {
            float k = dt / 0.2f;
            if (k > 1.0f) k = 1.0f;
            s_fade[vp] += (target - s_fade[vp]) * k;
        }
        {   /* one line per change of the covered share, per pane */
            static float s_logged[TD5_MAX_VIEWPORTS] = { -2, -2, -2, -2, -2, -2, -2, -2, -2 };
            if (frac != s_logged[vp]) {
                s_logged[vp] = frac;
                TD5_LOG_I(LOG_TAG, "shadow roof probe: pane %d covered %.2f (eye: roof %.0f, sun blocked at %.0f)",
                          vp, (double)frac, te < 1e29f ? (double)te : -1.0, ta < 1e29f ? (double)ta : -1.0);
            }
        }
        if (shadow_encl_log()) {   /* probe CPU cost, every 600 passes (timer overhead included) */
            static int s_passes = 0;
            if (++s_passes >= 600) {
                TD5_LOG_I(LOG_TAG, "shadow roof probe cost: %.1f us per pass over %d passes (%.0f meshes/pass)",
                          (double)s_encl_us / (double)s_passes, s_passes, (double)s_encl_calls / (double)s_passes);
                s_passes = 0; s_encl_us = 0; s_encl_calls = 0;
            }
        }
        s_fade_on[vp] = 1;
        s_fade_ms[vp] = now;
        strength *= 1.0f - s_fade[vp];
        s_encl_q_frac[vp] = frac;
        s_encl_q_fade[vp] = s_fade[vp];
        s_encl_q_strength[vp] = strength;
        s_encl_q_valid[vp] = 1;
    }
    if (strength <= 0.01f) return;

    /* March tuning (env-overridable for look iteration). */
    static float s_dist = -1.0f, s_thick = -1.0f;
    static int   s_steps = -1;
    if (s_steps < 0) {
        const char *e;
        s_steps = ((e = getenv("TD5RE_SHADOW_STEPS")) && e[0]) ? atoi(e)         : 24;
        /* [round UG] 4500 (was 2500): a low sun throws a house / wall shadow
         * further than 2500, and the march ended it on a hard arc. The shader
         * packs its 24 steps toward the receiver, so near casters keep fine
         * steps (ps_shadow.hlsl). */
        s_dist  = ((e = getenv("TD5RE_SHADOW_DIST"))  && e[0]) ? (float)atof(e)  : 4500.0f;
        s_thick = ((e = getenv("TD5RE_SHADOW_THICK")) && e[0]) ? (float)atof(e)  : 600.0f;
        if (s_steps < 4)  s_steps = 4;
        if (s_steps > 64) s_steps = 64;
        TD5_LOG_I(LOG_TAG, "light2: shadow pass steps=%d dist=%.0f thick=%.0f",
                  s_steps, (double)s_dist, (double)s_thick);
    }

    float basis9[9];
    for (int i = 0; i < 9; i++) basis9[i] = s_camera_basis[i];
    float cam[3] = { s_camera_pos[0], s_camera_pos[1], s_camera_pos[2] };
    float depth_scale = 1.0f / DEPTH_NORMALIZE_INV;   /* 195000 */

    /* [RT2 P6] Range de-hardcode. The 2500-unit s_dist is a LOW screen-space
     * MARCH horizon (ps_shadow.hlsl walks the depth buffer that far). RT sun
     * shadows are view-independent ray casts toward the (directional) sun and
     * must reach ANY occluder — a bridge 20k units ahead should shadow. So in
     * HIGH lift the shadow-ray TMax (sh_sun.w) to effectively infinite; LOW
     * keeps s_dist byte-identical. Knob TD5RE_RT_SHADOW_DIST (default 1e7). */
    float shadow_dist = s_dist;
    if (td5_rt_active()) {
        static float s_rt_shadow_dist = -1.0f;
        if (s_rt_shadow_dist < 0.0f) {
            const char *e = getenv("TD5RE_RT_SHADOW_DIST");
            s_rt_shadow_dist = (e && e[0]) ? (float)atof(e) : 1.0e7f;
            if (s_rt_shadow_dist < s_dist) s_rt_shadow_dist = s_dist;
        }
        shadow_dist = s_rt_shadow_dist;
    }
    /* [OVERCAST CONTACT SHADOW] Short vertical throw: only occluders close overhead
     * (the car) cast, so open road / tunnel ceilings / high bridges do not darken. */
    if (synth_contact) shadow_dist = s_cs_dist;

    td5_plat_render_apply_shadow(cam, basis9,
                                 s_focal_length, s_center_x, s_center_y,
                                 (float)vp_x, (float)vp_y,
                                 depth_scale, NEAR_DEPTH_OFFSET,
                                 sun, strength,
                                 s_steps, shadow_dist, s_thick, 8.0f,
                                 (float)s_viewport_width, (float)s_viewport_height,
                                 cone_scale);
}

/* [RT2 P4] Sky-visibility GI: ray-traced ambient occlusion toward the sky makes
 * outdoor areas bright and covered areas (under bridges/tunnels/canyons) dark —
 * from actual geometry. HIGH-only (td5_rt_active). Multiplicative composite runs
 * immediately after the sun-shadow composite. Knobs TD5RE_RT_GI_RAYS(4)/_DIST
 * (6000)/_FLOOR(0.45); TD5RE_RT_GI=0 disables. */
void td5_render_apply_gi_pass(int vp_x, int vp_y)
{
    static int   s_gi_on = -1, s_gi_rays = -1;
    static float s_gi_dist = -1.0f, s_gi_floor = -1.0f;
    float basis9[9], cam[3], depth_scale;
    int i;
    if (!td5_rt_active()) return;                 /* HIGH-only; no LOW fallback */
    if (s_gi_on < 0) {
        const char *e;
        /* [2026-08-03] Default OFF: with flat-base world albedo the sky-vis AO
         * multiplied most of the track down toward the 0.45 floor (only open-sky
         * spots stayed bright) — read as unwanted global dimming. TD5RE_RT_GI=1
         * re-enables (tune TD5RE_RT_GI_FLOOR up / _DIST down if used). */
        s_gi_on    = 1;   /* [round UA] live: td5_rt_opt_gi_on() below */
        s_gi_rays  = 1;
        s_gi_dist  = ((e = getenv("TD5RE_RT_GI_DIST"))  && e[0]) ? (float)atof(e) : 6000.0f;
        s_gi_floor = ((e = getenv("TD5RE_RT_GI_FLOOR")) && e[0]) ? (float)atof(e) : 0.45f;
        if (s_gi_floor < 0.0f) s_gi_floor = 0.0f;
        if (s_gi_floor > 1.0f) s_gi_floor = 1.0f;
        TD5_LOG_I(LOG_TAG, "light2: GI pass rays=%d dist=%.0f floor=%.2f on=%d",
                  td5_rt_opt_gi_rays(), (double)s_gi_dist, (double)s_gi_floor, td5_rt_opt_gi_on());
    }
    /* [round UA] GLOBAL ILLUM. row, live (was latched = restart-only). */
    if (!td5_rt_opt_gi_on()) return;
    s_gi_rays = td5_rt_opt_gi_rays();
    for (i = 0; i < 9; i++) basis9[i] = s_camera_basis[i];
    cam[0] = s_camera_pos[0]; cam[1] = s_camera_pos[1]; cam[2] = s_camera_pos[2];
    depth_scale = 1.0f / DEPTH_NORMALIZE_INV;
    td5_plat_render_apply_gi(cam, basis9,
                             s_focal_length, s_center_x, s_center_y,
                             (float)vp_x, (float)vp_y,
                             depth_scale, NEAR_DEPTH_OFFSET,
                             (float)s_viewport_width, (float)s_viewport_height,
                             s_gi_rays, s_gi_dist, s_gi_floor);
}

/* [LIGHT2 P3] Screen-space reflections for the CURRENT viewport. Reflective
 * materials (car paint, glass — per-id reflectivity from td5_material) mirror
 * the already lit + shadowed scene; up-facing road pixels gain reflectivity
 * in non-clear weather ("wet roads"). Call AFTER td5_render_apply_light_pass.
 * March tuning env knobs (dev): TD5RE_SSR_STEPS / _DIST / _THICK / _INTENSITY. */
void td5_render_apply_ssr_pass(int vp_x, int vp_y)
{
    if (!td5_light2_active() || !td5_light2_reflections()) return;
    /* [round UA] LIGHTING OPTIONS > REFLECTIONS OFF gates only the RT pass in
     * HIGH (it used to clear the shared SSR toggle and never restore it). */
    if (td5_rt_active() && !td5_rt_opt_reflections()) return;

    /* Per-material base reflectivity LUT (ids 0..7; beyond COUNT = 0). */
    float refl8[8];
    for (int i = 0; i < 8; i++)
        refl8[i] = (i < TD5_MAT_COUNT) ? td5_material_params(i)->reflectivity : 0.0f;
    refl8[TD5_MAT_NONE] = 0.0f;   /* sentinel never reflects */

    /* Wet roads: non-clear weather adds a reflection boost.
     * [RT-NIGHT 2026-08-10] SELECTIVITY + STRENGTH rework. Previously HIGH RT
     * applied 0.35 to EVERY up-facing DEFAULT pixel (matid==1) -> the whole
     * ground (road, grass, dirt, terrain) mirrored, which looked wrong. In HIGH
     * the boost is now (a) tiny (very faint damp sheen, Fresnel-weighted) and
     * (b) gated in the shader on the WETROAD matid, which only road/pavement
     * pages classify into (td5_material.c) -- grass/dirt/terrain stay matte.
     * LOW (screen-space ps_ssr.hlsl, still keyed on DEFAULT) keeps the historic
     * 0.35 so the LOW look is byte-identical (that IS "low quality"). */
    /* HIGH strength is a tuning knob (default very-faint 0.06); LOW keeps 0.35. */
    static float s_wet_hi = -1.0f;
    if (s_wet_hi < 0.0f) {
        const char *e = getenv("TD5RE_RT_WETROAD_STRENGTH");
        s_wet_hi = (e && e[0]) ? (float)atof(e) : 0.06f;
        if (s_wet_hi < 0.0f) s_wet_hi = 0.0f;
        if (s_wet_hi > 1.0f) s_wet_hi = 1.0f;
    }
    float wet = (td5_light2_wet_roads() && td5_weather_roads_wet())   /* [round F FB item 5] the one flag */
              ? (td5_rt_active() ? s_wet_hi : 0.35f) : 0.0f;

    static float s_dist = -1.0f, s_thick = -1.0f, s_intensity = -1.0f;
    static int   s_steps = -1;
    if (s_steps < 0) {
        const char *e;
        s_steps     = ((e = getenv("TD5RE_SSR_STEPS"))     && e[0]) ? atoi(e)        : 24;
        s_dist      = ((e = getenv("TD5RE_SSR_DIST"))      && e[0]) ? (float)atof(e) : 4000.0f;
        s_thick     = ((e = getenv("TD5RE_SSR_THICK"))     && e[0]) ? (float)atof(e) : 500.0f;
        s_intensity = ((e = getenv("TD5RE_SSR_INTENSITY")) && e[0]) ? (float)atof(e) : 0.8f;
        if (s_steps < 4)  s_steps = 4;
        if (s_steps > 64) s_steps = 64;
        TD5_LOG_I(LOG_TAG, "light2: SSR pass steps=%d dist=%.0f thick=%.0f intensity=%.2f",
                  s_steps, (double)s_dist, (double)s_thick, (double)s_intensity);
    }

    float basis9[9];
    for (int i = 0; i < 9; i++) basis9[i] = s_camera_basis[i];
    float cam[3] = { s_camera_pos[0], s_camera_pos[1], s_camera_pos[2] };
    float depth_scale = 1.0f / DEPTH_NORMALIZE_INV;   /* 195000 */

    /* [RT2 P6] Range de-hardcode. s_dist (TD5RE_SSR_DIST, 4000) is the LOW
     * screen-space MARCH horizon — it stays 4000 in LOW (that IS "low quality"
     * now). The RT reflection ray (sr_params.y TMax, rt_pipeline.hlsl:325) is
     * view-independent and should reach beyond the far plane, so in HIGH lift
     * it to TD5RE_RT_REFL_DIST (default 50000 = unlimited in practice). Ray
     * count stays 1 (the precision lever is Phase 8's half-res dispatch). */
    float refl_dist = s_dist;
    if (td5_rt_active()) {
        /* [round UA] REFLECTION RANGE row, live (was latched = restart-only). */
        float rd = td5_rt_opt_refl_dist();
        refl_dist = (rd < s_dist) ? s_dist : rd;
    }

    /* [P3] Scene sun dir for the RT reflection's sun shadow ray -- SAME unified
     * derivation as the shadow pass (probe sun in HIGH+SUNNY, else zone sun);
     * disabled when there's no sun (tunnel) or it's below the horizon. */
    float sun[3] = { 0.0f, 0.0f, 0.0f };
    int sun_shadow = 0;
    if (td5_light2_sun_shadows()) {
        float dom = 0.0f;
        if (td5_render_scene_sun(sun, &dom) != 0) sun_shadow = 1;
        /* [ROAD-CAST SHADOW FIX 2026-08-03] Match the shadow pass: the RT reflection
         * sun shadow ray casts in +Y-UP reconstruction space, but the unified sun is
         * +Y-DOWN. Flip Y so reflected surfaces receive correctly-oriented sun
         * shadows too (see td5_render_apply_shadow_pass for the full rationale). */
        if (sun_shadow && td5_rt_active()) sun[1] = -sun[1];
    }

    td5_plat_render_apply_ssr(cam, basis9,
                              s_focal_length, s_center_x, s_center_y,
                              (float)vp_x, (float)vp_y,
                              depth_scale, NEAR_DEPTH_OFFSET,
                              refl8, wet, s_intensity,
                              s_steps, refl_dist, s_thick,
                              (float)s_viewport_width, (float)s_viewport_height,
                              sun, sun_shadow);
}

/* [LIGHT2 P0] Per-frame gate for the G-buffer feed. Call once per rendered
 * race frame BEFORE the world pass (alongside td5_light_begin_frame): enables
 * + clears the wrapper's normal+material target when Mode>=1, so z-writing
 * opaque draws (which carry packed world normals + material ids in COLOR1)
 * populate it and the deferred light pass gets proper N.L. Mode 0 keeps it
 * off — classic behavior. */
void td5_render_lighting2_frame_begin(void)
{
    static int s_logged = 0;
    /* [PERF 2026-09-27] The G-buffer (a second RGBA8 target written by every
     * opaque draw + a full clear per frame) is only READ by the RT/DXR lighting
     * stack (d3d12_priv_scene_inputs) and by the car-sun N.L brighten (gain 0 by
     * default); the deferred light pass uses a zero placeholder. On GPUs without
     * DXR (e.g. Intel Iris Xe) or at LIGHTING QUALITY LOW it was pure cost, so
     * only enable it when a consumer is live. TD5RE_GBUFFER_ALWAYS=1 restores
     * the old always-on behaviour. */
    static int s_gb_always = -1;
    if (s_gb_always < 0) s_gb_always = td5_env_int("TD5RE_GBUFFER_ALWAYS", 0, 0, 1);
    /* [round UG] The RT-off screen-space sun-shadow march (ps_shadow) is a
     * consumer too: it only lets real geometry (G-buffer matid > 0) cast and
     * skips sun-facing-away receivers. Without the G-buffer it drew nothing.
     * TD5RE_SHADOW_GBUF=0 = the old gate (pass inert, for A/B). */
    static int s_gb_shadow = -1;
    if (s_gb_shadow < 0) s_gb_shadow = td5_env_int("TD5RE_SHADOW_GBUF", 1, 0, 1);
    int ss_shadow = s_gb_shadow && !td5_rt_active() && td5_light2_sun_shadows();
    int on = (td5_light2_active() &&
              (s_gb_always || td5_rt_active() || ss_shadow ||
               td5_render_car_sun_gain() > 0.0f)) ? 1 : 0;
    td5_plat_render_set_gbuffer(on);
    /* [CAR SUN 2026-08-04] Publish this frame's scene sun (+Y-down, UN-flipped —
     * matches the packed COLOR1 normal) so the directional car brighten in
     * ps_modulate*_g can do N.L. Zero when there's no sun (tunnel/night) => the car
     * sits at base colour there instead of a flat all-over lift. */
    {
        float sun[3] = { 0.0f, 0.0f, 0.0f }, dom = 0.0f;
        if (!on || td5_render_scene_sun(sun, &dom) == 0) { sun[0] = sun[1] = sun[2] = 0.0f; }
        td5_plat_render_set_car_sun_dir(sun);
    }
    if (!s_logged) {
        s_logged = 1;
        TD5_LOG_I(LOG_TAG, "light2: frame gate first run, mode=%d gbuffer=%d",
                  td5_light2_mode(), on);
    }
}

/* [AUTO LIGHTS] Verdict: is the environment around actor SLOT poorly lit (so
 * that car's headlights should auto-enable)? Three independent triggers, OR'd
 * together:
 *   1. weather_dark — RAIN only, AND only when the sky is not bright daylight.
 *      Not "any non-clear": TD5's SNOW render path is gated off (a cut feature),
 *      so snow tracks (e.g. Bern) LOOK like bright sunny days -- forcing their
 *      headlights on all race, over the sunlit stretches too, is wrong. Snow
 *      therefore falls through to the sky/zone terms. Rain likewise only forces
 *      dark on a non-daylight sky (luma < s_auto_day_thr): a bright-sky daytime
 *      shower (Paris, whose converted LEVELINF reads weather_type=rain yet its
 *      sky renders at luma ~163) keeps its lights OFF; a genuinely dark/dusk
 *      rainy track has a low sky luma and still gets lights. Track-wide (weather
 *      and sky are the same for every car), so this term doesn't vary by slot.
 *   2. zone_dark    — THIS SLOT's own per-zone scene luminance (ambient +
 *                     scaled directional/"sun" budget) is below s_auto_zone_thr.
 *                     This is the DYNAMIC, within-track, PER-CAR trigger: a
 *                     tunnel drops the sun budget to ~0 so scene_luma falls
 *                     below thr, an open sunlit stretch climbs back above it
 *                     (Bern tunnels vs sun). Hysteresis (s_auto_hyst) is
 *                     latched independently per slot so it stops strobing at
 *                     zone edges WITHOUT one player's zone masking another's
 *                     (split-screen: each car's headlights follow only its own
 *                     position, never a sibling viewport's).
 *   3. sky_dark     — the track's average sky luminance is below s_auto_sky_thr.
 *                     This is the STATIC, whole-track trigger for night/dusk
 *                     tracks (e.g. Moscow) whose zone lighting reads medium but
 *                     whose sky is dark; headlights then stay on all race.
 *                     Track-wide, doesn't vary by slot.
 * The manual [Lighting] DarkMode also forces it (folded in by the caller). Env
 * knobs: TD5RE_LIGHT_AUTO_ZONE (alias TD5RE_LIGHT_AUTO_AMBIENT), _AUTO_SKY,
 * _AUTO_HYST, TD5RE_LIGHT_AUTO_LOG. */
int td5_render_env_is_dark_for_slot(int slot)
{
    if (!s_auto_knobs_read) {
        s_auto_knobs_read = 1;
        const char *e = getenv("TD5RE_LIGHT_AUTO_AMBIENT");   /* legacy alias */
        if (e && e[0]) { int v = atoi(e); if (v >= 0 && v <= 512) s_auto_zone_thr = v; }
        const char *ez = getenv("TD5RE_LIGHT_AUTO_ZONE");
        if (ez && ez[0]) { int v = atoi(ez); if (v >= 0 && v <= 512) s_auto_zone_thr = v; }
        const char *es = getenv("TD5RE_LIGHT_AUTO_SKY");
        if (es && es[0]) { int v = atoi(es); if (v >= 0 && v <= 255) s_auto_sky_thr = v; }
        const char *eh = getenv("TD5RE_LIGHT_AUTO_HYST");
        if (eh && eh[0]) { int v = atoi(eh); if (v >= 0 && v <= 128) s_auto_hyst = v; }
        const char *ed = getenv("TD5RE_LIGHT_AUTO_DAY");
        if (ed && ed[0]) { int v = atoi(ed); if (v >= 0 && v <= 255) s_auto_day_thr = v; }
    }
    env_probe_init_once();
    int idx = (slot >= 0 && slot < TD5_ACTOR_MAX_TOTAL_SLOTS) ? slot : 0;

    /* Per-track sky baseline (-1 = no sky loaded / unknown -> term disabled). */
    float sky_luma = td5_render_sky_luma();

    /* [DAYTIME WEATHER VETO] RAIN forces "dark" ONLY when the sky is not clearly
     * daylight. A bright sky (luma >= s_auto_day_thr) means it is daytime, so a
     * rain flag must NOT switch headlights on (Paris: bright sky ~163 yet its
     * LEVELINF weather_type reads rain). Snow is already excluded (invisible in
     * TD5 -> reads as bright daylight); genuinely dark/dusk rainy tracks have a
     * sky below the day threshold and keep their weather-forced lights. */
    int sky_bright = (sky_luma >= 0.0f) && (sky_luma >= (float)s_auto_day_thr);
    int weather_dark = (g_td5.weather == TD5_WEATHER_RAIN) && !sky_bright;

    /* Per-zone scene luminance = ambient + scaled directional (sun) budget,
     * for THIS SLOT (captured in the per-actor render pass, see the "[AUTO
     * LIGHTS] Capture" comment in td5_render_actors_for_view). */
    float scene_luma = s_env_ambient[idx] + AUTO_DIRECT_SCALE * s_env_direct[idx];

    /* Hysteresis on the dynamic zone term, latched independently per slot:
     * once ON, require scene_luma to climb thr+hyst before flipping OFF; once
     * OFF, require it to drop below thr. */
    if (s_env_zone_dark[idx]) {
        if (scene_luma >= (float)(s_auto_zone_thr + s_auto_hyst)) s_env_zone_dark[idx] = 0;
    } else {
        if (scene_luma <  (float)s_auto_zone_thr)                 s_env_zone_dark[idx] = 1;
    }

    /* sky_luma fetched above (needed for the daytime weather veto). */
    int sky_dark = (sky_luma >= 0.0f) && (sky_luma < (float)s_auto_sky_thr);

    int dark = weather_dark || s_env_zone_dark[idx] || sky_dark;

    static int s_log = 0;
    if (getenv("TD5RE_LIGHT_AUTO_LOG") && (s_log++ % 120) == 0) {
        TD5_LOG_I(LOG_TAG, "auto-lights[slot=%d]: amb=%.0f direct=%.0f scene=%.0f (zone_thr=%d hyst=%d) "
                  "sky=%.0f (sky_thr=%d day_thr=%d bright=%d) weather=%d zone_dark=%d sky_dark=%d -> dark=%d",
                  idx, (double)s_env_ambient[idx], (double)s_env_direct[idx], (double)scene_luma,
                  s_auto_zone_thr, s_auto_hyst, (double)sky_luma, s_auto_sky_thr, s_auto_day_thr, sky_bright,
                  weather_dark, s_env_zone_dark[idx], sky_dark, dark);
    }
    return dark;
}

/* Install the model->world basis for the next compute_vertex_lighting call.
 * origin = mesh world origin (world units); rot9 = body->world rotation (9
 * floats row-major) or NULL for identity (track geometry already in world-offset
 * space). Per-pane (g_rs) so concurrent threaded panes don't race. */
void td5_render_set_light_basis(const float origin[3], const float *rot9)
{
    s_light_basis_origin[0] = origin[0];
    s_light_basis_origin[1] = origin[1];
    s_light_basis_origin[2] = origin[2];
    if (rot9) {
        for (int i = 0; i < 9; i++) s_light_basis_rot[i] = rot9[i];
        s_light_basis_has_rot = 1;
    } else {
        s_light_basis_has_rot = 0;
    }
}

/* Transform every registered dynamic light into `mesh` model space, keeping
 * only those whose range sphere intersects the mesh bounding sphere. Returns
 * the kept count (0 = no dynamic lighting work for this mesh). */
static int light_build_model_list(const TD5_MeshHeader *mesh,
                                   LightModelPt *out, int max_out)
{
    /* [DEFERRED LIGHTS] The per-vertex point-light bump is superseded by the
     * screen-space deferred light pass (td5_render_apply_light_pass) and is
     * disabled by default. TD5RE_LIGHT_PERVERTEX=1 re-enables the legacy path
     * (note: registry intensity is now 0..1, so it would need rescaling). */
    static int s_pv = -1;
    if (s_pv < 0) { s_pv = td5_env_flag_off("TD5RE_LIGHT_PERVERTEX"); }
    if (!s_pv) return 0;

    int n = 0;
    const TD5_DynLight *lights = td5_light_list(&n);
    if (!lights || n <= 0) return 0;

    float ox = s_light_basis_origin[0];
    float oy = s_light_basis_origin[1];
    float oz = s_light_basis_origin[2];
    const float *R = s_light_basis_has_rot ? &s_light_basis_rot[0] : NULL;

    float bcx = mesh->bounding_center_x;
    float bcy = mesh->bounding_center_y;
    float bcz = mesh->bounding_center_z;
    float br  = mesh->bounding_radius;

    int kept = 0;
    for (int i = 0; i < n && kept < max_out; i++) {
        const TD5_DynLight *L = &lights[i];
        float dx = L->x - ox, dy = L->y - oy, dz = L->z - oz;
        float mx, my, mz;
        if (R) {
            /* world->model = R^T * dpos (R is body->world, row-major): the same
             * column-sum tl_commit_to_render_globals uses for light dirs. */
            mx = dx * R[0] + dy * R[3] + dz * R[6];
            my = dx * R[1] + dy * R[4] + dz * R[7];
            mz = dx * R[2] + dy * R[5] + dz * R[8];
        } else {
            mx = dx; my = dy; mz = dz;
        }
        /* Light-sphere vs mesh bounding-sphere reject (model space). */
        float sdx = mx - bcx, sdy = my - bcy, sdz = mz - bcz;
        float reach = L->range + br;
        if (sdx * sdx + sdy * sdy + sdz * sdz > reach * reach) continue;
        out[kept].x = mx; out[kept].y = my; out[kept].z = mz;
        out[kept].inv_range = (L->range > 0.0f) ? (1.0f / L->range) : 0.0f;
        out[kept].intensity = L->intensity;
        kept++;
    }
    return kept;
}

/* Per-vertex additive luminance from the model-space light list. nx/ny/nz is the
 * (unit) vertex normal; px/py/pz the model-space vertex position. */
static float light_vertex_bump(const LightModelPt *lm, int nlights,
                               float px, float py, float pz,
                               float nx, float ny, float nz)
{
    float bump = 0.0f;
    for (int k = 0; k < nlights; k++) {
        float dx = lm[k].x - px, dy = lm[k].y - py, dz = lm[k].z - pz;
        float d2 = dx * dx + dy * dy + dz * dz;
        float d  = sqrtf(d2);
        float t  = 1.0f - d * lm[k].inv_range;   /* linear falloff [0..1] */
        if (t <= 0.0f) continue;
        float ndotl;
        if (d > 1e-3f) {
            float inv = 1.0f / d;
            ndotl = (dx * nx + dy * ny + dz * nz) * inv;
        } else {
            ndotl = 1.0f;
        }
        if (ndotl < 0.0f) ndotl = 0.0f;
        /* Soft wrap: a little fill so surfaces angled away from the lamp still
         * catch the pool (the road and side faces don't all face the light). */
        float lit = ndotl * 0.85f + 0.15f;
        bump += lm[k].intensity * t * lit;
    }
    return bump;
}

void td5_render_compute_vertex_lighting(TD5_MeshHeader *mesh, int slot)
{
    if (!mesh) return;

    int count = mesh->total_vertex_count;
    /* [parallel-build] lighting writes target the pane workspace copy (the
     * blob is read-only in the render path); normals stay blob (read-only).
     * [LIGHT2 P1] TD5_MESH_NORMALS_DERIVED tags a DERIVED flat-normal stream
     * (td5_track_derive_missing_normals): those meshes feed the G-buffer only
     * — their artist-baked vertex lighting is left exactly as loaded.
     * [x64 Stage 2] That tag used to be smuggled in bit 0 of normals_offset,
     * which only worked while the pointer was an integer -- and every reader
     * that did NOT mask it saw a mis-aligned pointer. It now lives in
     * runtime_flags, so the pointer is just a pointer. */
    TD5_MeshVertex *verts   = rs_vtx_rebase(mesh->vertices);
    int norms_derived       = (mesh->runtime_flags & TD5_MESH_NORMALS_DERIVED) != 0;
    TD5_VertexNormal *norms = mesh->normals;
    /* Blob (read-only original) — read the un-modulated baked grey from here so
     * the per-frame zone modulation never compounds on the workspace copy. */
    TD5_MeshVertex *vb = mesh->vertices;
    if (!verts || !norms || count <= 0) return;

    /* Paint tint (TD6 cars). 0/white => the original luminance-index path below
     * (TD5 cars are byte-identical). A real color packs the lit luminance into a
     * full ARGB diffuse so the color-LUT step (alpha==0 path) is bypassed and the
     * grayscale body is multiplied by the chosen hue. */
    uint32_t tint = (slot >= 0 && slot < TD5_ACTOR_MAX_TOTAL_SLOTS) ? s_vehicle_tint[slot] : 0;
    int use_tint = (tint != 0 && tint != 0x00FFFFFFu);
    int tr = (tint >> 16) & 0xFF, tg = (tint >> 8) & 0xFF, tb = tint & 0xFF;

    /*
     * Per-vertex 3-directional diffuse lighting (0x43DDF0):
     *
     *   intensity = dot(normal, light0) + dot(normal, light1) + dot(normal, light2)
     *   intensity = clamp(intensity + ambient, 0x40, 0xFF)
     *   vertex.lighting = intensity  (stored at +0x18, low byte)
     *
     * Light directions: s_light_dirs[0..2] = light0, [3..5] = light1, [6..8] = light2
     * Ambient: s_ambient_intensity
     */
    const float *l0 = &s_light_dirs[0];
    const float *l1 = &s_light_dirs[3];
    const float *l2 = &s_light_dirs[6];

    /* [2026-06-12 task#13] TD6 BAKED per-vertex lighting. The TD6 converter now
     * emits the artist-baked vertex grey as a full ARGB diffuse (alpha=0xFF) for
     * track geometry; preserve it instead of overwriting with our synthetic
     * 3-light guess, so faces shade like the original TD6 'lighting engine'.
     * Track geometry only (slot < 0) — vehicles keep synthetic lighting + paint
     * tint. A/B via TD5RE_TD6_VLIGHT (default on); =0 falls back to synthetic. */
    static int s_td6_vlight = -1;
    if (s_td6_vlight < 0) {
        s_td6_vlight = td5_env_flag_on("TD5RE_TD6_VLIGHT");
    }
    int prelit = (s_td6_vlight && slot < 0);

    /* [RT flat-base dev knob 2026-08-03] TD5RE_RT_FLATBASE=1 (HIGH/RT only):
     * disable the original engine's per-vertex CPU shading on WORLD geometry
     * (track + scenery, slot < 0) -- the 3-directional diffuse + ambient floor
     * + per-area zone colour/ambient that shades every face -- and emit a flat
     * full-bright albedo instead, so the RT shadow / GI / light passes become the
     * SOLE source of shading. Removes the double-darkening (baked face shading
     * multiplied again by the RT shadow) while iterating on RT lighting. The
     * G-buffer normal pack above still runs (RT needs it); cars (slot >= 0) keep
     * their shading.
     *
     * [2026-08-03] Default is now ON under RT: the baked per-area zone shading
     * (the "below-tree / bridge" dimming) double-darkens against the RT shadow/
     * GI and is exactly what RT is meant to replace, so world geometry gets a
     * flat albedo and RT is the sole shader. TD5RE_RT_FLATBASE=0 forces the old
     * baked shading back for A/B. Gated by td5_rt_active() so LOW is untouched. */
    static int s_flat_base = -1;
    if (s_flat_base < 0) s_flat_base = td5_env_int("TD5RE_RT_FLATBASE", 1, 0, 1);
    int flat_base = s_flat_base && slot < 0 && td5_rt_active();
    /* [round H HC item 2] A mesh whose vertex words are an authored ARGB ALBEDO (TD5_MESH_VCOL_ALBEDO: free-roam
     * scenery) keeps that colour under the flat base: on an untextured quad (white page) it is the only colour the
     * surface has. Measured 2026-12-07 (kiosk fascia, Calle 54 x Avenida 13): LOW (207,153,31), MEDIUM (245,244,248),
     * HIGH (197,197,200) -- the flat base wrote TD5_LIGHTING_MAX over the yellow. Luminance-index words (alpha 0) still
     * take the flat full-bright value. TD5RE_RT_VCOL_ALBEDO=0 = the old white (A/B). */
    static int s_vcol_albedo = -1;
    if (s_vcol_albedo < 0) {
        s_vcol_albedo = td5_env_int("TD5RE_RT_VCOL_ALBEDO", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "RT flat base: vertex-colour albedo meshes %s (TD5RE_RT_VCOL_ALBEDO=%d)",
                  s_vcol_albedo ? "keep their colour" : "go full-bright white (old)", s_vcol_albedo);
    }
    int keep_albedo = flat_base && s_vcol_albedo && (mesh->runtime_flags & TD5_MESH_VCOL_ALBEDO) != 0;

    /* [CAR DAMAGE 2026-06-28] Per-vertex damage "scuff": darken the diffuse on
     * struck panels so dents read as scuffed/scorched (a cheap texture-damage
     * look in the software lighting pass). NULL / 0 when no damage or off. */
    const float *dmg_scuff = NULL; int dmg_sc = 0; float scuff_str = 0.0f;
    if (td5_damage_get_scuff(slot, mesh, &dmg_scuff, &dmg_sc))
        scuff_str = td5_damage_scuff_strength();

    /* [DYNAMIC LIGHTS] Build the model-space light list for this mesh once.
     * nlights==0 (and dark off) leaves every branch below byte-identical to the
     * original. The light basis was installed by td5_render_set_light_basis()
     * right before this call (actor pos+rotation, or track origin / identity). */
    light_read_dark_knobs();
    LightModelPt lm[TD5_LIGHT_MAX];
    int nlights = light_build_model_list(mesh, lm, TD5_LIGHT_MAX);
    /* [RT2 P4] In HIGH the sky-visibility GI mask darkens ACTORS under bridges/
     * tunnels from actual geometry (per-pixel, soft edges), so retire the analytic
     * zone dark-mode dimming for cars (slot>=0) — this is the Australia-bridge fix.
     * The synthetic 3-dir diffuse + paint tint + damage scuff all stay; only the
     * dark-mode dim is skipped. Track/scenery (slot<0) keeps its behaviour. LOW is
     * unchanged (td5_rt_active() is false). */
    int dark = s_light_dark_mode && !(slot >= 0 && td5_rt_active());
    int floor_lum = dark ? s_dark_floor : TD5_LIGHTING_MIN;

    /* [LIGHT2 P0] Mode>=1 extras: (a) pack each vertex's WORLD normal into the
     * parallel workspace array so clip_and_submit_polygon can feed the
     * G-buffer; (b) resurrect the authored per-channel zone color that the
     * classic path averaged away (tl_set_contrib/tl_set_depth captured it).
     * Mode 0 leaves pack=NULL and colored=0 — every branch below is then
     * byte-identical to the classic path. */
    int l2mode = td5_light2_active();
    uint32_t *pack = (l2mode && g_rs->vtx_pack && verts == g_rs->vtx_work)
                   ? g_rs->vtx_pack : NULL;
    const float *nR = s_light_basis_has_rot ? &s_light_basis_rot[0] : NULL;
    float ch[3][3], amb_rgb[3];
    int colored = 0;
    if (l2mode) {
        for (int s = 0; s < 3; s++) {
            float cr = s_tl_chroma[s][0], cg = s_tl_chroma[s][1], cb = s_tl_chroma[s][2];
            /* all-zero = never captured (pre-first-zone frame) -> neutral */
            if (cr == 0.0f && cg == 0.0f && cb == 0.0f) { cr = cg = cb = 1.0f; }
            ch[s][0] = cr; ch[s][1] = cg; ch[s][2] = cb;
            if (cr != cg || cg != cb) colored = 1;
        }
        float ar = s_tl_amb_rgb[0], ag = s_tl_amb_rgb[1], ab = s_tl_amb_rgb[2];
        if (ar == 0.0f && ag == 0.0f && ab == 0.0f)
            ar = ag = ab = s_ambient_intensity;
        amb_rgb[0] = ar; amb_rgb[1] = ag; amb_rgb[2] = ab;
        if (ar != ag || ag != ab) colored = 1;
    }

    for (int i = 0; i < count; i++) {
        /* damage darkening factor for this vertex (1.0 = undamaged) */
        float df = 1.0f;
        if (dmg_scuff && i < dmg_sc && dmg_scuff[i] > 0.0f) {
            df = 1.0f - dmg_scuff[i] * scuff_str;
            if (df < 0.0f) df = 0.0f;
        }
        float nx = norms[i].nx;
        float ny = norms[i].ny;
        float nz = norms[i].nz;

        /* [LIGHT2 P0] World-space normal -> packed 8:8:8 (biased) for the
         * G-buffer feed. Rotate model->world with the mesh's body basis (rows
         * of the row-major body->world matrix); identity for track geometry.
         * Low bound 1 keeps the pack nonzero (0 = "no normal" sentinel). Runs
         * for prelit (TD6 baked) vertices too — they still want N.L lights. */
        if (pack) {
            float wnx = nx, wny = ny, wnz = nz;
            if (nR) {
                wnx = nR[0] * nx + nR[1] * ny + nR[2] * nz;
                wny = nR[3] * nx + nR[4] * ny + nR[5] * nz;
                wnz = nR[6] * nx + nR[7] * ny + nR[8] * nz;
            }
            /* [LIGHT2 P1] Zero-length normal = "unknown" (derived streams
             * leave billboard/degenerate corners at zero): keep pack[i] = 0
             * so those pixels stay G-buffer-less instead of getting a bogus
             * mid-grey normal. */
            if (wnx != 0.0f || wny != 0.0f || wnz != 0.0f) {
                /* [Y-CONVENTION] The G-buffer stores normals in POSITION
                 * space (world +Y is DOWN, so "up" = -Y). Authored normals +
                 * the zone light dirs live in the original's Y-FLIPPED
                 * lighting convention (car roofs = +Y, sun dirs = +Y) — the
                 * CPU vertex lighting stays wholly in that convention, but
                 * the GPU passes (N.L vs reconstructed positions, shadow /
                 * SSR ray marching) do geometry in position space, so the Y
                 * must flip here or roads reject overhead light and sun rays
                 * march into the ground. */
                int bx = clampi((int)( wnx * 127.0f) + 128, 1, 255);
                int by = clampi((int)(-wny * 127.0f) + 128, 1, 255);
                int bz = clampi((int)( wnz * 127.0f) + 128, 1, 255);
                pack[i] = ((uint32_t)bx << 16) | ((uint32_t)by << 8) | (uint32_t)bz;
            }
        }

        /* [LIGHT2 P1] Derived flat normals exist ONLY to feed the G-buffer —
         * the mesh keeps its artist-baked vertex lighting exactly as loaded
         * (the original never runtime-lights track geometry, and these meshes
         * were never lit by the port before either). */
        if (norms_derived)
            continue;

        /* [RT flat-base] Flat full-bright albedo -> RT is the only shading.
         * Luminance index 0xFF (alpha 0) maps through the flush colour-LUT to the
         * brightest gray, i.e. the texture at full modulation. */
        if (flat_base) {
            verts[i].lighting = (keep_albedo && (vb[i].lighting & 0xFF000000u) != 0u) ? vb[i].lighting : TD5_LIGHTING_MAX;
            continue;
        }

        if (prelit && (vb[i].lighting & 0xFF000000u) != 0u) {
            uint32_t c = vb[i].lighting;          /* keep the #13 baked TD6 grey... */
            if (df < 0.999f) {                    /* ...but darken where damaged */
                int r = (int)(((c >> 16) & 0xFF) * df);
                int g = (int)(((c >> 8)  & 0xFF) * df);
                int b = (int)(( c        & 0xFF) * df);
                c = (c & 0xFF000000u) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
            /* [DYNAMIC LIGHTS] dark-mode dim + additive headlight bump on the
             * baked ARGB (zero-cost / byte-identical when both are off). */
            if (dark || nlights) {
                int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                if (dark) { r = (int)(r * s_dark_scale); g = (int)(g * s_dark_scale); b = (int)(b * s_dark_scale); }
                if (nlights) {
                    int ib = (int)light_vertex_bump(lm, nlights,
                                 vb[i].pos_x, vb[i].pos_y, vb[i].pos_z, nx, ny, nz);
                    r += ib; g += ib; b += ib;
                }
                if (dark) {
                    if (r < floor_lum) r = floor_lum;
                    if (g < floor_lum) g = floor_lum;
                    if (b < floor_lum) b = floor_lum;
                }
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
                c = (c & 0xFF000000u) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
            verts[i].lighting = c;
            continue;
        }

        /* 3-light diffuse accumulation */
        float dot0 = nx * l0[0] + ny * l0[1] + nz * l0[2];
        float dot1 = nx * l1[0] + ny * l1[1] + nz * l1[2];
        float dot2 = nx * l2[0] + ny * l2[1] + nz * l2[2];
        float intensity = dot0 + dot1 + dot2;

        /* Add ambient, clamp to [0x40, 0xFF] */
        intensity += s_ambient_intensity;
        /* [DYNAMIC LIGHTS] dark-mode dims the ambient+directional base; the
         * additive headlight bump is applied ON TOP (undimmed) so the lit pool
         * stands out in dark areas. Both no-ops when off => byte-identical. */
        if (dark) intensity *= s_dark_scale;
        float bump = 0.0f;
        if (nlights)
            bump = light_vertex_bump(lm, nlights,
                       verts[i].pos_x, verts[i].pos_y, verts[i].pos_z, nx, ny, nz);
        intensity += bump;
        int lum = (int)intensity;
        lum = clampi(lum, floor_lum, TD5_LIGHTING_MAX);

        /* [LIGHT2 P0] Colored zone lighting: the same 3-dot + ambient model,
         * evaluated per channel with the authored zone RGB (chroma ratios +
         * raw ambient RGB). Gray zones give chroma (1,1,1) / equal ambient
         * channels, in which case colored==0 and this path never runs — the
         * classic result is preserved bit-for-bit on uncolored data. */
        if (colored) {
            float fr = dot0 * ch[0][0] + dot1 * ch[1][0] + dot2 * ch[2][0] + amb_rgb[0];
            float fg = dot0 * ch[0][1] + dot1 * ch[1][1] + dot2 * ch[2][1] + amb_rgb[1];
            float fb = dot0 * ch[0][2] + dot1 * ch[1][2] + dot2 * ch[2][2] + amb_rgb[2];
            /* [car look] Vehicles only (slot>=0): desaturate the authored zone
             * colour toward its own average so warm/cool zones don't cast a tint
             * on car bodies. avg == the original's (r+g+b)/3 grey, so sat=0 gives
             * the faithful neutral car; sat=1 keeps full colour. Track (slot<0)
             * is never touched, so environment colour is preserved. */
            if (slot >= 0 && s_car_zone_sat < 0.999f) {
                float y = (fr + fg + fb) * (1.0f / 3.0f);
                fr = y + (fr - y) * s_car_zone_sat;
                fg = y + (fg - y) * s_car_zone_sat;
                fb = y + (fb - y) * s_car_zone_sat;
            }
            if (dark) { fr *= s_dark_scale; fg *= s_dark_scale; fb *= s_dark_scale; }
            fr += bump; fg += bump; fb += bump;
            int ir = clampi((int)fr, floor_lum, TD5_LIGHTING_MAX);
            int ig = clampi((int)fg, floor_lum, TD5_LIGHTING_MAX);
            int ib = clampi((int)fb, floor_lum, TD5_LIGHTING_MAX);
            if (use_tint) {
                ir = ir * tr / 255;
                ig = ig * tg / 255;
                ib = ib * tb / 255;
            }
            if (df < 0.999f) {
                ir = (int)(ir * df);
                ig = (int)(ig * df);
                ib = (int)(ib * df);
            }
            /* alpha 0xFF bypasses the gray color LUT at flush */
            verts[i].lighting = 0xFF000000u | ((uint32_t)ir << 16) |
                                ((uint32_t)ig << 8) | (uint32_t)ib;
            continue;
        }

        if (use_tint) {
            /* Full ARGB = lit-luminance * tint; alpha 0xFF bypasses the color LUT. */
            int lr = (int)((lum * tr) / 255 * df);
            int lg = (int)((lum * tg) / 255 * df);
            int lb = (int)((lum * tb) / 255 * df);
            verts[i].lighting = 0xFF000000u | ((uint32_t)lr << 16) |
                                ((uint32_t)lg << 8) | (uint32_t)lb;
        } else {
            /* luminance index -> color LUT; darken the index where scuffed. */
            int dl = (df < 0.999f) ? (int)(lum * df) : lum;
            if (dl < 0x18) dl = 0x18;            /* keep above the LUT's dark floor */
            verts[i].lighting = (uint32_t)dl;
        }
    }
}

/* TD6 track migration: a fixed daylight basis for OverrideTrackZip'd tracks.
 * Such tracks have no faithful per-span lighting zones (s_environs_level is out
 * of range), so apply_track_lighting falls back to a flat 0x40 ambient and the
 * de-indexed geometry renders uniformly dark. This sets 3 directional lights
 * (top + two obliques) + a bright ambient so compute_vertex_lighting produces
 * lit, textured geometry. The converter orients face normals to the upper
 * hemisphere, so the top light keeps ground/roofs bright. Gated by the caller
 * on g_td5.ini.override_track_zip, so faithful tracks never call this. */
void td5_render_set_override_daylight(void)
{
    /* [CAR SUN 2026-08-04] The car's flat "daylight" studio basis. Ambient + a
     * strong top light; capped ~0.88 which reads DIM in strong sun. Made tunable
     * to find the right sunlit level: TD5RE_CAR_DAY_AMB (ambient, def 104) and
     * TD5RE_CAR_DAY_DIR (top-light weight, def 120). */
    static float amb = -1.0f, dir = -1.0f;
    if (amb < 0.0f) {
        const char *ea = getenv("TD5RE_CAR_DAY_AMB"); amb = (ea && ea[0]) ? (float)atof(ea) : 104.0f;
        const char *ed = getenv("TD5RE_CAR_DAY_DIR"); dir = (ed && ed[0]) ? (float)atof(ed) : 120.0f;
    }
    s_light_dirs[0] =   0.0f; s_light_dirs[1] =  dir;  s_light_dirs[2] =   0.0f; /* top   */
    s_light_dirs[3] =  70.0f; s_light_dirs[4] =  45.0f; s_light_dirs[5] =  45.0f; /* fr-rt */
    s_light_dirs[6] = -55.0f; s_light_dirs[7] =  45.0f; s_light_dirs[8] = -55.0f; /* bk-lf */
    s_ambient_intensity = amb;   /* 0x68 base so even unlit faces stay visible */
}

/* [CAR SUN 2026-08-04] Sun-ALIGNED car base lighting. The dominant directional is
 * the REAL scene sun (world dir -> the car's model frame via its rotation matrix,
 * same transform as tl_commit_to_render_globals), so the sunlit side is genuinely
 * bright and moves with the sun as the car turns, and a brighter sky ambient keeps
 * the shaded side lit but darker. Replaces the flat studio 3-point override that
 * capped the car dim & sun-independent (the "dimmed chassis"). Knobs:
 * TD5RE_CAR_SUN_DIR (sun weight, def 175), TD5RE_CAR_SUN_AMB (sky ambient, def 120).
 * No sun (tunnel/night) -> falls back to the flat daylight basis. */
void td5_render_set_override_sunlit(const float *rot_m)
{
    static float sunW = -1.0f, ambV = -1.0f;
    if (sunW < 0.0f) {
        const char *ew = getenv("TD5RE_CAR_SUN_DIR"); sunW = (ew && ew[0]) ? (float)atof(ew) : 175.0f;
        const char *ea = getenv("TD5RE_CAR_SUN_AMB"); ambV = (ea && ea[0]) ? (float)atof(ea) : 120.0f;
    }
    float sun[3] = { 0.0f, 0.0f, 0.0f }, dom = 0.0f;
    if (!rot_m || td5_render_scene_sun(sun, &dom) == 0) { td5_render_set_override_daylight(); return; }
    /* scene sun is +Y-down position space; world space un-flips Y (reverse the zone flip). */
    float sw0 = sun[0], sw1 = -sun[1], sw2 = sun[2];
    /* world -> model: project onto the columns of the actor rotation matrix. */
    float lx = sw0 * rot_m[0] + sw1 * rot_m[3] + sw2 * rot_m[6];
    float ly = sw0 * rot_m[1] + sw1 * rot_m[4] + sw2 * rot_m[7];
    float lz = sw0 * rot_m[2] + sw1 * rot_m[5] + sw2 * rot_m[8];
    s_light_dirs[0] = lx * sunW; s_light_dirs[1] = ly * sunW; s_light_dirs[2] = lz * sunW; /* sun */
    s_light_dirs[3] = 0.0f; s_light_dirs[4] = 0.0f; s_light_dirs[5] = 0.0f;
    s_light_dirs[6] = 0.0f; s_light_dirs[7] = 0.0f; s_light_dirs[8] = 0.0f;
    s_ambient_intensity = ambV;
}

/* --- Frustum Culling --- */

/* Diagnostic counters for view-distance investigation. */
static int   s_dbg_sphere_tested = 0;
static int   s_dbg_sphere_passed = 0;
static int   s_dbg_rej_near      = 0;
static int   s_dbg_rej_far       = 0;
static int   s_dbg_rej_horiz     = 0;
static int   s_dbg_rej_vert      = 0;
static float s_dbg_max_pass_vz   = 0.0f;
static float s_dbg_max_test_vz   = 0.0f;

void td5_render_dump_view_dist_stats(void)
{
    TD5_LOG_I(LOG_TAG,
        "VIEWDIST stats: tested=%d passed=%d max_pass_vz=%.0f max_test_vz=%.0f "
        "rej_near=%d rej_far=%d rej_h=%d rej_v=%d (s_far_cull=%.0f)",
        s_dbg_sphere_tested, s_dbg_sphere_passed,
        s_dbg_max_pass_vz, s_dbg_max_test_vz,
        s_dbg_rej_near, s_dbg_rej_far, s_dbg_rej_horiz, s_dbg_rej_vert,
        s_far_cull);
    s_dbg_sphere_tested = s_dbg_sphere_passed = 0;
    s_dbg_rej_near = s_dbg_rej_far = s_dbg_rej_horiz = s_dbg_rej_vert = 0;
    s_dbg_max_pass_vz = s_dbg_max_test_vz = 0.0f;
}

/* [CONFIRMED @ 0x0042DCA0 IsBoundingSphereVisibleInCurrentFrustum; L5 sweep 2026-05-21]
 *   Byte-faithful 5-plane sphere-vs-frustum test. Same FPU ordering:
 *     - delta = world - camera_pos
 *     - vx/vy/vz = camera_basis row dots (orig uses _DAT_004aafa4..c0; port
 *       uses s_camera_basis[0..8])
 *     - near reject: vz + r < near  (orig: uint(z+r-near) < 0; port: <= near)
 *     - far reject:  vz - r >= far  (orig: uint(z-r-far) >= 0; port: >= far)
 *     - left/right: h_cos*vx +/- + h_sin*vz > r (orig: g_frustumLeftPlaneNormalX/Z)
 *     - top/bottom: v_cos*vy +/- + v_sin*vz > r (orig: g_frustumTopPlaneNormalY/Z)
 *   Port adds s_dbg_* counters (no behavioral effect). Return value: orig
 *   returns 0x80000000 (truthy as bool with bit-test) on cull, port returns 0
 *   on cull / 1 on pass -- equivalent semantics. */
int td5_render_is_sphere_visible(float cx, float cy, float cz, float radius)
{
    /*
     * 5-plane bounding sphere test in camera space (0x42DCA0):
     *
     * 1. Transform world-space center to camera-relative coordinates
     * 2. Test against near plane (z + r > near)
     * 3. Test against far plane  (z - r < far)
     * 4. Test against left/right frustum planes (h_cos * |x| + h_sin * z < r)
     * 5. Test against top/bottom frustum planes (v_cos * |y| + v_sin * z < r)
     *
     * Returns 0 if culled (invisible), nonzero if visible.
     * Original returns 0x80000000 if culled.
     */

    /* Transform bounding sphere center to camera space */
    float dx = cx - s_camera_pos[0];
    float dy = cy - s_camera_pos[1];
    float dz = cz - s_camera_pos[2];

    /* Camera basis: s_camera_basis[0..2]=right, [3..5]=up, [6..8]=forward */
    float vx = dx * s_camera_basis[0] + dy * s_camera_basis[1] + dz * s_camera_basis[2];
    float vy = dx * s_camera_basis[3] + dy * s_camera_basis[4] + dz * s_camera_basis[5];
    float vz = dx * s_camera_basis[6] + dy * s_camera_basis[7] + dz * s_camera_basis[8];

    s_dbg_sphere_tested++;
    if (vz > s_dbg_max_test_vz) s_dbg_max_test_vz = vz;

    /* Near plane test: sphere must extend past near clip */
    if (vz + radius <= s_near_clip) { s_dbg_rej_near++; return 0; }

    /* Far plane test: sphere must not be entirely beyond far cull */
    if (vz - radius >= s_far_cull) { s_dbg_rej_far++; return 0; }

    /* Left/right frustum planes (horizontal) */
    /* Plane normal = (h_cos, 0, h_sin), distance from origin = 0 */
    float h_dist = s_frustum_h_cos * vx + s_frustum_h_sin * vz;
    if (h_dist > radius) { s_dbg_rej_horiz++; return 0; }

    /* Check negative side (right plane is mirrored) */
    float h_dist_neg = -s_frustum_h_cos * vx + s_frustum_h_sin * vz;
    if (h_dist_neg > radius) { s_dbg_rej_horiz++; return 0; }

    /* Top/bottom frustum planes (vertical) */
    float v_dist = s_frustum_v_cos * vy + s_frustum_v_sin * vz;
    if (v_dist > radius) { s_dbg_rej_vert++; return 0; }

    float v_dist_neg = -s_frustum_v_cos * vy + s_frustum_v_sin * vz;
    if (v_dist_neg > radius) { s_dbg_rej_vert++; return 0; }

    s_dbg_sphere_passed++;
    if (vz > s_dbg_max_pass_vz) s_dbg_max_pass_vz = vz;
    return 1; /* visible */
}

/* [CONFIRMED @ 0x0042DE10 TestMeshAgainstViewFrustum; L5 sweep 2026-05-21]
 *   Byte-faithful: reads ONLY the integer-coord origin field at mesh+0x1c..0x24
 *   and scales by _g_fixedPointToFloatScale (1/256) per orig
 *   `_g_fixedPointToFloatScale * *(float *)(param_1 + 0x1c) - _g_currentViewWorldOrigin`.
 *
 *   Prior port read `bounding_center_x + origin_x`, which mixed two coordinate
 *   systems: bounding_center is render-float (per the CONFIRMED note at the
 *   span-display-list sphere test below), and origin is integer-coord (per
 *   the track loader at td5_track.c:1718 `mesh->origin_x = (float)sp->origin_x`).
 *   For vehicles where origin=0 the bug masked because 0+small ≈ small; for any
 *   future caller with non-zero origin the test would over-cull. Fix drops the
 *   bounding_center add and applies the 1/256 fp24.8 scale, matching orig. */
int td5_render_test_mesh_frustum(TD5_MeshHeader *mesh, float *out_depth)
{
    const float *m;
    float cx, cy, cz, r;
    float vx, vy, vz;

    if (!mesh) return 0;

    /*
     * TestMeshAgainstViewFrustum (0x42DE10):
     * More detailed frustum test for vehicles. Also computes depth distance
     * for LOD/fade decisions.
     */
    cx = mesh->origin_x * (1.0f / 256.0f);
    cy = mesh->origin_y * (1.0f / 256.0f);
    cz = mesh->origin_z * (1.0f / 256.0f);
    r  = mesh->bounding_radius;

    m = s_render_transform.m;
    vx = cx * m[0] + cy * m[1] + cz * m[2] + m[9];
    vy = cx * m[3] + cy * m[4] + cz * m[5] + m[10];
    vz = cx * m[6] + cy * m[7] + cz * m[8] + m[11];

    if (vz + r <= s_near_clip)
        return 0;
    if (vz - r >= s_far_cull)
        return 0;
    if (s_frustum_h_cos * vx + s_frustum_h_sin * vz > r)
        return 0;
    if (-s_frustum_h_cos * vx + s_frustum_h_sin * vz > r)
        return 0;
    if (s_frustum_v_cos * vy + s_frustum_v_sin * vz > r)
        return 0;
    if (-s_frustum_v_cos * vy + s_frustum_v_sin * vz > r)
        return 0;

    if (out_depth)
        *out_depth = vz;

    return 1;
}

/* [REPLAY SHADOW 2026-07-22] Does this actor's BODY pass the same view-frustum
 * test the body loop applies (td5_render_test_mesh_frustum)? The shadow pre-pass
 * deliberately SKIPS that test ("a ground shadow for a car just past the body-
 * frustum edge is harmless") -- fine under a chase cam, but the far, wide
 * trackside cinematic camera used during a View Replay made it read as "shadows
 * of traffic that isn't on screen" (the recorded car's body is frustum-culled
 * while its ground shadow still draws). Mirror the body loop's transform build
 * + frustum test so a REPLAY shadow only draws when the body will. Called only
 * on g_replay_mode so the intentional near-edge shadow behaviour in normal play
 * is untouched. Returns 1 (draw the shadow) when data is missing. */
static int replay_actor_body_in_frustum(const TD5_Actor *a, TD5_MeshHeader *mesh)
{
    TD5_Mat3x3 view_rot;
    TD5_Vec3f  render_pos;
    float depth;
    if (!a || !mesh) return 1;
    /* Replay zeroes all velocities, so the body loop's sub-tick extrapolation is
     * a no-op -> render position is just world_pos / 256. */
    render_pos.x = (float)a->world_pos.x * (1.0f / 256.0f);
    render_pos.y = (float)a->world_pos.y * (1.0f / 256.0f);
    render_pos.z = (float)a->world_pos.z * (1.0f / 256.0f);
    if (a->vehicle_mode != 0) {
        mat3x3_mul(s_camera_basis, a->rotation_matrix.m, view_rot.m);
    } else {
        float interp_mat[9];
        short interp[3];
        interp[0] = a->display_angles.roll;
        interp[1] = a->display_angles.yaw;
        interp[2] = a->display_angles.pitch;
        BuildRotationMatrixFromAngles(interp_mat, interp);
        mat3x3_mul(s_camera_basis, interp_mat, view_rot.m);
    }
    td5_render_load_rotation(&view_rot);
    td5_render_load_translation(&render_pos);
    return td5_render_test_mesh_frustum(mesh, &depth);
}

/* ---------------------------------------------------------------------------
 * [reverse banners] TD6 P2P tracks bake START/FINISH + numbered 1..N banner
 * gantries at fixed spans in the LEVEL geometry, shared by both race
 * directions. Driven in REVERSE the player meets them in the opposite order,
 * so the START gantry sits at the finish line and the "4" banner is the first
 * one passed. We swap the banner TEXTURE PAGES at render time so reverse reads
 * START at the (reverse) start, FINISH at the (reverse) end, and the numbered
 * banners count 1,2,3,4 in pass order.
 *
 * Pages are textures.dir indices == runtime cmd->texture_page_id (preserved by
 * convert_td6_tracks.py; the converter also emits tex_NNN.png at that index, so
 * BOTH the source and target pages are loaded level textures). Keyed by
 * g_active_td6_level. Pairs below are the START<->FINISH swap plus the numbered
 * k<->(N+1-k) reversal (slot-paired across gantry posts, clamped to the other
 * role's last slot; the middle checkpoint of an odd count maps to itself and is
 * omitted). Banner textures are referenced ONLY by their gantry meshes, so
 * remapping a page never touches road/building geometry. Derived from the
 * authoritative per-role groups in re/tools (convert/extract banner classifiers).
 * ------------------------------------------------------------------------- */
static const struct { short level, from, to; } k_td6_rev_banner[] = {
    /* Paris (lvl 8): start[164] finish[218] cp[163,188,192,205] */
    {8,164,218},{8,218,164},{8,163,205},{8,205,163},{8,188,192},{8,192,188},
    /* NewYork (lvl 9): start[316,317,327] finish[306] cp[312,271,274,303] */
    {9,316,306},{9,317,306},{9,327,306},{9,306,316},
    {9,312,303},{9,303,312},{9,271,274},{9,274,271},
    /* Rome (lvl 10): no start/finish gantry; cp[{342,343},353,{354,355},{357,358,365},366] */
    {10,342,366},{10,343,366},{10,366,342},
    {10,353,357},{10,357,353},{10,358,353},{10,365,353},
    /* HongKong (lvl 11): start[216] finish[235] cp[215,192,228,236] */
    {11,216,235},{11,235,216},{11,215,236},{11,236,215},{11,192,228},{11,228,192},
    /* London (lvl 12): start[59,60] finish[57,58] cp[102,157,158,188] */
    {12,59,57},{12,60,58},{12,57,59},{12,58,60},
    {12,102,188},{12,188,102},{12,157,158},{12,158,157},
};

/* Set only while drawing LEVEL geometry in reverse on a TD6 track, so the
 * shared per-cmd dispatcher (also used by vehicles/props) never remaps them. */
static int s_td6_banner_remap_active = 0;
int s_td6_banner_remap_suppress = 0;   /* [round Z ZF item 2] the TD6 finish gantry keeps its own art in reverse */

static int td6_reverse_banner_page(int page)
{
    int lvl = g_active_td6_level;
    size_t i;
    for (i = 0; i < sizeof(k_td6_rev_banner) / sizeof(k_td6_rev_banner[0]); i++)
        if (k_td6_rev_banner[i].level == lvl && k_td6_rev_banner[i].from == page)
            return k_td6_rev_banner[i].to;
    return page;
}

/* ==== SECTION: shadow enclosure probe (round VB) ==== */
/* [round VB 2026-11-09] Mariano item 4: "perfect triangle shadows on the tracks"
 * (brick tunnel). The RT-off screen-space sun march (ps_shadow) ran INSIDE
 * tunnels: the zone light there still reads as a sun (tunnel zones keep a
 * directional from their lamps, and the sky sun replaces its direction on sunny
 * tracks since round UE), so every receiver marched toward a sun the tunnel roof
 * hides. In screen space the roof is mostly above the top edge: a ray that
 * reaches the visible ceiling / far wall in time counts as shadowed, one that
 * leaves the pane first counts as lit, and the line between the two is the
 * projection of a straight edge, so the interior splits into hard-edged wedges.
 * Measured: Honolulu span 1094 darkens 209k pixels of a 1080p frame, in two
 * wedges; Blue Ridge span 1310, Maui 340, Courmayeur 222, Tokyo 1530, Newcastle
 * 660 the same. A tunnel interior is lit by its own zone lights in TD5, so the
 * sun pass has nothing to add there.
 *
 * The probe: while the track walk visits the meshes around this pane's camera
 * (before the frustum cull: the roof right over the eye is usually outside the
 * view), cast two vertical rays UP (+Y in the render-float world the walk uses)
 * against their real triangles, one from the camera eye and one from the car the
 * pane follows (free-cam: a point ENCL_AHEAD ahead of the eye). Opaque or cutout track
 * geometry 400..ENCL_HEIGHT units over a ray = a roof (the 400 floor: an "ahead"
 * point that lands just under a hillside is no roof; translucent and
 * additive pages and billboards never count). The shadow pass fades by the covered
 * share (0, 1/2, 1) over ~0.2 s, RT-off march and RT sun shadows alike (round VB2,
 * see td5_render_apply_shadow_pass): off inside a tunnel, back in the open, a gantry
 * or a bridge deck overhead only dips it. Sweep of 16 tracks, 115 poses: every
 * tunnel pose 0 darkened pixels (was up to 135k at 1280x720), open poses unchanged.
 * Known limit: a street under overhanging terrain (Courmayeur 105..125, a hillside
 * triangle 3360 over the road; RT does shade it) loses its RT-off shadows too.
 * TD5RE_SHADOW_ENCL_SUNRAY=1 also requires the ray toward the sun to be blocked
 * (off: Newcastle's tunnel lets it out through its side openings).
 * TD5RE_SHADOW_ENCLOSURE=0 = the old behaviour (both paths), TD5RE_SHADOW_ENCL_RT=0
 * keeps the probe off the RT path only, for A/B. TD5RE_SHADOW_ENCL_LOG=1
 * logs the hits and the probe's CPU time. Per thread: a pane's walk and its
 * shadow pass run on the same thread, one pane after the other. */
#define ENCL_ORIGINS 2                              /* 0 = eye, 1 = the car the pane follows */
#define ENCL_RAYS    (2 * ENCL_ORIGINS)            /* k < 2: straight up, k >= 2: toward the sun */
static __thread float s_encl_eye[3];
static __thread int   s_encl_armed;                 /* rays set for the camera in s_encl_eye */
static __thread float s_encl_o[ENCL_RAYS][3], s_encl_d[ENCL_RAYS][3], s_encl_max[ENCL_RAYS];
static __thread float s_encl_t[ENCL_RAYS];          /* nearest hit along ray k, render units */
/* s_encl_sun / s_encl_sun_valid (render-float sun, +Y up) are declared above td5_render_apply_shadow_pass */

static int shadow_encl_log(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_SHADOW_ENCL_LOG", 0, 0, 1);
    return v;
}

static int shadow_enclosure_enabled(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_SHADOW_ENCLOSURE", 1, 0, 1);
    return v;
}

/* Re-arm when this pane's camera differs from the one the rays were built for
 * (a new frame or the next pane). */
static void shadow_encl_arm(void)
{
    if (s_encl_armed && s_encl_eye[0] == s_camera_pos[0] &&
        s_encl_eye[1] == s_camera_pos[1] && s_encl_eye[2] == s_camera_pos[2])
        return;
    static float s_ahead = -1.0f, s_up = -1.0f, s_sun = -1.0f;
    static int s_sunray = -1;
    if (s_ahead < 0.0f) {
        /* Sun rays OFF by default: requiring the sun to be blocked as well broke Newcastle's
         * tunnel (its side openings let the sun ray out, wedges came back). Kept for A/B. */
        s_sunray = td5_env_int("TD5RE_SHADOW_ENCL_SUNRAY", 0, 0, 1);
        s_ahead = (float)td5_env_int("TD5RE_SHADOW_ENCL_AHEAD", 1500, 0, 20000);
        s_up    = (float)td5_env_int("TD5RE_SHADOW_ENCL_HEIGHT", 6000, 100, 100000);
        s_sun   = (float)td5_env_int("TD5RE_SHADOW_ENCL_SUNDIST", 20000, 100, 1000000);
    }
    float fx = s_camera_basis[6], fz = s_camera_basis[8];
    float l = sqrtf(fx * fx + fz * fz);
    if (l > 1e-4f) { fx /= l; fz /= l; } else { fx = 0.0f; fz = 0.0f; }
    for (int i = 0; i < 3; i++) s_encl_eye[i] = s_camera_pos[i];
    /* origin 1 = the car this pane follows: the nearest per-view actor within 4000 of the
     * eye, 150 over its reference point (the car's own mesh is not in the track walk). A
     * point ahead along the camera's forward drifted into the hillside on bends (Keswick
     * 497) or under arches (Jarash). No car that close (free-cam tours): the forward point. */
    float car[3] = { s_camera_pos[0] + fx * s_ahead, s_camera_pos[1], s_camera_pos[2] + fz * s_ahead };
    {
        float best = 4000.0f * 4000.0f;
        int nv = g_td5.viewport_count;
        if (nv < 1) nv = 1;
        if (nv > TD5_MAX_VIEWPORTS) nv = TD5_MAX_VIEWPORTS;
        for (int v = 0; v < nv; v++) {
            const TD5_Actor *a = td5_game_get_actor(g_actorSlotForView[v]);
            if (!a) continue;
            const float px = (float)a->world_pos.x * (1.0f / 256.0f);
            const float py = (float)a->world_pos.y * (1.0f / 256.0f);
            const float pz = (float)a->world_pos.z * (1.0f / 256.0f);
            const float dx = px - s_camera_pos[0], dz = pz - s_camera_pos[2];
            if (dx * dx + dz * dz < best) {
                best = dx * dx + dz * dz;
                car[0] = px; car[1] = py + 150.0f; car[2] = pz;
            }
        }
    }
    const int sun_ok = s_sunray && s_encl_sun_valid;
    for (int k = 0; k < ENCL_RAYS; k++) {
        const int o = k % ENCL_ORIGINS, sun = (k >= ENCL_ORIGINS);
        s_encl_o[k][0] = o ? car[0] : s_camera_pos[0];
        s_encl_o[k][1] = o ? car[1] : s_camera_pos[1];
        s_encl_o[k][2] = o ? car[2] : s_camera_pos[2];
        s_encl_d[k][0] = sun ? s_encl_sun[0] : 0.0f;
        s_encl_d[k][1] = sun ? s_encl_sun[1] : 1.0f;   /* up = +Y in the render-float world */
        s_encl_d[k][2] = sun ? s_encl_sun[2] : 0.0f;
        s_encl_max[k] = sun ? s_sun : s_up;
        s_encl_t[k] = (sun && !sun_ok) ? 0.0f : 1e30f;   /* sun rays off / no sun yet: the roof decides */
    }
    s_encl_armed = 1;
}

/* Moller-Trumbore, two-sided (track geometry is drawn without culling). 1 and the
 * distance when ray k crosses the triangle within (ENCL_MIN_T, max]. The minimum keeps a
 * ray that starts just under a hillside (Keswick 497: the "ahead" point 13 units below
 * the slope) from reading the slope as a roof. */
#define ENCL_MIN_T 400.0f
static int encl_tri(int k, const float *v0, const float *v1, const float *v2, float *t)
{
    const float *o = s_encl_o[k], *dv = s_encl_d[k];
    float e1[3], e2[3], p[3], q[3], tv[3];
    for (int i = 0; i < 3; i++) { e1[i] = v1[i] - v0[i]; e2[i] = v2[i] - v0[i]; }
    p[0] = dv[1] * e2[2] - dv[2] * e2[1];
    p[1] = dv[2] * e2[0] - dv[0] * e2[2];
    p[2] = dv[0] * e2[1] - dv[1] * e2[0];
    const float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
    if (det > -1e-6f && det < 1e-6f) return 0;
    const float inv = 1.0f / det;
    for (int i = 0; i < 3; i++) tv[i] = o[i] - v0[i];
    const float u = (tv[0] * p[0] + tv[1] * p[1] + tv[2] * p[2]) * inv;
    if (u < 0.0f || u > 1.0f) return 0;
    q[0] = tv[1] * e1[2] - tv[2] * e1[1];
    q[1] = tv[2] * e1[0] - tv[0] * e1[2];
    q[2] = tv[0] * e1[1] - tv[1] * e1[0];
    const float v = (dv[0] * q[0] + dv[1] * q[1] + dv[2] * q[2]) * inv;
    if (v < 0.0f || u + v > 1.0f) return 0;
    const float tt = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
    if (tt <= ENCL_MIN_T || tt > s_encl_max[k]) return 0;
    *t = tt;
    return 1;
}

/* Offer one walked mesh (bounding sphere in render-float world, z already
 * shifted by the display-list z offset `zoff`). */
static void shadow_encl_consider(const TD5_MeshHeader *mesh, float cx, float cy, float cz,
                                 float r, float zoff)
{
    int want = 0;
    shadow_encl_arm();
    for (int k = 0; k < ENCL_RAYS; k++) {
        if (s_encl_t[k] < 1e29f) continue;            /* already blocked */
        const float ox = cx - s_encl_o[k][0], oy = cy - s_encl_o[k][1], oz = cz - s_encl_o[k][2];
        const float tca = ox * s_encl_d[k][0] + oy * s_encl_d[k][1] + oz * s_encl_d[k][2];
        if (tca + r < ENCL_MIN_T || tca - r > s_encl_max[k]) continue;   /* outside the ray's range */
        const float d2 = ox * ox + oy * oy + oz * oz - tca * tca;
        if (d2 > r * r) continue;                     /* ray misses the sphere */
        want |= 1 << k;
    }
    if (!want) return;

    const TD5_PrimitiveCmd *cmds = mesh->commands;
    const TD5_MeshVertex   *base = mesh->vertices;
    const int cc = mesh->command_count, total = mesh->total_vertex_count;
    if (!cmds || !base || cc <= 0 || cc > 4096 || total <= 0 || total > 65536) return;
    if ((uintptr_t)cmds < 0x10000u || (uintptr_t)base < 0x10000u) return;
    const float mx = mesh->origin_x * (1.0f / 256.0f);
    const float my = mesh->origin_y * (1.0f / 256.0f);
    const float mz = mesh->origin_z * (1.0f / 256.0f) + zoff;
    int cursor = 0;
    for (int i = 0; i < cc && want; i++) {
        const TD5_PrimitiveCmd *cmd = &cmds[i];
        const int nq = cmd->quad_count, nt = cmd->triangle_count, need = nq * 4 + nt * 3;
        const TD5_MeshVertex *v = base;
        /* same vertex resolution as the draw (td5_render_mesh_commands) */
        if (cmd->vertex_data_ptr != 0) {
            uintptr_t vp = (uintptr_t)cmd->vertex_data_ptr;
            if (vp < 0x10000u) v = (const TD5_MeshVertex *)((const uint8_t *)mesh + vp);
            else v = (const TD5_MeshVertex *)vp;
            if (!td5_track_is_ptr_in_blob(v, sizeof(TD5_MeshVertex) * (size_t)(need > 0 ? need : 1)))
                continue;
        } else {
            if (cursor + need > total) break;
            v = base + cursor;
            cursor += need;
        }
        if (cmd->dispatch_type < 0 || cmd->dispatch_type > 6) continue;
        {   /* translucent / additive pages block no sun */
            const int tp = td5_asset_get_page_transparency(cmd->texture_page_id);
            if (tp == 2 || tp == 3) continue;
        }
#define ENCL_V(j, o) do { (o)[0] = v[(j)].pos_x + mx; (o)[1] = v[(j)].pos_y + my; \
                          (o)[2] = v[(j)].pos_z + mz; } while (0)
        int j = 0;
        for (int q = 0; q < nq + nt && want; q++) {
            float a[3], b[3], c[3], d[3];
            const int quad = (q < nq);
            ENCL_V(j, a); ENCL_V(j + 1, b); ENCL_V(j + 2, c);
            if (quad) ENCL_V(j + 3, d);
            j += quad ? 4 : 3;
            for (int k = 0; k < ENCL_RAYS; k++) {
                float t;
                if (!(want & (1 << k))) continue;
                if (k < ENCL_ORIGINS) {   /* vertical ray: cheap box reject (most terrain triangles) */
                    const float *o = s_encl_o[k];
                    float lo = a[1], hi = a[1], x0 = a[0], x1 = a[0], z0 = a[2], z1 = a[2];
#define ENCL_BOX(p) do { if ((p)[1] < lo) lo = (p)[1]; if ((p)[1] > hi) hi = (p)[1];                          if ((p)[0] < x0) x0 = (p)[0]; if ((p)[0] > x1) x1 = (p)[0];                          if ((p)[2] < z0) z0 = (p)[2]; if ((p)[2] > z1) z1 = (p)[2]; } while (0)
                    ENCL_BOX(b); ENCL_BOX(c);
                    if (quad) ENCL_BOX(d);
#undef ENCL_BOX
                    if (hi <= o[1] + ENCL_MIN_T || lo > o[1] + s_encl_max[k] ||
                        o[0] < x0 || o[0] > x1 || o[2] < z0 || o[2] > z1)
                        continue;
                }
                if (encl_tri(k, a, b, c, &t) || (quad && encl_tri(k, a, c, d, &t))) {
                    s_encl_t[k] = t;
                    want &= ~(1 << k);
                    {
                        static int s_n = 0;
                        if (shadow_encl_log() && s_n < 60) {
                            s_n++;
                            TD5_LOG_I(LOG_TAG, "roof probe hit ray %d (%s, %s) t=%.0f page=%d "
                                      "o=(%.0f,%.0f,%.0f) bc=(%.0f,%.0f,%.0f) r=%.0f",
                                      k, (k % ENCL_ORIGINS) ? "ahead" : "eye", k >= ENCL_ORIGINS ? "sun" : "up",
                                      t, (int)cmd->texture_page_id, s_encl_o[k][0], s_encl_o[k][1],
                                      s_encl_o[k][2], cx, cy, cz, r);
                        }
                    }
                }
            }
        }
#undef ENCL_V
    }
}

/* Enclosed share for the camera the last walk on this thread ran with: an origin is
 * enclosed when the roof ray AND the sun ray from it are both blocked. 0 = open,
 * 1 = eye and car both under a roof that hides the sun. -1 = no probe for this camera.
 * t_up / t_sun: the eye's roof and sun-blocker distances (1e30 = none). */
static float shadow_encl_fraction(float *t_up, float *t_sun)
{
    if (!s_encl_armed || s_encl_eye[0] != s_camera_pos[0] ||
        s_encl_eye[1] != s_camera_pos[1] || s_encl_eye[2] != s_camera_pos[2])
        return -1.0f;
    int n = 0;
    for (int o = 0; o < ENCL_ORIGINS; o++)
        n += (s_encl_t[o] < 1e29f && s_encl_t[o + ENCL_ORIGINS] < 1e29f);
    if (t_up)  *t_up  = s_encl_t[0];
    if (t_sun) *t_sun = s_encl_t[ENCL_ORIGINS];
    return (float)n / (float)ENCL_ORIGINS;
}

/* --- Mesh Rendering --- */

void td5_render_span_display_list(const TD5_SpanDisplayList *display_list_block)
{
    /*
     * RenderTrackSpanDisplayList (0x431270):
     * Core track world renderer. Iterates sub-meshes in a display list block.
     *
     * [x64 Stage 2] The block is now a TD5_SpanDisplayList carrying real
     * TD5_MeshHeader pointers. It used to be a uint32_t[] -- {count, then
     * truncated pointers} -- read straight out of the MODELS.DAT blob. The
     * blob still stores it that way (its layout cannot change; the format
     * autodetection keys on it), but the truncation is confined to parse time.
     */
    static int s_debug_reject_ptr = 0;
    static int s_debug_reject_counts = 0;
    static int s_debug_reject_offsets = 0;
    static int s_debug_reject_blob = 0;
    static int s_debug_accept = 0;
    static int s_debug_dl_calls = 0;
    /* [task#7] Billboard-tree (header tag 1/2) diagnostics: do camera-facing
     * tree/sign meshes actually reach the billboard branch, or are they rejected
     * upstream? Counts let the user tell "render culls them" (a code bug) from
     * "they're not in the stream" (the stale-asset origin-fold bug — an asset
     * regen, NOT a render fix). */
    static int s_dbg_bb_seen = 0;     /* meshes with tag 1/2 passing ptr+header checks */
    static int s_dbg_bb_culled = 0;   /* ... then rejected by the frustum sphere test  */
    static int s_dbg_bb_drawn = 0;    /* ... reaching the camera-facing billboard branch */

    /* [DIAGNOSTIC] TD5RE_BILLBOARD_DEBUG (default off): render billboard tree
     * quads opaque + solid-coloured (ignore texture & alpha key) to disambiguate
     * a geometry/transform/cull bug from a texture/alpha bug by eye. */
    static int s_bb_debug_solid = -1;
    if (s_bb_debug_solid < 0) {
        const char *e = getenv("TD5RE_BILLBOARD_DEBUG");
        s_bb_debug_solid = (e && e[0] && e[0] != '0') ? 1 : 0;
        TD5_LOG_I(LOG_TAG,
                  "billboard debug-solid: %s (TD5RE_BILLBOARD_DEBUG; opaque magenta "
                  "tree quads via white page 899)", s_bb_debug_solid ? "ON" : "OFF");
    }

    if (!display_list_block) return;

    const TD5_SpanDisplayList *block = display_list_block;
    int count = (int)block->count;
    s_debug_dl_calls++;
    if (count <= 0 || count > 256) return; /* sanity */
    if (!block->meshes) return;

    if (render_trace_on())
        TD5_LOG_D(LOG_TAG,
                  "span display list: block=%p mesh_range=[0,%d)",
                  display_list_block, count);

    /* [reverse banners] enable START<->FINISH + numbered banner-page swap for
     * this level-geometry pass only (cleared after the loop so vehicles/props
     * sharing td5_render_prepared_mesh are never remapped). */
    s_td6_banner_remap_active = (g_active_td6_level > 0 && g_td5.reverse_direction &&
                                 !s_td6_banner_remap_suppress) ? 1 : 0;

    /* [banners] mark the level-geometry pass so the one-sided banner cull in
     * clip_and_submit_polygon applies (and never touches cars/HUD). */
    if (s_banner_cull < 0) {
        const char *f = getenv("TD5RE_BANNER_CULL_FLIP");
        s_banner_cull = td5_env_flag_on("TD5RE_BANNER_CULL");
        /* Default keeps the front (text-readable) face; verified on London —
         * the other sign showed the mirrored back. FLIP swaps back if needed. */
        s_banner_cull_keep_pos = (f && f[0] && f[0] != '0') ? 0 : 1;
        /* [#9 2026-06-19] In REVERSE the banner panels' screen winding flips, so
         * the forward-tuned kept side discards the camera-facing face and the
         * banners vanish (Paris-backwards report). Auto-flip the kept side in
         * reverse; "0" disables (then use _FLIP manually). */
        s_banner_cull_revflip = td5_env_flag_on("TD5RE_TD6_BANNER_REVFLIP");
        /* [NATIVE BANNERS] Kept winding sign for geometry-detected native-track
         * banner pages (td5_track_scan_banner_pages). Defaults to the TD6 sign
         * (native TD5 and converted-TD6 meshes share the projection/winding
         * convention); TD5RE_NATIVE_BANNER_FLIP=1 flips it if native banners
         * come out showing their mirrored back / vanish. */
        s_native_banner_keep_pos = td5_env_flag_off("TD5RE_NATIVE_BANNER_FLIP")
                                   ? !s_banner_cull_keep_pos : s_banner_cull_keep_pos;
        TD5_LOG_I(LOG_TAG, "banner cull: %s (keep_sign=%s revflip=%d native_keep=%s; TD5RE_BANNER_CULL/_FLIP/_TD6_BANNER_REVFLIP/_NATIVE_BANNER_FLIP)",
                  s_banner_cull ? "ON" : "OFF", s_banner_cull_keep_pos ? "pos" : "neg",
                  s_banner_cull_revflip, s_native_banner_keep_pos ? "pos" : "neg");
        /* [START-banner align] road-centre re-alignment of TD6 banner gantries.
         * Default OFF (2026-07-27): the heuristic shifts a gantry's OVERHEAD
         * panel toward road-centre but leaves its support posts, so on Paris
         * (lvl 8) it detaches the START panel from its posts into a skewed,
         * floating quad. Verified on both Paris AND London (lvl 12, the track
         * this was originally authored for): the raw authored placement reads
         * cleaner than the re-aligned one on both — align ON pushed London's
         * "START" right so it read "TART". So the authored position wins; the
         * knob is kept opt-in. TD5RE_BANNER_ALIGN=1 re-enables it. */
        s_banner_align = td5_env_flag_off("TD5RE_BANNER_ALIGN");
        TD5_LOG_I(LOG_TAG, "banner align: %s (TD5RE_BANNER_ALIGN)",
                  s_banner_align ? "ON" : "OFF");
    }
    s_level_pass_active = 1;

    /* [DRAG WIDE ROAD 2026-06-28] During a drag race, widen the visible level
     * geometry (asphalt, borders, start/finish banner) laterally so the road
     * physically scales with the field. Road meshes are centred at model X=0, so
     * a pos_x scale about 0 widens about the centreline. Scale = field/4 keeps
     * the asphalt width equal to the N-lane navigation strip (cars stay one per
     * lane on real road). Knobs: TD5RE_DRAG_WIDEN_ROAD=0 disables; TD5RE_DRAG_
     * ROAD_SCALE=f forces an exact factor (else auto = field/4, clamped). */
    s_drag_road_scale = 1.0f;
    if (g_td5.drag_race_enabled) {
        const char *wr = getenv("TD5RE_DRAG_WIDEN_ROAD");
        if (!wr || wr[0] != '0') {
            const char *rs = getenv("TD5RE_DRAG_ROAD_SCALE");
            float scale;
            if (rs && rs[0]) {
                scale = (float)atof(rs);
            } else {
                int field = td5_game_drag_field_size();
                scale = (float)field / 4.0f;   /* original drag strip = 4 lanes */
            }
            if (scale < 1.0f) scale = 1.0f;
            if (scale > 4.0f) scale = 4.0f;
            s_drag_road_scale = scale;
        }
    }

    /* [round VB] roof probe live only where the RT-off sun march is (main view, not
     * the sky or the reflection overlay). */
    const int encl_on = shadow_enclosure_enabled() && td5_light2_active() &&
                        td5_light2_sun_shadows() && (!td5_rt_active() || shadow_encl_rt()) &&
                        !g_rs->in_sky_draw && !g_rs->in_reflection_overlay;

    for (int i = 0; i < count; i++) {
        TD5_MeshHeader *mesh = block->meshes[i];
        if (!mesh || (uintptr_t)mesh < 0x100000u || !td5_track_is_valid_mesh_ptr(mesh)) {
            s_debug_reject_ptr++; continue;
        }

        /* Validate mesh header fields — skip empty and out-of-range meshes */
        if (mesh->command_count <= 0 || mesh->command_count > 4096) {
            s_debug_reject_counts++; continue;
        }
        if (mesh->total_vertex_count <= 0 || mesh->total_vertex_count > 131072) {
            s_debug_reject_counts++; continue;
        }
        if (!mesh->commands || !mesh->vertices) {
            s_debug_reject_offsets++; continue;
        }
        /* Still an UNRELOCATED-offset tripwire, not a pointer range check: a
         * small value here means the disk offset was never converted. Kept as
         * an explicit guard because the parser silently zeroes bad slots. */
        if ((uintptr_t)mesh->commands < 0x10000u) {
            s_debug_reject_offsets++; continue;
        }
        if ((uintptr_t)mesh->vertices < 0x10000u) {
            s_debug_reject_offsets++; continue;
        }

        /* Validate commands and vertices pointers are within models blob
         * OR valid heap memory (strip-generated display lists use calloc). */
        if (!td5_track_is_ptr_in_blob(mesh->commands,
                (size_t)mesh->command_count * sizeof(TD5_PrimitiveCmd)) &&
            !td5_track_is_valid_mesh_ptr(mesh->commands)) {
            s_debug_reject_blob++; continue;
        }
        if (!td5_track_is_ptr_in_blob(mesh->vertices,
                (size_t)mesh->total_vertex_count * sizeof(TD5_MeshVertex)) &&
            !td5_track_is_valid_mesh_ptr(mesh->vertices)) {
            s_debug_reject_blob++; continue;
        }
        s_debug_accept++;

        /* [task#7] Is this a camera-facing billboard mesh (header tag 1/2)? */
        int dbg_is_bb = (mesh->texture_page_id == 1 || mesh->texture_page_id == 2);
        if (dbg_is_bb) s_dbg_bb_seen++;

        /* Frustum cull via bounding sphere — bounding center is already in
           render-float world space (original reads +0x10/14/18 directly,
           no origin offset added) [CONFIRMED @ 0x42dcad] */
        float cx = mesh->bounding_center_x;
        float cy = mesh->bounding_center_y;
        float cz = mesh->bounding_center_z;
        float r  = mesh->bounding_radius;

        /* Validate bounding data isn't NaN/Inf */
        if (r != r || r < 0.0f) continue;
        if (cx != cx || cy != cy || cz != cz) continue;

        /* [DRAG STADIUM EXTEND] In a drag race the baked stadium scenery is a
         * STRAIGHT (dl 0..34, bc_z down to ~-193265) capped by a CURVED oval end
         * (dl 35, bc_z ~-198054) then bare ground tiles (bc_z <-204000). Once the
         * drag is lengthened the straight runs past dl 34, so the curved cap + back
         * stands + tiles would sit mid-track. Drop everything past the straight
         * (bc_z < -195000) during the NORMAL walk (s_dl_z_offset==0); the tiled
         * stadium-block copies carry s_dl_z_offset!=0 so they bypass this and
         * re-enclose the extension cleanly. */
        if (g_td5.drag_race_enabled && s_dl_z_offset == 0.0f && cz < -195000.0f)
            continue;

        /* [DRAG FINISH GANTRY] Suppress the finish-line gantry at its ORIGINAL
         * position (~span 204) during the normal walk — it's the FINISH BANNER, which
         * shouldn't sit mid-strip. That leaves a hole (the gantry bundles the road
         * there), so td5_render_drag_stadium_extension re-fills that exact spot with a
         * plain stadium block (no banner); the banner itself is re-drawn only at the
         * relocated finish by td5_render_drag_finish_line (s_dl_z_offset!=0). */
        if (g_td5.drag_race_enabled && s_dl_z_offset == 0.0f && mesh == s_drag_gantry_mesh)
            continue;

        /* [DRAG BANNER] One-sided cull the drag FINISH gantry (dl26): a double-sided
         * road-spanning panel whose mirror-wound back face garbles the "FINISH" text
         * under CullMode=NONE. Per-mesh so it never leaks onto neighbouring stadium/
         * fence geometry that shares its texture pages. */
        s_drag_gantry_cull = (g_td5.drag_race_enabled && mesh == s_drag_gantry_mesh) ? 1 : 0;

        /* [#20 HK reverse] DELIBERATE DEVIATION (user-requested): remove the building
         * standing in the Hong Kong REVERSE racing line (models entry 509 sub 8/10/11,
         * matched by EXACT bounding centre). Each of those submeshes spans from road
         * level up to the roof, so instead of dropping them whole (which holed the
         * road) we set a clip height: clip_and_submit_polygon then drops their WALL/
         * ROOF faces and KEEPS their road-level faces. Neighbours (different centres)
         * and the road are untouched. HK (level 11) reverse only; forward keeps it. */
        s_hk_clip_y = 0.0f;
        if (g_active_td6_level == 11 && g_td5.reverse_direction && cy > 5000.0f) {
            static const float hk_bldg[3][2] = {
                { 411028.0f, 1731209.0f }, { 416336.0f, 1725277.0f }, { 413088.0f, 1725313.0f } };
            int bi;
            for (bi = 0; bi < 3; bi++) {
                float dbx = cx - hk_bldg[bi][0], dbz = cz - hk_bldg[bi][1];
                if (dbx * dbx + dbz * dbz < 350.0f * 350.0f) { s_hk_clip_y = 3500.0f; break; }
            }
        }

        /* [task#7] One-shot dump of the first few billboard meshes' bounding
         * centres: clustered near (0,0,0) == the stale origin-fold asset bug
         * (trees piled at world origin -> culled everywhere but the start);
         * spread out == the converter folded origins correctly. */
        if (dbg_is_bb) {
            static int s_bb_dump = 0;
            if (s_bb_dump < 8) {
                TD5_LOG_I(LOG_TAG,
                    "BB_TREE_MESH tag=%d bc=(%.1f,%.1f,%.1f) origin_raw=(%.1f,%.1f,%.1f) r=%.1f",
                    (int)mesh->texture_page_id, cx, cy, cz,
                    mesh->origin_x, mesh->origin_y, mesh->origin_z, r);
                s_bb_dump++;
            }
        }

        {
            static int s_span_diag = 0;
            if (s_span_diag < 5) {
                float ddx = cx - s_camera_pos[0];
                float ddy = cy - s_camera_pos[1];
                float ddz = cz - s_camera_pos[2];
                float dist = ddx*ddx + ddy*ddy + ddz*ddz;
                TD5_LOG_I(LOG_TAG,
                    "SPAN_MESH bc=(%.1f,%.1f,%.1f) origin_raw=(%.1f,%.1f,%.1f) r=%.1f cam_dist2=%.0f",
                    cx, cy, cz,
                    mesh->origin_x, mesh->origin_y, mesh->origin_z,
                    r, dist);
                s_span_diag++;
            }
        }

        /* [round VB] roof probe for the RT-off sun-shadow pass, BEFORE the frustum
         * cull: the roof right over the eye is usually outside the view. */
        if (encl_on && !dbg_is_bb) {
            const uint64_t t0 = shadow_encl_log() ? td5_plat_time_us() : 0;
            shadow_encl_consider(mesh, cx, cy, cz + s_dl_z_offset, r, s_dl_z_offset);
            if (t0) { s_encl_us += td5_plat_time_us() - t0; s_encl_calls++; }
        }

        if (!td5_render_is_sphere_visible(cx, cy, cz + s_dl_z_offset, r)) {
            if (dbg_is_bb) s_dbg_bb_culled++;   /* [task#7] */
            continue;
        }

#ifndef TD5RE_RELEASE
        /* [PICK] Offer this visible mesh to the dev free-cam geometry picker.
         * Gated so it costs nothing unless the free camera is flying. */
        if (td5_pick_collecting())
            td5_pick_consider(block, i, mesh, cx, cy, cz + s_dl_z_offset, r);
#endif

        /* Build world-to-view basis from mesh origin — origin is in integer-
           coordinate space, must scale by 1/256 to match camera (render-float
           space) before subtraction [CONFIRMED @ 0x42d954-0x42d97a] */
        TD5_Vec3f origin;
        origin.x = mesh->origin_x * (1.0f / 256.0f);
        origin.y = mesh->origin_y * (1.0f / 256.0f);
        origin.z = mesh->origin_z * (1.0f / 256.0f) + s_dl_z_offset;  /* [DRAG STADIUM EXTEND] */

        /* [LONDON START BANNER 2026-06-23] Re-centre a TD6 banner gantry's OVERHEAD
         * panels over the road. The gantry mesh bundles the overhead banner (Y~2500-
         * 4000) with a ground start-plaza (pages 12/13 at Y~0); only the overhead
         * panels are mis-placed, so we shift ONLY those (via s_banner_vshift_x in
         * the vertex transform, Y-gated) and leave the ground plaza where it sits —
         * shifting the whole mesh dragged the plaza off the road. The shift is one
         * common delta = (road-centre X at the gantry's span) - (gantry group-centre
         * X), so a split START gantry's two half-panels keep their separation.
         * FINISH/checkpoints already sit over their road (group==road -> ~0, skipped).
         * The +/-50000 window rejects a pathological span mis-match (the far-end road
         * can sit ~1e6 units away) so a banner can never be flung off the map. */
        s_banner_vshift_x = 0.0f;
        if (s_banner_align && g_active_td6_level > 0 && td6_mesh_uses_banner_page(mesh)) {
            float gx = td6_banner_group_center_x(block, count,
                                                 mesh->bounding_center_z,
                                                 mesh->bounding_center_x);
            float rx = 0.0f;
            if (td6_banner_roadcenter_x(gx, mesh->bounding_center_z, &rx)) {
                float bdx = rx - gx;
                if (bdx > -50000.0f && bdx < 50000.0f && (bdx > 1.0f || bdx < -1.0f)) {
                    s_banner_vshift_x = bdx;
                    if (s_banner_align_log < 16) {
                        TD5_LOG_I(LOG_TAG,
                            "banner align: lvl=%d gantry_z=%.0f group_x=%.0f road_x=%.0f dx=%.0f (overhead panels only)",
                            g_active_td6_level, mesh->bounding_center_z,
                            gx, rx, bdx);
                        s_banner_align_log++;
                    }
                }
            }
        }

        td5_render_load_translation(&origin);

        /* Billboard meshes (trees/signs/street-lights): replace rotation with
         * the yaw-stripped camera basis so the quad faces the camera
         * horizontally while still tilting with pitch/roll.
         * [CONFIRMED @ 0x00431296 raw 66 8b 46 02]: original reads
         * `MOV AX, [ESI+0x02]` and tests `==1 || ==2` to take the billboard
         * branch which calls LoadRenderRotationMatrix(&g_cameraBasisMatrix_m11).
         * In TD5_MeshHeader the int16 at byte offset 2 is currently named
         * `texture_page_id`, but per-mesh texture binding is done from the
         * per-primitive cmd->texture_page_id, not this field — the mesh
         * header field is the billboard tag.
         * We load g_cameraSecondaryUnscaled (snapshot of g_cameraSecondary
         * BEFORE FinalizeCameraProjectionMatrices applies inv_proj*fov_factor)
         * because s_camera_basis above is also the unscaled g_cameraBasis.
         * Loading the SCALED g_cameraSecondary into the rotation slot of
         * s_render_transform mixes coordinate spaces and collapses every
         * billboard quad off-screen. */
        int billboard_tag = (int)mesh->texture_page_id;
        /* [GEO SIGNALS] A traffic-light lens is an ordinary additive
         * camera-facing billboard (tag 2) that also carries WHICH lamp it is.
         * Normalising the tag here is the whole render-side cost of the
         * feature; the colour write below is the rest.
         *
         * SAFE TO CLAIM 4..6, MEASURED not assumed: a scan of every shipped
         * level's models.bin (31 levels, 20748 mesh headers, walked with
         * td5_track_parser.c's own format-A/B autodetect) found tags 0, 1 and
         * 2 ONLY -- 10948 / 9247 / 553, nothing else. A mesh can therefore
         * carry a tag in this range only if the geo signal emitter wrote it,
         * and the branch needs no further gate. An earlier draft also required
         * a geo place to be loaded; that was dropped because it would make a
         * geo level090 raced with TD5RE_GEO_PLACE unset fall through to the
         * non-billboard path and draw the lenses as stray flat quads. */
        int signal_phase = -1;
        int signal_cross = 0;    /* [R1022 S] lamp of the cross-street head */
        int signal_digit = -1;   /* [R1022 S] countdown digit: 0 tens, 1 ones */
        if (billboard_tag >= TD5_MESH_TAG_SIGNAL_LAMP &&
            billboard_tag <  TD5_MESH_TAG_SIGNAL_LAMP + TD5_GEO_SIGNAL_PHASES) {
            signal_phase = billboard_tag - TD5_MESH_TAG_SIGNAL_LAMP;
            billboard_tag = 2;
        } else if (billboard_tag >= TD5_MESH_TAG_SIGNAL_CROSS &&
                   billboard_tag <  TD5_MESH_TAG_SIGNAL_CROSS + TD5_GEO_SIGNAL_PHASES) {
            signal_phase = billboard_tag - TD5_MESH_TAG_SIGNAL_CROSS;
            signal_cross = 1;
            billboard_tag = 2;
        } else if (billboard_tag >= TD5_MESH_TAG_SIGNAL_DIGIT &&
                   billboard_tag <  TD5_MESH_TAG_SIGNAL_DIGIT + TD5_GEO_SIGNAL_DIGITS) {
            signal_digit = billboard_tag - TD5_MESH_TAG_SIGNAL_DIGIT;
            billboard_tag = 2;
        }
        if (billboard_tag == 1 || billboard_tag == 2) {
            s_dbg_bb_drawn++;   /* [task#7] reached the camera-facing branch */
            /* per-pane billboard basis (baked from g_cameraSecondaryUnscaled in
             * td5_render_bake_camera) — reading the shared global here would make
             * all threaded panes orient billboards with the last pane's camera. */
            td5_render_push_transform();
            td5_render_load_rotation((const TD5_Mat3x3 *)s_camera_secondary);
            td5_render_transform_mesh_vertices(mesh);

            /* [GEO SIGNALS] The lamp's colour IS its state. The generator
             * writes three identical white glow quads and tags them 0/1/2;
             * which one reads as lit is decided here, per frame, from a wall
             * clock in td5_geo_signals.c. Writing the workspace copy (the same
             * place TD5RE_BILLBOARD_DEBUG writes) rather than the asset means
             * nothing is mutated at load and the cycle can run backwards,
             * pause, or be read by two panes in the same frame without any
             * shared state. Cosmetic in the strict sense: no simulation code
             * can observe this value, so a RaceTrace CSV is unaffected. */
            if (signal_phase >= 0) {
                const uint32_t lamp = signal_cross
                    ? td5_geo_signal_cross_colour(signal_phase)
                    : td5_geo_signal_lamp_colour(signal_phase);
                const int vc = mesh->total_vertex_count;
                if (g_rs->vtx_work && vc > 0 && vc <= g_rs->vtx_work_cap) {
                    for (int vi = 0; vi < vc; vi++)
                        g_rs->vtx_work[vi].lighting = lamp;
                }
            }
            /* [ROUND 1022 S] COUNTDOWN DIGIT. The renderer cannot swap a
             * texture page per frame, but a digit quad does not need to: every
             * digit lives on ONE atlas page and the quad's UVs pick the cell.
             * The workspace copy of the 4 vertices is rewritten here (corner
             * order is the billboard emitter's: near-bottom, far-bottom,
             * far-top, near-top = (u0,v1) (u1,v1) (u1,v0) (u0,v0)); the
             * asset is never touched. Blank (tens of a 1-digit value, or the
             * green-to-red amber) is a black diffuse, which on the opaque
             * display page is the same black as the box around it. */
            if (signal_digit >= 0) {
                const int vc = mesh->total_vertex_count;
                if (g_rs->vtx_work && vc == 4 && vc <= g_rs->vtx_work_cap) {
                    unsigned int rgb = 0xFF000000u;
                    const int val = td5_geo_signal_countdown(&rgb);
                    int d = -1;
                    if (val >= 0) {
                        if (signal_digit == 0) d = (val >= 10) ? (val / 10) % 10 : -1;
                        else                   d = val % 10;
                    }
                    if (d < 0) {
                        for (int vi = 0; vi < 4; vi++)
                            g_rs->vtx_work[vi].lighting = 0xFF000000u;
                    } else {
                        const float cu = (float)(d % TD5_GEO_DIGIT_COLS) * (float)TD5_GEO_DIGIT_CELL_W;
                        const float cv = (float)(d / TD5_GEO_DIGIT_COLS) * (float)TD5_GEO_DIGIT_CELL_H;
                        /* half a texel in from the cell edge: LINEAR + WRAP
                         * must never reach the neighbouring cell */
                        const float u0 = (cu + 0.5f) / 64.0f;
                        const float u1 = (cu + (float)TD5_GEO_DIGIT_CELL_W - 0.5f) / 64.0f;
                        const float v0 = (cv + 0.5f) / 64.0f;
                        const float v1 = (cv + (float)TD5_GEO_DIGIT_CELL_H - 0.5f) / 64.0f;
                        g_rs->vtx_work[0].tex_u = u0; g_rs->vtx_work[0].tex_v = v1;
                        g_rs->vtx_work[1].tex_u = u1; g_rs->vtx_work[1].tex_v = v1;
                        g_rs->vtx_work[2].tex_u = u1; g_rs->vtx_work[2].tex_v = v0;
                        g_rs->vtx_work[3].tex_u = u0; g_rs->vtx_work[3].tex_v = v0;
                        for (int vi = 0; vi < 4; vi++)
                            g_rs->vtx_work[vi].lighting = rgb;
                    }
                }
            }
            /* Skip runtime vertex-lighting recompute for billboard meshes.
             * RenderTrackSpanDisplayList @ 0x00431270 only calls
             * TransformAndQueueTranslucentMesh which transforms XYZ only.
             * Per-vertex intensity comes from the asset's baked values
             * (pre-dimmed for type-3 additive billboards by
             * td5_track_dim_additive_billboard_meshes at track load). */

            /* [DIAGNOSTIC] TD5RE_BILLBOARD_DEBUG=1 (default off): render the tree
             * quads OPAQUE + solid magenta — bind the 1x1 white page (page 899,
             * type-0 => OPAQUE_LINEAR, no alpha-key discard) via tex_page_override
             * and overwrite the just-transformed workspace verts' diffuse with an
             * opaque colour (high alpha byte skips the flush colour-LUT remap).
             * This isolates GEOMETRY from TEXTURE/ALPHA: if solid magenta quads
             * appear where trees should be, the geometry/transform/cull is sound
             * and any remaining invisibility is texture/alpha; if STILL nothing,
             * the quads are collapsed/culled (geometry). Pair with
             * TD5RE_BILLBOARD_TREE_FIX to confirm the camera_secondary root
             * cause: FIX=0+DEBUG=1 stays blank (collapsed), FIX=1+DEBUG=1 shows
             * solid quads (basis now valid). */
            int bb_dbg_restore_override = g_rs->tex_page_override;
            if (s_bb_debug_solid) {
                int vc = mesh->total_vertex_count;
                if (g_rs->vtx_work && vc > 0 && vc <= g_rs->vtx_work_cap) {
                    for (int vi = 0; vi < vc; vi++)
                        g_rs->vtx_work[vi].lighting = 0xFFFF00FFu; /* opaque magenta (ARGB) */
                }
                g_rs->tex_page_override = 899; /* SHARED_PAGE_WHITE: 1x1 opaque white */
            }

            /* [foliage AA] Mark this billboard so its type-1 cutout pages promote to
             * TRANSLUCENT_ANISO (blend + alpha_ref 0x80) and get wrapper edge-AA.
             * Scoped to the billboard draw only; restored right after so no world
             * geometry is affected. */
            int bb_prev_aa = s_bb_foliage_aa;
            if (foliage_billboard_aa_enabled())
                s_bb_foliage_aa = 1;

            td5_render_prepared_mesh(mesh);

            s_bb_foliage_aa = bb_prev_aa;

            if (s_bb_debug_solid)
                g_rs->tex_page_override = bb_dbg_restore_override;

            s_debug_span_meshes_submitted++;
            td5_render_pop_transform();
        } else {
            td5_render_transform_mesh_vertices(mesh);
            /* TD6 override tracks have no faithful lighting zones -> set a fixed
             * daylight basis so de-indexed geometry isn't flat-dark. Faithful
             * tracks (override 0) keep the per-span zone lighting untouched. */
            if (g_active_td6_level > 0)
                td5_render_set_override_daylight();
            /* [DYNAMIC LIGHTS] track verts are world-space offset by `origin`
             * (model rotation identity), so the light basis is origin + no rot. */
            { float lbo[3] = { origin.x, origin.y, origin.z };
              td5_render_set_light_basis(lbo, NULL); }
            td5_render_compute_vertex_lighting(mesh, -1);   /* track mesh: no tint */
            td5_render_prepared_mesh(mesh);
            s_debug_span_meshes_submitted++;
        }
    }
    s_hk_clip_y = 0.0f;   /* [#20 HK reverse] don't leak the building clip into vehicles/other */
    s_td6_banner_remap_active = 0;  /* [reverse banners] level-geometry pass only */
    s_level_pass_active = 0;        /* [banners] one-sided cull off outside level geometry */
    s_banner_vshift_x = 0.0f;       /* [START-banner align] never leak into sky/car/other mesh transforms */
    s_drag_road_scale = 1.0f;       /* [DRAG WIDE ROAD] never leak the lateral widen into car/sky/HUD */
    s_drag_gantry_cull = 0;         /* [DRAG BANNER] one-sided cull is gantry-mesh only */

    if ((s_debug_dl_calls % 500) == 1) {
        TD5_LOG_I(LOG_TAG,
            "mesh filter: calls=%d accept=%d rej_ptr=%d rej_cnt=%d "
            "rej_off=%d rej_blob=%d",
            s_debug_dl_calls, s_debug_accept, s_debug_reject_ptr,
            s_debug_reject_counts, s_debug_reject_offsets, s_debug_reject_blob);
        /* [task#7] billboard-tree reachability. seen=0 -> NO tag-1/2 meshes in
         * the stream (asset/converter problem, not render). seen>0 & drawn~=seen
         * -> they DO reach the camera-facing branch (render path OK). culled
         * dominating seen -> frustum-culled (suspect stale origin-fold piling
         * them at world origin; see BB_TREE_MESH bc dumps above). */
        TD5_LOG_I(LOG_TAG,
            "billboard-tree(tag1/2): seen=%d culled=%d drawn=%d",
            s_dbg_bb_seen, s_dbg_bb_culled, s_dbg_bb_drawn);
    }
}

/* [ARCH-DIVERGENCE: per-vertex global write -> batched transform call;
 *  Phase 5(d) L5 audit 2026-05-21]
 *   Orig TransformAndQueueTranslucentMesh @ 0x0043DCB0 inlines a per-vertex
 *   3x4 matrix*vec3 + translation loop into g_currentRenderTransform-relative
 *   view positions (writing pfVar10[3..5] = transformed XYZ at +0x0C..+0x14
 *   stride 0xB), then calls QueueTranslucentPrimitiveBatch for each cmd in
 *   sequence. Port splits this into two phases (transform_mesh_vertices for
 *   the per-vertex pass, then this function for the per-cmd queue/dispatch
 *   pass). RenderPreparedMeshResource (orig 0x004314B0) ends up sharing this
 *   port function since both walk the same per-cmd dispatch table. Same
 *   3x4 matrix math + same cmd dispatch table; the orig's interleaved
 *   transform/queue is decoupled cleanly for port. */
void td5_render_prepared_mesh(TD5_MeshHeader *mesh)
{
    /*
     * RenderPreparedMeshResource (0x4314B0):
     * Iterates the mesh command list, dispatching each through the 7-entry
     * translucent dispatch table.
     *
     * Commands consume vertices sequentially from the vertex buffer.
     * Each command's tri_count and quad_count determine how many verts
     * it consumes: tri_count*3 + quad_count*4.
     */
    if (!mesh) return;
    s_debug_prepared_mesh_calls++;

    int cmd_count = mesh->command_count;
    TD5_PrimitiveCmd *cmds = mesh->commands;
    TD5_MeshVertex *base_verts = mesh->vertices;
    if (!cmds || !base_verts || cmd_count <= 0) return;
    if (cmd_count > 4096 || mesh->total_vertex_count > 65536) return;

    /* Validate pointers are accessible (within models blob or heap) */
    if ((uintptr_t)cmds < 0x10000u || (uintptr_t)base_verts < 0x10000u) return;

    /* Running vertex offset: commands consume vertices sequentially.
     * If vertex_data_ptr is 0, use the running offset from base_verts. */
    int vert_cursor = 0;

    for (int i = 0; i < cmd_count; i++) {
        TD5_PrimitiveCmd *cmd = &cmds[i];
        int opcode = cmd->dispatch_type;

        /* Bounds check dispatch opcode */
        if (opcode < 0 || opcode > 6) {
            static int s_bad_opcode_count = 0;
            if (s_bad_opcode_count < 20) {
                TD5_LOG_W(RENDER_LOG_TAG, "Invalid mesh dispatch opcode %d (occurrence %d)",
                          opcode, ++s_bad_opcode_count);
            }
            continue;
        }

        /* If vertex_data_ptr is 0, point to running cursor position.
         * For MODELS.DAT meshes, vertex_data_ptr is typically 0 and the
         * renderer uses a sequential cursor.  If non-zero, it may be
         * an unrelocated relative offset from the mesh header — relocate
         * it on the fly if it looks like a small offset rather than an
         * absolute pointer. */
        {
            TD5_MeshVertex *cmd_verts = base_verts;
            int verts_needed = cmd->triangle_count * 3 + cmd->quad_count * 4;

            if (cmd->vertex_data_ptr != 0) {
                uintptr_t vp = (uintptr_t)cmd->vertex_data_ptr;
                if (vp < 0x10000u) {
                    /* Looks like a relative offset — relocate from mesh base */
                    cmd_verts = (TD5_MeshVertex *)((uint8_t *)mesh + vp);
                    if (!td5_track_is_ptr_in_blob(cmd_verts, sizeof(TD5_MeshVertex)))
                        continue;
                } else if (td5_track_is_ptr_in_blob((void *)vp, sizeof(TD5_MeshVertex))) {
                    cmd_verts = (TD5_MeshVertex *)vp;
                } else {
                    continue; /* bad pointer, skip command */
                }
            } else if (vert_cursor > 0) {
                cmd_verts = base_verts + vert_cursor;
            }

            /* Bounds check: don't read past total vertex count */
            if (cmd->vertex_data_ptr == 0 &&
                vert_cursor + verts_needed > mesh->total_vertex_count) {
                break; /* out of vertices */
            }

            /* Dispatch through table with correct vertex pointer.
             * [parallel-build] Rebase blob-derived pointers into this pane's
             * vertex workspace (where transform/lighting wrote the runtime
             * fields); out-of-range pointers pass through unchanged. The
             * per-pane texture override serves the reflection overlay, which
             * previously patched the SHARED blob command list in place. */
            /* [x64 Stage 3] The resolved vertex address is carried in a runtime
             * TD5_PrimitiveCmdRT rather than stuffed back into the disk
             * record's 32-bit vertex_data_ptr, which truncated on x86_64. The
             * resolution above is unchanged, so this is inert on i686. */
            TD5_PrimitiveCmdRT patched;
            patched.dispatch_type   = cmd->dispatch_type;
            patched.texture_page_id = cmd->texture_page_id;
            patched.triangle_count  = cmd->triangle_count;
            patched.quad_count      = cmd->quad_count;
            patched.vertices        = rs_vtx_rebase(cmd_verts);
            if (g_rs->tex_page_override >= 0)
                patched.texture_page_id = (int16_t)g_rs->tex_page_override;
            else if (s_td6_banner_remap_active)
                patched.texture_page_id =
                    (int16_t)td6_reverse_banner_page(patched.texture_page_id);
            s_dispatch_table[opcode](&patched, rs_vtx_rebase(base_verts));

            /* Advance running cursor by vertices consumed */
            if (cmd->vertex_data_ptr == 0) {
                vert_cursor += verts_needed;
            }
        }

        /* After dispatch: if we have accumulated geometry, flush */
        if (s_imm_vert_count > 0 && s_imm_index_count > 0 &&
            s_imm_index_count >= IMMEDIATE_MAX_INDICES - 12) {
            flush_immediate_internal();
        }
    }

    /* Flush any remaining geometry from this mesh */
    flush_immediate_internal();
}

/* [round I IB2 item 1] Forget every slot's car mesh before a race loads its cars. A slot this race does not load (the
 * empty racer slots of a 2-car drag, a smaller field) kept the previous race's mesh pointer, so its suspension
 * envelope, wheel probes and shadow came from another race's car (and the pointer may name freed level memory). */
void td5_render_clear_vehicle_meshes(void)
{
    memset(s_vehicle_meshes, 0, sizeof(s_vehicle_meshes));
}

/* [round I IB3 item 5] per-race render state that is not a mesh: the shadow roof probe's smoothed fade (wall-clock
 * smoothing, kept across races, so v4-tunnel-no-shadow-rt run after the five fc3-pool RT races read 0.85 where it
 * reads 0.9 alone) and its last answer per pane. */
void td5_render_race_state_reset(void)
{
    s_render_race_gen++;
    memset(s_encl_q_valid, 0, sizeof s_encl_q_valid);
}

void td5_render_set_vehicle_mesh(int slot, TD5_MeshHeader *mesh)
{
    if (slot < 0 || slot >= TD5_ACTOR_MAX_TOTAL_SLOTS)
        return;

    s_vehicle_meshes[slot] = mesh;
    s_vehicle_tint[slot] = 0;   /* default white; game re-sets it for TD6 player car */
    s_vehicle_is_td6[slot] = 0; /* asset loader re-sets it for a transcoded TD6 mesh */
    g_vehicle_taillight_valid[slot] = 0; /* [S23] loader re-sets TD6 authored CAR_LIGHTS */
}

TD5_MeshHeader *td5_render_get_vehicle_mesh(int slot)
{
    if (slot < 0 || slot >= TD5_ACTOR_MAX_TOTAL_SLOTS)
        return NULL;

    return s_vehicle_meshes[slot];
}

/* [POLICE rewrite 2026-06-19] The dedicated police mesh drawn over cop slots
 * (set once per race by td5_game from td5_asset_load_cop_mesh; NULL = none, cops
 * then draw their ordinary traffic mesh). */
static TD5_MeshHeader *s_cop_mesh = NULL;
void td5_render_set_cop_mesh(TD5_MeshHeader *mesh) { s_cop_mesh = mesh; }

/* When set, td5_render_apply_page_blend_preset skips its preset override so
 * the caller-installed TD5_PRESET_SKY (z_test=1, z_write=0) survives the
 * batch flush. Without this, the page-type→preset remap inside
 * flush_immediate_internal silently rewrites the sky's depth state to
 * OPAQUE_LINEAR (z_write=1), which makes the dome occlude distant track.
 *
 * Definition lives here — ABOVE the writer in td5_render_actors_for_view —
 * so the file-scope static is in scope at the first reference. C requires
 * file-scope identifiers to be declared before first use; upstream commit
 * 994ab68 placed it below the writer, which fails to compile. The reader
 * (td5_render_apply_page_blend_preset) appears even later and remains
 * correctly in scope. */
/* s_in_sky_draw moved to RenderScratch (Phase B Stage 1). */

/* Custom-track STRIP-ribbon render fallback (defined below, near the debug-line
 * helpers it reuses). Draws the collision ribbon as a solid road when a level
 * has no MODELS.DAT mesh table. */
/* td5_render_fallback_strip_ribbon: defined in td5_render.c (seam header decl). */
/* [DRAG STADIUM EXTEND] Re-render the real finish gantry (MODELS.DAT dl 26 sub 0) at
 * the relocated drag finish span (defined later, near the finish helpers). */
/* td5_render_drag_finish_line: defined in td5_render.c (seam header decl). */

/* Read display-list entry N's first sub-mesh bounding-centre Z (render-float =
 * the 24.8 world coord / 256). Returns 1 on success. */
static int td5_render_dl_first_bcz(int idx, float *out_z)
{
    const TD5_SpanDisplayList *e = td5_track_get_display_list_entry(idx);
    TD5_MeshHeader *m;
    if (!e || e->count < 1 || !e->meshes) return 0;
    m = e->meshes[0];
    if (!m || !td5_track_is_valid_mesh_ptr(m)) return 0;
    *out_z = m->bounding_center_z;
    return 1;
}

/* [DRAG STADIUM EXTEND 2026-06-29] The drag strip is a straight inside an oval
 * stadium whose baked scenery (road + grandstands, MODELS.DAT dl 0..35) ends at
 * world-Z ~-198000 (~span 240); past it only bare ground tiles exist. When the
 * drag is lengthened to use the road beyond that, the extension looks orphaned.
 * Here we TILE a clean mid-stadium block (dl 18 = road+stands together) down the
 * extension by repeatedly drawing it shifted in Z (s_dl_z_offset), so the longer
 * straight stays enclosed. The per-block frustum cull (which now also honours
 * s_dl_z_offset) draws only the 2-3 copies near the camera. Drag-only. */
void td5_render_drag_stadium_extension(void)
{
    const TD5_SpanDisplayList *tmpl, *cap;
    TD5_MeshHeader *m;
    float tz, step, stride, T, seam_z, last_T, cap_z = 0.0f;
    /* [DRAG DISTANCE 2026-06-30] End the stadium near the CHOSEN finish, not always
     * at the strip end — otherwise a SHORT/MEDIUM race had stadium running far past
     * the finish (to the EPIC extent). Tile only to the finish span (+ ~30 spans of
     * stadium run-off), clamped so it never overshoots the strip end. For SHORT/
     * MEDIUM the finish sits inside the original stadium, so this lands shallower
     * than the seam and the loop below does not run (the vanilla ~span-240 stadium
     * + its back-cap stands; the original cap is still replaced near span 243). */
    float EXTEND_END_Z = -286000.0f;           /* fallback = base strip end (~span 298) */
    {
        int cpc = td5_game_get_minimap_checkpoint_count();
        int lx, ly, lz;
        int last_span = g_td5.track_span_ring_length - 2;  /* true strip end (moves with the lengthened strip) */
        int lln = (last_span > 1) ? td5_track_span_lane_count_at(last_span) : 1;
        float strip_end_z = -286000.0f;
        if (lln < 1) lln = 1;
        if (last_span > 1 && td5_track_get_span_lane_world(last_span, lln / 2, &lx, &ly, &lz))
            strip_end_z = (float)lz / 256.0f;
        if (cpc > 0) {
            int fspan = td5_game_get_minimap_checkpoint_span(cpc - 1);
            int fx, fy, fz, lanes = td5_track_span_lane_count_at(fspan);
            if (lanes < 1) lanes = 1;
            if (fspan >= 1 && td5_track_get_span_lane_world(fspan, lanes / 2, &fx, &fy, &fz))
                EXTEND_END_Z = (float)fz / 256.0f - 47000.0f;   /* ~30 spans past finish */
        }
        /* Never tile past the strip's REAL end — but that end now MOVES with the
         * lengthened LONG/EPIC strip. The old hardcoded -286000 floor capped the
         * stands at the original span-298 end, leaving the inserted road bare. */
        if (EXTEND_END_Z < strip_end_z) EXTEND_END_Z = strip_end_z;
        { static int sl = 0; if ((sl++ % 120) == 0)
            TD5_LOG_I(LOG_TAG, "drag extend bounds: finish_cp=%d strip_last=%d strip_end_z=%.0f end_z=%.0f",
                      (cpc > 0) ? td5_game_get_minimap_checkpoint_span(cpc - 1) : -1,
                      last_span, strip_end_z, EXTEND_END_Z); }
    }
    int copies = 0;
    static int s_frame = 0;
    int do_log = ((s_frame++ % 120) == 0);

    if (!g_td5.drag_race_enabled) return;

    tmpl = td5_track_get_display_list_entry(18);  /* clean mid-stadium block */
    if (!tmpl || tmpl->count < 1 || !tmpl->meshes) return;
    m = tmpl->meshes[0];
    if (!m || !td5_track_is_valid_mesh_ptr(m)) return;
    tz = m->bounding_center_z;

    /* Per-block Z length. Measure over a WIDE span of straight blocks so per-block
     * jitter averages out — (bc_z[10] - bc_z[30]) / 20 — which is more reliable than
     * a single adjacent pair. Fall back to dl18/19, then the measured ~6029. */
    step = 6029.0f;
    {
        float z10, z30, za, zb;
        if (td5_render_dl_first_bcz(10, &z10) && td5_render_dl_first_bcz(30, &z30)) {
            float d = (z10 - z30) / 20.0f;       /* bc_z decreases down-track */
            if (d > 1500.0f && d < 20000.0f) step = d;
        } else if (td5_render_dl_first_bcz(18, &za) && td5_render_dl_first_bcz(19, &zb)) {
            float d = za - zb; if (d < 0.0f) d = -d;
            if (d > 1500.0f && d < 20000.0f) step = d;
        }
    }

    /* Inter-tile stride: a hair SHORTER than the true block length so consecutive
     * tiles overlap ~8% and can never accumulate a hairline gap down the row. */
    stride = step * 0.92f;

    /* Seam: dl 34 is the LAST original straight block (curved cap dl 35 suppressed).
     * START THE FIRST TILE ON TOP of dl 34 — half a block UP-track of its centre
     * (seam_z + step*0.5) — so the first tiled block double-covers the seam region
     * instead of butting it. The tiles are identical grandstand geometry, so the
     * overlap is visually invisible while a gap is not; bias hard toward overlap. */
    seam_z = -193265.0f;
    td5_render_dl_first_bcz(34, &seam_z);

    last_T = seam_z;
    for (T = seam_z + step * 0.5f; T > EXTEND_END_Z; T -= stride) {
        s_dl_z_offset = T - tz;                 /* shift template to T */
        td5_render_span_display_list(tmpl);
        last_T = T;
        if (do_log && copies < 8)
            TD5_LOG_I(LOG_TAG, "drag tile[%d] z=%.0f (off=%.0f)", copies, T, T - tz);
        if (++copies > 240) break;              /* safety bound — high for the lengthened
                                                 * LONG/EPIC strip; off-screen copies are
                                                 * frustum-culled inside the dispatch */
    }

    /* [DRAG FINISH GANTRY] The gantry block (dl 26) is suppressed at span ~204 in the
     * normal walk (it crosses the road as an overhead banner — unwanted mid-strip),
     * leaving a NOTCH in the otherwise-continuous tall banner walls. The gantry
     * footprint is ~1.5 blocks wide and is NOT centred between dl 25 and dl 27 (the
     * dl 26->dl 27 gap is ~9k units, far more than dl 25->dl 26), so a single fill
     * block left a sliver. TILE the adjacent original block (dl 27) across the WHOLE
     * dl 25 .. dl 27 span with the same overlapping stride the main extension uses, so
     * the banner walls are continuous with no gap and match the surrounding stadium
     * EXACTLY. Gated on s_drag_gantry_mesh (gantry identified => being suppressed) so
     * there is no 1-frame double-draw before the suppress kicks in. */
    if (s_drag_gantry_mesh) {
        const TD5_SpanDisplayList *adj = td5_track_get_display_list_entry(27);
        float z25 = 0.0f, z27 = 0.0f;
        if (adj && td5_render_dl_first_bcz(25, &z25) && td5_render_dl_first_bcz(27, &z27)) {
            float f; int nf = 0;
            for (f = z25; f >= z27 && nf < 6; f -= stride, nf++) {
                s_dl_z_offset = f - z27;
                td5_render_span_display_list(adj);
            }
            { static int sfl = 0; if ((sfl++ % 120) == 0)
                TD5_LOG_I(LOG_TAG, "drag gantry FILL(dl27 x%d): z25=%.0f z27=%.0f stride=%.0f",
                          nf, z25, z27, stride); }
        }
    }

    /* Back end-cap (dl 35, the curved oval end) butting onto the LAST tile — one
     * block past it — so the enclosure closes with no gap regardless of step. */
    cap = td5_track_get_display_list_entry(35);
    if (cap) {
        if (cap->count >= 1 && cap->meshes) {
            TD5_MeshHeader *cm = cap->meshes[0];
            if (cm && td5_track_is_valid_mesh_ptr(cm)) {
                cap_z = last_T - stride;
                s_dl_z_offset = cap_z - cm->bounding_center_z;
                td5_render_span_display_list(cap);
            }
        }
    }
    s_dl_z_offset = 0.0f;                        /* never leak into other passes */

    if (do_log)
        TD5_LOG_I(LOG_TAG,
            "drag stadium extend: tmpl_dl18 tz=%.0f step=%.0f stride=%.0f copies=%d seam=%.0f start=%.0f last=%.0f cap=%.0f",
            tz, step, stride, copies, seam_z, seam_z + step * 0.5f, last_T, cap_z);
}

/* [traffic-view-dist 2026-06-29] Multiplier on how far traffic + AI cars (and the
 * road geometry under them) stay drawn. The faithful actor render-cull window is
 * ~88 spans at the default view distance (0.65) / 128 at max — much SHORTER than
 * the terrain horizon (frustum far-cull), so cars visibly pop in/out far closer
 * than the visible road ("traffic disappears too often / pops out at short range",
 * reported in EVERY race, single-player included). This widens the actor cull AND
 * the track display-list forward/back walk by the SAME factor so traffic can never
 * float on unrendered road. Applied to faithful TD5 tracks only — the dense TD6
 * city tracks keep their perf-capped distance (td5_render.c view-distance cap).
 * Default 1.6x; TD5RE_TRAFFIC_VIEW_DIST overrides (clamped [1.0, 2.5]). The
 * matching despawn keep-distance (trf_dyn_front_keep_floor in td5_ai.c) reads the
 * SAME env var so cars always fade out beyond the render window, never on-screen. */
static float td5_render_traffic_view_mult(void)
{
    static float m = -1.0f;
    if (m < 0.0f) {
        m = td5_env_float("TD5RE_TRAFFIC_VIEW_DIST", 1.6f, 1.0f, 2.5f);
        TD5_LOG_I(LOG_TAG, "traffic_view_dist knob: TD5RE_TRAFFIC_VIEW_DIST x%.2f "
                  "(traffic/car render distance scaled %d%%)", m, (int)(m * 100.0f + 0.5f));
    }
    return m;
}

/* [CAR SHADOW] The per-view car contact-shadow loop, factored out of the actor
 * pre-pass (gates mirror the body loop). Drawn before the bodies so each body
 * overpaints the part of its own shadow that falls under it (no shadow-over-car),
 * while the spread contact penumbra on the surrounding road shows. */
/* Display pose of an actor for THIS render frame: world position (24.8 fixed
 * point, as float, no chassis lift) extrapolated by linear_velocity *
 * g_subTickFraction, plus the rotation the body is drawn with. Racers in
 * vehicle_mode 0 get the sub-tick interpolated attitude (original 0x40C1E2:
 * angles = display_angles + ang_vel * frac/256, order roll/yaw/pitch); other
 * modes use the stored physics matrix. The vertical extrapolation ignores a
 * non-physical linear_velocity_y (|vy| > 0x40000, see the countdown fix at the
 * call site). Shared by the car mesh and the headlight emitter so anything
 * attached to the car moves with the drawn body instead of the last sim tick. */
void td5_render_actor_display_pose(const TD5_Actor *actor, float out_pos[3],
                                   float out_mat[9])
{
    float frac = g_subTickFraction;
    int vy_raw = actor->linear_velocity_y;
    float vy_extrap = (vy_raw > 0x40000 || vy_raw < -0x40000)
                          ? 0.0f : (float)vy_raw * frac;
    out_pos[0] = (float)actor->world_pos.x + (float)actor->linear_velocity_x * frac;
    out_pos[1] = (float)actor->world_pos.y + vy_extrap;
    out_pos[2] = (float)actor->world_pos.z + (float)actor->linear_velocity_z * frac;

    if (actor->vehicle_mode != 0) {
        memcpy(out_mat, actor->rotation_matrix.m, 9 * sizeof(float));
    } else {
        short interp[3];
        float ifrac = frac * (1.0f / 256.0f);
        interp[0] = actor->display_angles.roll  + (short)(int)(actor->angular_velocity_roll  * ifrac + 0.5f);
        interp[1] = actor->display_angles.yaw   + (short)(int)(actor->angular_velocity_yaw   * ifrac + 0.5f);
        interp[2] = actor->display_angles.pitch + (short)(int)(actor->angular_velocity_pitch * ifrac + 0.5f);
        BuildRotationMatrixFromAngles(out_mat, interp);
    }
}

static void car_shadow_pass(int view_index, int total_actors,
                            int camera_target_slot, int camera_preset_active,
                            int actor_cull_window)
{
    int shadow_drawn = 0;
    for (int slot = 0; slot < total_actors; slot++) {
        if (s_photobooth_active) continue;  /* booth: no shadows in the preview */
        TD5_Actor *sa = td5_game_get_actor(slot);
        if (!sa || !td5_render_get_vehicle_mesh(slot))
            continue;
        /* [PER-VIEWPORT TRAFFIC] in split-screen time trial each viewport
         * renders ONLY its own traffic partition (owner == view_index);
         * -1 (shared / racer slot) renders in every view as before. */
        { int tov = td5_ai_traffic_slot_owner_vp(slot);
          if (tov >= 0 && tov != view_index) continue; }
        /* [dynamic-traffic] despawned traffic casts no shadow; a fading
         * car's shadow fades with it (alpha consumed inside the shadow
         * draw helpers via s_actor_draw_alpha). */
        int shadow_fade = td5_ai_traffic_get_draw_alpha(slot);
        /* [round F FB item 2] the time-trial ghost: a parked slot only the renderer sees. [round G GE] it casts no
         * shadow at all (a see-through copy, not a car: the ray tracer never sees it either, its TLAS is fed outside
         * the pass that poses it) */
        if (td5_replay_ghost_render_alpha(slot) >= 0)
            continue;
        if (shadow_fade == 0)
            continue;
        if (slot == camera_target_slot && camera_preset_active)
            continue;   /* bumper/interior cam: own car (incl. shadow) suppressed */
        /* [#14 2026-06-19] Skip INACTIVE racer slots (state==3) in ALL
         * modes, not just drag: an unused grid slot whose mesh is still
         * loaded was casting a shadow (and rendering a body below) as a
         * stationary "ghost" car when the race had fewer than the max
         * opponents. Traffic slots (>= base) keep their own fade gate. */
        if (slot < g_traffic_slot_base &&
            td5_game_get_slot_state(slot) == 3)
            continue;   /* inactive racer slot (was drag-only) */
        if (slot != camera_target_slot) {
            TD5_Actor *owner = td5_game_get_actor(camera_target_slot);
            if (owner) {
                int delta = (int)sa->track_span_normalized -
                            (int)owner->track_span_normalized;
                int ring = td5_track_get_ring_length();
                if (ring > 0) {
                    int half = ring / 2;
                    if (delta >  half) delta -= ring;
                    if (delta < -half) delta += ring;
                }
                int delta_abs = delta < 0 ? -delta : delta;
                if (delta_abs >= actor_cull_window)
                    continue;   /* span-distance cull (mirrors body loop) */
            }
        }
        /* [REPLAY SHADOW 2026-07-22] Suppress the shadow of a recorded
         * car whose body the frustum would cull -- the trackside replay
         * camera otherwise shows "shadows of traffic that isn't on
         * screen". Replay-only (see replay_actor_body_in_frustum). */
        if (g_replay_mode &&
            !replay_actor_body_in_frustum(sa, td5_render_get_vehicle_mesh(slot)))
            continue;
        td5_render_set_actor_draw_alpha(shadow_fade);
        render_vehicle_shadow_quad(sa);
        td5_render_set_actor_draw_alpha(255);
        shadow_drawn++;
    }
    {
        static uint32_t s_shadow_prepass_log = 0;
        if ((s_shadow_prepass_log++ % 600u) == 0u)
            TD5_LOG_I(LOG_TAG,
                      "car shadow pass: view=%d drew %d shadow(s)",
                      view_index, shadow_drawn);
    }
}

#ifndef TD5RE_RELEASE
/* [QA 2026-10-01] Per-view bitmask of actor slots whose BODY was submitted this
 * frame (slots 0..31). Written at the body dispatch below, cleared at the top of
 * each view's pass, read by td5_render_actor_was_drawn(). Dev builds only. */
static uint32_t s_actor_drawn_mask[TD5_MAX_VIEWPORTS];

int td5_render_actor_was_drawn(int view, int slot)
{
    if (view < 0 || view >= TD5_MAX_VIEWPORTS || slot < 0 || slot >= 32) return 0;
    return (s_actor_drawn_mask[view] & (1u << slot)) ? 1 : 0;
}
#endif

static void render_actors_for_view_inner(int view_index);

/* [round F FB item 2] the time-trial ghost holds its pose only inside this pass (td5_replay.h) */
void td5_render_actors_for_view(int view_index)
{
    td5_replay_ghost_render_begin();
    render_actors_for_view_inner(view_index);
    td5_replay_ghost_render_end();
}

static void render_actors_for_view_inner(int view_index)
{
    /*
     * RenderRaceActorsForView (0x40BD20):
     * Master per-view actor renderer. Iterates active actor slots and
     * renders vehicles with full transform/light/render pipeline.
     */
    int rendered_spans = 0;

#ifndef TD5RE_RELEASE
    if (view_index >= 0 && view_index < TD5_MAX_VIEWPORTS)
        s_actor_drawn_mask[view_index] = 0;
#endif

    /* View distance span-window cull.
     * Original RunRaceFrame (0x42BB2E): effective_spans = (int)((v * 0.85 + 0.15) * max_spans)
     * where max_spans = 0x40 (64) for single-screen [CONFIRMED @ InitializeRaceViewportLayout 0x0042C2B0].
     * Source port uses max_spans=128 (200% of original) so slider at 1.0 shows 2× the original max.
     * Cull window = player_span ± half_window with ring-wrap for circuit tracks.
     *
     * Original also pulls the cull-start back by −0x19 (25 entries = 100 spans)
     * at 0x42BBDF when its game-type flag (g_selectedGameType @ 0x4aaf6c) != 0.
     * The drag branch sets that flag = 1 [CONFIRMED @ 0x42AD79], so drag pulls the
     * window back 25 entries. Applied below, gated on g_td5.drag_race_enabled
     * (the only game type whose 0x4aaf6c write is confirmed). The earlier claim
     * that a "doubled max_spans" compensated for this was WRONG — VIEW_DIST_*_SPANS
     * are 64 (un-doubled), so nothing compensated: drag spawned with the near/start
     * geometry culled because the window was shifted forward and was only half as
     * deep as the original's. */
/* Asymmetric span window. The original used a symmetric ±MaxSpans window
 * (max 64 each side, single-screen), but on long Moscow-style point-to-point
 * tracks the player's perception of "view distance" is dominated by FORWARD
 * reach. Backward visibility is mostly frustum-culled anyway.
 *
 * Restored to Ghidra-confirmed original (RunRaceFrame @ 0x42BB2E):
 * gViewportLayoutMaxSpans = 0x40 (64), doubled = 128 spans single-screen.
 * Forward and back are symmetric in the original — split here as 64/64 to
 * preserve the asymmetric-window plumbing without exceeding the original
 * total of 128. */
#define VIEW_DIST_FWD_SPANS  64
#define VIEW_DIST_BACK_SPANS 64
    int player_span = 0;
    int player_branch_span = -1;
    {
        /* Use the actor assigned to this viewport for cull center.
         * In split-screen, viewport 1 follows P2 (slot 1), not P1 (slot 0).
         * [CONFIRMED @ RunRaceFrame 0x42BB2E: each view culls from its player's span] */
        TD5_Actor *player = td5_game_get_actor(td5_game_get_player_slot(view_index));
        if (player) {
            player_span = (int)player->track_span_raw;
            int ring = td5_track_get_ring_length();
            /* Branch-road cull center. The original render walk windows the
             * track display list on the actor's WRAPPED/normalized span
             * (actor +0x82, always in [0, ring_length)) — the strip walker
             * keeps that field advancing along the main-ring progress axis
             * even while the car is physically on a branch road
             * [CONFIRMED orig RunRaceFrame @ 0x0042bbb2 `MOVSX EAX,word ptr
             * [EAX+0x82]`; reverse mirror @ 0x0042bbc2]. The raw span (+0x80)
             * goes >= ring_length on a branch, so it must NOT be used as the
             * window center directly.
             *
             * The port previously remapped the raw branch span to a "junction"
             * main-road span via td5_track_branch_to_junction(). On the
             * migrated TD6 tracks (e.g. London level012) that jump table chains
             * branch->branch and returns a value that is ITSELF >= ring_length
             * (raw 2137 -> 4285 with ring 2136). The out-of-range center then
             * blew out the TD6 proportional span->entry map: start_entry=1049
             * against only 534 display-list entries -> every main-road entry
             * clamped out (P2P) -> all city geometry vanished on branch entry.
             * Use the normalized span like the original; keep the raw branch
             * span only to drive the port-only branch-road STRIP fallback. */
            if (player_span >= ring) {
                player_branch_span = player_span;
                player_span = (int)player->track_span_normalized;
            }
            /* Hard guarantee: the cull-window center must be a valid in-ring
             * span so both the TD5 (span>>2) and TD6 (proportional) entry
             * windows can never index past the display list. The normalizer's
             * negative-exact-multiple edge can store exactly ring_length, so
             * clamp as a last resort regardless of how player_span was set. */
            if (ring > 0) {
                if (player_span < 0)           player_span = 0;
                else if (player_span >= ring)  player_span = ring - 1;
            }
            {
                static int s_branch_logged = -2;
                int on_branch = (player_branch_span >= 0) ? 1 : 0;
                if (view_index == 0 && on_branch != s_branch_logged) {
                    TD5_LOG_I(LOG_TAG,
                        "branch cull-center: on_branch=%d branch_span=%d center(norm)=%d ring=%d td6lvl=%d",
                        on_branch, player_branch_span, player_span, ring,
                        g_active_td6_level);
                    s_branch_logged = on_branch;
                }
            }
        }
    }
#ifndef TD5RE_RELEASE
    /* [ROUND 1019 T] Dev free-cam tour (fast mode): centre pane 0's walk on the
     * span the pose looks at instead of the car, so a pose far down the route
     * still draws its road, its fork corridors and its scenery. Render-only. */
    if (view_index == 0) {
        const int tour_span = td5_camera_tour_cull_span();
        if (tour_span >= 0) {
            player_span = tour_span;
            player_branch_span = -1;
        }
    }
#endif
    float view_dist_frac = td5_save_get_view_distance();
    /* [2026-06-08 split-screen perf] AI spectator panes (the extra split-screen
     * tiles beyond the local human players, view_index >= num_human_players)
     * render at reduced draw distance. v_track — the windowed track display-list
     * walk below — is the #1 per-pane render cost in N-way split (per-pass probe
     * at 9 panes), and these panes are secondary 640x336 tiles, so halving their
     * span window/actor cull trims the cost with little visible loss. The
     * player's pane(s) (view_index < num_human_players) keep full distance, so
     * single/2-player split is byte-unchanged. Composes with the TD6 cap below. */
    if (g_td5.split_screen_mode > 0 && view_index >= g_td5.num_human_players)
        view_dist_frac *= 0.5f;
    /* [PERF FIX 2026-06-05; generalised 2026-06-19] Dense TD6 city tracks — the
     * 5 P2P cities (Paris..London, levels 8-12) and Egypt (level022) — pack ~12
     * meshes per span, so the port's 1.0 view distance walks ~780 candidate
     * span-meshes/frame through the core, spiking the world-render zone (r_world)
     * to ~35ms avg / 120ms peak (~40fps) — the TD6 render lag. Cap THEIR effective
     * view distance to the ORIGINAL game's faithful 0.65 default (@0x0042AA27);
     * profiled A/B cuts sustained r_world ~4.5x (54->12ms) for a minor distant
     * pop-in, while every other track keeps the port's full 1.0. far_cull is
     * fixed/slider-independent (2026-05-31 popin fix), so only the MODELS.DAT
     * entry-walk depth shrinks — distant buildings still resolve. A user VIEW
     * slider / [Display] ViewDistance set lower than the cap still wins. (Was
     * London+Egypt only; the other 4 cities are equally dense.) */
    if (((g_active_td6_level >= 8 && g_active_td6_level <= 12) || g_active_td6_level == 22) &&
        view_dist_frac > 0.65f)
        view_dist_frac = 0.65f;
    /* [REPLAY CAM TDR 2026-07-19] The cinematic trackside/orbit replay cameras
     * view the track from a distance, so the WHOLE fwd/back span window sits in
     * frame at once (the chase cam only ever sees a sliver of it edge-on). At a
     * high VIEW distance that per-frame geometry spiked a single draw past the
     * GPU's TDR watchdog ("a draw/dispatch ran too long" -> DEVICE_HUNG) during
     * View Replay. Cap the effective view distance while a ghost replay is
     * actually showing its trackside cameras -- never during live gameplay (the
     * chase cam is unaffected) and never when the replay falls back to chase
     * (trackside_ready()==0). Knob TD5RE_REPLAY_CAM_VIEW_DIST (default 0.65 =
     * the faithful base; clamp [0.15,1.0]); set 1.0 to disable the cap. */
    if (g_replay_mode && td5_camera_replay_trackside_ready()) {
        static float s_replay_cam_vd = -1.0f;
        if (s_replay_cam_vd < 0.0f)
            s_replay_cam_vd = td5_env_float("TD5RE_REPLAY_CAM_VIEW_DIST", 0.65f, 0.15f, 1.0f);
        if (view_dist_frac > s_replay_cam_vd)
            view_dist_frac = s_replay_cam_vd;
    }
    float frac_scaled = view_dist_frac * 0.85f + 0.15f;
    int fwd_window  = (int)(frac_scaled * (float)VIEW_DIST_FWD_SPANS);
    int back_window = (int)(frac_scaled * (float)VIEW_DIST_BACK_SPANS);
    if (fwd_window  < 1) fwd_window  = 1;
    if (back_window < 1) back_window = 1;

    /* Actor visibility cull window — orig gRaceTrackSpanCullWindow @ 0x004AAEF4,
     * written each frame in RunRaceFrame @ 0x42BB72 as
     *   min(ftol(frac_scaled * max), max) * 2,  max = 64 (full) / 32 (split).
     * This is SEPARATE from the track-render fwd_window: the original renders
     * track geometry far ahead but only pops AI cars + traffic into view within
     * ~88 spans. The port previously reused fwd_window (~720) for the actor
     * cull, so traffic appeared ~8x too early ("traffic came in much earlier
     * than the original"). [FIX 2026-05-26 traffic-appears-too-early] */
    int cull_max = (g_td5.split_screen_mode > 0) ? 32 : 64;
    int actor_cull_window = (int)(frac_scaled * (float)cull_max);
    if (actor_cull_window > cull_max) actor_cull_window = cull_max;
    actor_cull_window *= 2;
    /* [traffic-view-dist 2026-06-29] Widen the traffic/car visibility window on
     * faithful TD5 tracks so cars stop popping out at short range. The track walk
     * below is extended by the same factor (kept coupled => no floating). TD6
     * city tracks keep their perf-capped window unchanged. */
    if (g_active_td6_level <= 0) {
        float vmult = td5_render_traffic_view_mult();
        actor_cull_window = (int)((float)actor_cull_window * vmult + 0.5f);
    }
    if (actor_cull_window < 1) actor_cull_window = 1;
    /* [DRAG RACE TRAFFIC 2026-06-30] The drag strip is a short, cheap, dead-straight
     * stadium where ONCOMING traffic must be visible approaching from well ahead —
     * the default ~64-span (32-span split) actor cull pops it in far too late (the
     * dynamic spawner seeds it 50-175 spans out, so it rendered as an invisible
     * collision box). Open the actor cull to cover the whole strip ahead. */
    if (g_td5.drag_race_enabled && actor_cull_window < 260)
        actor_cull_window = 260;

    /* far_cull is now slider-driven inside td5_render_configure_projection
     * so it applies to track render too, not just actor cull. */
    {
        static float s_view_dist_last = -1.0f;
        if (view_dist_frac != s_view_dist_last) {
            TD5_LOG_I(LOG_TAG,
                      "view distance: frac=%.2f fwd=%d back=%d far_cull=%.0f",
                      view_dist_frac, fwd_window, back_window, s_far_cull);
            s_view_dist_last = view_dist_frac;
        }
    }

    int actor_render_count = 0;

    /* Refresh render-side camera snapshot from game-side globals every frame.
     * td5_render_configure_projection only runs when viewport dimensions change,
     * so without this the render camera stays frozen at its initial position.
     * [Phase B Stage 2b] Skip when the per-pane camera was pre-baked into this
     * g_rs by the serial camera pass (else all panes re-read the same current). */
    if (!s_camera_prebaked)
        update_render_camera_from_game();

    /* Draw sky panorama behind all geometry. Sky uses TD5_PRESET_SKY
     * (z_test=1, z_write=0) so the dome — drawn camera-centered with small
     * Z values — does not write depth, letting later track meshes pass
     * their own depth test against the cleared far value.
     *
     * Two state-leak guards are required:
     *   1. s_in_sky_draw blocks td5_render_apply_page_blend_preset from
     *      remapping the SKY preset to OPAQUE_LINEAR based on the sky
     *      page's transparency type when the batch flushes.
     *   2. An explicit flush AFTER the draw commits sky pixels with the
     *      SKY state, before the next set_preset(OPAQUE_LINEAR) takes
     *      effect at the following flush. */
    s_in_sky_draw = 1;
    td5_plat_render_set_preset(TD5_PRESET_SKY);
    {
        static int s_sky_preset_logged = 0;
        if (!s_sky_preset_logged) {
            TD5_LOG_I(LOG_TAG,
                      "sky preset: z_func=ALWAYS z_write=0 (matches original SetRaceRenderStatePreset(0) @ 0x40b070)");
            s_sky_preset_logged = 1;
        }
    }
    if (!s_photobooth_active) td5_render_draw_sky();   /* photo booth: chroma bg only */
    td5_render_flush_immediate_batch();
    s_in_sky_draw = 0;

    /* Set render preset for track geometry (enables texture sampling) */
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);

    /* Load camera view basis into render transform rotation.
     * This is normally done by the actor rendering path (ApplyMeshRenderBasis),
     * but for track span geometry we need it set once before the span loop.
     * The camera basis is: right=[0..2], up=[3..5], forward=[6..8]. */
    for (int i = 0; i < 9; i++)
        s_render_transform.m[i] = s_camera_basis[i];

    /* Per-ENTRY display-list walk — matches orig RunRaceFrame @ 0x0042b580.
     *
     * Orig's loop shape (transcribed from the BUILD phase of RunRaceFrame):
     *   eff_player_span = reverse_direction
     *                     ? gTrackTotalSpanCount - player_span
     *                     : player_span;
     *   start_entry = (eff_player_span - gRaceTrackSpanCullWindow) >> 2;
     *   for (i = 0; i < gViewportLayoutEffectiveSpans; i++) {
     *       entry_idx = start_entry + i;
     *       // circuit:    wrap entry_idx modulo ring_length/4 (impl: SPAN modulo)
     *       // non-circuit: clamp to [0, ring_length/4)
     *       gTrackSpanDisplayListView0[i] = GetTrackSpanDisplayListEntry(entry_idx);
     *   }
     * then the render phase walks the cached array exactly once per entry.
     *
     * Port previously iterated per SPAN (`for span = 0..span_count`), and
     * `td5_track_get_display_list(span_index)` divided by 4 internally — so
     * spans n*4+0..n*4+3 all returned entry n, submitting each MODELS.DAT
     * block ~4× per frame and inserting translucent batches into the sorted
     * queue four times each. This refactor flips the loop to per-entry to
     * match orig and eliminate the 4× redundancy.
     *
     * Branch geometry (span_index >= ring_length) is NOT in MODELS.DAT in
     * orig and was never queried in this loop. Port currently leans on a
     * STRIP-generated display-list fallback (td5_track.c:build_span_strip_display_list)
     * to keep branch roads visible. That fallback path is preserved here
     * via a secondary per-span loop guarded on player_branch_span >= 0 —
     * dropping the STRIP fallback entirely is a separate audit work item. */
    {
        int ring         = td5_track_get_ring_length();
        int total_spans  = td5_track_get_span_count();
        int eff_player   = player_span;
        if (g_td5.reverse_direction && ring > 0 && player_span < ring)
            eff_player = ring - 1 - player_span;

        /* effectiveSpans = min(ftol((v*0.85+0.15)*maxSpans), maxSpans),
         * maxSpans = 0x40 (64) single-screen [CONFIRMED @ RunRaceFrame
         * 0x42BB2E-0x42BB5D]. frac_scaled already holds (v*0.85+0.15). */
        int eff_spans = (int)(frac_scaled * (float)VIEW_DIST_FWD_SPANS);
        if (eff_spans > VIEW_DIST_FWD_SPANS) eff_spans = VIEW_DIST_FWD_SPANS;
        if (eff_spans < 1)                   eff_spans = 1;

        /* gRaceTrackSpanCullWindow = effectiveSpans * 2  [CONFIRMED @ 0x42BB5F
         * `LEA EDX,[EAX+EAX]`, stored 0x42BB72]. This is the BACK reach in spans;
         * the forward reach comes from the entry loop below, giving a window of
         * ±~128 spans (256 spans total) around the center — not the 128-span
         * (64 fwd / 64 back) window the port had, which was half as deep. NB:
         * the separate actor_cull_window above already uses this *2 form for the
         * AI/traffic pop-in cull (FIX 2026-05-26); this restores the same depth
         * for the TRACK display-list walk, which that fix did not touch. */
        int cull_window = eff_spans * 2;

        /* [traffic-view-dist 2026-06-29] Faithful TD5 tracks extend the road walk
         * by the SAME factor as the actor cull above, so traffic stays drawn over
         * real road instead of floating on bare terrain. `cull_window` itself is
         * left unscaled — the TD6 proportional map below reads it, so TD6 city
         * tracks keep their perf-capped walk (and unchanged actor cull). */
        int walk_window = cull_window;
        if (g_active_td6_level <= 0)
            walk_window = (int)((float)cull_window * td5_render_traffic_view_mult() + 0.5f);

        /* start_entry = (center - cullWindow) >> 2  [CONFIRMED @ 0x42BBC9-0x42BBD8:
         * SUB EAX,EDX; CDQ; AND EDX,3; ADD; SAR EDI,2 — the standard signed
         * divide-by-4 idiom `(x + (x>>31 & 3)) >> 2`]. C's `>>` on signed
         * negatives is arithmetic on all targets we ship (gcc/i686, MSVC/x86). */
        int start_entry = (eff_player - walk_window) >> 2;

        /* Drag pulls the cull-start back 0x19 entries (= 100 spans) so the
         * start/staging geometry behind the line stays visible at spawn
         * [CONFIRMED @ 0x42BBDF; drag flag write @ 0x42AD79]. */
        if (g_td5.drag_race_enabled)
            start_entry -= 0x19;

        /* Loop count = effectiveSpans ENTRIES, NOT (window)>>2+1. The port's
         * `((back+fwd)>>2)+1` ≈ 33 entries rendered only ~half the original's
         * depth [CONFIRMED count = effectiveSpans @ 0x42BBE9 `MOV EBP,[0x4aae44]`,
         * loop 0x42BC11-0x42BC3C]. */
        int n_entries   = (g_active_td6_level <= 0)
                          ? (int)((float)eff_spans * td5_render_traffic_view_mult() + 0.5f)
                          : eff_spans;

        /* TD6 track migration: the windowed `entry = span>>2` walk assumes TD5's
         * ~4-spans-per-entry MODELS.DAT layout. TD6 levels have a DIFFERENT and
         * VARIABLE entry density (e.g. ~113 chunk-entries for ~517 spans), so the
         * span>>2 window indexes the wrong entries and drifts off the player.
         *
         * [S22 fix #3: TD6 high frame-ms] Previously we worked around the drift
         * by rendering EVERY display-list entry each frame (~113-129 entries,
         * ~214 meshes) and leaning entirely on the per-mesh frustum cull. That is
         * correct but expensive: with no spatial windowing, TD6 tracks paid a
         * much higher per-frame render cost than TD5 tracks (every entry's meshes
         * sphere-tested every frame). Instead, map the SAME spatial span window
         * the TD5 walk uses ([eff_player - cull_window, eff_player + cull_window]
         * = ±2*eff_spans spans around the player) onto the TD6 display-list
         * PROPORTIONALLY using the real entry count, so the window tracks the
         * player without assuming a fixed spans-per-entry. The per-mesh frustum
         * cull (td5_render_test_mesh_frustum) + dedup set still gate fine
         * visibility; this just bounds how many entries are walked + sphere-tested
         * per frame, dropping TD6 dispatch toward what TD5 tracks pay. Gated on
         * the override knob, so faithful tracks keep the exact span>>2 window. */
        int td6_entries = (g_active_td6_level > 0)
                          ? td5_track_get_models_display_list_count() : 0;
        if (g_active_td6_level > 0 && td6_entries > 0 && ring > 0) {
            int span_lo = eff_player - cull_window;   /* = eff_player - 2*eff_spans */
            int span_hi = eff_player + cull_window;   /* = eff_player + 2*eff_spans */
            /* Proportional span->entry map; floor low / ceil high so the window
             * never under-covers a partially-visible boundary entry. 64-bit
             * intermediates so long tracks can't overflow the multiply. C integer
             * division truncates toward zero for the (rare) negative span_lo near
             * the track start; the per-iteration clamp/wrap below absorbs the
             * <=1-entry difference vs a true floor. */
            long long re = (long long)td6_entries;
            int lo = (int)((span_lo * re) / ring);
            int hi = (int)(((span_hi * re) + (ring - 1)) / ring);   /* ceil */
            if (hi <= lo) hi = lo + 1;
            start_entry = lo;
            n_entries   = hi - lo;
            /* Never walk more than the whole table (worst case == old render-all,
             * never worse) — guards a pathological cull_window vs short track. */
            if (n_entries > td6_entries) n_entries = td6_entries;
        }
        /* Change-gated (not per-frame) so the render dispatch isn't spammed. */
        {
            static int s_log_start = 0x7fffffff, s_log_n = -1;
            if (start_entry != s_log_start || n_entries != s_log_n) {
                TD5_LOG_I(LOG_TAG,
                          "span-window: center=%d eff_spans=%d cull_win=%d start_entry=%d n_entries=%d drag=%d",
                          eff_player, eff_spans, cull_window, start_entry, n_entries,
                          (int)g_td5.drag_race_enabled);
                s_log_start = start_entry;
                s_log_n = n_entries;
            }
        }

        /* [S22 fix #3] TD6 wrap (circuit) / clamp (P2P) must use the REAL TD6
         * display-list length, not the TD5 span>>2 estimate (which over-counts
         * for TD6's variable entry density and would wrap/clamp at the wrong
         * boundary). Faithful tracks keep (ring+3)>>2. */
        int ring_entries = (g_active_td6_level > 0 && td6_entries > 0)
                           ? td6_entries
                           : ((ring > 0) ? ((ring + 3) >> 2) : 0);
        int is_circuit   = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 1 : 0;

        /* [FIX 2026-05-25 munich-gantry-double-submit] Per-frame display-list
         * dedup set. The branch-fallback loop below uses
         * td5_track_get_display_list(span_index) which *also* hits MODELS.DAT
         * first (see td5_track.c:6040-6057) — for branch spans whose
         * (span_index >> 2) falls inside s_models_display_list_count, that
         * path returns the SAME pointer the main-road entry walk above already
         * submitted. Result on Munich: gantry mesh submitted twice (once via
         * main wrap, once via branch fallback) and the branch-side submission
         * uses a mirrored span position near the junction → visible
         * duplicated+mirrored arch.
         *
         * Dedup by pointer is sufficient: identical MODELS.DAT block ⇒
         * identical pointer (s_models_blob + s_models_entry_offsets[i]).
         * Pointer-based also defends future STRIP-fallback overlap cases.
         *
         * Cap: 2 × MODELS_DAT_MAX_ENTRIES (2048) covers main + branch worst
         * case; typical frame uses ~25-30 entries each. Overflow falls back
         * to "submit anyway" so we never lose geometry — only the cap-spill
         * tail can re-duplicate, and that's strictly safer than the bug. */
        /* [parallel-build FIX 2026-06-11 threaded-pane flicker] This dedup
         * array was a function-local `static` — invisible to the Stage-1
         * file-scope re-entrancy sweep — so concurrent pane builds shared it:
         * each pane's dup-scan saw OTHER panes' pointers and skipped meshes
         * at random (RENDERSTAT spanmesh ~300 -> ~110, panes flickering).
         * It is per-frame-per-pane state by design -> plain stack local
         * (16KB, fine for both the main thread and the job-pool workers). */
        #define TD5_RENDER_SUBMITTED_CAP 4096
        const TD5_SpanDisplayList *s_submitted[TD5_RENDER_SUBMITTED_CAP];
        int submitted_count = 0;

        /* [DRAG LENGTHEN] MODELS.DAT entries past the insertion point are baked at
         * the original (now-stale) positions; the procedural ribbon paints there
         * instead. Suppress those entries so the two don't overlap/double. */
        int drag_ins_entry = (g_td5.drag_race_enabled && td5_track_drag_insert_span() >= 0)
                             ? (td5_track_drag_insert_span() >> 2) : -1;

        /* [DRAG FINISH GANTRY] Resolve dl26/sub0 BEFORE the walk so the suppression
         * below (mesh == s_drag_gantry_mesh) has the pointer from the first frame. */
        if (g_td5.drag_race_enabled) td5_render_drag_gantry();

        const int roam_on = td5_roam_render_wanted();

        for (int i = 0; i < n_entries; i++) {
            int entry_idx = start_entry + i;

            if (drag_ins_entry >= 0 && entry_idx >= drag_ins_entry)
                continue;

            if (ring_entries > 0) {
                if (is_circuit) {
                    /* Circuit: wrap modulo ring_entries (matches orig's
                     * `while (iVar8 < 0) iVar8 += ring; while (ring <= iVar8) iVar8 -= ring;`). */
                    while (entry_idx < 0)              entry_idx += ring_entries;
                    while (entry_idx >= ring_entries)  entry_idx -= ring_entries;
                } else {
                    /* Non-circuit: clamp to [0, ring_entries). Orig drops
                     * iterations outside the range; we skip per-iter to
                     * preserve the n_entries count semantics. */
                    if (entry_idx < 0 || entry_idx >= ring_entries)
                        continue;
                }
            }

            const TD5_SpanDisplayList *display_list =
                td5_track_get_display_list_entry(entry_idx);
            if (!display_list)
                continue;

            /* [FIX 2026-05-25 munich-gantry-double-submit] Also dedup against
             * the circuit-wrap case where two distinct entry_idx values can
             * collapse to the same MODELS.DAT entry. Cheap linear scan —
             * submitted_count stays small in practice (~25-30). */
            int dup = 0;
            for (int s = 0; s < submitted_count; s++) {
                if (s_submitted[s] == display_list) { dup = 1; break; }
            }
            if (dup) continue;
            if (submitted_count < TD5_RENDER_SUBMITTED_CAP)
                s_submitted[submitted_count++] = display_list;

            if (!s_photobooth_active) td5_render_span_display_list(display_list);
            rendered_spans++;
        }

        /* [ROAM F2-C] GEO FREE ROAM: the resident ROAMTILE road + ground, one pass
         * after the strip's span walk (in roam the strip is unloaded, so the loop
         * above drew nothing). One predictable branch when roam is off. */
        if (roam_on && !s_photobooth_active)
            td5_roam_render_tiles(view_index);

        /* Branch geometry fallback (port-only, no orig equivalent).
         * Only walks when the player is on a branch road. Uses the legacy
         * span-indexed getter so the STRIP fallback synthesizer keeps
         * producing per-span road quads for branch visibility.
         *
         * [FIX 2026-05-25 munich-gantry-double-submit] Dedup against the
         * main-road submissions above. Prior comment claimed "no overlap"
         * because branch spans are >= ring_length, but
         * td5_track_get_display_list() probes MODELS.DAT FIRST regardless of
         * whether the span is in the main ring (td5_track.c:6040-6057). When
         * the branch span's >>2 falls inside the MODELS.DAT range, the same
         * block is re-submitted → Munich gantry double + mirror. */
        /* [BRANCH VISIBILITY 2026-08-25] Draw the branch corridor whenever it is
         * near the player's NORMALISED position -- on the APPROACH to the fork,
         * while on the branch, and through the MERGE -- not only once the player
         * is physically on it (the old `player_branch_span >= 0` gate). A branch
         * span (index >= ring) maps through the jump table to its parallel main
         * position, so draw it when that falls within the render reach. The
         * projector frustum-culls the ones off-screen, and s_submitted dedups
         * against the main-road draw. This is what makes a fork read as a visible
         * alternate route instead of a road that only appears once you have
         * already committed to it. */
        /* [ROUND 1021 A item 6] "a forked road far away stops rendering ... while the left
         * road is visible fine". The main road is walked over the SAME reach as the actor
         * cull's track window -- walk_window back and (n_entries * 4 - walk_window) ahead,
         * about +-205 spans at the default view distance -- but a corridor span was drawn
         * only within fwd_window / back_window = 64 spans of the player's normalised
         * position, so a corridor stopped 140 spans before the main road did (the picks:
         * corridor 900 from corridor 836, 64+ normalised spans apart). A corridor span
         * now draws over the main road's own span window (the projector still
         * frustum-culls the off-screen ones, s_submitted dedups). TD5RE_CORRIDOR_DRAW_FULL=0
         * restores the 64-span window. TD6 keeps its perf-capped window. */
        int corr_lo = -back_window, corr_hi = fwd_window;
        static int s_corr_full = -1;
        if (s_corr_full < 0) s_corr_full = td5_env_flag_on("TD5RE_CORRIDOR_DRAW_FULL") ? 1 : 0;
        if (g_active_td6_level <= 0 && s_corr_full) {
            const int span_lo = (start_entry << 2) - eff_player;
            const int span_hi = ((start_entry + n_entries) << 2) - eff_player;
            if (span_lo < corr_lo) corr_lo = span_lo;
            if (span_hi > corr_hi) corr_hi = span_hi;
        }
        if (total_spans > ring) {
            for (int span_index = ring; span_index < total_spans; span_index++) {
                int norm = td5_track_branch_to_main_span(span_index);
                int d = norm - player_span;
                if (d < corr_lo || d > corr_hi)
                    continue;
                const TD5_SpanDisplayList *display_list =
                    td5_track_get_display_list(span_index);
                if (!display_list)
                    continue;
                int dup = 0;
                for (int s = 0; s < submitted_count; s++) {
                    if (s_submitted[s] == display_list) { dup = 1; break; }
                }
                if (dup) continue;
                if (submitted_count < TD5_RENDER_SUBMITTED_CAP)
                    s_submitted[submitted_count++] = display_list;
                if (!s_photobooth_active) td5_render_span_display_list(display_list);
                rendered_spans++;
            }
        }

        /* [CUSTOM TRACK] When the level ships no MODELS.DAT mesh table (e.g. a
         * track built by re/tools/td5_trackgen.py), paint the STRIP collision
         * ribbon as a solid road so the track is visible and drivable. Gated on
         * the absence of a mesh table so faithful TD5/TD6 tracks never pay it.
         *
         * Use a wide, SPEED-INDEPENDENT span window (not cull_window, which is
         * velocity-scaled and collapses to a handful of spans at low speed -> the
         * road vanishes a short way ahead). A circuit draws the whole ring (cheap
         * for the small tracks the converter makes); point-to-point uses a large
         * fixed reach. Behind-camera spans self-cull in the projector. */
        /* [STREAMED SCENERY] The gate above is GLOBAL -- it asks whether the
         * mesh table is entirely empty. A streamed table is non-empty from the
         * first frame (its size is published up front, its contents fill in
         * behind the player), so that test alone would switch the ribbon off
         * for the whole track and the not-yet-decorated tail would render as
         * VOID: sky and nothing. Undecorated entries are always a contiguous
         * suffix, so painting the ribbon from the watermark span onward covers
         * exactly them, and min_span keeps it off the decorated road.
         *
         * Not free visually: the fallback ribbon is untextured by design (flat
         * grey, road_page = -1), so the watermark shows as a grey seam if
         * generation ever falls behind the player. */
        {
            int scn_from = td5_track_scenery_undecorated_from_span();
            if (!s_photobooth_active &&
                (td5_track_get_models_display_list_count() == 0 || scn_from >= 0)) {
                int ribbon_win = 256;
                if (is_circuit && ring > 0 && (ring / 2 + 1) < ribbon_win)
                    ribbon_win = ring / 2 + 1;
                td5_render_fallback_strip_ribbon(eff_player, ribbon_win, ring,
                                                 total_spans, is_circuit,
                                                 scn_from > 0 ? scn_from : 0, 0);
            }
        }
        /* [DRAG LENGTHEN] The inserted/shifted spans (>= insert point) have NO
         * matching MODELS.DAT road (those chunks are baked at the ORIGINAL
         * positions, which no longer line up). Paint the procedural strip ribbon
         * from the insertion point on so the road physically continues to the
         * finish; the section before the insertion keeps its textured MODELS.DAT
         * road + scenery. The ribbon uses the (already-widened) strip vertices. */
        if (!s_photobooth_active && g_td5.drag_race_enabled) {
            int ins = td5_track_drag_insert_span();
            if (ins >= 0) {
                /* Start the ribbon PAST the original straight (~span 240, where
                 * level030's strip curves away). The inserted straight spans ~154..240
                 * reproduce the original road's world positions, so painting the ribbon
                 * there Z-FIGHTS the baked road (alternating light/dark bands). Let the
                 * original textured road show for 154..240; the ribbon covers only the
                 * genuinely-new straight beyond where the original strip curved off. */
                int ribbon_start = 240;
                if (ribbon_start < ins) ribbon_start = ins;
                td5_render_fallback_strip_ribbon(eff_player, 256, ring,
                                                 total_spans, is_circuit, ribbon_start,
                                                 td5_track_drag_tail_end());
            }
        }
        /* [DRAG STADIUM EXTEND] Tile a clean stadium block down the extended
         * straight so it stays enclosed (road+stands) past where the baked
         * scenery ends, then re-render the real finish gantry (dl 26 sub 0),
         * relocated to the real finish span. Drag-only; tiling/gantry no-op when short. */
        if (!s_photobooth_active) {
            td5_render_drag_stadium_extension();
            td5_render_drag_finish_line();
            td5_render_td6_finish_gantry(start_entry, n_entries);   /* [round Z ZF item 2] */
        }
        #undef TD5_RENDER_SUBMITTED_CAP
    }

    /* [2026-06-08 split-screen perf probe] Split the per-view world cost: above
     * is the sky dome + track display-list walk; the actor loop follows. Profiled
     * per pane (fires viewport_count times/frame) so a 9-pane sweep shows whether
     * the render budget is track geometry (→ split view-window reduction) or the
     * actors. Zero cost when [Logging] Profile is off. */
    td5_profile_mark("v_track");

    {
        int total_actors = td5_game_get_total_actor_count();

        /* Bumper/interior-camera own-car suppression. The original
         * RenderRaceActorForView @ 0x0040c120 (gate @ 0x0040c2a0-0x0040c2af)
         * skips the ENTIRE render of the view's OWN car — mesh, reflection,
         * wheels, brake lights, shadow AND smoke — when this view's active
         * preset mode != 0 (the bumper/interior cam, preset 6). camera_target_slot
         * is the viewed slot (orig gPrimarySelectedSlot[view]); camera_preset_active
         * is g_raceCameraPresetMode[view] != 0. Consumed by the per-actor skip at
         * the top of the loop below (and the smoke sub-gate further down). */
        int camera_target_slot   = td5_game_get_player_slot(view_index);
        /* [W5 TOP-DOWN 2026-09-29] Only the BUMPER/in-car mode (1) hides the
         * view's own car. Mode 2 (top-down) looks AT the car from above, so the
         * `!= 0` test would have made the player's car invisible in it.
         *
         * [G2 CAMERA 2026-10-01] The index was `view_index & 1`, which is only
         * correct for the 1- and 2-pane layouts. g_raceCameraPresetMode is sized
         * TD5_MAX_VIEWPORTS (9) and the camera solver writes EVERY pane's own
         * entry, so in a 3+ pane split the mask folded panes 2..8 back onto
         * panes 0/1 and this gate read the WRONG player's camera mode:
         *   - pane 2..8 in bumper cam while pane 0/1 was in a chase preset ->
         *     suppression never fired, so the own car was still drawn with the
         *     eye sitting inside the cockpit. That is the reported "one view
         *     puts the camera inside/under the chassis, you only see the inside
         *     of the car" bug, and it needed >= 3 panes to appear.
         *   - the converse (pane 0/1 in bumper, pane 2+ in chase) deleted a
         *     chase pane's car for no reason.
         * The adjacent td5_game_get_player_slot(view_index) call above was
         * already un-masked, so only this one line was inconsistent. Index by
         * the real pane and bounds-check instead of masking. */
        int camera_preset_active =
            (view_index >= 0 && view_index < TD5_MAX_VIEWPORTS)
            ? (g_raceCameraPresetMode[view_index] == TD5_CAM_MODE_BUMPER)
            : 0;

        /* === Vehicle shadow PRE-PASS (FIX 2026-06-02 inter-actor overlay) ===
         * Draw EVERY visible actor's ground shadow BEFORE any car body is drawn
         * in the main loop below. The opaque car bodies (z_write=1) then paint
         * over any shadow pixel a body covers, so EVERY body occludes EVERY
         * shadow — reproducing the net result of the original's deferred
         * translucent flush (RunRaceFrame @ 0x0042b580 flushes all queued car
         * shadows AFTER all opaque bodies via FlushQueuedTranslucentPrimitives
         * @ 0x00431340; no depth sort).
         *
         * Why a pre-pass and not the prior per-actor "shadow before its OWN
         * body" (2026-06-01 fix): that only made each body occlude its OWN
         * shadow. A nearer traffic/AI car processed in a LATER loop iteration
         * drew its shadow (z_test=LEQUAL, z_write=0) AFTER the player body was
         * already down; the port's SEPARATE shadow projection let the
         * 1.25-scaled shadow corners win the depth test against the player's
         * lower body -> "other cars' shadows render over my car". Drawing ALL
         * shadows first, then ALL bodies, makes the player body unconditionally
         * overwrite those shadows, fixing the inter-actor case while KEEPING the
         * player-self fix (own body is still drawn after its own shadow).
         *
         * A literal port of the original (defer shadows AFTER bodies + z-test)
         * would reintroduce the player-self over-body case precisely because the
         * port can't share the track projection (see SHADOW_DEPTH_Z_BIAS notes);
         * the pre-pass sidesteps that with the opaque-overwrite guarantee.
         *
         * Gates mirror the body loop's pre-frustum gates below (null actor/mesh,
         * bumper/interior own-car suppression, drag decoration slots, span
         * distance cull). The mesh frustum test is intentionally NOT replicated:
         * the shadow has its own near-clip and the rasterizer clips off-screen
         * pixels, so a ground shadow for a car just past the body-frustum edge
         * is harmless (and slightly more correct). */
        /* [CAR SHADOW] Contact-shadow pre-pass (before bodies, so each body
         * overpaints its own shadow -- no shadow-over-car). */
        car_shadow_pass(view_index, total_actors, camera_target_slot,
                        camera_preset_active, actor_cull_window);

        for (int slot = 0; slot < total_actors; slot++) {
            if (s_photobooth_active && slot != 0) continue;  /* booth: player car only */
            TD5_Actor *actor = td5_game_get_actor(slot);
            /* [POLICE rewrite 2026-06-19] Draw the dedicated police mesh over any
             * cop slot (idle or chasing) so cops read as police cars in traffic,
             * not ordinary cars. VISUAL only — physics/wheels/HUD still use the
             * slot's real mesh. Falls back to the slot mesh if no cop mesh. */
            /* [MP COP CHASE 2026-06-23] The MP cop-chase cop drives a real POLICE
             * CAR (Police Cerbera), so render its OWN mesh — not the generic
             * traffic-encounter cop mesh. Only traffic cops keep s_cop_mesh. */
            int draw_cop_mesh = (s_cop_mesh && td5_ai_actor_is_cop(slot));
            /* [multi-cop 2026-06-24] is_cop is mask-aware: suppress the generic
             * traffic-cop mesh over ANY human cop (each drives a real police car). */
            if (draw_cop_mesh && g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE &&
                !g_td5.network_active && td5_game_cop_chase_is_cop(slot))
                draw_cop_mesh = 0;
            /* [round F FB item 2] the time-trial ghost wears the player's car */
            const int ghost_alpha = td5_replay_ghost_render_alpha(slot);
            if (ghost_alpha >= 0) draw_cop_mesh = 0;
            TD5_MeshHeader *mesh = draw_cop_mesh
                                   ? s_cop_mesh : td5_render_get_vehicle_mesh(ghost_alpha >= 0 ? 0 : slot);
            TD5_Mat3x3 view_rot;
            TD5_Vec3f render_pos;
            float depth;

            if (!actor || !mesh)
                continue;

            /* [PER-VIEWPORT TRAFFIC] each viewport draws only its own traffic
             * partition (owner == view_index); -1 = shared/racer, drawn in all. */
            { int tov = td5_ai_traffic_slot_owner_vp(slot);
              if (tov >= 0 && tov != view_index) continue; }

            /* [dynamic-traffic] despawned traffic is invisible; a spawning /
             * despawning car fades (alpha applied around the mesh dispatch
             * below — 255 for every racer and for dynamic-off, so the classic
             * path is untouched). */
            int actor_fade = ghost_alpha >= 0 ? ghost_alpha : td5_ai_traffic_get_draw_alpha(slot);
            if (actor_fade == 0)
                continue;
            /* [TRAFFIC BATTLE 2026-06-28] A wrecked traffic car renders
             * translucent (≈35%, like ghost mode) so it reads as destroyed +
             * intangible — the collision solver also lets the player drive clean
             * through it. Battle only; clamps DOWN so an in-progress fade-out is
             * never brightened. */
            if (slot >= g_traffic_slot_base && td5_game_battle_mode_active() &&
                td5_ai_actor_is_broken_down(slot)) {
                if (actor_fade > 90) actor_fade = 90;
            }

            /* [CAR BROKE DOWN 2026-07-10] A freshly force-recovered car is drawn as
             * a translucent GHOST for its invulnerability window, flickering solid
             * in the blink tail so the player sees it ending. td5_damage_ghost_alpha
             * returns 255 (no-op) when the slot isn't ghosting or CarDamage is off.
             * Clamps DOWN so an in-progress spawn/despawn fade is never brightened. */
            {
                int gha = td5_damage_ghost_alpha(slot);
                if (gha < 255) {
                    actor_fade = (actor_fade * gha) / 255;
                    if (actor_fade < 1) actor_fade = 1;
                }
            }

            /* Bumper / interior camera own-car skip (orig RenderRaceActorForView
             * @ 0x0040c120, gate @ 0x0040c2a0-0x0040c2af): when this actor IS the
             * view's own slot AND the view's preset mode != 0, the original does
             * CMP viewed-slot / TEST mode / JMP 0x0040c7ba (function tail) — i.e.
             * it renders NOTHING for the player's own car: no mesh, reflection,
             * wheels, brake lights, shadow or smoke. In the bumper/interior cam
             * the camera sits inside the player's chassis, so without this skip
             * the player just sees the inside of their own car model. The
             * owner-only tire-track emitter runs in the post-loop pass below,
             * which is past the original's skip target (LAB_0040c7ba), so it is
             * intentionally NOT skipped here. Only fires for mode != 0, so chase
             * cams (mode 0) still render the owner normally. */
            if (slot == camera_target_slot && camera_preset_active)
                continue;

            /* Drag race: skip decoration slots (state==3). Originally this
             * gate skipped state==0 (faithful to RenderRaceActorsForView @
             * 0x40BD26 "absent AI" semantics where original drag had only
             * state==1 and state==3 slots). Port enhancement keeps slot 1
             * AI as state==0 so physics/AI tick it, so the gate is inverted
             * to skip state==3 instead. The mesh==NULL check above already
             * catches state==3 slots (their assets aren't loaded), making
             * this a defense-in-depth check that also prevents stale-mesh
             * rendering across race transitions. */
            /* [#14 2026-06-19] Skip inactive racer slots (state==3) in ALL modes
             * (see the shadow pre-pass) so empty grid slots don't render as ghost
             * cars; the original drag-only decoration gate is subsumed by this. */
            if (slot < g_traffic_slot_base) {
                int ss = td5_game_get_slot_state(slot);
                if (ss == 3)
                    continue;
            }

            /* [#R13 ghostdiag 2026-06-19] Pin which slots actually render (the
             * "traffic ghosts" the user still sees with few opponents). The
             * state==3 gate above already drops inactive racers, so anything that
             * logs here is genuinely drawn — its state/fade/is_traffic reveals
             * whether the ghosts are active opponents, lingering traffic, etc.
             * Logs the first view's surviving slots ~every 240 frames -> engine.log. */
            {
                static uint32_t s_gd = 0;
                if (view_index == 0 && slot == 0) s_gd++;
                if (view_index == 0 && (s_gd % 240u) == 0u)
                    TD5_LOG_I(LOG_TAG,
                        "[ghostdiag] slot=%d state=%d fade=%d is_traffic=%d base=%d total=%d",
                        slot, td5_game_get_slot_state(slot), actor_fade,
                        (slot >= g_traffic_slot_base), g_traffic_slot_base, total_actors);
            }

            /* Span-distance actor cull (mirrors original RenderRaceActorForView
             * @ 0x0040C2FD): for non-owner actors, compute |delta_spans| with
             * ring wrap and skip body+wheel+smoke render when delta >= cull
             * window. Tire-track emitter still runs in the post-loop pass
             * below for the view owner, matching LAB_0040c7ba's owner-only gate.
             *
             * Original window: gRaceTrackSpanCullWindow @ 0x004AAEF4, written
             * each frame in RunRaceFrame @ 0x42BB72 as
             *   min(ftol((v*0.85+0.15)*max), max) * 2
             * with max=64 fullscreen / 32 split-screen and v from 0x466ea8
             * (default 0.65 → cullWindow=90; v=1.0 → 128 fullscreen / 64 split).
             *
             * [FIX 2026-05-26] Use actor_cull_window (orig ~88-128) NOT
             * fwd_window (~720). Reusing the track-render window made traffic +
             * AI cars pop in ~8x too far ahead vs the original. The visible
             * empty track beyond ~88 spans is faithful — the original renders
             * track far but only shows cars near. [CONFIRMED @ 0x40C2FD; writer
             * @ 0x42BB72; actor span at +0x82] */
            /* Cull racers AND traffic by span-window; orig
             * RenderRaceActorsForView @ 0x0040BD20 applies the same gate to
             * the second loop (slots 6-11). The racer-only restriction was a
             * port mistake that let traffic render at any distance. */
            if (slot != camera_target_slot) {
                TD5_Actor *owner = td5_game_get_actor(camera_target_slot);
                if (owner) {
                    int actor_span = (int)actor->track_span_normalized;
                    int owner_span = (int)owner->track_span_normalized;
                    int delta = actor_span - owner_span;
                    int ring = td5_track_get_ring_length();
                    if (ring > 0) {
                        int half = ring / 2;
                        if (delta >  half) delta -= ring;
                        if (delta < -half) delta += ring;
                    }
                    int delta_abs = delta < 0 ? -delta : delta;
                    if (delta_abs >= actor_cull_window) {
                        static uint32_t s_cull_log = 0;
                        if ((s_cull_log++ % 600u) == 0u) {
                            TD5_LOG_I(LOG_TAG,
                                      "actor span-cull: view=%d slot=%d delta=%d window=%d",
                                      view_index, slot, delta_abs, actor_cull_window);
                        }
                        continue;
                    }
                }
            }

            /* (Lighting moved below to td5_render_apply_track_lighting,
             * which writes to the s_light_dirs[] basis ComputeMeshVertexLighting
             * actually consumes. The earlier td5_track_apply_segment_lighting
             * skeleton was a dead branch -- wrong struct offsets, never wired
             * to a populated table, and writing to a parallel set of globals
             * the renderer did not read.) */

            /* Original (0x40C120): compute interpolated render position.
             * render_pos = (world_pos + linear_velocity * g_subTickFraction) / 256.
             * [CONFIRMED @ 0x40C164-0x40C1D4]
             *
             * Original at 0x40C1C5-0x40C1D7 then applies the chassis render-Y
             * lift:
             *   ECX = g_trackHeightBaseOffset (signed int @ 0x0048f070)
             *   SHL ECX, 8                    ; (lift << 8) in fp8 units
             *   FILD ECX → FSUBR [ESI+0x20]   ; pos_y = pos_y - (lift << 8)
             *   FSTP  [ESI+0x20]
             * g_trackHeightBaseOffset is initialized at 0x0040BCE3/0x0040BCFB:
             *   normal gameplay (g_inputPlaybackActive==0) → -36
             *   replay playback (g_inputPlaybackActive!=0) → -18
             * With the default value of -36, the FSUBR adds +9216 fp8 = +36
             * world units to the render Y. TD5 uses a Y-down world convention
             * (gravity adds positive Y at td5_physics.c:3849), so +36 world Y
             * pushes the chassis DOWN by 36 units toward the ground plane.
             * Without this lift the port renders the car mesh ~36 world units
             * above where its wheel-contact probes touch the track, giving the
             * user-reported "floating car" visual (2026-05-17).
             *
             * Original gates this on RenderRaceActorForView (racers only); the
             * traffic block in RenderRaceActorsForView (0x40BD20) skips it, so
             * we apply the offset only to racer slots [0..TD5_MAX_RACER_SLOTS).
             * [CONFIRMED @ 0x40C1C5-0x40C1D7 + 0x40BD20 absence] */
            float disp_mat[9];
            {
                /* [SPLIT-SCREEN COUNTDOWN UNDER-GROUND FIX 2026-07-06] Guard the
                 * per-render sub-tick Y extrapolation against a garbage
                 * linear_velocity_y. On the session's FIRST race a cold-spawn
                 * suspension ground-snap can leave slot 0's linear_velocity_y with
                 * a non-physical magnitude (~-3.98M 24.8-FP == ~-15500 wu/tick,
                 * while world_pos.y stays sane); the sub-tick smoothing here (a
                 * PORT-ONLY high-refresh construct — the original ran a fixed 30Hz
                 * with no interpolation) then punches the car mesh far below the
                 * road for a few countdown frames. This is the same glitch that
                 * dived the chase camera (td5_camera_apply_view). Reject a vertical
                 * speed above 0x40000 (== 1024 wu/tick) and render at the raw
                 * world Y; legitimate motion is far below the bound so this is a
                 * no-op in the normal case. X/Z keep the faithful extrapolation
                 * (fast horizontal speed can legitimately approach the bound). */
                float ipos[3];
                td5_render_actor_display_pose(actor, ipos, disp_mat);
                float interp_x = ipos[0];
                float interp_y = ipos[1];
                float interp_z = ipos[2];
                /* [FIX 2026-06-12 traffic-wheel gate drift] racer gate must be
                 * g_traffic_slot_base (see wheel/brake gate below) — with the
                 * 16-slot TD5_MAX_RACER_SLOTS the chassis lift was wrongly
                 * applied to traffic slots 6..11 too, sinking traffic bodies
                 * 36 units into the road (orig traffic block @ 0x40BD20 skips
                 * the lift). */
                if (slot < g_traffic_slot_base) {
                    /* g_trackHeightBaseOffset = -36 normally, -18 under playback.
                     * Subtract (offset << 8) in fp8 → equivalent to adding
                     * (-offset) world units after the /256 conversion below. */
                    int height_base_offset = td5_input_is_playback_active() ? -18 : -36;
                    interp_y -= (float)(height_base_offset << 8);
                }
                render_pos.x = interp_x * (1.0f / 256.0f);
                render_pos.y = interp_y * (1.0f / 256.0f);
                render_pos.z = interp_z * (1.0f / 256.0f);

                /* [H3 FLOAT INSTRUMENT 2026-10-02] Measure the rendered tyre
                 * bottom against the road surface. Opt-in: TD5RE_FLOATDBG=1.
                 * Everything here mirrors the wheel draw in
                 * render_vehicle_wheels_unified(): body-local wheel centre =
                 * wheel_display_angles[w], tyre half-height = rim_radius
                 * (cardef+0x82 * 195/256), body->world Y = row 1 of disp_mat.
                 * Road surface comes from wheel_contact_pos[w].y, which
                 * refresh_wheel_contacts snaps to ground_y for every grounded
                 * wheel (td5_physics_suspension.c:3740). Reads disp_mat, so the
                 * numbers are only meaningful for vehicle_mode==0 actors (the
                 * vehicle_mode!=0 draw below uses actor->rotation_matrix). */
                static int s_floatdbg = -1;
                if (s_floatdbg < 0) s_floatdbg = td5_env_flag_off("TD5RE_FLOATDBG");
                if (s_floatdbg && slot >= 0 && slot < 4) {
                    static int s_fd_div[4] = {0,0,0,0};
                    if ((s_fd_div[slot]++ % 30) == 0 && actor->car_definition_ptr) {
                        int16_t rr = *(int16_t *)((uint8_t *)actor->car_definition_ptr + 0x82);
                        float rim = (rr > 0) ? (float)rr * (195.0f / 256.0f) : 0.0f;
                        float m3 = disp_mat[3], m4 = disp_mat[4], m5 = disp_mat[5];
                        char buf[512]; int n = 0;
                        for (int w = 0; w < 4; w++) {
                            float wx = (float)actor->wheel_display_angles[w][0];
                            float wy = (float)actor->wheel_display_angles[w][1];
                            float wz = (float)actor->wheel_display_angles[w][2];
                            wy -= td5_render_wheel_ground_drop(actor, w);
                            /* world Y of the drawn wheel centre */
                            float cy = render_pos.y + wx * m3 + wy * m4 + wz * m5;
                            /* Lowest point of the tyre disc. Measured 2026-10-02
                             * on Moscow: body-local -Y points at the road (the
                             * contact probe sits at wheel_display_angles.y minus
                             * susp_offset and lands exactly on ground_y), so the
                             * tyre bottom is centre MINUS rim along world Y. */
                            float span = sqrtf(m4 * m4 + m5 * m5);
                            float bot = cy - rim * span;
                            float gnd = (float)actor->wheel_contact_pos[w].y / 256.0f;
                            /* positive = tyre bottom is ABOVE the road (float) */
                            int left = (int)sizeof(buf) - n;
                            if (left <= 1) break;
                            int got = snprintf(buf + n, (size_t)left,
                                               " w%d[wy=%d cy=%.1f bot=%.1f gnd=%.1f float=%+.1f]",
                                               w, (int)actor->wheel_display_angles[w][1],
                                               cy, bot, gnd, bot - gnd);
                            /* snprintf returns the WOULD-BE length; clamp so the
                             * next iteration's `left` can never go negative. */
                            n += (got < 0) ? 0 : ((got >= left) ? (left - 1) : got);
                        }
                        TD5_LOG_I("render",
                                  "FLOATDBG slot=%d r=%d rp_y=%.1f wpy=%.1f rim=%.1f drop=%.1f "
                                  "m=[%.3f %.3f %.3f] mask=0x%02X span=%d%s",
                                  slot, (int)rr,
                                  render_pos.y, (float)actor->world_pos.y / 256.0f, rim,
                                  td5_render_wheel_ground_drop(actor, 0),
                                  m3, m4, m5, (unsigned)actor->wheel_contact_bitmask,
                                  (int)actor->track_span_raw, buf);
                    }
                }
            }

            /* Original (0x40C1E2-0x40C25E): vehicle_mode==0 builds an
             * interpolated rotation; vehicle_mode!=0 (traffic/recovery) uses
             * the stored physics-step matrix directly.
             * Interpolation: angles[i] = display_angles[i] + ang_vel[i]*(1/256)*frac
             * Order: [roll+0x208, yaw+0x20A, pitch+0x20C] → BuildRotationMatrixFromAngles.
             * [CONFIRMED: scale=1/256 @ DAT_004749D0; field order @ 0x40C1E2] */
            if (actor->vehicle_mode != 0) {
                if (slot == 0) {
                    static int s_ratt2 = 0;
                    if ((s_ratt2++ % 30) == 0)
                        TD5_LOG_I("physics",
                            "RENDERATT slot0 vmode=%d (PHYSICS matrix direct): disp[roll=%d pitch=%d]",
                            (int)actor->vehicle_mode,
                            (int)actor->display_angles.roll, (int)actor->display_angles.pitch);
                }
                mat3x3_mul(s_camera_basis, actor->rotation_matrix.m, view_rot.m);
            } else {
                /* Sub-tick interpolated attitude, built by the shared
                 * td5_render_actor_display_pose (also feeds the headlight
                 * emitter so the beams ride the drawn body, not the last tick). */
                mat3x3_mul(s_camera_basis, disp_mat, view_rot.m);
            }
            td5_render_load_rotation(&view_rot);
            td5_render_load_translation(&render_pos);

            if (!td5_render_test_mesh_frustum(mesh, &depth))
                continue;
            (void)depth;

            /* [CAR DAMAGE 2026-06-28] Feed this slot's accumulated per-vertex
             * model-space deformation to the transform, then clear it right
             * after so ONLY this body deforms (wheels/overlay/track stay clean).
             * Returns 0 / leaves NULL when CarDamage is off or this car is
             * undamaged. */
            {
                const float *ddx = NULL, *ddy = NULL, *ddz = NULL; int dvc = 0;
                if (td5_damage_get_deform(slot, mesh, &ddx, &ddy, &ddz, &dvc)) {
                    s_deform_dx = ddx; s_deform_dy = ddy;
                    s_deform_dz = ddz; s_deform_count = dvc;
                }
            }
            td5_render_transform_mesh_vertices(mesh);
            s_deform_dx = s_deform_dy = s_deform_dz = NULL;
            s_deform_count = 0;
            /* Per-actor track-zone driven 3-light + ambient basis (mirrors
             * ApplyTrackLightingForVehicleSegment @ 0x00430150). Must run
             * BEFORE compute_vertex_lighting since that's the consumer of
             * s_light_dirs[]/s_ambient_intensity. */
            td5_render_apply_track_lighting(slot, actor);
            /* [AUTO LIGHTS] Capture THIS ACTOR's current track-zone brightness
             * as its own environment probe entry, read one frame later by
             * td5_render_env_is_dark_for_slot(slot) to auto-toggle that car's
             * headlights. PER-SLOT (not just slot 0): split-screen players can
             * be in different zones at once (one in a tunnel, one on open
             * road), so each car's own capture must drive its own verdict —
             * capturing only slot 0 made every other player's headlights
             * follow player 1's zone [2026-07-04 bug: stuck off once P1 left
             * the tunnel]. Ambient ALONE can't tell a tunnel from an open
             * sunlit road (both sit near the 0x40 ambient floor), so also sum
             * the directional ("sun") budget from the just-applied zone contribs —
             * that collapses to ~0 in a tunnel and is large in daylight. */
            if (slot >= 0 && slot < TD5_ACTOR_MAX_TOTAL_SLOTS) {
                s_env_ambient[slot] = s_ambient_intensity;
                float direct = 0.0f;
                for (int li = 0; li < 3; li++) {
                    if (!s_tl_contrib[li].enabled) continue;
                    float vx = s_tl_contrib[li].vec_world[0];
                    float vy = s_tl_contrib[li].vec_world[1];
                    float vz = s_tl_contrib[li].vec_world[2];
                    direct += sqrtf(vx * vx + vy * vy + vz * vz);
                }
                s_env_direct[slot] = direct;
            }
            /* [DYNAMIC LIGHTS] actor verts are in body space; the model->world
             * basis is the interpolated world pos + the actor's body->world
             * rotation, so dynamic lights are transformed into body space. */
            { float lbo[3] = { render_pos.x, render_pos.y, render_pos.z };
              td5_render_set_light_basis(lbo, actor->rotation_matrix.m); }
            td5_render_compute_vertex_lighting(mesh, slot);

            /* Vehicle shadow is now drawn in the shadow PRE-PASS above (before
             * ANY car body in this view), not inline here. [FIX 2026-06-02
             * inter-actor overlay] Drawing all shadows first and then all bodies
             * makes EVERY opaque body (z_write=1) overwrite EVERY shadow it
             * covers — extending the 2026-06-01 per-actor "shadow before its own
             * body" fix to cover the inter-actor case ("other cars' shadows
             * render over my car") while keeping the player-self fix intact. */

            /* [dynamic-traffic] fade bracket: the setter flushes the pending
             * immediate batch on every change, so faded triangles can never be
             * batched with another actor's. The trailing reset also flushes
             * this car's tail vertices while the fade is still active. */
            td5_render_set_actor_draw_alpha(actor_fade);
            /* [task#21] TD6 car body z-fight fix: depth snap + toward-camera pull
             * for the duration of THIS body's draw, so coplanar interior/shell
             * faces of the single de-indexed TD6 mesh stop flickering. Ported-TD6
             * cars only (s_vehicle_is_td6); TD5 cars are byte-unchanged. The
             * prepared-mesh call flushes its own batch, so resetting to 0 right
             * after cannot leak the bias into other geometry. */
            int td6_zfix = (slot >= 0 && slot < TD5_ACTOR_MAX_TOTAL_SLOTS &&
                            s_vehicle_is_td6[slot] && td6_car_zfix_enabled());
            if (td6_zfix) s_td6_car_zbias = TD6_CAR_ZFIX_PULL_VIEWZ;
            /* [CAR SUN 2026-08-03] Brighten sunlit bodywork under RT. The car's
             * CPU luminance is capped at its texture and the RT sun composite only
             * darkens, so a per-draw multiply in ps_modulate_g is the reliable way
             * to make the car read brighter (hue-preserving). Racer bodies only
             * (slot < g_traffic_slot_base); the prepared-mesh draw flushes its own
             * batch so the gain can't leak into other geometry. TD5RE_RT_CAR_SUN
             * scales it (0 = off). */
            int car_sun = (slot >= 0 && slot < g_traffic_slot_base && td5_rt_active());
            if (car_sun) td5_plat_render_set_car_sun(td5_render_car_sun_gain());
#ifndef TD5RE_RELEASE
            /* [QA 2026-10-01] Mark this slot as actually BODY-DRAWN in this view.
             * Everything above can skip a car (no mesh, slot state 3, span cull,
             * fade, own-car bumper skip), so "the race has N actors" says nothing
             * about whether a pane shows a car — which is exactly what the chaos
             * "two empty panes" report was. The selftest asserts each pane drew
             * the car its camera targets. Dev builds only; one OR per body. */
            if (view_index >= 0 && view_index < TD5_MAX_VIEWPORTS &&
                slot >= 0 && slot < 32)
                s_actor_drawn_mask[view_index] |= (1u << slot);
#endif
            td5_render_prepared_mesh(mesh);
            if (car_sun) td5_plat_render_set_car_sun(0.0f);
            if (td6_zfix) s_td6_car_zbias = 0.0f;
            td5_render_set_actor_draw_alpha(255);

            /* [S23 2026-06-05] UNIFIED vehicle reflection — TD5 cars now match
             * TD6 cars. The chrome/env-map "mode 2" overlay was a PORT-ONLY
             * enhancement: the original RenderRaceActorForView @0x0040c120 ran it
             * for the PLAYER car only (gate `actor_00 == 0`), and the traffic path
             * RenderRaceActorsForView @0x0040bd20 never ran it [CONFIRMED agent
             * 2026-06-05]. The port had extended it to all racer slots, then had
             * to EXCLUDE ported TD6 cars via !s_vehicle_is_td6 because the overlay
             * painted the scrolling environs "lights" texture onto their grayscale
             * bodies (the user's "lights shader over new cars"). The user asked
             * for ONE unified look matching the TD6 cars — which never run the
             * overlay — so it is now disabled for ALL cars and the divergent
             * !s_vehicle_is_td6 gate is removed. The overlay + projection-effect
             * update are kept behind this flag for easy revert; flip to 1 to
             * restore the all-racer chrome (the TD6 grayscale caveat returns).
             * [2026-06-16] flag moved to file scope so the environs loader skips
             * fetching the textures while the overlay is off. */
            if (s_vehicle_reflection_overlay_enabled &&
                s_proj_effect_mode == 2 && slot < TD5_MAX_RACER_SLOTS &&
                !s_photobooth_active) {
                td5_render_update_projection_effect(slot, actor);
                render_vehicle_reflection_overlay(mesh, slot);
            }

            /* Render wheel ring + brake-light billboards — RACER SLOTS ONLY.
             * [FIX 2026-06-02 traffic-wheel/brake faithfulness] The original
             * renders these ONLY for racers (slots 0..5) via RenderRaceActorForView
             * @0x0040c120 -> RenderVehicleWheelBillboards @0x00446f00 /
             * RenderVehicleTaillightQuads @0x004011c0. Traffic (slots 6..11) goes
             * through the SEPARATE inline branch in RenderRaceActorsForView
             * @0x0040bd20, which draws body + shadow + overlay/smoke only — NO
             * wheel billboards and NO tail-lights [CONFIRMED @ 0x0040bd20 callee
             * list; 0x00446f00 has a single caller = 0x0040c120].
             *
             * The port previously called both for ALL slots, so traffic got
             * wheel billboards built from slot-0's wheel geometry + tire/hubcap
             * textures (the user's "traffic wheels have the wrong texture") and
             * tail-lights the original never draws. Traffic wheels are meant to
             * come solely from the baked body mesh. Gating to racer slots matches
             * the original exactly. (AI racers 1..5 keep their brakes, drawn
             * depth-tested per the 2026-06-02 inter-actor overlay fix; shadows
             * stay in the pre-pass for ALL actors since the traffic branch DOES
             * queue shadow quads.) */
            /* [FIX 2026-06-12 traffic-wheel gate drift] "Racer slots only"
             * must be slot < g_traffic_slot_base, NOT TD5_MAX_RACER_SLOTS:
             * that constant was 6 when the 2026-06-02 fix was written but the
             * N-way work bumped it to 16, silently re-including traffic slots
             * 6..11 — traffic got wheel billboards built from slot-0 wheel
             * geometry again (user-visible as randomly wrong traffic wheels).
             * g_traffic_slot_base is the racer/traffic boundary in every
             * field layout (6 legacy, 16 big splits). */
            /* [WHEEL OVERHAUL 2026-06-12] Unified wheel renderer for ALL
             * vehicle classes. Racers/police/TD6 cars (slot < base) always get
             * wheels; traffic gets the same procedural wheels when the overhaul
             * + traffic toggle are on (its baked mesh wheels still draw — a
             * converter pass to strip them is the follow-up). Brake lights stay
             * racer-only (faithful — traffic never drew them). */
            int is_racer = (slot < g_traffic_slot_base);
            /* [RUN1 2026-09-26] Photo-booth mask / pattern passes
             * (re/tools/td6_photobooth.py sets TD5RE_PB_NO_WHEELS=1): rims come
             * from a shared alloy pool, not the car's hub, so the booth's
             * black-hub swap no longer blanks them and they leaked into the paint
             * body mask. Draw no wheels in those passes. */
            const char *pb_nw = td5_render_photobooth_active() ? getenv("TD5RE_PB_NO_WHEELS") : NULL;
            if (pb_nw && pb_nw[0] == '1') {
                /* no wheels */
            } else if (ghost_alpha >= 0) {
                /* [round G GE item 5] the time-trial ghost: the PLAYER's wheels (slot 0: size, rims), as see-through
                 * as its body (the borrowed traffic slot's own wheels were drawn opaque and traffic-sized) */
                td5_render_set_actor_draw_alpha(ghost_alpha);
                if (wheel_overhaul_enabled()) render_vehicle_wheels_unified(actor, 0);
                else render_vehicle_wheel_billboards(actor, 0);
                td5_render_set_actor_draw_alpha(255);
            } else if (wheel_overhaul_enabled()) {
                if (is_racer || wheel_traffic_enabled())
                    render_vehicle_wheels_unified(actor, slot);
            } else if (is_racer) {
                render_vehicle_wheel_billboards(actor, slot);
            }
            if (is_racer)
                render_vehicle_brake_lights(actor, slot, mesh);
            /* [DYNAMIC LIGHTS] visible front headlamp glow (racers). */
            if (is_racer)
                render_vehicle_headlights(actor, slot);

            /* (Vehicle shadow drawn in the per-view shadow pre-pass above.) */

            /* Tracked-actor marker (cop chase strobes) — orig
             * RenderRaceActorForView @ 0x0040c79c gates:
             *   wanted_mode_enabled != 0 &&
             *   g_wantedTargetTrackerActive != 0 &&
             *   slot == g_wantedTargetSlotIndex (=0)
             * The render call lives in td5_render.c:render_tracked_actor_marker
             * (port of 0x0043cde0). Visuals stay inert in non-wanted modes. */
            /* [COP-CHASE 2026-06-21] The red/blue strobe (cop lights) is TOGGLED
             * on/off with the HORN key. Gate it directly on the siren-toggle state
             * (s_siren_user_enabled) so a horn press flips the lights immediately at
             * full intensity — the marker's own phase animation supplies the flash.
             * Horn toggles the lights + siren together (as in the original); the
             * toggle persists across pause/resume. */
            if (g_td5.wanted_mode_enabled &&
                slot == td5_game_get_wanted_target_slot() &&
                td5_sound_siren_is_enabled()) {
                /* Pass the SAME body transform the mesh used so the strobe stays
                 * welded to the car body. */
                render_tracked_actor_marker(actor, &view_rot, &render_pos, 0x1000);
            }

            /* [POLICE rewrite 2026-06-19] A chasing police cop wears the same
             * red/blue strobe (welded to its body) whenever the POLICE option
             * is on — the chase rewrite's cop identity. Steady full intensity
             * (td5_ai_cop_glow_intensity), independent of the wanted-mode
             * tracker. Runs in this shared per-view actor loop, so it covers
             * both split-screen and single-view automatically. */
            if (g_td5.special_encounter_enabled &&
                (td5_ai_cop_is_chasing(slot) || td5_police_block_lit(slot))) {   /* [round H HH] + roadblock cars */
                render_tracked_actor_marker(actor, &view_rot, &render_pos,
                                            td5_ai_cop_glow_intensity(slot));
            }
            /* [GEO FREE ROAM F10] a pursuing roam cop wears the same strobe (the POLICE option is off in roam;
             * td5_roam_cops_glow is 0 outside a roam session) */
            {
                const int rg = td5_roam_cops_glow(slot);
                if (rg > 0) render_tracked_actor_marker(actor, &view_rot, &render_pos, rg);
            }

            /* Wanted-mode damage indicator overlay — orig
             * RenderRaceActorForView @ 0x0040c7a4 calls
             * UpdateWantedDamageIndicator(slot) unconditionally per actor;
             * the gate (wanted_mode + matching slot) lives inside the
             * called function. Port mirrors orig callsite location. */
            /* [TRAFFIC GATE DRIFT 2026-08-20] is_racer, not TD5_MAX_RACER_SLOTS
             * — same drift the traffic-wheel gate above documents. */
            if (is_racer) {
                td5_hud_update_wanted_damage_indicator(slot);
            }

            /* Smoke effects (0x40C120 tail): called per visible actor per frame.
             * SpawnRearWheelSmokeEffects (0x401330) — burnout hardpoint smoke
             * SpawnVehicleSmokeSprite (0x429CF0) — wanted-target marker smoke
             *
             * Orig at 0x40C793-0x40C7A5 gates SpawnVehicleSmokeSprite on:
             *   g_wantedModeEnabled != 0 AND gWantedDamageState[slot] == 0
             * This isn't general exhaust smoke — it's the cop-chase "wanted
             * target" smoke trail that marks the chased car. In Single Race
             * (game_type != 8) orig never emits it. Port previously called
             * it unconditionally for every visible actor every frame, which
             * is the "smoke never stops emitting" symptom.
             *
             * Also skip for the camera-target actor when this view is in
             * cinematic preset mode (g_raceCameraPresetMode[view] != 0)
             * — matches the original gate at 0x40C120. */
            /* [TRAFFIC GATE DRIFT 2026-08-20] is_racer: g_wanted_damage_state is
             * racer-sized, so a traffic slot both indexed it out of role and let
             * a civilian car emit the wanted-target smoke trail. */
            int wanted_smoke_ok = g_td5.wanted_mode_enabled != 0 &&
                                  is_racer &&
                                  g_wanted_damage_state[slot] == 0;
            /* [POLICE rewrite 2026-06-19] A broken-down TRAFFIC car or COP smokes
             * from its chassis. Restricted to non-racers (slot >= traffic base):
             * a chased racer / the player is also flagged broken-down to END the
             * chase on a hard crash, but the player should NOT smoke for it (that
             * read as "smoke on my own car"). Only traffic/cops get the smoke. */
            /* [REPLAY SMOKE 2026-07-22] A ghost replay skips the sim, so
             * g_actor_broken_down[] resets and wrecks stop smoking. Read the
             * flag recorded per tick during the live race instead. */
            int broken_smoke_ok = !is_racer &&
                (g_replay_mode ? td5_replay_actor_broken(slot)
                               : td5_ai_actor_is_broken_down(slot));
            /* [MP COP CHASE ARREST SMOKE 2026-06-24] A fully-arrested suspect (its
             * wanted damage drained to 0) smokes prominently — the dense roof-lifted
             * WRECK plume — so the busted car visibly reads as caught. The broken-down
             * path above is restricted to non-racers (!is_racer), so the human suspect
             * racers need their own gate here. MP cop chase only; the cop never hits 0
             * (it takes no ram damage) so it never qualifies. */
            int arrested_smoke_ok = g_td5.wanted_mode_enabled != 0 &&
                                    g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE &&
                                    !g_td5.network_active &&
                                    slot < TD5_MAX_RACER_SLOTS &&
                                    td5_game_cop_chase_is_suspect(slot) &&
                                    g_wanted_damage_state[slot] <= 0;
            if (!(slot == camera_target_slot && camera_preset_active)) {
                /* Orig 0x40C7A5: SpawnRandomVehicleSmokePuff(actor, slot) —
                 * engine-rev gated random smoke puff. Called per visible
                 * actor per frame, unconditional on wanted-mode (it's the
                 * "labouring engine" puff visible during slow climbs etc.).
                 * Skipped under cinematic-preset for consistency with the
                 * surrounding rear-wheel/wanted-smoke skip.
                 *
                 * [TRAFFIC CRASH SMOKE 2026-06-21] Restrict these two incidental
                 * emitters to RACERS. For TRAFFIC/cops they fired during the
                 * non-fatal crash-spin (slipping wheels / high RPM while the car
                 * tumbled) and then stopped on recovery — the "smoke during the
                 * crash, gone after recovery" the user reported. Per spec a
                 * traffic car smokes ONLY on a FATAL hit, handled by the
                 * broken-down wreck plume just below; a recovering traffic car
                 * now shows nothing. Racer smoke is unchanged. Knob
                 * TD5RE_TRAFFIC_RECOVER_SMOKE=1 restores the old behaviour. */
                if (is_racer || traffic_recover_smoke_enabled()) {
                    td5_vfx_spawn_random_smoke_puff(actor, view_index);
                    td5_vfx_spawn_rear_wheel_smoke(actor, view_index);
                }
                if (arrested_smoke_ok) {
                    /* Busted suspect: dense roof-lifted plume (same as a wreck) so
                     * the arrested car unmistakably reads as caught. */
                    td5_vfx_spawn_wreck_smoke(actor);
                } else if (broken_smoke_ok) {
                    /* [#5 2026-06-20] A wrecked traffic/cop car smokes from its
                     * ROOF (dense, lifted column) so a totalled car clearly reads
                     * as dead — not the chassis-centre exhaust wisp. */
                    td5_vfx_spawn_wreck_smoke(actor);
                } else if (wanted_smoke_ok) {
                    td5_vfx_spawn_smoke(actor);
                }

                /* [CAR DAMAGE 2026-06-28] Tiered damage smoke (light grey ->
                 * black -> black+fire/sparks) for a damaged car, independent of
                 * the cop-chase plumes above. No-op when CarDamage is off or the
                 * car is undamaged; vfx_spawn_damage_smoke respects the 100-slot
                 * per-view particle budget. */
                {
                    /* [REPLAY SMOKE 2026-07-22] On a ghost replay the hidden
                     * damage-health meter is reset (sim skipped), so read the
                     * tier recorded per tick during the live race instead of
                     * recomputing it. Live play keeps the CarDamage gate. */
                    int dtier = g_replay_mode
                                    ? td5_replay_actor_smoke_tier(slot)
                                    : (td5_damage_enabled()
                                           ? td5_damage_smoke_tier(slot) : 0);
                    if (dtier > 0)
                        td5_vfx_spawn_damage_smoke(actor, dtier);
                }
            }

            actor_render_count++;

            if (render_trace_on())
                TD5_LOG_D(LOG_TAG,
                          "vehicle render: view=%d slot=%d pos=(%.2f, %.2f, %.2f) mesh=%p",
                          view_index, slot,
                          render_pos.x, render_pos.y, render_pos.z,
                          (void *)mesh);
        }

        /* Per-view tire-track emitter dispatch (UpdateTireTrackEmitters
         * @ 0x43FAE0). Original RenderRaceActorForView LAB_0040c7ba body:
         *   if (actor_00 == *(&gPrimarySelectedSlot + view_idx))
         *       UpdateTireTrackEmitters(actor);
         * Only the view-owning actor runs the tire-effect chain — AI cars
         * never reach it. Body+wheel+smoke render still iterates all actors
         * above; only the slip-derived smoke + skid-mark spawn is owner-only.
         * [CONFIRMED @ 0x40C7BA: actor==local_18 gate]
         *
         * function_callers confirms 0x43FAE0 has exactly one caller (0x40C120)
         * and UpdateRear/FrontTireEffects each have one caller (0x43FAE0).
         * No sim-tick path in the original. */
        if (camera_target_slot >= 0 && camera_target_slot < TD5_MAX_RACER_SLOTS) {
            TD5_Actor *owner_actor = td5_game_get_actor(camera_target_slot);
            if (owner_actor && td5_game_get_slot_state(camera_target_slot) != 3) {
                td5_vfx_update_tire_track_emitters(owner_actor, view_index);
            }
        }
    }

    {
        static int s_diag_frame = 0;
        if (s_diag_frame < 60 || (s_diag_frame % 300) == 0) {
            TD5_Actor *a0 = td5_game_get_actor(0);
            TD5_MeshHeader *m0 = td5_render_get_vehicle_mesh(0);
            TD5_LOG_I(LOG_TAG,
                      "DIAG frame=%d cam=(%.1f,%.1f,%.1f) "
                      "actor0_rpos=(%.1f,%.1f,%.1f) "
                      "actors_rendered=%d span_meshes=%d/%d "
                      "mesh0=%p "
                      "clip_near=%d clip_back=%d clip_screen=%d tris_out=%d "
                      "mesh0_radius=%.1f mesh0_origin=(%.1f,%.1f,%.1f)",
                      s_diag_frame,
                      s_camera_pos[0], s_camera_pos[1], s_camera_pos[2],
                      a0 ? a0->render_pos.x : -1.0f,
                      a0 ? a0->render_pos.y : -1.0f,
                      a0 ? a0->render_pos.z : -1.0f,
                      actor_render_count,
                      s_debug_span_meshes_submitted, rendered_spans,
                      (void *)m0,
                      s_debug_clip_near_rejects, s_debug_clip_backface_rejects,
                      s_debug_clip_screen_rejects, s_debug_clip_emitted_tris,
                      m0 ? m0->bounding_radius : -1.0f,
                      m0 ? m0->origin_x : -1.0f,
                      m0 ? m0->origin_y : -1.0f,
                      m0 ? m0->origin_z : -1.0f);
        }
        s_diag_frame++;
    }

    if (rendered_spans > 0) {
        /* Keep the legacy renderer fallback disabled while debugging the
         * strip-backed scene, even if the generated spans clip away. */
        s_scene_has_renderer_geometry = 1;
    }

    if (rendered_spans > 0 && s_debug_fallback_log_count < 10) {
        TD5_LOG_I(RENDER_LOG_TAG,
                  "render view %d: submitted %d span display lists",
                  view_index, rendered_spans);
        s_debug_fallback_log_count++;
    }
}

/* --- Projection --- */

void td5_render_configure_projection(int width, int height)
{
    /*
     * ConfigureProjectionForViewport (0x43E7E0):
     *
     * focal = width * 0.5625   (4:3 assumption: 640*0.5625=360)
     * inv_focal = 1.0 / focal
     *
     * Horizontal frustum half-plane normal:
     *   h_len = sqrt(width*width*0.25 + focal*focal)
     *   h_cos = focal / h_len
     *   h_sin = -(width / (2*h_len))
     *
     * Vertical frustum half-plane normal:
     *   v_len = sqrt(height*height*0.25 + focal*focal)
     *   v_cos = focal / v_len
     *   v_sin = -(height / (2*v_len))
     */
    s_viewport_width  = width;
    s_viewport_height = height;
    s_center_x = (float)width  * 0.5f;
    s_center_y = (float)height * 0.5f;

    /* Focal length. [S01 2026-06-04] Lock the VERTICAL FOV (focal proportional to
     * HEIGHT) instead of the horizontal one. The original ran fixed 4:3, where
     * height*0.75 == width*0.5625 (= 720 at 1280x960) so this is byte-identical at
     * 4:3. On a widescreen / resized window it keeps the same vertical framing
     * (the car and its ground shadow stay in view) and instead widens the
     * horizontal FOV — "Hor+", the expected behavior when the window gets wider.
     * The old width*0.5625 locked the horizontal FOV, so widening the window
     * shrank the vertical FOV and pushed the car's shadow off the bottom. */
    s_focal_length = (float)height * 0.75f;

    /* [FOV DISTORTION FIX 2026-08-03] Cap the HORIZONTAL FOV. Vertical-lock
     * (focal = height*0.75) keeps the vertical framing on a widescreen window but
     * lets the horizontal FOV widen without bound -- at 2560x1351 it reaches
     * ~103 deg, whose extreme wide-angle rectilinear stretch is what distorts
     * near-camera geometry + projected shadows at the screen edges (both the
     * raster pipeline and RT, which reconstructs from the SAME s_focal_length).
     * Raising the focal to whatever a horizontal-FOV cap requires narrows the
     * horizontal view (and shrinks the vertical a little) so the edges stay
     * rectilinear-sane. No-op at <= the cap (so 4:3 is byte-identical to the
     * vertical-lock focal). Knob TD5RE_HFOV_MAX (degrees, default 90; set high
     * e.g. 180 to disable the cap and restore pure Hor+). */
    {
        static float s_hfov_max = -1.0f;
        static int   s_hfov_explicit = 0;
        if (s_hfov_max < 0.0f) {
            const char *e = getenv("TD5RE_HFOV_MAX");
            s_hfov_explicit = (e && e[0]) ? 1 : 0;
            s_hfov_max = s_hfov_explicit ? (float)atof(e) : 90.0f;
            if (s_hfov_max < 40.0f)  s_hfov_max = 40.0f;
            if (s_hfov_max > 175.0f) s_hfov_max = 175.0f;
        }
        /* [SPLIT FOV 2026-08-09] Skip the H-FOV cap for split-screen PANES. A top/
         * bottom (or 3-strip) pane is intentionally ultra-wide (>= ~2.67:1), and the
         * 90-deg cap forces the focal far up there -> vertical FOV cropped to ~41 deg,
         * i.e. the "too zoomed" split view. Letting split panes run pure vertical-lock
         * (Hor+) keeps their vertical framing identical to full-screen and just widens
         * horizontally -- the expected split look. Full-screen still caps (protects
         * ultra-wide MONITORS); an explicit TD5RE_HFOV_MAX override still applies
         * everywhere. (Only ultra-wide horizontal panes actually hit the cap anyway;
         * 2x2 / left-right panes are <= 90 deg and are unaffected either way.) */
        if (s_hfov_explicit || g_td5.split_screen_mode == 0) {
            float half_hfov_rad = s_hfov_max * 0.5f * (3.14159265358979323846f / 180.0f);
            float min_focal = ((float)width * 0.5f) / tanf(half_hfov_rad);
            if (s_focal_length < min_focal) s_focal_length = min_focal;
        }
    }

    s_inv_focal    = 1.0f / s_focal_length;

    /* Near/far clip.
     *
     * [FIX 2026-05-31 distant-building-popin] far_cull is a FIXED constant in
     * the original — round(3.0f * 65000.0f) = 195000, stored at 0x00467360,
     * computed @ 0x0042D47C-0x0042D48E [CONFIRMED]. It is NOT scaled by the
     * pause-menu VIEW slider. The slider instead reduces render distance by
     * lowering the number of MODELS.DAT span ENTRIES walked per frame
     * (effectiveSpans / frac_scaled path @ :1996 and :2110, matching orig
     * RunRaceFrame 0x42BB2E-0x42BC3C [CONFIRMED]).
     *
     * The prior port made far_cull itself slider-driven (5000..65536) — ~3x to
     * ~39x nearer than the original 195000. A span's MODELS.DAT building could
     * be IN the entry window (submitted) yet frustum-REJECTED by the per-mesh
     * bounding-sphere test (td5_render_is_sphere_visible @ :1567 /
     * td5_render_test_mesh_frustum @ :1627) until the camera advanced close
     * enough — so distant buildings "popped" into view and could draw in front
     * of nearer geometry that crossed the threshold on a different frame.
     * Pinning far_cull to the fixed 195000 lets the whole visible scene resolve
     * in a single pass, as the original does ("everything at once").
     *
     * [UPDATED 2026-06-01] far_clip (depth normalization) is now ALSO extended
     * to 195000 (see DEFAULT_FAR_CLIP / DEPTH_NORMALIZE_INV) and the depth
     * buffer upgraded D16->D32_FLOAT, so geometry drawn out to the 195000
     * far-cull gets a real depth value instead of clamping to the far plane and
     * z-fighting. Range and far-cull now intentionally match. */
    s_near_clip = DEFAULT_NEAR_CLIP;
    s_far_clip  = DEFAULT_FAR_CLIP;
    s_far_cull  = DEFAULT_FAR_CULL;   /* orig 0x0042D48E = 195000, slider-independent */
    {
        static int s_farcull_logged = 0;
        if (!s_farcull_logged) {
            TD5_LOG_I(LOG_TAG,
                "far_cull pinned to fixed %.0f (orig 0x42D48E); VIEW slider drives "
                "MODELS.DAT span entry count only, not the frustum far plane",
                s_far_cull);
            s_farcull_logged = 1;
        }
    }

    /* Horizontal frustum half-plane normals */
    float half_w = (float)width * 0.5f;
    float h_len = sqrtf(half_w * half_w + s_focal_length * s_focal_length);
    s_frustum_h_cos =  s_focal_length / h_len;
    s_frustum_h_sin = -half_w / h_len;

    /* Vertical frustum half-plane normals */
    float half_h = (float)height * 0.5f;
    float v_len = sqrtf(half_h * half_h + s_focal_length * s_focal_length);
    s_frustum_v_cos =  s_focal_length / v_len;
    s_frustum_v_sin = -half_h / v_len;

    /* Platform viewport is already set by the caller with the correct x,y offset.
     * Do NOT call td5_plat_render_set_viewport here — it would reset x,y to (0,0)
     * and break split-screen where viewport 1 has a non-zero origin.
     * [RE basis: original SetProjectionCenterOffset only changes center, not clip rect] */
    update_render_camera_from_game();

    {
        float half_fov_rad = atanf(((float)width * 0.5f) / s_focal_length);
        float fov_deg = half_fov_rad * (360.0f / 3.14159265358979323846f);
        if (render_trace_on())
            TD5_LOG_I(LOG_TAG,
                      "projection configured: %dx%d focal=%.1f near=%.1f far=%.1f far_cull=%.1f fov=%.2f",
                      width, height, s_focal_length, s_near_clip, s_far_clip, s_far_cull, fov_deg);
    }

    /* Dump accumulated cull stats every 5 frames. Stats reflect the
     * PREVIOUS frame(s)' mesh-visibility tests; dump first, then reset
     * happens inside the dump fn. */
    {
        static int s_dump_counter = 0;
        s_dump_counter++;
        if (s_dump_counter >= 5) {
            s_dump_counter = 0;
            td5_render_dump_view_dist_stats();
        }
    }
}

/* --- Translucent Primitive Pipeline --- */

/* [ARCH-DIVERGENCE: struct-pool vs raw-byte linked-list; L5 sweep 2026-05-21]
 *   Mirrors InitializeTranslucentPrimitivePipeline @ 0x004312E0. Orig builds the
 *   color LUT (DAT_004aee68 walk with iVar2 += 0x10101, init -0x1000000) AND a
 *   512-entry 8-byte raw pool (heap-alloc'd, flags=0, sort_key=0xFFFF, next
 *   chained sequentially); port carves the color LUT into td5_render_init (same
 *   formula `0xFF000000u | luminance*0x10101`) and lays the same 512-entry pool
 *   out as a typed struct array. Same init values, same free-list chaining, same
 *   active-count = 0 reset. */
void td5_render_init_translucent_pipeline(void)
{
    /*
     * InitializeTranslucentPrimitivePipeline (0x4312E0):
     *
     * 1. Color LUT at 0x4AEE68: already initialized in td5_render_init()
     *
     * 2. Linked-list pool: 512 entries, each 8 bytes:
     *    - 2-byte flags (init to 0)
     *    - 2-byte sort key (init to 0xFFFF)
     *    - 4-byte next pointer (linked sequentially)
     *
     * 3. Active batch count = 0
     */
    s_translucent_count = 0;
    s_translucent_head  = -1; /* empty sorted list */

    /* Build free list: all entries chained sequentially */
    for (int i = 0; i < TRANSLUCENT_POOL_SIZE; i++) {
        s_translucent_pool[i].flags    = 0;
        s_translucent_pool[i].sort_key = 0xFFFF;
        s_translucent_pool[i].record   = NULL;
        s_translucent_pool[i].next     = (i + 1 < TRANSLUCENT_POOL_SIZE) ? (i + 1) : -1;
    }
    s_translucent_free = 0; /* head of free list */
}

void td5_render_queue_translucent_batch(void *record)
{
    /*
     * QueueTranslucentPrimitiveBatch (0x431460):
     * Inserts a primitive command record into the sorted linked-list.
     * Sort key = texture page ID (record+0x02).
     * Maximum 510 active batches.
     */
    if (!record) return;
    if (s_translucent_count >= TRANSLUCENT_MAX_ACTIVE) return;
    if (s_translucent_free < 0) return;

    /* Allocate from free list */
    int idx = s_translucent_free;
    s_translucent_free = s_translucent_pool[idx].next;

    TD5_PrimitiveCmd *cmd = (TD5_PrimitiveCmd *)record;
    uint16_t sort_key = (uint16_t)cmd->texture_page_id;

    s_translucent_pool[idx].flags    = 1;
    s_translucent_pool[idx].sort_key = sort_key;
    s_translucent_pool[idx].record   = record;

    /* Insert into sorted list (ascending by sort_key) */
    int prev = -1;
    int curr = s_translucent_head;

    while (curr >= 0 && s_translucent_pool[curr].sort_key <= sort_key) {
        prev = curr;
        curr = s_translucent_pool[curr].next;
    }

    s_translucent_pool[idx].next = curr;
    if (prev < 0) {
        s_translucent_head = idx;
    } else {
        s_translucent_pool[prev].next = idx;
    }

    s_translucent_count++;
}

/* [ARCH-DIVERGENCE: linked-list bucket walk -> pool-array dispatch;
 *  Phase 5(d) L5 audit 2026-05-21]
 *   Orig FlushQueuedTranslucentPrimitives @ 0x00431340 walks
 *   g_translucentPrimitiveBucketHead's intrusive ushort linked list (each
 *   record at puVar2 points to puVar2+2 = next-link, puVar2 = opcode); it
 *   dispatches via a 7-entry function-pointer table at
 *   PTR_EmitTranslucentTriangleStrip_00473b9c (orig opcodes 0..6 = strip,
 *   strip-dup, projected-tri, projected-quad, billboard-bucket-insert,
 *   strip-direct, quad-direct), then drains the immediate-mode batch via
 *   the same D3D3 vtable call as FlushImmediateDrawPrimitiveBatch (orig
 *   0x004329E0). Port uses a flat pool array (TranslucentBatchEntry
 *   s_translucent_pool[]) with explicit next indices and the same 7-entry
 *   dispatch table (s_dispatch_table); the tail flush calls
 *   flush_immediate_internal which is the ARCH-D'd D3D11 path. Same opcode
 *   semantics; the linked-list -> pool swap is mechanical. */
void td5_render_flush_translucent(void)
{
    /*
     * FlushQueuedTranslucentPrimitives (0x431340):
     * Walk the sorted linked list, dispatching each record through the
     * 7-entry dispatch table. After all records processed, flush any
     * remaining accumulated vertices.
     */
    int curr = s_translucent_head;

    while (curr >= 0) {
        TranslucentBatchEntry *entry = &s_translucent_pool[curr];
        if (entry->record) {
            /* [x64 Stage 3] This branch is UNREACHABLE today:
             * td5_render_queue_translucent_batch is the only writer of
             * entry->record and the only place s_translucent_head becomes
             * non-negative, and it has NO CALLERS (td5_vfx.c documents at
             * :869/:1434 why its paths deliberately bypass it). So the head
             * is always -1 and this loop body never runs.
             *
             * It is kept compiling rather than deleted because it mirrors the
             * original's FlushQueuedTranslucentPrimitives (0x431340). The
             * queued record is a bare on-disk TD5_PrimitiveCmd with no mesh in
             * scope, so vertex resolution here can only use the record's own
             * field -- which is exactly why a queued command must stay
             * self-contained and could never become a mesh-relative offset. */
            const TD5_PrimitiveCmd *cmd = (const TD5_PrimitiveCmd *)entry->record;
            int opcode = cmd->dispatch_type;
            if (opcode >= 0 && opcode <= 6) {
                TD5_PrimitiveCmdRT rt;
                rt.dispatch_type   = cmd->dispatch_type;
                rt.texture_page_id = cmd->texture_page_id;
                rt.triangle_count  = cmd->triangle_count;
                rt.quad_count      = cmd->quad_count;
                rt.vertices        = (TD5_MeshVertex *)(uintptr_t)cmd->vertex_data_ptr;
                s_dispatch_table[opcode](&rt, NULL);
            }
        }
        curr = entry->next;
    }

    /* Flush remaining geometry */
    flush_immediate_internal();

    /* Reset translucent pipeline for next frame */
    td5_render_init_translucent_pipeline();
}

void td5_render_flush_immediate_batch(void)
{
    flush_immediate_internal();
}

/* --- Depth-Sorted Pipeline (4096 Buckets) --- */

void td5_render_queue_projected_entry(void *entry, int bucket, uint32_t flags, int texture_page)
{
    /*
     * QueueProjectedPrimitiveBucketEntry (0x43E550):
     * Insert a primitive entry into a specific depth bucket.
     */
    if (!entry) return;
    if (bucket < 0 || bucket >= DEPTH_BUCKET_COUNT) return;
    if (s_depth_entry_count >= DEPTH_ENTRY_POOL) return;

    int idx = s_depth_entry_count++;

    /* [parallel-build] Bucket entries are consumed at flush time — AFTER the
     * pane's vertex workspace has been reused by later meshes — so copy the
     * primitive's vertices into this entry's fixed arena slot now. (This also
     * fixes the latent shared-blob hazard: a queued prim whose blob verts get
     * re-transformed by a later draw before the flush.) Flags 0x3/0x4 (and
     * the 0x8000000x variants) = 3/4 contiguous TD5_MeshVertex; the raw-N>4
     * path has no live callers and passes through with original semantics. */
    {
        uint32_t f  = flags & 0x7FFFFFFFu;
        int      nv = (f == 0x3u) ? 3 : (f == 0x4u) ? 4 : (int)(flags & 0x7Fu);
        if (nv >= 3 && nv <= 4) {
            TD5_MeshVertex *copy = &g_rs->prim_copy[(size_t)idx * 4];
            memcpy(copy, entry, (size_t)nv * sizeof(TD5_MeshVertex));
            entry = copy;
        }
    }

    s_depth_entries[idx].prim_data    = entry;
    s_depth_entries[idx].flags        = flags;
    s_depth_entries[idx].texture_page = texture_page;
    s_depth_entries[idx].next         = s_depth_buckets[bucket];
    s_depth_buckets[bucket] = idx;
}

void td5_render_flush_projected_buckets(void)
{
    /*
     * FlushProjectedPrimitiveBuckets (0x43E2F0):
     * Iterate all 4096 buckets in order (back-to-front due to XOR inversion
     * during insertion). Process each linked-list entry:
     *
     * - Flag bit 31 clear: raw polygon with explicit vertex count
     * - Flag == 0x80000003: 3-vertex projected triangle
     * - Flag == 0x80000004: 4-vertex projected quad
     *
     * All ultimately go through clip_and_submit_polygon.
     */
    int flushed_entries = 0;

    for (int b = 0; b < DEPTH_BUCKET_COUNT; b++) {
        int idx = s_depth_buckets[b];
        while (idx >= 0 && idx < DEPTH_ENTRY_POOL) {
            DepthBucketEntry *de = &s_depth_entries[idx];
            flushed_entries++;

            if (de->prim_data) {
                /* Set texture page for this primitive */
                if (de->texture_page >= 0 && de->texture_page != s_current_texture_page) {
                    flush_immediate_internal();
                    s_previous_texture_page = s_current_texture_page;
                    s_current_texture_page  = de->texture_page;
                }

                TD5_MeshVertex *verts = (TD5_MeshVertex *)de->prim_data;
                uint32_t flags = de->flags;

                if (flags & 0x80000000u) {
                    /* Immediate primitive (bit 31 set) */
                    if (flags == 0x80000003u) {
                        clip_and_submit_polygon(verts, 3, de->texture_page);
                    } else if (flags == 0x80000004u) {
                        clip_and_submit_polygon(verts, 4, de->texture_page);
                    }
                } else if (flags == 0x3u) {
                    /* Batched billboard quad (type 3, 0x84 stride) */
                    clip_and_submit_polygon(verts, 3, de->texture_page);
                } else if (flags == 0x4u) {
                    /* Batched billboard fan (type 4, 0xB0 stride) */
                    clip_and_submit_polygon(verts, 4, de->texture_page);
                } else {
                    /* Raw polygon: vertex count encoded in low bits */
                    int vert_count = (int)(flags & 0x7F);
                    if (vert_count >= 3 && vert_count <= 8) {
                        clip_and_submit_polygon(verts, vert_count, de->texture_page);
                    }
                }
            }

            idx = de->next;
        }
    }

    /* Flush any remaining vertices */
    flush_immediate_internal();

    if (render_trace_on())
        TD5_LOG_D(LOG_TAG,
                  "projected buckets flushed: entries=%d",
                  flushed_entries);

    /* Reset depth buckets for next frame */
    for (int i = 0; i < DEPTH_BUCKET_COUNT; i++) {
        s_depth_buckets[i] = -1;
    }
    s_depth_entry_count = 0;
}

/* --- Texture Cache --- */

/* [ARCH-DIVERGENCE: struct vs raw-byte texture-page pool; L5 sweep 2026-05-21]
 *   Mirrors ResetTexturePageCacheState @ 0x0040BA60. Orig walks raw byte arrays
 *   (g_textureCacheRuntimeCount[3]+5 stride-8 status+age, g_textureCacheRuntimeCount[8] page-id u32 array)
 *   gated by g_textureCacheRuntimeCount[0x18]/[0x1c] counts; port walks the equivalent
 *   struct-array s_texture_cache[] with identical per-slot reset semantics
 *   (page_id=-1, status=0, age=0, used_this_frame=0). Port adds explicit
 *   current/previous-page invalidation (-1) that orig does in BeginRaceScene. */
void td5_render_reset_texture_cache(void)
{
    /*
     * ResetTexturePageCacheState (0x40BA60):
     * Full cache reset before loading a new track's textures.
     * Clears active count, zeros all slot status/age bytes.
     */
    s_texture_cache_active_count = 0;
    for (int i = 0; i < TEXTURE_CACHE_SLOTS; i++) {
        s_texture_cache[i].page_id        = -1;
        s_texture_cache[i].status          = 0;
        s_texture_cache[i].age             = 0;
        s_texture_cache[i].used_this_frame = 0;
    }
    s_current_texture_page  = -1;
    s_previous_texture_page = -1;
}

/* [CONFIRMED @ 0x0040BA10 AdvanceTexturePageUsageAges; L5 sweep 2026-05-21]
 *   Byte-faithful: same LRU sweep -- per-slot if-used reset-age + clear-flag
 *   else increment-with-0xFF-saturate. Orig walks raw byte arrays at
 *   g_textureCacheRuntimeCount[0]/[3]+5; port walks struct-array field equivalents with
 *   identical loop ordering. */
void td5_render_advance_texture_ages(void)
{
    /*
     * AdvanceTexturePageUsageAges (0x40BA10):
     * Called from EndRaceScene. Per texture page slot:
     * - If used this frame: reset age to 0, clear used flag
     * - If not used: increment age (saturate at 0xFF)
     * Drives LRU eviction when cache is full.
     */
    for (int i = 0; i < TEXTURE_CACHE_SLOTS; i++) {
        if (s_texture_cache[i].page_id < 0) continue;

        if (s_texture_cache[i].used_this_frame) {
            s_texture_cache[i].age = 0;
            s_texture_cache[i].used_this_frame = 0;
        } else {
            if (s_texture_cache[i].age < 0xFF) {
                s_texture_cache[i].age++;
            }
        }
    }
}

/* Set when the reflection overlay is mid-draw so type-2 pages (env-map) do
 * not switch the preset away from the manually-set ADDITIVE. Without this,
 * the per-bind preset switch overrides ADDITIVE with TRANSLUCENT_ANISO and
 * the reflection paints opaquely over the car body (bug: "cars render only
 * the reflection texture"). */
/* s_in_reflection_overlay moved to RenderScratch (Phase B Stage 1). */

/* Dispatch render preset per tpage transparency type.
 * BindRaceTexturePage @ 0x0040B660 switch:
 *   type 0 → ALPHABLENDENABLE=0 (opaque)                  [CONFIRMED @ 0x0040B6B0]
 *   type 1 → ALPHABLENDENABLE=1, SRCALPHA/INVSRCALPHA     [CONFIRMED @ 0x0040B6CC]
 *   type 2 → same D3D state as type 1, no ZWRITE write    [CONFIRMED @ 0x0040B6CC, same case]
 *   type 3 → ALPHABLENDENABLE=1, ONE/ONE (additive)       [CONFIRMED @ 0x0040B6E8]
 *
 * Types 1 and 2 are BOTH binary color-key (0/255 pixel alpha, baked in
 * td5_asset.c). They differ only in z-write:
 *   type 1 = OPAQUE_LINEAR      (blend off, z_write on)
 *   type 2 = TRANSLUCENT_ANISO  (SRCALPHA/INVSRCALPHA blend, z_write OFF) —
 *            matches BindRaceTexturePage's "same state as type 1, no ZWRITE".
 *            With binary color-key alpha the SRCALPHA blend is visually opaque;
 *            it is NOT a 50% translucency (that was an earlier misreading — the
 *            0x80 pixel-alpha bake that produced it has been removed).
 *
 * Reflection overlay carve-out: when s_in_reflection_overlay is set, the
 * caller has explicitly chosen ADDITIVE for chrome highlights — keep it. */
void td5_render_apply_page_blend_preset(int page_id)
{
    int t = td5_asset_get_page_transparency(page_id);
    TD5_RenderPreset p;
    if (s_in_reflection_overlay) return; /* preserve caller's ADDITIVE preset */
    if (s_in_sky_draw)           return; /* preserve caller's SKY preset */
    if (t == 3)      p = TD5_PRESET_ADDITIVE;
    else if (t == 2) p = TD5_PRESET_TRANSLUCENT_ANISO;
    /* [foliage occlusion 2026-08-17] A type-1 cutout page drawn as a BILLBOARD
     * (tree/sign) uses FOLIAGE_CUTOUT: alpha-tested OPAQUE with z-write ON, so it
     * correctly occludes houses/geometry behind it and is occluded in front. This
     * REPLACES the earlier TRANSLUCENT_ANISO promotion (blend on, z-write OFF),
     * which left no depth -> houses drawn afterward painted over the tree and the
     * sparse canopy blended the background through (the "trees don't render over
     * the houses behind them" bug). Edge cleanup (dither merge, alpha-weighted RGB
     * so there's no black top-border fringe) is done shader-side in SampleFoliageAA,
     * still gated by the same foliage-AA signal. Non-billboard type-1 world geometry
     * (s_bb_foliage_aa==0) stays OPAQUE_LINEAR — faithful hard cutout, unchanged. */
    else if (t == 1 && s_bb_foliage_aa) p = TD5_PRESET_FOLIAGE_CUTOUT;
    /* [R15 items 10/11 2026-09-06] A type-1 page drawn as ordinary WORLD
     * geometry -- a city railing, fence or sign -- used to fall through to
     * OPAQUE_LINEAR, whose alpha_ref of 1 keeps every LINEAR-interpolated texel
     * with alpha >= 1/255. On the balustrade page that is measurably fatal:
     * median baluster 2 texels, 97% of runs <= 3, and a one-texel bilinear
     * dilation lifts coverage 43% -> 69%, so the gaps close and the railing
     * renders near-solid, OCCLUDING the road and the wall behind it. That is
     * the reported "clipping over" -- a validated per-quad SAT pass proved
     * there is no geometric interpenetration to explain it.
     *
     * WORLD_CUTOUT is OPAQUE_LINEAR at alpha_ref 0x80, which keeps a 2-texel
     * bar 2 texels wide. Cached, not read per draw: this runs once per drawn
     * page per frame. */
    else if (t == 1) {
        static int s_world_cutout = -1;
        if (s_world_cutout < 0) {
            const char *e = getenv("TD5RE_R15_WORLD_CUTOUT");
            s_world_cutout = (e && e[0] == '0') ? 0 : 1;   /* default ON */
        }
        p = s_world_cutout ? TD5_PRESET_WORLD_CUTOUT : TD5_PRESET_OPAQUE_LINEAR;
    }
    else             p = TD5_PRESET_OPAQUE_LINEAR;
    /* [dynamic-traffic] A fading car body must alpha-blend regardless of page
     * type. Additive pages keep ONE/ONE (the fade is folded into their RGB by
     * the flush fixup); opaque/color-key pages remap to the fade preset whose
     * alpha_ref=1 won't clip sub-50% fade alphas like ANISO's 0x80 would. */
    if (s_actor_draw_alpha < 255 && p != TD5_PRESET_ADDITIVE)
        p = TD5_PRESET_VEHICLE_FADE;
    td5_plat_render_set_preset(p);
    /* [perf/log-hygiene] Called once per drawn page every frame — silent unless
     * TD5RE_TRACE_BLEND=1 (was an unconditional [DBG] emitting ~20+ lines/frame,
     * a major contributor to the 1 GB log + per-frame disk-I/O frame stall). */
    {
        static int s_trace_blend = -1;
        if (s_trace_blend < 0) {
            const char *e = getenv("TD5RE_TRACE_BLEND");
            s_trace_blend = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (s_trace_blend)
            TD5_LOG_D(LOG_TAG, "page_blend_preset: page=%d type=%d preset=%d", page_id, t, (int)p);
    }
}

int td5_render_bind_texture_page(int page_id)
{
    /*
     * BindRaceTexturePage (0x40B660):
     * Resolves page ID to cache slot, binds to GPU.
     * If page not resident, triggers texture streaming scheduler.
     * Returns 1 on success, 0 if page could not be bound.
     */
    if (page_id < 0) return 0;

    /* Check if already the current texture */
    if (page_id == s_current_texture_page) return 1;

    /* [Phase B render-transform] Recording (worker building a pane list): touch
     * NO shared GPU state. Track the per-pane current page (so flush_immediate's
     * bind records correctly) and record the bind intent; the cache lookup + GPU
     * bind + blend preset are resolved on the serial replay. */
    if (td5_rcmd_recording()) {
        s_previous_texture_page = s_current_texture_page;
        s_current_texture_page  = page_id;
        td5_rcmd_bind_page(page_id, s_bb_foliage_aa);   /* carry foliage-AA billboard bit to replay */
        return 1;
    }

    s_debug_texture_bind_calls++;

    /* Search cache for this page */
    int found_slot = -1;
    for (int i = 0; i < TEXTURE_CACHE_SLOTS; i++) {
        if (s_texture_cache[i].page_id == page_id) {
            found_slot = i;
            break;
        }
    }

    if (found_slot >= 0) {
        /* Page is resident: mark as used, bind */
        s_texture_cache[found_slot].used_this_frame = 1;
        s_previous_texture_page = s_current_texture_page;
        s_current_texture_page  = page_id;
        s_debug_texture_cache_hits++;

        td5_plat_render_bind_texture(found_slot);
        td5_render_apply_page_blend_preset(page_id);
        if ((g_tick_counter % 60u) == 0u) {
            TD5_LOG_D(LOG_TAG,
                      "texture bind: hit page=%d slot=%d active=%d",
                      page_id, found_slot, s_texture_cache_active_count);
        }
        return 1;
    }

    /* Page not resident: find a free slot or evict oldest (LRU) */
    int best_slot = -1;
    uint8_t oldest_age = 0;
    int evicted_page = -1;

    for (int i = 0; i < TEXTURE_CACHE_SLOTS; i++) {
        if (s_texture_cache[i].page_id < 0) {
            best_slot = i;
            break;
        }
        if (s_texture_cache[i].age > oldest_age) {
            oldest_age = s_texture_cache[i].age;
            best_slot  = i;
        }
    }

    if (best_slot < 0) return 0; /* cache completely full, no eviction possible */

    s_debug_texture_cache_misses++;
    if (s_texture_cache[best_slot].page_id >= 0) {
        evicted_page = s_texture_cache[best_slot].page_id;
        s_debug_texture_cache_evictions++;
    }

    /* Allocate/evict slot */
    s_texture_cache[best_slot].page_id        = page_id;
    s_texture_cache[best_slot].status          = 1;
    s_texture_cache[best_slot].age             = 0;
    s_texture_cache[best_slot].used_this_frame = 1;

    if (s_texture_cache_active_count < TEXTURE_CACHE_SLOTS)
        s_texture_cache_active_count++;

    s_previous_texture_page = s_current_texture_page;
    s_current_texture_page  = page_id;

    /* Bind (the actual texture upload happens in td5_asset streaming scheduler) */
    td5_plat_render_bind_texture(best_slot);
    td5_render_apply_page_blend_preset(page_id);
    if ((g_tick_counter % 60u) == 0u) {
        TD5_LOG_D(LOG_TAG,
                  "texture bind: miss page=%d slot=%d evicted=%d active=%d",
                  page_id, best_slot, evicted_page, s_texture_cache_active_count);
    }
    return 1;
}

/* --- Environment Map UV Generation (0x43DEC0) --- */

/* g_projectionDepthBias mirrors the original's integer at 0x00467368.
 * ConfigureProjectionForViewport @ 0x0043E7E0 writes 0x1000 (= 4096) at
 * race init; trackside camera presets 0 and 6 overwrite it with a clamped
 * per-frame depth value (clamp floor 0x1000). For chase/cockpit/default
 * cameras it persists at 0x1000 — which is what the reflection overlay
 * will see on Moscow. Mode-3 UV math divides 16.0 by this. */
int g_projectionDepthBias = 0x1000;

/**
 * ApplyMeshProjectionEffect (0x43DEC0):
 * Overwrites the mesh's per-vertex proj_u/proj_v based on the slot's
 * projection mode (set earlier by SetProjectionEffectState @ 0x0043E210).
 *
 *   Mode 1  (planar scroll; used for trees / tunnels / bridges):
 *     U = pos_x * (1/1500) + 0.5                                 [_DAT_0045d774, _DAT_0045d5d0]
 *     V = (scroll + pos_z) * (1/750)                             [_DAT_0045d770]
 *     Primitive-gated by normals[i].visible_flag (original reads iVar14+0xC).
 *
 *   Mode 2  (yaw-rotated chrome; dead code on real tracks, retained for completeness):
 *     U = (cos*pos_x - sin*pos_z + mesh.origin_x * 1/8192) * 1/2048  [_DAT_0045d778, _DAT_0045d77c]
 *     V = (cos*pos_z + sin*pos_x + mesh.origin_z * 1/8192) * 1/1024  [_DAT_0045d6a0]
 *
 *   Mode 3  (world-anchor sphere-map; used for SUN zone on Moscow et al.):
 *     anchor_view = basis · (slot.anchor_world - camera_world)
 *     depth       = 16.0 / g_projectionDepthBias   (= 16/4096 = 0.00390625)
 *     U = (n.x * m[0] + m[1]*n.y + m[2]*n.z) * 0.375  +  (vert.view_x - anchor_view.x) * depth  +  0.625
 *     V = (n.x * m[3] + m[4]*n.y + m[5]*n.z) * 0.375  +  (vert.view_y - anchor_view.y) * depth  +  0.75
 *     where n = per-vertex MODEL-SPACE NORMAL (from normals_offset, stride 16 bytes;
 *     the original's pfVar9 buffer in mode 3), m = g_currentRenderTransform rows 0/1
 *     (the model-to-view rotation = s_render_transform), basis = camera world-to-view
 *     rotation (= s_camera_basis = DAT_004aafe0 at runtime). [_DAT_0045d788 = 0.375,
 *     _DAT_0045d784 = 0.625, _DAT_0045d780 = 0.75, _DAT_0045d628 = 16.0]
 *
 *     Key: the rotated term uses the vertex NORMAL (unit vector), so it contributes
 *     at most ±0.375 to the UV — the "sphere map" dominant term. Previous port tried
 *     to use model-space POSITION here and produced the "tiny white dots" regression.
 */
void td5_render_apply_mesh_projection_effect(TD5_MeshHeader *mesh, int slot)
{
    const ProjectionEffectState *pe;
    TD5_MeshVertex  *verts;
    TD5_VertexNormal *normals;
    int vert_count, mode, i;

    if (!mesh) return;
    if (slot < 0 || slot >= TD5_ACTOR_MAX_TOTAL_SLOTS) return;
    pe = &s_proj_effect[slot];
    mode = pe->sub_mode;

    /* [parallel-build] proj_u/proj_v writes target the pane workspace copy
     * (mode 3 also READS view_x/view_y, which only exist there).
     * [x64 Stage 2] The derived-normals tag moved out of bit 0 of the pointer
     * into runtime_flags, so no masking is needed here any more. */
    verts      = rs_vtx_rebase(mesh->vertices);
    normals    = mesh->normals;
    vert_count = mesh->total_vertex_count;
    if (!verts || vert_count <= 0) return;

    if (mode == 1) {
        /* _DAT_0045d774 = 1/1500 ≈ 0.00066666, _DAT_0045d5d0 = 0.5,
         * _DAT_0045d770 = 1/750 ≈ 0.00133333. scroll = slot+0x08 accumulator. */
        float scroll = pe->scroll_offset;
        for (i = 0; i < vert_count; i++) {
            /* Original gates the primitive by normals[i].visible_flag != 0.
             * With no primitive-level loop structure exposed here we gate per-vertex
             * for an equivalent visual — invisible vertices retain prior UVs. */
            if (normals && normals[i].visible_flag == 0) continue;
            verts[i].proj_u = verts[i].pos_x * (1.0f / 1500.0f) + 0.5f;
            verts[i].proj_v = (scroll + verts[i].pos_z) * (1.0f / 750.0f);
        }
    } else if (mode == 2) {
        /* _DAT_0045d778 = 1/2048, _DAT_0045d6a0 = 1/1024, _DAT_0045d77c = 1/8192.
         * The mesh-origin bias comes from mesh header +0x1C/+0x24 in the original;
         * our TD5_MeshHeader has those as origin_x/y/z at the same offsets. */
        float cos_h  = pe->cos_heading;
        float sin_h  = pe->sin_heading;
        float bias_u = mesh->origin_x * (1.0f / 8192.0f);
        float bias_v = mesh->origin_z * (1.0f / 8192.0f);
        for (i = 0; i < vert_count; i++) {
            if (normals && normals[i].visible_flag == 0) continue;
            float vx = verts[i].pos_x;
            float vz = verts[i].pos_z;
            verts[i].proj_u = (cos_h * vx - sin_h * vz + bias_u) * (1.0f / 2048.0f);
            verts[i].proj_v = (vz * cos_h + sin_h * vx + bias_v) * (1.0f / 1024.0f);
        }
    } else if (mode == 3) {
        const float *mv  = s_render_transform.m;
        const float *cam = s_camera_basis;
        /* Anchor in view space: TransformVector3ByBasis(DAT_004aafe0, slot.anchor - camera_world).
         * The port's s_camera_basis mirrors DAT_004aafe0 (camera world-to-view rotation).
         * Use the PER-PANE baked camera pos (s_camera_pos) not the shared g_cameraPos. */
        float dx = pe->anchor_x - s_camera_pos[0];
        float dy = pe->anchor_y - s_camera_pos[1];
        float dz = pe->anchor_z - s_camera_pos[2];
        float anchor_vx = cam[0] * dx + cam[1] * dy + cam[2] * dz;
        float anchor_vy = cam[3] * dx + cam[4] * dy + cam[5] * dz;
        const float rot_scale   = 0.375f;                                 /* _DAT_0045d788 */
        const float depth_scale = 16.0f / (float)g_projectionDepthBias;   /* _DAT_0045d628 / g_projectionDepthBias */
        const float bias_u      = 0.625f;                                 /* _DAT_0045d784 */
        const float bias_v      = 0.75f;                                  /* _DAT_0045d780 */

        if (!normals) {
            /* Mesh has no per-vertex normals — skip mode-3 silently. */
            return;
        }
        for (i = 0; i < vert_count; i++) {
            float nx = normals[i].nx;
            float ny = normals[i].ny;
            float nz = normals[i].nz;
            float u_rot = (nx * mv[0] + mv[1] * ny + mv[2] * nz) * rot_scale;
            float v_rot = (nx * mv[3] + mv[4] * ny + mv[5] * nz) * rot_scale;
            verts[i].proj_u = u_rot + (verts[i].view_x - anchor_vx) * depth_scale + bias_u;
            verts[i].proj_v = v_rot + (verts[i].view_y - anchor_vy) * depth_scale + bias_v;
        }
    }
    /* mode 0 or unknown: leave proj_u/proj_v untouched. */
}

/* --- Environs Texture Loading --- */

int td5_render_load_environs_textures(int level_number)
{
    /*
     * LoadEnvironmentTexturePages (0x42F990):
     * Loads the per-track environs name list for this level (table at
     * exe VA 0x0046bb1c, mirrored in td5_environs_table.inc) and delegates
     * to td5_asset for PNG loading and GPU upload. Also caches the level
     * number for per-frame zone dispatch and resets each actor's light-zone
     * index so the next frame re-runs the zone walk from scratch.
     */
    s_environs_level = level_number;
    for (int i = 0; i < TD5_ACTOR_MAX_TOTAL_SLOTS; i++) s_actor_light_zone[i] = 0;

    /* [2026-06-16] Only fetch the environs REFLECTION textures when the chrome
     * overlay that consumes them is enabled — it's disabled (unified car look),
     * so skip the load entirely (the textures were loaded-but-never-drawn). The
     * per-span light-zone setup above (s_environs_level / s_actor_light_zone) is
     * a SEPARATE system and stays unconditional. */
    if (s_vehicle_reflection_overlay_enabled) {
        s_envmap_page_count = td5_asset_load_environs_pages(
            level_number, ENVMAP_TEXTURE_PAGE_BASE, ENVMAP_MAX_PAGES, s_envmap_pages);
    } else {
        s_envmap_page_count = 0;
    }

    /* Enable projection effect if we loaded at least one texture */
    s_proj_effect_mode = (s_envmap_page_count > 0) ? 2 : 0;

    TD5_LOG_I(LOG_TAG, "environs: loaded %d textures, effect_mode=%d",
              s_envmap_page_count, s_proj_effect_mode);

    /* Reverse-direction light-zone span mirror is gated on g_td5.reverse_direction
     * in tl_reverse_mirror_span(); log it once per level load so the reverse
     * "interior shader" fix is visible in engine.log without per-frame spam. */
    if (g_td5.reverse_direction)
        TD5_LOG_I(LOG_TAG,
                  "reverse light-zone span mirror ACTIVE for level %d (forward-frame remap of STRIPB spans)",
                  level_number);

    return s_envmap_page_count;
}
