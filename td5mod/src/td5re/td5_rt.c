/**
 * td5_rt.c -- game-side ray-traced lighting layer (LIGHTING QUALITY: HIGH).
 * PORT-ONLY. See docs/plans/RT_LIGHTING_PLAN.md and td5_rt.h.
 *
 * Phase 0: capability + activation predicates.
 * Phase 1: world-space geometry feed (track span table + active actor meshes)
 *   into the wrapper's acceleration structures, per-frame TLAS assembly, and a
 *   primary-ray debug view (TD5RE_RT_DEBUGVIEW) used to prove the AS matches the
 *   raster world before the shadow/reflection phases build on it.
 *
 * Coordinate space: FLOAT world units (24.8 / 256.0, +Y down). Track strip
 * vertices are integer world units natively; camera position (24.8) is scaled
 * by 1/256; actor render_pos is already world_pos/256.
 */
#include "td5_rt.h"
#include "td5re.h"          /* g_td5 (INI: lighting_quality, lighting_enabled) */
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_types.h"
#include "td5_track.h"
#include "td5_render.h"
#include "td5_asset.h"      /* [P2] td5_asset_get_page_transparency (cutout classing) */
#include "td5_material.h"   /* [P2] td5_material_id_for_page                          */
#include "td5_camera.h"
#include "td5_race_state.h"
#include "td5_ai.h"
#include "td5_input.h"      /* td5_input_is_playback_active (chassis-lift parity) */
#include "td5_roam_mode.h"  /* [round UA] td5_roam_active: no RT world feed in roam */
#include "td5_roam_render.h" /* [round F FC] the resident roam tiles feed the TLAS */
#include "td5_rt_bench.h"   /* [round F FC item 4] the lighting benchmark rides the RT frame */
#include "td5_roam_route_ui.h" /* [round G GD item 2] the drive HUD's notice line */
#include "td5_i18n.h"         /* [round G GD item 2] TR() for that notice */
#include "../../../re/include/td5_actor_struct.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* One-shot diagnostic (TD5RE_RT_DIAG=1): dump feed stats to log/rt_diag.log. */
static int rt_diag_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_RT_DIAG", 0, 0, 1);
    return v;
}
static void rt_diag(const char *fmt, ...)
{
    FILE *f;
    if (!rt_diag_on()) return;
    f = fopen("log/rt_diag.log", "a");
    if (f) { va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap); fputc('\n', f); fflush(f); fclose(f); }
}

/* -1 = unread (seed on first query). 0 = LOW, 1 = HIGH. Sourced from the
 * [Lighting] Quality INI key (g_td5.ini.lighting_quality); the TD5RE_RT env knob
 * is a dev A/B override that wins when set. td5_rt_set_quality (menu toggle)
 * overwrites it at runtime for an instant LOW<->HIGH switch. */
static int s_quality_high = -1;
static int rt_roam_fallen(void);   /* [round F FC] FREE ROAM feed, below */

static int rt_quality_seed(void)
{
    if (s_quality_high < 0) {
        const char *e = getenv("TD5RE_RT");
        if (e && e[0])
            s_quality_high = atoi(e) ? 1 : 0;           /* dev override */
        else
            s_quality_high = g_td5.ini.lighting_quality ? 1 : 0;
    }
    return s_quality_high;
}

int td5_rt_available(void)
{
    return td5_plat_rt_available();
}

/* [CAR SHADOW 2026-08-06] see td5_rt.h. Default OFF: cars are grounded by the
 * soft blob (td5_render_effects.c), not the laggy/wheel-less RT car cast. */
int td5_rt_car_cast_shadow(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        /* [round X item 2, 2026-12-01] was td5_env_flag_on (unset = ON), which
         * contradicted this comment, td5_rt.h and commit 828b1f3a: at LIGHTING
         * HIGH cars lost the blob and kept no grounding shadow. Only an
         * explicit TD5RE_RT_CAR_CAST=1 restores the RT car cast now. */
        s_on = td5_env_flag_off("TD5RE_RT_CAR_CAST");
        TD5_LOG_I("rt", "car grounding shadow: %s (TD5RE_RT_CAR_CAST=%d)",
                  s_on ? "RT car cast" : "soft blob", s_on);
    }
    return s_on;
}

/* [round G GD item 3] see td5_rt.h. Mariano 2026-12-06: in FREE ROAM the ground shadows are ray traced when RT
 * is on, the old ones only when RT is off, never both. The race tracks keep the blob (TD5RE_RT_CAR_CAST). */
int td5_light2_active(void);
int td5_light2_sun_shadows(void);
static int rt_roam_car_shadow_knob(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_ROAM_RT_CAR_SHADOW", 1, 0, 1);
        TD5_LOG_I("rt", "free roam car shadows with RT on: %s (TD5RE_ROAM_RT_CAR_SHADOW=%d)",
                  v ? "ray traced, no blob" : "soft blob (as before)", v);
    }
    return v;
}
int td5_rt_car_shadow_traced(void)
{
    int on = td5_rt_active() && td5_light2_active() && td5_light2_sun_shadows() &&
             (td5_rt_car_cast_shadow() || (td5_roam_active() && rt_roam_car_shadow_knob()));
    static int s_last = -1;
    if (on != s_last) {   /* transitions only: this is read per car per pane */
        s_last = on;
        TD5_LOG_I("rt", "car ground shadows: %s (rt=%d roam=%d)", on ? "RAY TRACED (blob off)" : "blob / quad",
                  td5_rt_active(), td5_roam_active());
    }
    return on;
}
static unsigned s_cs_cast_frames, s_cs_roam_frames;
void td5_rt_car_shadow_stats(int reset, unsigned *cast_frames, unsigned *roam_frames)
{
    if (reset) { s_cs_cast_frames = 0; s_cs_roam_frames = 0; }
    if (cast_frames) *cast_frames = s_cs_cast_frames;
    if (roam_frames) *roam_frames = s_cs_roam_frames;
}

int td5_rt_quality_high(void)
{
    return rt_quality_seed();
}

void td5_rt_set_quality(int high)
{
    s_quality_high = high ? 1 : 0;
}

/* [RT2 P8, reworked round UA 2026-11-08] LIGHTING OPTIONS -> the RT passes.
 *
 * Before round UA this function _putenv'd TD5RE_RT_* knobs "only if unset", and
 * every pass latched its knob in a function-static on first use. The first call
 * (startup) therefore set every knob, every later call (the menu) found it set
 * and did nothing, and the passes had latched anyway: a LIGHTING OPTIONS change
 * did NOTHING until the game was restarted (measured round UA: SHADOW QUALITY
 * HIGH -> LOW in the menu left rgen_shadow at 8 rays for the rest of the run).
 *
 * Now the passes ask the getters below EVERY frame. A getter returns the user's
 * explicit env override when one was set before launch (dev A/B, unchanged
 * contract), otherwise it derives the value live from g_td5.ini.rt_*, so a menu
 * change applies on the next rendered frame. */
static int rt_env_i(const char *key, int *cache)
{
    /* *cache: -2 unread, -1 not set, else the value. Read once: nothing in the
     * game writes these keys any more, so an env value is the user's. */
    if (*cache == -2) {
        const char *e = getenv(key);
        *cache = (e && e[0]) ? atoi(e) : -1;
        if (*cache < -1) *cache = 0;
    }
    return *cache;
}
static float rt_env_f(const char *key, float *cache, int *state)
{
    if (*state == -2) {
        const char *e = getenv(key);
        if (e && e[0]) { *cache = (float)atof(e); *state = 1; } else *state = -1;
    }
    return (*state > 0) ? *cache : -1.0f;
}

int td5_rt_opt_shadow_rays(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_RAYS", &c);
    if (v < 0) v = g_td5.ini.rt_shadow_rays;
    return v < 1 ? 1 : (v > 16 ? 16 : v);
}
float td5_rt_opt_refl_dist(void)
{
    static float c; static int st = -2; float v = rt_env_f("TD5RE_RT_REFL_DIST", &c, &st);
    if (v >= 0.0f) return v;
    return (g_td5.ini.rt_reflection_rng <= 0) ? 4000.0f :
           (g_td5.ini.rt_reflection_rng == 1) ? 50000.0f : 10000000.0f;
}
int td5_rt_opt_gi_on(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_GI", &c);
    return (v >= 0) ? (v != 0) : (g_td5.ini.rt_gi_quality > 0);
}
int td5_rt_opt_gi_rays(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_GI_RAYS", &c);
    if (v < 0) v = (g_td5.ini.rt_gi_quality >= 2) ? 4 : 2;
    return v < 1 ? 1 : (v > 16 ? 16 : v);
}
int td5_rt_opt_light_rays(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_LIGHT_RAYS", &c);
    if (v < 0) v = (g_td5.ini.rt_light_quality > 0) ? 2 : 1;
    return v < 1 ? 1 : (v > 16 ? 16 : v);
}
float td5_rt_opt_light_cone_soft(void)
{
    static float c; static int st = -2; float v = rt_env_f("TD5RE_RT_LIGHT_CONE_SOFT", &c, &st);
    if (v < 0.0f) v = (g_td5.ini.rt_light_quality > 0) ? 0.15f : 0.0f;
    return v > 1.0f ? 1.0f : v;
}
int td5_rt_opt_sun_disc(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_SUN_DISC", &c);
    return (v >= 0) ? (v != 0) : (g_td5.ini.rt_sun_probe > 0);
}
int td5_rt_opt_sun_probe(void)
{
    /* SUN & SKY CLASSIC used to drop only the disc; the image-probe sun stayed
     * on (TD5RE_SUN_PROBE, never tied to the row). Round UA ties it: CLASSIC =
     * zone sun, no disc, as the row has always said. */
    static int c = -2; int v = rt_env_i("TD5RE_SUN_PROBE", &c);
    return (v >= 0) ? (v != 0) : (g_td5.ini.rt_sun_probe > 0);
}
int td5_rt_opt_reflections(void)
{
    /* REFLECTIONS OFF used to write g_td5.ini.reflections = 0 (the shared
     * screen-space SSR toggle, persisted) and never set it back, so OFF -> FULL
     * left every reflection off, LOW included, until CUSTOM PERFORMANCE was
     * touched. Now OFF only gates the RT reflection pass in HIGH. */
    return g_td5.ini.rt_reflection_q > 0;
}
int td5_rt_opt_shadow_half(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_SHADOW_HALF", &c);
    return (v >= 0) ? (v != 0) : (g_td5.ini.rt_shadow_res == 0);   /* SHADOW DETAIL HALF */
}
int td5_rt_opt_refl_half(void)
{
    static int c = -2; int v = rt_env_i("TD5RE_RT_REFL_HALF", &c);
    return (v >= 0) ? (v != 0) : (g_td5.ini.rt_reflection_q == 1);  /* REFLECTIONS HALF */
}

void td5_rt_apply_lighting_options(void)
{
    /* Kept as the single "options changed" hook (startup, LIGHTING OPTIONS,
     * PERFORMANCE tiers). Everything above is live; this only logs. */
    rt_diag("P8 lighting options: rays=%d refl_dist=%.0f gi=%d/%d light=%d/%.2f "
            "sun_probe=%d refl=%d shadow_half=%d refl_half=%d",
            td5_rt_opt_shadow_rays(), (double)td5_rt_opt_refl_dist(),
            td5_rt_opt_gi_on(), td5_rt_opt_gi_rays(),
            td5_rt_opt_light_rays(), (double)td5_rt_opt_light_cone_soft(),
            td5_rt_opt_sun_probe(), td5_rt_opt_reflections(),
            td5_rt_opt_shadow_half(), td5_rt_opt_refl_half());
    TD5_LOG_I("rt", "lighting options: quality=%d rays=%d shadow_half=%d refl=%d(half=%d) "
              "range=%.0f gi=%d(rays %d) lights=%d sun_probe=%d",
              g_td5.ini.lighting_quality, td5_rt_opt_shadow_rays(), td5_rt_opt_shadow_half(),
              td5_rt_opt_reflections(), td5_rt_opt_refl_half(), (double)td5_rt_opt_refl_dist(),
              td5_rt_opt_gi_on(), td5_rt_opt_gi_rays(), td5_rt_opt_light_rays(),
              td5_rt_opt_sun_probe());
}

/* [round UA 2026-11-08] Start the background RT pipeline compile (state
 * object) when LIGHTING is HIGH, so the race load does not wait for it. Cheap
 * to call every frame: the backend no-ops once started / built. */
void td5_rt_prewarm(void)
{
    if (!td5_rt_available() || !rt_quality_seed() || !g_td5.ini.lighting_enabled) return;
    td5_plat_rt_prewarm();
}

int td5_rt_active(void)
{
    if (!td5_rt_available()) return 0;    /* no DXR device -> auto-fallback to LOW */
    if (!rt_quality_seed())  return 0;    /* LIGHTING QUALITY = LOW               */
    if (!g_td5.ini.lighting_enabled) return 0;  /* [Lighting] Enabled master gate */
    /* [round UA 2026-11-08] FREE ROAM: the RT world feed walks the MODELS.DAT
     * display list, which the free-roam city does not have (its streets,
     * buildings and furniture are roam tiles). Measured: 0 scenery entries fed,
     * the TLAS holds the cars only, yet the shadow/GI/reflection passes still
     * ran (1.8 ms/frame at 1440p on an RTX 5070 Ti) and REPLACED the
     * screen-space sun shadows with an empty-scene result. Until the roam tiles
     * are fed (docs/plans/RT_OLDER_GPU_PLAN.md, step R3), roam runs the LOW
     * lighting stack. TD5RE_RT_ROAM=1 restores the old behaviour for A/B. */
    /* [round F FC 2026-12-03] step R3 done: the roam tiles ARE fed now (FREE ROAM feed below), so roam runs RT
     * by default. TD5RE_RT_ROAM=0 = round UA's LOW stack in roam (A/B); a session whose budget could not be met
     * fell back to LOW (rt_roam_fallen, see the FREE ROAM feed). */
    if (td5_roam_active() && (!td5_rt_roam_wanted() || rt_roam_fallen())) return 0;
    /* "in a race, not frontend/FMV" is guaranteed by the sole caller: td5_rt_frame
     * runs only from the in-race per-pane deferred site, and the RT passes it
     * arms (shadow/light/SSR) are dispatched only during race rendering -- so the
     * feed + dispatch are naturally dormant in the frontend and during FMV. */
    return 1;
}

/* ======================================================================== *
 *  Phase 1 -- geometry feed + per-frame TLAS + debug view
 * ======================================================================== */

#define RT_CHUNK_VERT_BUDGET   60000   /* flush a track chunk near the u16 limit */
#define RT_MAX_TRACK_CHUNKS    256
#define RT_ACTOR_CACHE         128
#define RT_INV256              (1.0f / 256.0f)
#define RT_MATID_CUTOUT        0x100u   /* mirror of DXR_MATID_CUTOUT (d3d12_dxr.c) */

/* [RT WINDOW 2026-09-03] Windowed, per-entry MERGED world feed.
 *
 * The [RT2-P2] feed walked the WHOLE MODELS.DAT display list once at level load
 * and built one BLAS per scenery mesh, capped at 1900. That cap was sized for
 * Moscow (~1600 meshes). An auto-generated track has ~14000 (seed 20260901:
 * 1493 buildings, 2607 sidewalks, 1859 trees, 1800 terrain skirts, ...), so the
 * feed filled its 1900 slots with the first ~60 entries (~240 spans) and
 * DROPPED 12052 meshes: past span ~240 the ray-traced scene was empty -- no
 * building / tree shadows, nothing to reflect -- and (measured) the town at
 * span 500 ran FASTER with RT than the track start, because there was nothing
 * left to trace against.
 *
 * Now: the scene is a WINDOW of display-list entries around each pane's player
 * (fwd/back span reach below), re-evaluated every frame. Entries entering the
 * window are fed, entries leaving it (plus a hysteresis margin) are freed, at
 * most RT_FEED_PER_FRAME entries per frame (the loading-screen warmup feeds the
 * whole initial window). Each entry becomes ONE merged BLAS -- every scenery
 * mesh of the entry is a separate geometry RANGE (own page + material, own
 * OPAQUE/cutout flag) of that BLAS, split only at the u16 vertex limit -- so the
 * TLAS holds ~100-200 well-built BVHs instead of thousands of tiny overlapping
 * per-mesh instances. The wrapper resolves a hit's range through
 * InstanceID() + GeometryIndex() (SM 6.5) into the per-range GeoRecord.
 *
 * Bounds: 4096 entries covers MODELS_DAT_MAX_ENTRIES (2048); 8 chunk handles
 * per entry covers a 480k-vertex entry (none observed; the densest auto-track
 * town entry is ~2k vertices). */
#define RT_ENTRY_MAX           4096
#define RT_ENTRY_CHUNKS        8
#define RT_WIN_FWD_SPANS_DEF   400     /* == the render walk's max forward reach   */
#define RT_WIN_BACK_SPANS_DEF  120
#define RT_WIN_MARGIN_ENTRIES  8       /* evict only this far OUTSIDE the window   */
#define RT_FEED_PER_FRAME_DEF  2
#define RT_ACC_VERT_CAP        65535   /* u16 indices                              */
#define RT_ACC_IDX_CAP         196608  /* quads: 6 idx per 4 verts -> 1.5x + slack */
#define RT_ACC_RANGE_CAP       2048    /* meshes per chunk                         */

typedef struct {
    const TD5_SpanDisplayList *dl;     /* block fed (NULL = empty entry)           */
    int   owner;                       /* entry holding the chunks (== self, or an
                                        * alias when two entries share one block)  */
    int   handle[RT_ENTRY_CHUNKS];
    int   nchunks;
    int   fed;                         /* 1 = processed (even when 0 chunks)       */
    int   meshes;                      /* diag: meshes merged                      */
} RTEntry;

static int      s_track_handles[RT_MAX_TRACK_CHUNKS];
static int      s_track_chunk_count;
/* [TDR FIX 2026-09-07] "has the track feed been built for this level" -- do NOT
 * use `s_track_chunk_count == 0` as that test. A build that legitimately yields
 * no chunks (the span table is not parsed yet, or every td5_plat_rt_mesh_create
 * returned 0 under UPLOAD-heap pressure) left the count at 0, which re-triggered
 * td5_rt_level_build -- and therefore rt_destroy_meshes() -- on EVERY frame:
 * a destroy-all/rebuild churn loop that both sustained the allocation pressure
 * that caused it and recycled D3D12 resource addresses as fast as the driver
 * would hand them back. See the ddraw_wrapper bindless-invalidation fix, whose
 * stale-pointer dedup this churn was arming. */
static int      s_track_built;         /* 1 = a build ran to completion            */
static int      s_track_build_tries;   /* bounded retries when it yields 0 chunks  */
#define RT_TRACK_BUILD_MAX_TRIES 3
static RTEntry  s_entries[RT_ENTRY_MAX];
static int      s_entry_count;         /* display-list entries of the loaded level */
static int      s_fed_entries, s_fed_chunks, s_fed_meshes;   /* live counts (diag) */
static unsigned s_feed_frames;         /* frames since the level's first feed      */

/* Per-chunk accumulator (one entry's meshes merged; flushed at the u16 limit). */
static TD5_RTVertex   s_acc_verts[RT_ACC_VERT_CAP + 8];
static unsigned short s_acc_idx[RT_ACC_IDX_CAP + 16];
static TD5_RTRange    s_acc_ranges[RT_ACC_RANGE_CAP];
static int            s_acc_nv, s_acc_ni, s_acc_nr;

static void rt_scene_update(int budget);   /* defined below td5_rt_level_build */
static struct { const TD5_MeshHeader *mesh; int handle; } s_actor_cache[RT_ACTOR_CACHE];
static int      s_actor_cache_count;
static unsigned s_rt_generation;         /* last observed Backend_RTGeneration   */
static int      s_debugview = -1;        /* TD5RE_RT_DEBUGVIEW latched           */

static int rt_debugview_enabled(void)
{
    if (s_debugview < 0) s_debugview = td5_env_int("TD5RE_RT_DEBUGVIEW", 0, 0, 2);
    return s_debugview;
}

/* [RT WINDOW] Free every fed entry's chunks and forget the level's entry table.
 * The next rt_scene_update re-feeds the window from scratch (level change,
 * unload, device-lost generation bump). */
static void rt_entries_destroy_all(void)
{
    int e, c;
    for (e = 0; e < s_entry_count && e < RT_ENTRY_MAX; e++) {
        RTEntry *E = &s_entries[e];
        if (E->fed && E->owner == e)
            for (c = 0; c < E->nchunks; c++)
                if (E->handle[c]) td5_plat_rt_mesh_destroy(E->handle[c]);
        memset(E, 0, sizeof(*E));
    }
    s_entry_count = 0;
    s_fed_entries = s_fed_chunks = s_fed_meshes = 0;
    s_feed_frames = 0;
}

static void rt_destroy_meshes(void)
{
    int i;
    for (i = 0; i < s_track_chunk_count; i++)
        if (s_track_handles[i]) td5_plat_rt_mesh_destroy(s_track_handles[i]);
    s_track_chunk_count = 0;
    rt_entries_destroy_all();               /* re-fed by the next scene update */
    for (i = 0; i < s_actor_cache_count; i++)
        if (s_actor_cache[i].handle) td5_plat_rt_mesh_destroy(s_actor_cache[i].handle);
    s_actor_cache_count = 0;
}

/* ---- track feed: walk the strip span table -> chunked static meshes --------
 * Each span carries `lane_count` lane quads (span-type-aware vertex layout);
 * emit every lane so the whole drivable width is present. Chunk by a vertex
 * budget (u16 indices) rather than a fixed span count. */

/* Flush the accumulated verts/idx as one RT mesh handle. */
static void rt_track_flush(TD5_RTVertex *verts, int nv, unsigned short *idx, int ni)
{
    TD5_RTRange range;
    int handle;
    if (nv <= 0 || ni < 3 || s_track_chunk_count >= RT_MAX_TRACK_CHUNKS) return;
    range.first_index = 0; range.index_count = (unsigned)ni;
    range.texture_id = 0; range.matid_flags = 0;
    handle = td5_plat_rt_mesh_create(verts, (unsigned)nv, idx, (unsigned)ni, &range, 1);
    if (handle) {
        s_track_handles[s_track_chunk_count++] = handle;
    } else {
        /* [TDR FIX 2026-09-07] A dropped handle used to vanish silently, which is
         * how the wrapper's "mesh staging alloc FAILED" reached the game as an
         * invisible zero chunk count. Rate-limited so a pool-exhausted level
         * cannot itself flood the log. */
        static int s_dropped, s_warned;
        s_dropped++;
        if (s_warned < 8) {
            s_warned++;
            TD5_LOG_W("rt", "RT: track mesh_create FAILED (verts=%d idx=%d) -- chunk dropped (%d total)",
                      nv, ni, s_dropped);
        }
    }
}

void td5_rt_level_build(void)
{
    int span_count, s, lane, nv, ni, cap_v, cap_i;
    TD5_RTVertex  *verts;
    unsigned short *idx;

    /* [P3 memory] Only feed when RT is ACTIVE (Quality=HIGH). The level-load hook
     * calls this unconditionally; in LOW it must not build the ASes (td5_rt_frame
     * lazily rebuilds on a later LOW->HIGH switch). See td5_rt_frame. */
    if (!td5_rt_active()) return;
    /* [round F FC] free roam: the strip is the HOST level's, not drawn; the roam tiles are the world */
    if (td5_roam_active()) return;

    /* [TDR FIX 2026-09-07] Probe the guards BEFORE tearing anything down. This
     * used to destroy every track/scenery/actor BLAS and only then discover it
     * had nothing to rebuild from, so the caller's retry destroyed the scene
     * again on the next frame, forever. Nothing to build from now means "keep
     * what we have and try again when the span table is ready". */
    span_count = td5_track_get_span_count();
    if (span_count <= 0 || !g_strip_vertex_base) return;

    rt_destroy_meshes();
    s_rt_generation = td5_plat_rt_generation();

    /* One chunk buffer, reused; flush + restart when near the u16 vertex cap. */
    cap_v = RT_CHUNK_VERT_BUDGET + 64;
    cap_i = (cap_v / 4) * 6 + 64;
    verts = (TD5_RTVertex *)malloc((size_t)cap_v * sizeof(TD5_RTVertex));
    idx   = (unsigned short *)malloc((size_t)cap_i * sizeof(unsigned short));
    if (!verts || !idx) { free(verts); free(idx); return; }

    nv = 0; ni = 0;
    for (s = 0; s < span_count; s++) {
        int lc = td5_track_get_span_lane_count(s);
        if (lc < 1) lc = 1;
        for (lane = 0; lane < lc; lane++) {
            float q[4][3]; int c, k;
            float mn[3], mx[3];
            if (!td5_track_get_lane_quad_world(s, lane, q)) continue;
            /* Reject implausibly large quads: some span types (junctions) yield a
             * +1 vertex that belongs to a different run, producing a stray tri
             * shooting off into the sky. Legit lane quads are a few thousand
             * units at most; drop anything an order of magnitude larger. */
            for (k = 0; k < 3; k++) { mn[k] = mx[k] = q[0][k]; }
            for (c = 1; c < 4; c++) for (k = 0; k < 3; k++) { if (q[c][k] < mn[k]) mn[k] = q[c][k]; if (q[c][k] > mx[k]) mx[k] = q[c][k]; }
            if (mx[0]-mn[0] > 12000.0f || mx[1]-mn[1] > 12000.0f || mx[2]-mn[2] > 12000.0f) continue;
            if (nv + 4 > RT_CHUNK_VERT_BUDGET) { rt_track_flush(verts, nv, idx, ni); nv = 0; ni = 0; }
            for (c = 0; c < 4; c++) {
                verts[nv + c].pos[0] = q[c][0]; verts[nv + c].pos[1] = q[c][1]; verts[nv + c].pos[2] = q[c][2];
                verts[nv + c].uv[0] = 0.0f; verts[nv + c].uv[1] = 0.0f;
                /* [P3] Road lane quads carry no texture/UV in the feed, so the
                 * reflection hit shading (chit_refl) uses vertex color directly.
                 * A representative dark-asphalt gray, NOT white: white here made
                 * every reflective surface (which mostly reflects the road) wash
                 * near-white -- the Phase 3 blowout. Kept opaque (A=0xFF). */
                verts[nv + c].color = 0xFF4A4A4Au;
            }
            /* ring nearL,farL,farR,nearR -> (0,1,2)+(0,2,3). */
            idx[ni+0]=(unsigned short)(nv+0); idx[ni+1]=(unsigned short)(nv+1); idx[ni+2]=(unsigned short)(nv+2);
            idx[ni+3]=(unsigned short)(nv+0); idx[ni+4]=(unsigned short)(nv+2); idx[ni+5]=(unsigned short)(nv+3);
            nv += 4; ni += 6;
            if (s_track_chunk_count >= RT_MAX_TRACK_CHUNKS) { s = span_count; break; }
        }
    }
    rt_track_flush(verts, nv, idx, ni);
    free(verts); free(idx);

    /* [TDR FIX 2026-09-07] Latch "built" so the lazy-rebuild callers stop asking.
     * A build that produced nothing is retried a bounded number of times (the
     * wrapper's mesh pools may simply have been momentarily full) and then left
     * alone: an RT scene missing its road is a visual regression, an unbounded
     * destroy-all/rebuild loop is a device reset. */
    s_track_build_tries++;
    s_track_built = (s_track_chunk_count > 0);
    if (!s_track_built)
        TD5_LOG_W("rt", "RT: track build produced 0 chunks from %d spans (try %d/%d)",
                  span_count, s_track_build_tries, RT_TRACK_BUILD_MAX_TRIES);

    /* NB: the full-scene scenery feed is NOT done here. This level_build hook
     * runs from the track loader (td5_track.c) BEFORE MODELS.DAT is parsed, so
     * the display-list table is empty here. td5_rt_frame feeds scenery on the
     * first HIGH frame instead (rt_scene_update), by which point MODELS is ready. */

    if (rt_diag_on()) {
        float q[4][3];
        int lc0 = td5_track_get_span_lane_count(0);
        rt_diag("LEVEL_BUILD spans=%d chunks=%d", span_count, s_track_chunk_count);
        if (td5_track_get_lane_quad_world(110, 0, q))
            rt_diag("  span110 lane0 quad: nL(%.0f,%.0f,%.0f) fL(%.0f,%.0f,%.0f) fR(%.0f,%.0f,%.0f) nR(%.0f,%.0f,%.0f) lanes(sp0)=%d",
                    q[0][0],q[0][1],q[0][2], q[1][0],q[1][1],q[1][2], q[2][0],q[2][1],q[2][2], q[3][0],q[3][1],q[3][2], lc0);
        {
            int lc = td5_track_get_span_lane_count(110), L;
            for (L = 0; L < lc; L++)
                if (td5_track_get_lane_quad_world(110, L, q))
                    rt_diag("  span110 lane%d: nL.x=%.0f nR.x=%.0f  nL.z=%.0f nR.z=%.0f", L, q[0][0], q[3][0], q[0][2], q[3][2]);
        }
    }
}

static void rt_roam_destroy_all(void);   /* [round F FC] FREE ROAM feed, below */

static void rt_unload_all(void)
{
    rt_destroy_meshes();
    rt_roam_destroy_all();
    /* A new level (or a HIGH->LOW->HIGH round trip) gets a fresh retry budget. */
    s_track_built = 0;
    s_track_build_tries = 0;
}

static void rt_roam_session_reset(void);  /* [round F FC] */

void td5_rt_level_unload(void)
{
    /* Called at InitRace (a new race, a restart): also the start of a new free-roam session, whose budget
     * gets a fresh chance (a fallback to LOW lasts one session). */
    rt_unload_all();
    rt_roam_session_reset();
}

/* ---- actor mesh feed: TD5_MeshHeader (object space) -> RT mesh ------------- */

static int rt_build_actor_mesh(const TD5_MeshHeader *mesh, unsigned matid_flags)
{
    int nv, c, cursor, nidx, cap_idx, handle;
    const TD5_MeshVertex  *mv;
    const TD5_PrimitiveCmd *cmds;
    TD5_RTVertex  *verts;
    unsigned short *idx;
    TD5_RTRange range;

    if (!mesh || mesh->command_count <= 0 || mesh->total_vertex_count <= 0) return 0;
    nv = mesh->total_vertex_count;
    if (nv > 65535) return 0;                 /* u16 index limit (car meshes are small) */
    mv = mesh->vertices; cmds = mesh->commands;
    if (!mv || !cmds) return 0;

    verts = (TD5_RTVertex *)malloc((size_t)nv * sizeof(TD5_RTVertex));
    if (!verts) return 0;
    for (c = 0; c < nv; c++) {
        verts[c].pos[0] = mv[c].pos_x; verts[c].pos[1] = mv[c].pos_y; verts[c].pos[2] = mv[c].pos_z;
        verts[c].uv[0] = mv[c].tex_u; verts[c].uv[1] = mv[c].tex_v;
        verts[c].color = mv[c].lighting;
    }
    cap_idx = 0;
    for (c = 0; c < mesh->command_count; c++)
        cap_idx += (int)cmds[c].triangle_count * 3 + (int)cmds[c].quad_count * 6;
    idx = (unsigned short *)malloc((size_t)(cap_idx > 0 ? cap_idx : 1) * sizeof(unsigned short));
    if (!idx) { free(verts); return 0; }

    nidx = 0; cursor = 0;
    for (c = 0; c < mesh->command_count; c++) {
        const TD5_PrimitiveCmd *cmd = &cmds[c];
        int op = cmd->dispatch_type;
        int tris = cmd->triangle_count, quads = cmd->quad_count;
        int t, q, base, qbase;
        /* External-vertex or non-solid (billboard/translucent) commands break the
         * sequential-vertex stride assumption -> stop at the first one, keeping a
         * correct solid-geometry prefix (Phase 3 refines UV/texture per range). */
        if (cmd->vertex_data_ptr != 0) break;
        if (op < 0 || op > 3) break;
        base = cursor;
        for (t = 0; t < tris; t++) {
            if (base + t * 3 + 2 >= nv) break;
            idx[nidx++] = (unsigned short)(base + t * 3 + 0);
            idx[nidx++] = (unsigned short)(base + t * 3 + 1);
            idx[nidx++] = (unsigned short)(base + t * 3 + 2);
        }
        qbase = base + tris * 3;
        for (q = 0; q < quads; q++) {
            int a = qbase + q * 4;
            if (a + 3 >= nv) break;
            idx[nidx++] = (unsigned short)(a + 0); idx[nidx++] = (unsigned short)(a + 1); idx[nidx++] = (unsigned short)(a + 2);
            idx[nidx++] = (unsigned short)(a + 0); idx[nidx++] = (unsigned short)(a + 2); idx[nidx++] = (unsigned short)(a + 3);
        }
        cursor += tris * 3 + quads * 4;
    }

    handle = 0;
    if (nidx >= 3) {
        range.first_index = 0; range.index_count = (unsigned)nidx;
        range.texture_id = (unsigned)mesh->texture_page_id; range.matid_flags = matid_flags;
        handle = td5_plat_rt_mesh_create(verts, (unsigned)nv, idx, (unsigned)nidx, &range, 1);
    }
    if (rt_diag_on()) {
        float mn[3]={1e30f,1e30f,1e30f}, mx[3]={-1e30f,-1e30f,-1e30f}; int vi,k;
        for (vi=0; vi<nv; vi++) for (k=0;k<3;k++){ if(verts[vi].pos[k]<mn[k])mn[k]=verts[vi].pos[k]; if(verts[vi].pos[k]>mx[k])mx[k]=verts[vi].pos[k]; }
        rt_diag("  ACTOR_MESH cmds=%d nv=%d nidx=%d handle=%d bbox x[%.0f,%.0f] y[%.0f,%.0f] z[%.0f,%.0f]",
                mesh->command_count, nv, nidx, handle, mn[0],mx[0],mn[1],mx[1],mn[2],mx[2]);
    }
    free(verts); free(idx);
    return handle;
}

static int rt_actor_mesh_handle(const TD5_MeshHeader *mesh)
{
    int i, h;
    if (!mesh) return 0;
    for (i = 0; i < s_actor_cache_count; i++)
        if (s_actor_cache[i].mesh == mesh) return s_actor_cache[i].handle;
    if (s_actor_cache_count >= RT_ACTOR_CACHE) return 0;
    h = rt_build_actor_mesh(mesh, 0u);   /* actors: opaque, matid 0 */
    s_actor_cache[s_actor_cache_count].mesh = mesh;
    s_actor_cache[s_actor_cache_count].handle = h;   /* cache 0 too (don't retry a failed mesh) */
    s_actor_cache_count++;
    return h;
}

/* ======================================================================== *
 *  [RT2-P2] Full-scene world feed: MODELS.DAT display-list scenery + billboards
 * ======================================================================== */

/* Material id + CUTOUT flag from a scenery mesh's texture page.
 * [RT WINDOW 2026-09-03] TD5RE_RT_CUTOUT_OPAQUE=1 (dev A/B) feeds alpha-tested
 * pages as OPAQUE geometry: no any-hit shader, canopies/fences occlude as solid
 * quads. Measures what the cutout any-hit costs on a given track. */
static int rt_cutout_opaque(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_RT_CUTOUT_OPAQUE", 0, 0, 1);
    return v;
}
static unsigned rt_scenery_matid(const TD5_MeshHeader *mesh)
{
    int page = mesh->texture_page_id;
    unsigned mat = td5_material_id_for_page(page);
    if (td5_asset_get_page_transparency(page) == 1 && !rt_cutout_opaque())
        mat |= RT_MATID_CUTOUT;   /* alpha-test */
    return mat;
}

/* ---- [RT WINDOW] per-entry chunk accumulator ------------------------------ */

static int  s_acc_entry = -1;   /* entry being accumulated (diag)             */

static void rt_acc_reset(void) { s_acc_nv = s_acc_ni = s_acc_nr = 0; }

/* Create the accumulated chunk as one RT mesh handle on the entry. */
static void rt_acc_flush(RTEntry *E)
{
    int h;
    if (s_acc_nv < 3 || s_acc_ni < 3 || s_acc_nr < 1) { rt_acc_reset(); return; }
    if (E->nchunks >= RT_ENTRY_CHUNKS) {
        static int s_warned = 0;
        if (!s_warned) {
            TD5_LOG_W("rt", "RT WINDOW: entry %d exceeds %d chunks -- extra geometry dropped",
                      s_acc_entry, RT_ENTRY_CHUNKS);
            s_warned = 1;
        }
        rt_acc_reset(); return;
    }
    h = td5_plat_rt_mesh_create(s_acc_verts, (unsigned)s_acc_nv, s_acc_idx, (unsigned)s_acc_ni,
                                s_acc_ranges, (unsigned)s_acc_nr);
    if (h) {
        E->handle[E->nchunks++] = h; s_fed_chunks++;
    } else {
        /* [TDR FIX 2026-09-07] The entry was already latched fed=1 by rt_entry_feed,
         * so a dropped chunk leaves it permanently geometry-less until it leaves the
         * window. Not silently: this is the game-side face of the wrapper's
         * "mesh staging alloc FAILED" / "pool overflow -- mesh dropped". */
        static int s_dropped, s_warned;
        s_dropped++;
        if (s_warned < 8) {
            s_warned++;
            TD5_LOG_W("rt", "RT WINDOW: entry %d chunk mesh_create FAILED (verts=%d idx=%d ranges=%d) -- dropped (%d total)",
                      s_acc_entry, s_acc_nv, s_acc_ni, s_acc_nr, s_dropped);
        }
    }
    rt_acc_reset();
}

/* Append one solid MODELS.DAT scenery mesh as a geometry range. Commands carry a
 * per-command vertex base in vertex_data_ptr -- resolved here exactly as the
 * renderer does (td5_render_span_display_list) -- so buildings/walls/bridges/
 * terrain extract correctly. Vertices are already WORLD space -> identity
 * instance. Topology is tri_count tris + quad_count quads per command for every
 * opcode (opcode selects render state, not topology). Returns 1 if appended. */
static int rt_acc_add_solid(RTEntry *E, const TD5_MeshHeader *mesh)
{
    int c, need_v = 0, need_i = 0, cursor = 0, first_idx, vbase0;
    const TD5_MeshVertex   *base = mesh->vertices;
    const TD5_PrimitiveCmd *cmds = mesh->commands;
    unsigned matid;

    if (!cmds || mesh->command_count <= 0) return 0;
    for (c = 0; c < mesh->command_count; c++) {
        need_v += (int)cmds[c].triangle_count * 3 + (int)cmds[c].quad_count * 4;
        need_i += (int)cmds[c].triangle_count * 3 + (int)cmds[c].quad_count * 6;
    }
    if (need_v < 3 || need_i < 3) return 0;
    if (need_v > RT_ACC_VERT_CAP || need_i > RT_ACC_IDX_CAP) return 0;   /* u16 limit: skip (rare) */
    /* Does not fit in the open chunk -> flush and start a new one. */
    if (s_acc_nv + need_v > RT_ACC_VERT_CAP || s_acc_ni + need_i > RT_ACC_IDX_CAP ||
        s_acc_nr >= RT_ACC_RANGE_CAP)
        rt_acc_flush(E);

    matid = rt_scenery_matid(mesh);
    first_idx = s_acc_ni;
    vbase0 = s_acc_nv;
    for (c = 0; c < mesh->command_count; c++) {
        const TD5_PrimitiveCmd *cmd = &cmds[c];
        int tris = cmd->triangle_count, quads = cmd->quad_count;
        int need = tris * 3 + quads * 4, vbase, qb, t, q, j;
        const TD5_MeshVertex *cv;
        if (need <= 0) continue;
        /* Resolve this command's vertex base EXACTLY as the renderer does: a
         * small value is a byte offset from the mesh header; a large value is an
         * absolute pointer ONLY IF it lands in the models blob. vertex_data_ptr
         * is a uint32_t (on-disk record), so on x64 a stray non-zero value is a
         * TRUNCATED pointer -- blob-bounds-check before any deref. */
        if (cmd->vertex_data_ptr != 0) {
            uintptr_t vp = (uintptr_t)cmd->vertex_data_ptr;
            size_t vneed = (size_t)need * sizeof(TD5_MeshVertex);
            if (vp < 0x10000u) {
                cv = (const TD5_MeshVertex *)((const uint8_t *)mesh + vp);
                if (!td5_track_is_ptr_in_blob(cv, vneed)) continue;
            } else if (td5_track_is_ptr_in_blob((const void *)vp, vneed)) {
                cv = (const TD5_MeshVertex *)vp;
            } else {
                continue;                                  /* truncated/bad ptr */
            }
        } else {
            if (!base) continue;
            if (cursor + need > mesh->total_vertex_count) break;
            cv = base + cursor; cursor += need;
        }
        if (s_acc_nv + need > RT_ACC_VERT_CAP || s_acc_ni + tris * 3 + quads * 6 > RT_ACC_IDX_CAP) break;
        vbase = s_acc_nv;
        for (j = 0; j < need; j++) {
            TD5_RTVertex *o = &s_acc_verts[s_acc_nv++];
            o->pos[0] = cv[j].pos_x; o->pos[1] = cv[j].pos_y; o->pos[2] = cv[j].pos_z;
            o->uv[0] = cv[j].tex_u;  o->uv[1] = cv[j].tex_v;
            o->color = cv[j].lighting;
        }
        for (t = 0; t < tris; t++) {
            int a = vbase + t * 3;
            s_acc_idx[s_acc_ni++] = (unsigned short)(a + 0);
            s_acc_idx[s_acc_ni++] = (unsigned short)(a + 1);
            s_acc_idx[s_acc_ni++] = (unsigned short)(a + 2);
        }
        qb = vbase + tris * 3;
        for (q = 0; q < quads; q++) {
            int a = qb + q * 4;
            s_acc_idx[s_acc_ni++] = (unsigned short)(a + 0); s_acc_idx[s_acc_ni++] = (unsigned short)(a + 1); s_acc_idx[s_acc_ni++] = (unsigned short)(a + 2);
            s_acc_idx[s_acc_ni++] = (unsigned short)(a + 0); s_acc_idx[s_acc_ni++] = (unsigned short)(a + 2); s_acc_idx[s_acc_ni++] = (unsigned short)(a + 3);
        }
    }
    if (s_acc_ni - first_idx < 3) { s_acc_nv = vbase0; s_acc_ni = first_idx; return 0; }
    {
        TD5_RTRange *r = &s_acc_ranges[s_acc_nr++];
        r->first_index = (unsigned)first_idx;
        r->index_count = (unsigned)(s_acc_ni - first_idx);
        r->texture_id  = (unsigned)mesh->texture_page_id;
        r->matid_flags = matid;
    }
    return 1;
}

/* Append one billboard-tag mesh (header page 1/2) as a static CUTOUT crossed-
 * quad pair at its world bounding centre, sized by its bounding radius. Static
 * (NOT camera-facing) so the shadow is stable under camera motion. Real texture
 * page comes from the mesh's first command (the header id is just the billboard
 * tag). +Y is DOWN in world, so the canopy top is at cy - h (smaller Y). */
static int rt_acc_add_billboard(RTEntry *E, const TD5_MeshHeader *mesh)
{
    static const unsigned short k_idx[12] = { 0,1,2, 0,2,3, 4,5,6, 4,6,7 };
    float cx = mesh->bounding_center_x, cy = mesh->bounding_center_y, cz = mesh->bounding_center_z;
    float r  = mesh->bounding_radius;
    int page, i, vb;
    TD5_RTVertex *v;
    TD5_RTRange *rg;

    if (r != r || r <= 1.0f) return 0;
    if (cx != cx || cy != cy || cz != cz) return 0;
    page = (mesh->command_count > 0 && mesh->commands) ? mesh->commands[0].texture_page_id : 0;
    if (page <= 2) return 0;                 /* no real page id to alpha-test against */
    if (s_acc_nv + 8 > RT_ACC_VERT_CAP || s_acc_ni + 12 > RT_ACC_IDX_CAP || s_acc_nr >= RT_ACC_RANGE_CAP)
        rt_acc_flush(E);

    vb = s_acc_nv;
    v = &s_acc_verts[vb];
    {
        float e = r * 0.7071f;               /* half-extent: quad diagonal ~ radius   */
        /* Quad A: XY plane at z=cz (faces +/-Z). u across X, v down Y (top=cy-e). */
        v[0].pos[0]=cx-e; v[0].pos[1]=cy-e; v[0].pos[2]=cz;  v[0].uv[0]=0; v[0].uv[1]=0;
        v[1].pos[0]=cx-e; v[1].pos[1]=cy+e; v[1].pos[2]=cz;  v[1].uv[0]=0; v[1].uv[1]=1;
        v[2].pos[0]=cx+e; v[2].pos[1]=cy+e; v[2].pos[2]=cz;  v[2].uv[0]=1; v[2].uv[1]=1;
        v[3].pos[0]=cx+e; v[3].pos[1]=cy-e; v[3].pos[2]=cz;  v[3].uv[0]=1; v[3].uv[1]=0;
        /* Quad B: YZ plane at x=cx (faces +/-X). u across Z, v down Y. */
        v[4].pos[0]=cx; v[4].pos[1]=cy-e; v[4].pos[2]=cz-e;  v[4].uv[0]=0; v[4].uv[1]=0;
        v[5].pos[0]=cx; v[5].pos[1]=cy+e; v[5].pos[2]=cz-e;  v[5].uv[0]=0; v[5].uv[1]=1;
        v[6].pos[0]=cx; v[6].pos[1]=cy+e; v[6].pos[2]=cz+e;  v[6].uv[0]=1; v[6].uv[1]=1;
        v[7].pos[0]=cx; v[7].pos[1]=cy-e; v[7].pos[2]=cz+e;  v[7].uv[0]=1; v[7].uv[1]=0;
        for (i = 0; i < 8; i++) v[i].color = 0xFF808080u;   /* mid-grey; tex modulates */
    }
    rg = &s_acc_ranges[s_acc_nr++];
    rg->first_index = (unsigned)s_acc_ni;
    rg->index_count = 12;
    rg->texture_id  = (unsigned)page;
    rg->matid_flags = td5_material_id_for_page(page) | (rt_cutout_opaque() ? 0u : RT_MATID_CUTOUT);
    for (i = 0; i < 12; i++) s_acc_idx[s_acc_ni++] = (unsigned short)(vb + k_idx[i]);
    s_acc_nv += 8;
    return 1;
}

/* ---- [RT WINDOW] entry feed / evict --------------------------------------- */

static int rt_scenery_on(void)   { static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_SCENERY",    1, 0, 1); return v; }
static int rt_billboards_on(void){ static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_BILLBOARDS", 1, 0, 1); return v; }

/* Feed entry e: merge every valid scenery mesh of its block into chunk BLASes.
 * A block shared with an already-fed entry (TD6 tracks reuse blocks) is not
 * duplicated: the new entry aliases the owner. */
static void rt_entry_feed(int e)
{
    RTEntry *E = &s_entries[e];
    const TD5_SpanDisplayList *dl;
    int i, x;

    memset(E, 0, sizeof(*E));
    E->fed = 1; E->owner = e;
    s_fed_entries++;
    if (!rt_scenery_on()) return;
    dl = td5_track_get_display_list_entry(e);
    /* [SCENERY STREAMING] Do NOT latch `fed` on an entry whose geometry has not
     * been published yet. A streamed table reserves its ENTRY COUNT up front
     * (td5_track_scenery_reserve sets s_models_display_list_count = nentries),
     * so `n` here is the FULL count from the first frame while the per-entry
     * meshes fill in ascending order behind the player. The initial window is
     * RT_WIN_FWD_SPANS_DEF/TD5_TG_SPANS_PER_ENTRY = 100 entries, and the worker
     * publishes only ~24 of them a second, so most of that window is genuinely
     * empty at race start. Latching it would leave those entries permanently
     * without ray-traced geometry -- shadows and reflections would be missing
     * from the road ahead for the whole race. Leave it unfed so the next
     * rt_scene_update retries it.
     *
     * Gated on _streaming() so a track that is simply FINISHED with an empty
     * entry still latches once and is not re-examined every frame. */
    if ((!dl || dl->count == 0) && td5_track_scenery_streaming()) {
        E->fed = 0;
        s_fed_entries--;
        return;
    }
    E->dl = dl;
    if (!dl || !dl->meshes) return;
    for (x = 0; x < s_entry_count; x++) {
        if (x == e || !s_entries[x].fed || s_entries[x].dl != dl) continue;
        E->owner = s_entries[x].owner;          /* alias the block's owner */
        return;
    }

    rt_acc_reset();
    s_acc_entry = e;
    for (i = 0; i < (int)dl->count; i++) {
        TD5_MeshHeader *mesh = dl->meshes[i];
        int is_bb;
        if (!mesh || (uintptr_t)mesh < 0x100000u) continue;
        if (mesh->command_count <= 0 || mesh->command_count > 4096) continue;
        if (mesh->total_vertex_count <= 0 || mesh->total_vertex_count > 131072) continue;
        if (!mesh->commands || !mesh->vertices) continue;
        if ((uintptr_t)mesh->commands < 0x10000u || (uintptr_t)mesh->vertices < 0x10000u) continue;
        is_bb = (mesh->texture_page_id == 1 || mesh->texture_page_id == 2);
        if (is_bb) {
            if (rt_billboards_on() && rt_acc_add_billboard(E, mesh)) { E->meshes++; s_fed_meshes++; }
        } else if (rt_acc_add_solid(E, mesh)) {
            E->meshes++; s_fed_meshes++;
        }
    }
    rt_acc_flush(E);
    s_acc_entry = -1;
}

static void rt_entry_evict(int e)
{
    RTEntry *E = &s_entries[e];
    int c, x, heir = -1;
    if (!E->fed) return;
    s_fed_entries--;
    if (E->owner == e && E->nchunks > 0) {
        /* Another fed entry aliasing this block inherits the chunks. */
        for (x = 0; x < s_entry_count; x++)
            if (x != e && s_entries[x].fed && s_entries[x].owner == e) { heir = x; break; }
        if (heir >= 0) {
            RTEntry *H = &s_entries[heir];
            memcpy(H->handle, E->handle, sizeof(H->handle));
            H->nchunks = E->nchunks; H->meshes = E->meshes; H->owner = heir;
            for (x = 0; x < s_entry_count; x++)
                if (s_entries[x].fed && s_entries[x].owner == e) s_entries[x].owner = heir;
        } else {
            for (c = 0; c < E->nchunks; c++)
                if (E->handle[c]) { td5_plat_rt_mesh_destroy(E->handle[c]); s_fed_chunks--; }
            s_fed_meshes -= E->meshes;
        }
    }
    memset(E, 0, sizeof(*E));
}

/* ---- [RT WINDOW] the window ----------------------------------------------- */

typedef struct { int lo, hi, center; } RTWin;   /* entry indices; may run outside [0,n) */

static int rt_win_fwd(void)  { static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_WIN_FWD",  RT_WIN_FWD_SPANS_DEF,  16, 4096); return v; }
static int rt_win_back(void) { static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_WIN_BACK", RT_WIN_BACK_SPANS_DEF, 16, 4096); return v; }
static int rt_feed_budget(void){ static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_FEED_PER_FRAME", RT_FEED_PER_FRAME_DEF, 1, 64); return v; }

/* Same span->entry mapping as the render walk (td5_render_actors_for_view):
 * faithful TD5 layout = span>>2; TD6 = proportional over the real entry count.
 * Centre = the pane's player on its NORMALISED ring span (branch spans fold
 * onto the main ring), mirrored in reverse like every MODELS.DAT consumer. */
static void rt_view_window(int vp, int n, int ring, RTWin *w)
{
    TD5_Actor *a = td5_game_get_actor(td5_game_get_player_slot(vp));
    int span = a ? (int)a->track_span_normalized : 0;
    int fwd = rt_win_fwd(), back = rt_win_back(), lo_s, hi_s;
    if (ring > 0) { if (span < 0) span = 0; else if (span >= ring) span = ring - 1; }
    if (g_td5.reverse_direction && ring > 0) {
        span = ring - 1 - span;
        lo_s = span - fwd; hi_s = span + back;     /* travel = decreasing entry index */
    } else {
        lo_s = span - back; hi_s = span + fwd;
    }
    if (g_active_td6_level > 0 && ring > 0) {
        long long re = (long long)n;
        w->lo = (int)(((long long)lo_s * re) / ring);
        w->hi = (int)((((long long)hi_s * re) + (ring - 1)) / ring);
        w->center = (int)(((long long)span * re) / ring);
    } else {
        w->lo = lo_s >> 2; w->hi = hi_s >> 2; w->center = span >> 2;
    }
    if (w->hi < w->lo) w->hi = w->lo;
}

/* Is entry e inside window w widened by `margin` entries? Circuits wrap. */
static int rt_win_contains(int e, const RTWin *w, int margin, int n, int circuit)
{
    int lo = w->lo - margin, hi = w->hi + margin, d;
    if (!circuit) return e >= lo && e <= hi;
    if (hi - lo >= n - 1) return 1;
    d = (e - lo) % n; if (d < 0) d += n;
    return d <= hi - lo;
}

/* Re-evaluate the window(s) and stream entries in/out. `budget` = max entries
 * fed this call (the warmup passes RT_ENTRY_MAX to fill the whole window). */
static void rt_scene_update(int budget)
{
    int n = td5_track_get_models_display_list_count();
    int ring = td5_track_get_ring_length();
    int circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 1 : 0;
    int views = (g_td5.viewport_count > 0) ? g_td5.viewport_count : 1;
    RTWin w[TD5_MAX_VIEWPORTS];
    int v, e, k, reach = 0, fed_now = 0;

    if (n <= 0 || n > RT_ENTRY_MAX) { if (s_entry_count) rt_entries_destroy_all(); return; }
    if (s_entry_count != n) { rt_entries_destroy_all(); s_entry_count = n; }
    if (views > TD5_MAX_VIEWPORTS) views = TD5_MAX_VIEWPORTS;
    for (v = 0; v < views; v++) {
        rt_view_window(v, n, ring, &w[v]);
        if (w[v].hi - w[v].lo > reach) reach = w[v].hi - w[v].lo;
    }
    s_feed_frames++;

    /* Evict everything outside every window (+ hysteresis margin). */
    for (e = 0; e < n; e++) {
        int keep = 0;
        if (!s_entries[e].fed) continue;
        for (v = 0; v < views && !keep; v++)
            keep = rt_win_contains(e, &w[v], RT_WIN_MARGIN_ENTRIES, n, circuit);
        if (!keep) rt_entry_evict(e);
    }
    /* Feed nearest-first around each pane's player, forward before back. */
    for (k = 0; k <= reach && fed_now < budget; k++) {
        for (v = 0; v < views && fed_now < budget; v++) {
            int s;
            for (s = 0; s < 2 && fed_now < budget; s++) {
                int c = w[v].center + (s == 0 ? k : -k);
                if (k == 0 && s == 1) continue;
                if (circuit) { c %= n; if (c < 0) c += n; }
                else if (c < 0 || c >= n) continue;
                if (!rt_win_contains(c, &w[v], 0, n, circuit)) continue;
                if (s_entries[c].fed) continue;
                rt_entry_feed(c);
                fed_now++;
            }
        }
    }

    if (rt_diag_on() && (fed_now || (s_feed_frames % 300u) == 1u)) {
        unsigned vbu = 0, vbc = 0, ibu = 0, ibc = 0, nm = 0;
        td5_plat_rt_pool_stats(&vbu, &vbc, &ibu, &ibc, &nm);
        rt_diag("SCENE_WINDOW frame=%u entries=%d win0=[%d..%d] c=%d fed=%d chunks=%d meshes=%d fed_now=%d pool vb=%u/%uMB ib=%u/%uMB meshes=%u",
                s_feed_frames, n, w[0].lo, w[0].hi, w[0].center, s_fed_entries, s_fed_chunks, s_fed_meshes,
                fed_now, vbu >> 20, vbc >> 20, ibu >> 20, ibc >> 20, nm);
    }
}

/* ======================================================================== *
 *  [round F FC 2026-12-03] FREE ROAM feed (RT_OLDER_GPU_PLAN step R3)
 * ======================================================================== *
 * The free-roam city is not in MODELS.DAT: its streets, ground and scenery are
 * roam tiles baked by td5_roam_render.c and streamed in and out round the
 * players. Round UA ran roam at LIGHTING LOW because the TLAS held the cars
 * only. Now every resident tile within TD5RE_RT_ROAM_RADIUS_M of a player (or
 * the pane 0 camera) becomes BLAS, built when it comes into range and released
 * when it leaves (or the stream drops / replaces it):
 *   - two LAYERS per tile, each split at the u16 vertex limit: 0 = road /
 *     junction / ground / skirt / water meshes, 1 = scenery (buildings, walls,
 *     furniture, trees as static crossed cutout quads like the race tracks);
 *   - inside a chunk the triangles are grouped by (page, material) so a whole
 *     tile is a few dozen geometry ranges (one GeoRecord each), not one per mesh;
 *   - vertices are stored relative to the tile's sphere centre at feed time
 *     (small floats, full precision) and the INSTANCE carries the translation.
 *     A world-origin rebase (td5_roam_rebase.c) moves every resident tile by the
 *     same shift, so it only changes instance transforms: no BLAS is rebuilt;
 *   - the feed is budgeted per frame (TD5RE_RT_ROAM_FEED_VERTS, nearest tile
 *     first, at least one tile a frame) and the wrapper builds the BLAS within
 *     its own per-frame triangle budget; the TLAS is rebuilt every frame as on
 *     the race tracks (~0.03 ms);
 *   - commands the ray tracer must not see as solid are left out: a vertex
 *     offset pointer (not resolvable on a runtime header copy), opcode 4
 *     (camera-facing sprites), translucent / additive pages (glass, glows), and
 *     billboard tag 2 (additive).
 * FALLBACK: when the budget cannot be met the session falls back to LIGHTING
 * LOW (td5_rt_active returns 0 in roam until the next race init) and says why
 * once in the log: a BLAS allocation failed (RT pools or mesh registry full),
 * local VRAM passed TD5RE_RT_ROAM_VRAM_PCT of the OS budget, or a frame's feed
 * took more than TD5RE_RT_ROAM_FEED_MS_MAX ms of CPU three times. Rendering
 * only: nothing here touches simulation state. */

#define RT_ROAM_MAX_TILES  256
#define RT_ROAM_CHUNKS     24
#define RT_ROAM_KEYS       256
#define RT_ROAM_TRI_CAP    65536

typedef struct {
    uint32_t serial;
    int      tx, tz;
    int      handle[RT_ROAM_CHUNKS];
    uint8_t  layer[RT_ROAM_CHUNKS];
    int      nh;
    float    anchor[3];        /* render frame at feed time                 */
    int32_t  sdx0, sdz0;       /* rebase shift at feed time                 */
    int      verts, tris;
    int      seen;             /* resident in this frame's tile list        */
} RTRoamTile;

static RTRoamTile s_roam[RT_ROAM_MAX_TILES];
static int        s_roam_n;
static unsigned   s_roam_gen;
static int        s_roam_mat_done;
static int        s_roam_fallback;
static int        s_roam_slow;            /* feed frames over the CPU budget       */
static unsigned   s_roam_frame;
static TD5_RTRoamStats s_rs;

/* accumulator: vertices in s_acc_verts, keyed triangles here, flushed into
 * s_acc_idx (grouped by key) + s_acc_ranges */
typedef struct { unsigned short a, b, c, key; } RTRoamTri;
static RTRoamTri s_ra_tri[RT_ROAM_TRI_CAP];
static int       s_ra_ntri;
static struct { int page; unsigned matid; int count, first; } s_ra_key[RT_ROAM_KEYS];
static int       s_ra_nkey;

int td5_rt_roam_wanted(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_RT_ROAM", 1, 0, 1);
        TD5_LOG_I("rt", "free roam ray tracing: %s (TD5RE_RT_ROAM=%d)",
                  v ? "ON: city tiles feed the TLAS" : "OFF: roam runs LIGHTING LOW", v);
    }
    return v;
}
static int rt_roam_radius_units(void);   /* [round G GD item 1] the controller's radius, below */
static int rt_roam_feed_verts(void)
{   static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_ROAM_FEED_VERTS", 160000, 1000, 4000000); return v; }
static int rt_roam_ground_mask(void)
{   /* 1 = the road / ground layer casts sun shadows (bridges, decks, hills); 0 = receiver only (A/B) */
    static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_ROAM_GROUND_CAST", 1, 0, 1); return v ? 0xFF : 0xFE; }
static double rt_roam_feed_ms_max(void)
{   static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_ROAM_FEED_MS_MAX", 16, 0, 1000); return (double)v; }
static int rt_roam_vram_pct(void)
{   static int v = -1; if (v < 0) v = td5_env_int("TD5RE_RT_ROAM_VRAM_PCT", 92, 10, 100); return v; }

static void rt_roam_destroy_all(void);
static void rt_roam_trigger_fallback(const char *why)
{
    if (s_roam_fallback) return;
    s_roam_fallback = 1;
    s_rs.fallback = 1;
    snprintf(s_rs.fallback_why, sizeof s_rs.fallback_why, "%s", why);
    TD5_LOG_W("rt", "free roam RT FALLBACK to LIGHTING LOW for this session: %s", why);
    td5_roam_route_ui_toast(TR("RAY TRACING TURNED OFF TO KEEP THE FRAME RATE"));
}

/* ======================================================================== *
 *  [round G GD items 1 + 2, 2026-12-06] FREE ROAM RT RADIUS CONTROLLER + FALLBACK
 * ======================================================================== *
 * Mariano 2026-12-06:
 *  1. the ray-traced radius around the car grows as far as the GPU holds the frame-rate target (the monitor's
 *     refresh rate, td5_plat_display_refresh_hz, 60 when unknown) and no further; slowly, with hysteresis,
 *     never per frame, never touching sim state;
 *  2. when the PC cannot keep up: shrink the radius first, down to the minimum; only then drop a lighting tier
 *     (HIGH -> MEDIUM -> off), with a short notice on screen; a knob turns the automatic changes off.
 * Measure: the WHOLE-FRAME GPU span (two timestamps a frame, Backend_GpuFrameTiming mode 3), not the wall clock
 * (vsync / the selftest's pacing hide the headroom). Every TD5RE_RT_ROAM_RADIUS_WIN_MS (1000) the window's p90
 * is compared with the target frame time: over TD5RE_RT_ROAM_SHRINK_PCT (92%) twice in a row -> shrink
 * TD5RE_RT_ROAM_STEP_DOWN_M (100 m); under TD5RE_RT_ROAM_GROW_PCT (75%) three times in a row -> grow
 * TD5RE_RT_ROAM_STEP_UP_M (50 m); in between: hold. After a change the next window(s) are skipped (the tiles
 * coming in / going out settle). Over at the minimum -> the tier drop (item 2). VRAM over its budget or a
 * failed BLAS allocation shrinks the radius too, and only falls back to LOW at the minimum.
 * Knobs: TD5RE_RT_ROAM_RADIUS_M=<m> = a FIXED radius (today's behaviour, 700 before), TD5RE_RT_ROAM_RADIUS_AUTO=0
 * (fixed at TD5RE_RT_ROAM_RADIUS_START_M), _MIN_M (200), _MAX_M (1600), _START_M (700),
 * TD5RE_RT_ROAM_TARGET_HZ (0 = the monitor), TD5RE_RT_ROAM_AUTO_TIER=0 = no tier drops.
 * The tier drop is for the SESSION only: the player's LIGHTING fields are restored at the session end and kept
 * out of any td5re.ini save meanwhile (td5_rt_roam_tier_swap). Rendering only: nothing here touches sim state. */
typedef struct {
    int      init, fixed, auto_tier, min_m, max_m, start_m, up_m, down_m, grow_pct, shrink_pct, win_ms, target_hz;
    int      radius_m, good, bad, settle;
    float    gpu[512], cpu[512];
    int      gn, cn;
    uint64_t win_t0;
    uint32_t sum_ms;
    int      dropped, saved_tier, saved[8];
    int      strict, gpu_paces;
    float    over_ms, grow_ms, wall[512];
    int      wn;
    TD5_RTRoamRadiusStats st;
} RTRadius;
static RTRadius s_rr;
static int s_rr_beyond;   /* resident roam tiles outside the radius at the last update (none = growing feeds nothing) */

static void rr_init(void)
{
    const char *e;
    if (s_rr.init) return;
    s_rr.init       = 1;
    s_rr.min_m      = td5_env_int("TD5RE_RT_ROAM_RADIUS_MIN_M", 200, 50, 4000);
    s_rr.max_m      = td5_env_int("TD5RE_RT_ROAM_RADIUS_MAX_M", 1600, s_rr.min_m, 6000);
    s_rr.start_m    = td5_env_int("TD5RE_RT_ROAM_RADIUS_START_M", 700, s_rr.min_m, s_rr.max_m);
    s_rr.up_m       = td5_env_int("TD5RE_RT_ROAM_STEP_UP_M", 50, 10, 1000);
    s_rr.down_m     = td5_env_int("TD5RE_RT_ROAM_STEP_DOWN_M", 100, 10, 2000);
    s_rr.grow_pct   = td5_env_int("TD5RE_RT_ROAM_GROW_PCT", 75, 10, 100);
    s_rr.shrink_pct = td5_env_int("TD5RE_RT_ROAM_SHRINK_PCT", 92, s_rr.grow_pct, 300);
    s_rr.win_ms     = td5_env_int("TD5RE_RT_ROAM_RADIUS_WIN_MS", 1000, 200, 10000);
    s_rr.target_hz  = td5_env_int("TD5RE_RT_ROAM_TARGET_HZ", 0, 0, 100000);
    s_rr.auto_tier  = td5_env_int("TD5RE_RT_ROAM_AUTO_TIER", 1, 0, 1);
    e = getenv("TD5RE_RT_ROAM_RADIUS_M");
    if (e && e[0]) s_rr.fixed = td5_env_int("TD5RE_RT_ROAM_RADIUS_M", 700, 100, 4000);
    else if (!td5_env_int("TD5RE_RT_ROAM_RADIUS_AUTO", 1, 0, 1)) s_rr.fixed = s_rr.start_m;
    s_rr.radius_m = s_rr.fixed ? s_rr.fixed : s_rr.start_m;
    TD5_LOG_I("rt", "free roam RT radius: %s %d m (min %d, max %d, +%d / -%d m, grow under %d%%, shrink over %d%% "
              "of the frame target, %d ms windows), tier drops %s",
              s_rr.fixed ? "FIXED" : "AUTO from", s_rr.radius_m, s_rr.min_m, s_rr.max_m, s_rr.up_m, s_rr.down_m,
              s_rr.grow_pct, s_rr.shrink_pct, s_rr.win_ms, s_rr.auto_tier ? "on" : "OFF (TD5RE_RT_ROAM_AUTO_TIER=0)");
}

static int rt_roam_radius_units(void) { rr_init(); return s_rr.radius_m * 430; }

static float rr_target_ms(int *hz_out)
{
    int hz;
    s_rr.target_hz = td5_env_int("TD5RE_RT_ROAM_TARGET_HZ", 0, 0, 100000);   /* live: read once a window */
    hz = s_rr.target_hz > 0 ? s_rr.target_hz : td5_plat_display_refresh_hz();
    if (hz <= 0) hz = 60;
    if (hz_out) *hz_out = hz;
    return 1000.0f / (float)hz;
}

static int rr_cmpf(const void *a, const void *b)
{ const float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static float rr_p90(float *v, int n)
{
    if (n <= 0) return -1.0f;
    qsort(v, (size_t)n, sizeof(float), rr_cmpf);
    return v[(int)(0.90f * (float)(n - 1) + 0.5f)];
}

static void rr_set_radius(int m, const char *why)
{
    if (m < s_rr.min_m) m = s_rr.min_m;
    if (m > s_rr.max_m) m = s_rr.max_m;
    if (m == s_rr.radius_m) return;
    TD5_LOG_I("rt", "free roam RT radius %d -> %d m: %s", s_rr.radius_m, m, why);
    if (m > s_rr.radius_m) s_rr.st.grows++; else s_rr.st.shrinks++;
    s_rr.radius_m = m;
    if (m < s_rr.st.radius_lo) s_rr.st.radius_lo = m;
    if (m > s_rr.st.radius_hi) s_rr.st.radius_hi = m;
}

/* the player's LIGHTING fields (the eight td5_perf_apply_lighting_tier writes) */
static void rr_fields_get(int *f)
{
    f[0] = g_td5.ini.lighting_quality; f[1] = g_td5.ini.rt_shadow_rays; f[2] = g_td5.ini.rt_shadow_res;
    f[3] = g_td5.ini.rt_reflection_q;  f[4] = g_td5.ini.rt_reflection_rng; f[5] = g_td5.ini.rt_gi_quality;
    f[6] = g_td5.ini.rt_sun_probe;     f[7] = g_td5.ini.rt_light_quality;
}
static void rr_fields_set(const int *f)
{
    g_td5.ini.lighting_quality = f[0]; g_td5.ini.rt_shadow_rays = f[1]; g_td5.ini.rt_shadow_res = f[2];
    g_td5.ini.rt_reflection_q  = f[3]; g_td5.ini.rt_reflection_rng = f[4]; g_td5.ini.rt_gi_quality = f[5];
    g_td5.ini.rt_sun_probe     = f[6]; g_td5.ini.rt_light_quality = f[7];
}

int td5_rt_roam_tier_swap(int to_user)
{
    static int s_hold[8];
    if (!s_rr.dropped) return 0;
    if (to_user) { rr_fields_get(s_hold); rr_fields_set(s_rr.saved); }
    else rr_fields_set(s_hold);
    return 1;
}

static void rr_restore_tier(const char *when)
{
    if (!s_rr.dropped) return;
    rr_fields_set(s_rr.saved);
    td5_rt_set_quality(g_td5.ini.lighting_quality);
    td5_rt_apply_lighting_options();
    s_rr.dropped = 0;
    TD5_LOG_I("rt", "free roam RT: the player's LIGHTING tier %d is back (%s)", s_rr.saved_tier, when);
}

/* [item 2] the frame target is still missed at the minimum radius: one lighting tier down */
static void rr_tier_drop(float p90, float target, int hz)
{
    const int tier = td5_perf_lighting_tier();
    s_rr.auto_tier = td5_env_int("TD5RE_RT_ROAM_AUTO_TIER", 1, 0, 1);   /* live */
    if (!s_rr.auto_tier) {
        if (!s_rr.st.tier_blocked++)
            TD5_LOG_I("rt", "free roam RT: GPU p90 %.1f ms over the %.1f ms target at the minimum radius; "
                      "no tier drop (TD5RE_RT_ROAM_AUTO_TIER=0)", (double)p90, (double)target);
        return;
    }
    if (g_td5.ini.lighting_quality && tier != TD5_QTIER_MEDIUM && tier != TD5_QTIER_LOW) {
        /* HIGH, ULTRA or a CUSTOM ray-traced set -> MEDIUM */
        if (!s_rr.dropped) { rr_fields_get(s_rr.saved); s_rr.saved_tier = tier; s_rr.dropped = 1; }
        td5_perf_apply_lighting_tier(TD5_QTIER_MEDIUM, 1);
        s_rr.st.to_medium++;
        TD5_LOG_W("rt", "free roam RT: GPU p90 %.1f ms over the %.1f ms target (%d Hz) at the minimum radius %d m: "
                  "LIGHTING %d -> MEDIUM for this session", (double)p90, (double)target, hz, s_rr.radius_m, tier);
        td5_roam_route_ui_toast(TR("LIGHTING LOWERED TO MEDIUM TO KEEP THE FRAME RATE"));
    } else {
        char why[112];
        snprintf(why, sizeof why, "GPU p90 %.1f ms over the %.1f ms target (%d Hz) at the minimum radius %d m",
                 (double)p90, (double)target, hz, s_rr.radius_m);
        s_rr.st.to_low++;
        rt_roam_trigger_fallback(why);
    }
}

/* Once a frame from rt_roam_update (bounded feeds only); decisions only at window ends. */
static void rr_frame(void)
{
    float buf[256], target, gp, cp;
    int n, i, hz;
    const uint64_t now = td5_plat_time_us();
    rr_init();
#ifndef TD5RE_RELEASE
    {   /* DEV (row gd2-roam-cpu-bound): TD5RE_RT_ROAM_TEST_CPU_MS=<ms> spins the CPU that long every frame, so the
         * CPU, not the GPU, holds the frame (render side only, nothing of the sim). */
        const int spin = td5_env_int("TD5RE_RT_ROAM_TEST_CPU_MS", 0, 0, 200);
        if (spin > 0) { const uint64_t t0 = td5_plat_time_us(); while (td5_plat_time_us() - t0 < (uint64_t)spin * 1000u) { } }
    }
#endif
    td5_plat_gpu_frame_timing(1);          /* idempotent: re-asserted after a benchmark window restored the env mode */
    n = td5_plat_gpu_frame_ms_take(buf, 256);
    for (i = 0; i < n && s_rr.gn < 512; i++) s_rr.gpu[s_rr.gn++] = buf[i];
    n = td5_plat_cpu_frame_ms_take(buf, 256);   /* CPU-only frame time: no cap / Present / fence wait */
    for (i = 0; i < n && s_rr.cn < 512; i++) s_rr.cpu[s_rr.cn++] = buf[i];
    n = td5_plat_wall_frame_ms_take(buf, 256);  /* the presented frame time */
    for (i = 0; i < n && s_rr.wn < 512; i++) s_rr.wall[s_rr.wn++] = buf[i];
    if (!s_rr.win_t0) { s_rr.win_t0 = now; return; }
    s_rr.win_ms = td5_env_int("TD5RE_RT_ROAM_RADIUS_WIN_MS", 1000, 200, 10000);   /* live (cheap getenv) */
    if (now - s_rr.win_t0 < (uint64_t)s_rr.win_ms * 1000u || s_rr.gn < 20) return;

    target = rr_target_ms(&hz);
    gp = rr_p90(s_rr.gpu, s_rr.gn);
    cp = rr_p90(s_rr.cpu, s_rr.cn);
    s_rr.st.last_wall_p90 = rr_p90(s_rr.wall, s_rr.wn);
    s_rr.wn = 0;
    {   /* [parent, round G] the BUDGET: the slowest of refresh, the frame cap the present paces to, and the CPU.
         * Stepping down only helps when the GPU is what holds the frame back; strict = refresh only. */
        const int cap = td5_plat_frame_cap_applied_fps();
        float floor_ms = target;
        s_rr.strict = td5_env_int("TD5RE_RT_ROAM_BUDGET_STRICT", 0, 0, 1);
        /* the frame cap counts only in the default budget: strict is the refresh rate alone (a suite run with VSync
         * off paced at the 144 fps cap and the strict row never saw an over window) */
        if (!s_rr.strict && cap > 0 && 1000.0f / (float)cap > floor_ms) floor_ms = 1000.0f / (float)cap;
        s_rr.over_ms = floor_ms * (float)s_rr.shrink_pct / 100.0f;
        s_rr.grow_ms = floor_ms * (float)s_rr.grow_pct / 100.0f;
        if (!s_rr.strict && cp > 0.0f) {
            if (cp * 1.05f > s_rr.over_ms) s_rr.over_ms = cp * 1.05f;   /* the GPU clearly slower than the CPU */
            if (cp > floor_ms) s_rr.grow_ms = cp * (float)s_rr.grow_pct / 100.0f;
        }
        s_rr.st.budget_ms = s_rr.over_ms;
        /* ...and the GPU must be what PACES the presented frames: the present-to-present p90 within one refresh
         * period (+1 ms) of the GPU time. Frames paced by something else (an occluded window, a harness, a frame
         * cap, a sleeping loop) would not come faster with less GPU work. Strict ignores it. */
        s_rr.gpu_paces = s_rr.strict || s_rr.st.last_wall_p90 < 0.0f ||
                         s_rr.st.last_wall_p90 <= gp + (target > 2.0f ? target : 2.0f) + 1.0f;
    }
    s_rr.gn = s_rr.cn = 0;
    s_rr.win_t0 = now;
    s_rr.st.windows++;
    s_rr.st.last_gpu_p90 = gp; s_rr.st.last_cpu_p90 = cp; s_rr.st.target_ms = target; s_rr.st.hz = hz;
    if (gp > s_rr.st.gpu_p90_max) s_rr.st.gpu_p90_max = gp;
    if (s_rr.settle > 0) { s_rr.settle--; return; }
    if (s_rr.fixed) { s_rr.good = s_rr.bad = 0; }   /* a FIXED radius is today's behaviour: logged, never changed, no tier drop */

    if (gp > s_rr.over_ms && s_rr.gpu_paces) { s_rr.bad++;  s_rr.good = 0; }
    else if (gp < s_rr.grow_ms) { s_rr.good++; s_rr.bad = 0; }
    else                        { s_rr.good = 0; s_rr.bad = 0; }

    if (s_rr.bad >= 2) {
        char why[112];
        s_rr.bad = 0;
        if (!s_rr.fixed && s_rr.radius_m > s_rr.min_m) {
            snprintf(why, sizeof why, "GPU p90 %.1f ms over the %.1f ms budget (%d Hz, cpu p90 %.1f ms%s)",
                     (double)gp, (double)s_rr.over_ms, hz, (double)cp, s_rr.strict ? ", strict" : "");
            rr_set_radius(s_rr.radius_m - s_rr.down_m, why);
            s_rr.settle = 1;
        } else {
            rr_tier_drop(gp, target, hz);
            s_rr.settle = 3;               /* the new tier's first frames are not representative */
        }
    } else if (s_rr.good >= 3) {
        s_rr.good = 0;
        if (!s_rr.fixed && s_rr.radius_m < s_rr.max_m) {
            /* the radius's real cost is memory (BLAS + vertex pools, VRAM): never grow near the VRAM budget */
            unsigned long long use = 0, bud = 0;
            const int vpct = td5_env_int("TD5RE_RT_ROAM_GROW_VRAM_PCT", 85, 10, 100);
            if (s_rr_beyond == 0) {
                /* every tile the streamer holds is already fed: a bigger radius feeds nothing (the stream's
                 * scenery ring, TD5RE_ROAM_STREAM_VIEW_R, bounds it, about 700 m in La Plata) */
                s_rr.st.full_held++;
            } else if (td5_plat_vram_info(&use, &bud) && bud && use * 100ull > bud * (unsigned long long)vpct) {
                if (!s_rr.st.vram_held++)
                    TD5_LOG_I("rt", "free roam RT radius held at %d m: VRAM %llu of %llu MB is over %d%% "
                              "(TD5RE_RT_ROAM_GROW_VRAM_PCT)", s_rr.radius_m, use >> 20, bud >> 20, vpct);
            } else {
                char why[112];
                snprintf(why, sizeof why, "GPU p90 %.1f ms under %.1f ms (%d Hz, cpu p90 %.1f ms), VRAM %llu MB",
                         (double)gp, (double)s_rr.grow_ms, hz, (double)cp, use >> 20);
                rr_set_radius(s_rr.radius_m + s_rr.up_m, why);
                s_rr.settle = 2;           /* the new ring's tiles feed + BLAS builds over the next frames */
            }
        }
    }
    {   /* a summary line every 10 s (not per frame) */
        const uint32_t ms = (uint32_t)(now / 1000u);
        if (!s_rr.sum_ms || ms - s_rr.sum_ms >= 10000u) {
            s_rr.sum_ms = ms;
            unsigned long long use = 0, bud = 0;
            unsigned vbu = 0, vbc = 0, ibu = 0, ibc = 0, nm = 0;
            td5_plat_vram_info(&use, &bud);
            td5_plat_rt_pool_stats(&vbu, &vbc, &ibu, &ibc, &nm);
            TD5_LOG_I("rt", "free roam RT radius %d m: GPU p90 %.1f ms, CPU p90 %.1f ms, frame p90 %.1f ms, budget %.1f ms "
                      "(%d Hz, cap %d), "
                      "tiles %d, verts %u, VRAM %llu/%llu MB, RT pools vb %u ib %u MB, meshes %u, feed max %.1f ms "
                      "(%u feeds), tier %d",
                      s_rr.radius_m, (double)gp, (double)cp, (double)s_rr.st.last_wall_p90, (double)s_rr.over_ms, hz,
                      td5_plat_frame_cap_applied_fps(),
                      s_roam_n, s_rs.verts_fed, use >> 20, bud >> 20, vbu >> 20, ibu >> 20, nm, s_rs.feed_ms_max,
                      s_rs.feed_frames, td5_perf_lighting_tier());
        }
    }
}

/* [item 2] VRAM over its budget / a failed BLAS allocation: shrink first, fall back only at the minimum */
static void rr_pressure(const char *why)
{
    rr_init();
    if (!s_rr.fixed && s_rr.radius_m > s_rr.min_m) {
        char w[128];
        snprintf(w, sizeof w, "%s", why);
        rr_set_radius(s_rr.radius_m - 2 * s_rr.down_m, w);
        s_rr.settle = 2; s_rr.good = 0;
        return;
    }
    rt_roam_trigger_fallback(why);
}

static void rr_session_reset(void)
{
    rr_init();
    rr_restore_tier("a new race");
    s_rr.start_m  = td5_env_int("TD5RE_RT_ROAM_RADIUS_START_M", 700, s_rr.min_m, s_rr.max_m);   /* live per session */
    s_rr.radius_m = s_rr.fixed ? s_rr.fixed : s_rr.start_m;
    s_rr.good = s_rr.bad = 0;
    s_rr.settle = 2;                       /* the session's first windows hold the load wave */
    s_rr.gn = s_rr.cn = s_rr.wn = 0;
    s_rr.win_t0 = 0; s_rr.sum_ms = 0;
    { float t[256]; (void)td5_plat_cpu_frame_ms_take(t, 256); (void)td5_plat_gpu_frame_ms_take(t, 256);
      (void)td5_plat_wall_frame_ms_take(t, 256); }   /* drop the load's */
    memset(&s_rr.st, 0, sizeof s_rr.st);
    s_rr.st.radius_lo = s_rr.st.radius_hi = s_rr.radius_m;
}

void td5_rt_roam_session_end(void)
{
    rr_restore_tier("the free-roam session ended");
    td5_plat_gpu_frame_timing(0);
}

void td5_rt_roam_radius_stats(TD5_RTRoamRadiusStats *out)
{
    if (!out) return;
    *out = s_rr.st;
    out->radius_m = s_rr.radius_m;
    out->min_m = s_rr.min_m; out->max_m = s_rr.max_m;
    out->dropped = s_rr.dropped;
}

static void rt_roam_release(RTRoamTile *T)
{
    int c;
    for (c = 0; c < T->nh; c++) if (T->handle[c]) td5_plat_rt_mesh_destroy(T->handle[c]);
    memset(T, 0, sizeof *T);
}

static void rt_roam_destroy_all(void)
{
    int i;
    for (i = 0; i < s_roam_n; i++) rt_roam_release(&s_roam[i]);
    s_roam_n = 0;
    s_roam_mat_done = 0;
}

static void rt_roam_reset_acc(void) { s_acc_nv = 0; s_ra_ntri = 0; s_ra_nkey = 0; }

static void rt_roam_flush(RTRoamTile *T, int layer)
{
    int k, t, ni = 0, nr = 0, h;
    if (s_acc_nv < 3 || s_ra_ntri < 1) { rt_roam_reset_acc(); return; }
    for (k = 0; k < s_ra_nkey; k++) s_ra_key[k].count = 0;
    for (t = 0; t < s_ra_ntri; t++) s_ra_key[s_ra_tri[t].key].count++;
    for (k = 0; k < s_ra_nkey; k++) {
        if (!s_ra_key[k].count) continue;
        s_ra_key[k].first = ni;
        s_acc_ranges[nr].first_index = (unsigned)ni;
        s_acc_ranges[nr].index_count = (unsigned)s_ra_key[k].count * 3u;
        s_acc_ranges[nr].texture_id  = (unsigned)s_ra_key[k].page;
        s_acc_ranges[nr].matid_flags = s_ra_key[k].matid;
        ni += s_ra_key[k].count * 3;
        nr++;
    }
    for (k = 0; k < s_ra_nkey; k++) s_ra_key[k].count = 0;   /* reuse as a cursor */
    for (t = 0; t < s_ra_ntri; t++) {
        const RTRoamTri *tr = &s_ra_tri[t];
        int at = s_ra_key[tr->key].first + s_ra_key[tr->key].count * 3;
        s_acc_idx[at + 0] = tr->a; s_acc_idx[at + 1] = tr->b; s_acc_idx[at + 2] = tr->c;
        s_ra_key[tr->key].count++;
    }
    if (T->nh >= RT_ROAM_CHUNKS) {
        static int s_warned;
        if (!s_warned) { s_warned = 1; TD5_LOG_W("rt", "RT ROAM: tile %d,%d needs more than %d chunks: extra geometry dropped", T->tx, T->tz, RT_ROAM_CHUNKS); }
        rt_roam_reset_acc(); return;
    }
    h = td5_plat_rt_mesh_create(s_acc_verts, (unsigned)s_acc_nv, s_acc_idx, (unsigned)ni, s_acc_ranges, (unsigned)nr);
    if (h) {
        T->handle[T->nh] = h; T->layer[T->nh] = (uint8_t)layer; T->nh++;
        T->verts += s_acc_nv; T->tris += s_ra_ntri;
        s_rs.verts_fed += (unsigned)s_acc_nv; s_rs.tris_fed += (unsigned)s_ra_ntri;
    } else {
        s_rs.fail++;
        TD5_LOG_W("rt", "RT ROAM: tile %d,%d chunk mesh_create FAILED (verts=%d tris=%d ranges=%d)",
                  T->tx, T->tz, s_acc_nv, s_ra_ntri, nr);
        rr_pressure("a BLAS allocation failed (RT vertex/index pool or mesh registry full)");   /* [round G GD item 2] */
    }
    rt_roam_reset_acc();
}

static int rt_roam_key(int page, unsigned matid)
{
    int k;
    for (k = s_ra_nkey - 1; k >= 0; k--)
        if (s_ra_key[k].page == page && s_ra_key[k].matid == matid) return k;
    if (s_ra_nkey >= RT_ROAM_KEYS) return -1;
    s_ra_key[s_ra_nkey].page = page; s_ra_key[s_ra_nkey].matid = matid;
    return s_ra_nkey++;
}

/* Room for `nv` vertices and `nt` triangles of key (page, matid) in the open chunk: flush when not. */
static int rt_roam_room(RTRoamTile *T, int layer, int nv, int nt, int page, unsigned matid)
{
    int key;
    if (s_acc_nv + nv > RT_ACC_VERT_CAP || s_ra_ntri + nt > RT_ROAM_TRI_CAP) rt_roam_flush(T, layer);
    key = rt_roam_key(page, matid);
    if (key < 0) { rt_roam_flush(T, layer); key = rt_roam_key(page, matid); }
    return key;
}

/* One mesh's commands, vertex v at v + origin/256 (render frame) minus the tile anchor. */
static void rt_roam_add_mesh(RTRoamTile *T, int layer, const TD5_MeshHeader *m)
{
    const TD5_PrimitiveCmd *cmds = m->commands;
    const TD5_MeshVertex   *base = m->vertices;
    const double ox = (double)m->origin_x / 256.0 - (double)T->anchor[0];
    const double oy = (double)m->origin_y / 256.0 - (double)T->anchor[1];
    const double oz = (double)m->origin_z / 256.0 - (double)T->anchor[2];
    int c, cursor = 0;
    for (c = 0; c < m->command_count; c++) {
        const TD5_PrimitiveCmd *cmd = &cmds[c];
        const int tris = cmd->triangle_count, quads = cmd->quad_count, need = tris * 3 + quads * 4;
        const TD5_MeshVertex *v;
        int page, tp, key, j, vb, t, q;
        unsigned matid;
        if (need <= 0) continue;
        if (cmd->vertex_data_ptr != 0) { s_rs.skip_ptr++; continue; }   /* the renderer's cursor does not move either */
        if (cursor + need > m->total_vertex_count) break;
        v = base + cursor; cursor += need;
        if (cmd->dispatch_type == 4 || cmd->dispatch_type < 0 || cmd->dispatch_type > 6) { s_rs.skip_bb4++; continue; }
        page = cmd->texture_page_id;
        tp = td5_asset_get_page_transparency(page);
        if (tp == 2 || tp == 3) {
            static unsigned char s_said[1024];
            s_rs.skip_blend++;
            if (page >= 0 && page < 1024 && !s_said[page]) {   /* once per page per process */
                s_said[page] = 1;
                TD5_LOG_I("rt", "RT ROAM: page %d (%s) is left out of the ray-traced scene", page,
                          tp == 2 ? "translucent" : "additive");
            }
            continue;
        }
        matid = td5_material_id_for_page(page);
        if (tp == 1 && !rt_cutout_opaque()) matid |= RT_MATID_CUTOUT;
        if (need > RT_ACC_VERT_CAP) continue;
        key = rt_roam_room(T, layer, need, tris + quads * 2, page, matid);
        if (key < 0) continue;
        vb = s_acc_nv;
        for (j = 0; j < need; j++) {
            TD5_RTVertex *o = &s_acc_verts[s_acc_nv++];
            o->pos[0] = (float)((double)v[j].pos_x + ox);
            o->pos[1] = (float)((double)v[j].pos_y + oy);
            o->pos[2] = (float)((double)v[j].pos_z + oz);
            o->uv[0] = v[j].tex_u; o->uv[1] = v[j].tex_v;
            o->color = v[j].lighting;
        }
        for (t = 0; t < tris; t++) {
            RTRoamTri *r = &s_ra_tri[s_ra_ntri++];
            r->a = (unsigned short)(vb + t * 3); r->b = (unsigned short)(vb + t * 3 + 1);
            r->c = (unsigned short)(vb + t * 3 + 2); r->key = (unsigned short)key;
        }
        for (q = 0; q < quads; q++) {
            const int a = vb + tris * 3 + q * 4;
            RTRoamTri *r = &s_ra_tri[s_ra_ntri++];
            r->a = (unsigned short)a; r->b = (unsigned short)(a + 1); r->c = (unsigned short)(a + 2); r->key = (unsigned short)key;
            r = &s_ra_tri[s_ra_ntri++];
            r->a = (unsigned short)a; r->b = (unsigned short)(a + 2); r->c = (unsigned short)(a + 3); r->key = (unsigned short)key;
        }
    }
}

/* A camera-facing billboard (tag 1): two static crossed cutout quads at its bounding centre, the race-track
 * rule (rt_acc_add_billboard), so the shadow does not swing with the camera. */
static void rt_roam_add_billboard(RTRoamTile *T, const TD5_MeshHeader *m)
{
    static const unsigned char k_q[4][3] = { {0,1,2}, {0,2,3}, {4,5,6}, {4,6,7} };
    const float cx = m->bounding_center_x - T->anchor[0], cy = m->bounding_center_y - T->anchor[1];
    const float cz = m->bounding_center_z - T->anchor[2], e = m->bounding_radius * 0.7071f;
    int page, key, vb, i;
    TD5_RTVertex *v;
    if (!(m->bounding_radius > 1.0f) || cx != cx || cy != cy || cz != cz) return;
    page = (m->command_count > 0 && m->commands) ? m->commands[0].texture_page_id : 0;
    if (page <= 2) return;
    key = rt_roam_room(T, 1, 8, 4, page, td5_material_id_for_page(page) | (rt_cutout_opaque() ? 0u : RT_MATID_CUTOUT));
    if (key < 0) return;
    vb = s_acc_nv; v = &s_acc_verts[vb];
    v[0].pos[0]=cx-e; v[0].pos[1]=cy-e; v[0].pos[2]=cz;  v[0].uv[0]=0; v[0].uv[1]=0;
    v[1].pos[0]=cx-e; v[1].pos[1]=cy+e; v[1].pos[2]=cz;  v[1].uv[0]=0; v[1].uv[1]=1;
    v[2].pos[0]=cx+e; v[2].pos[1]=cy+e; v[2].pos[2]=cz;  v[2].uv[0]=1; v[2].uv[1]=1;
    v[3].pos[0]=cx+e; v[3].pos[1]=cy-e; v[3].pos[2]=cz;  v[3].uv[0]=1; v[3].uv[1]=0;
    v[4].pos[0]=cx; v[4].pos[1]=cy-e; v[4].pos[2]=cz-e;  v[4].uv[0]=0; v[4].uv[1]=0;
    v[5].pos[0]=cx; v[5].pos[1]=cy+e; v[5].pos[2]=cz-e;  v[5].uv[0]=0; v[5].uv[1]=1;
    v[6].pos[0]=cx; v[6].pos[1]=cy+e; v[6].pos[2]=cz+e;  v[6].uv[0]=1; v[6].uv[1]=1;
    v[7].pos[0]=cx; v[7].pos[1]=cy-e; v[7].pos[2]=cz+e;  v[7].uv[0]=1; v[7].uv[1]=0;
    for (i = 0; i < 8; i++) v[i].color = 0xFF808080u;
    s_acc_nv += 8;
    for (i = 0; i < 4; i++) {
        RTRoamTri *r = &s_ra_tri[s_ra_ntri++];
        r->a = (unsigned short)(vb + k_q[i][0]); r->b = (unsigned short)(vb + k_q[i][1]);
        r->c = (unsigned short)(vb + k_q[i][2]); r->key = (unsigned short)key;
    }
}

static int rt_roam_mesh_ok(const TD5_MeshHeader *m)
{
    if (!m || (uintptr_t)m < 0x10000u) return 0;
    if (m->command_count <= 0 || m->command_count > 4096) return 0;
    if (m->total_vertex_count <= 0 || m->total_vertex_count > 131072) return 0;
    if (!m->commands || !m->vertices) return 0;
    return 1;
}

static void rt_roam_feed(RTRoamTile *T, const TD5_RoamRTTile *t, int32_t sdx, int32_t sdz)
{
    int k;
    uint32_t i;
    memset(T, 0, sizeof *T);
    T->serial = t->serial; T->tx = t->tx; T->tz = t->tz;
    T->anchor[0] = t->cx; T->anchor[1] = t->cy; T->anchor[2] = t->cz;
    T->sdx0 = sdx; T->sdz0 = sdz;
    rt_roam_reset_acc();
    for (k = 0; k < t->nmesh; k++)
        if (rt_roam_mesh_ok(t->mesh[k])) rt_roam_add_mesh(T, 0, t->mesh[k]);
    rt_roam_flush(T, 0);
    for (i = 0; i < t->nscn; i++) {
        const TD5_MeshHeader *m = &t->smesh[i];
        if (!rt_roam_mesh_ok(m)) continue;
        if (m->texture_page_id == 1) { if (rt_billboards_on()) rt_roam_add_billboard(T, m); }
        else if (m->texture_page_id == 2) continue;          /* additive glow billboard */
        else if (rt_scenery_on()) rt_roam_add_mesh(T, 1, m);
    }
    rt_roam_flush(T, 1);
    s_rs.tiles_fed_total++;
}

/* The free-roam pages whose class the generator knows: water reflects, asphalt gets the wet-road response. */
static void rt_roam_materials(void)
{
    int road, cls[3], ground, water, k;
    static int s_on = -1;
    if (s_roam_mat_done) return;
    s_roam_mat_done = 1;
    if (s_on < 0) s_on = td5_env_int("TD5RE_RT_ROAM_MATERIALS", 1, 0, 1);
    if (!s_on) return;
    td5_roam_render_rt_pages(&road, cls, &ground, &water);
    if (water >= 0) td5_material_force_page_class(water, TD5_MAT_WATER);
    if (road >= 0)  td5_material_force_page_class(road, TD5_MAT_WETROAD);
    for (k = 0; k < 3; k++) if (cls[k] >= 0) td5_material_force_page_class(cls[k], TD5_MAT_WETROAD);
    TD5_LOG_I("rt", "free roam RT materials: water page %d -> WATER, road pages %d/%d/%d/%d -> WETROAD "
              "(TD5RE_RT_ROAM_MATERIALS=1)", water, road, cls[0], cls[1], cls[2]);
}

/* Least distance from (x, z) to a player car or the pane 0 camera, minus the tile radius. */
static double rt_roam_dist(float x, float z, float tr)
{
    int views = (g_td5.viewport_count > 0) ? g_td5.viewport_count : 1, v;
    double best, d;
    float cam[3];
    td5_camera_get_position(&cam[0], &cam[1], &cam[2]);
    best = sqrt((double)(x - cam[0]) * (x - cam[0]) + (double)(z - cam[2]) * (z - cam[2])) - tr;
    if (views > TD5_MAX_VIEWPORTS) views = TD5_MAX_VIEWPORTS;
    for (v = 0; v < views; v++) {
        TD5_Actor *a = td5_game_get_actor(td5_game_get_player_slot(v));
        double ax, az;
        if (!a) continue;
        ax = (double)a->world_pos.x * RT_INV256; az = (double)a->world_pos.z * RT_INV256;
        d = sqrt((x - ax) * (x - ax) + (z - az) * (z - az)) - tr;
        if (d < best) best = d;
    }
    return best;
}

static void rt_roam_update(int unbounded)
{
    static struct { int i; double d; } cand[RT_ROAM_MAX_TILES];
    int n, i, j, nc = 0, budget = rt_roam_feed_verts(), fed_verts = 0, fed_tiles = 0, chunks = 0, beyond = 0;
    const double R = (double)rt_roam_radius_units(), margin = 150.0 * 430.0;
    int32_t sdx, sdz;
    uint64_t t0;
    unsigned gen = td5_plat_rt_generation();

    if (gen != s_roam_gen) { rt_roam_destroy_all(); s_roam_gen = gen; }
    if (!td5_roam_render_began()) { if (s_roam_n) rt_roam_destroy_all(); return; }
    rt_roam_materials();
    if (!unbounded) rr_frame();   /* [round G GD items 1 + 2] the radius follows the GPU */
    s_roam_frame++;
    td5_roam_render_rt_shift(&sdx, &sdz);
    for (j = 0; j < s_roam_n; j++) s_roam[j].seen = 0;
    n = td5_roam_render_rt_count();
    for (i = 0; i < n; i++) {
        TD5_RoamRTTile t;
        double d;
        int fed = -1;
        if (!td5_roam_render_rt_tile(i, &t)) continue;
        d = rt_roam_dist(t.cx, t.cz, t.r);
        for (j = 0; j < s_roam_n; j++) if (s_roam[j].serial == t.serial) { fed = j; break; }
        if (fed >= 0) {
            if (d <= R + margin) s_roam[fed].seen = 1;     /* else: left the range -> evicted below */
        } else if (d <= R && nc < RT_ROAM_MAX_TILES) {
            cand[nc].i = i; cand[nc].d = d; nc++;
        } else if (d > R) {
            beyond++;                                       /* [round G GD] resident, outside the radius */
        }
    }
    s_rr_beyond = beyond;   /* [round G GD] growing the radius only helps while a resident tile lies past it */
    /* evict: out of range, dropped by the stream, or replaced (new serial) */
    for (j = 0; j < s_roam_n; ) {
        if (s_roam[j].seen) { j++; continue; }
        rt_roam_release(&s_roam[j]);
        s_rs.tiles_evicted++;
        s_roam[j] = s_roam[--s_roam_n];
        memset(&s_roam[s_roam_n], 0, sizeof s_roam[0]);
    }
    /* feed nearest first */
    for (i = 1; i < nc; i++) {
        int k = i;
        while (k > 0 && cand[k - 1].d > cand[k].d) {
            const int ti = cand[k].i; const double td = cand[k].d;
            cand[k] = cand[k - 1]; cand[k - 1].i = ti; cand[k - 1].d = td; k--;
        }
    }
    t0 = td5_plat_time_us();
    for (i = 0; i < nc && s_roam_n < RT_ROAM_MAX_TILES && !s_roam_fallback; i++) {
        TD5_RoamRTTile t;
        if (!unbounded && fed_tiles > 0 && fed_verts >= budget) break;
        if (!td5_roam_render_rt_tile(cand[i].i, &t)) continue;
        rt_roam_feed(&s_roam[s_roam_n], &t, sdx, sdz);
        s_roam[s_roam_n].seen = 1;
        fed_verts += s_roam[s_roam_n].verts;
        s_roam_n++;
        fed_tiles++;
    }
    if (fed_tiles) {
        const double ms = (double)(td5_plat_time_us() - t0) / 1000.0;
        s_rs.feed_frames++;
        s_rs.feed_ms_sum += ms;
        if (ms > s_rs.feed_ms_max) s_rs.feed_ms_max = ms;
        rt_diag("ROAM_FEED frame=%u tiles+%d verts=%d ms=%.2f resident=%d cand=%d", s_roam_frame, fed_tiles, fed_verts, ms, n, nc);
        if (!unbounded && ms > rt_roam_feed_ms_max() && ++s_roam_slow >= 3) {
            char why[96];
            snprintf(why, sizeof why, "the tile feed took over %.0f ms of CPU in 3 frames (last %.1f ms)", rt_roam_feed_ms_max(), ms);
            rt_roam_trigger_fallback(why);
        }
    }
    for (j = 0; j < s_roam_n; j++) chunks += s_roam[j].nh;
    s_rs.tiles_fed_now = s_roam_n;
    s_rs.chunks_now = chunks;
    if (s_roam_n > s_rs.max_tiles_now) s_rs.max_tiles_now = s_roam_n;
    {
        unsigned vbu = 0, vbc = 0, ibu = 0, ibc = 0, nm = 0;
        td5_plat_rt_pool_stats(&vbu, &vbc, &ibu, &ibc, &nm);
        if ((vbu >> 20) > s_rs.vb_peak_mb) s_rs.vb_peak_mb = vbu >> 20;
        if ((ibu >> 20) > s_rs.ib_peak_mb) s_rs.ib_peak_mb = ibu >> 20;
    }
    if ((s_roam_frame % 120u) == 1u) {
        unsigned long long use = 0, bud = 0;
        if (td5_plat_vram_info(&use, &bud) && bud) {
            if (!s_rs.vram_first_mb) s_rs.vram_first_mb = use >> 20;
            if ((use >> 20) > s_rs.vram_peak_mb) s_rs.vram_peak_mb = use >> 20;
            s_rs.vram_budget_mb = bud >> 20;
            if (use * 100ull > bud * (unsigned long long)rt_roam_vram_pct()) {
                char why[96];
                snprintf(why, sizeof why, "local VRAM %llu MB passed %d%% of the %llu MB budget",
                         use >> 20, rt_roam_vram_pct(), bud >> 20);
                rr_pressure(why);   /* [round G GD item 2] shrink first, LOW only at the minimum radius */
            }
        }
    }
}

/* TLAS instances of the fed tiles: identity rotation, translation = anchor + the rebase shift since the feed. */
static int rt_roam_instances(void)
{
    int j, c, n = 0;
    int32_t sdx, sdz;
    const unsigned gm = (unsigned)rt_roam_ground_mask();
    td5_roam_render_rt_shift(&sdx, &sdz);
    for (j = 0; j < s_roam_n; j++) {
        const RTRoamTile *T = &s_roam[j];
        float m[12] = { 1,0,0,0, 0,1,0,0, 0,0,1,0 };
        m[3]  = T->anchor[0] + (float)(sdx - T->sdx0);
        m[7]  = T->anchor[1];
        m[11] = T->anchor[2] + (float)(sdz - T->sdz0);
        for (c = 0; c < T->nh; c++)
            if (T->handle[c]) { td5_plat_rt_scene_instance(T->handle[c], m, T->layer[c] == 0 ? gm : 0xFFu); n++; }
    }
    return n;
}

void td5_rt_roam_stats(TD5_RTRoamStats *out) { if (out) *out = s_rs; }
void td5_rt_roam_stats_reset(void)
{
    memset(&s_rs, 0, sizeof s_rs);
    s_rs.fallback = s_roam_fallback;
    if (s_roam_fallback) snprintf(s_rs.fallback_why, sizeof s_rs.fallback_why, "%s", "(earlier this session)");
}

static void rt_roam_session_reset(void)
{
    rr_session_reset();   /* [round G GD] the radius starts over, a dropped tier comes back */
    if (s_roam_fallback) TD5_LOG_I("rt", "free roam RT: new race, the LOW fallback of the last session is cleared");
    s_roam_fallback = 0;
    s_roam_slow = 0;
    s_roam_frame = 0;
}

static int rt_roam_fallen(void) { return s_roam_fallback; }

/* ---- per-frame driver ----------------------------------------------------- */

static void rt_build_tlas(void)
{
    static const float identity[12] = { 1,0,0,0, 0,1,0,0, 0,0,1,0 };
    static int s_diag_frames = 0;
    int diag_this = rt_diag_on() && (s_diag_frames++ < 1);
    int i, slot, total;

    td5_plat_rt_scene_begin();
    if (td5_roam_active()) {
        /* [round F FC] free roam: the city tiles (the strip / MODELS feed belongs to the host level, not drawn) */
        int ni = td5_env_int("TD5RE_RT_ONLYCARS", 0, 0, 1) ? 0 : rt_roam_instances();
        ni += td5_game_get_total_actor_count();
        if (ni > s_rs.max_instances) s_rs.max_instances = ni;
    } else if (!td5_env_int("TD5RE_RT_ONLYCARS", 0, 0, 1)) {
        /* [ROAD-CAST FIX 2026-08-03] The synthetic per-span road lane quads are
         * fed with InstanceMask 0xFE (bit 0 = "sun-shadow caster" CLEARED): a flat
         * road is a shadow RECEIVER, not an occluder, and these per-span quads
         * sit fractionally off the reconstructed road surface, so as sun-shadow
         * occluders they only produced alternating per-span self-shadow stripes
         * right in front of the camera. They stay visible to reflection/primary
         * rays (0xFF) so the road still reflects. Walls/buildings/props/cars keep
         * the default 0xFF and cast onto the road normally. */
        for (i = 0; i < s_track_chunk_count; i++)
            if (s_track_handles[i]) td5_plat_rt_scene_instance(s_track_handles[i], identity, 0xFEu);
        /* [RT WINDOW] Merged per-entry scenery chunks of the live window
         * (world-space verts -> identity instance, full caster mask). */
        for (i = 0; i < s_entry_count; i++) {
            const RTEntry *E = &s_entries[i];
            int c;
            if (!E->fed || E->owner != i) continue;
            for (c = 0; c < E->nchunks; c++)
                if (E->handle[c]) td5_plat_rt_scene_instance(E->handle[c], identity, 0xFFu);
        }
    }

    total = td5_game_get_total_actor_count();
    const int cars_cast = td5_rt_car_shadow_traced();   /* [round G GD item 3] same answer as the blob gate */
    if (td5_roam_active()) s_cs_roam_frames++;
    if (cars_cast) s_cs_cast_frames++;
    for (slot = 0; slot < total; slot++) {
        TD5_Actor *actor = td5_game_get_actor(slot);
        TD5_MeshHeader *mesh;
        float m[12];
        int h;
        if (!actor) continue;
        mesh = td5_render_get_vehicle_mesh(slot);
        if (!mesh) continue;
        if (slot < g_traffic_slot_base && td5_game_get_slot_state(slot) == 3) continue;
        if (td5_ai_traffic_get_draw_alpha(slot) == 0) continue;

        h = rt_actor_mesh_handle(mesh);
        if (!h) continue;
        /* model->world 3x4 (row-major): [ rotation_matrix | translation/256 ].
         *
         * [SHADOW SYNC 2026-08-03] Match the SUB-TICK-EXTRAPOLATED pose the body
         * mesh is RASTERISED at (td5_render_mesh.c ~2902):
         *   render = world_pos + linear_velocity * g_subTickFraction   (per axis)
         * plus the racer chassis height lift. Feeding the raw world_pos here made
         * the shadow OCCLUDER trail the visible car by velocity*subtick — the car
         * shadow "falling behind then syncing after a few frames" at speed. The
         * same |vy| clamp as the render path guards a cold-spawn garbage vertical
         * speed. Rotation stays the physics attitude (rotation_matrix), unchanged. */
        {
            float frac = g_subTickFraction;
            int   vy_raw = actor->linear_velocity_y;
            float vy_extrap = (vy_raw > 0x40000 || vy_raw < -0x40000)
                                  ? 0.0f : (float)vy_raw * frac;
            float ix = (float)actor->world_pos.x + (float)actor->linear_velocity_x * frac;
            float iy = (float)actor->world_pos.y + vy_extrap;
            float iz = (float)actor->world_pos.z + (float)actor->linear_velocity_z * frac;
            /* Racer chassis lift (g_trackHeightBaseOffset << 8): -36 normally,
             * -18 under replay playback. Traffic (slot >= base) skips it, matching
             * the render path's racer-only gate. */
            if (slot < g_traffic_slot_base) {
                int hbo = td5_input_is_playback_active() ? -18 : -36;
                iy -= (float)(hbo << 8);
            }
            float px = ix * RT_INV256;
            float py = iy * RT_INV256;
            float pz = iz * RT_INV256;
            m[0]=actor->rotation_matrix.m[0]; m[1]=actor->rotation_matrix.m[1]; m[2]=actor->rotation_matrix.m[2];  m[3]=px;
            m[4]=actor->rotation_matrix.m[3]; m[5]=actor->rotation_matrix.m[4]; m[6]=actor->rotation_matrix.m[5];  m[7]=py;
            m[8]=actor->rotation_matrix.m[6]; m[9]=actor->rotation_matrix.m[7]; m[10]=actor->rotation_matrix.m[8]; m[11]=pz;
        }
        /* [CAR SHADOW 2026-08-06] Default: feed cars with the sun-shadow caster
         * bit (0x01) CLEARED (0xFE) so shadow rays (InstanceInclusionMask 0x01)
         * skip them — the soft blob grounds the car instead (no lag/glitch, has
         * wheels, works in the dark). Reflection/GI/primary rays trace 0xFF, so
         * 0xFE still lets cars reflect + occlude GI. TD5RE_RT_CAR_CAST=1 -> 0
         * (wrapper remaps 0 -> 0xFF) restores the old body-BLAS sun-shadow cast. */
        td5_plat_rt_scene_instance(h, m, cars_cast ? 0u : 0xFEu);   /* [round G GD item 3] */
        if (diag_this)
            rt_diag("  INSTANCE slot=%d h=%d world/256=(%.0f,%.0f,%.0f) rot0=%.3f rot4=%.3f rot8=%.3f",
                    slot, h, (float)actor->world_pos.x*RT_INV256, (float)actor->world_pos.y*RT_INV256, (float)actor->world_pos.z*RT_INV256,
                    actor->rotation_matrix.m[0], actor->rotation_matrix.m[4], actor->rotation_matrix.m[8]);
    }
    td5_plat_rt_scene_end();
    if (diag_this) rt_diag("TLAS built: track_chunks=%d total_actors=%d", s_track_chunk_count, td5_game_get_total_actor_count());
}

int td5_rt_warmup_prepare(void)
{
    /* [RT WARMUP 2026-08-08] Called at the END of InitRace (MODELS.DAT fully
     * parsed, actors spawned) to move the first-HIGH-frame RT cost onto the
     * loading screen. Normally the ~1600-mesh scenery feed + the resulting BLAS
     * build wave happen on the first race frame (see td5_rt_frame: the level_build
     * hook runs too early, before MODELS is ready), which stacked with the first-
     * DispatchRays driver compile and TDR'd slower GPUs (RTX 3070 froze after one
     * non-RT frame). Do that feed NOW so td5_rt_frame's lazy feed is a no-op, and
     * report that a warmup pump is needed so the caller can drain the BLAS wave in
     * watchdog-safe per-frame chunks while the loading splash is shown.
     * Returns 1 when RT is HIGH-active (caller should run the warmup pump), else 0
     * (LOW / unavailable -> nothing to warm). */
    if (!td5_rt_active()) return 0;
    if (td5_roam_active()) {
        /* [round F FC] free roam: feed every tile in range that is already resident (no frame budget on the
         * loading screen); the pump then drains the BLAS wave as for a race track. */
        rt_roam_update(1);
        return 1;
    }
    /* Track lane quads: normally built at the MODELS.DAT-parse hook; ensure they
     * exist here in case that hook ran before RT went active. */
    if (!s_track_built && s_track_build_tries < RT_TRACK_BUILD_MAX_TRIES)
        td5_rt_level_build();
    /* [RT WINDOW] Feed the whole initial window now (unbounded budget) so the
     * loading-screen pump drains its BLAS wave before the first race frame. */
    rt_scene_update(RT_ENTRY_MAX);
    return 1;
}

/* [round Y YI item 3] Loading-screen warmup, after the BLAS wave: build the real
 * TLAS (the same feed the first race frame builds: track chunks, the scenery
 * window, the cars on the grid) and trace an 8x8 grid of primary rays from just
 * above player 1's car, output discarded. The caller runs this on TWO loading
 * frames so both double-buffered TLAS parities (instance upload buffer, TLAS
 * buffer, scratch) are allocated and built once before the race; one build per
 * frame keeps the CPU-written instance buffer of the parity being built out of
 * the frame the GPU may still be reading. Two views per call (looking down and
 * looking up) so the rays hit the road and the scenery as well as missing.
 * Returns 1 when it ran. TD5RE_RT_WARMUP_TRACE=0 skips it (old warmup). */
int td5_rt_warmup_trace_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_RT_WARMUP_TRACE", 1, 0, 1);
        TD5_LOG_I("rt", "RT warmup trace: %s (TD5RE_RT_WARMUP_TRACE)",
                  v ? "ON (TLAS + first TraceRay on the loading screen)" : "OFF (BLAS-only warmup)");
    }
    return v;
}

static int s_warm_trace_runs;   /* [round Y YI] selftest yi3 counter */
int td5_rt_warmup_trace_runs(void) { return s_warm_trace_runs; }

int td5_rt_warmup_trace(void)
{
    static const float k_dirs[2][9] = {
        /* right        up            forward */
        { 1,0,0,        0,0,1,        0,-1,0 },   /* looking down at the road */
        { 1,0,0,        0,0,-1,       0,1,0  },   /* looking up (sky / overhangs) */
    };
    float cam[3];
    TD5_Actor *a;
    int k;
    if (!td5_rt_active() || !td5_rt_warmup_trace_enabled()) return 0;
    rt_build_tlas();
    a = td5_game_get_actor(0);
    if (a) {
        cam[0] = (float)a->world_pos.x * RT_INV256;
        cam[1] = (float)a->world_pos.y * RT_INV256 + 300.0f;
        cam[2] = (float)a->world_pos.z * RT_INV256;
    } else {
        cam[0] = cam[1] = cam[2] = 0.0f;
    }
    for (k = 0; k < 2; k++) {
        /* focal 2 over an 8x8 pane = ~127 deg field: a wide fan of rays. */
        td5_plat_rt_set_view(cam, k_dirs[k], 2.0f, 4.0f, 4.0f, 0, 0, 8, 8, NULL);
        td5_plat_rt_warmup_trace();
    }
    s_warm_trace_runs++;
    return 1;
}

void td5_rt_frame(int vp, int pane_x, int pane_y, int pane_w, int pane_h)
{
    float cam[3], right[3], up[3], fwd[3], basis9[9];
    unsigned gen;

    if (vp == 0) td5_rt_bench_race_frame();   /* [round F FC item 4] lighting benchmark phases */

    if (!td5_rt_available()) return;

    /* [P3 memory] Gate the whole AS feed on ACTIVE (Quality=HIGH), not merely
     * availability. Plan §1.2 originally fed whenever DXR was present so a
     * LOW<->HIGH switch was instant, but that made every LOW frame pay the full
     * RT cost -- ~270 MB of VB/IB/BLAS pools plus per-track growth (confirmed the
     * sole cause of the selftest degrade-private-bytes growth: DXR-disabled runs
     * are flat). Trade-off: a LOW->HIGH switch now lazily rebuilds the ASes over a
     * frame or two (a brief warm-up during which the deferred passes fall back to
     * the screen-space stack) instead of being instant -- worth 270 MB. */
    if (!td5_rt_active()) {
        if (vp == 0) {
            td5_plat_rt_set_mode(0);
            /* [TDR FIX 2026-09-07] Keyed on s_track_built, not the chunk count: a
             * built-but-empty feed still owns scenery/actor meshes to reclaim. */
            if (s_track_built || s_track_chunk_count > 0 || s_roam_n > 0) rt_unload_all();  /* HIGH->LOW: reclaim BLAS/meshes */
        }
        return;
    }

    /* Lazy (re)build: on the first HIGH frame (LOW->HIGH switch or HIGH-at-level-
     * load), or after a device-lost generation bump, (re)feed the track from the
     * still-loaded span table. */
    gen = td5_plat_rt_generation();
    /* [TDR FIX 2026-09-07] A device-lost generation bump invalidates everything and
     * earns a fresh retry budget; otherwise build only until one has completed. */
    if (gen != s_rt_generation) { s_track_built = 0; s_track_build_tries = 0; }
    if (!td5_roam_active() && !s_track_built && s_track_build_tries < RT_TRACK_BUILD_MAX_TRIES) {
        td5_rt_level_build();
    }

    /* [RT2-P2] Full-scene scenery feed, once, on the first HIGH frame -- by now
     * InitRace has parsed MODELS.DAT (the level_build hook ran too early). The
     * wrapper chunks the BLAS builds across frames so a big track warms up over
     * a few frames without a TDR. */
    /* [RT WINDOW] Stream the scenery window: evict entries the players left
     * behind, feed the ones coming into reach (a few per frame; the wrapper
     * chunks their BLAS builds by tri budget). Also the lazy first feed after a
     * LOW->HIGH switch or device-lost rebuild (the entry table is empty then). */
    if (vp == 0) {
        if (td5_roam_active()) rt_roam_update(0);   /* [round F FC] the streamed city tiles */
        else rt_scene_update(rt_feed_budget());
    }

    /* TLAS is world-space and shared across panes: build once per frame (vp 0). */
    if (vp == 0) {
        rt_build_tlas();
        td5_plat_rt_set_mode(1);   /* HIGH: deferred passes run the RT composite */
        /* [round UA] SHADOW DETAIL / REFLECTIONS HALF -> half-res trace, live. */
        td5_plat_rt_set_resolution(td5_rt_opt_shadow_half(), td5_rt_opt_refl_half());
    }

    /* Per-pane camera view. td5_camera_get_position returns FLOAT world units
     * already (same ~136180 scale as track verts and world_pos/256) -- do NOT
     * divide by 256 (verified via diag: /256 placed the camera 256x too close
     * to the origin, ~135k units from the scene). */
    if (td5_render_camera_prebaked()) {
        /* [round Y YI item 1] Threaded panes: this runs at replay time with the
         * pane's g_rs bound; the camera module's "current" holds only the LAST
         * pane's view, so take the pane's baked render camera instead. */
        td5_render_get_camera_pos(cam);
        td5_render_get_camera_axes(right, up, fwd);
    } else {
        td5_camera_get_position(&cam[0], &cam[1], &cam[2]);
        td5_camera_get_basis(right, up, fwd);
    }
    basis9[0]=right[0]; basis9[1]=right[1]; basis9[2]=right[2];
    basis9[3]=up[0];    basis9[4]=up[1];    basis9[5]=up[2];
    basis9[6]=fwd[0];   basis9[7]=fwd[1];   basis9[8]=fwd[2];
    td5_plat_rt_set_view(cam, basis9,
                         td5_render_get_focal_length(),
                         td5_render_get_center_x(), td5_render_get_center_y(),
                         pane_x, pane_y, pane_w, pane_h, NULL);
    { static int camlog=0; if (rt_diag_on() && camlog<1){camlog=1;
        rt_diag("CAM pos=(%.0f,%.0f,%.0f) right=(%.2f,%.2f,%.2f) fwd=(%.2f,%.2f,%.2f) focal=%.1f center=(%.0f,%.0f)",
            cam[0],cam[1],cam[2], basis9[0],basis9[1],basis9[2], basis9[6],basis9[7],basis9[8],
            td5_render_get_focal_length(), td5_render_get_center_x(), td5_render_get_center_y()); } }

    if (rt_debugview_enabled())
        td5_plat_rt_debug_view();
}
