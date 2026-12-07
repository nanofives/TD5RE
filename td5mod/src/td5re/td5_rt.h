/**
 * td5_rt.h -- game-side entry to the ray-traced lighting system
 * (LIGHTING QUALITY: HIGH). PORT-ONLY. See docs/plans/RT_LIGHTING_PLAN.md.
 *
 * This is the thin game-facing layer above the platform bridge
 * (td5_plat_rt_*) which fronts the wrapper's Backend_RT* API. Phase 0 exposes
 * only capability + activation predicates; the geometry feed / per-frame driver
 * (td5_rt_level_build / td5_rt_frame / ...) arrive in Phase 1+.
 */
#ifndef TD5_RT_H
#define TD5_RT_H

/* 1 when the GPU/driver support DXR and RT is not force-disabled. Reflects the
 * wrapper's Backend_RTAvailable(); 0 after device-lost until re-queried. When 0
 * the game runs the LOW (screen-space) lighting stack unchanged. */
int td5_rt_available(void);

/* 1 when the RT lighting stack should actually run THIS frame: available AND
 * LIGHTING QUALITY == HIGH AND in a race (not frontend/FMV/garage) AND lighting
 * enabled. LOW behaves byte-identically to master, so this must be 0 there. */
int td5_rt_active(void);

/* [CAR SHADOW 2026-08-06] 0 (default) = cars do NOT cast the RT sun shadow (fed
 * to the TLAS with the sun-shadow caster bit cleared) and are grounded by the
 * soft terrain-conforming blob instead; 1 = restore the old RT car-cast (car
 * body BLAS casts the sun shadow, blob dropped). Env TD5RE_RT_CAR_CAST. */
int td5_rt_car_cast_shadow(void);

/* [round G GD item 3] 1 = THIS frame the cars' ground shadows are ray traced (the car BLAS is fed
 * as a sun-shadow caster) and the old blob / quad must NOT be drawn; 0 = the blob / quad draws and
 * the cars do not cast. 1 when RT is active, the sun-shadow pass runs (light2 SUN SHADOWS on) and
 * either free roam is active (TD5RE_ROAM_RT_CAR_SHADOW, default 1) or TD5RE_RT_CAR_CAST=1.
 * The TLAS car mask and the blob gate both read this, so the two never draw together. */
int td5_rt_car_shadow_traced(void);

/* [round G GD items 1 + 2] free-roam RT radius controller: stats for the gd rows (since the session start). */
typedef struct {
    int   radius_m, min_m, max_m, radius_lo, radius_hi;   /* now, bounds, lowest / highest this session */
    int   windows, grows, shrinks, to_medium, to_low, tier_blocked, dropped, hz;
    float last_gpu_p90, last_cpu_p90, last_wall_p90, gpu_p90_max, target_ms, budget_ms;
    int   vram_held;                                      /* windows a growth was held for VRAM */
    int   full_held;                                      /* windows a growth was held: every resident tile fed */
} TD5_RTRoamRadiusStats;
void td5_rt_roam_radius_stats(TD5_RTRoamRadiusStats *out);
/* the free-roam session ended (td5_roam_end): a tier the controller dropped comes back */
void td5_rt_roam_session_end(void);
/* td5re.ini save: 1 = put the player's LIGHTING fields in place of a session drop (to_user=1) / back (0); 0 = none */
int  td5_rt_roam_tier_swap(int to_user);
/* [round G GD item 3] DEV counters since the last reset: frames whose TLAS fed the cars as casters, and
 * TLAS frames in roam (RT active). reset=1 clears first. */
void td5_rt_car_shadow_stats(int reset, unsigned *cast_frames, unsigned *roam_frames);

/* Set the requested quality (0 = LOW, 1 = HIGH). Menu/INI drive this (Phase 4);
 * until then it is env-seeded (TD5RE_RT). Ignored upward when RT unavailable. */
void td5_rt_set_quality(int high);

/* [RT2 P8] Map the LIGHTING OPTIONS INI tiers (g_td5.ini.rt_*) onto the
 * TD5RE_RT_* env knobs the RT passes read. Call once at startup after the INI
 * loads (and best-effort after a menu change). An explicitly-set env wins. */
void td5_rt_apply_lighting_options(void);
int  td5_rt_quality_high(void);

/* [Phase 1] Build the track acceleration geometry from the (finalized) strip
 * span table. Call once at level-load completion; safe no-op when RT is
 * unavailable. Idempotent (destroys prior track meshes first). */
void td5_rt_level_build(void);

/* [Phase 1] Destroy all RT meshes (track + cached actor meshes) at level unload. */
void td5_rt_level_unload(void);

/* [RT WARMUP 2026-08-08] Front-load the first-HIGH-frame RT cost onto the loading
 * screen. Call once at the END of InitRace (MODELS.DAT parsed, actors spawned):
 * it performs the full-scene mesh feed that td5_rt_frame otherwise defers to race
 * frame 1 and marks it done. Returns 1 when RT is HIGH-active and the caller
 * should pump the loading-screen BLAS-drain warmup (td5_plat_rt_warmup_*), 0 when
 * RT is LOW/unavailable (nothing to warm). */
int td5_rt_warmup_prepare(void);
/* [round Y YI item 3] Loading-screen warmup tail: build the real TLAS and trace a
 * tiny primary-ray grid (output discarded), inside an open frame. Call on two
 * consecutive loading frames (one TLAS parity each). 1 = ran. */
int td5_rt_warmup_trace(void);
int td5_rt_warmup_trace_enabled(void);   /* TD5RE_RT_WARMUP_TRACE, default 1 */
int td5_rt_warmup_trace_runs(void);      /* [round Y YI] times it ran this process */

/* [Phase 1] Per-pane RT frame driver. Called once per viewport `vp` from the
 * render loop BEFORE the deferred passes, with the pane rect. On vp==0 it
 * (re)builds the TLAS from the track + active actors; every pane it uploads the
 * pane camera view. When TD5RE_RT_DEBUGVIEW is set it dispatches the primary-ray
 * debug view over the pane. No-op when RT is unavailable. */
void td5_rt_frame(int vp, int pane_x, int pane_y, int pane_w, int pane_h);

/* [round UA 2026-11-08] LIVE LIGHTING OPTIONS getters (see td5_rt.c): the
 * user's pre-launch TD5RE_* env override wins, else derived from g_td5.ini.rt_*
 * on every call, so LIGHTING OPTIONS / PERFORMANCE changes apply next frame. */
void  td5_rt_prewarm(void);   /* [round UA] background RT pipeline compile */
int   td5_rt_opt_shadow_rays(void);
float td5_rt_opt_refl_dist(void);
int   td5_rt_opt_gi_on(void);
int   td5_rt_opt_gi_rays(void);
int   td5_rt_opt_light_rays(void);
float td5_rt_opt_light_cone_soft(void);
int   td5_rt_opt_sun_disc(void);
int   td5_rt_opt_sun_probe(void);
int   td5_rt_opt_reflections(void);
int   td5_rt_opt_shadow_half(void);
int   td5_rt_opt_refl_half(void);

/* [round F FC] FREE ROAM ray tracing (RT_OLDER_GPU_PLAN step R3): the streamed city tiles feed the TLAS
 * (td5_rt.c "FREE ROAM feed"). Counters for the fc1-roam-rt selftest row and the report. */
typedef struct {
    int      tiles_fed_now;      /* tiles holding BLAS this frame                              */
    int      chunks_now;         /* their BLAS (meshes) this frame                             */
    int      tiles_fed_total;    /* tile feeds this session (a tile coming back counts again)  */
    int      tiles_evicted;      /* tile BLAS released (out of range / dropped / replaced)     */
    int      max_tiles_now;      /* peak tiles_fed_now                                         */
    int      max_instances;      /* peak TLAS instances in roam (tiles + cars)                 */
    unsigned verts_fed, tris_fed;/* totals over every feed                                     */
    int      skip_ptr, skip_bb4, skip_blend;   /* commands left out (offset ptr / opcode 4 / blend) */
    int      fail;               /* mesh_create failures (pool / registry full)                */
    double   feed_ms_max;        /* worst CPU ms of one frame's feed                           */
    double   feed_ms_sum;        /* sum over frames that fed                                   */
    int      feed_frames;        /* frames that fed at least one tile                          */
    unsigned long long vram_peak_mb, vram_first_mb, vram_budget_mb;   /* local VRAM samples (0 = none) */
    unsigned vb_peak_mb, ib_peak_mb;   /* RT vertex / index pool peak occupancy              */
    int      fallback;           /* 1 = this session fell back to LIGHTING LOW                 */
    char     fallback_why[96];
} TD5_RTRoamStats;
void td5_rt_roam_stats(TD5_RTRoamStats *out);
void td5_rt_roam_stats_reset(void);   /* counters only (the feed itself is untouched) */
int  td5_rt_roam_wanted(void);        /* 1 = roam runs RT when LIGHTING is HIGH (TD5RE_RT_ROAM, default 1) */

#endif /* TD5_RT_H */
