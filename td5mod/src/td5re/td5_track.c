/**
 * td5_track.c -- Track geometry, segment contacts, strip data
 *
 * Full implementation of the TD5 track subsystem covering:
 *   - STRIP.DAT loading and runtime pointer binding
 *   - 4-edge cross-product boundary tests with recursive neighbor traversal
 *   - Barycentric contact resolution (triangle half selection, plane equation)
 *   - Checkpoint detection and lap counting
 *   - Zone-based track lighting (3 blend modes)
 *   - Race order bubble sort on track_span_high_water
 *   - Surface type lookup via lane bitmask
 *   - TRAFFIC.BUS FIFO spawn/despawn
 *   - Route loading (LEFT.TRK / RIGHT.TRK)
 *   - MODELS.DAT parsing and mesh relocation
 *   - Wrap normalization (modulo ring length)
 */

#include "td5_track.h"
#include "td5_roam_mode.h"      /* GEO FREE ROAM: td5_roam_active (contact early-outs) */
#include "td5_roam_physics.h"   /* GEO FREE ROAM: the roam contact provider (F2-B) */
#include "td5_track_internal.h"
#include "td5_trackgen.h"
#include "td5_track_registry.h" /* [R3 item 19] custom-track end-wall sentinels */

#include "td5_fp.h"       /* FP_TRUNC/FP_SCALE/FP_ANGLE 24.8 fixed-point macros */
#include "td5_asset.h"
#include "td5_physics.h"
#include "td5_ai.h"
#include "td5_race_state.h"  /* [LAYERING 2026-07-06] read-only race queries (was td5_game.h) */
#include "td5_platform.h"
#include "td5_render.h"
#include "td5_camera.h"
#include "td5_rt.h"
#include "td5_trace.h"
#include "../../../re/include/td5_actor_struct.h"
#include "td5re.h"
#include "td5_config.h"   /* shared TD5RE_* env-knob helpers */
#include "td5_light2.h"   /* [LIGHT2 P1] derive-normals gate */
#include "td5_light.h"    /* [LIGHT2] street-lamp light registration */
#include "td5_material.h" /* [LIGHT2] page-class cache reset at track load */
#include "td5_strip_overrides_data.h" /* 0x0046CB10 per-track surface override lists */
#include <string.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>   /* sscanf (TD5RE_LAMP_SCAN dev diagnostic) */
#include <math.h>

#define LOG_TAG "track"

static uint32_t s_actor_position_log_counter = 0;
static uint32_t s_probe_log_counter = 0;

/* Track geometry globals (owned here, externed by other modules) */
int     g_strip_span_count      = 0;
int     g_strip_total_segments  = 0;
void   *g_strip_span_base      = NULL;
void   *g_strip_vertex_base    = NULL;
int     g_track_is_circuit      = 0;
int     g_track_type_mode       = 0;

/* ========================================================================
 * Original functions: status
 *
 * 0x444070  BindTrackStripRuntimePointers       -- DONE
 * 0x42FB90  LoadTrackRuntimeData                -- DONE
 * 0x42FAD0  InitializeTrackStripMetadata        -- DONE
 * 0x42FB40  ApplyTrackStripAttributeOverrides   -- DONE
 * 0x4440F0  UpdateActorTrackPosition            -- DONE
 * 0x430150  ApplyTrackLightingForVehicleSegment -- DONE
 * 0x42CE90  UpdateActiveTrackLightDirections    -- DONE
 *           [ARCH-DIVERGENCE @ 0x0042CE90 — see td5_render.c:2802 for
 *           full L5 audit. Port handles the M^T body-frame transform
 *           inside td5_render.c (tl_commit_to_render_globals); track
 *           layer just forwards the per-zone contrib via
 *           td5_render_apply_track_lighting().]
 * 0x431260  GetTrackSpanDisplayListEntry        -- DONE
 * 0x431190  ParseModelsDat                      -- DONE
 * 0x40AC00  PrepareMeshResource                 -- DONE
 * 0x436A70  UpdateRaceActors                    -- DONE (td5_ai.c td5_ai_update_race_actors)
 * 0x42F5B0  UpdateRaceOrder                     -- DONE
 * 0x435930  InitializeTrafficActorsFromQueue    -- DONE
 * 0x4353B0  RecycleTrafficActorFromQueue        -- DONE (td5_ai_traffic.c)
 * ======================================================================== */

/* ========================================================================
 * Constants and Lookup Tables
 * ======================================================================== */

/** Maximum recursion depth for boundary crossing traversal */
#define TRACK_MAX_RECURSION     8

/* MODELS_DAT_MAX_ENTRIES now in td5_track_internal.h */

/** Maximum number of traffic slots */
#define TRAFFIC_MAX_SLOTS       6

/** Traffic actor slots start at index 6 (after 6 racer slots) */
#define TRAFFIC_SLOT_BASE       6

/**
 * Per-span-type vertex offset LUT — REMOVED 2026-04-20.
 * The single source of truth is `k_quad_vertex_offsets[12][2]` below
 * (g_trackContactNormalYLut/41 verified). The prior s_vtx_offset_left/right pair
 * held wrong values ({0,0,0,3,3,0,3,3,0,0,0,0} on the right) that
 * didn't match the binary and were never read anyway.
 */

/**
 * Per-span-type edge mask LUT (g_trackContactNormalXLut/29).
 * Controls which of the 4 boundary edges exist at the first/last sub-span.
 * Bitmask: bit0=forward, bit1=right, bit2=backward, bit3=left.
 */
static const uint8_t s_edge_mask_first[12] = {
    0x00, 0x0E, 0x0E, 0x06, 0x06, 0x0E, 0x0C, 0x0C,
    0x0E, 0x0E, 0x0E, 0x0E
};
static const uint8_t s_edge_mask_last[12] = {
    0x00, 0x0B, 0x03, 0x0B, 0x03, 0x09, 0x0B, 0x09,
    0x0B, 0x0B, 0x0B, 0x0B
};


/* ========================================================================
 * Module State
 * ======================================================================== */

/** Raw STRIP.DAT blob (owned allocation) */
static uint8_t     *s_strip_blob = NULL;
static size_t       s_strip_blob_size = 0;

/** Resolved runtime pointers from STRIP.DAT header */
static TD5_StripSpan   *s_span_array = NULL;
static TD5_StripVertex *s_vertex_table = NULL;

/** [DRAG DYNAMIC WIDEN 2026-06-27] Synthesised wider lane geometry for the
 * dynamic drag race. When non-NULL, s_vertex_table points HERE (a malloc'd
 * table) instead of into s_strip_blob; freed on every track (re)load. */
static TD5_StripVertex *s_drag_synth_vertices = NULL;
/* [DRAG DYNAMIC LENGTHEN] When non-NULL, s_span_array points HERE (a malloc'd
 * array of the original strip's spans REPEATED down-track) instead of into
 * s_strip_blob; freed on every track (re)load. */
static TD5_StripSpan   *s_drag_synth_spans = NULL;
static int              s_drag_applied_repeats = 0;  /* 1 if the strip was lengthened */
static int              s_drag_insert_span = -1;     /* index where clean spans were inserted */
static int              s_drag_extra_spans = 0;      /* count of clean spans inserted */
static int              s_drag_finish_span = -1;     /* finish span on the inserted clean road */
int              s_span_count = 0;
static int              s_aux_count = 0;
static int              s_secondary_count = 0;
static uint32_t        *s_strip_header = NULL;

/** Jump table for segment boundary remapping */
static int              s_jump_entry_count = 0;
static uint8_t         *s_jump_entries = NULL; /* 6-byte entries */

/* [R1016 K] VARIABLE-LENGTH CORRIDORS. A jump record maps corridor span s of
 * [lo, hi] to main span base + (s - lo): one corridor span per main span. A plaza
 * corridor whose far arc is 2.2x the route's length would need spans 7.7 m long
 * for that, so the generator may give a corridor N spans for M main spans
 * (N != M) and says so in a TRAILER after the vertex table:
 *   u32 'CMRP' (0x50524D43), u32 nforks, then per fork
 *   u32 lo, u32 n, u32 m, u32 base, u16 off[n + 1]
 * off[k] is the main-span offset (0 .. m-1) corridor span k stands beside (non
 * decreasing, off[n] = m = the rejoin). Everything that turns a corridor span into
 * a main span, a main span into a corridor span, or a walker step into race
 * progress reads this (corr_map_*). A track without the trailer (every shipped
 * track and every 1:1 corridor) has s_cmap_n == 0 and takes the old arithmetic. */
typedef struct {
    int lo, hi, base, n, m;
    uint16_t *off;       /* n + 1                                                    */
    uint16_t *first_k;   /* m + 1: first corridor step standing beside main offset j */
} CorrMap;
static CorrMap *s_cmap = NULL;
static int      s_cmap_n = 0;
/* [round F FD feature 4] ROUNDABOUT ARMS (auto track): u32 'RABT' (0x54424152), u32 n, then per arm 3 x u32
 * span, left, progress -- the ring span a side arm leaves (main half or corridor), which side of it, and the main
 * span beside it. Read by the traffic (a car may come out of an arm: td5_ai_traffic.c). Absent = no arms. */
typedef struct { int span, left, prog; } RaArm;
typedef struct { int F, R, c0, c1; } RaRing;
static RaArm  s_ra_arm[64];
static RaRing s_ra_ring[32];
static int    s_ra_arm_n = 0, s_ra_ring_n = 0;
static size_t ra_parse(const uint8_t *blob, size_t size, size_t pos)
{
    uint32_t magic, nr, na, i, w[4];
    size_t p;
    s_ra_arm_n = 0; s_ra_ring_n = 0;
    if (!blob || pos + 12 > size) return pos;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x54424152u) return pos;
    memcpy(&nr, blob + pos + 4, 4);
    memcpy(&na, blob + pos + 8, 4);
    if (nr == 0 || nr > 32u || na > 64u || pos + 12 + (size_t)nr * 16u + (size_t)na * 12u > size) return pos;
    p = pos + 12;
    for (i = 0; i < nr; i++, p += 16) {
        memcpy(w, blob + p, 16u);
        if ((int)w[0] < 0 || (int)w[1] >= s_span_count || (int)w[3] >= s_span_count || w[2] > w[3]) continue;
        s_ra_ring[s_ra_ring_n].F = (int)w[0]; s_ra_ring[s_ra_ring_n].R = (int)w[1];
        s_ra_ring[s_ra_ring_n].c0 = (int)w[2]; s_ra_ring[s_ra_ring_n].c1 = (int)w[3];
        s_ra_ring_n++;
    }
    for (i = 0; i < na; i++, p += 12) {
        memcpy(w, blob + p, 12u);
        if ((int)w[0] < 0 || (int)w[0] >= s_span_count || (int)w[2] < 0 || (int)w[2] >= s_span_count) continue;
        s_ra_arm[s_ra_arm_n].span = (int)w[0]; s_ra_arm[s_ra_arm_n].left = (int)(w[1] != 0); s_ra_arm[s_ra_arm_n].prog = (int)w[2];
        s_ra_arm_n++;
    }
    TD5_LOG_I(LOG_TAG, "roundabouts: %d rings, %d arms read from the strip trailer", s_ra_ring_n, s_ra_arm_n);
    return p;
}
int td5_track_ra_ring_count(void) { return s_ra_ring_n; }
/* [round F FD feature 3] SHORTCUTS (auto track): u32 'SCUT' (0x54554353), u32 n, then per shortcut u32 F, R, c0, c1:
 * the fork span, the rejoin span and the corridor's spans. Read by the AI's fork roll (TD5RE_AI_SHORTCUT). Absent = none. */
static int s_sc_F[16], s_sc_R[16], s_sc_c0[16], s_sc_c1[16], s_sc_n = 0;
static size_t sc_parse(const uint8_t *blob, size_t size, size_t pos)
{
    uint32_t magic, n, i, w[4];
    s_sc_n = 0;
    if (!blob || pos + 8 > size) return pos;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x54554353u) return pos;
    memcpy(&n, blob + pos + 4, 4);
    if (n == 0 || n > 16u || pos + 8 + (size_t)n * 16u > size) return pos;
    for (i = 0; i < n; i++) {
        memcpy(w, blob + pos + 8 + (size_t)i * 16u, 16u);
        if ((int)w[0] < 0 || (int)w[1] >= s_span_count || (int)w[3] >= s_span_count || w[2] > w[3]) continue;
        s_sc_F[s_sc_n] = (int)w[0]; s_sc_R[s_sc_n] = (int)w[1]; s_sc_c0[s_sc_n] = (int)w[2]; s_sc_c1[s_sc_n] = (int)w[3];
        s_sc_n++;
    }
    TD5_LOG_I(LOG_TAG, "shortcuts: %d read from the strip trailer", s_sc_n);
    return pos + 8 + (size_t)n * 16u;
}
/* 1 when `span` is the fork span (F) or the rejoin span (R) of a shortcut, 2 when it is one of its corridor spans. */
int td5_track_span_shortcut(int span)
{
    int i;
    for (i = 0; i < s_sc_n; i++) {
        if (span == s_sc_F[i] || span == s_sc_R[i]) return 1;
        if (span >= s_sc_c0[i] && span <= s_sc_c1[i]) return 2;
    }
    return 0;
}
int td5_track_shortcut_count(void) { return s_sc_n; }
int td5_track_shortcut_get(int i, int *F, int *R, int *c0, int *c1)
{
    if (i < 0 || i >= s_sc_n) return 0;
    if (F) *F = s_sc_F[i];
    if (R) *R = s_sc_R[i];
    if (c0) *c0 = s_sc_c0[i];
    if (c1) *c1 = s_sc_c1[i];
    return 1;
}
/* [round F FD feature 5] DIVIDED stretches (auto track): u32 'LDIR' (0x5249444C), u32 n, then per run u32 lo, hi, dir:
 * the race carriageway's main spans (dir 0: every lane runs forward) and the oncoming carriageway's corridor spans
 * (dir 1: every lane runs oncoming), and the full-width road on each side of a stretch (dir 2 + n: sub-lanes 0..n-1
 * oncoming, the rest forward). Read by the traffic. Absent = none. */
static int s_ld_lo[32], s_ld_hi[32], s_ld_dir[32], s_ld_n = 0;
static size_t ld_parse(const uint8_t *blob, size_t size, size_t pos)
{
    uint32_t magic, n, i, w[3];
    s_ld_n = 0;
    if (!blob || pos + 8 > size) return pos;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x5249444Cu) return pos;
    memcpy(&n, blob + pos + 4, 4);
    if (n == 0 || n > 32u || pos + 8 + (size_t)n * 12u > size) return pos;
    for (i = 0; i < n; i++) {
        memcpy(w, blob + pos + 8 + (size_t)i * 12u, 12u);
        if ((int)w[0] < 0 || w[1] < w[0] || (int)w[1] >= s_span_count || w[2] > 9u) continue;
        s_ld_lo[s_ld_n] = (int)w[0]; s_ld_hi[s_ld_n] = (int)w[1]; s_ld_dir[s_ld_n] = (int)w[2]; s_ld_n++;
    }
    TD5_LOG_I(LOG_TAG, "divided stretches: %d direction run(s) read from the strip trailer", s_ld_n);
    return pos + 8 + (size_t)n * 12u;
}
int td5_track_span_lane_dir(int span)
{
    int i;
    for (i = 0; i < s_ld_n; i++)
        if (s_ld_dir[i] <= 1 && span >= s_ld_lo[i] && span <= s_ld_hi[i]) return s_ld_dir[i];
    return -1;
}
/* [round F FD feature 5] span lies on the full-width road just past a divided stretch's rejoin (its 4th 'LDIR' run:
 * the writer emits race, corridor, before-mouth, after-rejoin per stretch): the stretch's corridor c0..c1, its mouth
 * span F and its oncoming lane count. 0 when not. */
int td5_track_div_after_rejoin(int span, int *c0, int *c1, int *F, int *n_on)
{
    int i;
    for (i = 3; i < s_ld_n; i += 4) {
        if (s_ld_dir[i] < 2 || span < s_ld_lo[i] || span > s_ld_hi[i]) continue;
        if (s_ld_dir[i - 2] != 1 || s_ld_dir[i - 3] != 0) return 0;
        if (c0) *c0 = s_ld_lo[i - 2];
        if (c1) *c1 = s_ld_hi[i - 2];
        if (F) *F = s_ld_lo[i - 3] - 1;
        if (n_on) *n_on = s_ld_dir[i] - 2;
        return 1;
    }
    return 0;
}
int td5_track_span_lane_split(int span)
{
    int i;
    for (i = 0; i < s_ld_n; i++)
        if (s_ld_dir[i] >= 2 && span >= s_ld_lo[i] && span <= s_ld_hi[i]) return s_ld_dir[i] - 2;
    return -1;
}
int td5_track_span_all_forward(int span) { return td5_track_span_lane_dir(span) == 0; }
int td5_track_ra_ring(int i, int *F, int *R, int *c0, int *c1)
{
    if (i < 0 || i >= s_ra_ring_n) return 0;
    if (F) *F = s_ra_ring[i].F;
    if (R) *R = s_ra_ring[i].R;
    if (c0) *c0 = s_ra_ring[i].c0;
    if (c1) *c1 = s_ra_ring[i].c1;
    return 1;
}
int td5_track_ra_arm_count(void) { return s_ra_arm_n; }
int td5_track_ra_arm(int i, int *span, int *left, int *prog)
{
    if (i < 0 || i >= s_ra_arm_n) return 0;
    if (span) *span = s_ra_arm[i].span;
    if (left) *left = s_ra_arm[i].left;
    if (prog) *prog = s_ra_arm[i].prog;
    return 1;
}
static void corr_map_free(void);
static void corr_map_parse(const uint8_t *blob, size_t size, size_t vtx_end);
static int  corr_progress_delta(int span0, int span1);

/* [R1018 L] SIDE LINKS (BLOCK-LOOP FORKS). A fork leaves the road by splitting a
 * widened cross-section (type 8 at F, lanes(F) = lanes(F+1) + lanes(B0)): the corridor
 * starts BESIDE the road and diverges. A block loop leaves it SIDEWAYS, through a real
 * cross street: the corridor's first span stands against the road's right edge and its
 * axis is perpendicular to the road. Nothing in the 4-edge walker can step from a plain
 * road span onto a span on the other side of its rail, so the generator says where the
 * road is open in a TRAILER after the vertex table (before 'CMRP'):
 *   u32 'SLNK' (0x4B4E4C53), u32 nloops, then per loop 11 x u32
 *   D, A, c0, cN, a1_lo, a1_hi, a2_lo, a2_hi, side, c1_hi, cN_lo
 * D / A are the departure / arrival MAIN spans (the F / R of the jump record), c0 / cN the
 * corridor's first / last span, a1_lo..a1_hi the main spans whose right rail the corridor's
 * first spans c0..c1_hi lie against (the corridor starts as a slip lane flush with the road's
 * right edge and then arcs into the street), a2_lo..a2_hi the same for the last spans
 * cN_lo..cN (it arcs out of the street into a merge lane and ends flush with the edge).
 * side 0 = right of travel.
 * Two things read it, both only on the spans it names: (1) the walker, which before its
 * edge tests relocates a probe that has left the span it is on and lies inside the linked
 * span's lane quads (c0 <-> a1, cN <-> a2: a decision by CONTAINMENT, like geo_fork_decide,
 * so there is no sub-lane bookkeeping to get wrong); (2) the wall resolver, which stands
 * the rail down for a probe that is inside the span on the other side of it. A track
 * without the trailer has s_sl_n == 0 and takes no new branch anywhere.
 * [ROUND 1029 X] SHARED MOUTHS: a left and a right loop may open on the SAME main spans (the two
 * arms of one cross street). A main span then carries a second entry (s_sl_of2); the walker and
 * the wall resolver try both, the AI decides the pair as one three-way choice (td5_ai.c,
 * td5_track_loop_mate_dep). TD5RE_GEO_LOOP_SHARED_MOUTH=0: one entry per span (the later loop
 * overwrites, as before). */
typedef struct { int D, A, c0, cN, a1_lo, a1_hi, a2_lo, a2_hi, side, c1_hi, cN_lo, mate, fmate; } SideLoop;
static SideLoop *s_sl = NULL;
static int       s_sl_n = 0;
static int16_t  *s_sl_of = NULL;       /* per span: loop * 4 + role (0 a1, 1 c0, 2 a2, 3 cN), or -1 */
static int16_t  *s_sl_of2 = NULL;      /* [1029 X] a second entry on a main span shared by two loops' mouths, or -1 */
static int       s_sl_shared = -1;     /* [1029 X] TD5RE_GEO_LOOP_SHARED_MOUTH */
static int       s_sl_jumped = 0;      /* set by the walker when it relocated across a side link */
static int       s_sl_off = -1;        /* TD5RE_GEO_BLOCKLOOP_ENGINE=0 turns the engine side off */
static int       s_sl_jump_pct = 0;    /* TD5RE_AI_LOOP_JUMP_PCT: where in the opening the AI's path turns in (0 = first span) */
static void sl_free(void);
static size_t sl_parse(const uint8_t *blob, size_t size, size_t pos);
static int  sl_open(int span, int32_t px, int32_t pz);
static int  sl_lane_at(int span, int32_t px, int32_t pz, int32_t tol);
static int  sl_try_cross(int span, int32_t px, int32_t pz, int *new_span, int *new_sub);

/* [R1023 D] MEDIAN GAPS. A real fork's main half and its corridor are separate spans with a rail
 * each on the median side. Where the real map has a cross street through the median (round
 * 1015 A paved that flush and took the island away) the generator says so in a TRAILER in front
 * of 'SLNK' (the corridor map follows both):
 *   u32 'MGAP' (0x5041474D), u32 nruns, then per run 5 x u32
 *   main_lo, main_hi, corr_lo, corr_hi, side (0 = corridor on the right of travel, 1 = left)
 * The main spans main_lo..main_hi and the corridor spans corr_lo..corr_hi stand side by side with
 * only the (paved) median between them. Two things read it, only on the spans it names, exactly as
 * the side links do: the walker relocates a probe that has left its span and lies inside a lane
 * quad of the partner span (a decision by containment), and the wall resolver stands the rail down
 * for a probe that is inside the partner span or inside the paved gap between the two. A track
 * without the trailer has s_mg_n == 0 and takes no new branch anywhere. TD5RE_GEO_FORK_GAP_ENGINE=0
 * skips the bytes and ignores the runs. */
typedef struct { int m0, m1, c0, c1, side; } MedGap;
static MedGap  *s_mg = NULL;
static int      s_mg_n = 0;
static int16_t *s_mg_of = NULL;        /* per span: run * 2 + role (0 main half, 1 corridor), or -1 */
static int      s_mg_off = -1;
static void   mg_free(void);
static size_t mg_parse(const uint8_t *blob, size_t size, size_t pos);
static int    mg_open(int span, int32_t px, int32_t pz);
static int    mg_try_cross(int span, int32_t px, int32_t pz, int *new_span, int *new_sub);
static int    mg_point_in_gap(int32_t px, int32_t pz);
static int    mg_nose_enabled(void);                                          /* [R1030 E] */
static int    mg_nose_hit(int32_t px, int32_t pz, int32_t *pen, double *nx_out, double *nz_out);

/** Per-span median-divider lateral index (reverse-native forks): 0 = none, else
 *  the branch lane count = the lateral boundary that wall_contact walls off so a
 *  car cannot straddle the main/branch divide. Sized s_span_count, NULL otherwise. */
static int8_t          *s_fork_divider = NULL;
/* [TOPOLOGY-FIRST 2026-09-08] Per-span: 1 where a type-8 fork's corridor (or a
 * type-11 rejoin's) lies on the LEFT of travel. The type-8 decision in the
 * walker sends the HIGH sub-lane (right) into link_next [CONFIRMED @
 * 0x004440F0]; a left corridor inverts that, exactly as a mirrored reverse
 * native circuit does, so the same geometric decision path is taken. Decided
 * from the strip's own rows at load, native tracks only (shipped forks are
 * all on the right, so they resolve to 0 and keep the confirmed path). */
static int8_t          *s_fork_left = NULL;

static void fork_left_compute(void);
static int  s_corr_side_valid = 0;   /* [round F FD] td5_track_corridor_side cache, reset per load */

static inline int fork_is_left(int span_idx)
{
    return s_fork_left && span_idx >= 0 && span_idx < s_span_count && s_fork_left[span_idx];
}

/* [round I ID item 4] WHICH LANES OF A FORK SPAN LEAD INTO THE CORRIDOR is a fact of the strip, not of the race
 * direction. The original walker has one rule and no direction test [CONFIRMED @ 0x004440F0, UpdateActorTrackPosition:
 * type 8, sub-lane < lanes of span + 1 -> span + 1 with the sub-lane kept, else -> the forward link with
 * sub-lane += link lanes - fork lanes], and every reverse strip the game shipped is authored for it: in STRIPB.DAT
 * of Honolulu (level013), Sydney (014), Tokyo (015), Edinburgh (016), Blue Ridge (017) and Moscow (023) the
 * corridor's first span starts on the fork's HIGH row vertices at all 43 forks and 43 rejoins (verify/id_forkside.py:
 * Tokyo reverse 2155, 8 lanes, main span 2156 on row vertex 0, link 3455 on row vertex 4). Only the reverse strips
 * the PORT generated (gen_reverse_track.py, a lateral mirror: level027 Courmayeur, 028 Maui, 029 Newcastle, 037, 039)
 * have the corridor on the LOW vertices.
 * Before this the mirrored rule was keyed on "reverse race on a TD5 track" XOR fork_is_left, and fork_is_left is the
 * geometric "corridor on the low side" itself (fork_left_compute runs on every non-TD6 strip). So the two cancelled
 * the wrong way round: the six original reverse strips ran the MIRRORED arithmetic at every fork (race.log, Moscow
 * reverse: "jfwd_main[rev]: span=883 sl=1 br_lanes=4 -> span=884 sl_new=-3"; Tokyo reverse: a car in sub-lane 5 of
 * 6, the corridor's side, sent to the main span as sub-lane 2), and the five generated ones, for which it was
 * written, ran the original rule on forks whose corridor is on the low lanes.
 * Now the mirrored rule applies where the strip says so (fork_is_left), whatever the direction.
 * TD5RE_TRACK_FORK_SIDE_DATA: bit 0 = the original strips' forks (corridor high) take the original ARITHMETIC on a
 * reverse race (the geometric span decision stays, see fork_walk_mode) and the traffic / lane helpers see them as
 * the standard forks they are; bit 1 = the generated strips' forks (corridor low) take the mirrored rule on a
 * reverse race. 0 = the direction flag as before. Forward races, TD6 tracks and the auto track do not change either
 * way.
 * DEFAULT 2, set by the measurement (verify/id_fork_ab.py, 3 race seeds x traffic 0 / 3 per track, stall episodes
 * summed over the 6 races; docs/plans/ROUND_I_ID_branch_stalls.md):
 *   bit 1 ON : Newcastle reverse 76 -> 3 stalls and 19..31% less race time, Maui reverse 42 -> 10 and 9..22% less,
 *              Courmayeur reverse and track 18 reverse unchanged. Track 17 reverse gets WORSE (32 -> 96: the cars the
 *              walker now really puts on its corridor crawl there, with or without the branch frame), so it is on
 *              TD5RE_TRACK_FORK_SIDE_EXCLUDE (default "17r", the racing line's key format, "none" = no exclusion).
 *   bit 0 OFF: on the six original reverse strips neither the original rule alone (157 -> 191 stalls) nor the
 *              geometric decision with the strip's arithmetic (157 -> 183; Tokyo reverse 4.8% faster, 41 -> 45) beats
 *              the mirrored arithmetic they run today. The evidence says the arithmetic is wrong there; the AI's fork
 *              code downstream was tuned on it. Left behind the bit for the next attempt. */
static int s_fork_side_data = -1;
static int s_fork_side_excl[8], s_fork_side_nexcl = 0;   /* track_index * 2 + reverse */
static int fork_side_bits(void)
{
    int i;
    if (s_fork_side_data < 0) {
        const char *ex = getenv("TD5RE_TRACK_FORK_SIDE_EXCLUDE");
        s_fork_side_data = td5_env_int("TD5RE_TRACK_FORK_SIDE_DATA", 2, 0, 3);
        if (!ex || !*ex) ex = "17r";
        s_fork_side_nexcl = 0;
        if (strcmp(ex, "none") != 0) {
            const char *p = ex;
            while (*p && s_fork_side_nexcl < 8) {
                char *end = NULL;
                long t;
                while (*p == ',' || *p == ' ') p++;
                if (!*p) break;
                t = strtol(p, &end, 10);
                if (end == p) break;
                s_fork_side_excl[s_fork_side_nexcl++] = (int)t * 2 + (*end == 'r' ? 1 : 0);
                p = end; while (*p && *p != ',') p++;
            }
        }
        TD5_LOG_I(LOG_TAG, "fork side: TD5RE_TRACK_FORK_SIDE_DATA=%d (bit 0: original reverse strips take the original "
                  "lane arithmetic, bit 1: generated reverse strips take the mirrored rule; 0 = by race direction), "
                  "excluded tracks: %s", s_fork_side_data, ex);
    }
    for (i = 0; i < s_fork_side_nexcl; i++)
        if (s_fork_side_excl[i] == (int)g_td5.track_index * 2 + (g_td5.reverse_direction ? 1 : 0)) return 0;
    return s_fork_side_data;
}
static int fork_mirrored(int span_idx)
{
    const int left = fork_is_left(span_idx) ? 1 : 0;
    const int rev = (g_td5.reverse_direction && g_active_td6_level == 0) ? 1 : 0;
    if (rev && (fork_side_bits() & (left ? 2 : 1))) return left;
    return rev ^ left;
}
/* The walker's mode at a type-8 fork. *geo = 1: the span (main or corridor) is decided by which road the car is
 * physically on (geo_fork_decide; the sub-lane rule is the fallback), *low = 1: the corridor owns the LOW sub-lanes
 * (the mirrored arithmetic: a corridor car keeps its sub-lane, a main car's drops by the corridor's lanes), 0: the
 * HIGH ones (the original's arithmetic). *geo = 0: the original rule alone.
 * On a reverse race on a TD5 track the geometric decision was always on for an original strip's fork, and it stays
 * (measured, verify/id_fork_ab.py first cut: the original rule ALONE there, with no geometric decision, gave more
 * stalls on Honolulu and Edinburgh reverse: 29 -> 45 and 28 -> 39 over 6 races each); what bit 0 changes there is
 * the arithmetic after the decision, which was the mirror image of the strip. */
static void fork_walk_mode(int span_idx, int *geo, int *low)
{
    const int left = fork_is_left(span_idx) ? 1 : 0;
    const int rev = (g_td5.reverse_direction && g_active_td6_level == 0) ? 1 : 0;
    const int bits = rev ? fork_side_bits() : 0;
    if (!rev)      { *geo = left; *low = 1; }
    else if (left) { *geo = (bits & 2) ? 1 : 0; *low = 1; }
    else           { *geo = 1; *low = (bits & 1) ? 0 : 1; }
}

/* [round F FD item 1] CORRIDOR END of a LEFT corridor. A corridor's end spans step onto the full-width
 * road: type 10 (corridor end) -> link_next = the rejoin span R (type 11), type 9 (corridor start, driven
 * backward) -> link_prev = the fork span F (type 8). The original remap is sub_lane += dest_lanes -
 * cur_lanes [CONFIRMED @ 0x004440F0], which puts the corridor's lanes on the HIGH (right) lanes of the
 * wide span: right for a right corridor. A LEFT corridor owns the LOW lanes of F and R (the type-8 / 11
 * mirror rule below already says so), so its lane index carries over unchanged. Without this a car
 * leaving a left corridor was put main_lanes lanes to the right of where it physically is (round Y YE,
 * by reading; measured by the fd1-left-race row). `dest` is the wide span the step lands on. Shipped
 * tracks have no left forks, so this is always 0 there. TD5RE_TRACK_LEFT_CORR_END=0 = the old shift. */
static inline int corr_end_keeps_lane(int dest)
{
    return fork_is_left(dest) && td5_env_flag_on("TD5RE_TRACK_LEFT_CORR_END");
}

/** [task#15] TD6 per-lane SURFACE GRID (strip header[6]): 8 cells/row; a span's
 * surf byte (+0x01) selects the row, the wheel's lateral fraction>>5 the column,
 * giving a surface CLASS -> grip/drag (TD6.exe FUN_004465b0). NULL on native TD5. */
static const uint8_t   *s_td6_surface_grid = NULL;
static int              s_td6_surface_grid_rows = 0;

/** [task#14] TD6 breakable PROPS (level<N>.tcl). Invisible collision volumes on
 * the baked world geometry: a wheel within radius*16 world units takes an impulse
 * + (above an impact speed) debris + sound (TD6.exe FUN_00441070/FUN_0043e700).
 * Record = 16 bytes: type@0(0xFF term), radius@1, strip-seg u16@4, posX i32@8
 * (24.8), posZ i32@12. */
typedef struct { int32_t px, py, pz; int16_t span, angle; uint8_t radius, type, broken, model;
                 float ground_y; uint8_t ground_done;
                 /* [#20 pushable] mass (MOV byte 6); runtime slide state (24.8 world):
                  * vx/vz = velocity per tick, ox/oz = accumulated displacement from px/pz. */
                 uint8_t mass; int32_t vx, vz, ox, oz; } TD6Prop;
static TD6Prop          s_td6_props[1024];
static int              s_td6_prop_count = 0;
/* COL_00..07 bounding radii (world units) -> collision radius per furniture model
 * (the .mov model byte's low nibble). Matches PROPMESH.BIN. */
static const int s_td6_col_radius[8] = { 319, 478, 607, 558, 269, 207, 433, 283 };

/** Strip surface overrides (ApplyTrackStripAttributeOverrides 0x0042FB40): the
 * list picked for the NEXT strip load (td5_track_select_attribute_overrides,
 * consumed once by td5_track_load_strip) and what the last load did. */
static int              s_attr_ov_pending_list = 0;     /* 1..40, 0 = none */
static const char      *s_attr_ov_pending_why = NULL;   /* why none (string literal) */
static TD5_StripAttrOverrideReport s_attr_ov_report;
/* [round Z ZD item 1] forward STRIP.DAT for the reverse mirror (one-shot, NOT owned) */
static const uint8_t   *s_attr_ov_pending_mirror = NULL;
static size_t           s_attr_ov_pending_mirror_size = 0;
static void apply_attribute_overrides(int list, const char *why,
                                      const uint8_t *mirror_fwd, size_t mirror_fwd_size);

/** MODELS.DAT entries */
TD5_ModelsDatEntry s_models[MODELS_DAT_MAX_ENTRIES];
int              s_model_count = 0;
uint8_t         *s_models_blob = NULL;
size_t           s_models_blob_size = 0;
uint32_t        *s_models_entry_offsets = NULL;
uint32_t        *s_models_entry_sizes = NULL;
int              s_models_display_list_count = 0;
static int             *s_span_display_list_indices = NULL;

/** Display list table (parallel to span array, built during load) */
static TD5_SpanDisplayList **s_display_lists = NULL;
static TD5_SpanDisplayList  *s_fallback_display_list = NULL;
static int              s_display_lists_are_generated_meshes = 0;
static int              s_display_list_count = 0;

/** [x64 Stage 2] Runtime blocks for the blob-resident MODELS.DAT display
 *  lists, one per entry, parallel to s_models_entry_offsets. Built ONCE after
 *  relocation (see td5_track_build_models_runtime_lists) so each entry keeps a
 *  stable address -- the render walk dedups blocks by pointer identity. */
static TD5_SpanDisplayList *s_models_dl = NULL;
static TD5_MeshHeader     **s_models_dl_meshes = NULL;   /* one flat backing array */
static int                  s_models_dl_count = 0;

/** Route tables (LEFT.TRK / RIGHT.TRK) -- byte arrays, 3 bytes per span */
static uint8_t         *s_route_left = NULL;
static size_t           s_route_left_size = 0;
static uint8_t         *s_route_right = NULL;
static size_t           s_route_right_size = 0;

/** Traffic bus (TRAFFIC.BUS) FIFO queue */
static TD5_TrafficBusEntry *s_traffic_bus = NULL;
static int              s_traffic_bus_count = 0;
static int              s_traffic_cursor = 0;

/** Race order array: sorted slot indices by position (6 bytes) */
static uint8_t          s_race_order[TD5_MAX_RACER_SLOTS];

/** Strip metadata (per-strip type flags) */
static int              s_strip_metadata[4];

/**
 * Fallback display-list pages use the first track texture slot.
 * td5_asset_load_track_textures() populates page 0 from TEXTURES.DAT
 * and the extracted tex_000.png assets, so the placeholder geometry can
 * sample a normal track page instead of a debug-only slot.
 */
#define TRACK_FALLBACK_TEXTURE_PAGE 0

/* [x64 Stage 2] The first member IS the display-list block, so a
 * TD5_FallbackDisplayList* and its TD5_SpanDisplayList* are interchangeable --
 * which is what lets this be handed out by the getters. It must stay first.
 * Previously the first two words were a hand-rolled {count, truncated ptr}
 * block; this is the same thing with a real pointer and a name. */
typedef struct TD5_FallbackDisplayList {
    TD5_SpanDisplayList dl;
    TD5_MeshHeader     *mesh_slot;   /* dl.meshes points at this one-entry array */
    TD5_MeshHeader      mesh;
    TD5_PrimitiveCmd    cmd;
    TD5_MeshVertex      verts[4];
    TD5_VertexNormal    norms[4];
} TD5_FallbackDisplayList;
_Static_assert(offsetof(TD5_FallbackDisplayList, dl) == 0,
               "the block must be the first member -- the getters hand out "
               "the struct pointer as a TD5_SpanDisplayList *");

/* TD5_TrackRawMeshHeader now in td5_track_internal.h */

static void free_models_runtime_lists(void);
static void free_models_mesh_table(void);
static void scenery_stream_reset(void);

void free_models_dat_runtime(void)
{
    /* Must precede the frees: it drops the streaming watermark, and a reader
     * that still saw s_scn_reserved set would keep trusting a published
     * entry whose blob is about to go away. */
    scenery_stream_reset();

    /* Runtime mesh headers point INTO the blob (their command/vertex streams
     * still live there), so they must die with it. */
    free_models_mesh_table();
    /* [x64 Stage 2] The runtime blocks point INTO the blob, so they must die
     * with it -- otherwise the getters hand out dangling meshes on the next
     * level load. */
    free_models_runtime_lists();

    if (s_models_blob) {
        free(s_models_blob);
        s_models_blob = NULL;
    }
    s_models_blob_size = 0;

    if (s_models_entry_offsets) {
        free(s_models_entry_offsets);
        s_models_entry_offsets = NULL;
    }
    if (s_models_entry_sizes) {
        free(s_models_entry_sizes);
        s_models_entry_sizes = NULL;
    }
    if (s_span_display_list_indices) {
        free(s_span_display_list_indices);
        s_span_display_list_indices = NULL;
    }

    s_models_display_list_count = 0;
    s_model_count = 0;
    memset(s_models, 0, sizeof(s_models));
}

/* [x64 Stage 2] Runtime blocks for the blob-resident MODELS.DAT entries.
 *
 * Built in ONE pass after relocation, reading the blob's now-final uint32_t
 * slots. Building here rather than inside the relocation loop is deliberate:
 * the post-relocation validation sweep in td5_track_parser.c still zeroes bad
 * slots afterwards, so an earlier build would capture meshes the renderer
 * would then have rejected -- and the two views would disagree.
 *
 * One flat backing array holds every entry's pointers, so this is two
 * allocations total rather than two per entry, and each block's address is
 * stable for the level's lifetime (required: blocks are deduped by pointer). */
/* [x64 Stage 3] RUNTIME MESH TABLE.
 *
 * MODELS.DAT mesh records used to be cast in place out of the blob and rebased
 * THERE -- the runtime object and the file bytes were the same memory. That
 * only works while sizeof(TD5_MeshHeader) equals the 0x38 on-disk record, i.e.
 * only on i686. On x86_64 the struct is 0x48 and `commands` sits at +0x30, so
 * an in-place rebase would write 8 bytes over the NEXT record's data and read
 * back garbage -- silently, with no diagnostic.
 *
 * So each distinct blob mesh is now COPIED once into a runtime header here, and
 * the blob keeps its file bytes untouched. Conversion mirrors the same
 * three-region shape used by the cup-save field map: the first 0x2C bytes are
 * identical in both layouts and copy straight across; the three link words are
 * read from the raw record and rebased into real pointers; runtime_flags is
 * cleared (the on-disk field was `reserved_28`).
 *
 * DEDUPLICATED BY SOURCE OFFSET, which is load-bearing: several display-list
 * slots legitimately reference the same mesh, and a lot of code compares mesh
 * POINTERS for identity (s_drag_gantry_mesh, DamageSlot.mesh, the render
 * dedup). Allocating per-slot would silently break all of them.
 */
/* STORED IN CHUNKS, NOT ONE REALLOC'D ARRAY. Two reasons, and the first is a
 * latent bug fix rather than a refactor:
 *
 *  1. s_models_dl_meshes[] stores &s_models_mesh[i] (see the runtime display
 *     lists below). A realloc of a flat array MOVES every element, dangling
 *     every pointer already published to the renderer. Today that is survived
 *     only because the whole table is built before anything reads it; it makes
 *     incremental publication (streaming scenery while driving) impossible.
 *     Chunks never move an existing element, so a published pointer stays
 *     valid however much the table grows.
 *  2. No capacity guess is needed. A flat pre-allocation would have to be
 *     sized from blob_size / TD5_MESH_DISK_SIZE, which is ~209k records for a
 *     12 MB blob against the ~2000 a real track actually uses.
 *
 * Lookup is a hash rather than the former linear scan over every record: that
 * scan made table construction O(n^2), and any incremental use would pay an
 * O(n) probe per slot resolution.
 *
 * DEDUPLICATED BY SOURCE OFFSET exactly as before -- see the note above on why
 * pointer identity is load-bearing. */
#define TD5_MESH_CHUNK_SHIFT 8
#define TD5_MESH_CHUNK       (1 << TD5_MESH_CHUNK_SHIFT)
#define TD5_MESH_CHUNK_MASK  (TD5_MESH_CHUNK - 1)

static TD5_MeshHeader **s_mesh_chunks = NULL;     /* elements never move      */
static int             s_mesh_chunk_count = 0;
static uint32_t       *s_models_mesh_src = NULL;  /* blob offset each came from */
static int             s_models_mesh_count = 0;
static int             s_models_mesh_cap = 0;
/* Open addressed blob_off -> index+1. 0 means empty, so index 0 is storable. */
static int            *s_mesh_hash = NULL;
static unsigned        s_mesh_hash_mask = 0;

static TD5_MeshHeader *mesh_slot(int i)
{
    return &s_mesh_chunks[i >> TD5_MESH_CHUNK_SHIFT][i & TD5_MESH_CHUNK_MASK];
}

static void free_models_mesh_table(void)
{
    int c;
    for (c = 0; c < s_mesh_chunk_count; c++) free(s_mesh_chunks[c]);
    free(s_mesh_chunks);
    s_mesh_chunks = NULL;
    s_mesh_chunk_count = 0;
    free(s_models_mesh_src);
    s_models_mesh_src = NULL;
    free(s_mesh_hash);
    s_mesh_hash = NULL;
    s_mesh_hash_mask = 0;
    s_models_mesh_count = 0;
    s_models_mesh_cap = 0;
}

/* Index for blob_off, or -1. Terminates because the table is kept below a 0.7
 * load factor, so there is always an empty slot to stop on. */
static int mesh_hash_find(uint32_t blob_off)
{
    unsigned h;
    if (!s_mesh_hash) return -1;
    h = (unsigned)(blob_off * 2654435761u) & s_mesh_hash_mask;
    for (;;) {
        const int slot = s_mesh_hash[h];
        if (slot == 0) return -1;
        if (s_models_mesh_src[slot - 1] == blob_off) return slot - 1;
        h = (h + 1u) & s_mesh_hash_mask;
    }
}

static void mesh_hash_put(uint32_t blob_off, int idx)
{
    unsigned h = (unsigned)(blob_off * 2654435761u) & s_mesh_hash_mask;
    while (s_mesh_hash[h] != 0) h = (h + 1u) & s_mesh_hash_mask;
    s_mesh_hash[h] = idx + 1;
}

/* Grow (or create) the hash and reinsert. Safe to rehash at any time: it holds
 * INDICES, not pointers, so nothing the renderer sees is affected. */
static int mesh_hash_reserve(int want)
{
    unsigned cap = 256;
    int *tab, i;
    while ((int)(cap - (cap >> 2)) < want) cap <<= 1;   /* keep load < 0.75 */
    if (s_mesh_hash && cap == s_mesh_hash_mask + 1u) return 1;
    tab = (int *)calloc(cap, sizeof(*tab));
    if (!tab) return 0;
    free(s_mesh_hash);
    s_mesh_hash = tab;
    s_mesh_hash_mask = cap - 1u;
    for (i = 0; i < s_models_mesh_count; i++)
        mesh_hash_put(s_models_mesh_src[i], i);
    return 1;
}

/* Convert (or return the existing) runtime header for the mesh record at
 * blob_off. Returns NULL only on allocation failure. */
TD5_MeshHeader *td5_track_runtime_mesh_for(uint32_t blob_off)
{
    const uint8_t *rec;
    TD5_MeshHeader *dst;
    uint32_t cmd_off, vtx_off, nrm_off;
    int hit;

    if (!s_models_blob || blob_off == 0) return NULL;
    if ((size_t)blob_off + TD5_MESH_DISK_SIZE > s_models_blob_size) return NULL;

    hit = mesh_hash_find(blob_off);
    if (hit >= 0) return mesh_slot(hit);

    if (s_models_mesh_count == s_models_mesh_cap) {
        /* Append ONE chunk. Existing chunks are untouched, so every pointer
         * already handed out stays valid -- that is the whole point. */
        TD5_MeshHeader **nc = (TD5_MeshHeader **)realloc(s_mesh_chunks,
                                (size_t)(s_mesh_chunk_count + 1) * sizeof(*nc));
        TD5_MeshHeader *chunk;
        uint32_t *ns;
        if (!nc) return NULL;
        s_mesh_chunks = nc;
        chunk = (TD5_MeshHeader *)calloc(TD5_MESH_CHUNK, sizeof(*chunk));
        if (!chunk) return NULL;
        /* s_models_mesh_src may move freely: nothing holds a pointer into it. */
        ns = (uint32_t *)realloc(s_models_mesh_src,
                (size_t)(s_models_mesh_cap + TD5_MESH_CHUNK) * sizeof(*ns));
        if (!ns) { free(chunk); return NULL; }
        s_models_mesh_src = ns;
        s_mesh_chunks[s_mesh_chunk_count++] = chunk;
        s_models_mesh_cap += TD5_MESH_CHUNK;
    }
    if (!mesh_hash_reserve(s_models_mesh_count + 1)) return NULL;

    rec = s_models_blob + blob_off;
    dst = mesh_slot(s_models_mesh_count);

    /* Region 1: everything up to the link words is byte-identical on both
     * arches (render_type .. reserved_28/runtime_flags). */
    memcpy(dst, rec, TD5_MESH_DISK_OFF_COMMANDS);

    /* Region 2: the three links, rebased off the RECORD's own address, which is
     * what the on-disk offsets are relative to. */
    cmd_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_COMMANDS);
    vtx_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_VERTICES);
    nrm_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_NORMALS);
    dst->commands = cmd_off ? (TD5_PrimitiveCmd *)(void *)(rec + cmd_off) : NULL;
    dst->vertices = vtx_off ? (TD5_MeshVertex   *)(void *)(rec + vtx_off) : NULL;
    dst->normals  = nrm_off ? (TD5_VertexNormal *)(void *)(rec + nrm_off) : NULL;
    dst->runtime_flags = 0;   /* never inherit runtime bits from file data */

    s_models_mesh_src[s_models_mesh_count] = blob_off;
    mesh_hash_put(blob_off, s_models_mesh_count);
    s_models_mesh_count++;
    return dst;
}

int td5_track_runtime_mesh_count(void) { return s_models_mesh_count; }
TD5_MeshHeader *td5_track_runtime_mesh_at(int i)
{
    return (i >= 0 && i < s_models_mesh_count) ? mesh_slot(i) : NULL;
}

static void free_models_runtime_lists(void)
{
    free(s_models_dl);
    s_models_dl = NULL;
    free(s_models_dl_meshes);
    s_models_dl_meshes = NULL;
    s_models_dl_count = 0;
}

int td5_track_build_models_runtime_lists(void)
{
    size_t total_slots = 0;
    size_t cursor = 0;
    int dl;

    free_models_runtime_lists();

    if (!s_models_blob || !s_models_entry_offsets || s_models_display_list_count <= 0)
        return 0;

    /* Pass 1: total entry count, using the same validity rules the blob
     * readers use, so the runtime view matches the blob view exactly. */
    for (dl = 0; dl < s_models_display_list_count; dl++) {
        uint32_t sub_count;
        if (s_models_entry_offsets[dl] == 0) continue;
        sub_count = *(const uint32_t *)(const void *)
                        (s_models_blob + s_models_entry_offsets[dl]);
        if (sub_count == 0 || sub_count > 256) continue;
        total_slots += sub_count;
    }
    if (total_slots == 0)
        return 0;

    s_models_dl = (TD5_SpanDisplayList *)calloc(
        (size_t)s_models_display_list_count, sizeof(*s_models_dl));
    s_models_dl_meshes = (TD5_MeshHeader **)calloc(
        total_slots, sizeof(*s_models_dl_meshes));
    if (!s_models_dl || !s_models_dl_meshes) {
        free_models_runtime_lists();
        return 0;
    }
    s_models_dl_count = s_models_display_list_count;

    /* Pass 2: hand each block its slice of the backing array and resolve each
     * slot. [x64 Stage 3] The slot holds a blob OFFSET (its on-disk meaning),
     * and the pointer comes from the runtime mesh table -- so nothing is
     * truncated on either arch. It previously widened a truncated pointer word,
     * which only worked while pointers fit in 32 bits. */
    for (dl = 0; dl < s_models_display_list_count; dl++) {
        const uint8_t *block_base;
        uint32_t sub_count, j;

        if (s_models_entry_offsets[dl] == 0) continue;
        block_base = s_models_blob + s_models_entry_offsets[dl];
        sub_count = *(const uint32_t *)(const void *)block_base;
        if (sub_count == 0 || sub_count > 256) continue;

        s_models_dl[dl].count  = sub_count;
        s_models_dl[dl].meshes = s_models_dl_meshes + cursor;
        for (j = 0; j < sub_count; j++) {
            uint32_t rec_off = *(const uint32_t *)(const void *)
                                   (block_base + 4 + j * 4);
            s_models_dl_meshes[cursor + j] =
                rec_off ? td5_track_runtime_mesh_for(rec_off) : NULL;
        }
        cursor += sub_count;
    }

    /* Slots counts display-list REFERENCES, records counts DISTINCT meshes, so
     * records <= slots always. MEASURED: on both a generated track and a
     * shipped one the two are EQUAL (auto seed 20260901: 14864 / 14864), i.e.
     * 1:1 is the normal case here and sharing is the exception the dedup
     * exists to handle rather than the rule. So equality is NOT a fault
     * signal -- what would be is records EXCEEDING slots, or the figure moving
     * for a track whose geometry did not, either of which means dedup stopped
     * collapsing shared records and pointer identity (s_drag_gantry_mesh,
     * damage slots, the render dedup) has silently broken. */
    TD5_LOG_I("track",
              "runtime display lists: %d blocks, %u mesh slots, %d mesh records"
              " (chunks of %d)",
              s_models_dl_count, (unsigned)total_slots,
              td5_track_runtime_mesh_count(), TD5_MESH_CHUNK);
    return 1;
}

/* ===================== SECTION: streamed scenery ingest ====================
 * Accept MODELS.DAT display-list blocks ONE ENTRY AT A TIME, after the level
 * has already loaded and the race has already started.
 *
 * Why this exists: for a generated track, geometry (STRIP + route tables + sky)
 * costs ~300 ms while scenery costs ~20 s -- 99.4 percent of the build. The
 * simulation never reads scenery (no s_models_* reference exists in physics,
 * collision, AI, traffic, HUD or camera), so the race can start on the geometry
 * and have the decoration fill in behind the player.
 *
 * Three invariants make it safe to publish into a table the renderer is already
 * walking, and all three are properties of the ALLOCATION, not of locking:
 *
 *  1. NOTHING IS EVER REALLOCATED. The blob, the offset/size tables, the block
 *     table and the mesh-pointer backing array are all sized once here. Mesh
 *     headers hold raw pointers into the blob and td5_track_is_valid_mesh_ptr
 *     range-checks it every frame, so a moving blob is not survivable. (The
 *     runtime mesh table itself grows, but it grows in CHUNKS -- see the note
 *     above it -- so an existing record never moves either.)
 *  2. EACH ENTRY OWNS A FIXED SLICE of the mesh-pointer array,
 *     TD5_SCN_SLOTS_PER_ENTRY wide. The load-time builder packs slices back to
 *     back with a running cursor, which requires knowing every entry's slot
 *     count up front; streaming does not know them, and a fixed stride removes
 *     the question. The stride is the readers' own validity cap (a block with
 *     more than 256 sub-meshes is rejected everywhere), so it cannot truncate.
 *  3. `.count` IS WRITTEN LAST, behind a release fence. It is the only gate
 *     every reader applies (`count == 0` means "no geometry here"), so a
 *     non-zero count must imply the whole entry is resolved. Readers are job
 *     -pool workers on threaded panes, not just the main thread.
 *
 * ENTRIES ARRIVE IN ASCENDING ORDER. The generator has no choice about this
 * (flora acceptance at entry N depends on N+/-1), and it is worth relying on:
 * the unpublished set is then always a contiguous SUFFIX, which is what lets
 * the renderer paint the fallback ribbon over exactly the undecorated tail. */

/* The readers' own cap: every block validator rejects sub_count > 256. */
enum { TD5_SCN_SLOTS_PER_ENTRY = 256 };
/* One display-list entry covers four spans -- this is the `span >> 2` the
 * render walk and td5_track_get_display_list both use, named. */
enum { TD5_SCN_SPANS_PER_ENTRY = 4 };

#if defined(__GNUC__)
/* Release: everything written above it is visible before what follows. */
#  define TD5_SCN_PUBLISH_FENCE() __atomic_thread_fence(__ATOMIC_RELEASE)
/* Its reader-side pair, applied to the `.count` gate. On x86_64 this is a
 * plain load; what it actually buys is stopping the COMPILER hoisting a
 * dependent `.meshes` read above the gate. */
#  define TD5_SCN_ACQUIRE(p)      __atomic_load_n((p), __ATOMIC_ACQUIRE)
#else
#  define TD5_SCN_PUBLISH_FENCE() do { } while (0)
#  define TD5_SCN_ACQUIRE(p)      (*(p))
#endif

static size_t s_scn_cursor;     /* next free blob offset                    */
static int    s_scn_reserved;   /* entries reserved; 0 = not streaming      */
static int    s_scn_ready;      /* entries SETTLED (published or rejected)  */
static int    s_scn_geom;       /* of those, how many carried geometry      */
static int    s_scn_overflow;   /* blob ran out; logged once                */
/* [ROUND 1030 E] per-entry SETTLED flags, so entries may arrive out of index
 * order (fork corridors built beside the main road they run along). s_scn_ready
 * stays the CONTIGUOUS watermark (first unsettled entry), which is all the
 * countdown hold and the camera tour need. Sized at reserve, never freed while a
 * reader could see s_scn_reserved != 0 (reset zeroes that first). */
static volatile uint8_t *s_scn_settled;
static int    s_scn_settled_cap;
static int    s_scn_ordered;    /* producer said: entries come out of order */

static void scenery_stream_reset(void)
{
    s_scn_cursor = 0;
    s_scn_reserved = 0;
    s_scn_ready = 0;
    s_scn_geom = 0;
    s_scn_overflow = 0;
    s_scn_ordered = 0;
}

int td5_track_scenery_reserve(int nentries, size_t blob_bytes)
{
    if (nentries <= 0 || blob_bytes < 64)
        return 0;

    free_models_dat_runtime();

    s_models_blob = (uint8_t *)calloc(blob_bytes, 1);
    s_models_entry_offsets = (uint32_t *)calloc((size_t)nentries, sizeof(uint32_t));
    s_models_entry_sizes   = (uint32_t *)calloc((size_t)nentries, sizeof(uint32_t));
    s_models_dl = (TD5_SpanDisplayList *)calloc((size_t)nentries,
                                                sizeof(*s_models_dl));
    s_models_dl_meshes = (TD5_MeshHeader **)calloc(
        (size_t)nentries * TD5_SCN_SLOTS_PER_ENTRY, sizeof(*s_models_dl_meshes));
    if (!s_models_blob || !s_models_entry_offsets || !s_models_entry_sizes ||
        !s_models_dl || !s_models_dl_meshes) {
        TD5_LOG_W("track", "streamed scenery: reserve failed (%d entries, "
                  "%zu B blob)", nentries, blob_bytes);
        free_models_dat_runtime();
        return 0;
    }

    s_models_blob_size = blob_bytes;
    s_models_dl_count = nentries;
    scenery_stream_reset();
    if (nentries > s_scn_settled_cap) {
        uint8_t *f = (uint8_t *)realloc((void *)s_scn_settled, (size_t)nentries);
        if (!f) {
            TD5_LOG_W("track", "streamed scenery: settled-flag table failed (%d entries)", nentries);
            free_models_dat_runtime();
            return 0;
        }
        s_scn_settled = f;
        s_scn_settled_cap = nentries;
    }
    memset((void *)s_scn_settled, 0, (size_t)nentries);
    /* Offset 0 is the universal "this entry has no block" marker, so no real
     * block may be placed there. */
    s_scn_cursor = TD5_SCN_SPANS_PER_ENTRY * 2;
    s_scn_reserved = nentries;
    /* Published at its FINAL value straight away: this is the table's SIZE,
     * not its fill level. An entry nobody has published yet reads back as
     * count == 0, which every reader already treats as "no geometry". */
    s_models_display_list_count = nentries;

    TD5_LOG_I("track", "streamed scenery: reserved %d entries, %zu B blob, "
              "%d mesh slots/entry", nentries, blob_bytes,
              TD5_SCN_SLOTS_PER_ENTRY);
    return 1;
}

/* Take one generated display-list block. The bytes are the generator's own
 * self-contained block image -- {u32 sub_count, u32 rec_off[sub_count], mesh
 * records} with rec_off relative to the BLOCK -- which is exactly what the
 * parser sees in a file, so the relocation below is the parser's, unchanged.
 *
 * Returns 1 if the entry ended up with geometry. A rejected block still counts
 * as SETTLED: "this entry has nothing" is a legitimate answer (the load path
 * leaves such entries zeroed too), and stalling the watermark on it would
 * strand the whole tail of the track. */
int td5_track_scenery_publish_entry(int e, const void *bytes, size_t len)
{
    uint8_t *blk;
    size_t off;
    uint32_t sub_count, j;
    TD5_MeshHeader **slots;
    int kept = 0;

    if (!s_scn_reserved || e < 0 || e >= s_scn_reserved)
        return 0;
    /* Ascending order is the generator's contract (see the section note). Out
     * of order would silently mis-report the watermark, so say so. */
    if (e != s_scn_ready && (!s_scn_ordered || s_scn_settled[e])) {
        static int s_warned;
        if (!s_warned++)
            TD5_LOG_W("track", "streamed scenery: entry %d published out of "
                      "order (expected %d) -- the undecorated-tail watermark "
                      "is no longer meaningful", e, s_scn_ready);
    }

    if (!bytes || len < 8u)
        goto settled;

    sub_count = *(const uint32_t *)bytes;
    if (sub_count == 0 || sub_count > TD5_SCN_SLOTS_PER_ENTRY)
        goto settled;
    if (len < 4u + (size_t)sub_count * 4u)
        goto settled;

    off = (s_scn_cursor + 3u) & ~(size_t)3u;
    if (off + len > s_models_blob_size) {
        /* WARN once, then keep going: the rest of the track simply stays
         * undecorated, which is visible but not fatal. Silence here would
         * read as "the generator stopped emitting". */
        if (!s_scn_overflow++)
            /* Report the RATE as well as the total: the reservation is set
             * per span in td5_tgstream_begin, so "needed at least N B/entry"
             * is the number that fixes it, not the raw byte count. */
            TD5_LOG_W("track", "streamed scenery: blob full at entry %d/%d "
                      "(%zu B reserved, %zu used, %zu B/entry so far, this "
                      "entry wanted %zu) -- the remaining spans stay "
                      "undecorated", e, s_scn_reserved, s_models_blob_size,
                      s_scn_cursor, s_scn_cursor / (size_t)(e > 0 ? e : 1),
                      len);
        goto settled;
    }

    blk = s_models_blob + off;
    memcpy(blk, bytes, len);
    s_scn_cursor = off + len;
    s_models_entry_offsets[e] = (uint32_t)off;
    s_models_entry_sizes[e]   = (uint32_t)len;

    slots = s_models_dl_meshes + (size_t)e * TD5_SCN_SLOTS_PER_ENTRY;
    for (j = 0; j < sub_count; j++) {
        uint32_t *slot = (uint32_t *)(void *)(blk + 4 + j * 4);
        uint32_t mesh_off = *slot, rec_off;
        const uint8_t *rec;
        TD5_MeshHeader *mesh;

        slots[j] = NULL;
        if (mesh_off == 0)
            continue;

        /* Normalise to a BLOB offset, block-relative first then blob-relative,
         * the same two-step the parser uses. */
        if (mesh_off < len && (size_t)mesh_off + TD5_MESH_DISK_SIZE <= len)
            rec_off = (uint32_t)(off + mesh_off);
        else if ((size_t)mesh_off + TD5_MESH_DISK_SIZE <= s_models_blob_size)
            rec_off = mesh_off;
        else { *slot = 0; continue; }
        *slot = rec_off;

        /* A wild commands/vertices link is the usual crash vector, so check
         * the link words before materialising the record. */
        rec = s_models_blob + rec_off;
        {
            const uintptr_t rec_abs  = (uintptr_t)rec;
            const uintptr_t blob_end = (uintptr_t)s_models_blob + s_models_blob_size;
            const uint32_t cmd_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_COMMANDS);
            const uint32_t vtx_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_VERTICES);
            if ((cmd_off && rec_abs + cmd_off >= blob_end) ||
                (vtx_off && rec_abs + vtx_off >= blob_end)) { *slot = 0; continue; }
        }

        mesh = td5_track_runtime_mesh_for(rec_off);
        if (!mesh ||
            mesh->command_count < 0 || mesh->command_count > 4096 ||
            mesh->total_vertex_count < 0 || mesh->total_vertex_count > 65536) {
            *slot = 0;
            continue;
        }
        slots[j] = mesh;
    }

    s_models_dl[e].meshes = slots;
    TD5_SCN_PUBLISH_FENCE();
    s_models_dl[e].count = sub_count;   /* LAST -- the readers' only gate */
    kept = 1;
    s_scn_geom++;

settled:
    TD5_SCN_PUBLISH_FENCE();
    s_scn_settled[e] = 1;
    /* contiguous watermark: in ascending order this is exactly the old `e + 1`;
     * out of order it sweeps over every entry that already arrived ahead of it */
    while (s_scn_ready < s_scn_reserved && s_scn_settled[s_scn_ready])
        s_scn_ready++;
    return kept;
}

void td5_track_scenery_set_ordered(int on)
{
    s_scn_ordered = on ? 1 : 0;
}

/* [ROUND 1030 E] Replace an entry that is already on screen (a corridor the
 * worker previewed early) with its final bytes. Same relocation as publish. Safe
 * against the readers because nothing is ever freed: the old block stays in the
 * blob and its runtime mesh records stay valid, so a reader that raced the swap
 * draws, for at most one frame, a mix of old and new meshes -- never a dangling
 * one. The count moves in the direction that keeps every slot below it valid:
 * grown after the new slots are written, shrunk before. */
int td5_track_scenery_republish_entry(int e, const void *bytes, size_t len)
{
    TD5_MeshHeader *tmp[TD5_SCN_SLOTS_PER_ENTRY];
    TD5_MeshHeader **slots;
    uint8_t *blk;
    size_t off;
    uint32_t sub_count, old_count, j;

    if (!s_scn_reserved || e < 0 || e >= s_scn_reserved || !s_scn_settled || !s_scn_settled[e])
        return 0;
    if (!bytes || len < 8u) return 0;
    sub_count = *(const uint32_t *)bytes;
    if (sub_count == 0 || sub_count > TD5_SCN_SLOTS_PER_ENTRY || len < 4u + (size_t)sub_count * 4u)
        return 0;
    off = (s_scn_cursor + 3u) & ~(size_t)3u;
    if (off + len > s_models_blob_size) return 0;

    blk = s_models_blob + off;
    memcpy(blk, bytes, len);
    s_scn_cursor = off + len;
    for (j = 0; j < sub_count; j++) {
        uint32_t *slot = (uint32_t *)(void *)(blk + 4 + j * 4);
        uint32_t mesh_off = *slot, rec_off;
        const uint8_t *rec;
        TD5_MeshHeader *mesh;
        tmp[j] = NULL;
        if (mesh_off == 0) continue;
        if (mesh_off < len && (size_t)mesh_off + TD5_MESH_DISK_SIZE <= len)
            rec_off = (uint32_t)(off + mesh_off);
        else if ((size_t)mesh_off + TD5_MESH_DISK_SIZE <= s_models_blob_size)
            rec_off = mesh_off;
        else { *slot = 0; continue; }
        *slot = rec_off;
        rec = s_models_blob + rec_off;
        {
            const uintptr_t rec_abs  = (uintptr_t)rec;
            const uintptr_t blob_end = (uintptr_t)s_models_blob + s_models_blob_size;
            const uint32_t cmd_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_COMMANDS);
            const uint32_t vtx_off = td5_mesh_disk_link(rec, TD5_MESH_DISK_OFF_VERTICES);
            if ((cmd_off && rec_abs + cmd_off >= blob_end) ||
                (vtx_off && rec_abs + vtx_off >= blob_end)) { *slot = 0; continue; }
        }
        mesh = td5_track_runtime_mesh_for(rec_off);
        if (!mesh || mesh->command_count < 0 || mesh->command_count > 4096 ||
            mesh->total_vertex_count < 0 || mesh->total_vertex_count > 65536) {
            *slot = 0;
            continue;
        }
        tmp[j] = mesh;
    }
    slots = s_models_dl_meshes + (size_t)e * TD5_SCN_SLOTS_PER_ENTRY;
    old_count = s_models_dl[e].count;
    if (sub_count < old_count) {
        s_models_dl[e].count = sub_count;
        TD5_SCN_PUBLISH_FENCE();
    }
    for (j = 0; j < sub_count; j++) slots[j] = tmp[j];
    s_models_entry_offsets[e] = (uint32_t)off;
    s_models_entry_sizes[e]   = (uint32_t)len;
    s_models_dl[e].meshes = slots;
    TD5_SCN_PUBLISH_FENCE();
    s_models_dl[e].count = sub_count;
    if (!old_count) s_scn_geom++;
    return 1;
}

/* 1 when `span`'s entry has been published (with or without geometry) while a
 * stream is in flight. 0 when not streaming, so the ribbon's old min_span rule
 * is all that applies to every other track. */
int td5_track_scenery_span_settled(int span)
{
    int e;
    if (!s_scn_reserved || span < 0 || !s_scn_settled) return 0;
    e = span / TD5_SCN_SPANS_PER_ENTRY;
    if (e >= s_scn_reserved) return 0;
    return s_scn_settled[e] != 0;
}

int td5_track_scenery_ready_entries(void)
{
    return s_scn_reserved ? s_scn_ready : 0;
}

int td5_track_scenery_streaming(void)
{
    return s_scn_reserved != 0;
}

/* First span whose scenery has not arrived, or -1 when there is nothing
 * outstanding (not streaming, or already complete). The renderer paints the
 * fallback ribbon from here on: the global "no mesh table" ribbon gate is
 * false the moment the table is reserved, so without this the undecorated
 * tail would render as VOID -- sky and nothing. */
int td5_track_scenery_undecorated_from_span(void)
{
    if (!s_scn_reserved || s_scn_ready >= s_scn_reserved)
        return -1;
    return s_scn_ready * TD5_SCN_SPANS_PER_ENTRY;
}

void td5_track_scenery_stream_done(void)
{
    if (!s_scn_reserved)
        return;
    TD5_LOG_I("track", "streamed scenery: %d/%d entries settled, %d with "
              "geometry, %zu/%zu B blob used, %d mesh records",
              s_scn_ready, s_scn_reserved, s_scn_geom, s_scn_cursor,
              s_models_blob_size, td5_track_runtime_mesh_count());
    /* The span -> display-list mapping is rebuilt once here rather than
     * incrementally. It is safe to leave until the end because nothing reads
     * it during the drive: the render walk resolves an entry ARITHMETICALLY
     * (span >> 2) and gates on the entry's own count, and the table's only
     * reader is td5_track_get_span_display_list_index, which no caller in the
     * tree uses. */
    if (s_span_count > 0)
        rebuild_span_display_list_mapping();
}

static void free_display_lists(void)
{
    if (s_display_lists) {
        if (s_display_lists_are_generated_meshes) {
            for (int i = 0; i < s_display_list_count; i++) {
                free(s_display_lists[i]);
            }
        }
        free(s_display_lists);
        s_display_lists = NULL;
    }
    s_display_lists_are_generated_meshes = 0;
    s_display_list_count = 0;

    if (s_fallback_display_list) {
        free(s_fallback_display_list);
        s_fallback_display_list = NULL;
    }
}

static int build_placeholder_display_lists(void)
{
    TD5_FallbackDisplayList *fallback;
    int list_count = (s_span_count > 0) ? s_span_count : 1;

    if (s_fallback_display_list && s_display_lists)
        return 1;

    free_display_lists();

    fallback = (TD5_FallbackDisplayList *)calloc(1, sizeof(*fallback));
    if (!fallback)
        return 0;

    fallback->mesh_slot   = &fallback->mesh;
    fallback->dl.count    = 1;
    fallback->dl.meshes   = &fallback->mesh_slot;
    fallback->mesh.render_type = 0;
    fallback->mesh.texture_page_id = TRACK_FALLBACK_TEXTURE_PAGE;
    fallback->mesh.command_count = 1;
    fallback->mesh.total_vertex_count = 4;
    fallback->mesh.bounding_radius = 1000000.0f;
    fallback->mesh.bounding_center_x = 0.0f;
    fallback->mesh.bounding_center_y = 0.0f;
    fallback->mesh.bounding_center_z = 4096.0f;
    fallback->mesh.origin_x = 0.0f;
    fallback->mesh.origin_y = 0.0f;
    fallback->mesh.origin_z = 0.0f;
    /* Built directly in runtime form -- this mesh never goes through the
     * disk->runtime rebase, so it holds real pointers from the start. */
    fallback->mesh.commands = &fallback->cmd;
    fallback->mesh.vertices = &fallback->verts[0];
    fallback->mesh.normals  = &fallback->norms[0];
    fallback->mesh.runtime_flags = 0;   /* normals are authored here, not derived */

    fallback->cmd.dispatch_type = 3;
    fallback->cmd.texture_page_id = TRACK_FALLBACK_TEXTURE_PAGE;
    fallback->cmd.quad_count = 1;
    fallback->cmd.vertex_data_ptr = 0;

    fallback->verts[0].pos_x = -96.0f;  fallback->verts[0].pos_y = 12.0f; fallback->verts[0].pos_z = 256.0f;
    fallback->verts[1].pos_x =  96.0f;  fallback->verts[1].pos_y = 12.0f; fallback->verts[1].pos_z = 256.0f;
    fallback->verts[2].pos_x = 160.0f;  fallback->verts[2].pos_y = 12.0f; fallback->verts[2].pos_z = 960.0f;
    fallback->verts[3].pos_x = -160.0f; fallback->verts[3].pos_y = 12.0f; fallback->verts[3].pos_z = 960.0f;

    fallback->verts[0].tex_u = 0.0f; fallback->verts[0].tex_v = 0.0f;
    fallback->verts[1].tex_u = 1.0f; fallback->verts[1].tex_v = 0.0f;
    fallback->verts[2].tex_u = 1.0f; fallback->verts[2].tex_v = 1.0f;
    fallback->verts[3].tex_u = 0.0f; fallback->verts[3].tex_v = 1.0f;

    for (int i = 0; i < 4; i++) {
        fallback->verts[i].view_x = 0.0f;
        fallback->verts[i].view_y = 0.0f;
        fallback->verts[i].view_z = 0.0f;
        fallback->verts[i].lighting = (i < 2) ? 0xE0u : 0xA0u;
        fallback->verts[i].proj_u = 0.0f;
        fallback->verts[i].proj_v = 0.0f;
        fallback->norms[i].nx = 0.0f;
        fallback->norms[i].ny = 1.0f;
        fallback->norms[i].nz = 0.0f;
        fallback->norms[i].visible_flag = 1;
    }

    /* The block is the struct's first member, so this alias is exact -- see the
     * _Static_assert on TD5_FallbackDisplayList. free_display_lists() frees it
     * through this pointer, which is why the cast must stay a plain alias and
     * not a copy. */
    s_fallback_display_list = &fallback->dl;
    s_display_lists = (TD5_SpanDisplayList **)calloc((size_t)list_count,
                                                     sizeof(*s_display_lists));
    if (!s_display_lists) {
        free(s_fallback_display_list);
        s_fallback_display_list = NULL;
        return 0;
    }

    for (int i = 0; i < list_count; i++) {
        s_display_lists[i] = s_fallback_display_list;
    }

    s_display_list_count = list_count;

    return 1;
}

/* ========================================================================
 * Internal Helpers: Vertex Access
 * ======================================================================== */

/** Get a vertex from the vertex table by index. */
static inline TD5_StripVertex *vertex_at(int index)
{
    /* [GEO FREE ROAM F2-A / F0b crash risk 4] no vertex table (strip unloaded, e.g. roam)
     * is NULL, so the many `if (!v)` guards on this helper are live instead of dead. There
     * is still no upper bound (the table length is not stored): callers keep passing
     * indices taken from a bounds-checked span. */
    return s_vertex_table ? &s_vertex_table[index] : NULL;
}

/** Get a span record by index. */
static inline TD5_StripSpan *span_at(int index)
{
    return &s_span_array[index];
}

static int get_models_display_list_entry(int index,
                                         const uint8_t **out_entry,
                                         uint32_t *out_size)
{
    if (!s_models_blob || !s_models_entry_offsets || !s_models_entry_sizes)
        return 0;
    if (index < 0 || index >= s_models_display_list_count)
        return 0;

    if (out_entry)
        *out_entry = s_models_blob + s_models_entry_offsets[index];
    if (out_size)
        *out_size = s_models_entry_sizes[index];
    return 1;
}

int get_display_list_first_mesh_header(int index,
                                              const TD5_TrackRawMeshHeader **out_mesh)
{
    const uint8_t *entry;
    uint32_t entry_size;
    uint32_t sub_mesh_count;
    uint32_t first_mesh_offset;

    if (!get_models_display_list_entry(index, &entry, &entry_size))
        return 0;
    if (entry_size < 8)
        return 0;

    sub_mesh_count = *(const uint32_t *)(const void *)entry;
    if (sub_mesh_count == 0)
        return 0;
    if (entry_size < 4u + sub_mesh_count * 4u)
        return 0;

    first_mesh_offset = *(const uint32_t *)(const void *)(entry + 4);
    if (first_mesh_offset >= entry_size)
        return 0;
    if (first_mesh_offset + sizeof(TD5_TrackRawMeshHeader) > entry_size)
        return 0;

    if (out_mesh)
        *out_mesh = (const TD5_TrackRawMeshHeader *)(const void *)(entry + first_mesh_offset);
    return 1;
}

static void get_quad_vertices(const TD5_StripSpan *sp, int sub_lane,
                               int *vl0, int *vl1, int *vr0, int *vr1);

/** Get sub-span lane count from packed byte. */
static inline int span_lane_count(const TD5_StripSpan *sp)
{
    /* pad_02[1] is at byte +0x03 = geometry_metadata. Low nibble = lane count. */
    uint8_t packed = ((const uint8_t *)sp)[3]; /* byte +0x03 */
    return packed & 0x0F;
}


#ifndef TD5RE_RELEASE
/* [roam F1-T6a] DEV: TD5RE_ROAM_MIRROR_TEST=1 -- "strip mirror" test of the table-parameterised height math.
 * For every type-1 span of the loaded strip: copy its two vertex rows into a PRIVATE table (different
 * indices, different array) with a re-based mirror span record, then at 9 in-quad points per lane (bilinear
 * 3x3 over the lane quad) plus 8 extrapolated points (4 near, 4 far: exercises the upward cap) require
 * td5_track_quad_height_v(private table) == td5_track_compute_contact_height_with_normal(real strip):
 * same height, same int16 normal, same capped bit. Result line to race.log: "ROAM_MIRROR spans= lanes= points= mismatches=". */
static void roam_mirror_test(void)
{
    static const float k_st[9][2] = {
        {0.15f,0.15f},{0.50f,0.15f},{0.85f,0.15f},{0.15f,0.50f},{0.50f,0.50f},
        {0.85f,0.50f},{0.15f,0.85f},{0.50f,0.85f},{0.85f,0.85f} };
    /* extrapolated points: near (+-0.5 of the quad) and far (+-25 quads, reaches the upward cap on a slope) */
    static const float k_out[8][2] = { {-0.5f,0.5f},{1.5f,0.5f},{0.5f,-0.5f},{0.5f,1.5f},
                                       {-25.0f,0.5f},{26.0f,0.5f},{0.5f,-25.0f},{0.5f,26.0f} };
    unsigned nspans = 0, nlanes = 0, npts = 0, bad = 0, skipped = 0, bad_logged = 0, capped_pts = 0;
    int q;
    if (!td5_env_flag_off("TD5RE_ROAM_MIRROR_TEST") || s_span_count <= 0 || !s_span_array || !s_vertex_table) return;
    for (q = 0; q < s_span_count; q++) {
        const TD5_StripSpan *sp = &s_span_array[q];
        TD5_StripSpan ms;
        TD5_StripVertex mv[64];
        int lc, l, a0, a1, b0, b1, i, ok;
        if (sp->span_type != 1) continue;
        lc = span_lane_count(sp);
        if (lc < 1 || lc > 31) { skipped++; continue; }
        td5_track_quad_vertices(sp, 0, &a0, &a1, &b0, &b1);
        for (i = 0; i <= lc; i++) { mv[i] = s_vertex_table[a0 + i]; mv[lc + 1 + i] = s_vertex_table[b0 + i]; }
        ms = *sp;
        ms.left_vertex_index = 0;
        ms.right_vertex_index = (uint16_t)(lc + 1);
        td5_track_quad_vertices(&ms, 0, &a0, &a1, &b0, &b1);
        if (a0 != 0 || b0 != lc + 1) { skipped++; continue; }   /* type-1 offsets must be 0 for the re-base */
        nspans++;
        for (l = 0; l < lc; l++) {
            int v0, v1, v2, v3, k;
            const TD5_StripVertex *A, *B, *C, *D;
            td5_track_quad_vertices(sp, l, &v0, &v1, &v2, &v3);
            A = &s_vertex_table[v0]; B = &s_vertex_table[v1]; C = &s_vertex_table[v2]; D = &s_vertex_table[v3];
            nlanes++;
            for (k = 0; k < 17; k++) {
                const float s = (k < 9) ? k_st[k][0] : k_out[k - 9][0];
                const float t = (k < 9) ? k_st[k][1] : k_out[k - 9][1];
                const float lx = (float)A->x + s * (float)(B->x - A->x), rx = (float)C->x + s * (float)(D->x - C->x);
                const float lz = (float)A->z + s * (float)(B->z - A->z), rz = (float)C->z + s * (float)(D->z - C->z);
                const int32_t wx = (int32_t)(((float)sp->origin_x + lx + t * (rx - lx)) * 256.0f);
                const int32_t wz = (int32_t)(((float)sp->origin_z + lz + t * (rz - lz)) * 256.0f);
                int16_t n_real[3] = {0,0,0}, n_mir[3] = {0,0,0};
                int c_real, c_mir = 0;
                int32_t h_real = td5_track_compute_contact_height_with_normal(q, l, wx, wz, n_real);
                int32_t h_mir;
                c_real = td5_track_last_contact_was_capped();
                h_mir = td5_track_quad_height_v(mv, &ms, l, wx, wz, n_mir, &c_mir);
                ok = (h_real == h_mir && c_real == c_mir && n_real[0] == n_mir[0] && n_real[1] == n_mir[1] && n_real[2] == n_mir[2]);
                npts++;
                if (c_real) capped_pts++;
                if (!ok) {
                    bad++;
                    if (bad_logged++ < 8)
                        TD5_LOG_W(LOG_TAG, "ROAM_MIRROR mismatch span=%d lane=%d k=%d h %d/%d cap %d/%d n (%d,%d,%d)/(%d,%d,%d)",
                                  q, l, k, h_real, h_mir, c_real, c_mir,
                                  n_real[0], n_real[1], n_real[2], n_mir[0], n_mir[1], n_mir[2]);
                }
            }
        }
    }
    TD5_LOG_I(LOG_TAG, "ROAM_MIRROR spans=%u lanes=%u points=%u capped_points=%u skipped=%u mismatches=%u",
              nspans, nlanes, npts, capped_pts, skipped, bad);
}

/* [ROUND 1019 V] DEV: TD5RE_WALKER_AUDIT=1 -- static consistency audit of every corridor span, by class (0 right corridor,
 * 1 LEFT corridor, 2 block loop): (a) lane indexing: the world centre of lane l of the span (td5_track_get_span_lane_world,
 * what the AI aims at and the HUD reads) lies inside the quad of lane l (sl_lane_at) for every lane; (b) recovery:
 * td5_track_get_recovery_pose(span, 6) puts the car inside the span it names. Summary + first failures to race.log. */
static void walker_audit_static(void)
{
    static const char *nm[3] = { "right", "LEFT", "loop" };
    unsigned n[3] = {0,0,0}, lane_bad[3] = {0,0,0}, rec_bad[3] = {0,0,0}, lanes_n[3] = {0,0,0};
    int8_t *cls;
    int q, j, ring = g_td5.track_span_ring_length;
    if (!td5_env_flag_off("TD5RE_WALKER_AUDIT") || s_span_count <= 0 || ring <= 0 || ring >= s_span_count) return;
    cls = (int8_t *)malloc((size_t)s_span_count);
    if (!cls) return;
    memset(cls, -1, (size_t)s_span_count);
    for (q = 0; q < ring; q++)
        if (s_span_array[q].span_type == 8) {
            const int b = (int)s_span_array[q].link_next, c = fork_is_left(q) ? 1 : 0;
            for (j = b; j >= 0 && j < s_span_count && j < b + 800; j++) {
                cls[j] = (int8_t)c;
                if (s_span_array[j].span_type == 10) break;
            }
        }
    for (q = ring; q < s_span_count; q++) if (td5_track_loop_of_corridor(q) >= 0) cls[q] = 2;
    for (q = ring; q < s_span_count; q++) {
        int lc, l, ts = 0, tsub = 0, rx = 0, ry = 0, rz = 0;
        const int c = cls[q];
        if (c < 0 || s_span_array[q].span_type == 9 || s_span_array[q].span_type == 10) continue;
        lc = span_lane_count(&s_span_array[q]);
        n[c]++;
        for (l = 0; l < lc; l++) {
            int x = 0, y = 0, z = 0;
            lanes_n[c]++;
            if (!td5_track_get_span_lane_world(q, l, &x, &y, &z) || sl_lane_at(q, FP_TRUNC(x), FP_TRUNC(z), 0) != l) {
                lane_bad[c]++;
                if (lane_bad[c] <= 4u)
                    TD5_LOG_I(LOG_TAG, "[WALKAUD] static: %s corridor span %d lane %d/%d: its world centre is not inside that lane's quad", nm[c], q, l, lc);
            }
        }
        if (td5_track_get_recovery_pose(q, 6, &ts, &tsub, &rx, &ry, &rz)) {
            if (sl_lane_at(ts, FP_TRUNC(rx), FP_TRUNC(rz), 0) < 0) {
                rec_bad[c]++;
                if (rec_bad[c] <= 4u)
                    TD5_LOG_I(LOG_TAG, "[WALKAUD] static: %s corridor span %d: the recovery pose (span %d lane %d) is not inside its span", nm[c], q, ts, tsub);
            }
        } else rec_bad[c]++;
    }
    for (q = 0; q < 3; q++)
        TD5_LOG_I(LOG_TAG, "[WALKAUD] static %s corridors: %u spans, %u lane centres (%u outside their lane), recovery poses (%u outside their span)",
                  nm[q], n[q], lanes_n[q], lane_bad[q], rec_bad[q]);
    free(cls);
}
#endif

/* [ROUND 1029 X] after fork_left_compute: pair each loop with a REAL fork (type 8, not a loop) whose span F lies within
 * TD5RE_AI_LOOP_FORK_PAIR spans of the loop's departure mouth, corridor on the other side (td5_track_loop_fork_mate).
 * 0 = no pairs (the two decisions stay separate, as before). Also off with TD5RE_GEO_LOOP_SHARED_MOUTH=0. The close
 * case is a mouth inside the fork's ramp (generator knob TD5RE_GEO_LOOP_FORK_RAMP); a round-1022 N2 loop whose mouth
 * stands in a fork's core within the pad pairs too (its two decisions are just as close). */
static void sl_pair_forks(void)
{
    int i, s;
    const int pad = td5_env_int("TD5RE_AI_LOOP_FORK_PAIR", 12, 0, 40);
    const int ring = g_td5.track_span_ring_length;
    if (s_sl_n <= 0 || pad <= 0 || !s_sl_shared || !s_span_array || ring <= 0) return;
    for (i = 0; i < s_sl_n; i++) {
        SideLoop *L = &s_sl[i];
        int best = -1;
        if (L->mate >= 0) continue;                    /* a shared mouth already makes this a pair */
        for (s = L->a1_lo - pad; s <= L->a1_hi + pad; s++) {
            int q, isloop = 0;
            if (s < 0 || s >= ring || s_span_array[s].span_type != 8) continue;
            for (q = 0; q < s_sl_n; q++) if (s_sl[q].D == s) isloop = 1;
            if (isloop) continue;
            if ((fork_is_left(s) ? 1 : 0) == (L->side == 1 ? 1 : 0)) continue;   /* same side: not this case */
            if (best < 0 || abs(s - L->D) < abs(best - L->D)) best = s;
        }
        if (best >= 0 && td5_track_fork_loop_mate(best) < 0) {
            L->fmate = best;
            TD5_LOG_I(LOG_TAG, "side link: loop %d (D=%d, mouth %d..%d) paired with the real fork at F=%d (one three-way decision)",
                      i, L->D, L->a1_lo, L->a1_hi, best);
        }
    }
}

static void fork_left_compute(void)
{
    int i, ring;
    s_corr_side_valid = 0;   /* [round F FD] td5_track_corridor_side rebuilds on the next query */
    free(s_fork_left);
    s_fork_left = NULL;
    if (g_active_td6_level != 0 || s_span_count <= 0 || !s_span_array || !s_vertex_table) return;
    s_fork_left = (int8_t *)calloc((size_t)s_span_count, 1);
    if (!s_fork_left) return;
    ring = g_td5.track_span_ring_length;
    if (ring <= 0 || ring > s_span_count) ring = s_span_count;
    for (i = 0; i < ring; i++) {
        const int t = s_span_array[i].span_type;
        int mn, br;
        if (t == 8)       { mn = i + 1; br = (int)s_span_array[i].link_next; }
        else if (t == 11) { mn = i - 1; br = (int)s_span_array[i].link_prev; }
        else continue;
        if (s_sl_n > 0) {   /* [1019 V] a block loop's departure / arrival spans are not forks: the side link crosses, never the lane rule */
            int q, loop_span = 0;
            for (q = 0; q < s_sl_n; q++) if (s_sl[q].D == i || s_sl[q].A == i) loop_span = 1;
            if (loop_span) continue;
        }
        if (mn < 0 || mn >= s_span_count || br < 0 || br >= s_span_count) continue;
        {
            /* row centres of the main neighbour and the corridor end, and this
             * span's own left direction (left vertex minus right vertex) */
            const TD5_StripSpan *sp = &s_span_array[i], *sm = &s_span_array[mn], *sb = &s_span_array[br];
            const int lp = span_lane_count(sp), lm = span_lane_count(sm), lb = span_lane_count(sb);
            const TD5_StripVertex *pl = vertex_at((int)sp->left_vertex_index);
            const TD5_StripVertex *pr = vertex_at((int)sp->left_vertex_index + lp);
            const TD5_StripVertex *ml = vertex_at((int)sm->left_vertex_index);
            const TD5_StripVertex *mr = vertex_at((int)sm->left_vertex_index + lm);
            const TD5_StripVertex *bl = vertex_at((int)sb->left_vertex_index);
            const TD5_StripVertex *brr = vertex_at((int)sb->left_vertex_index + lb);
            const double nx = (double)pl->x - (double)pr->x, nz = (double)pl->z - (double)pr->z;
            const double mcx = sm->origin_x + 0.5 * ((double)ml->x + (double)mr->x);
            const double mcz = sm->origin_z + 0.5 * ((double)ml->z + (double)mr->z);
            const double bcx = sb->origin_x + 0.5 * ((double)bl->x + (double)brr->x);
            const double bcz = sb->origin_z + 0.5 * ((double)bl->z + (double)brr->z);
            const double d = (bcx - mcx) * nx + (bcz - mcz) * nz;
            if (d > 0.0) {
                s_fork_left[i] = 1;
                TD5_LOG_I(LOG_TAG, "fork span %d (type %d): corridor on the LEFT", i, t);
            }
        }
    }
}


/** Get height offset nibble from packed byte. */
static inline int span_height_offset(const TD5_StripSpan *sp)
{
    uint8_t packed = ((const uint8_t *)sp)[3];
    return (packed >> 4) & 0x0F;
}

/** Get lane bitmask byte at +0x02. */
static inline uint8_t span_lane_bitmask(const TD5_StripSpan *sp)
{
    return sp->pad_02[0]; /* +0x02 */
}

void td5_track_get_span_edges(int span_index,
                              int *left_x, int *left_z,
                              int *right_x, int *right_z)
{
    const TD5_StripSpan *sp;
    int lane_count, vl0, vl1, vr0, vr1;

    *left_x = *left_z = *right_x = *right_z = 0;
    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count) return;

    sp = &s_span_array[span_index];
    lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    /* Get leftmost and rightmost vertices */
    get_quad_vertices(sp, 0, &vl0, &vl1, &vr0, &vr1);
    {
        TD5_StripVertex *lv = vertex_at(vl0);
        if (lv) {
            *left_x = ((int32_t)sp->origin_x + (int32_t)lv->x);
            *left_z = ((int32_t)sp->origin_z + (int32_t)lv->z);
        }
    }
    get_quad_vertices(sp, lane_count - 1, &vl0, &vl1, &vr0, &vr1);
    {
        TD5_StripVertex *rv = vertex_at(vr0);
        if (rv) {
            *right_x = ((int32_t)sp->origin_x + (int32_t)rv->x);
            *right_z = ((int32_t)sp->origin_z + (int32_t)rv->z);
        }
    }
}

/* ========================================================================
 * Generic lateral wall contacts (port-specific; deviates from original)
 *
 * This function *previously* claimed to implement `0x406CC0`
 * UpdateActorTrackSegmentContacts as a "lateral wall" test. That was wrong.
 * Per Ghidra decomp verified 2026-04-11, `0x406CC0` is a **sub_lane extremity
 * longitudinal boundary** test — not a lateral wall. Its vertex pair is
 * right[0] / left[0] (one from each rail), giving a transverse edge whose
 * perpendicular is **along the road**, not across it. The port's old
 * geometry was therefore testing longitudinal distance, not lateral, which
 * is why the "LEFT/RIGHT sign-flip" saga never produced a working wall.
 *
 * The original TD5_d3d.exe binary has **no dedicated function** that applies
 * lateral wall impulses for generic mid-strip driving. Off-road lateral
 * containment is topological: `UpdateActorTrackPosition` (0x4440F0) walks
 * boundary bits and either transitions the probe to a neighbor span or
 * fails, in which case the car enters state 0x0F damping. The only calls
 * to ApplyTrackSurfaceForceToActor (0x406980) are:
 *   - `0x406CC0` branches 1/2  → sub_lane start/end longitudinal rumble
 *   - `0x406F50`               → left rail of fence strip g_currentCheckpointStripIndex
 *   - `0x4070E0`               → left rail of fence strip g_trackRuntimeDataPtr
 * None handle mid-track lateral walls.
 *
 * THIS FUNCTION is a **port-specific** lateral wall check added to give the
 * expected "drive into wall and bounce" feel while the state-0x0F damping
 * path is still stubbed in the port. It tests the probe against both rails
 * of the probe's CURRENT span, using two vertices on the SAME rail to get
 * an along-road edge and a **lateral** perpendicular (pointing inward).
 * `d < 0` means the probe is outside that rail.
 *
 * Not gated by sub_lane — the original's gate served a purpose only with
 * the original's (longitudinal) geometry. Here the test is safe to run
 * every probe every tick.
 *
 * See reference_v2w_function_semantics.md for full background.
 * ======================================================================== */

/* td5_track_resolve_wall_contacts — port-specific lateral wall synthesis.
 *
 * The original TD5_d3d.exe has NO generic mid-strip lateral wall impulse —
 * 0x00406CC0 is a sub-lane-extremity transverse-edge boundary check (rumble
 * strips at strip start/end), and 0x00406F50/0x004070E0 only test the LEFT
 * rail of a single per-level fence strip. Lateral containment in the original
 * is supposed to be topological via 0x004440F0 + state-0x0F off-track damping.
 *
 * The port keeps an explicit lateral-rail check (this function) because the
 * topological path alone produces no visible feedback when the car drifts off
 * the road, and users expect walls to behave like walls. The function tests
 * each wheel probe geometrically against the left and right rails of the
 * actor's chassis span and applies a wall_response impulse when a probe is
 * outside the rail (d < 0 after auto-flip toward the inside reference).
 *
 * History:
 *   - 2026-04-21: added per-probe sub_lane extremity gate intended to mirror
 *     0x00406CC0 dispatch. The gate was wrong because 0x00406CC0 uses
 *     transverse edges (perp = along-road) while this function uses
 *     longitudinal rails (perp = lateral). The gate created the
 *     "invisible right-lane wall trap" — every probe in the rightmost
 *     sub-lane fired the right wall, regardless of whether it had actually
 *     crossed the rail.
 *   - 2026-04-28: gate removed. Wall fires purely on geometric d < 0,
 *     matching the function's actual semantics (lateral rail containment),
 *     not the original's 0x00406CC0 (which it never resembled). The
 *     strip-type filter (1/2/5) still rejects irregular vertex layouts
 *     (transition/reversed/junction/sentinel) where the rail edge produces
 *     inverted normals.
 */
/* ====================================================================== *
 * OLD heuristic synthetic lateral wall (disabled 2026-05-30, code removed
 * 2026-06-09 — full implementation lives in git history).
 *
 * Why it failed (lessons for any future wall rework): (a) it BAILED at
 * every lane-width transition (type filter + junction-neighbour +
 * lane-count guards) -> no containment at wide<->narrow transitions ->
 * car drove through the wall (Tokyo L15 fwd 310-319 / rev 310,312,440,488,
 * plus the recurrent narrow<->wide plazas on most tracks); (b) it
 * auto-flipped the perp toward an inside-ref vertex, which inverted v_perp
 * in REVERSE and broke reverse-into-wall; (c) it added a non-faithful -30
 * clamp / 2-vote / -10 dead-zone. Replaced by the faithful port of
 * UpdateActorTrackSegmentContacts @ 0x00406CC0 below.
 * ====================================================================== */

/* ------------------------------------------------------------------------
 * td5_track_resolve_wall_contacts — FAITHFUL port of
 * UpdateActorTrackSegmentContacts @ 0x00406CC0 (lateral rail containment).
 *
 * RE basis (2026-05-30, three-pass Ghidra investigation):
 *   - 0x00406CC0 is a per-probe LATERAL rail test, processed CONTINUOUSLY on
 *     all span types (it does NOT bail at lane-width transitions). For each of
 *     the 4 wheel probes it reads the probe's lateral sub_lane index (signed
 *     byte at probe record +0x0C [CONFIRMED @ 0x406d08]):
 *       sub_lane <= 0            -> test LEFT  rail (orig flags=1)
 *       sub_lane >= lane_count-1 -> test RIGHT rail (orig flags=2)
 *   - LEFT rail edge  [CONFIRMED @ 0x406d28]: NW=vtx[li_base+0], SW=vtx[ri_base+0];
 *       inward normal n = (NW.z-SW.z, SW.x-NW.x). No LUT.
 *   - RIGHT rail edge [CONFIRMED @ 0x406e3d/0x406e5e]:
 *       NE=vtx[li_base+lane_count+LUT_L[type]], SE=vtx[ri_base+lane_count+LUT_R[type]];
 *       opposite-handed inward normal n = (SE.z-NE.z, NE.x-SE.x).
 *       LUT = DAT_004631a0 (L) / DAT_004631a4 (R), 8-byte stride [CONFIRMED raw read].
 *   - Fires whenever penetration d < 0 (probe outside the rail). No dead-zone,
 *     no clamp, no multi-probe vote. The -4 push bias and the gentle mass-
 *     weighted impulse live in ApplyTrackSurfaceForceToActor @ 0x00406980,
 *     already faithfully ported (td5_physics_wall_response). This reproduces
 *     the measured "continuous gentle correction" (mean pen ~ -6, ~13% velocity
 *     reduction) that contains the car laterally on the road in BOTH directions.
 *   - The inward normal is FIXED by winding + LUT (NO auto-flip). v_perp inside
 *     0x406980 becomes -(velocity . inward_normal), which is positive for any
 *     approaching motion regardless of forward/reverse -> matches 0x406980's
 *     iVar11>=0 gate, fixing reverse-into-wall (the old auto-flip inverted it).
 *
 * Faithfulness deviations (port-specific, intentional):
 *   - Uses the CHASSIS span (actor->track_span_raw) for all 4 probes rather
 *     than each probe's own span: the port's single-step walker leaves per-probe
 *     span_index stale across transitions. Wheels are ~800u apart (< one span).
 *   - A degenerate-span guard skips a probe that flags BOTH rails at once
 *     (impossible on convex road geometry; can occur on a 1-tick walker-lag
 *     glitch). The original has no such guard but never sees degenerate data.
 *   - Traffic actors (slot >= 6) are skipped (fixed AI paths, possibly
 *     uninitialised probes).
 * ------------------------------------------------------------------------ */

/* [#20 2026-06-17] Removed the TD6 displacement band-aids and their toggles
 * (td5_track_td6_faithful / TD5RE_TD6_FAITHFUL, td6_wallcap_enabled /
 * TD5RE_TD6_WALLCAP, td6_wall_deadzone / TD5RE_TD6_WALL_DEADZONE). They existed to
 * cope with a branch "displacement" that turned out to be a measurement artifact —
 * branch corridors are geometrically connected to their forks (verified via
 * re/tools/connect_branches.py: entry gap 0). TD6 now drives branches via the native
 * faithful walker + standard wall response, exactly like native TD5. */

/* ========================================================================
 * GEOMETRIC LANE-QUAD LOCATE  [REVERSE / JUNCTION REWRITE 2026-06-29]
 *
 * A robust, topology-free replacement for the span-walker's collision path.
 * The entire track (every lane of every span, BOTH branches of every fork) is
 * baked at load into a flat soup of world-space lane quads with a uniform
 * spatial grid. Collision becomes one rule: "snap the car to the nearest
 * drivable lane." A car on a lane is located inside its quad; a car in a
 * fork gore / off-road is pushed to the nearest road edge. Outer lateral
 * edges (incl. the fork divider) are walls *by construction* — no special
 * fork code, no rail LUTs, no penetration reject-limit. Works identically
 * for forward, reverse, and TD6 geometry because it is purely geometric.
 *
 * Gated by TD5RE_GEO_COLLISION (default ON). "0" falls back to the legacy
 * span-walker collision path for A/B comparison.
 * ======================================================================== */

typedef struct {
    int32_t x[4], z[4];     /* world XZ (origin + span-relative vtx); polygon
                             * loop: 0=nearL 1=nearR 2=farR 3=farL */
    int32_t cx, cz;         /* centroid */
    int32_t minx, maxx, minz, maxz;  /* AABB (XZ) */
    int16_t span;
    int16_t lane;
} GeoQuad;

static GeoQuad *s_geo_quads      = NULL;
static int      s_geo_quad_count = 0;
static int     *s_span_quad0     = NULL;  /* per-span: index of its lane-0 quad, or -1 */
static float   *s_ring_pos       = NULL;  /* per-span lap position in [0,ring) */
/* Uniform spatial grid (CSR): cell -> list of quad indices whose AABB overlaps it. */
static int      s_geo_gnx = 0, s_geo_gnz = 0;
static int32_t  s_geo_gx0 = 0, s_geo_gz0 = 0, s_geo_gcell = 1;
static int     *s_geo_cell_start = NULL;  /* size gnx*gnz + 1 */
static int     *s_geo_cell_items = NULL;
static int      s_geo_enabled = -1;       /* -1 unknown, 0 off, 1 on */
/* [FORK OOB 2026-08-29] Set by td5_track_bind_boundary_sentinels when the
 * loaded track is a CUSTOM REGISTRY track (procedural autotrack level 90 or a
 * user-built track), which unlike the faithful native levels carries FORWARD
 * fork geometry. See geo_active(). */
static int      s_track_custom_registry = 0;

/* Per-tick eject cap (world units): the divider/wall is solid but a deep
 * penetration (tunnel/glitch) climbs out over a few ticks instead of snapping. */
#define GEO_PUSH_CAP 600

/* [COLL3D F2 2026-10-04] Default ON: a vehicle in scripted recovery
 * (vehicle_mode==1) walks the original's 8-entry probe table @0x46738C instead
 * of the 4-entry mode-0 table @0x467384. Set TD5RE_COLL3D_BODY_PROBES=0 to
 * revert to the 4-wheel-only containment the port used before. */
static int coll3d_body_probes_enabled(void)
{
    static int cached = -1;
    if (cached < 0) cached = td5_env_flag_on("TD5RE_COLL3D_BODY_PROBES");
    return cached;
}

static int geo_is_enabled(void)
{
    if (s_geo_enabled < 0) {
        s_geo_enabled = td5_env_flag_on("TD5RE_GEO_COLLISION");
    }
    return s_geo_enabled;
}

/* [GEO SCOPE 2026-07-01] The geometric collision path REPLACES the legacy
 * topology span-walker on the REVERSE NATIVE circuits, where the mirrored-fork
 * geometry defeats the topology walker. Forward + TD6 keep the proven
 * byte-faithful collision. TD5RE_GEO_COLLISION=0 still forces it fully off.
 *
 * NOTE (FORK OOB 2026-08-29): forward custom tracks are deliberately NOT routed
 * here. Using geo_resolve_walls as the primary wall handler on the autotrack's
 * half-width fork WEDGES a car at a sharp fork bend (the per-tick nearest-edge
 * push fights the turn), which stops the race finishing. The forward fork OOB is
 * instead caught by geo_rescue_offmap() below, a last-resort backstop that only
 * fires once a car has genuinely left the map — normal driving stays on the
 * faithful rail-LUT path. */
static int geo_active(void)
{
    return geo_is_enabled() && g_td5.reverse_direction && (g_active_td6_level == 0);
}

/* [FORK OOB 2026-08-29] The geo model is also BUILT (for query only) on forward
 * custom registry tracks, so geo_rescue_offmap can snap an escaped car back. */
static int geo_query_active(void)
{
    return geo_is_enabled() && s_track_custom_registry && (g_active_td6_level == 0)
           && !g_td5.reverse_direction;
}

static void geo_free(void)
{
    free(s_geo_quads);      s_geo_quads = NULL;      s_geo_quad_count = 0;
    free(s_span_quad0);     s_span_quad0 = NULL;
    free(s_ring_pos);       s_ring_pos = NULL;
    free(s_geo_cell_start); s_geo_cell_start = NULL;
    free(s_geo_cell_items); s_geo_cell_items = NULL;
    s_geo_gnx = s_geo_gnz = 0;
}

/* Convex point-in-quad (inclusive of edges): inside iff all 4 edge cross
 * products share one sign. */
static int geo_point_in_quad(const GeoQuad *q, int32_t px, int32_t pz)
{
    int pos = 0, neg = 0, i;
    for (i = 0; i < 4; i++) {
        int j = (i + 1) & 3;
        int64_t ex = (int64_t)q->x[j] - q->x[i];
        int64_t ez = (int64_t)q->z[j] - q->z[i];
        int64_t cr = ex * ((int64_t)pz - q->z[i]) - ez * ((int64_t)px - q->x[i]);
        if (cr > 0) pos = 1; else if (cr < 0) neg = 1;
    }
    return !(pos && neg);
}

/* Nearest point on segment AB to P; returns squared distance. */
static int64_t geo_seg_nearest(int32_t px, int32_t pz, int32_t ax, int32_t az,
                               int32_t bx, int32_t bz, int32_t *ox, int32_t *oz)
{
    int64_t dx = (int64_t)bx - ax, dz = (int64_t)bz - az;
    int64_t l2 = dx * dx + dz * dz, t, qx, qz;
    if (l2 <= 0) { *ox = ax; *oz = az; }
    else {
        t = ((int64_t)(px - ax) * dx + (int64_t)(pz - az) * dz);
        if (t <= 0)        { *ox = ax; *oz = az; }
        else if (t >= l2)  { *ox = bx; *oz = bz; }
        else { *ox = (int32_t)(ax + dx * t / l2); *oz = (int32_t)(az + dz * t / l2); }
    }
    qx = (int64_t)px - *ox; qz = (int64_t)pz - *oz;
    return qx * qx + qz * qz;
}

/* Nearest point on the quad's boundary to P; returns squared distance. */
static int64_t geo_quad_nearest(const GeoQuad *q, int32_t px, int32_t pz,
                                int32_t *nx, int32_t *nz)
{
    int64_t best = -1; int i;
    int32_t bx = q->cx, bz = q->cz;
    for (i = 0; i < 4; i++) {
        int j = (i + 1) & 3; int32_t ox, oz;
        int64_t d = geo_seg_nearest(px, pz, q->x[i], q->z[i], q->x[j], q->z[j], &ox, &oz);
        if (best < 0 || d < best) { best = d; bx = ox; bz = oz; }
    }
    *nx = bx; *nz = bz; return best;
}

static void geo_cell_of(int32_t px, int32_t pz, int *cx, int *cz)
{
    int gx = (int)((int64_t)(px - s_geo_gx0) / s_geo_gcell);
    int gz = (int)((int64_t)(pz - s_geo_gz0) / s_geo_gcell);
    if (gx < 0) gx = 0;
    if (gx >= s_geo_gnx) gx = s_geo_gnx - 1;
    if (gz < 0) gz = 0;
    if (gz >= s_geo_gnz) gz = s_geo_gnz - 1;
    *cx = gx; *cz = gz;
}

/* Per-span lap position. Main-ring spans map to their index; branch-corridor
 * spans (type-9 entry .. type-10 exit) interpolate between the fork's and the
 * rejoin's main-ring position so progress stays smooth across an alternate
 * route without depending on the jump table. */
static void geo_compute_ring_pos(int ring)
{
    int i;
    for (i = 0; i < s_span_count; i++)
        s_ring_pos[i] = (float)((ring > 0) ? (i % ring) : i);
    if (ring <= 0) return;
    for (i = 0; i < s_span_count; i++) {
        int entry, fork, exitspan, rejoin, n, k;
        float p0, p1;
        if (s_span_array[i].span_type != 9) continue;  /* branch entry sentinel */
        entry = i;
        fork  = (int)s_span_array[i].link_prev;          /* type-8 fork (main span) */
        exitspan = entry;
        while (exitspan < s_span_count && exitspan < entry + 4096 &&
               s_span_array[exitspan].span_type != 10)
            exitspan++;
        if (exitspan >= s_span_count) continue;
        rejoin = (int)s_span_array[exitspan].link_next;  /* type-11 merge (main span) */
        p0 = (fork   >= 0 && fork   < s_span_count) ? (float)(fork   % ring) : 0.0f;
        p1 = (rejoin >= 0 && rejoin < s_span_count) ? (float)(rejoin % ring) : p0;
        if (p1 < p0) p1 += (float)ring;                  /* forward wrap */
        n = exitspan - entry + 1; if (n < 1) n = 1;
        for (k = 0; k < n; k++) {
            float t  = (n > 1) ? (float)k / (float)(n - 1) : 0.0f;
            float pp = p0 + (p1 - p0) * t;
            while (pp >= (float)ring) pp -= (float)ring;
            if (entry + k < s_span_count) s_ring_pos[entry + k] = pp;
        }
    }
}

static void geo_build(void)
{
    int i, lane, qi, ring, ncell, items;
    int32_t wx0, wx1, wz0, wz1, cell, rangex, rangez;
    int gnx, gnz, total;
    int64_t edge_sum; int edge_n;
    int *cursor;
    int deg_count = 0, bad_count = 0;   /* [GEO-DIAG] degenerate + malformed quads */

    geo_free();
    if (!s_span_array || !s_vertex_table || s_span_count <= 0) return;
    ring = s_strip_header ? (int)s_strip_header[1] : s_span_count;

    total = 0;
    for (i = 0; i < s_span_count; i++) {
        int lc = span_lane_count(&s_span_array[i]); if (lc < 1) lc = 1; total += lc;
    }
    s_geo_quads  = (GeoQuad *)calloc((size_t)total, sizeof(GeoQuad));
    s_span_quad0 = (int *)malloc(sizeof(int) * (size_t)s_span_count);
    s_ring_pos   = (float *)malloc(sizeof(float) * (size_t)s_span_count);
    if (!s_geo_quads || !s_span_quad0 || !s_ring_pos) { geo_free(); return; }
    for (i = 0; i < s_span_count; i++) s_span_quad0[i] = -1;

    qi = 0;
    wx0 = wz0 = 0x7FFFFFFF; wx1 = wz1 = (int32_t)0x80000000;
    edge_sum = 0; edge_n = 0;
    for (i = 0; i < s_span_count; i++) {
        const TD5_StripSpan *sp = &s_span_array[i];
        int lc = span_lane_count(sp); if (lc < 1) lc = 1;
        s_span_quad0[i] = qi;
        for (lane = 0; lane < lc; lane++) {
            int vl0, vl1, vr0, vr1, k;
            TD5_StripVertex *a, *b, *c, *d;
            GeoQuad *q = &s_geo_quads[qi];
            q->span = (int16_t)i; q->lane = (int16_t)lane;
            get_quad_vertices(sp, lane, &vl0, &vl1, &vr0, &vr1);
            a = vertex_at(vl0); b = vertex_at(vl1); c = vertex_at(vr1); d = vertex_at(vr0);
            if (!a || !b || !c || !d) {
                /* degenerate slot: zero-extent quad never matches a query */
                q->minx = q->maxx = q->minz = q->maxz = q->cx = q->cz = 0;
                deg_count++;
                TD5_LOG_I(LOG_TAG, "geo_build: DEGENERATE quad span=%d lane=%d type=%d (null verts)",
                          i, lane, sp->span_type);
                qi++; continue;
            }
            q->x[0] = sp->origin_x + a->x; q->z[0] = sp->origin_z + a->z;  /* nearL */
            q->x[1] = sp->origin_x + b->x; q->z[1] = sp->origin_z + b->z;  /* nearR */
            q->x[2] = sp->origin_x + c->x; q->z[2] = sp->origin_z + c->z;  /* farR  */
            q->x[3] = sp->origin_x + d->x; q->z[3] = sp->origin_z + d->z;  /* farL  */
            q->minx = q->maxx = q->x[0]; q->minz = q->maxz = q->z[0];
            { int64_t sx = 0, sz = 0;
              for (k = 0; k < 4; k++) {
                  if (q->x[k] < q->minx) q->minx = q->x[k];
                  if (q->x[k] > q->maxx) q->maxx = q->x[k];
                  if (q->z[k] < q->minz) q->minz = q->z[k];
                  if (q->z[k] > q->maxz) q->maxz = q->z[k];
                  sx += q->x[k]; sz += q->z[k];
              }
              q->cx = (int32_t)(sx / 4); q->cz = (int32_t)(sz / 4); }
            /* [GEO REPAIR 2026-07-01] A convex quad always contains its own
             * centroid; if it doesn't, the strip's per-type / mirrored-reverse
             * vertex order traced a self-intersecting (bowtie) loop, and the
             * convex point-in-quad test would then reject interior probes ->
             * phantom wall (the "invisible wall" bug at fork/merge spans). Re-sort
             * the 4 corners CCW around their centroid (which, as the average of
             * the 4 points, always lies inside their hull) to recover a simple
             * convex quad over the same footprint. AABB/centroid are order-free
             * so they need no update. */
            if (!geo_point_in_quad(q, q->cx, q->cz)) {
                int s0, s1; int32_t tx, tz; double ta;
                double ang[4];
                for (s0 = 0; s0 < 4; s0++)
                    ang[s0] = atan2((double)(q->z[s0] - q->cz),
                                    (double)(q->x[s0] - q->cx));
                for (s0 = 0; s0 < 3; s0++)
                    for (s1 = 0; s1 < 3 - s0; s1++)
                        if (ang[s1] > ang[s1 + 1]) {
                            ta = ang[s1]; ang[s1] = ang[s1+1]; ang[s1+1] = ta;
                            tx = q->x[s1]; q->x[s1] = q->x[s1+1]; q->x[s1+1] = tx;
                            tz = q->z[s1]; q->z[s1] = q->z[s1+1]; q->z[s1+1] = tz;
                        }
                if (!geo_point_in_quad(q, q->cx, q->cz)) {
                    /* still bad after reorder: a corner is genuinely wrong
                     * (e.g. type 4/7 far-vertex-at+2). Rare; count for the log. */
                    bad_count++;
                    TD5_LOG_I(LOG_TAG,
                        "geo_build: UNREPAIRABLE quad span=%d lane=%d type=%d",
                        i, lane, sp->span_type);
                }
            }
            if (q->minx < wx0) wx0 = q->minx;
            if (q->maxx > wx1) wx1 = q->maxx;
            if (q->minz < wz0) wz0 = q->minz;
            if (q->maxz > wz1) wz1 = q->maxz;
            edge_sum += (q->maxx - q->minx) + (q->maxz - q->minz); edge_n++;
            qi++;
        }
    }
    s_geo_quad_count = qi;
    geo_compute_ring_pos(ring);

    if (wx1 < wx0) { wx0 = wz0 = 0; wx1 = wz1 = 1; }
    cell = edge_n ? (int32_t)(edge_sum / edge_n) : 2048;
    if (cell < 64) cell = 64;
    rangex = wx1 - wx0; if (rangex < 1) rangex = 1;
    rangez = wz1 - wz0; if (rangez < 1) rangez = 1;
    gnx = (int)(rangex / cell) + 1; gnz = (int)(rangez / cell) + 1;
    while ((int64_t)gnx * gnz > 500000) { cell *= 2; gnx = (int)(rangex / cell) + 1; gnz = (int)(rangez / cell) + 1; }
    if (gnx < 1) gnx = 1;
    if (gnz < 1) gnz = 1;
    s_geo_gnx = gnx; s_geo_gnz = gnz; s_geo_gx0 = wx0; s_geo_gz0 = wz0; s_geo_gcell = cell;
    ncell = gnx * gnz;
    s_geo_cell_start = (int *)calloc((size_t)ncell + 1, sizeof(int));
    if (!s_geo_cell_start) { geo_free(); return; }

    for (i = 0; i < s_geo_quad_count; i++) {
        GeoQuad *Q = &s_geo_quads[i];
        int gx0, gx1, gz0, gz1, gx, gz;
        if (Q->minx == Q->maxx && Q->minz == Q->maxz) continue;  /* degenerate */
        gx0 = (int)((Q->minx - wx0) / cell); gx1 = (int)((Q->maxx - wx0) / cell);
        gz0 = (int)((Q->minz - wz0) / cell); gz1 = (int)((Q->maxz - wz0) / cell);
        if (gx0 < 0) gx0 = 0;
        if (gx1 >= gnx) gx1 = gnx - 1;
        if (gz0 < 0) gz0 = 0;
        if (gz1 >= gnz) gz1 = gnz - 1;
        for (gz = gz0; gz <= gz1; gz++)
            for (gx = gx0; gx <= gx1; gx++)
                s_geo_cell_start[gz * gnx + gx + 1]++;
    }
    for (i = 0; i < ncell; i++) s_geo_cell_start[i + 1] += s_geo_cell_start[i];
    items = s_geo_cell_start[ncell];
    s_geo_cell_items = (int *)malloc(sizeof(int) * (size_t)(items > 0 ? items : 1));
    cursor = (int *)malloc(sizeof(int) * (size_t)(ncell > 0 ? ncell : 1));
    if (!s_geo_cell_items || !cursor) { free(cursor); geo_free(); return; }
    for (i = 0; i < ncell; i++) cursor[i] = s_geo_cell_start[i];
    for (i = 0; i < s_geo_quad_count; i++) {
        GeoQuad *Q = &s_geo_quads[i];
        int gx0, gx1, gz0, gz1, gx, gz;
        if (Q->minx == Q->maxx && Q->minz == Q->maxz) continue;
        gx0 = (int)((Q->minx - wx0) / cell); gx1 = (int)((Q->maxx - wx0) / cell);
        gz0 = (int)((Q->minz - wz0) / cell); gz1 = (int)((Q->maxz - wz0) / cell);
        if (gx0 < 0) gx0 = 0;
        if (gx1 >= gnx) gx1 = gnx - 1;
        if (gz0 < 0) gz0 = 0;
        if (gz1 >= gnz) gz1 = gnz - 1;
        for (gz = gz0; gz <= gz1; gz++)
            for (gx = gx0; gx <= gx1; gx++) {
                int c = gz * gnx + gx; s_geo_cell_items[cursor[c]++] = i;
            }
    }
    free(cursor);
    TD5_LOG_I(LOG_TAG, "geo locate built: quads=%d grid=%dx%d cell=%d items=%d ring=%d "
              "degenerate=%d unrepairable=%d",
              s_geo_quad_count, gnx, gnz, (int)cell, items, ring, deg_count, bad_count);

}

typedef struct {
    int     span, lane, inside;
    int32_t pushx, pushz, pushdist;   /* toward-road vector + distance (when !inside) */
} GeoHit;

/* Locate the nearest drivable lane quad to (px,pz) [integer world units].
 * hint_span biases ties toward continuity (so a fork's two branches, far apart
 * in span index but adjacent in lap position, resolve to the one the car is on).
 * Returns 1 with a filled GeoHit, 0 if the model is unbuilt. ([roam SA] The
 * XSPAN crossing-safe ranking for self-crossing geo routes went with the strip
 * geo BUILD.) */
static int geo_locate(int32_t px, int32_t pz, int hint_span, GeoHit *out)
{
    int cx, cz, ring, radius;
    int best_idx = -1; float best_score = 1e30f, hint_pos;
    int64_t near_best = -1; int32_t near_x = 0, near_z = 0; int near_idx = -1;

    if (!s_geo_quads || s_geo_quad_count <= 0 || !s_geo_cell_start) return 0;
    geo_cell_of(px, pz, &cx, &cz);
    ring = s_strip_header ? (int)s_strip_header[1] : s_span_count;
    hint_pos = (s_ring_pos && hint_span >= 0 && hint_span < s_span_count)
               ? s_ring_pos[hint_span] : -1.0f;

    for (radius = 1; radius <= 8 && best_idx < 0; radius++) {
        int gx, gz, k;
        for (gz = cz - radius; gz <= cz + radius; gz++) {
            if (gz < 0 || gz >= s_geo_gnz) continue;
            for (gx = cx - radius; gx <= cx + radius; gx++) {
                int cell;
                if (gx < 0 || gx >= s_geo_gnx) continue;
                cell = gz * s_geo_gnx + gx;
                for (k = s_geo_cell_start[cell]; k < s_geo_cell_start[cell + 1]; k++) {
                    int qi = s_geo_cell_items[k];
                    GeoQuad *q = &s_geo_quads[qi];
                    int32_t nx, nz; int64_t dd;
                    if (px >= q->minx && px <= q->maxx && pz >= q->minz && pz <= q->maxz &&
                        geo_point_in_quad(q, px, pz)) {
                        float score = 0.0f;
                        if (hint_pos >= 0.0f && s_ring_pos) {
                            float dpos = s_ring_pos[q->span] - hint_pos;
                            if (ring > 0) {
                                while (dpos >  ring * 0.5f) dpos -= ring;
                                while (dpos < -ring * 0.5f) dpos += ring;
                            }
                            score = dpos < 0 ? -dpos : dpos;
                        }
                        if (best_idx < 0 || score < best_score) { best_score = score; best_idx = qi; }
                        continue;
                    }
                    dd = geo_quad_nearest(q, px, pz, &nx, &nz);
                    if (near_best < 0 || dd < near_best) {
                        near_best = dd; near_x = nx; near_z = nz; near_idx = qi;
                    }
                }
            }
        }
        if (best_idx >= 0) break;
        if (near_idx >= 0 && radius >= 2) break;   /* off-road: nearest edge is enough */
    }

    if (best_idx >= 0) {
        out->span = s_geo_quads[best_idx].span; out->lane = s_geo_quads[best_idx].lane;
        out->inside = 1; out->pushx = out->pushz = out->pushdist = 0;
        return 1;
    }
    if (near_idx >= 0) {
        out->span = s_geo_quads[near_idx].span; out->lane = s_geo_quads[near_idx].lane;
        out->inside = 0;
        out->pushx = near_x - px; out->pushz = near_z - pz;
        out->pushdist = (int32_t)sqrt((double)near_best);
        return 1;
    }
    return 0;
}

/* Defined below, next to the off-map rescue that is its only caller. */
static int geo_nearest_global(int32_t px, int32_t pz, GeoHit *out);

/* If (px,pz) [integer world units] lies inside a lane quad of `span`, return
 * that lane index; else -1. Used for geometric fork branch selection so the
 * walker assigns the span the car is physically over (not a sub_lane guess). */
static int geo_span_contains(int span, int32_t px, int32_t pz)
{
    int q0, lc, k;
    if (!s_geo_quads || !s_span_quad0 || span < 0 || span >= s_span_count) return -1;
    q0 = s_span_quad0[span];
    if (q0 < 0) return -1;
    lc = span_lane_count(&s_span_array[span]); if (lc < 1) lc = 1;
    for (k = 0; k < lc && q0 + k < s_geo_quad_count; k++) {
        GeoQuad *q = &s_geo_quads[q0 + k];
        if (q->span != span) break;
        if (px >= q->minx && px <= q->maxx && pz >= q->minz && pz <= q->maxz &&
            geo_point_in_quad(q, px, pz))
            return (int)q->lane;
    }
    return -1;
}

/* Decide a type-8 fork's branch-vs-main by geometric containment. Sets
 * *take_branch and returns 1 only when the car is decisively in exactly one of
 * the two corridors; returns 0 (ambiguous: both/neither — e.g. mid-gore) so the
 * caller keeps its sub_lane heuristic. Chooses the SPAN only; the caller owns
 * the sub_lane arithmetic (the walker's per-crossing post-steps differ). */
static int geo_fork_decide(int next_idx, int br_idx, int32_t pos_x, int32_t pos_z,
                           int *take_branch)
{
    int g_br, g_mn;
    if (!geo_active()) return 0;
    g_br = geo_span_contains(br_idx,  FP_TRUNC(pos_x), FP_TRUNC(pos_z));
    g_mn = geo_span_contains(next_idx, FP_TRUNC(pos_x), FP_TRUNC(pos_z));
    if (g_br >= 0 && g_mn < 0) { *take_branch = 1; return 1; }
    if (g_mn >= 0 && g_br < 0) { *take_branch = 0; return 1; }
    return 0;
}

/* Geometric wall clamp: any wheel probe that has left the drivable surface
 * (gore, off-road, or past an outer edge) is pushed back to the nearest road
 * edge. The fork divider is an outer edge of both the main and branch lanes,
 * so it walls automatically. Replaces the rail-LUT + reject-limit path. */
static void geo_resolve_walls(TD5_Actor *actor)
{
    TD5_Vec3_Fixed *probe_block = &actor->probe_FL;
    int hint = (int)actor->track_span_raw;
    int pi;
    for (pi = 0; pi < 4; pi++) {
        int32_t px = FP_TRUNC(probe_block[pi].x);
        int32_t pz = FP_TRUNC(probe_block[pi].z);
        GeoHit h; double dx, dz, mag, rad; int32_t wall_angle, pen;
        if (!geo_locate(px, pz, hint, &h)) continue;
        if (h.inside || h.pushdist <= 0) continue;     /* on the road -> no wall */
        dx = (double)h.pushx; dz = (double)h.pushz;
        mag = sqrt(dx * dx + dz * dz);
        if (mag < 0.5) continue;
        /* [GEO LATERAL 2026-07-01] Project the push onto the axis perpendicular
         * to the car's heading and keep only that lateral part. A nearest-edge
         * that is actually a span's transverse (near/far) boundary yields a
         * longitudinal push that would BRAKE the car head-on (the fork "hits a
         * front wall" bug); its lateral component is ~0 so it cancels here. A
         * genuine side rail is already lateral and survives unchanged. */
        {
            int32_t yaw12 = FP_ANGLE((TD5_ACTOR_AT(actor)->euler_accum.yaw));
            double th = (double)yaw12 * (2.0 * 3.14159265358979323846 / 4096.0);
            double fx = sin(th), fz = cos(th);        /* car forward (x,z) */
            double along = dx * fx + dz * fz;          /* longitudinal component */
            double lx = dx - along * fx;               /* lateral push x */
            double lz = dz - along * fz;               /* lateral push z */
            double lmag = sqrt(lx * lx + lz * lz);
            if (lmag < 0.5) continue;                  /* purely longitudinal -> no wall */
            dx = lx; dz = lz; mag = lmag;
        }
        /* inward normal = push direction (toward road); same angle convention
         * as the legacy rail walls: atan2(nnx, -nnz). */
        rad = atan2(dx, -dz);
        wall_angle = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
        {
            int32_t ipen = (int32_t)(mag + 0.5);
            pen = -(ipen > GEO_PUSH_CAP ? GEO_PUSH_CAP : ipen);
        }
        td5_physics_wall_response(actor, wall_angle, pen, 1, probe_block[pi].x, probe_block[pi].z);
        td5_physics_rebuild_pose(actor);
    }
}

/* [FORK OOB 2026-08-29] Off-map rescue backstop for FORWARD custom tracks.
 *
 * The faithful rail-LUT wall handler contains a car on the autotrack's
 * half-width fork carriageway under normal driving, but at speed a car can
 * overshoot the outer wall by more than WALL_PEN_REJECT_LIMIT in a single tick;
 * that penetration is then REJECTED as a "bogus junction teleport" (it can't be
 * told apart from a genuine mis-walk), so no push is applied and the car sails
 * off the map (item 12: span 570, seed 99991). This backstop runs AFTER the
 * rail-LUT pass and only acts once the chassis is already well clear of every
 * drivable quad (pushdist > OOB_RESCUE_DIST) -- i.e. the car has genuinely left
 * the road -- so it never interferes with the near-wall driving the rail-LUT
 * owns, and never fires on faithful tracks (geo_query_active is autotrack-only).
 * It pulls the chassis back toward the nearest road edge, harder than the normal
 * per-tick cap so a fast escapee is recovered in a few ticks instead of lost. */
#define OOB_RESCUE_DIST 1200   /* world units clear of all road before we act   */
#define OOB_RESCUE_CAP  4000   /* max pull-back per tick during a rescue        */

/* [FORK OOB R5 2026-08-29] Hint-independent, grid-independent nearest-road query.
 * The gridded geo_locate scans only +/-8 cells (~32k units) around the car's
 * CLAMPED cell (geo_cell_of pins an off-grid point to the nearest edge cell).
 * Once a car has drifted far enough off the map that no drivable quad lies inside
 * that window, geo_locate returns 0 with no `near` candidate, and geo_rescue_offmap
 * used to give up EXACTLY when the car was most lost -- the deep-escape hole behind
 * round-5 item 11: shallow excursions (dist just over OOB_RESCUE_DIST) got rescued,
 * a real fling that walked the car off-grid over many ticks never did, so nothing
 * ever opposed the drift and it sailed to ~1e6 units out. This brute-forces every
 * quad for the nearest boundary point. O(quads) (~7.4k) but only runs on a genuine
 * off-map tick for a racer slot, so the cost is irrelevant. Fills GeoHit the same
 * way geo_locate does (inside=1 with a zero push when the point is on the road). */
static int geo_nearest_global(int32_t px, int32_t pz, GeoHit *out)
{
    int i, best_i = -1; int64_t best = -1; int32_t bx = 0, bz = 0;
    if (!s_geo_quads || s_geo_quad_count <= 0) return 0;
    for (i = 0; i < s_geo_quad_count; i++) {
        GeoQuad *q = &s_geo_quads[i];
        int32_t nx, nz; int64_t d;
        if (px >= q->minx && px <= q->maxx && pz >= q->minz && pz <= q->maxz &&
            geo_point_in_quad(q, px, pz)) {
            out->span = q->span; out->lane = q->lane;
            out->inside = 1; out->pushx = out->pushz = out->pushdist = 0;
            return 1;
        }
        d = geo_quad_nearest(q, px, pz, &nx, &nz);
        if (best < 0 || d < best) { best = d; bx = nx; bz = nz; best_i = i; }
    }
    if (best_i < 0) return 0;
    out->span = s_geo_quads[best_i].span; out->lane = s_geo_quads[best_i].lane;
    out->inside = 0;
    out->pushx = bx - px; out->pushz = bz - pz;
    out->pushdist = (int32_t)sqrt((double)best);
    return 1;
}

static void geo_rescue_offmap(TD5_Actor *actor)
{
    int32_t cx = FP_TRUNC(actor->world_pos.x);
    int32_t cz = FP_TRUNC(actor->world_pos.z);
    GeoHit h; double dx, dz, mag, rad; int32_t wall_angle, pen;
    int located, off_grid, used_global = 0;
    static int s_r_diag = -1, s_use_global = -1;
    if (s_r_diag < 0) s_r_diag = td5_env_flag_on("TD5RE_OOB_DIAG");
    /* Default ON; TD5RE_OOB_GLOBAL=0 restores the pre-fix behaviour for A/B. */
    if (s_use_global < 0) s_use_global = td5_env_flag_on("TD5RE_OOB_GLOBAL");

    /* A far fling leaves the grid AABB entirely, where geo_cell_of clamps and the
     * gridded scan can't reach the road. Detect off-grid up-front and go straight
     * to the global search; also fall back to it if the gridded lookup fails for
     * any other reason (e.g. on-grid but >8 cells clear of any road). */
    off_grid = (cx <  s_geo_gx0 || cx >= s_geo_gx0 + (int64_t)s_geo_gnx * s_geo_gcell ||
                cz <  s_geo_gz0 || cz >= s_geo_gz0 + (int64_t)s_geo_gnz * s_geo_gcell);
    {
        const int hint = (int)actor->track_span_raw;
        if (s_use_global && off_grid) {
            located = geo_nearest_global(cx, cz, &h); used_global = 1;
        } else {
            located = geo_locate(cx, cz, hint, &h);
            if (!located && s_use_global) {
                located = geo_nearest_global(cx, cz, &h); used_global = 1;
            }
        }
    }

    if (s_r_diag && actor->slot_index == 0 && (off_grid || used_global || (located && !h.inside)))
        TD5_LOG_W(LOG_TAG, "OOB RESCUE probe: span=%d cx=%d cz=%d off_grid=%d located=%d "
                  "global=%d inside=%d dist=%d", (int)actor->track_span_raw, cx, cz, off_grid,
                  located, used_global, located ? h.inside : -1, located ? h.pushdist : -1);

    if (!located) return;
    if (h.inside || h.pushdist <= OOB_RESCUE_DIST) return;   /* on/near road */
    /* [R1023 D] the paved gap of a real median opening is road with no span of its own: the nearest-quad
     * distance (ranked toward the car's own span) reads it as open ground, so it is not an escape */
    if (s_mg_n > 0 && mg_point_in_gap(cx, cz)) return;
    dx = (double)h.pushx; dz = (double)h.pushz;
    mag = sqrt(dx * dx + dz * dz);
    if (mag < 0.5) return;
    rad = atan2(dx, -dz);
    wall_angle = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
    { int32_t ip = (int32_t)(mag + 0.5); pen = -(ip > OOB_RESCUE_CAP ? OOB_RESCUE_CAP : ip); }
    td5_physics_wall_response(actor, wall_angle, pen, 1, actor->world_pos.x, actor->world_pos.z);
    td5_physics_rebuild_pose(actor);
    if (s_r_diag && actor->slot_index == 0)
        TD5_LOG_W(LOG_TAG, "OOB RESCUE: slot=0 span=%d off-map dist=%d global=%d -> pulled back "
                  "(posY=%d px=%d pz=%d)", (int)actor->track_span_raw, h.pushdist, used_global,
                  FP_TRUNC(actor->world_pos.y), cx, cz);
}

void td5_track_resolve_wall_contacts(TD5_Actor *actor)
{
    static uint32_t s_wall_tick = 0;
    int diag_slot0 = 0;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) { td5_roam_resolve_walls(actor); return; }

    if (!actor || !s_span_array || !s_vertex_table) return;

    /* Traffic actors (slots 6+) follow fixed AI paths; their probe positions
     * can be uninitialised -> skip (port-specific guard, retained). */
    if (actor->slot_index >= 6) return;

    /* Pre-spawn guard: skip while the actor is still at the origin. */
    if (actor->world_pos.x == 0 && actor->world_pos.z == 0) return;

    /* [GEO 2026-06-29] Geometric nearest-road wall clamp replaces the rail-LUT
     * + penetration-reject path (and the reverse-fork median band-aid below).
     * The legacy code remains as a TD5RE_GEO_COLLISION=0 fallback. */
    if (geo_active()) { geo_resolve_walls(actor); return; }

    if (actor->slot_index == 0) {
        s_wall_tick++;
        if ((s_wall_tick % 60u) == 0u) diag_slot0 = 1;
    }

    /* Per-span-type RIGHT-rail (flags=2) vertex base-offset LUT.
     * [CONFIRMED raw read DAT_004631a0 (L) / DAT_004631a4 (R), 8-byte stride].
     * flags=1 (left rail) uses no LUT (offsets implicitly 0). */
    static const int8_t k_rail_lut_l[12] = { 0, 0, -1, -1, -2,  0,  0,  0, 0, 0, 0, 0 };
    static const int8_t k_rail_lut_r[12] = { 0, 0,  0,  0,  0, -1, -1, -2, 0, 0, 0, 0 };

    TD5_Vec3_Fixed *probe_block = &actor->probe_FL;

    int span_idx = (int)actor->track_span_raw;
    if (span_idx < 0 || span_idx >= s_span_count) return;

    const TD5_StripSpan *sp = &s_span_array[span_idx];
    int type = sp->span_type;
    if (type < 0 || type >= 12) type = 0;
    int lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    /* [#20] Right wall = the geometric right edge. The old TD6 "main/branch
     * boundary" synthetic wall existed to keep a force-mained car off the
     * (mis-measured "displaced") branch; branches are connected and force-main is
     * gone, so the right rail is just the span's right edge as on native TD5. */
    int rc = lane_count;

    int li_base = (int)sp->left_vertex_index;
    int ri_base = (int)sp->right_vertex_index;

    /* LEFT rail (flags=1): edge NW=vtx[li_base+0] -> SW=vtx[ri_base+0]. */
    TD5_StripVertex *l_nw = vertex_at(li_base + 0);
    TD5_StripVertex *l_sw = vertex_at(ri_base + 0);
    /* RIGHT rail (flags=2): edge NE -> SE with per-type LUT offset. On a TD6
     * fork this is the main/branch boundary (rc < lane_count), elsewhere the
     * geometric right edge (rc == lane_count). */
    TD5_StripVertex *r_ne = vertex_at(li_base + rc + (int)k_rail_lut_l[type]);
    TD5_StripVertex *r_se = vertex_at(ri_base + rc + (int)k_rail_lut_r[type]);

    struct rail {
        int32_t nnx, nnz;      /* inward normal, |n| ~ 4096 */
        int32_t ref_x, ref_z;  /* reference vertex on the rail (NW / NE) */
        int     ok;
    } left = {0}, right = {0};

    if (l_nw && l_sw) {
        /* n = (NW.z - SW.z, SW.x - NW.x)  [CONFIRMED @ 0x406d28] */
        float fnx = (float)((int32_t)l_nw->z - (int32_t)l_sw->z);
        float fnz = (float)((int32_t)l_sw->x - (int32_t)l_nw->x);
        float fmag = sqrtf(fnx * fnx + fnz * fnz);
        if (fmag >= 0.5f) {
            left.nnx = (int32_t)(fnx / fmag * 4096.0f);
            left.nnz = (int32_t)(fnz / fmag * 4096.0f);
            left.ref_x = (int32_t)l_nw->x;
            left.ref_z = (int32_t)l_nw->z;
            left.ok = 1;
        }
    }
    if (r_ne && r_se) {
        /* n = (SE.z - NE.z, NE.x - SE.x)  [CONFIRMED @ 0x406e3d] */
        float fnx = (float)((int32_t)r_se->z - (int32_t)r_ne->z);
        float fnz = (float)((int32_t)r_ne->x - (int32_t)r_se->x);
        float fmag = sqrtf(fnx * fnx + fnz * fnz);
        if (fmag >= 0.5f) {
            right.nnx = (int32_t)(fnx / fmag * 4096.0f);
            right.nnz = (int32_t)(fnz / fmag * 4096.0f);
            right.ref_x = (int32_t)r_ne->x;
            right.ref_z = (int32_t)r_ne->z;
            right.ok = 1;
        }
    }

    /* A real ~120-unit car can only ever be a few hundred units inside a wall
     * before wall_response fires (field scrapes: |pen| < ~700). A penetration of
     * THOUSANDS means the chassis span was momentarily mis-walked onto a
     * geometrically-distant branch span (TD6 junctions: pen reaches
     * -22534..-104052), so the rail reference belongs to a far-away span; the
     * impulse then shoves the car thousands of units = the "junction teleport".
     * Reject those. The engine already does the equivalent for wheels (S18
     * wheel-teleport reject); this adds it to the wall-response path. Faithful
     * tracks never hit this (their |pen| stays small). */
    const int32_t WALL_PEN_REJECT_LIMIT = 2000;

    /* [NATIVE REVERSE CIRCUIT 2026-06-29] MEDIAN DIVIDER WALL. On a reverse fork
     * the road is one wide (4-lane) surface that splits into main (RIGHT lanes) +
     * branch (LEFT lanes). The engine only walls the OUTER edges, so a car can sit
     * on the main/branch divide and oscillate/penetrate. Build a divider rail at
     * the boundary (lateral index = branch lane count) and, in the probe loop,
     * push any car straddling it onto the side it is already on (dead-centre ->
     * main, the through road). This is the "solid dividing wall" -- position
     * based, so no stale-sub_lane teleport. Reverse-native fork spans only. */
    struct { int32_t nnx, nnz, ref_x, ref_z, ok; } divider = {0};
    {
        int rev_native = g_td5.reverse_direction && (g_active_td6_level == 0);
        int dlat = s_fork_divider ? (int)s_fork_divider[span_idx] : 0;
        if (rev_native && dlat > 0 && dlat < lane_count) {
            TD5_StripVertex *d_nw = vertex_at(li_base + dlat);
            TD5_StripVertex *d_sw = vertex_at(ri_base + dlat);
            if (d_nw && d_sw) {
                /* Same normal formula as the LEFT rail -> points INTO the road from
                 * the divider, i.e. toward the MAIN (right) side. */
                float fnx = (float)((int32_t)d_nw->z - (int32_t)d_sw->z);
                float fnz = (float)((int32_t)d_sw->x - (int32_t)d_nw->x);
                float fmag = sqrtf(fnx * fnx + fnz * fnz);
                if (fmag >= 0.5f) {
                    divider.nnx = (int32_t)(fnx / fmag * 4096.0f);
                    divider.nnz = (int32_t)(fnz / fmag * 4096.0f);
                    divider.ref_x = (int32_t)d_nw->x;
                    divider.ref_z = (int32_t)d_nw->z;
                    divider.ok = 1;
                }
            }
        }
    }
    const int32_t MEDIAN_HALF = 0;     /* physics median off; geometry ridge handles it */

    /* [COLL3D F2 2026-10-04] Same mode-driven probe count as fwd_rev_handler:
     * the original's wall resolver (UpdateActorTrackSegmentContacts @0x00406CC0)
     * walks table @0x467384 {0,1,2,3,-1} in mode 0 and table @0x46738C {0..7} in
     * mode 1, so a car in scripted recovery is contained by its 4 body corners
     * as well as its 4 wheels. probe_block is &actor->probe_FL and the body
     * corners (bbox_vertices_upper, +0x0C0) sit immediately after the 4 wheel
     * probes (+0x090..0x0BF), so indices 4..7 address them with no extra math —
     * which is exactly why the original's table is a flat {0..7}. */
    const int probe_count =
        (actor->vehicle_mode == 1 && coll3d_body_probes_enabled()) ? 8 : 4;

    for (int pi = 0; pi < probe_count; pi++) {
        int32_t px = FP_TRUNC(probe_block[pi].x);
        int32_t pz = FP_TRUNC(probe_block[pi].z);
        int sub_lane = (pi < 4)
                     ? (int)actor->wheel_probes[pi].sub_lane_index
                     : (int)actor->body_probes[pi - 4].sub_lane_index;

        int test_left  = (left.ok  && sub_lane < 1);
        int test_right = (right.ok && sub_lane >= rc - 1);   /* rc == lane_count */

        int32_t pen_l = 0, pen_r = 0;
        int hit_l = 0, hit_r = 0;

        if (test_left) {
            int64_t p = (int64_t)((pz - sp->origin_z) - left.ref_z) * left.nnz
                      + (int64_t)((px - left.ref_x) - sp->origin_x) * left.nnx;
            pen_l = (int32_t)((p + ((p >> 63) & 0xFFF)) >> 12);
            hit_l = (pen_l < 0);
        }
        if (test_right) {
            int64_t p = (int64_t)((pz - sp->origin_z) - right.ref_z) * right.nnz
                      + (int64_t)((px - right.ref_x) - sp->origin_x) * right.nnx;
            pen_r = (int32_t)((p + ((p >> 63) & 0xFFF)) >> 12);
            hit_r = (pen_r < 0);
        }

        /* Degenerate-span guard: a probe cannot be outside BOTH rails of a
         * convex road. If both flag, the geometry is momentarily inverted
         * (walker-lag glitch) -> skip rather than fight it. */
        if (hit_l && hit_r) continue;
        /* [R1018 L] the rail is OPEN where a block loop's mouth lies against it: a probe that is
         * inside the span across the mouth is on road, not past a wall. */
        if ((hit_l || hit_r) && s_sl_n > 0 && sl_open(span_idx, px, pz)) { hit_l = hit_r = 0; }
        /* [R1023 D] ... and where a real cross street cuts the median: the paved gap and the span across it are road */
        if ((hit_l || hit_r) && s_mg_n > 0 && mg_open(span_idx, px, pz)) { hit_l = hit_r = 0; }
        /* [R1030 E item 10] ... and where the probe is in a median island just past a gap end, the wall it
         * met is the island's NOSE, not the rail: resolve it there when that is the shallower of the two */
        if ((hit_l || hit_r) && s_mg_n > 0 && mg_nose_enabled()) {
            int32_t npen = 0;
            double nnx = 0.0, nnz = 0.0;
            const int32_t rpen = hit_r ? pen_r : pen_l;
            if (mg_nose_hit(px, pz, &npen, &nnx, &nnz) && npen > rpen) {
                const double rad = atan2(nnx, -nnz);
                const int32_t wa = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
                td5_physics_wall_response(actor, wa, npen, hit_r ? 2 : 1,
                                          probe_block[pi].x, probe_block[pi].z);
                td5_physics_rebuild_pose(actor);
                TD5_LOG_I(LOG_TAG, "wall_contact: slot=%d probe=%d MEDIAN NOSE span=%d pen=%d (rail would be %d) angle=%d",
                          actor->slot_index, pi, span_idx, npen, rpen, wa);
                continue;
            }
        }
#ifndef TD5RE_RELEASE
        if (s_sl_n > 0 && s_sl_of && (hit_l || hit_r) && actor->slot_index == td5_env_int("TD5RE_SL_DIAG", -1, -1, 7) &&
            (s_sl_of[span_idx] >= 0 || span_idx >= s_sl[0].c0 || (span_idx >= s_sl[0].a1_lo - 8 && span_idx <= s_sl[0].a2_hi + 3))) {
            static int s_sld = 0;
            if (s_sld++ < 4000)
                TD5_LOG_I(LOG_TAG, "[SLDIAG] slot=%d span=%d(role %d) probe=%d p=(%d,%d) sub=%d hitL=%d penL=%d hitR=%d penR=%d",
                          actor->slot_index, span_idx, (int)s_sl_of[span_idx], pi, px, pz, sub_lane, hit_l, pen_l, hit_r, pen_r);
        }
#endif

        /* Bogus-penetration rejects can fire every sub-step for a car parked
         * against broken geometry (a drag-strip full-grid session logged 470k
         * of them, gigabytes at DEBUG). Sample: first 20, then every 4096th. */
        static unsigned s_wall_reject_n = 0;
#define WALL_REJECT_SAMPLED() \
        (++s_wall_reject_n <= 20 || (s_wall_reject_n & 0xFFF) == 0)

        if (hit_l && pen_l <= -WALL_PEN_REJECT_LIMIT) {
            if (WALL_REJECT_SAMPLED())
                TD5_LOG_W(LOG_TAG, "wall_contact: slot=%d LEFT span=%d type=%d pen=%d "
                          "REJECTED (bogus -> would teleport) [n=%u]", actor->slot_index,
                          span_idx, type, pen_l, s_wall_reject_n);
        } else if (hit_l) {
            double rad = atan2((double)left.nnx, (double)(-left.nnz));
            int32_t wall_angle = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
            td5_physics_wall_response(actor, wall_angle, pen_l, 1,
                                      probe_block[pi].x, probe_block[pi].z);
            td5_physics_rebuild_pose(actor);
            if (diag_slot0 || pen_l < -100)
                TD5_LOG_I(LOG_TAG, "wall_contact: slot=%d probe=%d LEFT span=%d type=%d sub=%d pen=%d angle=%d",
                          actor->slot_index, pi, span_idx, type, sub_lane, pen_l, wall_angle);
        }
#ifndef TD5RE_RELEASE
        {   /* [round F FD] DEV TD5RE_FD1_WALLDIAG=1: every rail hit while the chassis is on a fork corridor span,
             * tagged INNER (the gore side: right rail of a LEFT corridor, left rail of a right one) or OUTER, with the
             * wheel's own walker span / lane, so a wall the car meets after its wheel already left the corridor shows */
            static int s_wd = -1;
            if (s_wd < 0) s_wd = td5_env_flag_off("TD5RE_FD1_WALLDIAG");
            if (s_wd && (hit_l || hit_r) && pi < 4) {
                const int cs = td5_track_corridor_side(span_idx);
                if (cs) {
                    const int inner = (cs == 1) ? hit_r : hit_l;
                    TD5_LOG_I(LOG_TAG, "fd1wall: slot=%d probe=%d chassis=%d type=%d side=%s rail=%s %s pen=%d wheel_span=%d wheel_sub=%d",
                              actor->slot_index, pi, span_idx, type, cs == 1 ? "LEFT" : "right",
                              hit_r ? "R" : "L", inner ? "INNER" : "outer", hit_r ? pen_r : pen_l,
                              (int)actor->wheel_probes[pi].span_index, sub_lane);
                }
            }
        }
#endif
        if (hit_r && pen_r <= -WALL_PEN_REJECT_LIMIT) {
            if (WALL_REJECT_SAMPLED())
                TD5_LOG_W(LOG_TAG, "wall_contact: slot=%d RIGHT span=%d type=%d pen=%d "
                          "REJECTED (bogus -> would teleport) [n=%u]", actor->slot_index,
                          span_idx, type, pen_r, s_wall_reject_n);
        } else if (hit_r) {
            double rad = atan2((double)right.nnx, (double)(-right.nnz));
            int32_t wall_angle = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
            td5_physics_wall_response(actor, wall_angle, pen_r, 2,
                                      probe_block[pi].x, probe_block[pi].z);
            td5_physics_rebuild_pose(actor);
            if (diag_slot0 || pen_r < -100)
                TD5_LOG_I(LOG_TAG, "wall_contact: slot=%d probe=%d RIGHT span=%d type=%d sub=%d pen=%d angle=%d",
                          actor->slot_index, pi, span_idx, type, sub_lane, pen_r, wall_angle);
        }

        /* MEDIAN DIVIDER: push a car straddling the main/branch boundary onto the
         * side it is already on (dead-centre -> main). d = signed distance from the
         * divider line; +d = MAIN (right) side, -d = BRANCH (left). Only acts within
         * +/-MEDIAN_HALF of the divider, so a car committed to either road is free. */
        if (divider.ok) {
            int64_t dp = (int64_t)((pz - sp->origin_z) - divider.ref_z) * divider.nnz
                       + (int64_t)((px - divider.ref_x) - sp->origin_x) * divider.nnx;
            int32_t d = (int32_t)((dp + ((dp >> 63) & 0xFFF)) >> 12);
            if (d >= 0 && d < MEDIAN_HALF) {
                /* main side, in the median -> shove toward main (+normal) */
                double rad = atan2((double)divider.nnx, (double)(-divider.nnz));
                int32_t wa = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
                td5_physics_wall_response(actor, wa, d - MEDIAN_HALF, 2,
                                          probe_block[pi].x, probe_block[pi].z);
                td5_physics_rebuild_pose(actor);
            } else if (d < 0 && d > -MEDIAN_HALF) {
                /* branch side, in the median -> shove toward branch (-normal) */
                double rad = atan2((double)(-divider.nnx), (double)(divider.nnz));
                int32_t wa = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
                td5_physics_wall_response(actor, wa, -MEDIAN_HALF - d, 1,
                                          probe_block[pi].x, probe_block[pi].z);
                td5_physics_rebuild_pose(actor);
            }
        }
    }

#ifndef TD5RE_RELEASE
    /* [FORK OOB R5 repro 2026-08-29] Dev-only, off by default: deterministically
     * reproduce the deep off-map escape so the backstop can be A/B'd without a
     * flaky manual drive into a corridor wall. When TD5RE_OOB_REPRO=<raw span> is
     * set, the first time the player (slot 0) reaches that span it is displaced
     * far off the drivable surface (TD5RE_OOB_REPRO_KICK world units, default
     * 80000) -- past the gridded geo_locate's ~32k reach -- which is exactly the
     * off-grid state a wall-overshoot fling walks the car into. Never fires unless
     * the knob is set. Runs on the forward autotrack only (geo_query_active). */
    if (actor->slot_index == 0 && geo_query_active()) {
        static int s_repro_span = -2, s_repro_kick = 0, s_repro_done = 0;
        if (s_repro_span == -2) {
            s_repro_span = td5_env_int("TD5RE_OOB_REPRO", -1, -1, 1000000);
            s_repro_kick = td5_env_int("TD5RE_OOB_REPRO_KICK", 80000, 1000, 4000000);
        }
        if (s_repro_span >= 0 && !s_repro_done) {
            int rs = (int)actor->track_span_raw;
            if (rs >= s_repro_span) {   /* first tick at/after the target span */
                actor->world_pos.x += FP_SCALE((int32_t)s_repro_kick);
                actor->world_pos.z += FP_SCALE((int32_t)s_repro_kick);
                td5_physics_rebuild_pose(actor);
                s_repro_done = 1;
                TD5_LOG_W(LOG_TAG, "OOB REPRO: flung slot0 at raw=%d by %d -> px=%d pz=%d",
                          rs, s_repro_kick, FP_TRUNC(actor->world_pos.x),
                          FP_TRUNC(actor->world_pos.z));
            }
        }
    }
#endif

    /* [FORK OOB 2026-08-29] Last-resort off-map recovery for forward custom
     * tracks (autotrack forks). The rail-LUT pass above owns normal containment;
     * this only fires if a car has already sailed clear of the road. */
    if (geo_query_active()) geo_rescue_offmap(actor);
}

/* ========================================================================
 * Forward / Reverse track-segment contact handlers
 *
 * FUN_00406F50 (Forward) and FUN_004070E0 (Reverse). Paired with the
 * lateral handler above; the three run in order Reverse -> Forward ->
 * Lateral inside UpdateVehicleActor (0x00406650) after integrate_pose.
 *
 * Both functions gate on a per-level boundary span index:
 *   g_currentCheckpointStripIndex = forward-side sentinel  (used by Forward handler)
 *   g_trackRuntimeDataPtr = reverse-side sentinel  (used by Reverse handler)
 *
 * Both values are written EXACTLY ONCE by LoadTrackRuntimeData @ 0x0042fb90
 * from a 40-entry table at 0x00473820, keyed on (level_number - 1). Raw
 * disasm @ 0x0042fd00-0x0042fd57:
 *   MOV EAX, [ESP+0x128]     ; level number (1..N)
 *   DEC EAX
 *   MOV EDX, [EAX*8 + 0x473820]  ; g_currentCheckpointStripIndex = fwd sentinel
 *   MOV EAX, [EAX*8 + 0x473824]  ; g_trackRuntimeDataPtr = rev sentinel
 *   MOV [0x00483954], EDX
 *   MOV [0x00483550], EAX
 *
 * The values are NOT `(1, s_span_count-2)` — Australia (level 14) is
 * `{21, 2716}`, Scotland (level 16) is `{20, 2736}`, etc. Naming is also
 * inverted from intuition: the FORWARD sentinel is a SMALL span number
 * near the start, and the REVERSE sentinel is a LARGE span number near
 * the end. Placeholder levels (drag-race reverse-only entries, unused
 * slots) use `{-1, 9999}` which naturally disables both handlers.
 *
 * The port's previous assumption of `(1, s_span_count-2)` caused the
 * Forward handler to fire at spawn on Australia/Scotland (player at
 * span ~92, boundary=2735 instead of 21), compute a huge bogus
 * penetration against strip[2735], and teleport the player off-track.
 *
 * Raw-disasm details [CONFIRMED @ 0x406FCF, 0x007115]:
 *   - Outer gate uses actor->track_span_raw vs the boundary ± 1.
 *   - Per-probe gate filters probes whose span matches (Reverse: equality)
 *     or stays below the boundary (Forward: <=).
 *   - The strip record used to build the outward normal is ALWAYS
 *     g_strip[boundary], NOT the probe's own span.
 *   - Outward normal comes from the two vertices (base, base+count) of
 *     the boundary strip's left edge, normalized to length 4096.
 *   - flag=0 to wall_response so track_contact_flag is NOT written
 *     (port hooks side<0 to skip that write).
 *
 * L5 promotion sweep audit (2026-05-18):
 *   - UpdateActorTrackSegmentContactsForward @ 0x00406F50: byte-faithful.
 *     [CONFIRMED @ 0x406F87 JG gate, 0x406FB6 per-probe JG, 0x40702A SAR;
 *     0x40705F JNS sign test, 0x407094 PUSH 0 flag, 0x4070A1 CALL force-fn,
 *     0x4070C0 CMP 0x8 probe-loop bound.]
 *   - UpdateActorTrackSegmentContactsReverse @ 0x004070E0: byte-faithful,
 *     symmetric with Forward — outer gate inverted (`track_span_raw <
 *     sentinel-1` instead of `> sentinel+1`), per-probe gate uses equality
 *     instead of `<=`, base/end vertex pair swapped (psVar1 = end, psVar2
 *     = base) so outward normal flips, and the atan2 edge tangent goes
 *     base->end inverted. [CONFIRMED @ 0x407124 JG inverted; 0x40717C
 *     CMP equality; 0x40717E JNZ probe-skip.] The port's `reverse_mode`
 *     branch in `fwd_rev_resolve_contact` swaps both nx/nz signs and the
 *     ref_v base/end vertex, mirroring orig's swap exactly.
 *   - Normalization uses StoreRoundedVector3Ints @ 0x0042CCD0 in orig
 *     (FILD/FSQRT/FDIVR 4096.0f / FMUL / __ftol-truncate). Port uses
 *     `sqrtf` + float division + `(int32_t)` cast (also round-toward-zero
 *     after 32-bit float precision). Differs only at the 80-bit->32-bit
 *     FPU residue boundary (±1 LSB in normalized normal vector), which
 *     does not change the sign of the penetration dot at any value
 *     observable in the field.
 *   - tangent-angle computation: orig calls AngleFromVector12 @ 0x0040A720,
 *     port uses `atan2` + scale to 4096-units with `& 0xFFF`. Same value
 *     range, ±0/±1 LSB difference at quadrant edges.
 * ======================================================================== */

/* Per-level boundary sentinel pair, copied from the original binary's
 * table at 0x00473820 (40 entries x int32[2], little-endian). Indexed by
 * `level_number - 1`. Each row is { forward_sentinel, reverse_sentinel }.
 * [CONFIRMED via raw memory_read 0x00473820..0x0047395F, 320 bytes.] */
static const int32_t s_level_boundary_sentinels[40][2] = {
    /* L1  */ {   36, 3135 },  /* L2  */ {   34, 2615 },
    /* L3  */ {    1, 3326 },  /* L4  */ {   24, 2610 },
    /* L5  */ {   24, 2855 },  /* L6  */ {   36, 2658 },
    /* L7  */ {   40, 3114 },  /* L8  */ {   27, 2608 },
    /* L9  */ {   36, 3359 },  /* L10 */ {   38, 2624 },
    /* L11 */ {   25, 2856 },  /* L12 */ {    2, 2624 },
    /* L13 */ {   23, 2695 },  /* L14 */ {   21, 2716 },
    /* L15 */ {   20, 2757 },  /* L16 */ {   20, 2736 },
    /* L17 */ {   20, 3089 },  /* L18 */ {    1, 2720 },
    /* L19 */ {   21, 2736 },  /* L20 */ {   20, 2757 },
    /* L21 */ {   20, 2736 },  /* L22 */ {   20, 3089 },
    /* L23 */ {   20, 2769 },  /* L24 */ {   20, 2769 },
    /* L25 */ {   -1, 9999 },  /* L26 */ {   -1, 9999 },
    /* L27 */ {   -1, 9999 },  /* L28 */ {   -1, 9999 },
    /* L29 */ {   -1, 9999 },  /* L30 */ {  104,  240 },
    /* L31 */ {  104,  240 },  /* L32 */ {   -1, 9999 },
    /* L33 */ {   -1, 9999 },  /* L34 */ {   -1, 9999 },
    /* L35 */ {   -1, 9999 },  /* L36 */ {   -1, 9999 },
    /* L37 */ {   -1, 9999 },  /* L38 */ {   -1, 9999 },
    /* L39 */ {   -1, 9999 },  /* L40 */ {   -1, 9999 },
};

/* Current race's boundary pair. Set by td5_track_bind_boundary_sentinels()
 * at level load. Defaults to {-1, 9999} which disables both handlers. */
static int32_t s_boundary_fwd_sentinel = -1;
static int32_t s_boundary_rev_sentinel = 9999;
/* [DRAG END WALL @ STANDS 2026-09-28] The vanilla level-30 far cap (240, shifted
 * by any inserted drag spans) captured before the forward-cap push: the span
 * where the original stadium stands end. -1 = not a drag strip. */
static int32_t s_drag_vanilla_far = -1;


/* ===== SECTION: span contacts: forward/reverse resolvers ===== */

void td5_track_bind_boundary_sentinels(int level_number)
{
    s_drag_vanilla_far = -1;   /* set below only for the drag strip */
    /* [FORK OOB 2026-08-29] Classify the track as a custom registry track
     * (autotrack / user-built) here, where the level number is known. On the
     * FORWARD custom road this arms geo_query_active(), so the geo model gets
     * built for geo_rescue_offmap() to query. td5_track_load_strip already ran
     * (asset load order) and its load-time geo_build only fires for the reverse
     * case, so build the model now. geo_build no-ops if s_span_array is unset. */
    s_track_custom_registry = (g_active_td6_level == 0 &&
                               (level_number < 1 || level_number > 40) &&
                               td5_track_registry_has_level(level_number));
    /* Forward custom: build fresh here (load_strip's geo_build only fires for the
     * reverse case). Rebuild each load so track B never inherits track A's model. */
    if (geo_query_active()) geo_build();
    else if (geo_active() && !s_geo_quads) geo_build();

    /* [TD6 SEAM-TELEPORT ROOT FIX — track-scoped, OverrideTrackZip-gated]
     * s_level_boundary_sentinels is keyed by NATIVE TD5 level number and holds
     * geometry-specific span indices for that level's point-to-point end-of-
     * level boundary walls (fwd/rev). When a TD6 track is substituted via
     * OverrideTrackZip it loads as e.g. "level 7" and inherits native level
     * 7's forward sentinel (span 40) — but the TD6 geometry is completely
     * different, so span 40 is a meaningless mid-track index. On the circuit
     * seam wrap (chassis span -> 0, which is <= sentinel+1) the forward-contact
     * resolver fwd_rev_handler activates and measures a wheel probe against
     * span 40's far edge, computing a ~-51000 penetration -> ApplyTrackSurface
     * ForceToActor shoves the chassis ~53000 units off the track = the
     * "seam teleport" (confirmed: forward_contact boundary=40 pen=-51574 ->
     * wall_response delta=34668). A TD6 circuit has NO forward end-of-level
     * boundary, so disable both sentinels for any override track. This is pure
     * boundary CONFIG: it does NOT touch the recovery logic (state0f / scripted
     * recovery) or the wall-resolver code, lateral wall containment
     * (td5_track_resolve_wall_contacts) still runs, and faithful (non-override)
     * levels are byte-identical. */
    if (g_active_td6_level > 0) {
        /* [endwall 2026-06-18] TD6 P2P tracks ship no native end-of-level
         * boundary, so the player/cars could drive off the first/last span and
         * fall out of the world. Re-enable the boundary handler for TD6
         * POINT-TO-POINT levels (8..12 = Paris/NewYork/Rome/HongKong/London) with
         * sentinels at the real first/last drivable spans, capping BOTH physical
         * ends — this serves forward and reverse alike (same physical road). TD6
         * circuits loop and need no caps. The historical "seam teleport" that
         * forced this off is now guarded by a penetration reject in
         * fwd_rev_resolve_contact. Disable via TD5RE_TD6_ENDWALL=0. */
        static int s_endwall = -1;
        int is_p2p = (g_active_td6_level >= 8 && g_active_td6_level <= 12);
        /* Cap at the MAIN-ROAD ends. s_span_count is the PHYSICAL count (2763 on
         * London) which includes the displaced branch corridors; the through-road
         * is only `ring` spans (2136). Use the ring so the end cap lands on the
         * real road end, not in branch territory. */
        int ring = td5_track_get_ring_length();
        if (ring <= 16) ring = s_span_count;   /* fallback if ring not yet resolved */
        if (s_endwall < 0) {
            s_endwall = td5_env_flag_on("TD5RE_TD6_ENDWALL");
        }
        if (s_endwall && is_p2p && ring > 16) {
            s_boundary_fwd_sentinel = 2;
            s_boundary_rev_sentinel = ring - 3;
            TD5_LOG_I(LOG_TAG,
                      "boundary sentinels: TD6 P2P (level=%d) -> END CAPS fwd=%d rev=%d "
                      "(ring=%d span_count=%d)", level_number, s_boundary_fwd_sentinel,
                      s_boundary_rev_sentinel, ring, s_span_count);
        } else {
            s_boundary_fwd_sentinel = -1;
            s_boundary_rev_sentinel = 9999;
            TD5_LOG_I(LOG_TAG,
                      "boundary sentinels: override track (level=%d) -> DISABLED "
                      "(circuit, or endwall off)", level_number);
        }
        return;
    }

    /* [R3 item 19] Custom registry tracks -- the procedural autotrack (level 90)
     * and user-built tracks (slots >= 37) -- load with g_active_td6_level == 0
     * and a level number OUTSIDE the 1..40 native table, so without this they
     * fell straight through to the "out of table range -> disable" path below and
     * got NO end-of-road boundary wall. The autotrack centreline is an OPEN path
     * (tg_build_centerline wanders from the origin and never closes), so a car
     * that reverses off the grid or overruns the finish drove straight off the
     * end of the strip into the void -- the user's "car leaves the map". Cap both
     * physical ends of the MAIN ROAD exactly as the TD6 P2P path above does; the
     * forward/reverse contact resolver (fwd_rev_resolve_contact, with its
     * penetration-reject guard) turns these sentinels into a solid invisible
     * wall. trackgen emits a matching VISIBLE wall mesh at the same ends
     * (tg_emit_end_wall). Circuit registry tracks loop and need no cap. Shares
     * the TD5RE_TD6_ENDWALL knob (default on). */
    if (td5_track_registry_has_level(level_number)) {
        static int s_endwall_reg = -1;
        int circuit = td5_track_registry_is_circuit_for_level(level_number);
        int ring = td5_track_get_ring_length();
        if (ring <= 16) ring = s_span_count;   /* fallback if ring not yet resolved */
        if (s_endwall_reg < 0)
            s_endwall_reg = td5_env_flag_on("TD5RE_TD6_ENDWALL");
        if (s_endwall_reg && !circuit && ring > 16) {
            s_boundary_fwd_sentinel = 2;
            s_boundary_rev_sentinel = ring - 3;
            TD5_LOG_I(LOG_TAG,
                      "boundary sentinels: custom P2P (level=%d) -> END CAPS "
                      "fwd=%d rev=%d (ring=%d span_count=%d)", level_number,
                      s_boundary_fwd_sentinel, s_boundary_rev_sentinel, ring,
                      s_span_count);
        } else {
            s_boundary_fwd_sentinel = -1;
            s_boundary_rev_sentinel = 9999;
            TD5_LOG_I(LOG_TAG,
                      "boundary sentinels: custom track (level=%d) -> DISABLED "
                      "(circuit, or endwall off)", level_number);
        }
        return;
    }

    if (level_number < 1 || level_number > 40) {
        s_boundary_fwd_sentinel = -1;
        s_boundary_rev_sentinel = 9999;
        TD5_LOG_W(LOG_TAG,
                  "boundary sentinels: level=%d out of table range, disabling",
                  level_number);
        return;
    }
    s_boundary_fwd_sentinel = s_level_boundary_sentinels[level_number - 1][0];
    s_boundary_rev_sentinel = s_level_boundary_sentinels[level_number - 1][1];
    /* [DRAG LENGTHEN] The drag strip was lengthened by inserting clean spans at
     * s_drag_insert_span; a boundary that sat AFTER the insertion point has shifted
     * down-track by s_drag_extra_spans. Move it so the end-of-corridor wall stays
     * at the real (shifted) end instead of capping mid-strip on an inserted span
     * (which is what blocked the car at the OLD position). */
    if (s_drag_applied_repeats && s_drag_extra_spans > 0) {
        if (s_boundary_fwd_sentinel >= s_drag_insert_span)
            s_boundary_fwd_sentinel += s_drag_extra_spans;
        if (s_boundary_rev_sentinel >= s_drag_insert_span)
            s_boundary_rev_sentinel += s_drag_extra_spans;
        TD5_LOG_I(LOG_TAG,
                  "boundary sentinels: drag-shifted (ins=%d extra=%d) -> fwd=%d rev=%d",
                  s_drag_insert_span, s_drag_extra_spans,
                  s_boundary_fwd_sentinel, s_boundary_rev_sentinel);
    }
    /* [DRAG LENGTH] Vanilla walls the drag straight off at span 240, but the strip
     * has straight road WITH scenery to ~span 299. Push the forward end-cap (the
     * higher of the two sentinels) out to the strip end so a LONGER drag can use
     * that existing road. */
    if (g_td5.drag_race_enabled) {
        int ring2 = g_td5.track_span_ring_length;
        int cap2  = (ring2 > 8) ? (ring2 - 2) : -1;
        s_drag_vanilla_far = (s_boundary_fwd_sentinel >= s_boundary_rev_sentinel)
                             ? s_boundary_fwd_sentinel : s_boundary_rev_sentinel;
        if (cap2 > 0) {
            if (s_boundary_fwd_sentinel >= s_boundary_rev_sentinel) {
                if (s_boundary_fwd_sentinel < cap2) s_boundary_fwd_sentinel = cap2;
            } else {
                if (s_boundary_rev_sentinel < cap2) s_boundary_rev_sentinel = cap2;
            }
            TD5_LOG_I(LOG_TAG, "boundary sentinels: drag forward-cap -> %d (fwd=%d rev=%d)",
                      cap2, s_boundary_fwd_sentinel, s_boundary_rev_sentinel);
        }
    }
    TD5_LOG_I(LOG_TAG,
              "boundary sentinels: level=%d fwd=%d rev=%d",
              level_number, s_boundary_fwd_sentinel, s_boundary_rev_sentinel);
}

/* [DRAG END WALL 2026-07-23] Pull the drag strip's DOWN-TRACK boundary wall in to
 * just past the finish line. bind_boundary_sentinels() pushes that wall out to the
 * strip end (ring-2) so a LONG/EPIC drag can use the whole strip, but that leaves a
 * long drivable corridor past the finish for SHORT/MEDIUM distances — a car that has
 * already finished (e.g. the leader in MP, still under throttle while others race)
 * keeps rolling forward and drives through the stadium stands at the end of the road.
 * Called from td5_game.c once the finish span is known (AFTER bind ran, so this
 * override sticks). finish_span = race finish span; runoff = braking spans allowed
 * past it. The down-track wall is the REVERSE sentinel (fwd is the
 * upstream back-wall behind the spawn). No-op unless a drag race is active. */
void td5_track_set_drag_end_wall(int finish_span, int runoff)
{
    int ring, cap, wall;
    if (!g_td5.drag_race_enabled) return;
    if (finish_span < 0) return;
    ring = g_td5.track_span_ring_length;
    cap  = (ring > 4) ? (ring - 2) : finish_span;
    wall = finish_span + (runoff > 0 ? runoff : 0);
    /* [DRAG END WALL @ STANDS 2026-09-28] Put the wall where the STANDS end,
     * not a fixed run-off past the finish. SHORT/MEDIUM finish inside the
     * original stadium, whose stands run to the vanilla far cap (span 240);
     * LONG/EPIC tile the stands ~30 spans past the finish
     * (td5_render_drag_stadium_extension, finish_z - 47000). A finish+24 wall
     * sat well short of the stands' end on the shorter layouts. */
    if (s_drag_vanilla_far > wall) wall = s_drag_vanilla_far;
    if (wall > cap) wall = cap;                 /* never past the strip end */
    if (wall < finish_span) wall = finish_span; /* always clear the finish line */
    /* [DRAG END WALL SENTINEL 2026-09-28] The DOWN-TRACK wall is the REVERSE
     * sentinel. td5_physics.c runs BOTH boundary handlers on every racer every
     * tick; "reverse" is the far end cap (active once chassis_span >=
     * boundary-1, outward normal pointing back upstream), "forward" is the back
     * wall behind the grid (active while chassis_span <= boundary+1). Vanilla's
     * level-30 pair {104, 240} is exactly that: 104 behind the spawn at 115,
     * 240 down the strip. The earlier [CHUNK 4 fix] wrote the finish wall into
     * the FORWARD sentinel, which (a) deleted the back wall and (b) made the
     * whole strip "behind" a wall whose probes read as bogus -2000+ penetrations
     * and were rejected, while the real far cap stayed at ring-2 past the
     * stands, so a finished car drove straight through the grandstands. */
    s_boundary_rev_sentinel = wall;
    TD5_LOG_I(LOG_TAG,
              "drag end wall: finish=%d runoff=%d vanilla_far=%d -> wall=%d (fwd=%d rev=%d ring=%d)",
              finish_span, runoff, s_drag_vanilla_far, wall,
              s_boundary_fwd_sentinel, s_boundary_rev_sentinel, ring);
}

static void fwd_rev_resolve_contact(TD5_Actor *actor,
                                    const TD5_StripSpan *sp,
                                    const TD5_StripVertex *base_v,
                                    const TD5_StripVertex *end_v,
                                    int reverse_mode,
                                    TD5_Vec3_Fixed *probe_block,
                                    int pi,
                                    int boundary)
{
    /* Outward normal perpendicular to the edge (base -> end), rotated
     * 90° out of the playable region. In Forward the edge goes (base -> end)
     * and outward = (end.z - base.z, base.x - end.x). In Reverse both
     * signs flip so the normal points back upstream. */
    int32_t edge_dx, edge_dz, nx, nz;
    if (!reverse_mode) {
        edge_dx = (int32_t)end_v->x  - (int32_t)base_v->x;
        edge_dz = (int32_t)end_v->z  - (int32_t)base_v->z;
        nx = (int32_t)end_v->z  - (int32_t)base_v->z;  /* end.z - base.z */
        nz = (int32_t)base_v->x - (int32_t)end_v->x;   /* base.x - end.x */
    } else {
        edge_dx = (int32_t)base_v->x - (int32_t)end_v->x;
        edge_dz = (int32_t)base_v->z - (int32_t)end_v->z;
        nx = (int32_t)base_v->z - (int32_t)end_v->z;   /* base.z - end.z */
        nz = (int32_t)end_v->x  - (int32_t)base_v->x;  /* end.x - base.x */
    }

    /* Normalize to length 4096 (matches StoreRoundedVector3Ints @ 0x42CCD0). */
    float fnx = (float)nx;
    float fnz = (float)nz;
    float fmag = sqrtf(fnx * fnx + fnz * fnz);
    if (fmag < 0.5f) return;
    int32_t nnx = (int32_t)(fnx / fmag * 4096.0f);
    int32_t nnz = (int32_t)(fnz / fmag * 4096.0f);

    /* Reference vertex used in the dot: base_v for Forward, end_v for Reverse.
     * [CONFIRMED raw disasm 0x406FE7]: psVar1 is the reference, and Reverse
     * swaps base/end relative to Forward. */
    const TD5_StripVertex *ref_v = reverse_mode ? end_v : base_v;

    int32_t probe_x = FP_TRUNC(probe_block[pi].x);
    int32_t probe_z = FP_TRUNC(probe_block[pi].z);

    /* Note the asymmetric decomposition: the Z term subtracts origin_z
     * before ref.z, while the X term subtracts ref.x before origin_x.
     * This matches the raw compiler output literally. */
    int64_t pen64 = (int64_t)((probe_z - sp->origin_z) - (int32_t)ref_v->z) * nnz
                  + (int64_t)((probe_x - (int32_t)ref_v->x) - sp->origin_x) * nnx;
    int32_t pen = (int32_t)((pen64 + ((pen64 >> 63) & 0xFFF)) >> 12);

    if (pen >= 0) return;  /* probe inside the playable region */

    /* [endwall 2026-06-18] A penetration of THOUSANDS means the boundary span's
     * edge vertices momentarily resolve far from the probe — the historical TD6
     * "seam teleport" that forced the boundary handler off. Reject it so the
     * re-enabled end cap can never launch the car off the track; a legitimate
     * end-cap hit is small (the car decelerates against it each tick). Mirrors
     * the lateral wall's WALL_PEN_REJECT_LIMIT guard. */
    if (pen <= -2000) {
        /* Sampled like the lateral wall's reject warn: a car parked against
         * broken boundary geometry re-triggers this every sub-step (a drag
         * session logged ~90k of them). First 20, then every 4096th. */
        static unsigned s_fwd_reject_n = 0;
        if (++s_fwd_reject_n <= 20 || (s_fwd_reject_n & 0xFFF) == 0)
            TD5_LOG_W(LOG_TAG, "%s_contact: slot=%d boundary=%d pen=%d REJECTED (bogus) [n=%u]",
                      reverse_mode ? "reverse" : "forward", actor->slot_index,
                      boundary, pen, s_fwd_reject_n);
        return;
    }

    /* Tangent along the edge (NOT the outward normal) feeds the angle. */
    double rad = atan2((double)edge_dz, (double)edge_dx);
    int32_t wall_angle = (int32_t)(rad * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;

    /* side=-1 -> wall_response skips the track_contact_flag write, matching
     * the original's flag=0 branch of ApplyTrackSurfaceForceToActor. */
    td5_physics_wall_response(actor, wall_angle, pen, -1,
                              probe_block[pi].x, probe_block[pi].z);
    td5_physics_rebuild_pose(actor);

    TD5_LOG_I(LOG_TAG, "%s_contact: slot=%d probe=%d boundary=%d pen=%d angle=%d",
              reverse_mode ? "reverse" : "forward",
              actor->slot_index, pi, boundary, pen, wall_angle);
}

static void fwd_rev_handler(TD5_Actor *actor, int reverse_mode)
{
    if (td5_roam_active()) return;   /* [GEO FREE ROAM F2-B] no boundary sentinels in roam */
    if (!actor || !s_span_array || !s_vertex_table || s_span_count < 3) return;
    if (actor->world_pos.x == 0 && actor->world_pos.z == 0) return;

    /* Boundary sentinel span — set at level load from the per-level table
     * mirrored from original VA 0x00473820. Placeholder values {-1, 9999}
     * naturally fail the outer gate and disable the handler. */
    int boundary = reverse_mode ? s_boundary_rev_sentinel
                                : s_boundary_fwd_sentinel;
    if (boundary < 0 || boundary >= s_span_count) return;

    /* Outer gate [CONFIRMED raw disasm 0x406F77 / 0x00407107]:
     *   Forward: actor.track_span_raw > fwd_sentinel + 1 -> early exit
     *   Reverse: actor.track_span_raw < rev_sentinel - 1 -> early exit */
    int32_t chassis_span = (int32_t)actor->track_span_raw;
    if (!reverse_mode) {
        if (chassis_span > boundary + 1) return;
    } else {
        if (chassis_span < boundary - 1) return;
    }

    const TD5_StripSpan *sp = &s_span_array[boundary];
    TD5_StripVertex *base_v = vertex_at((int)sp->left_vertex_index);
    int count = span_lane_count(sp);
    TD5_StripVertex *end_v  = vertex_at((int)sp->left_vertex_index + count);
    if (!base_v || !end_v) return;

    TD5_Vec3_Fixed *probe_block = &actor->probe_FL;

    /* Iterate the car probe table. [COLL3D F2 2026-10-04] The original selects
     * the table by VEHICLE MODE [CONFIRMED @ 0x00406650 / 0x00443ED0]; both
     * tables were read straight out of TD5_d3d.exe .data:
     *     mode 0  @0x467384 = { 0, 1, 2, 3, -1, 0, 0, 0 }  -> 4 wheel probes
     *     mode 1  @0x46738C = { 0, 1, 2, 3,  4, 5, 6, 7 }  -> + 4 body corners
     * The consumer loop runs `do { idx = tbl[i]; if (idx < 0) return; ... }
     * while (i < 8)` [CONFIRMED @ 0x00406CC0], so the mode-0 table stops at the
     * -1 sentinel after 4 entries while the mode-1 table runs all 8. The port
     * hardcoded the mode-0 table for BOTH modes, so a tumbling car was only ever
     * contained by its four wheel probes and could clip a rail body-first.
     * Knob TD5RE_COLL3D_BODY_PROBES=0 reverts to the 4-probe table. */
    static const int8_t k_probe_table_mode0[8] = { 0, 1, 2, 3, -1, 0, 0, 0 };
    static const int8_t k_probe_table_mode1[8] = { 0, 1, 2, 3,  4, 5, 6, 7 };
    const int8_t *k_probe_table =
        (actor->vehicle_mode == 1 && coll3d_body_probes_enabled())
            ? k_probe_table_mode1 : k_probe_table_mode0;

    for (int i = 0; i < 8; i++) {
        int probe_idx = k_probe_table[i];
        if (probe_idx < 0) break;

        /* Per-probe gate — Forward: probe_span <= boundary, Reverse: equality.
         * Entries 0..3 keep the port's existing state block (wheel_probes)
         * byte-for-byte; the new entries 4..7 read the body-corner block.
         * NOTE the original's absolute pairing is state@(+0x00+idx*0x10) for
         * ALL 8 entries, which for 0..3 is body_probes, not wheel_probes — see
         * the OPEN divergence note in the commit message. Not changed here
         * because mode 0 is golden-trace guarded. */
        int probe_span = (probe_idx < 4)
                       ? (int)actor->wheel_probes[probe_idx].span_index
                       : (int)actor->body_probes[probe_idx - 4].span_index;
        if (!reverse_mode) {
            if (probe_span > boundary) continue;
        } else if (g_td5.drag_race_enabled) {
            /* [DRAG END WALL 2026-09-28] PORT-ONLY: a drag car can cross the
             * one-span end cap in a single tick at top speed; the vanilla
             * equality gate would then never see it. The strip is straight, so
             * the cap's edge line is still the right plane past it. */
            if (probe_span < boundary) continue;
        } else {
            if (probe_span != boundary) continue;
        }

        fwd_rev_resolve_contact(actor, sp, base_v, end_v, reverse_mode,
                                probe_block, probe_idx, boundary);
    }
}

void td5_track_resolve_forward_contacts(TD5_Actor *actor)
{
    fwd_rev_handler(actor, 0);
}

void td5_track_resolve_reverse_contacts(TD5_Actor *actor)
{
    fwd_rev_handler(actor, 1);
}

static int compute_span_center_world(int span_index,
                                     float *out_x,
                                     float *out_y,
                                     float *out_z)
{
    const TD5_StripSpan *sp;
    int lane_count;
    int vl0, vl1, vr0, vr1;
    TD5_StripVertex *src[4];
    float x, y, z;

    if (!s_span_array || !s_vertex_table || span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    if (sp->span_type == 9 || sp->span_type == 10)
        return 0;

    lane_count = span_lane_count(sp);
    if (lane_count < 1)
        lane_count = 1;

    get_quad_vertices(sp, lane_count / 2, &vl0, &vl1, &vr0, &vr1);
    src[0] = vertex_at(vl0);
    src[1] = vertex_at(vl1);
    src[2] = vertex_at(vr0);
    src[3] = vertex_at(vr1);

    /* Average of 4 corner positions in integer-coord float space */
    x = (float)(sp->origin_x + src[0]->x + sp->origin_x + src[1]->x +
                sp->origin_x + src[2]->x + sp->origin_x + src[3]->x) * 0.25f;
    y = (float)(sp->origin_y + src[0]->y + sp->origin_y + src[1]->y +
                sp->origin_y + src[2]->y + sp->origin_y + src[3]->y) * 0.25f;
    z = (float)(sp->origin_z + src[0]->z + sp->origin_z + src[1]->z +
                sp->origin_z + src[2]->z + sp->origin_z + src[3]->z) * 0.25f;

    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    if (out_z) *out_z = z;
    return 1;
}

/* [round Z ZF item 2] see td5_track.h */
int td5_track_get_span_row_ends(int span_index, int out_a[3], int out_b[3])
{
    const TD5_StripSpan *sp;
    const TD5_StripVertex *a, *b;
    int lanes, vl0, vl1, vr0, vr1;
    if (!s_span_array || !s_vertex_table || span_index < 0 || span_index >= s_span_count)
        return 0;
    sp = &s_span_array[span_index];
    if (sp->span_type == 9 || sp->span_type == 10)
        return 0;
    lanes = span_lane_count(sp);
    if (lanes < 1) lanes = 1;
    get_quad_vertices(sp, 0, &vl0, &vl1, &vr0, &vr1);
    a = vertex_at(vl0);
    get_quad_vertices(sp, lanes - 1, &vl0, &vl1, &vr0, &vr1);
    b = vertex_at(vl1);
    if (!a || !b) return 0;
    out_a[0] = sp->origin_x + a->x; out_a[1] = sp->origin_y + a->y; out_a[2] = sp->origin_z + a->z;
    out_b[0] = sp->origin_x + b->x; out_b[1] = sp->origin_y + b->y; out_b[2] = sp->origin_z + b->z;
    return 1;
}

int td5_track_get_span_center_world(int span_index,
                                    int *out_x, int *out_y, int *out_z)
{
    const TD5_StripSpan *sp;
    int lane_count;
    int vl0, vl1, vr0, vr1;
    TD5_StripVertex *src[4];

    if (out_x) *out_x = 0;
    if (out_y) *out_y = 0;
    if (out_z) *out_z = 0;

    if (!s_span_array || !s_vertex_table || span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    if (sp->span_type == 9 || sp->span_type == 10)
        return 0;

    lane_count = span_lane_count(sp);
    if (lane_count < 1)
        lane_count = 1;

    get_quad_vertices(sp, lane_count / 2, &vl0, &vl1, &vr0, &vr1);
    src[0] = vertex_at(vl0);
    src[1] = vertex_at(vl1);
    src[2] = vertex_at(vr0);
    src[3] = vertex_at(vr1);
    if (!src[0] || !src[1] || !src[2] || !src[3])
        return 0;

    if (out_x) *out_x = sp->origin_x + (src[0]->x + src[1]->x + src[2]->x + src[3]->x) / 4;
    if (out_y) *out_y = sp->origin_y + (src[0]->y + src[1]->y + src[2]->y + src[3]->y) / 4;
    if (out_z) *out_z = sp->origin_z + (src[0]->z + src[1]->z + src[2]->z + src[3]->z) / 4;
    return 1;
}

int td5_track_get_span_lane_world(int span_index, int sub_lane,
                                   int *out_x, int *out_y, int *out_z)
{
    const TD5_StripSpan *sp;
    int lane_count;
    int vl0, vl1, vr0, vr1;
    TD5_StripVertex *src[4];

    if (out_x) *out_x = 0;
    if (out_y) *out_y = 0;
    if (out_z) *out_z = 0;

    if (!s_span_array || !s_vertex_table || span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    if (sp->span_type == 9 || sp->span_type == 10)
        return 0;

    lane_count = span_lane_count(sp);
    if (lane_count < 1)
        lane_count = 1;
    if (sub_lane < 0) sub_lane = 0;
    if (sub_lane >= lane_count) sub_lane = lane_count - 1;

    get_quad_vertices(sp, sub_lane, &vl0, &vl1, &vr0, &vr1);
    src[0] = vertex_at(vl0);
    src[1] = vertex_at(vl1);
    src[2] = vertex_at(vr0);
    src[3] = vertex_at(vr1);
    if (!src[0] || !src[1] || !src[2] || !src[3])
        return 0;

    /* Original FUN_00445f10 @ 0x445FB8-0x445FF7 returns 24.8 fixed-point:
     *   world = ((sum_of_4_verts * 0x100) / 4) + origin * 0x100
     * Callers in td5_game.c (spawn) and td5_physics.c (ground snap) both
     * treat this as 24.8 FP. */
    {
        int sum_x = src[0]->x + src[1]->x + src[2]->x + src[3]->x;
        int sum_y = src[0]->y + src[1]->y + src[2]->y + src[3]->y;
        int sum_z = src[0]->z + src[1]->z + src[2]->z + src[3]->z;
        if (out_x) *out_x = (sum_x * 0x100) / 4 + sp->origin_x * 0x100;
        if (out_y) *out_y = (sum_y * 0x100) / 4 + sp->origin_y * 0x100;
        if (out_z) *out_z = (sum_z * 0x100) / 4 + sp->origin_z * 0x100;
    }
    /* [perf/log-hygiene] This fires per-lane every frame — silent unless
     * TD5RE_TRACE_SPANS=1 (was an unconditional [INF] that flooded the log to
     * ~1 GB and stalled the frame loop with per-frame disk I/O). */
    {
        static int s_trace_spans = -1;
        if (s_trace_spans < 0) {
            const char *e = getenv("TD5RE_TRACE_SPANS");
            s_trace_spans = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (s_trace_spans)
            TD5_LOG_I(LOG_TAG,
                      "span_lane_world: span=%d lane=%d world=(%d,%d,%d) [24.8 FP]",
                      span_index, sub_lane,
                      out_x ? *out_x : 0, out_y ? *out_y : 0, out_z ? *out_z : 0);
    }
    return 1;
}

/* [STUCK RECOVERY 2026-06-15] Compute a "respawn a few spans back, centred"
 * pose for the player car-recovery feature. Given the actor's current span and
 * how many spans to back up, this resolves:
 *   - a valid TARGET span a few spans behind (wrapping on a closed circuit,
 *     clamping at span 0 on a point-to-point route),
 *   - the CENTER sub-lane of that span (same lane_count/2 convention as
 *     td5_track_get_span_center_world / the grid re-anchor at spawn),
 *   - the center-lane world XZ (and Y) in 24.8 fixed-point.
 * The forward HEADING for the pose is left to td5_track_compute_heading(), which
 * the caller invokes on the actor after writing the span (mirrors the spawn-pose
 * sequence in td5_game.c InitRace).
 *
 * Returns 1 and fills *out_span / *out_sub_lane / *out_x / *out_y / *out_z on
 * success, 0 if no track is loaded or no drivable span could be resolved (e.g.
 * the only candidates are junction span-types 9/10, which have no center quad).
 * Any out-pointer may be NULL. */
int td5_track_get_recovery_pose(int from_span, int spans_back,
                                int *out_span, int *out_sub_lane,
                                int *out_x, int *out_y, int *out_z)
{
    int span_count = s_span_count;
    int ring = g_td5.track_span_ring_length;
    int target, lane_count, center_lane, tries;

    if (out_span)     *out_span = from_span;
    if (out_sub_lane) *out_sub_lane = 0;
    if (out_x) *out_x = 0;
    if (out_y) *out_y = 0;
    if (out_z) *out_z = 0;

    if (!s_span_array || !s_vertex_table || span_count <= 0)
        return 0;
    if (spans_back < 0) spans_back = 0;

    /* Step back. On a closed circuit (ring length valid) wrap within the ring so
     * a recovery near the start/finish line lands just before it rather than at
     * span 0; on a point-to-point route clamp to the first span. */
    if (ring > 1 && ring <= span_count && from_span > ring && s_jump_entries && s_jump_entry_count > 0) {
        /* [R1016 K] A corridor span is not ring + n: stepping back by modulo landed a
         * broken-down car on an unrelated main span. Step back ALONG the corridor and,
         * past its start, onto the main road it left. */
        int j, found = 0;
        target = from_span - spans_back;
        for (j = 0; j < s_jump_entry_count && !found; j++) {
            const uint16_t *e = (const uint16_t *)(s_jump_entries + j * 6);
            if (from_span >= (int)e[0] && from_span <= (int)e[1]) {
                found = 1;
                if (target < (int)e[0]) {
                    int over = (int)e[0] - target;           /* spans past the corridor start */
                    target = (int)(int16_t)e[2] - over;      /* F + 1 is base; the fork span is base - 1 */
                    if (target < 0) target = 0;
                }
            }
        }
        if (!found) target = ((from_span % ring) + ring) % ring;
    } else if (ring > 1 && ring <= span_count) {
        int base = from_span % ring;
        if (base < 0) base += ring;
        target = ((base - spans_back) % ring + ring) % ring;
    } else {
        target = from_span - spans_back;
        if (target < 0) target = 0;
    }

    /* The stepped-back span could be a junction piece (type 9/10) that has no
     * usable center quad. Walk forward toward the original span until a drivable
     * span is found (bounded so we never loop forever). */
    for (tries = 0; tries <= spans_back; tries++) {
        const TD5_StripSpan *sp;
        if (target < 0 || target >= span_count) break;
        sp = &s_span_array[target];
        if (sp->span_type != 9 && sp->span_type != 10)
            break;
        target++;
    }
    if (target < 0 || target >= span_count)
        target = (from_span >= 0 && from_span < span_count) ? from_span : 0;

    {
        const TD5_StripSpan *sp = &s_span_array[target];
        lane_count = span_lane_count(sp);
    }
    if (lane_count < 1) lane_count = 1;
    center_lane = lane_count / 2;   /* center lane (matches span-center sampling) */

    if (!td5_track_get_span_lane_world(target, center_lane, out_x, out_y, out_z))
        return 0;

    if (out_span)     *out_span = target;
    if (out_sub_lane) *out_sub_lane = center_lane;
    TD5_LOG_I(LOG_TAG,
              "recovery_pose: from_span=%d back=%d -> span=%d center_lane=%d/%d",
              from_span, spans_back, target, center_lane, lane_count);
    return 1;
}

/* Byte-faithful port of InitActorTrackSegmentPlacement @ 0x00445F10.
 *
 * Disassembly summary (push EBX/EBP/ESI, ESI = param_1 = &actor+0x80,
 * later EBX = param_2 from [ESP+0x18]):
 *
 *   sVar4 = *param_1;                                              [0F BF 0E]
 *   param_1[2] = sVar4;                                            [66 89 4E 04]
 *   param_1[3] = sVar4;                                            [66 89 4E 06]
 *   pbVar1 = g_trackStripRecords + sVar4 * 0x18;                   [LEA EDX+ECX*8]
 *   iVar7 = (int)(char)param_1[6];                                 [MOVSX EAX, BYTE [ESI+0xC]]
 *   uVar5 = *(ushort *)(pbVar1 + 4);
 *   cVar2 = g_trackContactNormalYLut[(uint)*pbVar1 * 2];     // = k_quad_vertex_offsets[type][0]
 *   cVar3 = DAT_00474e41[(uint)*pbVar1 * 2];     // = k_quad_vertex_offsets[type][1]
 *   uVar6 = *(ushort *)(pbVar1 + 6);
 *   if ((int)(pbVar1[3] & 0xf) <= iVar7) {       // sub_lane >= lane_count
 *       iVar7 = (pbVar1[3] & 0xf) - 1;
 *       *(char *)(param_1 + 6) = (char)iVar7;    // writeback clamp
 *   }
 *   iVar9 = (int)cVar3 + (uint)uVar6 + iVar7;    // right_vertex_base
 *   iVar7 = iVar7 + (int)cVar2 + (uint)uVar5;    // left_vertex_base
 *   iVar10 = iVar7 * 6;                          // stride 6 (3 shorts)
 *   iVar8 = iVar9 * 6;
 *   sum_x = vpool[iVar7+1].x + vpool[iVar9+1].x + vpool[iVar7].x + vpool[iVar9].x
 *   x = ((sum_x << 8) + ((sum_x<<8)>>31 & 3)) >> 2 + origin_x * 0x100   [SHL/CDQ/AND/ADD/SAR pattern]
 *   ...same for y/z using +2/+8 and +4/+10 shorts...
 *
 * The "+ (x>>31 & 3)" is the compiler-generated sign bias for SAR-by-2 to
 * implement signed division by 4 that rounds toward zero — equivalent to C
 * `int /4`. We use plain `/4` here for clarity.
 *
 * Side effects on the actor (via param_1 = &actor+0x80):
 *   - +0x84 (span_accum)  <- span_raw
 *   - +0x86 (span_high)   <- span_raw
 *   - +0x8C (sub_lane)    <- clamped to lane_count-1 if >= lane_count
 *
 * Writes 24.8 fixed-point world position to out_pos[0..2]
 * (matches actor +0x1FC/+0x200/+0x204 layout).
 */
/* Forward declaration — table itself is defined later in this file. */
static const int8_t k_quad_vertex_offsets[12][2];

void td5_track_init_actor_segment_placement(int16_t *actor_at_0x80, int32_t *out_pos)
{
    int16_t  span_raw;
    int      span_index;
    const TD5_StripSpan *sp;
    int      type;
    int      lane_nibble;
    int      sub_lane;
    int8_t   left_off, right_off;
    int      left_vert_base, right_vert_base;
    int      left_idx0, left_idx1, right_idx0, right_idx1;
    TD5_StripVertex *vL0, *vL1, *vR0, *vR1;
    int      sum;

    if (!actor_at_0x80 || !out_pos)
        return;

    span_raw = actor_at_0x80[0];

    /* 0x00445F1A-21: param_1[2] = span; param_1[3] = span (init span_accum + span_high). */
    actor_at_0x80[2] = span_raw;
    actor_at_0x80[3] = span_raw;

    span_index = (int)span_raw;

    /* Out-of-range or no track: leave out_pos zero (defensive — original
     * dereferences strip[span] directly with no range check). */
    if (out_pos) { out_pos[0] = 0; out_pos[1] = 0; out_pos[2] = 0; }

    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count)
        return;

    sp = &s_span_array[span_index];

    /* sub_lane: SIGN-EXTENDED char read from actor +0x8C
     * (= (char *)(actor_at_0x80 + 6) = byte +0xC from actor_at_0x80). */
    sub_lane = (int)*((const int8_t *)(actor_at_0x80) + 12);

    type = (int)sp->span_type;
    lane_nibble = ((const uint8_t *)sp)[3] & 0x0F;  /* (pbVar1[3] & 0xf) */

    /* DAT_00474E40 / DAT_00474E41 per-type pair (spawn vertex offsets). */
    if (type >= 0 && type < 12) {
        left_off  = (int8_t)k_quad_vertex_offsets[type][0];
        right_off = (int8_t)k_quad_vertex_offsets[type][1];
    } else {
        left_off = 0;
        right_off = 0;
    }

    /* 0x00445F61-63: CMP EAX,EBP / JL — if lane_nibble <= sub_lane, clamp. */
    if (lane_nibble <= sub_lane) {
        sub_lane = lane_nibble - 1;
        /* 0x00445F68: MOV byte ptr [ESI+0xc], AL — writeback clamped value. */
        *((int8_t *)(actor_at_0x80) + 12) = (int8_t)sub_lane;
    }

    /* 0x00445F6B-6D:
     *   EDX = right_off + uVar6 + sub_lane    (right_vertex_base)
     *   EAX = sub_lane + left_off + uVar5     (left_vertex_base) */
    left_vert_base  = sub_lane + (int)left_off  + (int)sp->left_vertex_index;
    right_vert_base = sub_lane + (int)right_off + (int)sp->right_vertex_index;

    /* Read 4 vertices: vL[base], vL[base+1], vR[base], vR[base+1]. */
    left_idx0  = left_vert_base;
    left_idx1  = left_vert_base + 1;
    right_idx0 = right_vert_base;
    right_idx1 = right_vert_base + 1;

    /* Defensive bounds — original has none. */
    if (left_idx0 < 0 || left_idx1 < 0 || right_idx0 < 0 || right_idx1 < 0)
        return;

    vL0 = vertex_at(left_idx0);
    vL1 = vertex_at(left_idx1);
    vR0 = vertex_at(right_idx0);
    vR1 = vertex_at(right_idx1);

    /* 0x00445F7C-FB5: out_pos[0] = ((sum_x * 0x100) / 4) + origin_x * 0x100
     * Order matches disasm (vL1, vR1, vL0, vR0). */
    sum = (int)vL1->x + (int)vR1->x + (int)vL0->x + (int)vR0->x;
    out_pos[0] = ((FP_SCALE(sum)) / 4) + sp->origin_x * 0x100;

    /* 0x00445FBD-FEB: out_pos[1] uses +0x02/+0x08 shorts (y component). */
    sum = (int)vL0->y + (int)vL1->y + (int)vR0->y + (int)vR1->y;
    out_pos[1] = ((FP_SCALE(sum)) / 4) + sp->origin_y * 0x100;

    /* 0x00445FF4-025: out_pos[2] uses +0x04/+0x0a shorts (z component). */
    sum = (int)vL1->z + (int)vL0->z + (int)vR1->z + (int)vR0->z;
    out_pos[2] = ((FP_SCALE(sum)) / 4) + sp->origin_z * 0x100;
}

/* Public accessor for the span's lane-count nibble used by InitializeRaceSession
 * callers. Mirrors the raw `(byte_3 & 0x0F)` read in
 * `InitActorTrackSegmentPlacement @ 0x00445F24` for the sub_lane clamp.
 * Returns 0 if the span index is out of range. */
int td5_track_span_lane_count_at(int span_index)
{
    if (!s_span_array || span_index < 0 || span_index >= s_span_count)
        return 0;
    return span_lane_count(&s_span_array[span_index]);
}

/* [ROUND 1021 A item 3] START ON AN AVENUE WITH A FORK AHEAD. A generated track's real fork may
 * begin its window under the start grid (td5_tg_realfork.c rf_grid_on): the road at the grid is
 * the avenue's widening, lanes(A) + lanes(B), and the original grid lanes (1 and 2) would put the
 * second column of cars on the CORRIDOR half of it, the half the type-8 decision at F sends into
 * link_next. A grid car is placed in the MAIN carriageway instead: the lane is clamped into the main
 * band of the fork that lies within 40 spans ahead (right corridor: main = the low sub-lanes, a
 * left one the high ones, fork_is_left). Where the road has no more lanes than the main half the
 * lane is returned unchanged, so every span before the widening and every track without a fork
 * near the grid is untouched. Generated tracks only (shipped TD5 forks keep their grid).
 * TD5RE_GRID_MAIN_LANE=0 restores the original lanes. */
int td5_track_grid_main_lane(int span, int lane)
{
    int q, lc, ring = g_td5.track_span_ring_length;
    if (!s_span_array || span < 0 || span >= s_span_count || lane < 1) return lane;
    if (!td5_trackgen_is_generated_slot(g_td5.track_index)) return lane;
    if (!td5_env_flag_on("TD5RE_GRID_MAIN_LANE")) return lane;
    if (ring <= 0 || ring > s_span_count) ring = s_span_count;
    lc = span_lane_count(&s_span_array[span]);
    for (q = span; q <= span + 40 && q + 1 < ring; q++) {
        int la, k, loop_span = 0, lo, hi, out = lane;
        if (s_span_array[q].span_type != 8) continue;
        for (k = 0; k < s_sl_n; k++) if (s_sl[k].D == q) loop_span = 1;
        if (loop_span) continue;
        la = span_lane_count(&s_span_array[q + 1]);
        if (la < 1 || la >= lc) return lane;
        lo = fork_is_left(q) ? lc - la : 0;
        hi = fork_is_left(q) ? lc - 1 : la - 1;
        if (out < lo) out = lo;
        if (out > hi) out = hi;
        if (out != lane)
            TD5_LOG_I(LOG_TAG, "grid lane: span %d (%d lanes) fork at %d main half %d..%d: lane %d -> %d",
                      span, lc, q, lo, hi, lane, out);
        return out;
    }
    return lane;
}

/* [LANE ASSIST 2026-06-28] Pure forward (span,sub_lane) step. Mirrors the
 * crossing-bit 0x01 (Forward) branch of resolve_neighbor() — itself a port of
 * UpdateActorTrackPosition @ 0x004440F0 — but does NOT mutate any actor state:
 *   - type 8  (forward junction): sub_lane < next_lanes -> main road (span+1),
 *     else commit to branch via link_next with sub_lane += branch_lanes -
 *     cur_lanes [CONFIRMED @ 0x004440F0]. fork_commit=0 always stays on span+1.
 *   - type 10 (sentinel end): always follow link_next, same lane remap.
 *   - default: span+1 with the cross-span lane-base adjust sub_lane += h_off -
 *     dest_h [CONFIRMED @ 0x00444414]; never bridges the main<->branch array
 *     split (same ring-boundary guard the debug neighbour walk uses), wrapping
 *     within the ring on a closed circuit and stopping on a point-to-point.
 * Returns 1 and fills out_span/out_sub on success; 0 if it would leave the
 * span array (end of a point-to-point route, or a dangling junction link). */
static int laneassist_step_forward(int span_idx, int sub_lane, int fork_commit,
                                   int *out_span, int *out_sub)
{
    const TD5_StripSpan *sp;
    int new_span, cur_lanes, h_off, ring, is_circuit;

    if (span_idx < 0 || span_idx >= s_span_count) return 0;
    sp = &s_span_array[span_idx];
    cur_lanes = span_lane_count(sp);
    h_off     = span_height_offset(sp);
    ring      = g_td5.track_span_ring_length;
    is_circuit = g_track_is_circuit;
    new_span  = span_idx + 1;

    switch (sp->span_type) {
    case 8: {  /* JUNCTION_FWD */
        int next_idx = span_idx + 1;
        if (next_idx >= 0 && next_idx < s_span_count) {
            int next_lanes = span_lane_count(&s_span_array[next_idx]);
            int b = (int)sp->link_next;              /* branch corridor */
            int bl = (b >= 0 && b < s_span_count) ? span_lane_count(&s_span_array[b]) : 0;
            if (fork_commit && fork_is_left(span_idx) && bl > 0) {
                /* [TOPOLOGY-FIRST] LEFT corridor: the LOW lanes are the branch. */
                if (sub_lane < bl) { new_span = b; }
                else { new_span = next_idx; sub_lane -= bl; }
            } else if (!fork_commit || sub_lane < next_lanes) {
                new_span = next_idx;                 /* main road, no lane delta */
            } else {
                if (b >= 0 && b < s_span_count) {
                    sub_lane += bl - cur_lanes;       /* carry lane across fork */
                    new_span = b;
                } else {
                    new_span = next_idx;              /* fallback to main */
                }
            }
        }
        break;
    }
    case 10: {  /* SENTINEL_END: always follow forward link */
        int b = (int)sp->link_next;
        if (b >= 0 && b < s_span_count) {
            int bl = span_lane_count(&s_span_array[b]);
            if (!corr_end_keeps_lane(b))         /* [round F FD] a left corridor keeps its lane */
                sub_lane += bl - cur_lanes;
            new_span = b;
        }
        break;
    }
    default: {
        int next_idx = span_idx + 1;
        /* Don't silently cross the main<->branch array split (spans >= ring are
         * displaced branch corridors). On a closed circuit wrap to the start of
         * the ring; on a point-to-point route stop. */
        if (ring > 1 && span_idx < ring && next_idx >= ring) {
            if (is_circuit) next_idx -= ring;        /* -> 0 */
            else return 0;
        }
        if (next_idx >= 0 && next_idx < s_span_count) {
            int dest_h = span_height_offset(&s_span_array[next_idx]);
            sub_lane += h_off - dest_h;
        }
        new_span = next_idx;
        break;
    }
    }

    if (new_span < 0 || new_span >= s_span_count) return 0;
    *out_span = new_span;
    *out_sub  = sub_lane;
    return 1;
}

/* TD5RE_LANEASSIST_AVOID_SLOW (cached, default ON): never aim the steering aid at
 * a slow/off-road lane (grass / dirt / gravel / sidewalk-verge). */
static int laneassist_avoid_slow(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_LANEASSIST_AVOID_SLOW");
    }
    return v;
}

/* [LANE ASSIST 2026-06-28] Target lane-centre for one span.
 *   band == 0 (default): centre of ALL DRIVABLE lanes — the middle of the whole
 *     paved road width (slow/off-road lanes excluded), so the aid aligns the car
 *     to the road centre regardless of which lane it is in.
 *   band >= 1: centre of a `band`-wide group of adjacent lanes around `sub`
 *     (1 = single lane; 2 = centre of two), leaning toward the road interior.
 * With avoid-slow on (default) the aim NEVER includes a slow/off-road lane (grass/
 * dirt/gravel/verge): for the windowed mode `sub` is snapped to the nearest paved
 * lane first, and in both modes slow lanes are dropped from the average. Returns
 * 1 + fills ox/oz (24.8 FP world XZ), 0 if no lane sampled (e.g. a junction span). */
static int laneassist_band_center(int span, int sub, int band,
                                  int fork_thresh, int fork_side, int *ox, int *oz)
{
    int lc = td5_track_span_lane_count_at(span);
    int lo, hi, l, n = 0;
    int avoid = laneassist_avoid_slow();
    int forked = 0;
    int64_t sx = 0, sz = 0;
    if (lc < 1) lc = 1;
    if (sub < 0) sub = 0;
    if (sub > lc - 1) sub = lc - 1;

    /* [FORK DIVERGENCE 2026-06-29] When a fork lies ahead in the look-ahead AND
     * this span is already WIDENED for it (more lanes than the post-fork main road,
     * lc > fork_thresh = next_lanes), aim ONLY at the lanes of the branch the car is
     * committed to — the SAME partition the track walker uses: lanes [0,next_lanes)
     * feed the main road, [next_lanes,lc) feed the branch [CONFIRMED @ 0x004443e1 /
     * 0x004443f6]. Without this, band<=0 averages the FULL widened road and the aim
     * point lands on the central divider between the two branches (the bug). A
     * non-widened span (lc <= fork_thresh) has no divider, so it is left untouched
     * and behaves exactly as before. fork_thresh < 0 disables this entirely. */
    if (fork_thresh >= 0 && lc > fork_thresh) {
        if (fork_side != 0) { lo = fork_thresh; hi = lc - 1; }       /* branch side */
        else                { lo = 0;           hi = fork_thresh - 1; } /* main side */
        if (lo < 0)        lo = 0;
        if (hi > lc - 1)   hi = lc - 1;
        if (hi < lo)       hi = lo;
        forked = 1;
    } else if (band <= 0) {
        /* Centre of ALL drivable lanes (whole paved road). On a TD6-converted
         * track this range can include a sidewalk/verge lane that
         * td5_track_surface_is_slow() does not flag (full grip, zero drag —
         * see td5_track_td6_road_band's header comment), so it would
         * otherwise be averaged into the "road centre" and skew the aim off
         * the true centreline (the reported "too aggressive / wrong centre"
         * on TD6 tracks). Reuse the same widest-contiguous-run-of-one-
         * surface-class detector already proven for traffic lane selection
         * to exclude it here too. */
        if (avoid && g_active_td6_level > 0 && s_td6_surface_grid) {
            td5_track_td6_road_band(span, lc, &lo, &hi);
        } else {
            lo = 0;
            hi = lc - 1;
        }
    } else {
        if (band > lc) band = lc;
        if (avoid) sub = td5_track_nearest_road_lane(span, sub);  /* never centre on grass */
        if (band <= 1)             lo = sub;
        else if (sub * 2 < lc - 1) lo = sub;                 /* left half  -> [sub..] */
        else                       lo = sub - (band - 1);    /* right half -> [..sub] */
        if (lo < 0)          lo = 0;
        if (lo > lc - band)  lo = lc - band;
        hi = lo + band - 1;
    }

    for (l = lo; l <= hi; l++) {
        int x = 0, y = 0, z = 0;
        /* Exclude slow/off-road lanes from the averaged target. */
        if (avoid && td5_track_surface_is_slow(td5_track_get_span_lane_surface(span, l)))
            continue;
        if (td5_track_get_span_lane_world(span, l, &x, &y, &z)) { sx += x; sz += z; n++; }
    }
    if (n == 0) {
        /* Everything was slow/excluded — fall back to the geometric centre lane
         * (centre of the committed-fork window when diverging at a fork). */
        int x = 0, y = 0, z = 0;
        int fb = forked ? ((lo + hi) / 2) : ((band <= 0) ? (lc / 2) : sub);
        if (td5_track_get_span_lane_world(span, fb, &x, &y, &z)) {
            if (ox) *ox = x;
            if (oz) *oz = z;
            return 1;
        }
        return 0;
    }
    if (ox) *ox = (int)(sx / n);
    if (oz) *oz = (int)(sz / n);
    return 1;
}

int td5_track_laneassist_target(int from_span, int from_sub_lane,
                                int lookahead, int fork_commit, int fork_diverge,
                                int lane_band, int *out_x, int *out_z)
{
    /* A single forward span step never moves the lane centre more than ~1M world
     * units; a look-ahead that suddenly jumps far has crossed a route terminus
     * where the END sentinel links back to the start (the finish->start wrap on a
     * point-to-point route). Stop the look-ahead there rather than aim the target
     * back at the start line. 0x800000 (~8.4M) clears the largest legitimate
     * cumulative look-ahead (8 spans) with margin. */
    const int64_t LA_MAX_STEP = 0x800000;
    int64_t acc_x = 0, acc_z = 0, acc_w = 0;
    int span = from_span;
    int sub  = from_sub_lane;
    int32_t seed_x = 0, seed_z = 0;
    int have_seed;
    int i;
    /* Nearest upcoming forward-junction (fork) within the look-ahead, and the side
     * the car commits to. fork_step = the blend step that samples the fork span
     * (-1 = no fork ahead). fork_thresh = next_lanes (the lane index that divides
     * the two branches); fork_side 0 = main road [0,thresh), 1 = branch [thresh,lc). */
    int fork_step = -1, fork_thresh = -1, fork_side = 0;

    if (out_x) *out_x = 0;
    if (out_z) *out_z = 0;
    if (!s_span_array || !s_vertex_table || s_span_count <= 0)
        return 0;
    if (lookahead < 1) lookahead = 1;
    if (lookahead > 8) lookahead = 8;
    if (from_span < 0 || from_span >= s_span_count)
        return 0;

    if (lane_band < 0) lane_band = 0;   /* 0 = centre of all drivable lanes */
    if (lane_band > 4) lane_band = 4;

    have_seed = laneassist_band_center(from_span, from_sub_lane, lane_band,
                                       -1, 0, &seed_x, &seed_z);

    /* [FORK DIVERGENCE 2026-06-29] Scout the look-ahead for the nearest forward
     * junction (span_type 8). Decide which branch the car takes with the SAME rule
     * the track walker uses — sub_lane < next_lanes -> main road, else branch
     * [CONFIRMED @ 0x004443e1] — using the lane CARRIED forward by the identical
     * laneassist_step_forward walk, so the aim and the actual track resolution
     * agree. The approach spans (up to and including the fork) then aim at that
     * committed side, so the car diverges toward one branch a few spans before the
     * split instead of holding the central divider. */
    if (fork_commit && fork_diverge) {
        int ssp = from_span, ssub = from_sub_lane, k;
        for (k = 0; k <= lookahead; k++) {
            if (ssp >= 0 && ssp < s_span_count &&
                s_span_array[ssp].span_type == 8) {
                int nidx = ssp + 1;
                if (nidx >= 0 && nidx < s_span_count) {
                    int nlanes = span_lane_count(&s_span_array[nidx]);
                    /* [TOPOLOGY-FIRST] a LEFT corridor owns the LOW lanes: the
                     * divider index is the branch lane count, and "side 0" is
                     * then the branch band. The aim only cares which band. */
                    if (fork_is_left(ssp)) {
                        int bb = (int)s_span_array[ssp].link_next;
                        int bl = (bb >= 0 && bb < s_span_count) ? span_lane_count(&s_span_array[bb]) : 0;
                        if (bl > 0) nlanes = bl;
                    }
                    fork_thresh = nlanes;
                    fork_side   = (ssub < nlanes) ? 0 : 1;   /* low band : high band */
                    fork_step   = k;
                    TD5_LOG_I(LOG_TAG,
                        "laneassist_fork: from=%d ahead_step=%d fork_span=%d "
                        "next_lanes=%d carried_sub=%d -> side=%s",
                        from_span, k, ssp, nlanes, ssub,
                        /* [round F FD] a LEFT fork's low band is its corridor */
                        fork_is_left(ssp) ? (fork_side ? "MAIN (left fork)" : "BRANCH (left fork)")
                                          : (fork_side ? "BRANCH" : "MAIN"));
                }
                break;   /* first fork only */
            }
            if (k == lookahead) break;
            {
                int nsp = ssp, nsub = ssub;
                if (!laneassist_step_forward(ssp, ssub, fork_commit, &nsp, &nsub))
                    break;
                ssp = nsp; ssub = nsub;
            }
        }
    }

    for (i = 1; i <= lookahead; i++) {
        int nx_span = span, nx_sub = sub;
        int lx = 0, lz = 0;
        int w;
        /* Bias the band to the committed fork side on the approach spans and the
         * fork span itself (step i <= fork_step); the post-fork corridor spans are
         * already on the chosen branch, so leave them at the whole-road centre. */
        int ft = (fork_step >= 0 && i <= fork_step) ? fork_thresh : -1;
        if (!laneassist_step_forward(span, sub, fork_commit, &nx_span, &nx_sub))
            break;
        span = nx_span;
        sub  = nx_sub;
        /* Junction pieces (type 9/10) have no centre quad; skip the sample but
         * keep walking so the look-ahead spans the junction. Target is the centre
         * of a `lane_band`-wide group of lanes (more forgiving than one lane). */
        if (!laneassist_band_center(span, sub, lane_band, ft, fork_side, &lx, &lz))
            continue;
        /* Terminus / bad-link guard: if a sample is implausibly far from the seed
         * span, the look-ahead has wrapped past the finish — stop here. */
        if (have_seed) {
            int64_t ddx = (int64_t)lx - seed_x, ddz = (int64_t)lz - seed_z;
            if (ddx < 0) ddx = -ddx;
            if (ddz < 0) ddz = -ddz;
            if (ddx > LA_MAX_STEP || ddz > LA_MAX_STEP)
                break;
        }
        /* Near-weighted blend: nearer look-ahead spans dominate so the aim point
         * sits a couple spans ahead and eases smoothly as the car advances. */
        w = lookahead - i + 1;
        acc_x += (int64_t)lx * w;
        acc_z += (int64_t)lz * w;
        acc_w += w;
    }

    if (acc_w == 0)
        return 0;
    if (out_x) *out_x = (int)(acc_x / acc_w);
    if (out_z) *out_z = (int)(acc_z / acc_w);
    return 1;
}

/* [LANE ASSIST 2026-06-28] Diagnostic sweep: walks ONE continuous lane forward
 * from `start` for up to `count` spans — exactly the path the steering aid
 * follows for a car — and logs the look-ahead lane-centre target (and the
 * inter-step delta) at each span. The lane is CARRIED across junctions with
 * laneassist_step_forward (the confirmed remap sub_lane += branch_lanes -
 * cur_lanes at forks), so a trace run can CONFIRM the target line is continuous
 * across fork/merge spans (types 8/9/10/11): the d=() between consecutive steps
 * stays in the same band at the <FORK/MERGE> rows as on straight spans, with no
 * jump. (Seeding each span from its own centre lane instead would introduce a
 * re-centring jump at every lane-count change that the feature never produces —
 * which is why this carries the lane.) Inert unless explicitly invoked (env-gated
 * by the caller in td5_laneassist.c). Logs to race.log via the "track" tag. */
void td5_track_laneassist_sweep_diag(int start, int count, int lookahead,
                                     int fork_commit, int fork_diverge, int lane_band)
{
    int prev_ok = 0;
    int32_t prev_x = 0, prev_z = 0;
    int span, sub, i;

    if (!s_span_array || s_span_count <= 0) {
        TD5_LOG_I(LOG_TAG, "laneassist_sweep: no track loaded");
        return;
    }
    if (start < 0) start = 0;
    if (start >= s_span_count) return;
    if (count <= 0) count = 64;

    span = start;
    {
        int lc0 = span_lane_count(&s_span_array[span]);
        sub = (lc0 < 1 ? 1 : lc0) / 2;   /* seed from centre lane, then CARRY it */
    }

    TD5_LOG_I(LOG_TAG, "laneassist_sweep BEGIN start=%d count=%d seed_lane=%d "
              "lookahead=%d fork_commit=%d (span_count=%d ring=%d circuit=%d) "
              "[continuous-lane walk]",
              start, count, sub, lookahead, fork_commit, s_span_count,
              g_td5.track_span_ring_length, g_track_is_circuit);

    for (i = 0; i < count; i++) {
        const TD5_StripSpan *sp;
        int type, lc, nsp = span, nsub = sub;
        int32_t tx = 0, tz = 0;

        if (span < 0 || span >= s_span_count)
            break;
        sp = &s_span_array[span];
        type = (int)sp->span_type;
        lc   = span_lane_count(sp);

        if (td5_track_laneassist_target(span, sub, lookahead, fork_commit, fork_diverge, lane_band, &tx, &tz)) {
            if (prev_ok) {
                int32_t dx = tx - prev_x, dz = tz - prev_z;
                TD5_LOG_I(LOG_TAG,
                    "laneassist_sweep span=%d sub=%d type=%d lc=%d tgt=(%d,%d) d=(%d,%d)%s",
                    span, sub, type, lc, tx, tz, dx, dz,
                    (type == 8 || type == 9 || type == 10 || type == 11)
                        ? " <FORK/MERGE>" : "");
            } else {
                TD5_LOG_I(LOG_TAG,
                    "laneassist_sweep span=%d sub=%d type=%d lc=%d tgt=(%d,%d) d=(start)",
                    span, sub, type, lc, tx, tz);
            }
            prev_x = tx; prev_z = tz; prev_ok = 1;
        } else {
            TD5_LOG_I(LOG_TAG,
                "laneassist_sweep span=%d sub=%d type=%d lc=%d -> NO TARGET",
                span, sub, type, lc);
            prev_ok = 0;
        }

        /* Advance one span CARRYING the lane (the feature's own walk). */
        if (!laneassist_step_forward(span, sub, fork_commit, &nsp, &nsub))
            break;
        span = nsp; sub = nsub;
    }
    TD5_LOG_I(LOG_TAG, "laneassist_sweep END");
}

void rebuild_span_display_list_mapping(void)
{
    int *mapping;
    int entry_index = 0;

    if (!s_span_array || s_span_count <= 0 || s_models_display_list_count <= 0) {
        if (s_span_display_list_indices) {
            free(s_span_display_list_indices);
            s_span_display_list_indices = NULL;
        }
        return;
    }

    mapping = (int *)malloc((size_t)s_span_count * sizeof(int));
    if (!mapping)
        return;

    for (int span_index = 0; span_index < s_span_count; span_index++) {
        float sx, sy, sz;
        int assigned = entry_index;

        if (!compute_span_center_world(span_index, &sx, &sy, &sz)) {
            mapping[span_index] = (span_index > 0) ? mapping[span_index - 1] : 0;
            continue;
        }

        while (entry_index + 1 < s_models_display_list_count) {
            /* Skip entries that failed validation (offset == 0) */
            if (s_models_entry_offsets[entry_index] == 0 ||
                s_models_entry_offsets[entry_index + 1] == 0) {
                entry_index++;
                continue;
            }
            /* After relocation, mesh slots contain absolute pointers.
             * Read the first mesh pointer directly from each block. */
            const uint8_t *blk_a = s_models_blob + s_models_entry_offsets[entry_index];
            const uint8_t *blk_b = s_models_blob + s_models_entry_offsets[entry_index + 1];
            uint32_t cnt_a = *(const uint32_t *)blk_a;
            uint32_t cnt_b = *(const uint32_t *)blk_b;
            const TD5_MeshHeader *mesh_a, *mesh_b;
            float ax, az, bx, bz;
            float da, db;

            if (cnt_a == 0 || cnt_b == 0)
                break;

            /* [x64 Stage 3] The slot holds a blob OFFSET; resolve it through the
             * runtime mesh table. This is the bare `+4` first-entry idiom -- it
             * carries no `j`, so a grep for the usual `4 + j*4` shape misses it. */
            mesh_a = td5_track_runtime_mesh_for(*(const uint32_t *)(blk_a + 4));
            mesh_b = td5_track_runtime_mesh_for(*(const uint32_t *)(blk_b + 4));
            if (!mesh_a || !mesh_b)
                break;

            ax = mesh_a->bounding_center_x + mesh_a->origin_x;
            az = mesh_a->bounding_center_z + mesh_a->origin_z;
            bx = mesh_b->bounding_center_x + mesh_b->origin_x;
            bz = mesh_b->bounding_center_z + mesh_b->origin_z;

            da = (sx - ax) * (sx - ax) + (sz - az) * (sz - az);
            db = (sx - bx) * (sx - bx) + (sz - bz) * (sz - bz);
            if (db > da)
                break;

            entry_index++;
            assigned = entry_index;
        }

        mapping[span_index] = assigned;
    }

    if (s_span_display_list_indices)
        free(s_span_display_list_indices);
    s_span_display_list_indices = mapping;

}

/**
 * Compute world-space vertex position (24.8 fixed-point) from span origin
 * and vertex offset.
 */
static inline void vertex_world_pos(const TD5_StripSpan *sp,
                                     const TD5_StripVertex *v,
                                     int32_t *out_x, int32_t *out_y, int32_t *out_z)
{
    *out_x = FP_SCALE(((int32_t)sp->origin_x + (int32_t)v->x));
    *out_y = FP_SCALE(((int32_t)sp->origin_y + (int32_t)v->y));
    *out_z = FP_SCALE(((int32_t)sp->origin_z + (int32_t)v->z));
}

/**
 * Per-span-type vertex index offsets — DAT_00473c68 (int32, stride 8).
 * Stride-8 array: each "type row" has 2 columns of int32.
 *
 *   Col 0 (base 0x473c68) read by SampleTrackTargetPoint (0x00434836).
 *   Col 1 (base 0x473c6c) read by ComputeSignedTrackOffset (0x004346A3)
 *                              and ComputeTrackSpanProgress (0x004345E4).
 *
 * Both consumers add the value to (vertex_base + lane_count) to pick the
 * "end" vertex for 2-vertex interpolation.
 *
 * [CONFIRMED @ 0x00473C68 via mcp__ghidra__memory_read pool15 2026-05-14]
 * — Verified independently via 16-byte reads at 0x473c8c..0x473cb0 and
 * 4-byte single reads at each suspect cell. Earlier prior-port comment
 * had it shifted by 1 row AND used col 0 values for the col 1 consumer.
 *
 *   type:  0  1  2  3  4  5  6  7  8  9 10 11
 *   col0:  0  0 -1 -1 -2  0  0  0  0  0  0  0     <- SampleTrackTargetPoint
 *   col1:  0  0  0  0  0 -1 -1 -2  0  0  0  0     <- ComputeSignedTrackOffset
 *                                                    + ComputeTrackSpanProgress
 *
 * Effect of the prior bug:
 *   - SampleTrackTargetPoint picked the wrong right-end vertex on
 *     type-3/4/5/7/8/9 spans (now correctly only types 2/3/4 use col0).
 *   - ComputeSignedTrackOffset / ComputeTrackSpanProgress applied a
 *     non-zero offset on types 3/4/5/7/8/9 where col 1 is 0 — overshoot
 *     of 1 or 2 vertices. Now applies a non-zero offset only on
 *     types 5/6/7.
 *
 * See todo_ai_right_route_branches.md for the prior symptom (Moscow
 * RIGHT.TRK AI chase corrupted target).
 */
static const int8_t k_target_vertex_offsets[12][2] = {
    /* type  0 */ {  0,  0 },
    /* type  1 */ {  0,  0 },
    /* type  2 */ { -1,  0 },
    /* type  3 */ { -1,  0 },
    /* type  4 */ { -2,  0 },
    /* type  5 */ {  0, -1 },
    /* type  6 */ {  0, -1 },
    /* type  7 */ {  0, -2 },
    /* type  8 */ {  0,  0 },
    /* type  9 */ {  0,  0 },
    /* type 10 */ {  0,  0 },
    /* type 11 */ {  0,  0 },
};

/**
 * Per-span-type vertex index offsets — DAT_00474E40 / DAT_00474E41
 * (int8 pairs, stride 2). Read by InitActorTrackSegmentPlacement
 * (0x00445F10) when averaging 4 vertices (near+near+1 + far+far+1) to
 * place the actor in world space at spawn and ground-snap.
 *
 * Col 0 ("near" / left rail offset)  = DAT_00474E40
 * Col 1 ("far"  / right rail offset) = DAT_00474E41
 *
 * [CONFIRMED @ 0x00474E40 via memory_read, xref @ 0x00445F23/0x00445F2E]:
 *   row:   0   1   2   3   4   5   6   7   8   9  10  11
 *   col0:  0   0   0  -1  -1   0   0   0   0   0   0   0
 *   col1:  0   0   0   0   0   0  -1  -1   0   0   0   0
 *
 * This differs from DAT_00473C68 at types 2 and 4 (+0/+1 shift vs +1/+2
 * in the AI-target table). Conflating them caused Moscow spawn at span
 * offsets that land on type-2/4 spans to read vertex indices 1–2 apart
 * from the original, placing the actor hundreds of thousands of world
 * units off the intended edge.
 */
static const int8_t k_quad_vertex_offsets[12][2] = {
    /* type  0 */ {  0,  0 },
    /* type  1 */ {  0,  0 },
    /* type  2 */ {  0,  0 },
    /* type  3 */ { -1,  0 },
    /* type  4 */ { -1,  0 },
    /* type  5 */ {  0,  0 },
    /* type  6 */ {  0, -1 },
    /* type  7 */ {  0, -1 },
    /* type  8 */ {  0,  0 },
    /* type  9 */ {  0,  0 },
    /* type 10 */ {  0,  0 },
    /* type 11 */ {  0,  0 },
};

/**
 * Get the 4 corner vertex indices for a span quad at a given sub-lane.
 * Returns: vl0, vl1 (left pair), vr0, vr1 (right pair).
 * Applies DAT_00474E40/E41 per-span-type offsets — this is the spawn /
 * ground-snap / world-pose semantic, NOT the AI-target-point semantic.
 */
static void get_quad_vertices(const TD5_StripSpan *sp, int sub_lane,
                               int *vl0, int *vl1, int *vr0, int *vr1)
{
    int type = sp->span_type;
    int left_off = 0, right_off = 0;
    if (type >= 0 && type < 12) {
        left_off  = k_quad_vertex_offsets[type][0];
        right_off = k_quad_vertex_offsets[type][1];
    }
    int li = left_off  + sp->left_vertex_index  + sub_lane;
    int ri = right_off + sp->right_vertex_index + sub_lane;
    *vl0 = li;
    *vl1 = li + 1;
    *vr0 = ri;
    *vr1 = ri + 1;
}

/* [roam F1-T6a] public alias of get_quad_vertices (pure, reads no strip state). */
void td5_track_quad_vertices(const TD5_StripSpan *sp, int sub_lane,
                             int *vl0, int *vl1, int *vr0, int *vr1)
{
    get_quad_vertices(sp, sub_lane, vl0, vl1, vr0, vr1);
}

/* [RT lighting] World-space corners of one lane quad, ring-ordered
 * {vl0, vl1, vr1, vr0} (near-left, far-left, far-right, near-right), in FLOAT
 * world units (origin + vertex). Uses the same span-type-aware vertex layout
 * as the renderer/collision (get_quad_vertices). Returns 1, or 0 if unusable.
 * Fed to the ray-tracer's track BLAS (td5_rt.c). */
int td5_track_get_lane_quad_world(int span_index, int sub_lane, float out[4][3])
{
    const TD5_StripSpan *sp;
    int vl0, vl1, vr0, vr1;
    TD5_StripVertex *v[4];
    int i;
    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count) return 0;
    sp = &s_span_array[span_index];
    get_quad_vertices(sp, sub_lane, &vl0, &vl1, &vr0, &vr1);
    if (vl0 < 0 || vl1 < 0 || vr0 < 0 || vr1 < 0) return 0;
    v[0] = vertex_at(vl0); v[1] = vertex_at(vl1); v[2] = vertex_at(vr1); v[3] = vertex_at(vr0);
    for (i = 0; i < 4; i++) {
        if (!v[i]) return 0;
        out[i][0] = (float)((int32_t)sp->origin_x + (int32_t)v[i]->x);
        out[i][1] = (float)((int32_t)sp->origin_y + (int32_t)v[i]->y);
        out[i][2] = (float)((int32_t)sp->origin_z + (int32_t)v[i]->z);
    }
    return 1;
}

static uint32_t color_from_surface_attr(uint8_t attr, int lane_index, int lane_count)
{
    static const uint32_t k_surface_palette[16] = {
        0xFFFF4040, 0xFFFFA040, 0xFFFFFF40, 0xFF80FF40,
        0xFF40FF80, 0xFF40FFFF, 0xFF4080FF, 0xFF8040FF,
        0xFFFF40FF, 0xFFFF4080, 0xFFFF8040, 0xFFC0FF40,
        0xFF40FFC0, 0xFF40C0FF, 0xFFC040FF, 0xFFFF40C0
    };
    uint32_t color = k_surface_palette[attr & 0x0F];
    int brighten = (lane_count > 1) ? (lane_index * 20) / lane_count : 0;
    uint32_t r = ((color >> 16) & 0xFFu);
    uint32_t g = ((color >> 8) & 0xFFu);
    uint32_t b = (color & 0xFFu);

    r = (r + (uint32_t)brighten > 255u) ? 255u : r + (uint32_t)brighten;
    g = (g + (uint32_t)brighten > 255u) ? 255u : g + (uint32_t)brighten;
    b = (b + (uint32_t)brighten > 255u) ? 255u : b + (uint32_t)brighten;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static int surface_type_for_span_lane(const TD5_StripSpan *sp, int lane)
{
    uint8_t lane_mask;
    uint8_t attr;

    if (!sp)
        return TD5_SURFACE_DRY_ASPHALT;

    if (lane < 0)
        lane = 0;

    lane_mask = span_lane_bitmask(sp);
    attr = sp->surface_attribute;

    if ((lane_mask & (1u << lane)) != 0)
        return (attr >> 4) | 0x10;

    return attr & 0x0F;
}

/* ------------------------------------------------------------------------
 * Public per-lane surface accessors (S20 smart-traffic).
 *
 * These expose the existing static surface_type_for_span_lane() decode so
 * td5_ai.c's smart-traffic lane chooser can prefer the faster (asphalt) lane
 * over a slow off-road shoulder. There is NO native per-lane speed attribute
 * in the original (DAT_00650cd4 has zero xrefs); the only per-lane data the
 * track exposes is the lane bitmask (byte +0x02) + surface_attribute, decoded
 * here. Classification is a clearly-marked source-port heuristic.
 * ---------------------------------------------------------------------- */
int td5_track_get_span_lane_surface(int span_index, int lane)
{
    const TD5_StripSpan *sp;
    int lane_count;

    if (!s_span_array || span_index < 0 || span_index >= s_span_count)
        return TD5_SURFACE_DRY_ASPHALT;

    sp = &s_span_array[span_index];
    lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;
    if (lane < 0) lane = 0;
    if (lane >= lane_count) lane = lane_count - 1;

    /* [task#15] TD6: the span surf byte is a SURFACE-GRID row index, not a TD5
     * surface attribute, so the TD5 nibble heuristic below would misread it.
     * Map the lane to one of the 8 grid cells and return the grid CLASS tagged
     * with 0x80 so td5_track_surface_is_slow knows to use the grip/drag tables. */
    if (g_active_td6_level > 0 && s_td6_surface_grid) {
        int cell = (lane * 8) / lane_count;
        if (cell > 7) cell = 7;
        int cls = td5_track_td6_surface_class(span_index, cell << 5);
        if (cls >= 0) return cls;   /* grid class; surface_is_slow keys on g_active_td6_level */
    }

    /* surface_type_for_span_lane masks lane to bit (1u<<lane); lanes >= 8 wrap
     * the bitmask, so clamp the bit index defensively to the byte width. */
    return surface_type_for_span_lane(sp, lane & 7);
}

int td5_track_surface_is_slow(int surface_type)
{
    /* [task#15] On TD6 tracks the surface value is a SURFACE-GRID class (from
     * the grid, via get_span_lane_surface/get_surface_type): "slow" = carries
     * rolling drag OR reduced lateral grip. */
    if (g_active_td6_level > 0 && s_td6_surface_grid) {
        int cls = surface_type & 0x1F;
        return (td5_track_td6_surface_drag(cls) > 0) ||
               (td5_track_td6_surface_grip_q8(cls) < 0x100);
    }
    /* Alternate/off-road surface (bitmask bit set -> high-nibble surface). */
    if ((surface_type & 0x10) != 0)
        return 1;
    /* Base dirt/gravel are slow; dry/wet asphalt are road-speed. */
    if ((surface_type & 0x0F) >= TD5_SURFACE_DIRT)
        return 1;
    return 0;
}

/* [#18 2026-06-16] Traffic-drivable ROAD band for a TD6 span: the contiguous run
 * of lanes sharing the CENTER lane's surface-grid class. The centre lane is always
 * carriageway, so this excludes the sidewalk/verge EDGE lanes — which are a
 * different grid class that td5_track_surface_is_slow() does NOT catch (London
 * sidewalk = full grip + zero drag, so the slow-lane filter never excludes it).
 * Keeps traffic on the actual road (both directions) and off the kerb. Returns 1
 * when a proper sub-range was found (some edge lane is a different class). */
int td5_track_td6_road_band(int span_index, int lane_count, int *out_lo, int *out_hi)
{
    int i, best_lo = 0, best_hi, best_w = -1;
    if (lane_count <= 1) {
        if (out_lo) *out_lo = 0;
        if (out_hi) *out_hi = (lane_count > 0) ? lane_count - 1 : 0;
        return 0;
    }
    best_hi = lane_count - 1;
    /* [#20 2026-06-17] The drivable road is the WIDEST contiguous run of one surface
     * class. The earlier version seeded at the GEOMETRIC centre and grew the centre
     * lane's class — but on reverse strips the road is off-centre (London STRIPB ~span
     * 20 = [3,3,16,16,7,1,1,1], road=class1 at cells 5-7, centre=sidewalk), so the band
     * (and the spawn that centres on it) landed on the sidewalk. The widest run is the
     * carriageway in both directions (forward = [7,7,1,1,1,1,7,7] -> class1 cells 2-5),
     * so this is forward-identical for London and finds the real road in reverse. */
    i = 0;
    while (i < lane_count) {
        int c = td5_track_get_span_lane_surface(span_index, i);
        int j = i;
        while (j + 1 < lane_count &&
               td5_track_get_span_lane_surface(span_index, j + 1) == c) j++;
        if (j - i > best_w) { best_w = j - i; best_lo = i; best_hi = j; }
        i = j + 1;
    }
    if (out_lo) *out_lo = best_lo;
    if (out_hi) *out_hi = best_hi;
    return (best_lo > 0 || best_hi < lane_count - 1);
}

/* Byte size of a generated block's header: the block struct followed by its
 * one-entry mesh-pointer array, with the array's own alignment respected. */
#define TRACK_GEN_DL_HEADER_BYTES \
    (sizeof(TD5_SpanDisplayList) + sizeof(TD5_MeshHeader *))

static TD5_SpanDisplayList *build_span_strip_display_list(int span_index)
{
    const TD5_StripSpan *sp;
    int lane_count;
    int command_count;
    int vertex_count;
    size_t bytes;
    uint8_t *mem;
    TD5_SpanDisplayList *header;
    TD5_MeshHeader **mesh_slot;
    TD5_MeshHeader *mesh;
    TD5_PrimitiveCmd *cmds;
    TD5_MeshVertex *verts;
    float min_x, min_y, min_z, max_x, max_y, max_z;
    float origin_x, origin_y, origin_z;

    if (!s_span_array || !s_vertex_table || span_index < 0 || span_index >= s_span_count)
        return NULL;

    sp = &s_span_array[span_index];
    if (sp->span_type == 9 || sp->span_type == 10)
        return NULL;

    lane_count = span_lane_count(sp);
    if (lane_count < 1)
        lane_count = 1;
    if (lane_count > 32)
        lane_count = 32;

    command_count = lane_count;
    vertex_count = lane_count * 4;
    /* [x64 Stage 2] Header + payload stay ONE allocation (free_display_lists
     * frees each block with a single free()), but the header is now the block
     * struct plus its one-entry mesh array rather than two bare uint32_t.
     * The payload offset is derived from those sizes -- it used to be a baked
     * `sizeof(uint32_t) * 2`, which would have silently mis-placed the mesh
     * the moment the header changed width. */
    bytes = TRACK_GEN_DL_HEADER_BYTES
          + sizeof(TD5_MeshHeader)
          + sizeof(TD5_PrimitiveCmd) * (size_t)command_count
          + sizeof(TD5_MeshVertex) * (size_t)vertex_count
          + sizeof(TD5_VertexNormal) * (size_t)vertex_count;

    mem = (uint8_t *)calloc(1, bytes);
    if (!mem)
        return NULL;

    header = (TD5_SpanDisplayList *)(void *)mem;
    mesh_slot = (TD5_MeshHeader **)(void *)(mem + sizeof(TD5_SpanDisplayList));
    mesh = (TD5_MeshHeader *)(void *)(mem + TRACK_GEN_DL_HEADER_BYTES);
    cmds = (TD5_PrimitiveCmd *)((uint8_t *)mesh + sizeof(*mesh));
    verts = (TD5_MeshVertex *)((uint8_t *)cmds + sizeof(*cmds) * (size_t)command_count);

    *mesh_slot = mesh;
    header->count = 1;
    header->meshes = mesh_slot;

    mesh->render_type = 0;
    mesh->texture_page_id = TRACK_FALLBACK_TEXTURE_PAGE;
    mesh->command_count = command_count;
    mesh->total_vertex_count = vertex_count;
    mesh->commands = cmds;
    mesh->vertices = verts;
    mesh->normals  = NULL;
    mesh->runtime_flags = 0;

    min_x = min_y = min_z =  1.0e30f;
    max_x = max_y = max_z = -1.0e30f;
    /* Span origins in integer-coord float space (same as MODELS.DAT
     * and camera render coordinates). */
    origin_x = (float)sp->origin_x;
    origin_y = (float)sp->origin_y;
    origin_z = (float)sp->origin_z;
    mesh->origin_x = origin_x;
    mesh->origin_y = origin_y;
    mesh->origin_z = origin_z;

    for (int lane = 0; lane < lane_count; lane++) {
        int vl0, vl1, vr0, vr1;
        TD5_StripVertex *src[4];
        float px[4];
        float py[4];
        float pz[4];
        int base = lane * 4;
        uint32_t lane_color = color_from_surface_attr(sp->surface_attribute, lane, lane_count);

        get_quad_vertices(sp, lane, &vl0, &vl1, &vr0, &vr1);
        src[0] = vertex_at(vl0);
        src[1] = vertex_at(vl1);
        src[2] = vertex_at(vr1);
        src[3] = vertex_at(vr0);

        for (int i = 0; i < 4; i++) {
            /* Strip vertices (int16) are LOCAL offsets from the span origin,
             * in integer-coord space. */
            px[i] = (float)src[i]->x;
            py[i] = (float)src[i]->y;
            pz[i] = (float)src[i]->z;

            if (px[i] < min_x) min_x = px[i];
            if (py[i] < min_y) min_y = py[i];
            if (pz[i] < min_z) min_z = pz[i];
            if (px[i] > max_x) max_x = px[i];
            if (py[i] > max_y) max_y = py[i];
            if (pz[i] > max_z) max_z = pz[i];
        }

        verts[base + 0].pos_x = px[0]; verts[base + 0].pos_y = py[0]; verts[base + 0].pos_z = pz[0];
        verts[base + 1].pos_x = px[1]; verts[base + 1].pos_y = py[1]; verts[base + 1].pos_z = pz[1];
        verts[base + 2].pos_x = px[2]; verts[base + 2].pos_y = py[2]; verts[base + 2].pos_z = pz[2];
        verts[base + 3].pos_x = px[3]; verts[base + 3].pos_y = py[3]; verts[base + 3].pos_z = pz[3];

        for (int i = 0; i < 4; i++) {
            int local = i;
            verts[base + i].tex_u = (local == 2 || local == 3) ? 1.0f : 0.0f;
            verts[base + i].tex_v = (local == 1 || local == 2) ? 1.0f : 0.0f;
            verts[base + i].lighting = lane_color;
        }

        cmds[lane].dispatch_type = TD5_DISPATCH_PROJECTED_QUAD;
        cmds[lane].texture_page_id = TRACK_FALLBACK_TEXTURE_PAGE;
        cmds[lane].quad_count = 1;
        /* DELIBERATELY LEFT TRUNCATING -- do not "fix" this to 0 or widen it.
         * vertex_data_ptr is the frozen 16-byte PRR disk record's 32-bit slot,
         * and this heap pointer FAILS td5_track_is_ptr_in_blob() in
         * prepare_mesh (strict blob-range check), so the command falls to the
         * `continue;` branch and is SKIPPED -- on every arch, truncated or
         * not. Storing 0 instead would flip it from skipped to rendered
         * (0 == "sequential cursor") and move the render goldens. */
        cmds[lane].vertex_data_ptr = (uint32_t)(uintptr_t)&verts[base];
    }

    mesh->bounding_center_x = (min_x + max_x) * 0.5f;
    mesh->bounding_center_y = (min_y + max_y) * 0.5f;
    mesh->bounding_center_z = (min_z + max_z) * 0.5f;
    mesh->bounding_radius = (max_x - min_x) + (max_y - min_y) + (max_z - min_z);
    if (mesh->bounding_radius < 0.1f)
        mesh->bounding_radius = 0.1f;

    return header;
}

static int build_strip_display_lists(void)
{
    TD5_SpanDisplayList **lists;
    int built = 0;

    if (!s_span_array || !s_vertex_table || s_span_count <= 0)
        return build_placeholder_display_lists();

    free_display_lists();

    lists = (TD5_SpanDisplayList **)calloc((size_t)s_span_count, sizeof(*lists));
    if (!lists)
        return build_placeholder_display_lists();

    for (int i = 0; i < s_span_count; i++) {
        lists[i] = build_span_strip_display_list(i);
        if (lists[i])
            built++;
    }

    if (built <= 0) {
        free(lists);
        return build_placeholder_display_lists();
    }

    s_display_lists = lists;
    s_display_lists_are_generated_meshes = 1;
    s_display_list_count = s_span_count;
    TD5_LOG_I("track", "built %d strip display lists from STRIP.DAT", built);
    return 1;
}

/* ========================================================================
 * Drag race dynamic widening (Phase 1)
 * ======================================================================== */

static int16_t drag_clamp_i16(int v)
{
    if (v >  32767) return  (int16_t) 32767;
    if (v < -32768) return  (int16_t)-32768;
    return (int16_t)v;
}

/**
 * [DRAG DYNAMIC WIDEN 2026-06-27] Re-spread every span's lane geometry to
 * `target_lanes` lanes so the drag strip visibly widens with the field size.
 *
 * The drag strip (level030) is a perfectly UNIFORM straight: every span is
 * type 1 with 4 lanes; the left_vertex_index / right_vertex_index runs are the
 * span's ENTRY / EXIT cross-sections (5 points across the width, ~1500u apart in
 * X; Y and Z are constant within a run). We rebuild every span's two runs as
 * (target_lanes+1) points re-spread in X, CENTERED on the original centerline,
 * keeping each run's Y/Z byte-exact. That preserves the forward layout exactly
 * (zero risk) and the procedural road mesh (build_span_strip_display_list loops
 * over lane_count) widens the visible road for free. Collision rails, the lane
 * walker, and spawn placement all address vertices via left/right_vertex_index +
 * sub_lane, so repointing them keeps every consumer consistent.
 *
 * Safety: only applied when EVERY span is type 1 (true for the drag strip); a
 * normal/branched track bails and stays faithful. Called from the strip load
 * path before camera-bind / display-list build. Returns 1 if widened.
 */
/* [DRAG DYNAMIC LENGTHEN 2026-06-29] Make the drag strip LONGER by INSERTING
 * `extra` copies of a clean mid-strip 4-span block into the MIDDLE of the straight
 * (NOT at the start gantry or the walled stadium end). The drag strip is a fixed
 * stadium straight: the spawn is ~span 115 and the corridor walls off ~span 239,
 * so we insert just before that wall, copying the 4 clean spans right before the
 * insertion point so the join is seamless. Spans after the insertion shift
 * down-track (origin_z), so the finish lands on the inserted CLEAN road well
 * before the (shifted) wall — the car never reaches the wall. The inserted/shifted
 * region renders via the procedural ribbon (MODELS.DAT scenery is baked at fixed
 * positions and can't follow). Must run BEFORE the widener so every inserted span
 * is re-spread too. No-op on any non-uniform track. */
static int td5_track_drag_apply_length(int extra)
{
    int i, j, k, ring, ins, new_count;
    TD5_StripSpan *ns;

    if (extra < 4) return 0;
    extra = (extra / 4) * 4;                        /* keep the 4-span block whole */
    if (!s_span_array || s_span_count <= 16) return 0;
    ring = g_td5.track_span_ring_length;
    if (ring < 16 || ring > s_span_count) ring = s_span_count;

    for (i = 0; i < s_span_count; i++) {
        if (s_span_array[i].span_type != 1) {
            TD5_LOG_W(LOG_TAG,
                      "drag lengthen: span %d type=%d (non-uniform) -> leaving track faithful",
                      i, s_span_array[i].span_type);
            return 0;
        }
    }
    /* The strip's origin_z is a COARSE per-~20-span grid (step -32768; origin_x/y are
     * CONSTANT) with the fine per-span down-track position baked into the VERTICES.
     * So we REPLICATE clean straight ORIGIN-BLOCKS verbatim (copy real spans, vertices
     * intact) rather than synthesising a linear origin_z (which desynced the per-span
     * world spacing and stalled the span-contact walker). Crucially the insertion point
     * and the replicated segment must fall on origin-block BOUNDARIES (spans whose
     * origin_z differs from the previous) and the run must be a whole number of blocks,
     * else the tiling seam kinks the road every repeat and the car drifts. */
    ins = 150;
    if (ins >= ring - 40) ins = ring / 3;
    if (ins < 20)         ins = 20;
    { int b = ins;                                   /* snap ins to the next block start */
      while (b < s_span_count - 40 && s_span_array[b].origin_z == s_span_array[b - 1].origin_z) b++;
      ins = b; }

    {
        int seg_b = ins, seg_a = ins, blocks = 0, scan;
        int L;
        int32_t oz;
        for (scan = ins - 1; scan > 20 && blocks < 4; scan--)   /* up to 4 whole blocks back */
            if (s_span_array[scan].origin_z != s_span_array[scan - 1].origin_z) { seg_a = scan; blocks++; }
        L = seg_b - seg_a;
        if (L < 4 || blocks < 1) {
            TD5_LOG_W(LOG_TAG, "drag lengthen: no clean block segment before ins=%d -> faithful", ins);
            return 0;
        }
        extra = (extra / L) * L;                     /* whole segments so the tail phase-aligns */
        if (extra < L) extra = L;

        new_count = s_span_count + extra;
        ns = (TD5_StripSpan *)malloc((size_t)new_count * sizeof(TD5_StripSpan));
        if (!ns) { TD5_LOG_E(LOG_TAG, "drag lengthen: OOM for %d spans", new_count); return 0; }
        memcpy(ns, s_span_array, (size_t)ins * sizeof(TD5_StripSpan));   /* [0, ins) unchanged */

        oz = s_span_array[ins - 1].origin_z;         /* running origin, continues from ins-1 */
        for (j = 0; j < extra; j++) {
            int idx = seg_a + (j % L);
            int32_t step = ((j % L) == 0)
                ? (s_span_array[seg_b].origin_z - s_span_array[seg_b - 1].origin_z)  /* wrap = block boundary */
                : (s_span_array[idx].origin_z - s_span_array[idx - 1].origin_z);     /* segment's own (quantized) delta */
            oz += step;
            ns[ins + j] = s_span_array[idx];         /* copy vertices + cross-section verbatim */
            ns[ins + j].origin_z = oz;
        }
        {
            int32_t tail_shift = oz - s_span_array[ins - 1].origin_z;  /* total inserted drop */
            for (k = 0; k < s_span_count - ins; k++) {                 /* tail continues below the inserts */
                ns[ins + extra + k] = s_span_array[ins + k];
                ns[ins + extra + k].origin_z += tail_shift;
            }
        }
    }

    if (s_drag_synth_spans) free(s_drag_synth_spans);
    s_drag_synth_spans = ns;
    s_span_array       = ns;
    g_strip_span_base  = ns;
    s_span_count       = new_count;
    s_drag_applied_repeats = 1;
    s_drag_insert_span = ins;
    s_drag_extra_spans = extra;
    s_drag_finish_span = ins + extra - 24;          /* leave ~24 spans of clean inserted
                                                     * run-off after the finish for braking
                                                     * (before the shifted tail begins) */
    g_td5.track_span_ring_length = ring + extra;

    TD5_LOG_I(LOG_TAG,
              "drag lengthen: inserted %d clean spans at %d (segment-replicated); %d->%d spans, "
              "finish~%d, ring %d->%d",
              extra, ins, new_count - extra, new_count,
              s_drag_finish_span, ring, ring + extra);
    return 1;
}

/* 1 if the strip was lengthened this load (else 0). */
int td5_track_drag_applied_repeats(void) { return s_drag_applied_repeats; }
/* Span index where the clean spans were inserted (the ribbon paints from here on,
 * and MODELS.DAT scenery is suppressed past here); -1 if no lengthening. */
int td5_track_drag_insert_span(void)     { return s_drag_insert_span; }
/* Finish-line span on the inserted clean road; -1 if no lengthening. */
int td5_track_drag_finish_span(void)     { return s_drag_finish_span; }
/* Last span the inserted clean road covers (= insert + extra); past here is the
 * shifted original tail (the old wall/curve) which must NOT render. -1 if none. */
int td5_track_drag_tail_end(void)        { return (s_drag_insert_span >= 0)
                                                  ? s_drag_insert_span + s_drag_extra_spans : -1; }

static int td5_track_drag_apply_geometry(int target_lanes)
{
    int i;
    size_t w, total_verts;
    TD5_StripVertex *nv;

    if (!s_span_array || !s_vertex_table || s_span_count <= 0)
        return 0;
    if (target_lanes < 2) target_lanes = 2;
    if (target_lanes > 8) target_lanes = 8;

    /* Only re-spread a uniform type-1 strip. */
    for (i = 0; i < s_span_count; i++) {
        if (s_span_array[i].span_type != 1) {
            TD5_LOG_W(LOG_TAG,
                      "drag widen: span %d type=%d (non-uniform) -> leaving track faithful",
                      i, s_span_array[i].span_type);
            return 0;
        }
    }

    total_verts = (size_t)s_span_count * (size_t)(target_lanes + 1) * 2u;
    nv = (TD5_StripVertex *)malloc(total_verts * sizeof(TD5_StripVertex));
    if (!nv) {
        TD5_LOG_E(LOG_TAG, "drag widen: OOM for %zu vertices", total_verts);
        return 0;
    }

    w = 0;
    for (i = 0; i < s_span_count; i++) {
        TD5_StripSpan *sp = &s_span_array[i];
        int L0 = span_lane_count(sp);
        const TD5_StripVertex *e, *x;
        int step, k;
        double center_e, center_x;
        int ey, ez, xy, xz;
        size_t entry_base, exit_base;
        uint8_t *b3;

        if (L0 < 1) L0 = 1;
        e = &s_vertex_table[sp->left_vertex_index];   /* entry cross-section */
        x = &s_vertex_table[sp->right_vertex_index];  /* exit  cross-section */

        /* Lane width (X step) + centerline X from the original runs. */
        step = (int)e[1].x - (int)e[0].x;
        if (step == 0) step = 1500;
        center_e = ((double)e[0].x + (double)e[L0].x) * 0.5;
        center_x = ((double)x[0].x + (double)x[L0].x) * 0.5;
        ey = (int)e[0].y; ez = (int)e[0].z;   /* constant within the entry run */
        xy = (int)x[0].y; xz = (int)x[0].z;   /* constant within the exit  run */

        entry_base = w;
        for (k = 0; k <= target_lanes; k++) {
            double off = ((double)k - (double)target_lanes * 0.5) * (double)step;
            nv[w].x = drag_clamp_i16((int)lround(center_e + off));
            nv[w].y = drag_clamp_i16(ey);
            nv[w].z = drag_clamp_i16(ez);
            w++;
        }
        exit_base = w;
        for (k = 0; k <= target_lanes; k++) {
            double off = ((double)k - (double)target_lanes * 0.5) * (double)step;
            nv[w].x = drag_clamp_i16((int)lround(center_x + off));
            nv[w].y = drag_clamp_i16(xy);
            nv[w].z = drag_clamp_i16(xz);
            w++;
        }

        sp->left_vertex_index  = (uint16_t)entry_base;
        sp->right_vertex_index = (uint16_t)exit_base;
        /* byte +0x03: low nibble = lane count, keep high nibble (elevation step). */
        b3 = &((uint8_t *)sp)[3];
        *b3 = (uint8_t)((*b3 & 0xF0) | (target_lanes & 0x0F));
    }

    /* Repoint to the synthesised table; the ORIGINAL run lives inside
     * s_strip_blob and is not freed here. A prior synth table (track reload)
     * was already freed at the top of load_strip. */
    s_drag_synth_vertices = nv;
    s_vertex_table        = nv;
    g_strip_vertex_base   = nv;

    TD5_LOG_I(LOG_TAG,
              "drag widen: %d spans re-spread to %d lanes (%zu synth verts)",
              s_span_count, target_lanes, total_verts);
    return 1;
}

/* ========================================================================
 * STRIP.DAT Loading (0x444070 BindTrackStripRuntimePointers)
 * ======================================================================== */

int td5_track_load_strip(const void *data, size_t size)
{
    uint32_t *hdr;
    uint32_t span_offset, vertex_offset;
    /* The override pick is for THIS load only (one-shot). */
    const int   ov_list = s_attr_ov_pending_list;
    const char *ov_why  = s_attr_ov_pending_why;
    const uint8_t *ov_mirror = s_attr_ov_pending_mirror;
    const size_t   ov_mirror_size = s_attr_ov_pending_mirror_size;
    s_attr_ov_pending_list = 0;
    s_attr_ov_pending_why  = NULL;
    s_attr_ov_pending_mirror = NULL;        /* the caller frees it after this call */
    s_attr_ov_pending_mirror_size = 0;

    /* [STALE SPAN FIX 2026-10-09] A new strip means a new span space: every span
     * index that was valid a moment ago now belongs to a track that no longer
     * exists. Drop the actors' track position HERE, before anything can read it,
     * because the race-init order does not: td5_game.c loads the level at step 4
     * (:3506) and does not memset the actor pool until step 11 (:4094), and the
     * load itself consumes those fields -- td5_track_load_routes() below installs
     * the new LEFT/RIGHT.TRK and td5_ai_set_route_tables() refreshes every slot's
     * route state against them. See td5_ai_invalidate_actor_track_state() for the
     * crash this closes (Blue Ridge 3109 spans -> La Plata 1246 spans, 0xC0000005
     * reading route row 1405 of a 1246-row table). */
    td5_ai_invalidate_actor_track_state();

    if (s_strip_blob) {
        free(s_strip_blob);
        s_strip_blob = NULL;
    }
    /* [DRAG DYNAMIC WIDEN] drop any synthesised wide-lane table from the
     * previous track so the next load starts from the real blob vertices. */
    if (s_drag_synth_vertices) {
        free(s_drag_synth_vertices);
        s_drag_synth_vertices = NULL;
    }
    /* [DRAG DYNAMIC LENGTHEN] drop any repeated-span array from the previous track. */
    if (s_drag_synth_spans) {
        free(s_drag_synth_spans);
        s_drag_synth_spans = NULL;
    }
    s_drag_applied_repeats = 0;
    s_drag_insert_span = -1;
    s_drag_extra_spans = 0;
    s_drag_finish_span = -1;
    s_strip_blob_size = 0;
    s_span_array = NULL;
    s_vertex_table = NULL;
    s_span_count = 0;
    s_strip_header = NULL;
    s_jump_entry_count = 0;
    s_jump_entries = NULL;
    corr_map_free();
    sl_free();
    s_ra_arm_n = 0; s_ra_ring_n = 0;   /* [round F FD feature 4] */
    s_ld_n = 0;                         /* [round F FD feature 5] */
    s_sc_n = 0;                         /* [round F FD feature 3] */
    mg_free();
    td5_camera_bind_track_geometry(NULL, NULL);
    free_display_lists();
    if (s_span_display_list_indices) {
        free(s_span_display_list_indices);
        s_span_display_list_indices = NULL;
    }

    if (!data || size < TD5_STRIP_HEADER_DWORDS * 4) {
        /* [roam F2-D 2026-10-16] No strip (free roam hosts on a level without one): the globals the
         * HUD minimap init and the AI walk (g_strip_*) still pointed at the PREVIOUS race's freed
         * span array and its span count, so the roam row after another race in one session crashed in
         * td5_hud_init_minimap_layout. The bind further down only runs for a real strip. */
        g_strip_span_count = 0;
        g_strip_total_segments = 0;
        g_strip_span_base = NULL;
        g_strip_vertex_base = NULL;
        memset(&s_attr_ov_report, 0, sizeof(s_attr_ov_report));
        s_attr_ov_report.why = (ov_list == 0 && ov_why) ? ov_why : "no strip in this level";
        TD5_LOG_I(LOG_TAG, "strip surface overrides: none (%s)", s_attr_ov_report.why);
        return build_placeholder_display_lists();
    }

    /* Allocate and copy the raw blob */
    s_strip_blob = (uint8_t *)malloc(size);
    if (!s_strip_blob)
        return build_placeholder_display_lists();
    memcpy(s_strip_blob, data, size);
    s_strip_blob_size = size;

    /* Parse the 5-dword header */
    hdr = (uint32_t *)s_strip_blob;
    s_strip_header = hdr;

    span_offset     = hdr[0];  /* byte offset to span record table */
    s_span_count    = (int)hdr[1]; /* main road span count (ring length) */
    vertex_offset   = hdr[2];  /* byte offset to vertex table */
    s_secondary_count = (int)hdr[3];
    s_aux_count     = (int)hdr[4];

    /* Branch roads (divergent paths) are stored as extra spans after the
     * main road array. hdr[1] = main road count, but the span array
     * physically extends up to (vertex_offset - span_offset) / 24 spans.
     * Junction spans (type 8/11) link to these branch spans via forward_link
     * and backward_link fields. Without including them, all branch links
     * are out of bounds and the span walker overflows at road forks.
     *
     * Compute the actual physical span count from the data layout. The
     * ring_length for wrapping/checkpoint purposes stays at hdr[1]. */
    int physical_span_count = (int)((vertex_offset - span_offset) / 24);
    if (physical_span_count > s_span_count)
        s_span_count = physical_span_count;

    /* Resolve runtime pointers */
    if (span_offset >= size || vertex_offset >= size) {
        free(s_strip_blob);
        s_strip_blob = NULL;
        s_strip_blob_size = 0;
        return build_placeholder_display_lists();
    }

    s_span_array   = (TD5_StripSpan *)(s_strip_blob + span_offset);
    s_vertex_table = (TD5_StripVertex *)(s_strip_blob + vertex_offset);

    /* Store in global state. ring_length = main road only (for wrapping),
     * but s_span_count includes branch spans (for bounds checks). */
    g_td5.track_span_ring_length = (int)hdr[1];

    /* Per-track surface overrides, byte +0x01 of every span.
     * [CONFIRMED @ 0x0042AEEB] InitializeRaceSession calls
     * ApplyTrackStripAttributeOverrides right after BindTrackStripRuntimePointers
     * (0x00444070) and before MODELS.DAT is read. Bind writes only bytes +0x00,
     * +0x08 and +0x0A of the first/last span [CONFIRMED @ 0x004440AB..0x004440DA],
     * so running the override before the port's bind changes no byte. It runs
     * HERE, on the strip as parsed, so every later reader sees the final byte:
     * the reverse fork divider, the TD6 surface grid (no list for TD6), the drag
     * lengthen/widen (port-only: inserted spans are copies of overridden spans),
     * the road display lists' lane colours, the RT build, AI, physics, VFX. */
    apply_attribute_overrides(ov_list, ov_why, ov_mirror, ov_mirror_size);

    /* Branch segment-remap table (the "jump table"). [RE-CORRECTED 2026-06-13
     * against TD6.exe FUN_0045d0b0/FUN_0045d040 @ ghidra_td6.] The strip header
     * is EIGHT u32s (0x20 bytes): [0]=span_off [1]=ring [2]=vtx_off [3]=? [4]=
     * total_spans [5]=BRANCH_COUNT [6]=? [7]=? — then the branch records start at
     * blob+0x20 (NOT +0x18). Each record is 3×u16 [lo, hi, base]: a branch
     * corridor span s in [lo,hi] maps to main span s+(base-lo). The prior +0x18
     * read header[6]/header[7] as the first record -> the whole table was garbage
     * (8-byte misalignment). Count is at +0x14 (header[5]); the remap threshold is
     * ring (+0x04). [CONFIRMED: London = 28 records, e.g. (2137,2148,157),
     * (2163,2200,253) — branch->main parallel-alternate mapping.] */
    /* [CRASH FIX 2026-06-14 #20 Newcastle] The +0x20 record offset described above
     * is correct for TD6-converted strips (8-u32 header) but WRONG for native TD5
     * strips, whose branch records start at +0x18 (original
     * ResolveActorSegmentBoundary @0x00443FF0 documents "[strip+0x18]=jump_entry[0]").
     * Using 0x20 on a native BRANCHED circuit (Newcastle/Maui/Courmayeur/
     * HouseOfBez/MontegoBay) decoded garbage records (lo>hi) -> branch spans were
     * never normalized -> the un-normalized span indexed the ring-sized
     * LEFT/RIGHT.TRK route tables out of bounds in td5_ai.c -> crash. Gate the
     * record offset on g_active_td6_level (set before this function; also read by
     * the surface-grid block below). Count stays at +0x14 for both. */
    if (size >= 6 * 4) {
        size_t jt_off = (g_active_td6_level > 0) ? 0x20u : 0x18u;
        s_jump_entry_count = (int)(*(uint32_t *)(s_strip_blob + 0x14));
        if (s_jump_entry_count > 0 && size >= jt_off + (size_t)s_jump_entry_count * 6) {
            s_jump_entries = s_strip_blob + jt_off;
        } else {
            s_jump_entry_count = 0;
            s_jump_entries = NULL;
        }
    }
    if (s_jump_entries && s_jump_entry_count > 0) {
        const uint16_t *e0 = (const uint16_t *)s_jump_entries;
        const uint16_t *e1 = (const uint16_t *)(s_jump_entries + 6);
        TD5_LOG_I(LOG_TAG,
                  "branch seg-table: count=%d ring=%d rec0=[%u,%u,%u] rec1=[%u,%u,%u]",
                  s_jump_entry_count, (int)hdr[1],
                  e0[0], e0[1], e0[2], e1[0], e1[1], e1[2]);
    }
    if (s_jump_entries && s_jump_entry_count > 0 && g_active_td6_level == 0) {
        /* [R1018 L] the side-link trailer (block loops) sits in front of the corridor map */
        size_t tpos = (size_t)vertex_offset + (size_t)s_secondary_count * 6u;
        tpos = sc_parse(s_strip_blob, size, tpos);      /* [round F FD feature 3] shortcuts, first */
        tpos = ld_parse(s_strip_blob, size, tpos);      /* [round F FD feature 5] divided stretches, first */
        tpos = ra_parse(s_strip_blob, size, tpos);      /* [round F FD feature 4] roundabout arms */
        tpos = mg_parse(s_strip_blob, size, tpos);      /* [R1023 D] median gaps come first */
        tpos = sl_parse(s_strip_blob, size, tpos);
        corr_map_parse(s_strip_blob, size, tpos);
    }

    /* [NATIVE REVERSE CIRCUIT 2026-06-29] Precompute the median-divider lateral
     * index per span. For each reverse fork (type-8 departure / type-11 rejoin)
     * mark that junction AND the contiguous same-width run leading into it (the
     * approach) / out of it (the exit) with the branch lane count. wall_contact
     * then walls off the main/branch divide across the whole wide fork region so a
     * car can't straddle it. Reverse-native circuits only (forks the generator
     * makes; forward + TD6 leave s_fork_divider NULL). */
    free(s_fork_divider);
    s_fork_divider = NULL;
    fork_left_compute();                    /* [TOPOLOGY-FIRST] left corridors */
    sl_pair_forks();                        /* [1029 X] a loop mouth in a real fork's decision zone */
#ifndef TD5RE_RELEASE
    walker_audit_static();                  /* [1019 V] DEV: TD5RE_WALKER_AUDIT=1 */
    roam_mirror_test();                     /* [roam F1-T6a] DEV: TD5RE_ROAM_MIRROR_TEST=1 */
#endif
    if (g_td5.reverse_direction && g_active_td6_level == 0 && s_span_count > 0) {
        s_fork_divider = (int8_t *)calloc((size_t)s_span_count, 1);
        if (s_fork_divider) {
            int ring = g_td5.track_span_ring_length;
            if (ring <= 0 || ring > s_span_count) ring = s_span_count;
            for (int i = 0; i < ring; i++) {
                int t  = s_span_array[i].span_type;
                int lc = span_lane_count(&s_span_array[i]);
                /* Mark the junction span + a SHORT lead-in/out (not the whole wide
                 * run) so the car commits at the split without the median fighting
                 * it down the open approach. */
                const int LEAD = 4;
                if (t == 8) {                       /* departure: branch = link_next */
                    int bi  = (int)s_span_array[i].link_next;
                    int brl = (bi >= 0 && bi < s_span_count)
                              ? span_lane_count(&s_span_array[bi]) : 0;
                    if (brl > 0 && brl < lc) {
                        /* [round I ID item 4] the divide's row vertex: the corridor's lanes when it is on the low
                         * side (generated strips), the MAIN road's lanes when it is on the high side (the original
                         * strips; the same vertex on their symmetric forks, 3 + 3 and 4 + 4) */
                        const int dv = ((fork_side_bits() & 1) && !fork_is_left(i)) ? lc - brl : brl;
                        s_fork_divider[i] = (int8_t)dv;
                        for (int k = i - 1; k >= 0 && k >= i - LEAD &&
                             span_lane_count(&s_span_array[k]) == lc; k--)
                            s_fork_divider[k] = (int8_t)dv;
                        for (int k = i + 1; k < ring && k <= i + LEAD; k++)
                            if (!s_fork_divider[k]) s_fork_divider[k] = (int8_t)dv;
                        /* flag the branch corridor (entry .. type-10 exit) */
                        for (int b = bi, n = 0; b >= 0 && b < s_span_count && n < 128; b++, n++) {
                            s_fork_divider[b] = (int8_t)brl;
                            if (s_span_array[b].span_type == 10) break;
                        }
                    }
                } else if (t == 11) {               /* rejoin: branch = link_prev */
                    int bi  = (int)s_span_array[i].link_prev;
                    int brl = (bi >= 0 && bi < s_span_count)
                              ? span_lane_count(&s_span_array[bi]) : 0;
                    if (brl > 0 && brl < lc) {
                        const int dv = ((fork_side_bits() & 1) && !fork_is_left(i)) ? lc - brl : brl;   /* [round I ID item 4] */
                        s_fork_divider[i] = (int8_t)dv;
                        for (int k = i + 1; k < ring && k <= i + LEAD &&
                             span_lane_count(&s_span_array[k]) == lc; k++)
                            s_fork_divider[k] = (int8_t)dv;
                        for (int k = i - 1; k >= 0 && k >= i - LEAD; k--)
                            if (!s_fork_divider[k]) s_fork_divider[k] = (int8_t)dv;
                        /* flag the branch corridor (exit .. type-9 entry, backward) */
                        for (int b = bi, n = 0; b >= 0 && b < s_span_count && n < 128; b--, n++) {
                            s_fork_divider[b] = (int8_t)brl;
                            if (s_span_array[b].span_type == 9) break;
                        }
                    }
                }
            }
        }
    }

    /* [task#15 2026-06-13] TD6 per-lane SURFACE GRID at header[6]. 8-byte rows;
     * a span's surf byte (+0x01) is the ROW index, the wheel lateral fraction>>5
     * the COLUMN -> a surface CLASS -> grip/drag (TD6.exe FUN_004465b0/0x004465b0;
     * grip @0x0049d7b8, drag @0x0049d7f8). The grid lives between the branch
     * records and the spans (header[6] .. header[0]=span_offset). The surf byte
     * was previously zeroed by convert_td6_tracks.py's road-only remap and is now
     * restored (re/tools/restore_td6_surface.py). TD6-only. */
    s_td6_surface_grid = NULL;
    s_td6_surface_grid_rows = 0;
    if (g_active_td6_level > 0 && size >= 8u * 4u) {
        uint32_t sg = ((const uint32_t *)s_strip_blob)[6];   /* header[6] */
        if (sg >= 0x20 && sg < span_offset &&
            (size_t)span_offset <= size) {
            s_td6_surface_grid     = s_strip_blob + sg;
            s_td6_surface_grid_rows = (int)((span_offset - sg) / 8);
        }
        TD5_LOG_I(LOG_TAG, "TD6 surface grid: off=%u rows=%d (8 cells/row)",
                  sg, s_td6_surface_grid_rows);
    }

    /* [#20] (Removed) The TD6 "junction flatten" used to sever fork->branch links
     * to make a single loop, on the premise that branches were undrivable displaced
     * corridors. Branches are connected and drivable (faithful path), so the links
     * are kept and the engine walks them like native TD5. */

    /* [DRAG DYNAMIC WIDEN 2026-06-27] In drag race, re-spread the uniform drag
     * strip to one lane per car (field size). Done BEFORE bind/camera/display
     * so every downstream consumer sees the widened geometry. No-op (faithful)
     * on any non-uniform track even if the flag is set. */
    if (g_td5.drag_race_enabled) {
        /* [DRAG LENGTHEN] Insert clean mid-strip spans BEFORE widening so every
         * inserted span also gets re-spread. The count of spans to insert comes
         * from the drag LENGTH option (td5_game_drag_length_repeats); env
         * TD5RE_DRAG_EXTRA overrides for testing. */
        int extra = td5_game_drag_length_repeats();
        const char *re = getenv("TD5RE_DRAG_EXTRA");
        if (re && re[0]) extra = atoi(re);
        if (extra >= 4) {
            if (extra > 2000) extra = 2000;
            td5_track_drag_apply_length(extra);
        }

        int lanes = td5_game_drag_field_size();
        TD5_LOG_I(LOG_TAG, "drag widen: requesting %d lanes (humans=%d ai=%d)",
                  lanes, g_td5.num_human_players, g_td5.num_ai_opponents);
        td5_track_drag_apply_geometry(lanes);
    }

    /* Bind runtime pointers (patch sentinels) */
    td5_track_bind_runtime_pointers();
    g_strip_span_count = s_span_count;
    g_strip_total_segments = s_span_count;
    g_strip_span_base = s_span_array;
    g_strip_vertex_base = s_vertex_table;
    /* Publish to the trackside-camera dispatch (case 0 static-FOV, case 3
     * static, case 6 spline, plus UpdateStaticTracksideCamera and
     * SelectTracksideCameraProfile). Crash trace 0x002D1C6D / fault at
     * address 0x4 = movzwl 0x4(%edx),%eax with edx=g_spanTable+anchor*0x18
     * resolving to NULL+0 because nothing wired these globals before. */
    td5_camera_bind_track_geometry(s_span_array, s_vertex_table);

    if (s_models_display_list_count > 0)
        rebuild_span_display_list_mapping();

    if (!build_strip_display_lists() && !build_placeholder_display_lists())
        return 0;

    /* [GEO 2026-06-29] Bake the geometric lane-quad locate model — only when the
     * geo collision path is active for this track (reverse native circuits);
     * forward + TD6 keep the legacy walker so we skip the bake there. */
    if (geo_active()) geo_build();

    TD5_LOG_I(LOG_TAG,
              "Strip loaded: spans=%d vertices=%d jumps=%d secondary=%d",
              s_span_count,
              (int)((s_strip_blob_size > vertex_offset)
                  ? ((s_strip_blob_size - vertex_offset) / sizeof(TD5_StripVertex))
                  : 0),
              s_jump_entry_count,
              s_secondary_count);

    /* Span-type histogram for RIGHT.TRK-route debugging — one-shot at load.
     * The k_target_vertex_offsets fix changes behavior only for span_type in
     * {3,4,5,7,8,9}. If Moscow's branch entries sit on other types, the fix
     * won't help the zig-zag symptom and we need to keep investigating. */
    {
        int type_counts[16] = {0};
        for (int i = 0; i < s_span_count; i++) {
            unsigned t = (unsigned)s_span_array[i].span_type;
            if (t < 16) type_counts[t]++;
        }
        TD5_LOG_I(LOG_TAG,
                  "Span-type histogram: t0=%d t1=%d t2=%d t3=%d t4=%d t5=%d "
                  "t6=%d t7=%d t8=%d t9=%d t10=%d t11=%d",
                  type_counts[0], type_counts[1], type_counts[2],
                  type_counts[3], type_counts[4], type_counts[5],
                  type_counts[6], type_counts[7], type_counts[8],
                  type_counts[9], type_counts[10], type_counts[11]);
    }

    /* [RT lighting] Build the ray-tracing track geometry now that the span
     * table is finalized (no-op unless DXR is available). */
    td5_rt_level_build();

    return 1;
}

/* [S2/S3 streaming] Re-apply the loader's post-parse span transform to a REGION
 * of a span array (docs/plans/AUTOTRACK_STREAMING.md, option b).
 *
 * The generator emits PARSE-state span records: every main-road span has
 * span_type=1 and link_next=link_prev=-1 (td5_trackgen.c tg_emit_span_range).
 * The loader then patches the two ring sentinels in td5_track_bind_runtime_pointers,
 * so the LIVE array is NOT byte-identical to what the generator reproduces from
 * its seed. Phase 2 streaming rewrites a region of the live ring with
 * regenerated (parse-state) bytes and must re-run this transform over that
 * region to restore the loader-final state.
 *
 * Idempotent and depends only on `ring` -- never on runtime pointers, which are
 * wired separately in td5_track_load_strip -- so it is safe to call on any
 * region, any number of times. The transform touches ONLY span 0
 * (SENTINEL_START, link_prev = ring-1) and span ring-1 (SENTINEL_END,
 * link_next = 0), so it is a no-op for any interior region: exactly the regions
 * the streaming write cursor rewrites.
 */
void td5_track_apply_load_transform(TD5_StripSpan *arr, int ring,
                                    int first, int count)
{
    int last = ring - 1;

    if (!arr || ring < 2 || count <= 0)
        return;

    /* span 0: SENTINEL_START, backward link wraps to the last main span */
    if (first <= 0 && first + count > 0) {
        arr[0].span_type = 9;
        arr[0].link_prev = (int16_t)(ring - 1);
    }
    /* span ring-1: SENTINEL_END, forward link cleared */
    if (first <= last && first + count > last) {
        arr[last].span_type = 10;
        arr[last].link_next = 0;
    }
}

/**
 * BindTrackStripRuntimePointers (0x444070) — byte-faithful port
 *
 * Original listing (29 instructions, 0x00444070-0x004440E0):
 *   MOV EAX,[0x004aed90]                ; blob base ptr
 *   MOV [0x004c3da0],EAX                ; g_trackStripBlobAliasJunction = blob_ptr
 *   MOV ECX,[EAX]; ADD ECX,EAX          ; ECX = blob + blob[0] = strip records
 *   MOV [0x004c3d9c],ECX                ; g_trackStripRecords
 *   MOV EDX,[EAX+8]; ADD EDX,EAX        ; EDX = blob + blob[2] = vertex pool
 *   MOV [0x004c3d98],EDX                ; g_trackVertexPool
 *   MOV EDX,[EAX+4]; MOV [0x004c3d90],EDX   ; g_trackTotalSpanCount = blob[1]
 *   MOV ESI,[EAX+0x10]; MOV [0x004c3d94],ESI ; g_trackStripAttributeBasePtr (raw blob[4])
 *   MOV EAX,[EAX+0xc]; MOV [0x004c3d8c],EAX  ; _DAT_004c3d8c = blob[3]
 *   DEC EDX                              ; total - 1
 *   MOV [ECX+0xa],DX                     ; span[0].link_prev = total - 1
 *   MOV ECX,[0x004c3d9c]; MOV byte [ECX],0x9 ; span[0].span_type = 9
 *   MOV EAX,[0x004c3d90]; LEA EDX,[EAX+EAX*2]
 *   MOV EAX,[0x004c3d9c]
 *   MOV word [EAX+EDX*8-0x10],0x0        ; *(uint16*)(strip + total*0x18 - 0x10)
 *                                        ; = last-span +0x08 (link_next) cleared
 *   MOV EAX,[0x004c3d90]; MOV EDX,[0x004c3d9c]; LEA ECX,[EAX+EAX*2]
 *   MOV byte [EDX+ECX*8-0x18],0xa        ; *(uint8*)(strip + total*0x18 - 0x18)
 *                                        ; = last-span +0x00 (span_type) = 10
 *
 * Port maps the original's "g_trackTotalSpanCount" (blob[1], main road ring
 * length) to g_td5.track_span_ring_length. s_span_count may be larger when
 * branch spans exist past the main ring, but the sentinel patches are at
 * (ring-1) just like the original. The blob base / span base / vertex base /
 * attribute base globals are wired up in td5_track_load_strip above; this
 * helper performs only the two sentinel patches that the original executes
 * after the global wiring.
 */
void td5_track_bind_runtime_pointers(void)
{
    int ring = g_td5.track_span_ring_length;

    if (!s_span_array || ring < 2)
        return;

    /* The two sentinel patches the original executes after the global wiring
     * ARE the whole of the load transform, so apply it across the entire ring:
     *   span[0]      span_type = 9  (SENTINEL_START), link_prev = ring-1
     *   span[ring-1] span_type = 10 (SENTINEL_END),   link_next = 0
     *
     * Original disassembly for the last patch: `MOV word ptr [EAX + EDX*0x8 +
     * -0x10],0x0` with EDX = total*3 and EAX = strip base, so the displacement
     * total*0x18 - 0x10 = (total-1)*0x18 + 0x08 == last-span +0x08, i.e.
     * link_next (NOT +0x10 origin_y as an earlier comment claimed).
     *
     * Factored into td5_track_apply_load_transform so Phase 2 streaming can
     * re-run the same patch over a rewritten region (AUTOTRACK_STREAMING.md,
     * option b). Behaviourally identical to the previous inline patches. */
    td5_track_apply_load_transform(s_span_array, ring, 0, ring);

    TD5_LOG_I(LOG_TAG, "bind_runtime: sentinels at span[0]=type9, span[%d]=type10 (ring=%d total=%d)",
              ring - 1, ring, s_span_count);
}

/* ========================================================================
 * Strip Attribute Overrides (0x0042FB40 ApplyTrackStripAttributeOverrides)
 *
 * Original (cdecl, 67 bytes), args (list_index, span_count):
 *   0x0042FB41  edi = span_count;  ecx = 0;  if (span_count <= 0) return
 *   0x0042FB4C  bl  = low byte of span_count        (the running value's seed)
 *   0x0042FB51  ebp = list_index;  esi = 0;  edx = 0
 *   0x0042FB5A  loop: eax = table[ebp] (0x0046CB10)
 *               if (ecx == *(int*)(eax+edx)) { ebx = *(int*)(eax+edx+4); edx += 8 }
 *   0x0042FB72  records[esi + 1] = bl;  ecx++;  esi += 0x18;  while (ecx < edi)
 * [CONFIRMED @ 0x0042AEDD..0x0042AEEB] caller: span_count = [0x004C3D94] (strip
 *   header +0x10, set by BindTrackStripRuntimePointers @ 0x0044409C), list_index
 *   = [0x004AAD90] - 1. Every span in [0, span_count) gets byte +0x01 written.
 *
 * The lists have no terminator. After the last pair the original compares
 * against the next list's first pair (span 0, which no i > 0 equals) or, for
 * list 40, against the pointer table itself (0x0046BBC0, never reached); the
 * generator checks that layout, so stopping at the list's own count is the
 * same walk. Every stock list starts at span 0, so the seed is never stored on
 * stock data; it is kept anyway.
 *
 * Port-only: the count is clamped to the parsed span records (stock strips:
 * header +0x10 == records, all 32 checked), TD5RE_STRIP_OVERRIDES=0 keeps the
 * raw bytes, and one log line reports the outcome.
 * ======================================================================== */

static uint32_t attr_fnv(const TD5_StripSpan *arr, int first, int count)
{
    uint32_t h = 0x811C9DC5u;
    int i;
    if (!arr) return h;
    for (i = first; i < first + count; i++) {
        h ^= arr[i].surface_attribute;
        h *= 16777619u;
    }
    return h;
}

static uint32_t lane_mask_fnv(const TD5_StripSpan *arr, int count)
{
    uint32_t h = 0x811C9DC5u;
    int i;
    if (!arr) return h;
    for (i = 0; i < count; i++) {
        h ^= arr[i].pad_02[0];   /* byte +0x02 */
        h *= 16777619u;
    }
    return h;
}

/* [round Z ZD item 1] REVERSE MIRROR of a forward list -- a PORT decision layered on original
 * data (Mariano 2026-12-02: "use the forward list"). The original never races Cheddar, Jarash,
 * Courmayeur, Maui, Newcastle, Bez or Montego in reverse (gTrackPoolReverseSpanCountTable
 * 0x00466E3C rows 12..18 = -1), so 0x0042FB40 has no reverse list for them. Their STRIPB is the
 * port's own (re/tools/gen_reverse_track.py), built span by span from STRIP:
 *   ring     STRIPB k in [0, R]  <- STRIP (R - k) mod R        (R = header[1], span R closes)
 *   branches every STRIP corridor [E..X] (a ring span of type 8 links to E, X = first type 10
 *            from E), in ring order of its departure, appended from R + 1 reversed:
 *            STRIPB R+1+base+p <- STRIP X - p
 *   rows     laterally flipped, so STRIPB lane L lies on STRIP lane lc-1-L.
 * So byte +0x01 of STRIPB span k = the forward list's value at its STRIP span (the forward list
 * run exactly as 0x0042FB40 runs it on STRIP), and byte +0x02 = the STRIP lane mask mirrored
 * within the lane count (the generator copied that mask unflipped, which put a lane-only surface
 * on the wrong side of the road). Every STRIPB span is checked first (its STRIP span exists,
 * same origin, same RAW byte +0x01: the generator copies both); one miss = nothing written.
 * Offline proof: verify/zd1_rev_overrides.py. Returns NULL on success, else why it failed. */
static const char *attr_ov_mirror_reverse(const TD5_StripAttrOverrideList *ov, const uint8_t *fb,
                                          size_t fsz, int rcount, TD5_StripAttrOverrideReport *r)
{
    uint32_t fh[5];
    TD5_StripSpan *fsp = NULL;
    uint8_t *fval = NULL;
    int *map = NULL;
    int fphys, fcount, ring, i, k, base;
    const char *fail = NULL;

    if (!fb || fsz < sizeof(fh)) return "no forward strip";
    memcpy(fh, fb, sizeof(fh));
    if (fh[0] >= fh[2] || fh[2] > fsz) return "forward strip header out of range";
    fphys = (int)((fh[2] - fh[0]) / 24);
    ring  = (int)fh[1];
    fcount = (int)fh[4] < fphys ? (int)fh[4] : fphys;
    if (ring <= 1 || ring > fphys) return "forward ring out of range";
    if (ring != g_td5.track_span_ring_length) return "forward and reverse rings differ";
    if (rcount <= 0) return "empty reverse strip";

    fsp  = (TD5_StripSpan *)malloc((size_t)fphys * sizeof(TD5_StripSpan));
    fval = (uint8_t *)malloc((size_t)fphys);
    map  = (int *)malloc((size_t)rcount * sizeof(int));
    if (!fsp || !fval || !map) { fail = "out of memory"; goto done; }
    memcpy(fsp, fb + fh[0], (size_t)fphys * sizeof(TD5_StripSpan));

    /* The forward list on STRIP: the same walk as below / 0x0042FB40. Spans past header
     * +0x10 keep their raw byte, as in a forward race. */
    {
        uint8_t cur = (uint8_t)fcount;
        int j = 0;
        for (i = 0; i < fphys; i++) fval[i] = fsp[i].surface_attribute;
        for (i = 0; i < fcount; i++) {
            if (j < ov->count && i == ov->list[j].span) { cur = (uint8_t)ov->list[j].value; j++; }
            fval[i] = cur;
        }
    }

    for (k = 0; k < rcount; k++) map[k] = -1;
    for (k = 0; k <= ring && k < rcount; k++) map[k] = (ring - k) % ring;
    base = ring + 1;
    for (i = 0; i < ring; i++) {
        int e, x, p;
        if (fsp[i].span_type != 8 || (uint16_t)fsp[i].link_next == 0xFFFFu) continue;
        e = (int)(uint16_t)fsp[i].link_next;
        for (x = e; x < fphys && fsp[x].span_type != 10; x++) {}
        if (x >= fphys) continue;               /* the generator skips it too */
        for (p = 0; p <= x - e; p++)
            if (base + p < rcount) map[base + p] = x - p;
        base += x - e + 1;
    }

    for (k = 0; k < rcount; k++) {
        const TD5_StripSpan *rs = &s_span_array[k];
        const int j = map[k];
        if (j < 0 || j >= fphys) { fail = "a reverse span has no forward span"; break; }
        if (rs->origin_x != fsp[j].origin_x || rs->origin_y != fsp[j].origin_y ||
            rs->origin_z != fsp[j].origin_z) { fail = "origin differs from the forward span"; break; }
        if (rs->surface_attribute != fsp[j].surface_attribute) { fail = "raw byte +0x01 differs"; break; }
    }
    if (fail) {
        TD5_LOG_W(LOG_TAG, "strip surface overrides: reverse mirror refused at STRIPB span %d "
                  "(STRIP span %d): %s", k, map[k], fail);
        goto done;
    }

    for (k = 0; k < rcount; k++) {
        TD5_StripSpan *rs = &s_span_array[k];
        const TD5_StripSpan *f = &fsp[map[k]];
        const int lc = f->pad_02[1] & 0x0F;   /* byte +0x03 low nibble = lane count */
        uint8_t m = 0;
        int b;
        /* mask bit b (lanes 0..7) -> lane lc-1-b; on a 9- or 10-lane span (Maui) a lane past 7
         * has no bit, the same as in forward */
        for (b = 0; b < lc && b < 8; b++)
            if ((f->pad_02[0] & (1u << b)) && lc - 1 - b < 8) m |= (uint8_t)(1u << (lc - 1 - b));
        if (rs->surface_attribute != fval[map[k]]) r->changed++;
        rs->surface_attribute = fval[map[k]];
        if (rs->pad_02[0] != m) r->lane_changed++;
        rs->pad_02[0] = m;
    }
done:
    free(fsp);
    free(fval);
    free(map);
    return fail;
}

static void apply_attribute_overrides(int list, const char *why,
                                      const uint8_t *mirror_fwd, size_t mirror_fwd_size)
{
    TD5_StripAttrOverrideReport *r = &s_attr_ov_report;
    int count = s_aux_count;   /* header +0x10 = g_trackStripValidSpanCount (0x004C3D94) */
    int i, k = 0;
    uint8_t cur;
    const TD5_StripAttrOverrideList *ov;

    memset(r, 0, sizeof(*r));
    if (!s_span_array) count = 0;
    if (count > s_span_count) {
        TD5_LOG_W(LOG_TAG, "strip surface overrides: header +0x10 says %d spans, the strip holds %d; "
                  "clamped", count, s_span_count);
        count = s_span_count;
    }
    if (count < 0) count = 0;
    r->spans = count;
    r->fnv_raw = attr_fnv(s_span_array, 0, count);

    if (list >= 1 && list <= TD5_STRIP_ATTR_OVERRIDE_LISTS && !td5_env_flag_on("TD5RE_STRIP_OVERRIDES")) {
        list = 0;
        why = "TD5RE_STRIP_OVERRIDES=0";
    }
    if (list < 1 || list > TD5_STRIP_ATTR_OVERRIDE_LISTS || count <= 0) {
        r->why = (list >= 1 && list <= TD5_STRIP_ATTR_OVERRIDE_LISTS) ? "empty strip"
               : (why ? why : "no list picked");
        r->fnv_after = r->fnv_raw;
        r->fnv_lane_after = lane_mask_fnv(s_span_array, count);
        TD5_LOG_I(LOG_TAG, "strip surface overrides: none (%s), %d spans keep the raw byte +0x01 "
                  "(fnv %08X)", r->why, count, (unsigned)r->fnv_raw);
        return;
    }

    ov  = &td5_strip_attr_override_lists[list - 1];
    if (mirror_fwd) {
        /* [round Z ZD item 1] port-only reverse circuit: the forward list, mirrored */
        const char *fail = attr_ov_mirror_reverse(ov, mirror_fwd, mirror_fwd_size, count, r);
        r->fnv_after = attr_fnv(s_span_array, 0, count);
        r->fnv_lane_after = lane_mask_fnv(s_span_array, count);
        if (fail) {
            r->why = "reverse mirror refused";
            r->changed = r->lane_changed = 0;
            TD5_LOG_I(LOG_TAG, "strip surface overrides: none (%s: %s), %d spans keep the raw "
                      "bytes (fnv %08X)", r->why, fail, count, (unsigned)r->fnv_raw);
            return;
        }
        r->list = list;
        r->mirrored = 1;
        TD5_LOG_I(LOG_TAG, "strip surface overrides: forward list %d (VA 0x%08X, %d pairs) MIRRORED "
                  "onto the reverse strip (port decision, TD5RE_STRIP_OVERRIDES_REV_MIRROR): %d spans, "
                  "%d byte +0x01 changed (fnv %08X -> %08X), %d lane masks changed (fnv %08X)",
                  list, (unsigned)ov->va, ov->count, count, r->changed, (unsigned)r->fnv_raw,
                  (unsigned)r->fnv_after, r->lane_changed, (unsigned)r->fnv_lane_after);
        return;
    }
    cur = (uint8_t)count;                       /* [CONFIRMED @ 0x0042FB4C] bl = low byte of span_count */
    for (i = 0; i < count; i++) {
        if (k < ov->count && i == ov->list[k].span) {   /* [CONFIRMED @ 0x0042FB61] */
            cur = (uint8_t)ov->list[k].value;           /* [CONFIRMED @ 0x0042FB66] ebx = value, bl stored */
            k++;
        }
        if (s_span_array[i].surface_attribute != cur) r->changed++;
        s_span_array[i].surface_attribute = cur;        /* [CONFIRMED @ 0x0042FB72] */
    }
    r->list = list;
    r->fnv_after = attr_fnv(s_span_array, 0, count);
    r->fnv_lane_after = lane_mask_fnv(s_span_array, count);
    TD5_LOG_I(LOG_TAG, "strip surface overrides: list %d (VA 0x%08X, %d pairs) over %d spans, "
              "%d spans changed (fnv %08X -> %08X)", list, (unsigned)ov->va, ov->count, count,
              r->changed, (unsigned)r->fnv_raw, (unsigned)r->fnv_after);
}

void td5_track_select_attribute_overrides(int list, const char *why_none)
{
    s_attr_ov_pending_list = (list >= 1 && list <= TD5_STRIP_ATTR_OVERRIDE_LISTS) ? list : 0;
    s_attr_ov_pending_why  = why_none;
    s_attr_ov_pending_mirror = NULL;
    s_attr_ov_pending_mirror_size = 0;
}

void td5_track_select_attribute_overrides_mirrored(int fwd_list, const void *fwd_strip,
                                                   size_t fwd_size)
{
    td5_track_select_attribute_overrides(fwd_list, fwd_strip ? NULL : "no forward strip to mirror");
    if (s_attr_ov_pending_list && fwd_strip) {
        s_attr_ov_pending_mirror = (const uint8_t *)fwd_strip;
        s_attr_ov_pending_mirror_size = fwd_size;
    } else {
        s_attr_ov_pending_list = 0;
    }
}

const TD5_StripAttrOverrideReport *td5_track_attribute_override_report(void)
{
    return &s_attr_ov_report;
}

uint32_t td5_track_surface_attr_fnv(int first, int count)
{
    if (!s_span_array || first < 0 || first >= s_span_count) return attr_fnv(NULL, 0, 0);
    if (count < 0 || first + count > s_span_count) count = s_span_count - first;
    return attr_fnv(s_span_array, first, count);
}

/* ========================================================================
 * Surface Type Lookup (0x42F100 GetTrackSegmentSurfaceType)
 *
 * The surface_attribute byte at +0x01 encodes two surface types:
 *   - Low nibble = primary surface type
 *   - High nibble = alternate surface type
 * The lane_bitmask at +0x02 selects which surface to use per lane:
 *   If bit N is set, lane N uses the alternate (high nibble) surface.
 * ======================================================================== */

int td5_track_get_surface_type(TD5_Actor *actor, int probe_index)
{
    TD5_TrackProbe *probe;
    TD5_StripSpan *sp;
    int lane;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) return td5_roam_surface_type(actor, probe_index);

    if (!actor || !s_span_array)
        return TD5_SURFACE_DRY_ASPHALT;

    /* Access the probe state within the actor.
     * Probes are at actor + 0x00, each 16 bytes, 8 probes total. */
    probe = (TD5_TrackProbe *)((uint8_t *)actor + probe_index * 16);
    /* [STALE SPAN GUARD 2026-10-09] probe->span_index is seeded straight from
     * actor->track_span_raw (td5_physics_suspension.c), so it inherits the same
     * cross-race staleness the actor fields do -- and this is the one
     * s_span_array access in this file with no length check (every sibling
     * tests against s_span_count). At stride 0x18 and 4 wheels per tick per
     * actor that is a wide exposure for a read the TD6 sub-path below already
     * bounds. Same result for any in-range span; dry asphalt (the no-track
     * answer this function already returns) past the end. */
    if ((int)probe->span_index < 0 || (int)probe->span_index >= s_span_count)
        return TD5_SURFACE_DRY_ASPHALT;
    sp = &s_span_array[probe->span_index];
    lane = probe->sub_lane_index;
    /* [task#15] TD6: return the per-lane SURFACE-GRID class (tagged 0x80) instead
     * of the TD5 nibble surface, so the physics grip/drag uses the TD6 tables. */
    if (g_active_td6_level > 0 && s_td6_surface_grid) {
        int lc = span_lane_count(sp);
        int l  = lane;
        int cell, cls;
        if (lc < 1) lc = 1;
        if (l < 0) l = 0;
        if (l >= lc) l = lc - 1;
        cell = (l * 8) / lc;
        if (cell > 7) cell = 7;
        cls = td5_track_td6_surface_class((int)probe->span_index, cell << 5);
        if (cls >= 0) return cls;   /* grid class 0..31; interpreted via g_active_td6_level */
    }
    return surface_type_for_span_lane(sp, lane);
}

/* ========================================================================
 * 4-Edge Cross-Product Boundary Tests (0x4440F0 UpdateActorTrackPosition)
 *
 * Determines which edges of the current track quad the actor has crossed
 * using cross-product sign tests on each of the 4 boundary edges.
 *
 * The 4-bit result encodes:
 *   bit 0 (0x01): forward boundary crossed
 *   bit 1 (0x02): right boundary crossed
 *   bit 2 (0x04): backward boundary crossed
 *   bit 3 (0x08): left boundary crossed
 *
 * On crossing, transitions to the neighbor span and recursively re-tests.
 * ======================================================================== */


/* ===== SECTION: position walker: boundary bits + recursive update ===== */

/**
 * Cross-product edge test: returns > 0 if the point (px,pz) is on the
 * "outside" of the edge from (ax,az) to (bx,bz).
 *
 *   cross = (bx - ax) * (pz - az) - (bz - az) * (px - ax)
 */
static inline int32_t edge_cross(int32_t ax, int32_t az,
                                  int32_t bx, int32_t bz,
                                  int32_t px, int32_t pz)
{
    int64_t dx = (int64_t)(bx - ax);
    int64_t dz = (int64_t)(bz - az);
    int64_t ex = (int64_t)(px - ax);
    int64_t ez = (int64_t)(pz - az);
    int64_t cross = dx * ez - dz * ex;
    if (cross > 0) return 1;
    if (cross < 0) return -1;
    return 0;
}

/**
 * Compute the 4-bit boundary crossing result for the given position
 * within the specified span and sub-lane.
 */
static uint8_t compute_boundary_bits(int span_idx, int sub_lane,
                                      int32_t pos_x, int32_t pos_z)
{
    TD5_StripSpan *sp;
    TD5_StripVertex *vl0, *vl1, *vr0, *vr1;
    int32_t ox, oz;
    int32_t lx0, lz0, lx1, lz1, rx0, rz0, rx1, rz1;
    uint8_t result = 0;
    uint8_t edge_mask;
    int lane_count;

    if (span_idx < 0 || span_idx >= s_span_count)
        return 0;

    sp = &s_span_array[span_idx];
    lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    /* Apply per-span-type lane offset (g_trackContactNormalYLut left / DAT_00474e41 right).
     * [CONFIRMED @ 0x00444208-0x00444336, LUT verified at 0x00474e40] */
    int left_off  = 0;
    int right_off = 0;
    if (sp->span_type >= 0 && sp->span_type < 12) {
        left_off  = k_quad_vertex_offsets[sp->span_type][0];
        right_off = k_quad_vertex_offsets[sp->span_type][1];
    }

    /* Get the 4 corner vertices for this sub-lane */
    vl0 = vertex_at(sp->left_vertex_index  + left_off  + sub_lane);
    vl1 = vertex_at(sp->left_vertex_index  + left_off  + sub_lane + 1);
    vr0 = vertex_at(sp->right_vertex_index + right_off + sub_lane);
    vr1 = vertex_at(sp->right_vertex_index + right_off + sub_lane + 1);

    /* Convert to world-space XZ (24.8 fixed-point) */
    ox = FP_SCALE(sp->origin_x);
    oz = FP_SCALE(sp->origin_z);

    lx0 = ox + ((int32_t)FP_SCALE(vl0->x));
    lz0 = oz + ((int32_t)FP_SCALE(vl0->z));
    lx1 = ox + ((int32_t)FP_SCALE(vl1->x));
    lz1 = oz + ((int32_t)FP_SCALE(vl1->z));
    rx0 = ox + ((int32_t)FP_SCALE(vr0->x));
    rz0 = oz + ((int32_t)FP_SCALE(vr0->z));
    rx1 = ox + ((int32_t)FP_SCALE(vr1->x));
    rz1 = oz + ((int32_t)FP_SCALE(vr1->z));

    /* Select edge mask based on sub-lane position within span.
     * For single-lane spans (sub_lane is both first AND last), AND both
     * masks together. [CONFIRMED @ 0x444188-0x4441A2] */
    edge_mask = 0x0F;
    if (sub_lane == 0)
        edge_mask = s_edge_mask_first[sp->span_type];
    if (sub_lane >= lane_count - 1)
        edge_mask &= s_edge_mask_last[sp->span_type];

    /* Test each edge. Cross product sign > 0 means outside.
     * Bit-to-edge mapping verified at disasm level in 0x00444208..0x00444336:
     *   0x01 FORWARD  = R0 -> L0  (near edge, traversed right-to-left)
     *   0x02 RIGHT    = R1 -> R0  (right side, traversed far-to-near)
     *   0x04 BACKWARD = L1 -> R1  (far edge, traversed left-to-right)
     *   0x08 LEFT     = L0 -> L1  (left side, traversed near-to-far)
     * Previously bits 0x01 and 0x04 had their edges swapped (port tested
     * L1->R1 for forward and R0->L0 for backward), producing a false
     * positive on every tick that made the walker drift monotonically
     * forward to span max_sp-1 and clamp. */

    if ((edge_mask & 0x01) && edge_cross(rx0, rz0, lx0, lz0, pos_x, pos_z) > 0)
        result |= 0x01;  /* FORWARD: R0 -> L0 */

    if ((edge_mask & 0x02) && edge_cross(rx1, rz1, rx0, rz0, pos_x, pos_z) > 0)
        result |= 0x02;  /* RIGHT: R1 -> R0 */

    if ((edge_mask & 0x04) && edge_cross(lx1, lz1, rx1, rz1, pos_x, pos_z) > 0)
        result |= 0x04;  /* BACKWARD: L1 -> R1 */

    if ((edge_mask & 0x08) && edge_cross(lx0, lz0, lx1, lz1, pos_x, pos_z) > 0)
        result |= 0x08;  /* LEFT: L0 -> L1 */

    return result;
}

/* [#20 2026-06-17] The TD5RE_TD6_BRANCHES / TD5RE_TD6_ROUTENET toggles were retired:
 * TD6 branches are connected drivable roads, so branch driving is always on (see
 * td5_track_td6_branches_drivable). */

/**
 * Resolve neighbor span index for a given crossing direction.
 * Returns the new span index (and updates sub_lane via pointer).
 */
/* [TRAFFIC LANE TAPER 2026-09-29] PORT-ONLY. Where a lane ENDS a few spans
 * ahead (e.g. Newcastle 513->517: the main road's lanes taper out on the left and
 * the road continues on the corridor's lanes), traffic that stayed in its lane
 * drove into the converging edge, the smart front ray braked it to a stop and it
 * sat there until FORCE-reset. Return a target sub-lane on target_span that is a
 * lane still present for `lookahead` spans ahead AND reachable from cur_span
 * (overlapping its lanes), comparing absolute lanes (lane base nibble +
 * sub-lane, the walker's plain-step arithmetic). The scan stops at any
 * fork/merge/corridor-end span so it never decides a fork. If the continuing
 * lanes do not overlap the current span (still before a merge point) the target
 * is returned unchanged, so a car is never steered into a gore. */
int td5_track_traffic_taper_lane(int cur_span, int target_span, int target_sub,
                                 int forward, int lookahead)
{
    int k, span, lo, hi, tbase, abs_lane, clo, chi;
    if (!s_span_array || target_span < 0 || target_span >= s_span_count ||
        cur_span < 0 || cur_span >= s_span_count || lookahead < 1)
        return target_sub;
    tbase = span_height_offset(&s_span_array[target_span]);
    lo = tbase;
    hi = tbase + span_lane_count(&s_span_array[target_span]) - 1;
    span = target_span;
    for (k = 0; k < lookahead; k++) {
        int t = s_span_array[span].span_type;
        int b, n;
        if (t == 8 || t == 9 || t == 10 || t == 11) break;
        span += forward ? 1 : -1;
        if (span < 0 || span >= s_span_count) break;
        t = s_span_array[span].span_type;
        if (t == 8 || t == 9 || t == 10 || t == 11) break;   /* don't look past a junction */
        b = span_height_offset(&s_span_array[span]);
        n = span_lane_count(&s_span_array[span]);
        if (n < 1) break;
        if (b > lo) lo = b;
        if (b + n - 1 < hi) hi = b + n - 1;
    }
    if (lo > hi) return target_sub;
    /* reachability: continuing lanes must overlap the lanes the car can be on now */
    clo = span_height_offset(&s_span_array[cur_span]);
    chi = clo + span_lane_count(&s_span_array[cur_span]) - 1;
    if (hi < clo - 1 || lo > chi + 1) return target_sub;
    abs_lane = tbase + target_sub;
    if (abs_lane < lo) abs_lane = lo;
    if (abs_lane > hi) abs_lane = hi;
    return abs_lane - tbase;
}

/* [TRAFFIC FORK CHOICE 2026-09-29] PORT-ONLY. Look up to `maxscan` spans ahead of
 * span_idx (in the direction of travel) for a fork the walker decides by sub-lane
 * (type 8 forward / type 11 oncoming, standard right-side forks only). On a hit,
 * return the fork span and the ABSOLUTE lane bands (lane base nibble + sub-lane)
 * that lead to the main road and to the branch, using the walker's own rule
 * (sub < lanes of the next main span -> main). Returns -1 if none. */
int td5_track_traffic_fork_ahead(int span_idx, int forward, int maxscan,
                                 int *main_lo, int *main_hi, int *br_lo, int *br_hi)
{
    int k, span = span_idx;
    if (!s_span_array || span_idx < 0 || span_idx >= s_span_count) return -1;
    for (k = 0; k <= maxscan; k++) {
        const TD5_StripSpan *sp;
        if (span < 0 || span >= s_span_count) return -1;
        sp = &s_span_array[span];
        if (forward && sp->span_type == 8) {
            int rev_native = fork_mirrored(span);   /* [round I ID item 4] */
            int base = span_height_offset(sp), n = span_lane_count(sp), nm;
            if (rev_native && fork_is_left(span) && !g_td5.reverse_direction && span + 1 < s_span_count &&
                td5_env_flag_on("TD5RE_TRAFFIC_LEFT_FORK")) {
                /* [1019 V] a LEFT corridor owns the LOW lanes (the mirror of the walker's rule below) */
                nm = span_lane_count(&s_span_array[span + 1]);
                if (nm < 1 || nm >= n) return -1;
                *br_lo = base; *br_hi = base + (n - nm) - 1;
                *main_lo = base + (n - nm); *main_hi = base + n - 1;
                return span;
            }
            if (rev_native || span + 1 >= s_span_count) return -1;
            nm = span_lane_count(&s_span_array[span + 1]);
            if (nm < 1 || nm >= n) return -1;
            *main_lo = base; *main_hi = base + nm - 1;
            *br_lo = base + nm; *br_hi = base + n - 1;
            return span;
        }
        if (!forward && sp->span_type == 11) {
            int base = span_height_offset(sp), n = span_lane_count(sp), nm;
            if (fork_is_left(span) && span - 1 >= 0 && td5_env_flag_on("TD5RE_TRAFFIC_LEFT_FORK") &&
                td5_env_flag_on("TD5RE_TRACK_LEFT_CORR_END") && !g_td5.reverse_direction) {
                /* [round F FD] oncoming car at a LEFT rejoin: the corridor is the LOW lanes (walker mirror rule) */
                nm = span_lane_count(&s_span_array[span - 1]);
                if (nm < 1 || nm >= n) return -1;
                *br_lo = base; *br_hi = base + (n - nm) - 1;
                *main_lo = base + (n - nm); *main_hi = base + n - 1;
                return span;
            }
            if (fork_is_left(span) || span - 1 < 0) return -1;
            nm = span_lane_count(&s_span_array[span - 1]);
            if (nm < 1 || nm >= n) return -1;
            *main_lo = base; *main_hi = base + nm - 1;
            *br_lo = base + nm; *br_hi = base + n - 1;
            return span;
        }
        if (sp->span_type == 9 || sp->span_type == 10) return -1;   /* corridor end */
        span += forward ? 1 : -1;
    }
    return -1;
}

/* Absolute lane helpers for traffic lane targeting (base nibble + sub-lane). */
int td5_track_span_lane_base(int span_idx)
{
    if (!s_span_array || span_idx < 0 || span_idx >= s_span_count) return 0;
    return span_height_offset(&s_span_array[span_idx]);
}

/* [TRAFFIC FORK TARGET 2026-09-29] PORT-ONLY. Predict where the walker will send a
 * car that leaves span_idx in its direction of travel, using the SAME sub-lane rule
 * resolve_neighbor applies at a fork / corridor end, so traffic steering can aim at
 * the road the walker will actually put the car on. Returns the destination span
 * and (via out_sub_lane) the walker's sub-lane there, or -1 when the step is a plain
 * span+-1 (caller keeps its default target) or the fork is one of the geometric
 * variants (reverse native circuit / topology-first left fork), which stay as they
 * were. Pure: no logging, no state. */
int td5_track_traffic_next_span(int span_idx, int sub_lane, int forward, int *out_sub_lane)
{
    const TD5_StripSpan *sp;
    int cur_lanes, dst, dst_lanes;
    if (!s_span_array || span_idx < 0 || span_idx >= s_span_count) return -1;
    sp = &s_span_array[span_idx];
    cur_lanes = span_lane_count(sp);
    if (forward) {
        if (sp->span_type == 8) {
            int next_idx = span_idx + 1;
            int rev_native = fork_mirrored(span_idx);   /* [round I ID item 4] */
            if (rev_native && fork_is_left(span_idx) && !g_td5.reverse_direction && next_idx < s_span_count &&
                td5_env_flag_on("TD5RE_TRAFFIC_LEFT_FORK")) {
                /* [1019 V] LEFT corridor: the low lanes lead into it, lane index unchanged (walker mirror rule) */
                int bl, d2 = (int)sp->link_next;
                if (d2 < 0 || d2 >= s_span_count) return -1;
                bl = span_lane_count(&s_span_array[d2]);
                if (sub_lane >= bl) {                                          /* main half: the lane index drops by the corridor's lanes */
                    int sl = sub_lane - bl, ml = span_lane_count(&s_span_array[next_idx]);
                    if (sl < 0) sl = 0;
                    if (ml > 0 && sl >= ml) sl = ml - 1;
                    if (out_sub_lane) *out_sub_lane = sl;
                    return next_idx;
                }
                if (out_sub_lane) *out_sub_lane = sub_lane;
                return d2;
            }
            if (rev_native || next_idx >= s_span_count) return -1;
            if (sub_lane < span_lane_count(&s_span_array[next_idx])) return -1;  /* main */
            dst = (int)sp->link_next;
        } else if (sp->span_type == 10) {
            dst = (int)sp->link_next;
        } else {
            return -1;
        }
    } else {
        if (sp->span_type == 11) {
            int prev_idx = span_idx - 1;
            if (fork_is_left(span_idx) && prev_idx >= 0 && td5_env_flag_on("TD5RE_TRAFFIC_LEFT_FORK") &&
                td5_env_flag_on("TD5RE_TRACK_LEFT_CORR_END") && !g_td5.reverse_direction) {
                /* [round F FD] oncoming at a LEFT rejoin: the low lanes lead into the corridor, lane kept;
                 * the main half's lane index drops by the corridor's lanes (walker mirror rule) */
                int bl, d2 = (int)sp->link_prev;
                if (d2 < 0 || d2 >= s_span_count) return -1;
                bl = span_lane_count(&s_span_array[d2]);
                if (sub_lane >= bl) {
                    int sl = sub_lane - bl, ml = span_lane_count(&s_span_array[prev_idx]);
                    if (sl < 0) sl = 0;
                    if (ml > 0 && sl >= ml) sl = ml - 1;
                    if (out_sub_lane) *out_sub_lane = sl;
                    return prev_idx;
                }
                if (out_sub_lane) *out_sub_lane = sub_lane;
                return d2;
            }
            if (fork_is_left(span_idx) || prev_idx < 0) return -1;
            if (sub_lane < span_lane_count(&s_span_array[prev_idx])) return -1; /* main */
            dst = (int)sp->link_prev;
        } else if (sp->span_type == 9) {
            dst = (int)sp->link_prev;
        } else {
            return -1;
        }
    }
    if (dst < 0 || dst >= s_span_count) return -1;
    dst_lanes = span_lane_count(&s_span_array[dst]);
    if (out_sub_lane) {
        /* [round F FD] corridor end / start onto a LEFT fork's wide span: lane index kept (walker rule) */
        const int keep = (sp->span_type == 10 || sp->span_type == 9) && corr_end_keeps_lane(dst);
        int sl = keep ? sub_lane : sub_lane + dst_lanes - cur_lanes;
        if (sl < 0) sl = 0;
        if (dst_lanes > 0 && sl >= dst_lanes) sl = dst_lanes - 1;
        *out_sub_lane = sl;
    }
    return dst;
}

/* ===== [round H HA step 2] LANE COORDINATES (PORT-ONLY helpers for the racer AI) =====
 * A lateral position as a LANE COORDINATE: lane index + fraction inside that lane, on the span's route frame (the
 * near row, the frame td5_track_sample_target_point and td5_track_get_span_route_frame use). Unlike a fraction of the
 * road width it means the same lane on the next span whatever its width, and it maps through a fork, a corridor end
 * and a lane drop exactly as the walker maps a car's sub-lane [CONFIRMED @ 0x004440F0: type 8 sub >= next lanes ->
 * link, sub += dest lanes - cur lanes; type 10 the same; else sub += base nibble - dest base nibble]. */
static int lane_row(int span, int *lvi)
{
    const TD5_StripSpan *sp;
    int n, t;
    if (!s_span_array || !s_vertex_table || span < 0 || span >= s_span_count) return 0;
    sp = &s_span_array[span];
    n = span_lane_count(sp);
    t = sp->span_type;
    if (t >= 0 && t < 12) n += (int)k_target_vertex_offsets[t][0];
    if (n < 1) n = 1;
    if (lvi) *lvi = (int)sp->left_vertex_index;
    return n;
}
/* Lanes of `span`'s route frame (the near row). 0 = no geometry. */
int td5_track_row_lanes(int span) { return lane_row(span, NULL); }
/* position (0..1 across the frame) of row vertex i, by projection on the frame's left -> right axis */
static double lane_vertex_u(int lvi, int n, int i)
{
    const TD5_StripVertex *a = vertex_at(lvi), *b = vertex_at(lvi + n), *v = vertex_at(lvi + i);
    double ex, ez, w2;
    if (!a || !b || !v) return (double)i / (double)n;
    ex = (double)b->x - a->x; ez = (double)b->z - a->z;
    w2 = ex * ex + ez * ez;
    if (w2 < 1.0) return (double)i / (double)n;
    return (((double)v->x - a->x) * ex + ((double)v->z - a->z) * ez) / w2;
}
/* Road fraction (0 = left rail) of lane coordinate `lane` on `span`. */
double td5_track_lane_to_u(int span, double lane)
{
    int lvi = 0, n = lane_row(span, &lvi), i;
    double f, u0, u1;
    if (n <= 0) return 0.5;
    if (lane < 0.0) lane = 0.0;
    if (lane > (double)n) lane = (double)n;
    i = (int)lane; if (i >= n) i = n - 1;
    f = lane - (double)i;
    u0 = lane_vertex_u(lvi, n, i); u1 = lane_vertex_u(lvi, n, i + 1);
    return u0 + (u1 - u0) * f;
}
/* Lane coordinate of road fraction `u` on `span`. */
double td5_track_u_to_lane(int span, double u)
{
    int lvi = 0, n = lane_row(span, &lvi), i;
    if (n <= 0) return 0.5;
    if (u <= 0.0) return 0.0;
    if (u >= 1.0) return (double)n;
    for (i = 0; i < n; i++) {
        const double u0 = lane_vertex_u(lvi, n, i), u1 = lane_vertex_u(lvi, n, i + 1);
        if (u < u1 || i == n - 1) {
            double f = (u1 - u0 > 1e-9) ? (u - u0) / (u1 - u0) : 0.5;
            if (f < 0.0) f = 0.0;
            if (f > 1.0) f = 1.0;
            return (double)i + f;
        }
    }
    return (double)n * u;
}
/* One step FORWARD along the path of a car in lane coordinate *lane of `span`: returns the span it reaches and
 * re-expresses *lane there (a lane that ends puts the car in the middle of the edge lane that goes on). -1 at the end
 * of a point-to-point ring or on bad data. *changed (optional): bit 0 = the step passes a ROAD JUNCTION (a fork span,
 * a corridor's last span, or it lands on a rejoin span), bit 1 = the lanes changed some other way (a lane that ends
 * or begins). */
int td5_track_lane_walk(int span, double *lane, int *changed)
{
    const TD5_StripSpan *sp;
    int n, sub, nsub = 0, dst, dn, ring = g_td5.track_span_ring_length;
    double f;
    if (changed) *changed = 0;
    if (!s_span_array || span < 0 || span >= s_span_count || !lane) return -1;
    sp = &s_span_array[span];
    n = span_lane_count(sp); if (n < 1) n = 1;
    sub = (int)*lane; if (sub < 0) sub = 0; if (sub >= n) sub = n - 1;
    f = *lane - (double)sub; if (f < 0.0) f = 0.0; if (f > 1.0) f = 1.0;
    dst = td5_track_traffic_next_span(span, sub, 1, &nsub);
    if (dst >= 0) {
        if (changed) *changed |= 1;
    } else {
        dst = span + 1;
        if (ring > 0 && ring <= s_span_count && span < ring && dst >= ring) {
            if (g_td5.track_type != TD5_TRACK_CIRCUIT) return -1;
            dst = 0;
        }
        if (dst >= s_span_count) return -1;
        nsub = sub + span_height_offset(sp) - span_height_offset(&s_span_array[dst]);
    }
    dn = lane_row(dst, NULL);
    if (dn <= 0) return -1;
    if (nsub < 0)   { nsub = 0;      f = 0.5; }
    if (nsub >= dn) { nsub = dn - 1; f = 0.5; }
    if (changed) {
        if (sp->span_type == 8 || sp->span_type == 10 || s_span_array[dst].span_type == 11) *changed |= 1;
        else if (dn != lane_row(span, NULL) || sp->span_type >= 2) *changed |= 2;
    }
    *lane = (double)nsub + f;
    return dst;
}
/* A type-8 fork whose span is its main road's lanes plus its corridor's lanes side by side, corridor on the high
 * lanes (the walker's rule): *main_lanes = lanes of the road that goes on (span + 1), *branch = the corridor's first
 * span. 0 for anything else (a left fork of a generated track, a reverse native circuit, bad links). */
int td5_track_fork_split(int span, int *main_lanes, int *branch)
{
    const TD5_StripSpan *sp;
    int lf, lm, lb, b;
    if (!s_span_array || span < 0 || span + 1 >= s_span_count) return 0;
    sp = &s_span_array[span];
    if (sp->span_type != 8) return 0;
    if (fork_mirrored(span)) return 0;   /* [round I ID item 4] was: fork_is_left || reverse race on a TD5 track */
    b = (int)sp->link_next;
    if (b < 0 || b >= s_span_count) return 0;
    lf = span_lane_count(sp); lm = span_lane_count(&s_span_array[span + 1]); lb = span_lane_count(&s_span_array[b]);
    if (lm < 1 || lb < 1 || lm + lb != lf) return 0;
    if (main_lanes) *main_lanes = lm;
    if (branch) *branch = b;
    return 1;
}
/* Lane coordinate on `span` of the boundary between lanes k-1 and k of span `ref` (by the base-nibble lane numbering
 * the walker keeps across plain spans). */
double td5_track_lane_edge_on(int span, int ref, int k)
{
    if (!s_span_array || span < 0 || span >= s_span_count || ref < 0 || ref >= s_span_count) return (double)k;
    return (double)(k + span_height_offset(&s_span_array[ref]) - span_height_offset(&s_span_array[span]));
}

/* ===== [round I ID item 1] THE ROAD'S VERTICAL PROFILE (PORT-ONLY helpers for the AI crest speed limit) =====
 * Centres of a span's near row (left_vertex_index) and far row (right_vertex_index), any span type, in world track
 * units (origin + vertex; +y is up: IntegrateVehiclePoseAndContacts subtracts gravity from velocity y). The row
 * lengths are the walker's (k_target_vertex_offsets: a lane that begins has a short near row, one that ends a
 * short far row). 0 = no geometry. */
int td5_track_span_row_centres(int span, double nearc[3], double farc[3])
{
    const TD5_StripSpan *sp;
    const TD5_StripVertex *a, *b, *c, *d;
    int n, t, nn, nf;
    if (!s_span_array || !s_vertex_table || span < 0 || span >= s_span_count) return 0;
    sp = &s_span_array[span];
    n = span_lane_count(sp); if (n < 1) n = 1;
    t = sp->span_type;
    nn = n + ((t >= 0 && t < 12) ? (int)k_target_vertex_offsets[t][0] : 0); if (nn < 1) nn = 1;
    nf = n + ((t >= 0 && t < 12) ? (int)k_target_vertex_offsets[t][1] : 0); if (nf < 1) nf = 1;
    a = vertex_at((int)sp->left_vertex_index);  b = vertex_at((int)sp->left_vertex_index + nn);
    c = vertex_at((int)sp->right_vertex_index); d = vertex_at((int)sp->right_vertex_index + nf);
    if (!a || !b || !c || !d) return 0;
    nearc[0] = (double)sp->origin_x + 0.5 * ((double)a->x + b->x);
    nearc[1] = (double)sp->origin_y + 0.5 * ((double)a->y + b->y);
    nearc[2] = (double)sp->origin_z + 0.5 * ((double)a->z + b->z);
    farc[0]  = (double)sp->origin_x + 0.5 * ((double)c->x + d->x);
    farc[1]  = (double)sp->origin_y + 0.5 * ((double)c->y + d->y);
    farc[2]  = (double)sp->origin_z + 0.5 * ((double)c->z + d->z);
    return 1;
}
int td5_track_span_type(int span)
{
    if (!s_span_array || span < 0 || span >= s_span_count) return -1;
    return (int)s_span_array[span].span_type;
}
/* The next span down the road: a corridor's last span (type 10) -> the main span it joins, the ring's last span ->
 * 0 on a circuit, a fork span -> the main road (span + 1). -1 = the road ends (point-to-point ring, end of table). */
int td5_track_span_succ(int span)
{
    const int ring = g_td5.track_span_ring_length;
    int d;
    if (!s_span_array || span < 0 || span >= s_span_count) return -1;
    if (s_span_array[span].span_type == 10) {
        d = (int)s_span_array[span].link_next;
        return (d >= 0 && d < s_span_count) ? d : -1;
    }
    d = span + 1;
    if (ring > 0 && ring <= s_span_count && span < ring && d >= ring)
        return g_td5.track_type == TD5_TRACK_CIRCUIT ? 0 : -1;
    return d < s_span_count ? d : -1;
}
/* The span before: a corridor's first span (type 9) -> the fork span it leaves, the ring's first span -> the last on a
 * circuit. -1 = none (start of a point-to-point ring; a span that follows another corridor's end in the table). */
int td5_track_span_pred(int span)
{
    const int ring = g_td5.track_span_ring_length;
    int d;
    if (!s_span_array || span < 0 || span >= s_span_count) return -1;
    if (s_span_array[span].span_type == 9) {
        d = (int)s_span_array[span].link_prev;
        return (d >= 0 && d < s_span_count) ? d : -1;
    }
    if (span == 0)
        return (g_td5.track_type == TD5_TRACK_CIRCUIT && ring > 1 && ring <= s_span_count) ? ring - 1 : -1;
    d = span - 1;
    if (ring > 0 && span >= ring && (span == ring || s_span_array[d].span_type == 10)) return -1;
    return d;
}

static int resolve_neighbor(int span_idx, int *sub_lane, uint8_t crossing_bit,
                            int32_t pos_x, int32_t pos_z)
{
    /* pos_x/pos_z (24.8 world) are used by the geometric fork branch decision
     * in the type-8 reverse-native case below. */
    TD5_StripSpan *sp = &s_span_array[span_idx];
    int new_span = span_idx;
    int h_offset = span_height_offset(sp);
    int cur_lane_count = span_lane_count(sp);

    /* Junction branch decision [CONFIRMED @ 0x004440F0]:
     * The original uses running sub_lane_index (cVar15) directly for the
     * junction routing decision — no geometric projection.
     *   Type 8 (fwd junction): sub_lane < next_span.lane_count → span+1 (main)
     *                          sub_lane >= next_span.lane_count → forward_link (branch)
     *   Type 11 (bwd junction): sub_lane < prev_span.lane_count → span-1 (main)
     *                           sub_lane >= prev_span.lane_count → backward_link (branch)
     * Branch delta: sub_lane += branch_dest_lanes - cur_lane_count [CONFIRMED]
     * Walker appends ±1 post-step unconditionally [CONFIRMED @ 0x004440F0 cases 0x01/0x04] */

    switch (crossing_bit) {
    case 0x01: /* Forward */
        switch (sp->span_type) {
        case 8: { /* JUNCTION_FWD [CONFIRMED @ 0x004440F0]:
                   * original uses running cVar15 (sub_lane_index) directly:
                   *   cVar15 < next_span.lane_count → main road (span+1), no delta
                   *   cVar15 >= next_span.lane_count → branch (link_next),
                   *     cVar15 += branch_dest_lanes - cur_lanes
                   * threshold = pbVar1[0x1b] & 0xf = span_records[(span_idx+1)*0x18+3] & 0xf
                   *           = span_lane_count(&s_span_array[span_idx+1]) [CONFIRMED]
                   * walker appends -1 post-step unconditionally [CONFIRMED] */
            int next_idx = span_idx + 1;
            int sl = *sub_lane;
            if (next_idx >= 0 && next_idx < s_span_count) {
                int next_lanes = span_lane_count(&s_span_array[next_idx]);
                /* [NATIVE REVERSE CIRCUIT 2026-06-29] gen_reverse_track.py mirrors
                 * the forward strip with a LATERAL FLIP (needed for surface
                 * winding), moving the branch from the high-sub_lane (right) side
                 * to the LOW-sub_lane (left) side. The original test
                 * "sub_lane >= next_lanes -> branch" assumes the branch is on the
                 * right, so on a reverse native circuit it sends the MAIN-road car
                 * down the branch and vice versa -> the car can't traverse either
                 * fork. Invert the test (branch when sub_lane < branch_lanes) for
                 * reverse native circuits; forward + TD6 keep the original path. */
                int rev_native, rev_low;   /* [TOPOLOGY-FIRST] [round I ID item 4] the side is the strip's (fork_walk_mode) */
                int br_idx = (int)sp->link_next;
                int br_lanes = (br_idx >= 0 && br_idx < s_span_count)
                               ? span_lane_count(&s_span_array[br_idx]) : 0;
                fork_walk_mode(span_idx, &rev_native, &rev_low);
                if (rev_native && br_lanes > 0) {
                    /* [GEO 2026-06-29] Reverse fork: decide branch-vs-main by which
                     * corridor the car is PHYSICALLY in. The lateral mirror put the
                     * branch on the LOW-sub_lane (left) side, but a car straddling the
                     * divider has an unreliable sub_lane; geometry is authoritative.
                     * Falls back to the sub_lane test mid-gore. Span choice only —
                     * the existing sub_lane arithmetic (and the caller's -1 post-step)
                     * is preserved. [round I ID item 4] On a strip whose corridor is on
                     * the HIGH lanes (rev_low 0) the arithmetic is the original's
                     * [CONFIRMED @ 0x004440F0]: corridor sub += link lanes - fork lanes,
                     * main sub kept. */
                    int take_branch;
                    if (!geo_fork_decide(next_idx, br_idx, pos_x, pos_z, &take_branch))
                        take_branch = rev_low ? (sl < br_lanes) : (sl >= next_lanes);
                    if (take_branch) {
                        new_span = br_idx;
                        if (!rev_low) *sub_lane = sl + br_lanes - cur_lane_count;
                        TD5_LOG_I(LOG_TAG, "jfwd_branch[rev]: span=%d sl=%d br_lanes=%d -> span=%d sl_new=%d",
                                  span_idx, sl, br_lanes, new_span, *sub_lane);
                    } else {
                        new_span = next_idx;
                        if (rev_low) *sub_lane = sl - br_lanes;
                        TD5_LOG_I(LOG_TAG, "jfwd_main[rev]: span=%d sl=%d br_lanes=%d -> span=%d sl_new=%d",
                                  span_idx, sl, br_lanes, new_span, *sub_lane);
                    }
                } else if (sl < next_lanes) {
                    /* Main road — no sub_lane delta; walker applies -1 */
                    new_span = next_idx;
                    TD5_LOG_I(LOG_TAG, "jfwd_main: span=%d sl=%d next_lanes=%d -> span=%d",
                              span_idx, sl, next_lanes, new_span);
                } else {
                    /* Branch road — apply dest-lane delta (native TD5 only) */
                    new_span = (int)sp->link_next;
                    if (new_span >= 0 && new_span < s_span_count) {
                        int branch_lanes = span_lane_count(&s_span_array[new_span]);
                        sl += branch_lanes - cur_lane_count;
                        *sub_lane = sl;
                    } else {
                        new_span = next_idx; /* fallback to main */
                    }
                    TD5_LOG_I(LOG_TAG, "jfwd_branch: span=%d sl=%d next_lanes=%d -> span=%d sl_new=%d",
                              span_idx, *sub_lane, next_lanes, new_span, sl);
                }
            }
            break;
        }
        case 10: /* SENTINEL_END: always follow forward link */
            new_span = (int)sp->link_next;
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_lanes = span_lane_count(&s_span_array[new_span]);
                if (corr_end_keeps_lane(new_span)) {   /* [round F FD] left corridor: lane kept */
                    TD5_LOG_I(LOG_TAG, "jend_left: span=%d sl=%d -> span=%d sl=%d (kept, left corridor)",
                              span_idx, *sub_lane, new_span, *sub_lane);
                } else {
                    *sub_lane += dest_lanes - cur_lane_count;
                }
            }
            break;
        default:
            new_span = span_idx + 1;
            /* Normal: adjust sub_lane by height_offset difference [CONFIRMED @ 0x444414] */
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_h = span_height_offset(&s_span_array[new_span]);
                *sub_lane += h_offset - dest_h;
            }
            break;
        }
        break;

    case 0x02: /* Right (forward + lateral) */
        switch (sp->span_type) {
        case 8: { /* JUNCTION_FWD: same branch decision as 0x01 [CONFIRMED @ 0x004440F0] */
            int next_idx = span_idx + 1;
            int sl = *sub_lane;
            if (next_idx >= 0 && next_idx < s_span_count) {
                int next_lanes = span_lane_count(&s_span_array[next_idx]);
                /* [GEO 2026-06-29] Reverse circuits: case 0x02 historically used the
                 * forward sub_lane test (branch on the high side), which is wrong for
                 * the laterally-mirrored reverse fork — a fork crossed via a forward-
                 * right step then routed the car down the wrong corridor. Use the same
                 * geometric (branch-vs-main) decision as case 0x01, sub_lane heuristic
                 * inverted for reverse as a fallback. */
                int rev_native, rev_low;   /* [TOPOLOGY-FIRST] [round I ID item 4] */
                int br_idx = (int)sp->link_next;
                int br_lanes = (br_idx >= 0 && br_idx < s_span_count)
                               ? span_lane_count(&s_span_array[br_idx]) : 0;
                fork_walk_mode(span_idx, &rev_native, &rev_low);
                if (rev_native && br_lanes > 0) {
                    int take_branch;
                    if (!geo_fork_decide(next_idx, br_idx, pos_x, pos_z, &take_branch))
                        take_branch = rev_low ? (sl < br_lanes) : (sl >= next_lanes);
                    if (take_branch) {
                        new_span = br_idx;
                        if (!rev_low) *sub_lane = sl + br_lanes - cur_lane_count;   /* the original's arithmetic */
                    } else {
                        new_span = next_idx;
                        if (rev_low) *sub_lane = sl - br_lanes;
                    }
                } else if (sl < next_lanes) {
                    new_span = next_idx;
                    /* [round F FD item 2] logged like case 0x01: a crossing through this forward + lateral case used
                     * to leave no line, so counting jfwd_* lines undercounted corridor entries (feature 1 report). */
                    TD5_LOG_I(LOG_TAG, "jfwd_main[0x02]: span=%d sl=%d next_lanes=%d -> span=%d",
                              span_idx, sl, next_lanes, new_span);
                } else {
                    new_span = (int)sp->link_next;
                    if (new_span >= 0 && new_span < s_span_count) {
                        int branch_lanes = span_lane_count(&s_span_array[new_span]);
                        sl += branch_lanes - cur_lane_count;
                        *sub_lane = sl;
                    } else {
                        new_span = next_idx;
                    }
                    TD5_LOG_I(LOG_TAG, "jfwd_branch[0x02]: span=%d sl=%d next_lanes=%d -> span=%d",
                              span_idx, *sub_lane, next_lanes, new_span);
                }
            } else {
                new_span = span_idx + 1;
            }
            break;
        }
        case 10:
            new_span = (int)sp->link_next;
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_lanes = span_lane_count(&s_span_array[new_span]);
                if (!corr_end_keeps_lane(new_span))   /* [round F FD] left corridor: lane kept */
                *sub_lane += dest_lanes - cur_lane_count;
            }
            break;
        default:
            new_span = span_idx + 1;
            /* [BUGFIX 2026-05-26] Apply src_h - dest_h on the DEFAULT path only,
             * matching orig 0x00444613-0x0044461B (SHR EDI,4; SHR EAX,4; SUB EDI,EAX;
             * ADD ECX,EDI). Previously the port added h_offset (src only) AFTER the
             * switch unconditionally, which (a) fired on type-8/10 paths that orig
             * skips and (b) used src_h instead of (src_h - dest_h). On Edinburgh
             * L16 spans 263-265 (h=5) → 266 (h=6) this produced sub_lane jumps of
             * +5..+7 per tick instead of ±1, sending the RL wheel to sub_lane 0
             * (left edge) where probe_span_lane_height picks a different triangle
             * → +147K fp ground spike → chassis snap → launch (span 260-272). */
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_h = span_height_offset(&s_span_array[new_span]);
                *sub_lane += h_offset - dest_h;
            }
            break;
        }
        break;

    case 0x04: /* Backward */
        switch (sp->span_type) {
        case 11: { /* JUNCTION_BWD [CONFIRMED @ 0x004440F0]:
                    * threshold = pbVar1[-0x15] & 0xf
                    *           = span_records[(span_idx-1)*0x18+3] & 0xf
                    *           = span_lane_count(&s_span_array[span_idx-1]) [CONFIRMED]
                    * cVar15 >= prev_lanes → branch (link_prev), delta applied
                    * cVar15 <  prev_lanes → main road (span-1), no delta
                    * walker appends +1 post-step [CONFIRMED] */
            int prev_idx = span_idx - 1;
            int sl = *sub_lane;
            if (prev_idx >= 0 && prev_idx < s_span_count && fork_is_left(span_idx)) {
                /* [TOPOLOGY-FIRST] LEFT corridor: the LOW sub-lanes are the
                 * branch (mirror of the confirmed rule); geometry decides where
                 * it can, the mirrored sub-lane test is the fallback. */
                int br_idx = (int)sp->link_prev;
                int br_lanes = (br_idx >= 0 && br_idx < s_span_count)
                               ? span_lane_count(&s_span_array[br_idx]) : 0;
                int take_branch;
                if (br_lanes <= 0 || !geo_fork_decide(prev_idx, br_idx, pos_x, pos_z, &take_branch))
                    take_branch = (br_lanes > 0) && (sl < br_lanes);
                if (take_branch) new_span = br_idx;
                else { new_span = prev_idx; *sub_lane = sl - br_lanes; }
            } else
            if (prev_idx >= 0 && prev_idx < s_span_count) {
                int prev_lanes = span_lane_count(&s_span_array[prev_idx]);
                if (sl >= prev_lanes) {
                    /* Branch road via link_prev (faithful; TD6 branches connected) */
                    new_span = (int)sp->link_prev;
                    if (new_span >= 0 && new_span < s_span_count) {
                        int branch_lanes = span_lane_count(&s_span_array[new_span]);
                        sl += branch_lanes - cur_lane_count;
                        *sub_lane = sl;
                    } else {
                        new_span = prev_idx; /* fallback to main */
                    }
                } else {
                    /* Main road — no sub_lane delta; walker applies +1 */
                    new_span = prev_idx;
                }
            }
            break;
        }
        case 9: /* SENTINEL_START: always follow backward link */
            new_span = (int)sp->link_prev;
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_lanes = span_lane_count(&s_span_array[new_span]);
                if (!corr_end_keeps_lane(new_span))   /* [round F FD] left corridor: lane kept */
                *sub_lane += dest_lanes - cur_lane_count;
            }
            break;
        default:
            new_span = span_idx - 1;
            if (new_span >= 0) {
                int dest_h = span_height_offset(&s_span_array[new_span]);
                *sub_lane += h_offset - dest_h;
            }
            break;
        }
        break;

    case 0x08: /* Left (backward + lateral) */
        switch (sp->span_type) {
        case 11: { /* JUNCTION_BWD: same branch decision as 0x04 [CONFIRMED @ 0x004440F0] */
            int prev_idx = span_idx - 1;
            int sl = *sub_lane;
            if (prev_idx >= 0 && prev_idx < s_span_count && fork_is_left(span_idx)) {
                /* [TOPOLOGY-FIRST] LEFT corridor: the LOW sub-lanes are the
                 * branch (mirror of the confirmed rule); geometry decides where
                 * it can, the mirrored sub-lane test is the fallback. */
                int br_idx = (int)sp->link_prev;
                int br_lanes = (br_idx >= 0 && br_idx < s_span_count)
                               ? span_lane_count(&s_span_array[br_idx]) : 0;
                int take_branch;
                if (br_lanes <= 0 || !geo_fork_decide(prev_idx, br_idx, pos_x, pos_z, &take_branch))
                    take_branch = (br_lanes > 0) && (sl < br_lanes);
                if (take_branch) new_span = br_idx;
                else { new_span = prev_idx; *sub_lane = sl - br_lanes; }
            } else
            if (prev_idx >= 0 && prev_idx < s_span_count) {
                int prev_lanes = span_lane_count(&s_span_array[prev_idx]);
                if (sl >= prev_lanes) {
                    new_span = (int)sp->link_prev;
                    if (new_span >= 0 && new_span < s_span_count) {
                        int branch_lanes = span_lane_count(&s_span_array[new_span]);
                        sl += branch_lanes - cur_lane_count;
                        *sub_lane = sl;
                    } else {
                        new_span = prev_idx;
                    }
                } else {
                    new_span = prev_idx;
                }
            } else {
                new_span = span_idx - 1;
            }
            break;
        }
        case 9:
            new_span = (int)sp->link_prev;
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_lanes = span_lane_count(&s_span_array[new_span]);
                if (!corr_end_keeps_lane(new_span))   /* [round F FD] left corridor: lane kept */
                *sub_lane += dest_lanes - cur_lane_count;
            }
            break;
        default:
            new_span = span_idx - 1;
            /* [BUGFIX 2026-05-26] Apply src_h - dest_h on the DEFAULT path only,
             * matching orig 0x00444E97-0x00444E9F (SHR EDI,4; SHR EDX,4; SUB EDI,EDX;
             * ADD ECX,EDI). Same formula as case 0x02 — orig adds (src_h - dest_h)
             * for BOTH lateral directions despite case 0x08 moving backward. See
             * case 0x02 default branch above for the launch-chain root-cause
             * explanation. */
            if (new_span >= 0 && new_span < s_span_count) {
                int dest_h = span_height_offset(&s_span_array[new_span]);
                *sub_lane += h_offset - dest_h;
            }
            break;
        }
        break;
    }

    /* Branch-return safety net: only fires when the walker lands on a
     * span that's truly out of bounds (negative or >= s_span_count).
     * Do NOT fire just because new_span crossed a branch boundary —
     * adjacent branches may legitimately have consecutive span indices,
     * and the 8/9/10/11 span-type handlers already handle proper
     * branch-to-main-road returns via link_next/link_prev.
     *
     * This safety net only protects against walker producing truly
     * invalid spans (e.g. branch road data without a terminator). */
    if ((sp->span_type < 8 || sp->span_type > 11) &&
        (new_span < 0 || new_span >= s_span_count)) {   /* OOB safety net only */
        int ring = g_td5.track_span_ring_length;
        if (span_idx >= ring && s_jump_entries && s_jump_entry_count > 0) {
            for (int j = 0; j < s_jump_entry_count; j++) {
                uint16_t *entry_u = (uint16_t *)(s_jump_entries + j * 6);
                int16_t  *entry_s = (int16_t  *)(s_jump_entries + j * 6);
                int branch_lo   = (int)entry_u[0];
                int branch_hi   = (int)entry_u[1];
                int main_target = (int)entry_s[2];
                if (span_idx >= branch_lo && span_idx <= branch_hi) {
                    int remapped;
                    if (new_span >= s_span_count) {
                        remapped = main_target + (branch_hi - branch_lo) + 1;
                        TD5_LOG_I(LOG_TAG, "branch_return_fwd: span=%d new=%d -> main=%d",
                                  span_idx, new_span, remapped);
                    } else {
                        remapped = main_target - 1;
                        TD5_LOG_I(LOG_TAG, "branch_return_bwd: span=%d new=%d -> main=%d",
                                  span_idx, new_span, remapped);
                    }
                    new_span = remapped;
                    *sub_lane = 0;  /* force inner lane to avoid re-branching */
                    break;
                }
            }
        }
    }


    /* Clamp span index to valid range */
    if (new_span < 0) new_span = 0;
    if (new_span >= s_span_count) new_span = s_span_count - 1;

    /* Clamp sub-lane */
    if (*sub_lane < 0) *sub_lane = 0;
    {
        int max_lane = span_lane_count(&s_span_array[new_span]) - 1;
        if (max_lane < 0) max_lane = 0;
        if (*sub_lane > max_lane) *sub_lane = max_lane;
    }

    return new_span;
}

/**
 * Compound-case cross-product helper. Computes
 *   cross = (b.x - a.x)*(pos.z - a.z) - (b.z - a.z)*(pos.x - a.x)
 * using span-origin-relative 24.8 fixed-point coordinates. v_a_idx and
 * v_b_idx are indices into the shared vertex pool; span origin supplies
 * the world-space offset. This mirrors the cross used by the original's
 * compound retest blocks (0x00444920 / 0x00444DAF / 0x0044517F /
 * 0x004453E7), which reconstruct it from psVar2/psVar3/psVar5 word reads.
 */
static int64_t compound_cross(const TD5_StripSpan *sp,
                               int v_a_idx, int v_b_idx,
                               int32_t pos_x, int32_t pos_z)
{
    TD5_StripVertex *va;
    TD5_StripVertex *vb;
    int32_t ox, oz, ax, az, bx, bz;
    int64_t dx, dz, ex, ez;

    va = vertex_at(v_a_idx);
    vb = vertex_at(v_b_idx);
    if (!va || !vb) return 0;
    ox = FP_SCALE(sp->origin_x);
    oz = FP_SCALE(sp->origin_z);
    ax = ox + ((int32_t)FP_SCALE(va->x));
    az = oz + ((int32_t)FP_SCALE(va->z));
    bx = ox + ((int32_t)FP_SCALE(vb->x));
    bz = oz + ((int32_t)FP_SCALE(vb->z));
    dx = (int64_t)(bx - ax);
    dz = (int64_t)(bz - az);
    ex = (int64_t)(pos_x - ax);
    ez = (int64_t)(pos_z - az);
    return dx * ez - dz * ex;
}

/**
 * Secondary forward/back edge retest shared by the single-bit lateral cases
 * 2 (RIGHT) and 8 (LEFT). After the primary lateral step lands the probe on
 * `new_span` at `*sub_lane`, the orig (0x004445f4-0x004449c0 case 2 /
 * 0x00444e10-0x00445031 case 8) re-tests the new span's forward and backward
 * quad edges and nudges the sub-lane by ±1 if the position is past one of
 * them. Both cases use the IDENTICAL test (verified against the orig decomp);
 * only the primary span step (+1 vs -1) differs, so it lives here once.
 *
 * Skipping this retest left laterally-offset wheels one sub-lane short, so on
 * graded road the left and right wheels sampled different ground heights →
 * false roll → camera/chassis wobble (Honolulu 2026-05-27).
 */
static void walker_lateral_secondary_retest(int new_span, int *sub_lane,
                                            int32_t pos_x, int32_t pos_z)
{
    int span_count = td5_track_get_span_count();
    if (new_span < 0 || new_span >= span_count) return;
    TD5_StripSpan *nsp = &s_span_array[new_span];
    int nt = (nsp->span_type >= 0 && nsp->span_type < 12) ? nsp->span_type : 0;
    int lc_new = span_lane_count(nsp);
    int sub = *sub_lane;
    int e40_base = (int)nsp->left_vertex_index  + k_quad_vertex_offsets[nt][0];
    int e41_base = (int)nsp->right_vertex_index + k_quad_vertex_offsets[nt][1];

    /* Edge mask: orig starts 0xF, replaces with first-lane mask when at lane 0,
     * ANDs last-lane mask when at the final lane (0x004445d0-0x004445f3). */
    uint8_t mask = 0x0F;
    if (sub < 1) mask = s_edge_mask_first[nt];
    if (lc_new - 1 <= sub) mask &= s_edge_mask_last[nt];

    /* FWD edge (bit 1): cross of (e41[sub] → e40[sub]) vs pos > 0 → sub -= 1. */
    if ((mask & 0x01) &&
        compound_cross(nsp, e41_base + sub, e40_base + sub, pos_x, pos_z) > 0) {
        *sub_lane = sub - 1;
        return;
    }
    /* BACK edge (bit 4): cross of (e40[sub+1] → e41[sub+1]) vs pos > 0 → sub += 1. */
    if ((mask & 0x04) &&
        compound_cross(nsp, e40_base + 1 + sub, e41_base + 1 + sub, pos_x, pos_z) > 0) {
        *sub_lane = sub + 1;
        return;
    }
    /* else: leave sub_lane unchanged (orig LAB_0044501a). */
}

/* [DA-T2 Fix 5 histogram] Occurrence counters for degenerate boundary-bit
 * patterns hitting the walker's default: case (orig no-ops them — see the
 * default: comment). Indexed by the raw 4-bit pattern; feeds the rate-limited
 * TD5_LOG_W that serves as the D10 occurrence histogram the audit asked for. */
static uint32_t s_degenerate_bits_hits[16];

/**
 * Iterative boundary traversal matching original FUN_004440f0 switch logic.
 * Handles compound crossings (diagonal movement) in a single step.
 * Bitmask: bit0=forward(1), bit1=right(2), bit2=backward(4), bit3=left(8).
 *
 * `single_step`: when nonzero, exit after the FIRST single-bit case (1/2/4/8)
 * fires — matches original 0x004440F0 "one-step-per-call" semantics. Compound
 * cases (3/6/9/0xC) already exit after one step via compound_done. Used by
 * the per-wheel walker (`td5_track_update_probe_position`) to prevent
 * front wheels from over-advancing 2-3 spans per tick on slope onsets,
 * which produced spurious +1792 FP ground-probe deltas at Moscow span 196
 * front-wheel projections (Frida-localized 2026-05-01).
 */
static void update_position_recursive(int16_t *track_state, int32_t pos_x, int32_t pos_z,
                                       int depth, int single_step)
{
    int span_idx = (int)track_state[0];
    int sub_lane = (int)((int8_t *)track_state)[12];
    if (sub_lane < 0) sub_lane = 0;  /* clamp stored -1 (from junction ±1 step) before boundary test */
    int new_span;
    int iter;
    /* Compound-case atomic flag. The original's UpdateActorTrackPosition
     * returns after one step — each case handler is terminal. Single-bit
     * cases (1/2/4/8) in the port iterate for multi-span moves, but the
     * compound cases (3/6/9/0xC) now resolve their own retest internally,
     * so they must exit after one step to match the original and to avoid
     * re-entering the same REJECT branch on an unchanged (span, sub_lane)
     * → TRACK_MAX_RECURSION → brute-force fallback that mis-places the
     * actor far from its true span (breaks wall_contact dispatch). */
    int compound_done = 0;

    /* Save state snapshot so we can roll back on non-convergence.
     * If the boundary walk doesn't converge in TRACK_MAX_RECURSION steps,
     * the state would be left pointing at a completely wrong span, which
     * corrupts ground-snap height probes and wall collision checks. */
    int16_t saved_state[8];
    memcpy(saved_state, track_state, 16);

    /* [DA-T2 audit 2026-05-22 — ALL 5 FIXES APPLIED]
     * Deep audit of orig 0x004440F0 vs port found 5 cascade-relevant divergences
     * (re/analysis/wave4_deep_audits/da_t2_update_actor_track_pos.md), candidate
     * fixes for the residual ~210u slot 0 bias and the Edinburgh 6-racer cascade
     * pattern documented in pool13. Status:
     *   Fix 1 (D2, case 1=FWD 3-way decision)        — applied 2026-05-27, case 1
     *   Fix 2 (D3, case 4=BACK 3-way decision)       — applied 2026-05-27, case 4
     *   Fix 3 (D8, case 2=RIGHT post-step retests)   — applied 2026-05-27, case 2
     *   Fix 4 (D9, case 8=LEFT post-step retests)    — applied 2026-05-27, case 8
     *   Fix 5 (D10, default: bits 5/7/10/11 no-op)   — applied 2026-07-02, default:
     *     (per orig switch table 0x00445420 → 0x00445411; carries the occurrence
     *     histogram the audit required before applying) */
    for (iter = 0; iter < TRACK_MAX_RECURSION; iter++) {
        uint8_t bits;
        /* [R1018 L] a probe that has left a block-loop mouth span through its open rail is on the
         * span across it: decided by containment, before the edge tests (which cannot name it). */
        if (s_sl_n > 0 && span_idx >= 0 && span_idx < s_span_count && s_sl_of &&
            s_sl_of[span_idx] >= 0) {
            int ns = 0, nsub = 0;
            if (sl_try_cross(span_idx, FP_TRUNC(pos_x), FP_TRUNC(pos_z), &ns, &nsub)) {
                TD5_LOG_I(LOG_TAG, "side link: span %d -> %d lane %d", span_idx, ns, nsub);
                span_idx = ns; sub_lane = nsub;
                track_state[0] = (int16_t)ns;
                ((int8_t *)track_state)[12] = (int8_t)nsub;
                s_sl_jumped = 1;
            }
        }
        /* [R1023 D] same for a median gap: the probe has crossed the paved opening into the partner span */
        if (s_mg_n > 0 && span_idx >= 0 && span_idx < s_span_count && s_mg_of && s_mg_of[span_idx] >= 0) {
            int ns = 0, nsub = 0;
            if (mg_try_cross(span_idx, FP_TRUNC(pos_x), FP_TRUNC(pos_z), &ns, &nsub)) {
                TD5_LOG_I(LOG_TAG, "median gap: span %d -> %d lane %d", span_idx, ns, nsub);
                span_idx = ns; sub_lane = nsub;
                track_state[0] = (int16_t)ns;
                ((int8_t *)track_state)[12] = (int8_t)nsub;
                s_sl_jumped = 1;
            }
        }
        bits = compute_boundary_bits(span_idx, sub_lane, pos_x, pos_z);

        if (bits == 0)
            break; /* Actor is within the current quad */

        switch (bits) {
        case 1: { /* Forward — orig 0x004440F0 is a 3-WAY decision, not an
                   * unconditional advance (DA-T2 Fix 1, applied 2026-05-27).
                   * After the forward-edge crossing the orig retests the
                   * CURRENT span's right/left diagonals (0x0044436d-0x004445ad):
                   *   RIGHT secondary passes → forward step (current behavior)
                   *   else no LEFT cross      → STAY (sub-1, no span change)
                   *   else                    → backward step (left diagonal)
                   * The port previously always advanced forward, so a wheel
                   * grazing the forward edge over-advanced a full span; the
                   * left/right wheels then sampled different ground heights →
                   * false roll wobble (Honolulu, worse under human steering). */
            int prev_type = s_span_array[span_idx].span_type;
            TD5_StripSpan *csp = &s_span_array[span_idx];
            int cur_type = (prev_type >= 0 && prev_type < 12) ? prev_type : 0;
            int ce40 = (int)csp->left_vertex_index  + k_quad_vertex_offsets[cur_type][0];
            int ce41 = (int)csp->right_vertex_index + k_quad_vertex_offsets[cur_type][1];
            uint8_t m = 0x0F;
            if (sub_lane <= 1) m = s_edge_mask_first[cur_type];

            if ((m & 0x02) &&
                compound_cross(csp, ce41 + sub_lane, ce41 + sub_lane - 1, pos_x, pos_z) > 0) {
                /* FORWARD step (orig forward path). */
                new_span = resolve_neighbor(span_idx, &sub_lane, 0x01, pos_x, pos_z);
                span_idx = new_span;
                track_state[0] = (int16_t)new_span;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                sub_lane -= 1;
                if (prev_type == 8) { ((int8_t *)track_state)[12] = (int8_t)sub_lane; return; }
                compound_done = 1;
                break;
            }
            if ((m & 0x08) == 0 ||
                compound_cross(csp, ce40 + sub_lane - 1, ce40 + sub_lane, pos_x, pos_z) <= 0) {
                /* STAY — no span change (orig sub_lane = cVar15 - 1). */
                sub_lane -= 1;
                compound_done = 1;
                break;
            }
            /* BACKWARD step (left diagonal); forward-convention post-adjust (-1). */
            new_span = resolve_neighbor(span_idx, &sub_lane, 0x04, pos_x, pos_z);
            span_idx = new_span;
            track_state[0] = (int16_t)new_span;
            track_state[2]--;
            sub_lane -= 1;
            if (prev_type == 11) { ((int8_t *)track_state)[12] = (int8_t)sub_lane; return; }
            compound_done = 1;
            break;
        }

        case 2: { /* Right (forward + lateral) — advances to span+1 */
            new_span = resolve_neighbor(span_idx, &sub_lane, 0x02, pos_x, pos_z);
            span_idx = new_span;
            track_state[0] = (int16_t)new_span;
            /* Increment span_accumulated to match orig 0x004440F0 case 2:
             * `psVar6[2] = psVar6[2] + 1; ... high_water = max(...)`.
             * The port previously omitted this, so on Moscow's multi-lane
             * road a player drifting forward-right (which fires case 2 each
             * boundary cross) advanced track_state[0] (current span) but
             * NOT track_state[2] (accumulator). track_state[2] feeds the
             * wrap normalizer that produces track_span_normalized, which
             * the P2P checkpoint trigger compares against the threshold.
             * Result: timer extension fired ~50 spans past the visual
             * checkpoint banner. 2026-05-23 audit + user report. */
            track_state[2]++;
            if (track_state[2] > track_state[3])
                track_state[3] = track_state[2];
            /* [DA-T2 Fix 3 — applied 2026-05-27] Secondary FWD/BACK retest on
             * the NEW span, matching orig 0x004445f4-0x004449c0. The port
             * previously skipped this, leaving a laterally-stepped wheel one
             * sub-lane off; on graded sections the left/right wheels then
             * sampled different ground heights, producing a false ~30deg roll
             * that the camera fix exposed as a "wobble" (Honolulu, AI Viper:
             * port roll 4x orig). The retest nudges sub_lane ±1 so the wheel
             * lands in the same sub-lane the orig walks to. */
            walker_lateral_secondary_retest(span_idx, &sub_lane, pos_x, pos_z);
            compound_done = 1;
            break;
        }

        case 3: { /* Forward + Right — single FWD step + post-step retest
                   * [CONFIRMED @ 0x00444920-0x004449BD, pass-4 Ghidra]:
                   * Primary cross on NEW span's lateral edge at new_sub
                   * (e40[new_sub] → e41[new_sub]). Secondary cross on
                   * e41 column at (new_sub-1, new_sub). Three outcomes:
                   *   cross1 <= 0              → advance,   sub = new_sub
                   *   mask & 0x08 == 0
                   *     or cross2 <= 0         → advance,   sub = new_sub - 1
                   *   else                     → REJECT,    sub = OLD - 1, keep OLD span */
            compound_done = 1;
            int old_span = span_idx;
            int old_sub  = sub_lane;
            int stepped_sub = sub_lane;
            int new_span_fwd = resolve_neighbor(span_idx, &stepped_sub, 0x01, pos_x, pos_z);
            TD5_StripSpan *nsp = &s_span_array[new_span_fwd];
            int nt = (nsp->span_type >= 0 && nsp->span_type < 12) ? nsp->span_type : 0;
            int e40_base = (int)nsp->left_vertex_index  + k_quad_vertex_offsets[nt][0];
            int e41_base = (int)nsp->right_vertex_index + k_quad_vertex_offsets[nt][1];
            int64_t cross1 = compound_cross(nsp,
                                            e40_base + stepped_sub,
                                            e41_base + stepped_sub,
                                            pos_x, pos_z);
            if (cross1 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            uint8_t mask = (stepped_sub > 1) ? 0x0F : s_edge_mask_first[nt];
            int64_t cross2 = 0;
            if (mask & 0x08) {
                cross2 = compound_cross(nsp,
                                        e41_base + stepped_sub - 1,
                                        e41_base + stepped_sub,
                                        pos_x, pos_z);
            }
            if ((mask & 0x08) == 0 || cross2 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub - 1;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            /* REJECT */
            span_idx = old_span;
            sub_lane = old_sub - 1;
            track_state[0] = (int16_t)old_span;
            break;
        }

        case 4: { /* Backward — orig 3-WAY decision (DA-T2 Fix 2, applied
                   * 2026-05-27; orig 0x004449c1-0x00444c4b). Symmetric to
                   * case 1 but tests the sub+1/sub+2 diagonals and uses the
                   * backward-convention post-adjust (+1):
                   *   RIGHT secondary passes → forward step, sub+1
                   *   else no LEFT cross      → STAY (sub+1, no span change)
                   *   else                    → backward step (current behavior) */
            int prev_type = s_span_array[span_idx].span_type;
            TD5_StripSpan *csp = &s_span_array[span_idx];
            int cur_type = (prev_type >= 0 && prev_type < 12) ? prev_type : 0;
            int lc = span_lane_count(csp);
            int ce40 = (int)csp->left_vertex_index  + k_quad_vertex_offsets[cur_type][0];
            int ce41 = (int)csp->right_vertex_index + k_quad_vertex_offsets[cur_type][1];
            uint8_t m = 0x0F;
            if (lc - 1 <= sub_lane + 1) m = s_edge_mask_last[cur_type];

            if ((m & 0x02) &&
                compound_cross(csp, ce41 + sub_lane + 2, ce41 + sub_lane + 1, pos_x, pos_z) > 0) {
                /* FORWARD step (right diagonal); backward-convention post-adjust (+1). */
                new_span = resolve_neighbor(span_idx, &sub_lane, 0x01, pos_x, pos_z);
                span_idx = new_span;
                track_state[0] = (int16_t)new_span;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                sub_lane += 1;
                if (prev_type == 8) { ((int8_t *)track_state)[12] = (int8_t)sub_lane; return; }
                compound_done = 1;
                break;
            }
            if ((m & 0x08) == 0 ||
                compound_cross(csp, ce40 + sub_lane + 1, ce40 + sub_lane + 2, pos_x, pos_z) <= 0) {
                /* STAY — no span change (orig sub_lane = cVar15 + 1). */
                sub_lane += 1;
                compound_done = 1;
                break;
            }
            /* BACKWARD step (orig backward path). */
            new_span = resolve_neighbor(span_idx, &sub_lane, 0x04, pos_x, pos_z);
            span_idx = new_span;
            track_state[0] = (int16_t)new_span;
            track_state[2]--;
            sub_lane += 1;
            if (prev_type == 11) { ((int8_t *)track_state)[12] = (int8_t)sub_lane; return; }
            compound_done = 1;
            break;
        }

        case 6: { /* Right + Backward compound bits — ORIGINAL DOES FWD PRIMARY
                   * [CONFIRMED @ 0x00444CB5 INC probe[2], pass-4 Ghidra].
                   * Primary cross on NEW span's lateral edge at (new_sub+1)
                   * (e40[new_sub+1] → e41[new_sub+1]). Secondary cross on
                   * e40 column at (new_sub+1, new_sub+2). Outcomes:
                   *   cross1 <= 0 or mask1 & 0x04 == 0  → advance, sub = new_sub
                   *   mask2 & 0x08 == 0 or cross2 <= 0  → advance, sub = new_sub + 1
                   *   else                              → REJECT,  sub = OLD + 1 */
            compound_done = 1;
            int old_span = span_idx;
            int old_sub  = sub_lane;
            int stepped_sub = sub_lane;
            int new_span_fwd = resolve_neighbor(span_idx, &stepped_sub, 0x01, pos_x, pos_z);
            TD5_StripSpan *nsp = &s_span_array[new_span_fwd];
            int nt = (nsp->span_type >= 0 && nsp->span_type < 12) ? nsp->span_type : 0;
            int lc_new = span_lane_count(nsp);
            int e40_base = (int)nsp->left_vertex_index  + k_quad_vertex_offsets[nt][0];
            int e41_base = (int)nsp->right_vertex_index + k_quad_vertex_offsets[nt][1];
            uint8_t mask1 = (stepped_sub < lc_new - 1) ? 0x0F : s_edge_mask_last[nt];
            if ((mask1 & 0x04) == 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            int64_t cross1 = compound_cross(nsp,
                                            e40_base + stepped_sub + 1,
                                            e41_base + stepped_sub + 1,
                                            pos_x, pos_z);
            if (cross1 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            uint8_t mask2 = ((stepped_sub + 1) < lc_new - 1) ? 0x0F : s_edge_mask_last[nt];
            int64_t cross2 = 0;
            if (mask2 & 0x08) {
                cross2 = compound_cross(nsp,
                                        e40_base + stepped_sub + 1,
                                        e40_base + stepped_sub + 2,
                                        pos_x, pos_z);
            }
            if ((mask2 & 0x08) == 0 || cross2 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub + 1;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            /* REJECT */
            span_idx = old_span;
            sub_lane = old_sub + 1;
            track_state[0] = (int16_t)old_span;
            break;
        }

        case 8: { /* Left (backward + lateral) — advances to span-1 */
            new_span = resolve_neighbor(span_idx, &sub_lane, 0x08, pos_x, pos_z);
            span_idx = new_span;
            track_state[0] = (int16_t)new_span;
            /* Decrement span_accumulated to match orig 0x004440F0 case 8:
             * `psVar6[2] = psVar6[2] + -1`. Symmetric to the case 2 fix
             * above. No high_water update (orig matches). */
            track_state[2]--;
            /* [DA-T2 Fix 4 — applied 2026-05-27] Same secondary FWD/BACK
             * retest as case 2 (orig 0x00444e10-0x00445031). Symmetric LEFT
             * counterpart; closes the left-side half of the Honolulu roll
             * wobble. */
            walker_lateral_secondary_retest(span_idx, &sub_lane, pos_x, pos_z);
            compound_done = 1;
            break;
        }

        case 9: { /* Forward + Left — FWD primary + post-step retest
                   * [CONFIRMED @ 0x00445134-0x004451FB, pass-4 Ghidra]:
                   * Primary cross uses SWAPPED roles vs case 3: psVar2=e40,
                   * psVar3=e41. Secondary cross on e41 column with orientation
                   * (v_a=cur, v_b=prev) → sign opposite case 3's secondary.
                   * Outcomes:
                   *   cross1 <= 0              → advance, sub = new_sub
                   *   mask & 0x02 == 0 or
                   *     cross2 <= 0            → advance, sub = new_sub - 1
                   *   else                     → REJECT,  sub = OLD - 1 */
            compound_done = 1;
            int old_span = span_idx;
            int old_sub  = sub_lane;
            int stepped_sub = sub_lane;
            int new_span_fwd = resolve_neighbor(span_idx, &stepped_sub, 0x01, pos_x, pos_z);
            TD5_StripSpan *nsp = &s_span_array[new_span_fwd];
            int nt = (nsp->span_type >= 0 && nsp->span_type < 12) ? nsp->span_type : 0;
            int e40_base = (int)nsp->left_vertex_index  + k_quad_vertex_offsets[nt][0];
            int e41_base = (int)nsp->right_vertex_index + k_quad_vertex_offsets[nt][1];
            /* case-9 primary cross: v_a=e41 (psVar3), v_b=e40 (psVar2) */
            int64_t cross1 = compound_cross(nsp,
                                            e41_base + stepped_sub,
                                            e40_base + stepped_sub,
                                            pos_x, pos_z);
            if (cross1 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            uint8_t mask = (stepped_sub > 1) ? 0x0F : s_edge_mask_first[nt];
            int64_t cross2 = 0;
            if (mask & 0x02) {
                /* case-9 secondary cross: v_a=cur, v_b=prev (opposite case 3) */
                cross2 = compound_cross(nsp,
                                        e41_base + stepped_sub,
                                        e41_base + stepped_sub - 1,
                                        pos_x, pos_z);
            }
            if ((mask & 0x02) == 0 || cross2 <= 0) {
                span_idx = new_span_fwd;
                sub_lane = stepped_sub - 1;
                track_state[0] = (int16_t)new_span_fwd;
                track_state[2]++;
                if (track_state[2] > track_state[3]) track_state[3] = track_state[2];
                break;
            }
            /* REJECT */
            span_idx = old_span;
            sub_lane = old_sub - 1;
            track_state[0] = (int16_t)old_span;
            break;
        }

        case 12: { /* Backward + Left — BACK primary + post-step retest
                    * [CONFIRMED @ 0x004452A5 DEC probe[2], pass-4 Ghidra].
                    * Primary cross same vertices as case 6, but mask2 tests
                    * bit 0x02 (not 0x08), secondary cross is e41 column at
                    * (new_sub+2, new_sub+1) with v_a=nextnext, v_b=cur — sign
                    * opposite case 6's secondary. Outcomes:
                    *   cross1 <= 0 or mask1 & 0x04 == 0  → advance, sub = new_sub
                    *   mask2 & 0x02 == 0 or cross2 <= 0  → advance, sub = new_sub + 1
                    *   else                              → REJECT,  sub = OLD + 1 */
            compound_done = 1;
            int old_span = span_idx;
            int old_sub  = sub_lane;
            int stepped_sub = sub_lane;
            int new_span_back = resolve_neighbor(span_idx, &stepped_sub, 0x04, pos_x, pos_z);
            TD5_StripSpan *nsp = &s_span_array[new_span_back];
            int nt = (nsp->span_type >= 0 && nsp->span_type < 12) ? nsp->span_type : 0;
            int lc_new = span_lane_count(nsp);
            int e40_base = (int)nsp->left_vertex_index  + k_quad_vertex_offsets[nt][0];
            int e41_base = (int)nsp->right_vertex_index + k_quad_vertex_offsets[nt][1];
            uint8_t mask1 = (stepped_sub < lc_new - 1) ? 0x0F : s_edge_mask_last[nt];
            if ((mask1 & 0x04) == 0) {
                span_idx = new_span_back;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_back;
                track_state[2]--;
                break;
            }
            int64_t cross1 = compound_cross(nsp,
                                            e40_base + stepped_sub + 1,
                                            e41_base + stepped_sub + 1,
                                            pos_x, pos_z);
            if (cross1 <= 0) {
                span_idx = new_span_back;
                sub_lane = stepped_sub;
                track_state[0] = (int16_t)new_span_back;
                track_state[2]--;
                break;
            }
            uint8_t mask2 = ((stepped_sub + 1) < lc_new - 1) ? 0x0F : s_edge_mask_last[nt];
            int64_t cross2 = 0;
            if (mask2 & 0x02) {
                /* case-C secondary cross: v_a=e41[+2], v_b=e41[+1] (opposite case 6) */
                cross2 = compound_cross(nsp,
                                        e41_base + stepped_sub + 2,
                                        e41_base + stepped_sub + 1,
                                        pos_x, pos_z);
            }
            if ((mask2 & 0x02) == 0 || cross2 <= 0) {
                span_idx = new_span_back;
                sub_lane = stepped_sub + 1;
                track_state[0] = (int16_t)new_span_back;
                track_state[2]--;
                break;
            }
            /* REJECT */
            span_idx = old_span;
            sub_lane = old_sub + 1;
            track_state[0] = (int16_t)old_span;
            break;
        }

        default: {
            /* [DA-T2 Fix 5 (D10) — applied 2026-07-02] Degenerate bit patterns
             * (5/7/10/11, and 0/>12 via the JA guard) are RET no-ops in the
             * original: the dispatch at 0x00444337-0x00444345 routes them
             * through the switch table @ 0x00445420 to 0x00445411, a pure
             * epilogue with ZERO memory writes [CONFIRMED by raw disasm
             * 2026-07-02; also audit Section A Stage 3]. The port previously
             * cascade-resolved here (FWD/BACK then lateral — up to two
             * resolve_neighbor steps), warping span ±1 per tick while an
             * actor sat on a degenerate quad. Match the original: change no
             * state and end this walk call; next tick's fresh cross products
             * disambiguate. The post-switch sub-lane writeback below rewrites
             * the unchanged value, so state stays byte-identical to orig. */
            uint32_t hits = ++s_degenerate_bits_hits[bits & 0x0F];
            if (hits <= 8u || (hits & 0x3FFu) == 0u)
                TD5_LOG_W(LOG_TAG, "walker degenerate bits=%u span=%d sub=%d hit#%u (no-op per orig 0x00445411)",
                          (unsigned)bits, span_idx, sub_lane, (unsigned)hits);
            compound_done = 1;
            break;
        }
        }

        /* Write back sub-lane after each transition */
        ((int8_t *)track_state)[12] = (int8_t)sub_lane;

        /* Compound cases 3/6/9/0xC are atomic — matches original's one-
         * step-per-call semantics (function returns after each case path
         * per pass-4 disasm). Exit the loop now. */
        if (compound_done)
            break;

        /* When called from the per-wheel walker, exit after a single step
         * regardless of which case fired. The per-wheel forward projection
         * can carry a wheel across 2-3 span boundaries in one tick when
         * the chassis is at speed; allowing the loop to chase those
         * boundaries lands the wheel on a span 2-3 ahead of where the
         * original would walk to (originals' 0x004440F0 is one-step-per-
         * call). On slope onsets this produced +1792 FP spurious chassis-Y
         * launches at Moscow span 196 front wheels. The chassis walker
         * passes single_step=0 and continues iterating. */
        if (single_step)
            break;
    }

    if (!compound_done && iter >= TRACK_MAX_RECURSION) {
        /* Non-convergence: boundary walk did not settle within
         * TRACK_MAX_RECURSION steps. Restore the saved state and leave the
         * track position unchanged for this tick — matches the original's
         * single-pass-per-call semantics.
         *
         * The previous port-specific brute-force ±32-span nearest-span
         * search (removed 2026-04-28) was warping the chassis_span by up
         * to 32 spans per tick whenever the actor was at a span boundary
         * with multi-bit crossings the recursion couldn't resolve. That
         * warp:
         *   1. Caused the visible "warp forward at the furthest point on
         *      each lane" symptom (Symptom 2 of fix-1777408127-59867).
         *   2. Bumped track_state[3] (high_water) by the warp delta,
         *      which then propagated into UpdateRaceOrder and prevented
         *      the lap-complete gate `track_start-1 <= span <=
         *      track_start+1` from ever latching, killing finish detection
         *      (Symptom 3, cascade).
         *
         * Original 0x004440F0 [CONFIRMED via Ghidra full-body decomp,
         * fix-1777408127-59867] is single-pass with no fallback — if the
         * boundary cross-products don't resolve cleanly, the function
         * simply returns and the next tick retries with the new world_pos.
         *
         * RE basis: original 0x004440F0 has no ±N-span search loop, no
         * span-center distance metric, and no track_state[2]/track_state[3]
         * write-back outside the per-case bodies. */
        TD5_LOG_W(LOG_TAG,
                  "walker_nonconverge: span=%d sub=%d pos=(%d,%d) — keeping prior state",
                  (int)saved_state[0], (int)((int8_t *)saved_state)[12],
                  FP_TRUNC(pos_x), FP_TRUNC(pos_z));
        memcpy(track_state, saved_state, 16);
    }
}

/**
 * UpdateActorTrackPosition (0x4440F0)
 *
 * Updates the actor's track span position using 4-edge cross-product
 * boundary tests. On boundary crossing, transitions to the neighbor span
 * and recursively re-evaluates.
 *
 * [CONFIRMED @ 0x004440F0] L5 promotion sweep audit (2026-05-18).
 *
 * Body is the largest single function in scope at 4908 bytes
 * (0x004440F0..0x0044541C). Pure-compute leaf — no callees. Port logic
 * lives in static `update_position_recursive` @ td5_track.c:2457, called
 * from both `td5_track_update_actor_position` (chassis, single_step=1)
 * and `td5_track_update_probe_position` (per-wheel, single_step=1).
 *
 * SHIPPED FIXES (in master):
 *   - single_step=1 on both chassis + probe variants matches orig's
 *     one-step-per-call semantics [Ghidra-verified 2026-05-12].
 *   - Junction branch decisions cases 1/4/8/11 (commit history).
 *   - SAR usage at 0x00444164/0x0044416A — port uses plain SAR matching
 *     orig (D1 in audit: NO ROUND-TO-ZERO IDIOM — confirmed match).
 *
 * KNOWN DIVERGENCES (re/analysis/pilot_004440F0_audit.md):
 *   D2/D3  CLOSED: cases 1 (FORWARD) and 4 (BACKWARD) now run the orig's
 *          3-way secondary retest (DA-T2 Fixes 1-2, see the walker loop).
 *   D4     `s_loaded_tuning` / `s_jump_entries` fallback (port-only
 *          safety net for out-of-bounds new_span). Orig has no such
 *          net — branches via type-8/9/10/11 dispatch.
 *   D5     TRACK_MAX_RECURSION outer loop + saved-state rollback —
 *          effectively a no-op at runtime (single_step=1 exits after
 *          one iteration). Adds ~32 bytes of dead code on every call.
 *   D6     Camera-probe stub at td5_track.c:4911 doesn't actually walk
 *          (relies on chassis result). Not in pilot critical path.
 *   D7     s_jump_entries heuristic branch-return remap (port-only).
 *          Inert if upstream binds correctly.
 *
 * KNOWN TODO CHAIN OWNERS (cascade dependency):
 *   - todo_jarash_spawn_span_19_vs_92_2026-05-17.md (track-walker)
 *   - chassis-snap chain ownership (downstream consumer)
 *
 * Audit reference: re/analysis/pilot_004440F0_audit.md (pool10, 2026-05-14).
 * Effective level: L4 (byte-faithful overall; D4-D7 are port-only
 * safety nets and stubs).
 */
void td5_track_update_actor_position(TD5_Actor *actor)
{
    int16_t *track_state;
    int32_t pos_x, pos_z;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) { td5_roam_actor_locate(actor); return; }

    if (!actor || !s_span_array || s_span_count == 0)
        return;

    /* Track position state is at actor + 0x80 */
    track_state = (int16_t *)((uint8_t *)actor + 0x80);

    /* World position in 24.8 fixed-point */
    pos_x = TD5_ACTOR_AT(actor)->world_pos.x; /* world_pos.x */
    pos_z = TD5_ACTOR_AT(actor)->world_pos.z; /* world_pos.z */

    /* Chassis walker: single-pass per call (single_step=1) — matches original
     * 0x004440F0 which has NO outer loop, every case returns immediately.
     * [Ghidra-verified 2026-05-12]. Earlier port used multi-pass iteration
     * (single_step=0) which over-advanced 3 spans/call at Edinburgh span
     * 259-260, producing bimodal contact_y → +51k vy y-snap launch chain
     * that cascaded into the AI tumbling for the rest of the lap. Single-
     * pass restores faithful behavior; under the original spec the chassis
     * walker incurs at most a 1-tick lag after V2V push / spawn jumps,
     * which the next-tick call resolves. */
    /* [BRANCH COMMIT 2026-08-25] Anti-flicker guard for parallel branch
     * corridors. A branch corridor runs BESIDE the main road it forked from, so
     * in the overlap region the chassis reference point can sit inside both
     * roads' quads and the walker re-locates across the ring boundary
     * (branch span_index >= ring <-> main span_index < ring) frame to frame.
     * Each flip swaps the collision rails between the two laterally-offset
     * roads, so the car is shoved by the wall of whichever road it is NOT on --
     * the "invisible walls at the merge". A branch<->main transition is only
     * LEGITIMATE through a junction span (type 8 fork / 9,10 sentinels / 11
     * rejoin); a crossing that starts on a plain interior span (type 1) is the
     * spurious spatial flip, so keep the car on the road it was committed to.
     * Inert on every non-forked track (s_span_count == ring). */
    {
        int16_t saved[8];
        int ring = g_td5.track_span_ring_length;
        int old_span = (int)track_state[0];
        memcpy(saved, track_state, 16);
        s_sl_jumped = 0;
        update_position_recursive(track_state, pos_x, pos_z, 0, /*single_step=*/1);
        if (ring > 0 && s_span_count > ring && !s_sl_jumped &&   /* [R1018 L] a side-link crossing is legitimate */
            old_span >= 0 && old_span < s_span_count) {
            int new_span = (int)track_state[0];
            if (((old_span >= ring) != (new_span >= ring))) {
                int ot = s_span_array[old_span].span_type;
                if (ot != 8 && ot != 9 && ot != 10 && ot != 11)
                    memcpy(track_state, saved, 16);   /* revert the spurious flip */
            }
        }
        /* [R1016 K] A step into, along or out of a VARIABLE-LENGTH corridor covers a
         * different number of main-road spans than the walker's +-1: restore the
         * accumulator (and the high water the race order sorts by) to the main-road
         * index the car really has covered, so position, lap and finish stay right. */
        if (s_cmap_n > 0 && old_span >= 0 && old_span < s_span_count &&
            (int)track_state[0] != old_span) {
            const int d = corr_progress_delta(old_span, (int)track_state[0]);
            if (d != INT_MIN) {
                const int acc = (int)saved[2] + d;
                if ((int)track_state[2] != acc) {
                    track_state[2] = (int16_t)acc;
                    track_state[3] = (acc > (int)saved[3]) ? (int16_t)acc : saved[3];
                }
            }
        }
    }

#ifndef TD5RE_RELEASE
    {   /* [ROUND 1019 V] DEV: TD5RE_WALKER_AUDIT=1 -- is the chassis point inside the span the walker says it is on?
         * Counts, per span class (0 main ring, 1 LEFT corridor, 2 RIGHT corridor, 3 block-loop corridor), the ticks a racer
         * spent there, the ticks its chassis point was NOT inside any lane quad of its span (the walker is lost: the "centred in
         * a main lane while physically in the gore" defect of docs/plans/AUTOTRACK_BRANCH_REWORK.md) and the ticks where the
         * lane the point is in differs from the walker's sub_lane by more than one. Summary lines go to race.log. */
        static int s_aud = -1;
        static int8_t *s_cls = NULL;
        static int s_cls_n = -1;
        if (s_aud < 0) s_aud = td5_env_flag_off("TD5RE_WALKER_AUDIT");
        if (s_aud && s_cls_n != s_span_count) {
            int q, j;
            free(s_cls);
            s_cls = (int8_t *)calloc((size_t)(s_span_count > 0 ? s_span_count : 1), 1);
            s_cls_n = s_span_count;
            for (q = 0; s_cls && q < g_td5.track_span_ring_length && q < s_span_count; q++)
                if (s_span_array[q].span_type == 8) {
                    const int b = (int)s_span_array[q].link_next;
                    const int c = fork_is_left(q) ? 1 : 2;
                    for (j = b; j >= 0 && j < s_span_count && j < b + 800; j++) {
                        s_cls[j] = (int8_t)c;
                        if (s_span_array[j].span_type == 10) break;
                    }
                }
            for (q = 0; s_cls && q < s_span_count; q++)
                if (td5_track_loop_of_corridor(q) >= 0) s_cls[q] = 3;
        }
        if (s_aud && s_cls && actor->slot_index >= 0 && actor->slot_index < 6) {
            static unsigned n[4], lost[4], lane_off[4], tick;
            const int sp_i = (int)track_state[0];
            const int sub = (int)((int8_t *)track_state)[12];
            if (sp_i >= 0 && sp_i < s_span_count) {
                const int cls = s_cls[sp_i];
                const int32_t px = FP_TRUNC(pos_x), pz = FP_TRUNC(pos_z);
                const int ln = sl_lane_at(sp_i, px, pz, 0);
                n[cls]++;
                if (ln < 0) {
                    lost[cls]++;
                    if (lost[cls] <= 6u)
                        TD5_LOG_I(LOG_TAG, "[WALKAUD] slot=%d span=%d cls=%d sub=%d lanes=%d p=(%d,%d): chassis point is NOT inside the span",
                                  (int)actor->slot_index, sp_i, cls, sub, span_lane_count(&s_span_array[sp_i]), px, pz);
                } else if (ln - sub > 1 || sub - ln > 1) {
                    lane_off[cls]++;
                    if (lane_off[cls] <= 6u)
                        TD5_LOG_I(LOG_TAG, "[WALKAUD] slot=%d span=%d cls=%d walker sub=%d but the point is in lane %d (lanes=%d)",
                                  (int)actor->slot_index, sp_i, cls, sub, ln, span_lane_count(&s_span_array[sp_i]));
                }
                if ((++tick % 3000u) == 0u)
                    TD5_LOG_I(LOG_TAG, "[WALKAUD] ticks main=%u/lost %u/lane %u, leftcorr=%u/%u/%u, rightcorr=%u/%u/%u, loop=%u/%u/%u",
                              n[0], lost[0], lane_off[0], n[1], lost[1], lane_off[1], n[2], lost[2], lane_off[2], n[3], lost[3], lane_off[3]);
            }
        }
    }
#endif

    if ((uintptr_t)actor == (uintptr_t)0x004AB108u) {
        s_actor_position_log_counter++;
        if ((s_actor_position_log_counter % 60u) == 0u) {
            float normalized = (s_span_count > 0)
                ? ((float)track_state[1] / (float)s_span_count)
                : 0.0f;
            TD5_LOG_D(LOG_TAG, "Actor0 track pos: span=%d normalized=%.3f",
                      (int)track_state[1], normalized);
        }
    }
}

/**
 * UpdateProbeTrackPosition -- per-probe variant of UpdateActorTrackPosition
 *
 * The original FUN_004440F0 is called per wheel probe from
 * RefreshVehicleWheelContactFrames (0x403720) with each probe's own
 * track state and world position. This gives each probe its own
 * span index for accurate wall edge testing.
 */
void td5_track_update_probe_position(TD5_TrackProbeState *probe,
                                     int32_t world_x, int32_t world_z)
{
    if (td5_roam_active()) return;   /* [GEO FREE ROAM F2-B] no walker in roam (span fields stay -1) */
    if (!probe || !s_span_array || s_span_count == 0)
        return;

    /* TD5_TrackProbeState layout matches the int16_t[8] layout expected
     * by update_position_recursive: [0]=span_index, [1]=normalized,
     * [2]=accumulated, [3]=high_water, ... [6]=sub_lane_index (byte 12)
     *
     * single_step=1: match original 0x004440F0's per-wheel one-step-per-call
     * semantics. Without this, the port's wheel walker can advance 2-3 spans
     * per tick when the wheel's forward projection (~474 world units ahead of
     * chassis) crosses multiple span boundaries, causing the wheel to read
     * ground from a span ahead of where the original would. On slope onsets
     * this produces +1792 FP spurious chassis-Y launches. Frida-localized at
     * Moscow span 196 front wheels (2026-05-01). */
    update_position_recursive((int16_t *)probe, world_x, world_z, 0, /*single_step=*/1);
}

/* Write per-probe contact_vertex_A/B from probe state. Mirrors the prefix
 * of ComputeActorTrackContactNormal[Extended] at 0x00445450 / 0x004457E0:
 *
 *   iVar9  = probe->span_index * 0x18                       ; strip-record stride
 *   uVar6  = *(byte *)(iVar9 + g_trackStripRecords)         ; span_type
 *   iVar5  = strip[span].left_vertex_index
 *          + (char)param_1[6]                                ; sub_lane_index
 *          + (char)g_trackContactNormalYLut[type * 2]                    ; left_off LUT
 *   param_1[4] = (short)iVar5
 *   iVar7  = strip[span].right_vertex_index
 *          + (char)param_1[6]
 *          + (char)DAT_00474e41[type * 2]                    ; right_off LUT
 *   param_1[5] = (short)iVar7
 *
 * The walker (UpdateActorTrackPosition) updates span_index + sub_lane;
 * this helper writes contact_vertex_A/B that the downstream pose code
 * (and whole-state diff) reads at probe + 0x08 / + 0x0A. The port's
 * k_quad_vertex_offsets[][0] = g_trackContactNormalYLut, [][1] = DAT_00474e41.
 *
 * Whole-state diff 2026-05-15: port had contact_vertex_A/B = 0 (memset)
 * while original had 770/779 on tick 1. */
void td5_track_compute_probe_contact_vertices(TD5_TrackProbeState *probe)
{
    if (!probe || !s_span_array)
        return;

    int span_idx = (int)probe->span_index;
    if (span_idx < 0 || span_idx >= s_span_count)
        return;

    const TD5_StripSpan *sp = &s_span_array[span_idx];
    int type = sp->span_type;
    int left_off = 0, right_off = 0;
    if (type >= 0 && type < 12) {
        left_off  = (int)k_quad_vertex_offsets[type][0];
        right_off = (int)k_quad_vertex_offsets[type][1];
    }
    int sub_lane = (int)probe->sub_lane_index;
    probe->contact_vertex_A = (int16_t)((int)sp->left_vertex_index  + sub_lane + left_off);
    probe->contact_vertex_B = (int16_t)((int)sp->right_vertex_index + sub_lane + right_off);
}

/* ========================================================================
 * Barycentric Contact Resolution (0x4456D0 / 0x445A70)
 * [CONFIRMED @ 0x004456D0 + 0x00445A70] L5 promotion sweep audit (2026-05-18).
 *   Both orig variants port-collapsed into triangle_height (below) with
 *   the unit-normalized recipe from 0x00445A70 used for both call sites.
 *   Algebraically identical to orig 0x004456D0 (cross>>4 / ny>>4 ratio
 *   self-normalizes, equivalent to cross/ny up to LSB rounding).
 *
 * [ARCH-DIVERGENCE @ 0x004456D0] Orig variant at 0x004456D0 uses raw
 *   cross-products with >>4 quantization and no FPU renormalization;
 *   port uses 0x00445A70's recipe (>>12 + FPU sqrt + trunc to unit
 *   length 4096) for both call sites. Math is byte-equivalent on the
 *   plane-equation ratio; rounding differs by at most 1 LSB on the
 *   final fixed-point height. Audit propagated from physics audit
 *   Phase 3 (commit d15bcd8 ComputeActorTrackContactNormal).
 *
 * Given a span, sub-lane, and world XZ position, determines which triangle
 * half the point falls in (diagonal split of quad) and computes the ground
 * height using barycentric interpolation via plane equation.
 * ======================================================================== */

/**
 * Diagonal cross-product test. All three branches of
 * ComputeActorTrackContactNormalExtended @ 0x004457E0 (left-edge,
 * right-edge, and interior) share the SAME cross formula — verified at
 * the disasm level: the left-edge path at 0x004458b3..0x004458f4 falls
 * through into the shared tail at 0x00445970 which computes the cross
 * identically to the interior path at 0x004459d2..0x004459e2.
 *
 *   cross = (v[ri+1].x - v[li].x) * (local_z - v[li].z)
 *         - (v[ri+1].z - v[li].z) * (local_x - v[li].x)
 *
 * Branch rule (also shared, verified at both 0x00445983 and 0x004459e6
 * via JLE): `cross > 0` → triangle `(li, ri+1, li+1)`;
 * `cross <= 0` → triangle `(li, ri, ri+1)`.
 * [CONFIRMED @ 0x00445970..0x00445975, 0x004459d2..0x004459e6]
 */
int64_t td5_track_diagonal_cross_v(const TD5_StripVertex *vt, int vl0_idx, int vr1_idx,
                                   int32_t local_x, int32_t local_z)
{
    const TD5_StripVertex *vli  = &vt[vl0_idx];
    const TD5_StripVertex *vri1 = &vt[vr1_idx];
    int32_t dx = (int32_t)vri1->x - (int32_t)vli->x;
    int32_t dz = (int32_t)vri1->z - (int32_t)vli->z;
    return (int64_t)dx * (int64_t)(local_z - (int32_t)vli->z)
         - (int64_t)dz * (int64_t)(local_x - (int32_t)vli->x);
}

/**
 * Compute barycentric height from a triangle defined by 3 vertices.
 * Port of ComputeTrackTriangleBarycentricsWithNormal @ 0x00445A70.
 *
 * Faithful sequence (verified 2026-05-01 against live Ghidra decomp):
 *   1. e1 = vb - va, e2 = vc - va — int32 (sign-extended int16 vertices)
 *   2. cross = (e1y*e2z - e1z*e2y, e1z*e2x - e1x*e2z, e1x*e2y - e1y*e2x)
 *      — int32 multiply (matches CrossProduct3i @ 0x0042EA70)
 *   3. n[i] = cross[i] >> 12 — int32, sign-preserving
 *      [CONFIRMED @ 0x00445B16-0x00445B2C: SAR ECX/EDI/EDX, 0xc]
 *   4. ConvertFloatVec3ToShortAnglesB (0x0042CD40) — renormalize via FPU:
 *        len  = sqrt(nx² + ny² + nz²)
 *        un[i] = (int16) trunc(n[i] * 4096.0 / len)
 *      [CONFIRMED @ 0x0042CD40-0x0042CDA8: FILD/FDIVR/FMUL/__ftol-truncate]
 *      [CONFIRMED @ 0x00467374 = 0x45800000 = 4096.0f, dumped 2026-05-01]
 *   5. if (un[1] == 0) un[1] = 1 — only the exact-zero case
 *      [CONFIRMED @ 0x00445B3F-0x00445B4C, on the int16 unit-Y after step 4]
 *   6. height = ((va.z - local_z) * un[2] + (va.x - local_x) * un[0]) / un[1]
 *             + va.y, then << 8
 *      [CONFIRMED @ 0x00445B52-0x00445B89: int32 IMULs, signed CDQ;IDIV]
 *
 * The previous port used `cross >> 4` raw + `±256` saturation as the divisor,
 * which produced a different quantization of the plane slope at slope-onset
 * spans. Frida-localized 2026-05-01 at Moscow span 196 front-wheel +1792 FP
 * spurious chassis-Y rise (see tools/frida_csv/fix-1777656380-129050).
 *
 * Note: K=4096 is the conventional TD5 12-bit-fixed-point grain (matches
 * angle full-circle = 0x1000). Dumped 2026-05-01: bytes at 0x00467374 are
 * 00 00 80 45 = 0x45800000 = IEEE-754 4096.0f. [CONFIRMED]
 *
 * Returns height in 24.8 fixed-point.
 */
/* Set when the most recent probe_span_lane_height() call capped an upward
 * out-of-quad extrapolation (fast-tilt launch fix). The per-wheel contact
 * refresh reads it via td5_track_last_contact_was_capped() right after its
 * compute_contact_height_bestlane() call to force that wheel airborne — a wheel
 * cannot be "grounded" on a fictional plane extrapolated above its span. */
static int s_last_contact_capped = 0;

int td5_track_last_contact_was_capped(void)
{
    if (td5_roam_active()) return td5_roam_last_capped();   /* [GEO FREE ROAM F2-B] */
    return s_last_contact_capped;
}

/* [roam F1-T6a] Pure core: vertex table is a parameter and the cap bit comes back
 * through out_capped (the strip wrapper below folds it into s_last_contact_capped).
 * Integer math + operation order unchanged from the pre-refactor triangle_height. */
int32_t td5_track_tri_height_v(const TD5_StripVertex *vt,
                               int va_idx, int vb_idx, int vc_idx,
                               int32_t origin_x, int32_t origin_y, int32_t origin_z,
                               int32_t pos_x, int32_t pos_z,
                               int16_t *out_normal, int *out_capped)
{
    const TD5_StripVertex *va, *vb, *vc;
    int32_t e1x, e1y, e1z, e2x, e2y, e2z;
    int32_t nx, ny, nz;
    int16_t unx, uny, unz;
    int32_t dx, dz;
    int32_t height;
    double len;

    va = &vt[va_idx];
    vb = &vt[vb_idx];
    vc = &vt[vc_idx];

    e1x = (int32_t)vb->x - (int32_t)va->x;
    e1y = (int32_t)vb->y - (int32_t)va->y;
    e1z = (int32_t)vb->z - (int32_t)va->z;

    e2x = (int32_t)vc->x - (int32_t)va->x;
    e2y = (int32_t)vc->y - (int32_t)va->y;
    e2z = (int32_t)vc->z - (int32_t)va->z;

    /* int32 cross then >>12 — matches 0x00445B16-0x00445B2C SAR sequence. */
    nx = (e1y * e2z - e1z * e2y) >> 12;
    ny = (e1z * e2x - e1x * e2z) >> 12;
    nz = (e1x * e2y - e1y * e2x) >> 12;

    /* FPU unit-renormalize to length 4096, truncate-toward-zero to int16. */
    len = sqrt((double)nx * (double)nx
             + (double)ny * (double)ny
             + (double)nz * (double)nz);
    if (len > 0.0) {
        unx = (int16_t)(int32_t)((double)nx * 4096.0 / len);
        uny = (int16_t)(int32_t)((double)ny * 4096.0 / len);
        unz = (int16_t)(int32_t)((double)nz * 4096.0 / len);
    } else {
        unx = 0; uny = 0; unz = 0;
    }

    /* Post-conversion exact-zero guard on the int16 unit-Y. */
    if (uny == 0) uny = 1;

    /* dx/dz are local coords relative to (origin + va). Algebra:
     *   port:  va.y - (dx*unx + dz*unz)/uny
     *   orig:  va.y + ((va.x-local_x)*unx + (va.z-local_z)*unz)/uny
     * with local_x = (pos_x>>8) - origin_x → identical via sign distribution. */
    dx = (FP_TRUNC(pos_x)) - origin_x - (int32_t)va->x;
    dz = (FP_TRUNC(pos_z)) - origin_z - (int32_t)va->z;

    height = (int32_t)va->y
           - ((dx * (int32_t)unx + dz * (int32_t)unz) / (int32_t)uny);

    /* [FIX 2026-05-28 — fast-tilt out-of-bounds UPWARD launch ROOT] Clamp the
     * plane height to NO MORE than this triangle's own top vertex (+ margin).
     *
     * This is a plane equation: height = va.y - (dx*unx + dz*unz)/uny. For a
     * point INSIDE the triangle it is a convex blend of the 3 vertex Ys, so it
     * is already <= vmax and this is a NO-OP (in-quad contact + slope attitude
     * stay byte-identical). But when a fast, tilted car leaves the track its
     * wheel XZ lands far OUTSIDE its (mis-assigned) span quad and the plane is
     * EXTRAPOLATED. An extrapolation far ABOVE the triangle (runtime capture:
     * ground_y ~4.7M on a span whose terrain top is ~3000) reads downstream as
     * "ground just above the wheel" -> force stays small -> all wheels report
     * grounded -> the chassis Y-snap ratchets the car upward a few thousand fp
     * per tick (no single jump big enough for a per-tick guard to catch) ->
     * unbounded UPWARD runaway (world_pos.y -> millions; user-reported "Y keeps
     * going up out of bounds"). Capping the height at the local triangle top
     * makes a high-flying off-quad wheel read its true (far-below) ground ->
     * force huge -> airborne (mask 0x0F) -> no snap -> the car falls under
     * gravity, matching the original off-track behavior.
     *
     * Only the UPPER bound is clamped. The lower bound is intentionally left
     * open: spawn relies on a legitimate DOWNWARD extrapolation (Edinburgh
     * start ground ~99840fp sits ~2384 units BELOW its steep span's vertices),
     * and a downward off-track read correctly makes wheels airborne anyway.
     * Margin = triangle Y-span + 1024 units so genuine near-edge walker lag
     * (a wheel a lane past the uphill edge) is untouched. */
    {
        int32_t vy_a = (int32_t)va->y, vy_b = (int32_t)vb->y, vy_c = (int32_t)vc->y;
        int32_t vmax = vy_a, vmin = vy_a;
        if (vy_b > vmax) vmax = vy_b;
        if (vy_c > vmax) vmax = vy_c;
        if (vy_b < vmin) vmin = vy_b;
        if (vy_c < vmin) vmin = vy_c;
        int32_t hi = vmax + (vmax - vmin) + 1024;
        if (height > hi) {
            height = hi;
            if (out_capped) *out_capped = 1;   /* signal consumer: force this wheel airborne */
        }
    }

    /* Same int16 unit normal as the divisor — original re-reads from param_5. */
    if (out_normal) {
        out_normal[0] = unx;
        out_normal[1] = uny;
        out_normal[2] = unz;
    }

    TD5_TRACE_CALL_RET("triangle_bary", height,
                       (int32_t)(int16_t)va_idx,
                       (int32_t)(int16_t)vb_idx,
                       (int32_t)(int16_t)vc_idx);

    return FP_SCALE((origin_y + height));
}

/**
 * InterpolateTrackSegmentNormal — byte-faithful port of 0x00445E30.
 *
 * The inner helper called by ComputeActorHeadingFromTrackSegment @ 0x00445B90
 * after that dispatcher picks 3 vertex indices (va, vb, vc) for the actor's
 * span/sub_lane/type triple. Computes the unit normal of the triangle and
 * stores it as int16[3] at the actor's heading_normal slot (caller-side
 * pointer to actor+0x290), with a post-conversion `if (uny == 0) uny = 1`
 * sentinel that is the entire reason ApplyMissingWheelVelocityCorrection ever
 * fires in the original (the port previously wrote uny = 0 unconditionally,
 * neutering the correction).
 *
 * Original disassembly (0x00445E30..0x00445F09, 67 instructions):
 *
 *   00445e30  SUB    ESP, 0x24
 *   00445e33  MOVSX  EAX, word ptr [ESP + 0x28]      ; param_2 = vb_idx
 *   00445e38  MOV    EDX, [0x004c3d98]               ; g_trackVertexPool
 *   00445e3e  MOVSX  ECX, word ptr [ESP + 0x2c]      ; param_3 = vc_idx
 *   00445e43  PUSH   ESI
 *   00445e44  LEA    ECX, [ECX + ECX*2]              ; ECX = vc_idx * 3
 *   00445e47  LEA    ECX, [EDX + ECX*2]              ; ECX = pool + vc_idx*6
 *   00445e4a  PUSH   EDI
 *   00445e4b  MOVSX  EDI, word ptr [ECX]             ; EDI = vc.x  (note: this is
 *                                                    ;  later "vb" in source listing,
 *                                                    ;  Ghidra renames psVar1 differently)
 *   ...
 *
 * Decompiler view (variables renamed for clarity):
 *
 *   psVar1 = pool + vb_idx * 6         (= short* to vb's int16-triple)
 *   psVar2 = pool + va_idx * 6         (= short* to va)
 *   local_c = va.x - vb.x              (= -e1.x where e1 = vb - va)
 *   local_8 = va.y - vb.y              (= -e1.y)
 *   local_4 = va.z - vb.z              (= -e1.z)
 *   iVar3   = pool + vc_idx * 6        (= short* to vc)
 *   local_18 = va.x - vc.x             (= -e2.x)
 *   local_14 = va.y - vc.y             (= -e2.y)
 *   local_10 = va.z - vc.z             (= -e2.z)
 *   CrossProduct3i(&local_c, &local_18, &local_24)  ; n = (-e1) x (-e2) = e1 x e2
 *   local_1c = local_1c >> 0xc                       ; SAR each component
 *   local_24 = local_24 >> 0xc                       ; (n.x, n.y, n.z) >>= 12
 *   local_20 = local_20 >> 0xc
 *   ConvertFloatVec3ToShortAnglesB(&local_24, param_4)
 *      ; FILD int32 -> float, len_sq = x*x + y*y + z*z,
 *      ; inv_norm = 4096.0f / sqrt(len_sq),
 *      ; for each: FMUL inv_norm, __ftol (truncate-to-int32), store low int16.
 *   if (param_4[1] == 0) param_4[1] = 1
 *   return
 *
 * Key fidelity points:
 *
 *   - CrossProduct3i sign: orig uses (va - vb) and (va - vc) (negated edges).
 *     `(-e1) x (-e2) = e1 x e2`, so the cross-product RESULT is byte-identical
 *     to `(vb - va) x (vc - va)`. The port may use either pair; for minimum
 *     surprise vs the listing this port mirrors the orig's negated-edge form.
 *
 *   - SAR by 12 on signed int32: arithmetic right-shift preserves sign on x86.
 *     C's `>>` on signed int is implementation-defined but mingw/gcc lowers it
 *     to SAR for signed types, matching the listing exactly.
 *
 *   - 4096.0f constant: dumped from 0x00467374 = 0x45800000 (IEEE-754 4096.0f).
 *     The FPU loads single-precision, but x87 widens to extended (80-bit) for
 *     the FMUL/FDIVR; the final __ftol-truncate to int32 lands the same value
 *     as `(int32_t)(double)((double)n * 4096.0 / sqrt(len_sq))` on any modern
 *     x86 with default rounding. The port uses double-precision math, which
 *     preserves at least as many bits as the original x87 extended path
 *     before truncation; truncation-toward-zero is identical to `(int16_t)
 *     (int32_t)` cast in C.
 *
 *   - `__ftol` semantics: x86 MSVC runtime helper. Truncates toward zero
 *     regardless of FPU CW rounding mode (the wrapper sets CW to RC=11 and
 *     restores it). Matches C's `(int32_t)(double_value)` cast on x86.
 *
 *   - Exact-zero guard on out_normal[1] applies ONLY to the int16 unit-y
 *     AFTER the truncation, NOT the float intermediate. This means slopes
 *     where the y component truncates to 0 (e.g. very steep) get +1 fp12
 *     instead of 0 -- crucial for the divide-by-uny in
 *     ApplyMissingWheelVelocityCorrection's heading_normal[1] divisor.
 *     [CONFIRMED @ 0x00445EF7-0x00445F02: CMP word ptr [ESI+0x2],0x0 / JNZ /
 *      MOV word ptr [ESI+0x2],0x1]
 *
 *   - The orig writes ONLY through param_4 (the LEA [esi+0x290] passed by
 *     the outer dispatcher). No actor pointer is dereferenced in this inner.
 *
 * This function is intentionally NOT wired up here -- the outer dispatcher
 * (ComputeActorHeadingFromTrackSegment @ 0x00445B90) lands in a sibling
 * worktree (precise-00445B90) and is the one that picks (va, vb, vc) and
 * calls this helper. Until that wires, the helper is unreferenced. We keep
 * the prototype in td5_track.h so the sibling worktree can pick it up
 * without a re-port. */
/* [GEO FREE ROAM F2-B] Strip wrapper over the pure core below (vertex table as a
 * parameter, like td5_track_tri_height_v): the roam contact provider evaluates the
 * heading normal of a ROAMTILE triangle with the same integer + FPU sequence. */
void td5_track_interpolate_segment_normal(int16_t va_idx, int16_t vb_idx,
                                           int16_t vc_idx, int16_t *out_normal)
{
    if (!out_normal || !s_vertex_table)
        return;
    td5_track_segment_normal_v(s_vertex_table, va_idx, vb_idx, vc_idx, out_normal);
}

void td5_track_segment_normal_v(const TD5_StripVertex *vt, int va_idx, int vb_idx,
                                int vc_idx, int16_t *out_normal)
{
    const TD5_StripVertex *va, *vb, *vc;
    int32_t e1_neg_x, e1_neg_y, e1_neg_z;   /* local_c/8/4 = va - vb  */
    int32_t e2_neg_x, e2_neg_y, e2_neg_z;   /* local_18/14/10 = va - vc */
    int32_t nx, ny, nz;                      /* local_24/1c/20 */
    double len_sq, inv_norm;
    int16_t unx, uny, unz;

    if (!out_normal || !vt)
        return;

    /* g_trackVertexPool + idx*6 -- vertex_at clamps neither (orig doesn't
     * either; vertex indices come from the dispatcher's vertex-base + offset
     * arithmetic and are pre-validated upstream). */
    va = &vt[va_idx];
    vb = &vt[vb_idx];
    vc = &vt[vc_idx];

    /* MOVSX-then-SUB sequences at 0x00445E51..0x00445EA8.
     * Orig computes negated edges; the cross-product of two negated vectors
     * equals the cross-product of the originals, so this is mathematically
     * identical to (vb-va) x (vc-va). We mirror the listing's signs to keep
     * intermediate values comparable when stepping a Frida hook. */
    e1_neg_x = (int32_t)va->x - (int32_t)vb->x;
    e1_neg_y = (int32_t)va->y - (int32_t)vb->y;
    e1_neg_z = (int32_t)va->z - (int32_t)vb->z;

    e2_neg_x = (int32_t)va->x - (int32_t)vc->x;
    e2_neg_y = (int32_t)va->y - (int32_t)vc->y;
    e2_neg_z = (int32_t)va->z - (int32_t)vc->z;

    /* CALL 0x0042EA70 CrossProduct3i(&e1_neg, &e2_neg, &n)
     *   n.x = e1_neg.y * e2_neg.z - e1_neg.z * e2_neg.y
     *   n.y = e1_neg.z * e2_neg.x - e1_neg.x * e2_neg.z
     *   n.z = e1_neg.x * e2_neg.y - e1_neg.y * e2_neg.x
     * [CONFIRMED @ 0x0042EA70-0x0042EAB4 listing.] */
    nx = e1_neg_y * e2_neg_z - e1_neg_z * e2_neg_y;
    ny = e1_neg_z * e2_neg_x - e1_neg_x * e2_neg_z;
    nz = e1_neg_x * e2_neg_y - e1_neg_y * e2_neg_x;

    /* SAR EAX/EDX/ECX, 0xc at 0x00445ED2/0x00445EDD/0x00445EE0.
     * Signed int32 -> int32 arithmetic shift, preserves sign. */
    nx >>= 12;
    ny >>= 12;
    nz >>= 12;

    /* CALL 0x0042CD40 ConvertFloatVec3ToShortAnglesB(&n, out_normal):
     *   len_sq = n.x^2 + n.y^2 + n.z^2  (all int32 -> float promoted)
     *   inv_norm = 4096.0f / sqrt(len_sq)
     *   out[0] = (int16) __ftol(n.x * inv_norm)
     *   out[1] = (int16) __ftol(n.y * inv_norm)
     *   out[2] = (int16) __ftol(n.z * inv_norm)
     * [CONFIRMED @ 0x0042CD40-0x0042CDA8 listing + 0x00467374 = 4096.0f.]
     *
     * If len_sq == 0 (degenerate triangle: collinear or all-zero), the orig
     * computes 1/sqrt(0) which raises FPE_FLTDIV; on the FPU this yields
     * +Inf for the inv_norm and __ftol of (Inf * 0/n) is implementation-
     * dependent. In practice the LEFT/RIGHT triangle dispatch never lets
     * three collinear vertices reach this helper. The port adds a guard
     * just to keep the divide finite -- the post-zero-guard then bumps uny
     * to 1 and the caller continues. */
    len_sq = (double)nx * (double)nx
           + (double)ny * (double)ny
           + (double)nz * (double)nz;
    if (len_sq > 0.0) {
        inv_norm = 4096.0 / sqrt(len_sq);
        unx = (int16_t)(int32_t)((double)nx * inv_norm);
        uny = (int16_t)(int32_t)((double)ny * inv_norm);
        unz = (int16_t)(int32_t)((double)nz * inv_norm);
    } else {
        /* PORT-ONLY GUARD: original 0x0042CD6E FSQRT on zero yields +0 ->
         * 0x0042CD70 FDIVR 4096.0f / 0.0 -> +Inf -> __ftol(+Inf * 0) which is
         * UB on x86. The dispatcher upstream never legitimately produces a
         * collinear triple for a real span/lane, so this is unreachable in
         * the original; we set zeros and let the uny=1 guard below handle
         * the divisor case. */
        unx = 0;
        uny = 0;
        unz = 0;
    }

    /* CMP word ptr [ESI+0x2],0x0 / JNZ +6 / MOV word ptr [ESI+0x2],0x1
     * Exact-zero sentinel on the int16 unit-Y. This is the root-cause fix
     * for ApplyMissingWheelVelocityCorrection: the divisor (heading_normal.y)
     * must be non-zero so the correction can fire. The orig guarantees this
     * with the +1 fp12 bump; the port previously hard-coded uny=0 elsewhere,
     * making every divide degenerate. [CONFIRMED @ 0x00445EF7-0x00445F02] */
    if (uny == 0)
        uny = 1;

    out_normal[0] = unx;
    out_normal[1] = uny;
    out_normal[2] = unz;
}

/**
 * Literal port of ComputeActorTrackContactNormalExtended @ 0x004457E0.
 *
 * Three-way dispatch on sub_lane position within the span's lane range:
 *   sub_lane == 0               -> LEFT EDGE
 *   sub_lane == lane_count - 1  -> RIGHT EDGE
 *   otherwise                   -> INTERIOR
 *
 * Within each branch, per-type rules select which 3 quad vertices form
 * the triangle passed to ComputeTrackTriangleBarycentricsWithNormal.
 * Triangle sets come from verified Ghidra transcription of 0x004457E0.
 *
 * span_type 0 is a no-op at the edges (the original returns without
 * writing *out_y). For the port we return `origin_y << 8` so the caller
 * still gets a sensible-ish value, and we zero out_normal to preserve
 * the "default flat normal" assumption callers rely on.
 * [CONFIRMED @ 0x004457E0]
 */
int32_t td5_track_quad_height_v(const TD5_StripVertex *vt, const TD5_StripSpan *sp,
                                int sub_lane, int32_t world_x, int32_t world_z,
                                int16_t *out_normal, int *out_capped)
{
    int32_t local_x, local_z;
    int vl0, vl1, vr0, vr1;
    int va, vb, vc;
    int max_lane;
    int type;
    int64_t cross;

    if (out_capped) *out_capped = 0;   /* reset per call; the triangle sets it on upward OOB cap */

    if (!sp)
        return 0;

    type = sp->span_type;
    max_lane = span_lane_count(sp) - 1;
    if (max_lane < 0) max_lane = 0;
    if (sub_lane < 0) sub_lane = 0;
    if (sub_lane > max_lane) sub_lane = max_lane;

    get_quad_vertices(sp, sub_lane, &vl0, &vl1, &vr0, &vr1);

    local_x = (FP_TRUNC(world_x)) - sp->origin_x;
    local_z = (FP_TRUNC(world_z)) - sp->origin_z;

    if (sub_lane == 0) {
        /* LEFT EDGE — table 3, rows for sub_lane==0 */
        switch (type) {
        case 1: case 2: case 5:
        case 8: case 9: case 10: case 11:
            cross = td5_track_diagonal_cross_v(vt, vl0, vr1, local_x, local_z);
            if (cross > 0) { va = vl0; vb = vr1; vc = vl1; }
            else           { va = vl0; vb = vr0; vc = vr1; }
            break;

        case 3: case 4:
            /* Unconditional (li+1, ri, ri+1). [CONFIRMED @ 0x004458f7] */
            va = vl1; vb = vr0; vc = vr1;
            break;

        case 6: case 7:
            /* Unconditional (li, ri+1, li+1). [CONFIRMED @ 0x004459e8] */
            va = vl0; vb = vr1; vc = vl1;
            break;

        case 0:
        default:
            /* Original returns without writing — no triangle pick. */
            if (out_normal) { out_normal[0] = 0; out_normal[1] = 4096; out_normal[2] = 0; }
            return (int32_t)FP_SCALE(sp->origin_y);
        }
    } else if (sub_lane == max_lane) {
        /* RIGHT EDGE — table 3, rows for sub_lane==lane_count-1 */
        switch (type) {
        case 1: case 3: case 6:
        case 8: case 9: case 10: case 11:
            cross = td5_track_diagonal_cross_v(vt, vl0, vr1, local_x, local_z);
            if (cross > 0) { va = vl0; vb = vr1; vc = vl1; }
            else           { va = vl0; vb = vr0; vc = vr1; }
            break;

        case 2: case 4:
            /* Unconditional (li, ri, ri+1). [CONFIRMED @ 0x004459f9] */
            va = vl0; vb = vr0; vc = vr1;
            break;

        case 5: case 7:
            /* Unconditional (li, ri, li+1). [CONFIRMED @ 0x0044598c] */
            va = vl0; vb = vr0; vc = vl1;
            break;

        case 0:
        default:
            if (out_normal) { out_normal[0] = 0; out_normal[1] = 4096; out_normal[2] = 0; }
            return (int32_t)FP_SCALE(sp->origin_y);
        }
    } else {
        /* INTERIOR — single unconditional path, span_type NOT consulted.
         * Applies to ALL types including 0.
         * [CONFIRMED @ 0x0044599b..0x004459e6] */
        cross = td5_track_diagonal_cross_v(vt, vl0, vr1, local_x, local_z);
        if (cross > 0) { va = vl0; vb = vr1; vc = vl1; }
        else           { va = vl0; vb = vr0; vc = vr1; }
    }

    return td5_track_tri_height_v(vt, va, vb, vc,
                                  sp->origin_x, sp->origin_y, sp->origin_z,
                                  world_x, world_z, out_normal, out_capped);
}

/* Strip wrapper: s_vertex_table + the s_last_contact_capped side channel
 * (reset per call, set by an upward out-of-quad extrapolation cap). */
static int32_t probe_span_lane_height(const TD5_StripSpan *sp, int sub_lane,
                                       int32_t world_x, int32_t world_z,
                                       int16_t *out_normal)
{
    int capped = 0;
    int32_t h = td5_track_quad_height_v(s_vertex_table, sp, sub_lane,
                                        world_x, world_z, out_normal, &capped);
    s_last_contact_capped = capped;
    return h;
}

/**
 * Compute ground contact height at a world XZ position on the given span.
 */
int32_t td5_track_compute_contact_height(int span_index, int sub_lane,
                                          int32_t world_x, int32_t world_z)
{
    return td5_track_compute_contact_height_with_normal(span_index, sub_lane,
                                                         world_x, world_z, NULL);
}

/**
 * Compute ground contact height with surface normal output.
 *
 * This is the master contact resolver: determines which triangle half of
 * the quad the position falls in, then computes the plane equation height.
 */
int32_t td5_track_compute_contact_height_with_normal(int span_index, int sub_lane,
                                                      int32_t world_x, int32_t world_z,
                                                      int16_t *out_normal)
{
    TD5_StripSpan *sp;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) return td5_roam_ground_xz(world_x, world_z, out_normal);
    if (span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    return probe_span_lane_height(sp, sub_lane, world_x, world_z, out_normal);
}

int td5_track_probe_height(int world_x, int world_z, int current_span,
                            int *out_y, int *out_surface_type)
{
    TD5_StripSpan *sp;
    int lane_count;
    int best_lane = 0;
    int best_score = 0x7FFFFFFF;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active() && out_y && out_surface_type) {
        *out_y = td5_roam_ground_xz(world_x, world_z, NULL);
        *out_surface_type = TD5_SURFACE_DRY_ASPHALT;
        return 1;
    }
    if (!out_y || !out_surface_type || !s_span_array || !s_vertex_table || s_span_count <= 0)
        return 0;

    if (current_span < 0)
        current_span = 0;
    if (current_span >= s_span_count)
        current_span = s_span_count - 1;

    sp = &s_span_array[current_span];
    lane_count = span_lane_count(sp);
    if (lane_count < 1)
        lane_count = 1;

    for (int lane = 0; lane < lane_count; lane++) {
        uint8_t bits = compute_boundary_bits(current_span, lane, world_x, world_z);
        int score = 0;

        if (bits == 0) {
            best_lane = lane;
            best_score = 0;
            break;
        }

        for (uint8_t mask = bits; mask != 0; mask >>= 1) {
            score += (mask & 1u);
        }

        if (score < best_score) {
            best_score = score;
            best_lane = lane;
        }
    }

    *out_y = probe_span_lane_height(sp, best_lane, world_x, world_z, NULL);
    *out_surface_type = surface_type_for_span_lane(sp, best_lane);
    s_probe_log_counter++;
    if ((s_probe_log_counter % 120u) == 0u && current_span == 0) {
        TD5_LOG_D(LOG_TAG, "Probe actor0: y=%d surface=%d span=%d",
                  *out_y, *out_surface_type, current_span);
    }
    return 1;
}

/**
 * Ground contact height + surface normal using the BEST-FIT lane within
 * `span_index` — the lane whose boundary bits are minimised for (world_x,
 * world_z), i.e. the lane that geometrically CONTAINS the point.
 *
 * Used by the per-wheel contact refresh instead of the walker's stored
 * sub_lane: that sub_lane lands on the wrong lane on slopes (right wheels
 * systematically), leaking the longitudinal slope into a sideways roll
 * (right-side-lift bug, 2026-05-27). The original walker resolves the
 * containing lane, so this best-fit selection matches its result.
 */
int32_t td5_track_compute_contact_height_bestlane(int span_index,
                                                  int32_t world_x, int32_t world_z,
                                                  int16_t *out_normal)
{
    TD5_StripSpan *sp;
    int lane_count, best_lane = 0, best_score = 0x7FFFFFFF;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) return td5_roam_ground_xz(world_x, world_z, out_normal);
    if (span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    for (int lane = 0; lane < lane_count; lane++) {
        uint8_t bits = compute_boundary_bits(span_index, lane, world_x, world_z);
        int score = 0;
        if (bits == 0) { best_lane = lane; best_score = 0; break; }
        for (uint8_t m = bits; m != 0; m >>= 1) score += (m & 1u);
        if (score < best_score) { best_score = score; best_lane = lane; }
    }

    return probe_span_lane_height(sp, best_lane, world_x, world_z, out_normal);
}

/**
 * Ground contact height + normal using a BOUNDED (+/-1) containing-lane search
 * around the walker's CARRIED sub_lane.
 *
 * [FIX 2026-06-01 residual sub-lane-shift bounce] Using the walker's carried
 * sub_lane directly (the faithful 0x00445450 input) removed the big bounce, but
 * the port walker's sub_lane carry across a lane-COUNT change is not byte-exact.
 * (When this fix landed the DA-T2 D9/D3 lateral re-tests were believed
 * unapplied; they had in fact landed 2026-05-27 — see update_position_recursive.
 * The bounded search is kept regardless: junction/lane-count-change carries are
 * still not byte-exact, and the +/-1 bound is a no-op when the carry is right.)
 * On a left/back lateral crossing the carried lane can land ONE lane off the
 * geometrically-containing lane, and the wheel then samples an adjacent lane's
 * plane (slightly extrapolated) -> a small residual height step (the
 * user-reported "smaller jumps when lanes shift").
 *
 * This searches only {carried, carried-1, carried+1}, prefers the carried lane,
 * and lands on the lane that geometrically CONTAINS the wheel (boundary bits==0).
 * The output equals the original's containing-lane height. The +/-1 bound keeps
 * the lane selection CONTINUOUS (<= 1 lane change per tick from the carried
 * value), so unlike the unbounded `_bestlane` it canNOT re-introduce the
 * 2026-05-27 slope-roll (which was bestlane re-selecting a FAR lane across a
 * transition). When the walker's carry is already correct this is a no-op.
 */
static int s_last_bounded_lane = -1;
int32_t td5_track_compute_contact_height_bounded(int span_index, int carried_sub_lane,
                                                 int32_t world_x, int32_t world_z,
                                                 int16_t *out_normal)
{
    TD5_StripSpan *sp;
    int lane_count, best_lane, best_score = 0x7FFFFFFF;
    int cand[3], nc = 0;

    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) return td5_roam_ground_xz(world_x, world_z, out_normal);
    if (span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    if (carried_sub_lane < 0) carried_sub_lane = 0;
    if (carried_sub_lane > lane_count - 1) carried_sub_lane = lane_count - 1;
    best_lane = carried_sub_lane;

    /* Carried lane checked first so it wins on ties; neighbours only consulted
     * when the carried lane does not contain the wheel. */
    cand[nc++] = carried_sub_lane;
    if (carried_sub_lane - 1 >= 0)              cand[nc++] = carried_sub_lane - 1;
    if (carried_sub_lane + 1 <= lane_count - 1) cand[nc++] = carried_sub_lane + 1;

    for (int k = 0; k < nc; k++) {
        uint8_t bits = compute_boundary_bits(span_index, cand[k], world_x, world_z);
        if (bits == 0) { best_lane = cand[k]; break; }   /* lane contains the wheel */
        int score = 0;
        for (uint8_t m = bits; m != 0; m >>= 1) score += (m & 1u);
        if (score < best_score) { best_score = score; best_lane = cand[k]; }
    }

    s_last_bounded_lane = best_lane;   /* [round Y YH] per-wheel lane diagnostic */
    return probe_span_lane_height(sp, best_lane, world_x, world_z, out_normal);
}

/* [round Y YH] lane the most recent td5_track_compute_contact_height_bounded() sampled. */
int td5_track_last_bounded_lane(void) { return s_last_bounded_lane; }

/* ========================================================================
 * [task#4] Stable per-node ground probe for the conforming vehicle SHADOW.
 *
 * This is a RENDER-ONLY helper. It is NOT on any physics path and is never
 * called by the original-faithful pose code — the physics body/wheel probes
 * (td5_track_update_probe_position + td5_track_compute_contact_height*) keep
 * their byte-faithful single-step-per-call semantics untouched.
 *
 * WHY THE SHADOW FLICKERS (root cause at the probe/cache level):
 *   The shadow is a 7x9 mesh; each node down-raycasts the track surface once
 *   per sim tick (td5_render.c: shadow_build_grid). The render side seeds a
 *   FRESH probe from the CHASSIS span/lane every node every tick and takes a
 *   SINGLE single-step walk (td5_track_update_probe_position, single_step=1),
 *   then reads the barycentric plane (triangle_height). The barycentric height
 *   is continuous WITHIN a triangle, so a small XZ move yields a smooth Y — the
 *   steps come ENTIRELY from the node being re-assigned to a different span/
 *   triangle tick-to-tick:
 *     - A front/rear node sits near a span boundary. As the chassis crawls
 *       forward the node flips span S <-> S+1 across ticks.
 *     - Worse, the single-step cap means a node that truly belongs 2 spans
 *       ahead of the chassis seed can only advance one span per tick, so it
 *       LAGS and OSCILLATES with the chassis instead of settling.
 *     - Spans S and S+1 are different planes; their Ys agree only along the
 *       shared edge. On FLAT ground that difference ~ 0 (invisible). On a SLOPE
 *       the per-tick S vs S+1 plane delta IS the slope rise, so the node Y
 *       STEPS by the climb amount each tick -> the visible pop, worst UPHILL.
 *
 * FIX: give each shadow node its OWN persistent span/lane seed (continuity) and
 * run a CONVERGING (multi-step) walk so the node lands on the span that actually
 * contains its XZ this tick, regardless of distance from the chassis seed. Once
 * the span/triangle stops flapping, the already-continuous barycentric height is
 * smooth across the climb. Cheap: per node, 30Hz, a handful of single-step
 * iterations that normally converge in 1.
 *
 * Knob: TD5RE_SHADOW_PROBE_FIX (default ON). "0" reverts to the exact prior
 * behavior (fresh chassis-seeded single-step walk), so it composes as a clean
 * A/B with the render-side TD5RE_SHADOW_ANTIFLICKER smoothing (which stays).
 * ======================================================================== */

static int shadow_probe_fix_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("TD5RE_SHADOW_PROBE_FIX");
        cached = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "shadow probe-fix (per-node span continuity) %s",
                  cached ? "ON" : "OFF");
    }
    return cached;
}

/* Per-(slot,node) seed for shadow_probe_height continuity. Keep this generous
 * enough for the 7x9 grid (63 nodes) without coupling to the render macros. */
#define SHADOW_PROBE_MAX_NODES   64
typedef struct {
    int16_t span;        /* last span this node settled on               */
    int8_t  lane;        /* last sub-lane this node settled on           */
    int8_t  valid;       /* 0 until first settle / after a reset         */
    int32_t last_x;      /* last world XZ (24.8) — teleport-gap detection */
    int32_t last_z;
    uint32_t tick;       /* sim tick the seed was last written           */
} ShadowProbeSeed;
static ShadowProbeSeed s_shadow_probe_seed[TD5_MAX_TOTAL_ACTORS][SHADOW_PROBE_MAX_NODES];

/* If a node's cached seed lands implausibly far from the chassis span we resnap
 * to the chassis (a node can never be more than ~half the grid length away in
 * spans). Keeps junction/teleport mis-walks from latching a node onto far
 * geometry, exactly like the chassis-seeded path it replaces. */
#define SHADOW_PROBE_MAX_SPAN_DRIFT   6

/**
 * Stable ground height for one shadow-mesh node.
 *
 *   slot          actor->slot_index           (0..TD5_MAX_TOTAL_ACTORS-1)
 *   node          flat grid node index        (0..SHADOW_PROBE_MAX_NODES-1)
 *   chassis_span  actor->track_span_raw       (fallback / drift anchor)
 *   chassis_lane  actor->track_sub_lane_index
 *   world_x/z     node XZ in 24.8 fixed-point
 *   out_normal    optional surface normal (int16[3]); may be NULL
 *
 * Returns ground contact height in 24.8 fixed-point (same units/clamps as
 * td5_track_compute_contact_height_with_normal). With the knob OFF this is a
 * transparent reimplementation of the render side's prior probe pair.
 */
int32_t td5_track_shadow_probe_height(int slot, int node,
                                      int chassis_span, int chassis_lane,
                                      int32_t world_x, int32_t world_z,
                                      int16_t *out_normal)
{
    int max_sp = s_span_count;
    /* [GEO FREE ROAM F2-B] roam: no strip, the roam contact provider answers */
    if (td5_roam_active()) return td5_roam_ground_xz(world_x, world_z, out_normal);
    if (max_sp <= 0 || !s_span_array || !s_vertex_table) {
        if (out_normal) { out_normal[0] = 0; out_normal[1] = 4096; out_normal[2] = 0; }
        return 0;
    }

    if (chassis_span < 0) chassis_span = 0;
    if (chassis_span >= max_sp) chassis_span = max_sp - 1;
    if (chassis_lane < 0) chassis_lane = 0;

    /* [#R3-11 2026-06-19] STABLE shadow (default on): use the CHASSIS span's
     * ground plane for EVERY node instead of re-resolving each node's own span.
     * The per-node span resolution flips between adjacent spans at a boundary on
     * a slope, jumping that node's Y frame-to-frame -> the persistent uphill
     * shadow flicker (the temporal low-pass only masked part of it). The shadow
     * grid is only car-sized, so the chassis span's plane extrapolated to each
     * node is both accurate AND continuous (one plane = no flicker). Downhill,
     * which already looked fine, is unchanged. TD5RE_SHADOW_STABLE=0 reverts to
     * the per-node converging probe below. */
    {
        static int s_shadow_stable = -1;
        if (s_shadow_stable < 0) {
            s_shadow_stable = td5_env_flag_on("TD5RE_SHADOW_STABLE");
        }
        if (s_shadow_stable)
            return td5_track_compute_contact_height_with_normal(
                       chassis_span, chassis_lane, world_x, world_z, out_normal);
    }

    /* --- knob OFF: faithful reproduction of the prior render-side behavior:
     *     fresh probe seeded at the chassis, ONE single-step walk, bounded
     *     barycentric height. (No continuity cache — byte-equivalent A/B.) */
    if (!shadow_probe_fix_enabled() ||
        slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS ||
        node < 0 || node >= SHADOW_PROBE_MAX_NODES) {
        TD5_TrackProbeState probe;
        memset(&probe, 0, sizeof(probe));
        probe.span_index     = (int16_t)chassis_span;
        probe.sub_lane_index = (int8_t)chassis_lane;
        td5_track_update_probe_position(&probe, world_x, world_z);
        int ps = (int)probe.span_index;
        int pl = (int)probe.sub_lane_index;
        if (ps < 0) ps = 0;
        if (ps >= max_sp) ps = max_sp - 1;
        return td5_track_compute_contact_height_with_normal(ps, pl, world_x, world_z, out_normal);
    }

    ShadowProbeSeed *sd = &s_shadow_probe_seed[slot][node];
    uint32_t cur_tick = (uint32_t)g_td5.simulation_tick_counter;

    /* Decide the walk seed. Prefer this node's own last-settled span/lane
     * (continuity) so it doesn't get dragged back to the chassis span every
     * tick. Fall back to the chassis when the seed is stale: first use, a gap
     * in ticks (off-screen / paused), a big XZ jump (teleport / camera cut), or
     * the cached span has drifted too far from the chassis. */
    int seed_span, seed_lane;
    int reseed = 0;
    if (!sd->valid) {
        reseed = 1;
    } else if (sd->span < 0 || sd->span >= max_sp) {
        reseed = 1;
    } else if (cur_tick != sd->tick + 1u && cur_tick != sd->tick) {
        /* not the immediately-following (or same) tick -> continuity broken */
        reseed = 1;
    } else {
        /* Large single-tick XZ leap -> the node teleported; chassis is safer.
         * Threshold ~one span's worth (origin step is large; use a coarse
         * world-unit gate of 32768 << 8 in 24.8, i.e. one TD6 origin step). */
        int64_t ddx = (int64_t)world_x - (int64_t)sd->last_x;
        int64_t ddz = (int64_t)world_z - (int64_t)sd->last_z;
        const int64_t leap = (int64_t)FP_SCALE(32768);
        if (ddx > leap || ddx < -leap || ddz > leap || ddz < -leap)
            reseed = 1;
        else {
            /* span-drift guard (ring-aware): chassis is the trusted anchor. */
            int d = (int)sd->span - chassis_span;
            int ring = g_td5.track_span_ring_length;
            if (ring > 0) {
                /* shortest signed distance around the ring */
                while (d >  ring / 2) d -= ring;
                while (d < -ring / 2) d += ring;
            }
            if (d > SHADOW_PROBE_MAX_SPAN_DRIFT || d < -SHADOW_PROBE_MAX_SPAN_DRIFT)
                reseed = 1;
        }
    }

    if (reseed) {
        seed_span = chassis_span;
        seed_lane = chassis_lane;
    } else {
        seed_span = (int)sd->span;
        seed_lane = (int)sd->lane;
    }
    if (seed_lane < 0) seed_lane = 0;

    /* CONVERGING walk: drive update_position_recursive with single_step=0 so the
     * node settles on the span whose quad actually contains its XZ this tick,
     * however many boundaries away from the seed it is — this is what kills the
     * one-span-per-tick lag/oscillation on a slope. The walker has its own
     * TRACK_MAX_RECURSION cap + non-convergence rollback, so this terminates
     * and degrades to "keep prior span" rather than warping. */
    {
        int16_t track_state[8];
        memset(track_state, 0, sizeof(track_state));
        track_state[0] = (int16_t)seed_span;
        ((int8_t *)track_state)[12] = (int8_t)seed_lane;
        update_position_recursive(track_state, world_x, world_z, 0, /*single_step=*/0);

        int ps = (int)track_state[0];
        int pl = (int)((int8_t *)track_state)[12];
        if (ps < 0) ps = 0;
        if (ps >= max_sp) ps = max_sp - 1;
        if (pl < 0) pl = 0;

        /* Post-walk drift guard: if convergence still landed implausibly far
         * from the chassis (degenerate junction quad), fall back to a bounded
         * local search around the chassis span — same safety the render side's
         * chassis-seeded path had. */
        int d = ps - chassis_span;
        int ring = g_td5.track_span_ring_length;
        if (ring > 0) { while (d > ring/2) d -= ring; while (d < -ring/2) d += ring; }
        if (d > SHADOW_PROBE_MAX_SPAN_DRIFT || d < -SHADOW_PROBE_MAX_SPAN_DRIFT) {
            ps = chassis_span;
            pl = chassis_lane;
        }

        /* Store this node's settled seed for next tick's continuity. */
        sd->span   = (int16_t)ps;
        sd->lane   = (int8_t)pl;
        sd->valid  = 1;
        sd->last_x = world_x;
        sd->last_z = world_z;
        sd->tick   = cur_tick;

        /* Bounded lane search for the final height keeps the chosen triangle the
         * one that actually contains the node (the walk fixes the SPAN; the lane
         * search fixes which triangle within it), so the plane is continuous. */
        return td5_track_compute_contact_height_bounded(ps, pl, world_x, world_z, out_normal);
    }
}

/* ========================================================================
 * Heading Computation (0x435CE0 / 0x445B90)
 *
 * Derives a 12-bit heading angle from the track segment geometry.
 * The heading is computed from the difference vectors of span corner
 * vertices, dispatched by span type.
 * ======================================================================== */

void td5_track_compute_heading(TD5_Actor *actor)
{
    /*
     * InitializeActorTrackPose (0x434350):
     * Computes initial heading from track span geometry.
     *
     * Fixes vs previous implementation (verified against Ghidra 0x434350):
     *  1. Sub-lane NOT added to vertex indices [CONFIRMED @ 0x434390]
     *  2. Case 3/4: uses right+2 vertex [CONFIRMED @ 0x434410]
     *  3. Case 6/7: uses left+2 vertex [CONFIRMED @ 0x434450]
     *  4. Signed divide rounds toward zero [CONFIRMED @ 0x434408]
     *  5. 180° (0x800) offset added to heading [CONFIRMED @ 0x434501]
     */
    int16_t *track_state;
    int span_idx;
    TD5_StripSpan *sp;
    TD5_StripVertex *vl0, *vl1, *vr0, *vr1;
    int32_t dx, dz;
    int angle;
    int16_t *heading_normal;

    if (!actor || !s_span_array)
        return;

    track_state = (int16_t *)((uint8_t *)actor + 0x80);
    span_idx = (int)track_state[0];

    if (span_idx < 0 || span_idx >= s_span_count)
        return;

    sp = &s_span_array[span_idx];

    /* Get base quad vertices — sub_lane is NOT added to indices
     * [CONFIRMED @ 0x434390: uses span.left_vertex_index directly] */
    vl0 = vertex_at(sp->left_vertex_index);
    vl1 = vertex_at(sp->left_vertex_index + 1);
    vr0 = vertex_at(sp->right_vertex_index);
    vr1 = vertex_at(sp->right_vertex_index + 1);

    /* Compute heading based on span type.
     *
     * Original FUN_00434350 has a 7-entry jump table at 0x00434588 covering
     * types 1..7 only; types 0 and >=8 hit the default branch
     * (JA 0x0043448c at 0x004343C7-0x004343CA). [CONFIRMED via Ghidra
     *  disassembly @ 0x004343C7 + 0x00434588 jump table.]
     *
     * Previously this switch lumped types 8..11 with case 1/2/5; that
     * applied the standard 4-vertex formula to span types the original
     * sends to the slot-index default. On Moscow start spans this could
     * shift the spawn yaw by enough to push the AI's first-tick steering
     * correction in the wrong direction. Removed 2026-05-10 in the
     * spawn-pose /fix. */
    switch (sp->span_type) {
    case 1: case 2: case 5:
        /* Standard: dx = (left1 - right1) - right0 + left0 */
        dx = ((int32_t)vl1->x - (int32_t)vr1->x) - (int32_t)vr0->x + (int32_t)vl0->x;
        dz = ((int32_t)vl1->z - (int32_t)vr1->z) - (int32_t)vr0->z + (int32_t)vl0->z;
        /* Signed divide-by-4 rounding toward zero [CONFIRMED @ 0x434408] */
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;

    case 3: case 4:
        /* Shifted diagonal: uses right+2 vertex [CONFIRMED @ 0x434410] */
        {
            TD5_StripVertex *vr2 = vertex_at(sp->right_vertex_index + 2);
            dx = ((int32_t)vl1->x - (int32_t)vr2->x) - (int32_t)vr1->x + (int32_t)vl0->x;
            dz = ((int32_t)vl1->z - (int32_t)vr2->z) - (int32_t)vr1->z + (int32_t)vl0->z;
        }
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;

    case 6: case 7:
        /* Reversed winding: uses left+2 vertex [CONFIRMED @ 0x434450] */
        {
            TD5_StripVertex *vl2 = vertex_at(sp->left_vertex_index + 2);
            dx = ((int32_t)vl2->x - (int32_t)vr1->x) + (int32_t)vl1->x - (int32_t)vr0->x;
            dz = ((int32_t)vl2->z - (int32_t)vr1->z) + (int32_t)vl1->z - (int32_t)vr0->z;
        }
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;

    default: {
        /* Original LAB_0043448c at 0x0043448C-94 reloads BOTH dx (EBX) and
         * dz (ECX) from [ESP+0x14] = param_1 = slot. The decompiler shows
         * `uVar7 = uVar10 = param_1` pre-init persisting into the default
         * branch. Replicate exactly so that span types outside [1,7] yield
         * `AngleFromVector12(slot, slot)` instead of the previous
         * `dx=0, dz=1` port-only fabrication.
         * [CONFIRMED @ 0x0043448C-94 disassembly in pilot pool14 session.] */
        int slot_id = (int)TD5_ACTOR_AT(actor)->slot_index;
        dx = (int32_t)slot_id;
        dz = (int32_t)slot_id;
        break;
    }
    }

    /* [NATIVE REVERSE CIRCUIT 2026-07-01] Reverse-native circuits post-process
     * this geometry yaw via td5_ai_correct_spawn_heading() (route-byte heading,
     * centreline-tangent fallback) — the same proven path TD6 tracks use — so no
     * reverse handling is needed here; the geometry pose is a harmless seed. See
     * the correct_spawn_heading call in td5_game.c InitRace. */

    /* Original: 4-quadrant dispatch → full-circle angle, then at LAB_00434501:
     *   stored = (full_angle + 0x800) * 0x100  [CONFIRMED @ 0x00434501]
     * Port's atan2-based AngleFromVector12 also returns the full-circle angle
     * for any (dx, dz), so the bias must also be +0x800, not +0x400.
     * Frida datum: Munich original disp_yaw=2054 = atan2(6,large)+0x800 ✓ */
    angle = AngleFromVector12(dx, dz) & 0xFFF;

    TD5_LOG_I(LOG_TAG, "compute_heading: span=%d type=%d dx=%d dz=%d "
              "lateral_angle=%d yaw=%d",
              span_idx, sp->span_type, dx, dz, angle,
              (angle + 0x800) & 0xFFF);

    /* Write heading to actor's heading_normal at +0x290 (as int16[3]) */
    heading_normal = (int16_t *)&actor->heading_normal;
    heading_normal[0] = (int16_t)dx;
    heading_normal[1] = 0;
    heading_normal[2] = (int16_t)dz;

    /* Store yaw to euler accumulator at +0x1F4. [CONFIRMED @ 0x00434501] */
    actor->euler_accum.yaw = FP_SCALE((angle + 0x800));
}

/* [round F FD feature 5] PORT-ONLY. td5_track_compute_heading for a TRAFFIC car placed or reset in place: on a
 * junction span (types 8..11: a fork, a corridor's first or last span, a rejoin) the original takes its default branch
 * and builds the heading from the slot index (AngleFromVector12(slot, slot)), a direction unrelated to the road. A car
 * spawned or force-reset there faced across the road: seed 99991, oncoming traffic placed on corridor span 2219 at
 * heading 0x6C against a road at 0xD5E, pinned on the kerb and reset on the same span 1698 times, which jammed the
 * oncoming carriageway. Here those spans take the standard four-vertex formula (case 1, first two vertices of the
 * start and end rows, valid for any lane count). Every other span: exactly td5_track_compute_heading. Racers keep the
 * byte-faithful path. TD5RE_TRAFFIC_JUNCTION_HEADING=0 = the old heading. */
void td5_track_compute_heading_traffic(TD5_Actor *actor)
{
    static int s_on = -1;
    TD5_StripSpan *sp;
    TD5_StripVertex *vl0, *vl1, *vr0, *vr1;
    int32_t dx, dz;
    int span_idx, angle;
    int16_t *hn;
    td5_track_compute_heading(actor);
    if (s_on < 0) s_on = td5_env_flag_on("TD5RE_TRAFFIC_JUNCTION_HEADING");
    if (!s_on || !actor || !s_span_array) return;
    span_idx = (int)*(int16_t *)((uint8_t *)actor + 0x80);
    if (span_idx < 0 || span_idx >= s_span_count) return;
    sp = &s_span_array[span_idx];
    if (sp->span_type < 8 || sp->span_type > 11) return;
    vl0 = vertex_at(sp->left_vertex_index);
    vl1 = vertex_at(sp->left_vertex_index + 1);
    vr0 = vertex_at(sp->right_vertex_index);
    vr1 = vertex_at(sp->right_vertex_index + 1);
    dx = ((int32_t)vl1->x - (int32_t)vr1->x) - (int32_t)vr0->x + (int32_t)vl0->x;
    dz = ((int32_t)vl1->z - (int32_t)vr1->z) - (int32_t)vr0->z + (int32_t)vl0->z;
    dx = (dx + ((dx >> 31) & 3)) >> 2;
    dz = (dz + ((dz >> 31) & 3)) >> 2;
    angle = AngleFromVector12(dx, dz) & 0xFFF;
    hn = (int16_t *)&actor->heading_normal;
    hn[0] = (int16_t)dx; hn[1] = 0; hn[2] = (int16_t)dz;
    actor->euler_accum.yaw = FP_SCALE((angle + 0x800));
}

/* ========================================================================
 * ComputeActorHeadingFromTrackSegment (0x00445B90) — byte-faithful port.
 *
 * Per-tick heading-normal writer called from THREE pose-integrator sites:
 *   - IntegrateVehiclePoseAndContacts (0x00405E80)  @ 0x00405fb6
 *   - UpdateVehiclePoseFromPhysicsState (0x004063A0) @ 0x00406439
 *   - UpdateTrafficVehiclePose (0x00443CF0)          @ 0x00443d3d
 *
 * Signature in original:
 *   void __cdecl(short *track_state,   ; actor + 0x80
 *                int   *world_pos,     ; actor + 0x1FC
 *                short *out_normal);   ; actor + 0x290
 *
 * The function:
 *   1. Reads span index = track_state[0]      (= actor +0x80 word)
 *      Reads sub_lane   = track_state[0xC]    (= actor +0x8C byte; the
 *      LISTING uses MOVSX EBX, byte [ESI+0xc] — i.e. a sign-extended byte
 *      at param_1 + 0x0C, which is the lane index field. The Ghidra
 *      decompile says `(char)param_1[6]` which is the same byte under the
 *      short* type — verified by listing).
 *   2. Fetches the span's vertex offsets via k_quad_vertex_offsets[type]
 *      (= DAT_00474E40[type*2]) and writes the resolved indices back to
 *      param_1[4] = actor +0x88 (left_index) and param_1[5] = actor +0x8A
 *      (right_index). This *side effect* is preserved here because the
 *      same fields are read elsewhere (e.g. by td5_track AI walkers).
 *   3. Computes local_x = (world_x>>8) - origin_x, local_z analogously.
 *   4. Two-level dispatch on (sub_lane vs lane_count-1 vs interior) then
 *      span_type: chooses 3 vertex indices from {li, li+1, ri, ri+1, ri+3}
 *      and forwards them to InterpolateTrackSegmentNormal.
 *
 * Dispatch tables (LUTs at 0x00445DEC, 0x00445DF8, 0x00445E04):
 *   k_heading_left_edge_class[11]  (= byte LUT 0x00445DF8 for sub_lane==0):
 *       type 1..0xB → class 0/1/2 (0=diag-class-A, 1=fixed-B, 2=fixed-C)
 *   left edge final dispatch by class:
 *       0 → diag test, true: (li, ri+1, li+1) else fall-through (li, ri, ri+1)
 *       1 → unconditional (li+1, ri, ri+1)           [case 3,4]
 *       2 → unconditional (li, ri+1, li+1)           [case 6,7]
 *   right edge final dispatch on type:
 *       1,3,6,8,9,0xA,0xB → diag test, same as left edge class 0
 *       2,4   → fall-through (li, ri, ri+1)
 *       5,7   → unconditional (li, ri, li+1)
 *   interior:
 *       always diag test, true: (li, ri+1, li+1) else (li, ri, ri+1)
 *
 * Type 0 hits switchD_00445c37_default and the function returns WITHOUT
 * writing — the original leaves the stale value at +0x290 untouched.
 * Types >= 0xC are not in the table and also hit default.
 *
 * [CONFIRMED via Ghidra pool0 listing 2026-05-14, body 0x00445b90..0x00445de8,
 *  219 instructions, jump tables at 0x00445DEC/0x00445DF8/0x00445E04]
 * ======================================================================== */

/* Class indices for left-edge sub_lane==0 dispatch (byte LUT 0x00445DF8).
 * Indexed by (span_type - 1) where span_type in [1, 0xB]. */
static const int8_t k_heading_left_edge_class[11] = {
    0, /* type 1 → class 0 (diag) */
    0, /* type 2 → class 0 (diag) */
    1, /* type 3 → class 1 (li+1, ri, ri+1) */
    1, /* type 4 → class 1 */
    0, /* type 5 → class 0 */
    2, /* type 6 → class 2 (li, ri+1, li+1) */
    2, /* type 7 → class 2 */
    0, /* type 8 → class 0 */
    0, /* type 9 → class 0 */
    0, /* type 10 → class 0 */
    0, /* type 11 → class 0 */
};

/* Local diagonal cross-product test used by the dispatch. Matches the
 * disasm sequence at 0x00445C51..0x00445C85 (and the identical block at
 * 0x00445CF8..0x00445D2C for the right edge, 0x00445D7C..0x00445DB0 for
 * the interior). The test points are the vertices:
 *   va = pool + ri*6 + 6        ; = ri + 1   (LEA EDX, [ECX+ECX*2+3] then *2)
 *   vb = pool + li*6            ; = li
 *   sign = (va.x - vb.x) * (local_z - vb.z) - (va.z - vb.z) * (local_x - vb.x)
 *   if sign > 0 (JLE → skip): triangle = (li, ri+1, li+1)
 *   else                     : triangle = (li, ri, ri+1)  [LAB_00445DD5 tail]
 */
static int64_t heading_diag_cross(int li_idx, int ri_plus1_idx,
                                  int32_t local_x, int32_t local_z)
{
    TD5_StripVertex *vli = vertex_at(li_idx);
    TD5_StripVertex *vri = vertex_at(ri_plus1_idx);
    int32_t dx = (int32_t)vri->x - (int32_t)vli->x;
    int32_t dz = (int32_t)vri->z - (int32_t)vli->z;
    return (int64_t)dx * (int64_t)(local_z - (int32_t)vli->z)
         - (int64_t)dz * (int64_t)(local_x - (int32_t)vli->x);
}

/* Public per-tick heading-normal writer. Pose integrators (player + AI
 * + traffic) call this immediately after td5_track_update_actor_position
 * to refresh actor->heading_normal at +0x290 from the live span geometry.
 *
 * NOTE: Distinct from td5_track_compute_heading() above, which ports
 * 0x00434350 (spawn-only InitializeActorTrackPose) and hard-codes
 * heading_normal[1]=0 — that path is preserved for spawn-pose callers.
 */
static void strip_runtime_heading_normal(TD5_Actor *actor);

/* [GEO FREE ROAM F2-B] roam: the chassis primitive's normal (never y == 0); DEV
 * mirror: the strip writes it, the provider compares and replaces it. */
void td5_track_compute_runtime_heading_normal(TD5_Actor *actor)
{
    if (td5_roam_active()) { td5_roam_heading_normal(actor, 0); return; }
    strip_runtime_heading_normal(actor);
    if (td5_roam_physics_mirror()) td5_roam_heading_normal(actor, 1);
}

static void strip_runtime_heading_normal(TD5_Actor *actor)
{
    int16_t *track_state;
    int16_t *out_normal;
    int     span_idx;
    int     sub_lane;
    int8_t  type;                  /* span_type clamped to int8 (low byte) */
    int     left_lut, right_lut;   /* lane-bias entries */
    int     li, ri;                /* resolved left/right base indices */
    int     lane_count_minus_1;
    int32_t local_x, local_z;
    int32_t world_x, world_z;
    TD5_StripSpan *sp;
    int     va, vb, vc;            /* selected triangle indices */
    int     have_triangle;

    if (!actor || !s_span_array || !s_vertex_table)
        return;

    track_state = (int16_t *)((uint8_t *)actor + 0x80);
    out_normal  = (int16_t *)&actor->heading_normal;

    /* [00445b94..00445b9b]
     *   EDX = MOVSX word[ESI]          ; span_idx (signed 16 → 32)
     *   EBX = MOVSX byte[ESI + 0xc]    ; sub_lane (signed 8 → 32)
     */
    span_idx = (int)track_state[0];
    sub_lane = (int)((int8_t *)actor)[0x8C];

    if (span_idx < 0 || span_idx >= s_span_count)
        return;

    sp = &s_span_array[span_idx];

    /* [00445bae] MOV AL, byte[EDX + EDI + 3]   ; AL = packed_metadata
     * [00445bb7] AND EAX, 0xF                  ; low nibble = lane_count
     * [00445bb4] MOV CL, byte[EDX + EDI]       ; CL = span_type
     * [00445bbe] MOVSX EBP, byte[0x474E40 + CL*2]  ; left lane-bias
     */
    type = (int8_t)sp->span_type;
    lane_count_minus_1 = span_lane_count(sp) - 1;
    if (lane_count_minus_1 < 0) lane_count_minus_1 = 0;

    /* k_quad_vertex_offsets matches DAT_00474E40 (12 entries × 2 int8). */
    if ((unsigned)type < 12) {
        left_lut  = (int)k_quad_vertex_offsets[(unsigned)type][0];
        right_lut = (int)k_quad_vertex_offsets[(unsigned)type][1];
    } else {
        left_lut = 0;
        right_lut = 0;
    }

    /* [00445bcd..00445bd5]
     *   EDI = EBX + EBP                 ; sub_lane + left_lut
     *   EAX = (ushort)[EDX + EDI + 4]   ; left_vertex_index
     *   AX  += EDI
     *   [ESI + 8] = AX                  ; actor +0x88 ← resolved li
     * [00445be9..00445bfa]
     *   EBP = EBX + EDI(=right_lut)
     *   DI  = (ushort)[EDX + EBP + 6]   ; right_vertex_index
     *   CX  = DI + EBP
     *   [ESI + 0xA] = CX                ; actor +0x8A ← resolved ri
     */
    li = (int)(uint16_t)sp->left_vertex_index  + sub_lane + left_lut;
    ri = (int)(uint16_t)sp->right_vertex_index + sub_lane + right_lut;
    track_state[4] = (int16_t)li;
    track_state[5] = (int16_t)ri;

    /* [00445bfe..00445c13]
     *   ESI = world_x; EDI = world_z (24.8 fixed-point)
     *   ESI = (world_x >> 8) - origin_x   ; local_x
     *   EDI = (world_z >> 8) - origin_z   ; local_z
     */
    world_x = TD5_ACTOR_AT(actor)->world_pos.x;
    world_z = TD5_ACTOR_AT(actor)->world_pos.z;
    local_x = (FP_TRUNC(world_x)) - sp->origin_x;
    local_z = (FP_TRUNC(world_z)) - sp->origin_z;

    have_triangle = 0;
    va = vb = vc = 0;

    /* [00445c17..00445c19] TEST EBX, EBX ; JNZ → not-sub_lane-0 branch */
    if (sub_lane == 0) {
        /* [00445c1f..00445c37] LEFT-EDGE DISPATCH
         *   EBP = type - 1; CMP EBP, 0xa; JA default → return-no-write
         *   DL = byte[EBP + 0x445DF8]
         *   JMP [EDX*4 + 0x445DEC]
         */
        int ti = (int)(uint8_t)type - 1;
        if (ti < 0 || ti > 10) {
            return; /* default: no write, leaves stale heading_normal */
        }
        int klass = (int)k_heading_left_edge_class[ti];
        switch (klass) {
        case 0: {
            /* [00445c3e..00445ca8] class A:
             * diag test (li, ri+1) — JLE → fall-through to LAB_00445dd5
             *   sign > 0  → (li, ri+1, li+1)
             *   sign <= 0 → (li, ri, ri+1)   [LAB_00445dd5 tail]
             */
            int64_t sign = heading_diag_cross(li, ri + 1, local_x, local_z);
            if (sign > 0) {
                va = li; vb = ri + 1; vc = li + 1;
            } else {
                va = li; vb = ri;     vc = ri + 1;
            }
            have_triangle = 1;
            break;
        }
        case 1:
            /* [00445ca9..00445cc2] class B (types 3,4):
             * Unconditional (li+1, ri, ri+1) — pushes (EAX+1, ECX, ECX+1)
             */
            va = li + 1; vb = ri; vc = ri + 1;
            have_triangle = 1;
            break;
        case 2:
            /* [switchD_00445c37_caseD_6 → LAB_00445dd5 via path at 0x00445DD5]
             * Wait — the decompiler ALSO shows this label calling
             * (sVar4, sVar6+1, sVar4+1) = (li, ri+1, li+1). The bytes at
             * 0x00445DEC[idx=2] would be 0x00445DB6, but reading the
             * dispatch-table dump the third slot is 0x00445DB6 / actually
             * 0x00445C3E for case A, 0x00445CA9 for case B, 0x00445DD5 (tail)
             * for the case-6/7 path. From the decompile output, the
             * "switchD_00445c37_caseD_6" label routes types 6/7 to call
             * InterpolateTrackSegmentNormal(li, ri+1, li+1) unconditionally.
             * That matches LEFT-EDGE case 6/7 in probe_span_lane_height.
             * [CONFIRMED via decompile]
             */
            va = li; vb = ri + 1; vc = li + 1;
            have_triangle = 1;
            break;
        default:
            return;
        }
    } else if (sub_lane == lane_count_minus_1) {
        /* [00445cc3..00445cde] RIGHT-EDGE DISPATCH
         *   EDX = type - 1; CMP EDX, 0xa; JA → default (no write)
         *   JMP [EDX*4 + 0x445E04]
         * The right-edge LUT is dense (no byte indirection) — each type
         * has its own pointer. The actual dispatch resolves to one of
         * three labels:
         *   0x00445CE5  diag test (same as left-edge class 0)
         *   0x00445DD0  fall-through to LAB_00445dd5 (li, ri, ri+1)
         *   0x00445D50  unconditional (li, ri, li+1)
         */
        switch ((int)(uint8_t)type) {
        case 1: case 3: case 6:
        case 8: case 9: case 10: case 11: {
            /* [00445ce5..00445d4f] diag-class for right edge.
             * Identical diag test to left-edge class A. */
            int64_t sign = heading_diag_cross(li, ri + 1, local_x, local_z);
            if (sign > 0) {
                va = li; vb = ri + 1; vc = li + 1;
            } else {
                va = li; vb = ri;     vc = ri + 1;
            }
            have_triangle = 1;
            break;
        }
        case 2: case 4:
            /* [switchD_00445cde_caseD_2 → LAB_00445dd5] fall-through:
             * (li, ri, ri+1). Note: original PUSHes (sVar4, sVar6, sVar6+1)
             * via LEA EDX,[ECX+1] / PUSH EDX / PUSH ECX / PUSH EAX. */
            va = li; vb = ri; vc = ri + 1;
            have_triangle = 1;
            break;
        case 5: case 7:
            /* [00445d50..00445d68] unconditional (li, ri, li+1).
             * Pushes (EAX+1, ECX, EAX) → reordered as (EAX, ECX, EAX+1)
             * by the C calling convention (right-to-left push order
             * already matches argument order li, ri, li+1). */
            va = li; vb = ri; vc = li + 1;
            have_triangle = 1;
            break;
        default:
            return; /* no write */
        }
    } else {
        /* [00445d69..00445dcf] INTERIOR:
         * Always runs diag test, no span_type discrimination.
         *   sign > 0  → (li, ri+1, li+1)  [PUSH branch at 0x00445DB6]
         *   sign <= 0 → (li, ri, ri+1)    [LAB_00445DD0 → LAB_00445DD5 tail]
         */
        int64_t sign = heading_diag_cross(li, ri + 1, local_x, local_z);
        if (sign > 0) {
            va = li; vb = ri + 1; vc = li + 1;
        } else {
            va = li; vb = ri;     vc = ri + 1;
        }
        have_triangle = 1;
    }

    if (!have_triangle)
        return;

    /* InterpolateTrackSegmentNormal — byte-faithful extern from precise-00445E30
     * (defined above in this same file). Cross-products + FPU-normalises +
     * applies the uny=1 sentinel so heading_normal.y is never exactly zero. */
    td5_track_interpolate_segment_normal(va, vb, vc, out_normal);
}

/* ========================================================================
 * Wrap Normalization (0x443FB0 NormalizeActorTrackWrapState)
 * [CONFIRMED @ 0x00443FB0] L5 promotion sweep audit (2026-05-18). Byte-faithful
 *   verbatim port of orig listing below; positive/negative IDIV branches,
 *   +0x82 store, EAX-quotient return all preserved. Port-only IDIV-by-zero
 *   guard documented inline (frontend reachable before STRIP.DAT binding).
 *
 * Verbatim port of NormalizeActorTrackWrapState @ 0x00443FB0 in TD5_d3d.exe.
 * Listing (pool0 2026-05-14):
 *   00443fb0  MOV    ECX, [ESP + 0x4]                ; actor
 *   00443fb4  MOV    AX,  word ptr [ECX + 0x84]      ; raw accumulated span (int16)
 *   00443fbb  TEST   AX,  AX                         ; sign test on the 16-bit value
 *   00443fbe  JL     0x00443fd2                      ; negative branch
 *   00443fc0  MOVSX  EAX, AX                         ; sign-extend to 32-bit
 *   00443fc3  CDQ
 *   00443fc4  IDIV   dword ptr [0x004c3d90]          ; g_trackTotalSpanCount
 *   00443fca  MOV    word ptr [ECX + 0x82], DX       ; remainder -> normalized
 *   00443fd1  RET                                    ; EAX = quotient (laps)
 *   00443fd2  MOVSX  EAX, AX                         ; negative path
 *   00443fd5  PUSH   ESI
 *   00443fd6  MOV    ESI, dword ptr [0x004c3d90]
 *   00443fdc  CDQ
 *   00443fdd  IDIV   ESI
 *   00443fdf  ADD    EDX, ESI                        ; remainder + ring_length
 *   00443fe1  MOV    word ptr [ECX + 0x82], DX       ; store (NO bounds-clamp)
 *   00443fe8  POP    ESI
 *   00443fe9  RET                                    ; EAX = quotient (laps, negative or 0)
 *
 * Critical fidelity points vs prior port:
 *   - Divisor is g_trackTotalSpanCount (DAT_004c3d90) = hdr[1] = main-road
 *     ring length. The port's s_span_count is the INFLATED physical span
 *     count (includes branch-road spans) and does NOT match the original
 *     divisor. Use s_strip_header[1] / g_td5.track_span_ring_length
 *     instead. This mirrors the sibling fix in ResolveActorSegmentBoundary
 *     (precise-00443FF0).
 *   - Sign test is on the 16-bit AX value; the post-MOVSX 32-bit raw is
 *     equivalent in C since int16_t -> int32_t preserves sign.
 *   - Negative branch ADDs ring_length without any subsequent bounds check;
 *     if the dividend is an exact negative multiple of ring_length, EDX is
 *     0 and the stored value is exactly ring_length (matches original
 *     register-level behavior; the original truncates to 16-bit on store
 *     via MOV word ptr, DX).
 *   - Return value is the IDIV quotient (EAX), i.e. the lap count. For
 *     negative dividends with non-zero remainder, x86 IDIV truncates
 *     toward zero, so a value of -1 yields quotient 0 (not -1); this
 *     matches C's `/` operator on signed ints since C99.
 *   - Only the +0x82 field is touched. The +0x84 raw span is NOT
 *     modified by this function.
 *
 * FIXME(divergence): original has no null/zero guards. If
 * g_trackTotalSpanCount == 0 (no track loaded), the IDIV traps. We keep
 * a soft guard for robustness since the port is reachable from the
 * frontend init path before STRIP.DAT is bound.
 * ======================================================================== */

int td5_track_normalize_actor_wrap(TD5_Actor *actor)
{
    int16_t *track_state;
    int32_t raw_span;       /* MOVSX EAX, AX -> int32_t from int16_t */
    int32_t ring_length;    /* dword ptr [0x004c3d90] = g_trackTotalSpanCount */
    int32_t quotient;
    int32_t remainder;

    if (!actor)
        return 0;

    /* Source the divisor from hdr[1] (main-road span count, == original
     * g_trackTotalSpanCount), NOT the inflated s_span_count. */
    if (g_td5.drag_race_enabled && td5_track_drag_applied_repeats()) {
        /* [DRAG DISTANCE 2026-06-30] The LENGTHENED drag strip's spans run past the
         * original main-road count (hdr[1] ~300), so dividing by hdr[1] wrapped the
         * player's span back to ~0 before it ever reached the relocated finish (~438)
         * — the race never ended. apply_length updates track_span_ring_length (not
         * hdr[1]), so use the extended ring here. Drag is point-to-point, so there is
         * no real lap wrap to preserve. */
        ring_length = (int32_t)g_td5.track_span_ring_length;
    } else if (s_strip_header) {
        ring_length = (int32_t)s_strip_header[1];
    } else {
        ring_length = (int32_t)g_td5.track_span_ring_length;
    }
    if (ring_length == 0)
        return 0; /* PORT-ONLY GUARD (KEEP): original 0x00443FC4 issues
                   * IDIV dword ptr [0x004c3d90] unconditionally and traps
                   * if g_trackTotalSpanCount==0. Upstream invariant in
                   * original is "STRIP.DAT was parsed before any actor
                   * crosses this code path" (set in LoadStripFile @
                   * 0x004444A0). Port reaches the wrap normalizer from
                   * the FRONTEND init pass (td5_game.c spawn-actor at
                   * menu enter) which runs BEFORE the strip file is
                   * bound, so the guard cannot be dropped without
                   * regressing reach analysis. */

    track_state = (int16_t *)((uint8_t *)actor + 0x80);

    /* [task#20 2026-06-13] Branch->main normalization (the rework). An actor on a
     * branch corridor (current strip span +0x80 > ring) must normalize +0x82 to
     * its PARALLEL MAIN span via the segment-remap table (TD6.exe FUN_0045d040 =
     * td5_track_branch_to_main_span), NOT the modulo wrap below — otherwise the
     * far branch index (e.g. 2163) leaks into +0x82 and the route-table reads /
     * progress / lap / checkpoint / minimap dot all read the wrong position (a
     * branch CAR then steers off garbage route bytes and vanishes, and its
     * despawn distance reads hundreds of spans off).
     *
     * [POLICE/branch-traffic 2026-06-19] Originally gated on g_active_td6_level>0,
     * but TD5 tracks (e.g. Moscow) ALSO have branch corridors with a jump table —
     * their branch cars hit the exact same bug. The real requirement is simply
     * "this track has a branch remap table" (s_jump_entries), which is parsed
     * from STRIP.DAT for TD5 and TD6 alike, so drop the TD6 gate. Main-road spans
     * (+0x80 <= ring) still fall through to the faithful modulo wrap; only actors
     * actually on a branch corridor are affected. */
    if (s_jump_entries && s_jump_entry_count > 0) {
        int raw_idx = (int)track_state[0];        /* +0x80: actual strip span */
        if (raw_idx > ring_length) {
            int mapped = td5_track_branch_to_main_span(raw_idx);
            track_state[1] = (int16_t)mapped;     /* +0x82 normalized -> main */
            {
                int acc = (int)track_state[2];    /* +0x84 accumulated -> lap */
                return acc / ring_length;
            }
        }
    }

    /* MOV AX, word ptr [ECX + 0x84] ; MOVSX EAX, AX */
    raw_span = (int32_t)track_state[2]; /* +0x84: raw accumulated span */

    /* TEST AX,AX ; JL 0x00443fd2 -- sign-extended raw_span < 0 is
     * equivalent to the 16-bit AX sign-bit test. */
    if (raw_span >= 0) {
        /* Positive branch: IDIV by g_trackTotalSpanCount, store EDX -> +0x82,
         * return EAX. */
        quotient  = raw_span / ring_length;
        remainder = raw_span % ring_length;
        track_state[1] = (int16_t)remainder; /* MOV word ptr [ECX + 0x82], DX */
        return (int)quotient;
    } else {
        /* Negative branch: IDIV by ring_length, then ADD EDX, ring_length,
         * store DX. NO subsequent bounds clamp -- if remainder is 0 (raw is
         * an exact negative multiple), DX ends up == ring_length and is
         * stored truncated to 16-bit. */
        quotient  = raw_span / ring_length;
        remainder = raw_span % ring_length;
        remainder += ring_length;
        track_state[1] = (int16_t)remainder; /* MOV word ptr [ECX + 0x82], DX */
        return (int)quotient;
    }
}

/* ========================================================================
 * Segment Boundary Remapping (0x443FF0 ResolveActorSegmentBoundary)
 *
 * Verbatim port of ResolveActorSegmentBoundary @ 0x00443FF0 in TD5_d3d.exe.
 * Caller in original: RecycleTrafficActorFromQueue @ 0x004353B0 (only xref).
 *
 * Listing layout (from 0x00443FF0 disassembly, pool9 2026-05-14):
 *   - g_trackStripBlobAliasJunction   = pointer to STRIP.DAT blob (== s_strip_blob).
 *   - [strip + 0x04] = main-road span count (hdr[1], == ring_length).
 *   - [strip + 0x14] = jump_entry_count.
 *   - [strip + 0x18] = jump_entry[0] -- 3 shorts per entry, stride 6:
 *                       short[0] = segment_low  (inclusive)
 *                       short[1] = segment_high (inclusive)
 *                       short[2] = segment_anchor (remap basis)
 *
 * Behavior:
 *   1. raw = (int)(int16_t)actor[+0x80].
 *   2. If raw <= ring_length: write raw to actor[+0x82] and actor[+0x84],
 *      return. (Sentinel: no remap needed for in-ring spans.)
 *   3. Else, scan the jump-entry table sequentially. The first entry where
 *      raw is signed-in-range [low, high] determines the remap. If no
 *      entry matches, return without writing.
 *   4. On match for entry i:
 *        new = raw + (anchor[i] - low[i])
 *      then store `new` (int16) to actor[+0x82] and actor[+0x84].
 *
 * Critical fidelity points vs prior port (resolve_segment_boundary, unused):
 *   - Source field is the RAW span at +0x80 (track_state[0]), not the
 *     normalized span at +0x82.
 *   - Compare against ring_length is on signed int values (JG semantics).
 *   - Sentinel branch writes raw -> +0x82 AND +0x84 unconditionally for
 *     the in-ring case (no early-return on missing jump table).
 *   - Match arithmetic SUBTRACTS the low boundary: it's
 *     `raw + (anchor - low)`, not `raw + remap_field`.
 *   - When the loop exits without a match, NEITHER +0x82 nor +0x84 is
 *     touched (the function simply returns).
 * ======================================================================== */

void td5_track_resolve_actor_segment_boundary(TD5_Actor *actor)
{
    int16_t *track_state;
    int     raw_span;
    int     ring_length;
    int     i;
    int     entry_count;
    uint8_t *entry_base;

    if (!actor) return;

    track_state = (int16_t *)((uint8_t *)actor + 0x80);

    /* Line: MOVSX EDX, word ptr [EBX + 0x80] -> sign-extended raw span. */
    raw_span = (int)track_state[0];

    /* Original reads [g_trackStripBlobAliasJunction + 0x04] = hdr[1] = main-road ring length.
     * In the port, hdr[1] is mirrored at g_td5.track_span_ring_length and
     * also lives at s_strip_header[1] if the header pointer is bound. We
     * prefer the runtime ring_length since the original's [+0x04] is
     * exactly that value (s_span_count is the port's inflated physical
     * count and does NOT match the original [+0x04]). */
    if (s_strip_header) {
        ring_length = (int)s_strip_header[1];
    } else {
        ring_length = g_td5.track_span_ring_length;
    }

    /* JG 0x0044401d == "raw > ring_length -> fall through to scan",
     * the fallthrough taken when "raw <= ring_length" writes raw to
     * +0x82/+0x84 and returns. */
    if (raw_span <= ring_length) {
        track_state[1] = (int16_t)raw_span; /* +0x82 */
        track_state[2] = (int16_t)raw_span; /* +0x84 */
        return;
    }

    /* Out-of-ring: scan jump table. ESI = [EDI + 0x14] = jump_entry_count.
     * If count <= 0 the loop is skipped and the function returns without
     * writing (XOR EAX,EAX; JLE 0x00444069). */
    entry_count = s_jump_entry_count;
    entry_base  = s_jump_entries;
    if (entry_count <= 0 || !entry_base)
        return;

    /* ECX = EDI + 0x1a initially. puVar3[-1] = entry.low (signed short),
     * puVar3[ 0] = entry.high (signed short). Compare semantics: JL on
     * "raw < low" or JG on "high < raw" => keep scanning. Both are signed
     * (the LEA / MOVZX / MOVSX dance produces zero-extended shorts that
     * are then signed-compared as 32-bit). */
    for (i = 0; i < entry_count; i++) {
        const int16_t *entry = (const int16_t *)(entry_base + i * 6);
        int low    = (int)(uint16_t)entry[0];
        int high   = (int)(uint16_t)entry[1];
        int anchor = (int)(int16_t)entry[2];

        /* Equivalent to the disassembly's:
         *   JL (raw < low)  -> next
         *   JLE (raw > high) inverse -> if (high < raw) next
         *   else: MATCH (fallthrough to remap block) */
        if (raw_span < low) continue;
        if (high < raw_span) continue;

        /* MATCH at index i. Compute the remap:
         *   AX = [EDI + i*6 + 0x1c]    ; anchor (third short of entry)
         *   AX-= [EDI + i*6 + 0x18]    ; low    (first short of entry)
         *   AX+= raw_span
         * Store AX (16-bit truncation) to +0x82 and +0x84. */
        int new_span = (anchor - low) + raw_span;
        if (i < s_cmap_n && s_cmap[i].n > 0)                    /* [R1016 K] */
            new_span = anchor + (int)s_cmap[i].off[raw_span - low];
        track_state[1] = (int16_t)new_span; /* +0x82 */
        track_state[2] = (int16_t)new_span; /* +0x84 */
        return;
    }
    /* Loop exhausted with no match: original returns without touching
     * +0x82/+0x84 (POP EDI/ESI/EBP/EBX; RET at 0x00444069). */
}

/* Circuit checkpoint and lap tracking removed from this module.
 * Canonical implementation: advance_pending_finish_state() in td5_game.c
 * (ported from CheckRaceCompletionState @ 0x00409E80). */

/* ========================================================================
 * Signed Spline Position (0x434670 ComputeSplinePosition)
 *
 * Computes the signed distance along the track between two span vertices.
 * Used by the AI routing system to determine forward progress magnitude
 * along a spline segment.
 *
 * The function interpolates between the current span vertex and the next
 * span vertex based on the difference between segment_distance and
 * route_lane, then returns the magnitude with sign indicating direction.
 *
 * Parameters:
 *   span_index       - index into the span array
 *   segment_distance - position parameter along span
 */

/* ========================================================================
 * ComputeTrackSpanProgress (0x004345B0)
 *
 * Projects the actor's 24.8 world position onto the span's longitudinal
 * axis (right_vertex_index → right_vertex_index + lane_count + type_offset).
 * Returns packed int64: low32 = 8-bit normalised progress (0-255 per span),
 * high32 = remainder. Uses right_vertex_index (span+0x06), NOT left (span+0x04).
 * [CONFIRMED @ 0x004345B0]
 * ======================================================================== */
int64_t td5_track_compute_span_progress(int span_index, const int32_t *actor_pos)
{
    const TD5_StripSpan *sp;
    int start_vi, end_vi, type_offset, lane_count;
    const TD5_StripVertex *v_start, *v_end;
    int start_x, start_z, end_x, end_z, dX, dZ, span_len;
    int ax, az, rel_x, rel_z, dot, scaled;

    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];

    /* [CONFIRMED @ 0x004345E0] base vertex = *(uint16*)(span + 0x06) = right_vertex_index */
    start_vi    = (int)(uint16_t)sp->right_vertex_index;
    /* [CONFIRMED @ 0x004345E4: `[EDX*8 + 0x473c6c]` reads COL 1 of the table,
     * not col 0 that SampleTrackTargetPoint reads.  Col 1 has non-zero
     * values only at types 5/6/7. */
    type_offset = (int)k_target_vertex_offsets[(int)sp->span_type][1];
    lane_count  = span_lane_count(sp);
    end_vi      = start_vi + lane_count + type_offset;

    v_start = vertex_at(start_vi);
    v_end   = vertex_at(end_vi);
    if (!v_start || !v_end) return 0;

    start_x = (int)(int16_t)v_start->x;
    start_z = (int)(int16_t)v_start->z;  /* psVar2[2] = int16 at offset +4 [CONFIRMED] */
    end_x   = (int)(int16_t)v_end->x;
    end_z   = (int)(int16_t)v_end->z;

    dX = end_x - start_x;
    dZ = end_z - start_z;

    /* Span length via sqrt [CONFIRMED @ 0x00434602: FILD/FSQRT/__ftol].
     * Orig uses x87 FPU 80-bit precision then truncates via __ftol. Port
     * originally used sqrtf (32-bit float) which lost precision on edge
     * cases — at Moscow span 111 this produced port_progress=94 vs orig=95
     * (1-unit divergence cascading to bias delta and target_angle delta and
     * RS_LEFT_DEVIATION=35 per-tick cascade re-fire). Switching to sqrt
     * (64-bit double) closes the precision gap. */
    span_len = (int)sqrt((double)(dX * dX + dZ * dZ));
    if (span_len == 0) return 0;

    ax = FP_TRUNC(actor_pos[0]);  /* strip 24.8 FP to integer world [CONFIRMED @ 0x00434631] */
    az = FP_TRUNC(actor_pos[2]);

    /* rel pos = actor - span_origin - start_vertex [CONFIRMED @ 0x00434631-0x0043463a] */
    rel_x = ax - (int)sp->origin_x - start_x;
    rel_z = az - (int)sp->origin_z - start_z;

    dot = rel_z * dZ + rel_x * dX;

    /* Two-stage normalisation: (dot/len)<<8 then /len [CONFIRMED @ 0x0043465d] */
    scaled = FP_SCALE((dot / span_len));
    return ((int64_t)(scaled % span_len) << 32) | (uint32_t)(scaled / span_len);
}

/* ========================================================================
 * ComputeSignedTrackOffset (0x00434670)
 *
 * Returns the signed world-unit lateral distance between the actor's 8-bit
 * progress value and the route byte (target lateral position).
 * Negative when progress < route_byte (actor is inward of target).
 * [CONFIRMED @ 0x00434670]
 * ======================================================================== */
int32_t td5_track_compute_signed_offset(int span_index, int progress, int route_byte)
{
    const TD5_StripSpan *sp;
    int start_vi, end_vi, type_offset, lane_count;
    const TD5_StripVertex *v_start, *v_end;
    int start_x, start_z, end_x, end_z;
    int delta, dX_sc, dZ_sc, len, v;

    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];

    /* Same vertex pair as ComputeTrackSpanProgress [CONFIRMED @ 0x00434680-0x004346b8] */
    start_vi    = (int)(uint16_t)sp->right_vertex_index;
    /* [CONFIRMED @ 0x004346A3: `[EDX*8 + 0x473c6c]` reads COL 1 of the table.
     * Non-zero values only at types 5/6/7. */
    type_offset = (int)k_target_vertex_offsets[(int)sp->span_type][1];
    lane_count  = span_lane_count(sp);
    end_vi      = start_vi + lane_count + type_offset;

    v_start = vertex_at(start_vi);
    v_end   = vertex_at(end_vi);
    if (!v_start || !v_end) return 0;

    start_x = (int)(int16_t)v_start->x;
    start_z = (int)(int16_t)v_start->z;
    end_x   = (int)(int16_t)v_end->x;
    end_z   = (int)(int16_t)v_end->z;

    delta = progress - route_byte;

    /* Signed >>8 with rounding [CONFIRMED @ 0x004346ca-0x004346ed] */
    v = (end_x - start_x) * delta;
    dX_sc = FP_TRUNC((v + ((v >> 31) & 0xFF)));
    v = (end_z - start_z) * delta;
    dZ_sc = FP_TRUNC((v + ((v >> 31) & 0xFF)));

    /* sqrt: use double precision to match orig FPU 80-bit truncation
     * (same precision issue as in compute_span_progress). */
    len = (int)sqrt((double)(dX_sc * dX_sc + dZ_sc * dZ_sc));

    /* Sign from comparison [CONFIRMED @ 0x004346f5] */
    {
        int32_t ret_val = (progress < route_byte) ? -len : len;
#ifndef TD5RE_RELEASE
#endif
        return ret_val;
    }
}

/* ========================================================================
 * SampleTrackTargetPoint (0x434800)
 *
 * Computes world-space XZ position for AI look-ahead by interpolating
 * between strip left/right vertices using route_byte (0-255), then
 * applying a perpendicular lateral_bias offset.
 *
 * [CONFIRMED @ 0x434800-0x4348F1]
 * ======================================================================== */

int td5_track_sample_target_point(int span_index, int route_byte,
                                   int *out_x, int *out_z, int lateral_bias)
{
    const TD5_StripSpan *sp;
    TD5_StripVertex *v_left, *v_right;
    int lane_count;
    int type_offset;

    if (out_x) *out_x = 0;
    if (out_z) *out_z = 0;

    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];

    /* No span_type filter — original SampleTrackTargetPoint @ 0x00434800
     * has no such early-out. The previous port version returned 0 for
     * span_type 9/10 (causing the AI caller to SKIP the entire target-angle
     * update and keep last tick's stale value). When the AI's spawn target
     * span lands on a type-9/10 span (Moscow start spans on RIGHT.TRK can
     * be 9/10 per the agent's k_target_vertex_offsets table audit), the
     * port produced delta=-10 vs original delta=-101 at tick 1, a 10×
     * geometric difference that translates into stuck-in-the-floating-
     * wmask=0 state by span ~430. [CONFIRMED via Ghidra audit of
     * 0x00434800-0x004348FB: no span_type filter; reads
     * k_target_vertex_offsets[span_type] for any type 0..11 without
     * branching out.] */

    /* Lane count from geometry metadata (low nibble of byte +0x03).
     * Original reads the raw nibble with no clamp [CONFIRMED @ 0x00434836:
     * `pbVar1[3] & 0xf`] — do not clamp to >=1 here. */
    lane_count = span_lane_count(sp);

    /* Span-type vertex offset [CONFIRMED @ 0x00434836: DAT_00473c68].
     * This is the AI-target-point table, distinct from the spawn/ground-snap
     * k_quad_vertex_offsets (DAT_00474E40). */
    type_offset = 0;
    if (sp->span_type >= 0 && sp->span_type < 12)
        type_offset = k_target_vertex_offsets[sp->span_type][0];

    /* Two-vertex lookup [CONFIRMED @ 0x00434803-0x00434862]
     * left  = vertex_table[left_vertex_index]
     * right = vertex_table[left_vertex_index + type_offset + lane_count] */
    v_left  = vertex_at((int)sp->left_vertex_index);
    v_right = vertex_at((int)sp->left_vertex_index + type_offset + lane_count);
    if (!v_left || !v_right)
        return 0;

    /* World-space base coordinates [CONFIRMED @ 0x43483D] */
    int32_t left_x  = (int32_t)v_left->x  + sp->origin_x;
    int32_t left_z  = (int32_t)v_left->z  + sp->origin_z;
    int32_t right_x = (int32_t)v_right->x + sp->origin_x;
    int32_t right_z = (int32_t)v_right->z + sp->origin_z;

    /* Route-byte interpolation (24.8 output) [CONFIRMED @ 0x434868-0x43489D]
     * result = (right - left) * route_byte + left * 0x100 */
    int32_t result_x = (right_x - left_x) * route_byte + left_x * 0x100;
    int32_t result_z = (right_z - left_z) * route_byte + left_z * 0x100;

    /* Perpendicular lateral offset [CONFIRMED @ 0x434883-0x4348F1].
     *
     * Builds an int16 tangent vector then applies the bias along it. The
     * tangent is computed via ConvertFloatVec4ToShortAngles @ 0x0042CDB0,
     * which normalises to length 4096 using x87 80-bit precision for
     * sqrt + divide. The first output (tan_x) is computed at 80-bit
     * precision; the scale is then truncated to 32-bit float (FST) and
     * reused for the second output (tan_z) at 32-bit precision.
     *
     * Bias is applied along the (left->right) edge tangent itself — the
     * rail-crossing edge IS the lateral axis of the lane. Original step 6
     * builds `local_8 = {(short)(Rx-Lx), 0, (short)(Rz-Lz)}` (the edge
     * vector); step 7 calls ConvertFloatVec4ToShortAngles which scales
     * by 4096/mag (no rotation); step 8 applies
     *   `out[0] += (local_8[0]*bias)>>12 << 8` (along +dx).
     */
    if (lateral_bias != 0) {
        int32_t edge_dx = (int16_t)(right_x - left_x);
        int32_t edge_dz = (int16_t)(right_z - left_z);

        /* Mirror ConvertFloatVec4ToShortAngles' two-precision scale:
         *   scale_hi = 4096.0 / sqrt(double(fex² + fez²))  [80-bit equiv]
         *   scale_lo = (float)scale_hi                     [32-bit FST]
         * tan_x uses scale_hi (first __ftol from 80-bit ST(0));
         * tan_z uses scale_lo (FLD of 32-bit FST value, second __ftol).
         * [CONFIRMED @ 0x0042CE03 FST + 0x0042CE10 FLD reload]. */
        double  fex_d = (double)edge_dx;
        double  fez_d = (double)edge_dz;
        double  mag_sq_d = fex_d * fex_d + fez_d * fez_d;
        if (mag_sq_d > 0.25) {
            double scale_hi = 4096.0 / sqrt(mag_sq_d);
            float  scale_lo = (float)scale_hi;
            int16_t tan_x = (int16_t)(int32_t)(scale_hi * fex_d);
            int16_t tan_z = (int16_t)(int32_t)((float)(scale_lo * (float)edge_dz));

            /* Apply bias with fixed-point 4.12 multiply and rounding
             * [CONFIRMED @ 0x4348B1-0x4348F1] */
            int32_t off_x = (int32_t)tan_x * lateral_bias;
            int32_t off_z = (int32_t)tan_z * lateral_bias;
            /* Signed rounding: (val + (CDQ(val) & 0xFFF)) >> 12 */
            off_x = (off_x + ((off_x >> 31) & 0xFFF)) >> 12;
            off_z = (off_z + ((off_z >> 31) & 0xFFF)) >> 12;
            result_x += off_x * 0x100;
            result_z += off_z * 0x100;
        }
    }

    if (out_x) *out_x = result_x;
    if (out_z) *out_z = result_z;

#ifndef TD5RE_RELEASE
#endif
    return 1;
}

/* Returns the left-rail and right-rail world points (track integer coords, NOT
 * 24.8 FP) that td5_track_sample_target_point uses for its route_byte
 * interpolation and lateral-bias axis. A smart-AI caller that measures a
 * lateral target against THIS frame and then converts it to a lateral_bias is
 * guaranteed to share the same orientation/sign as the bias consumer above —
 * unlike td5_track_get_span_edges, which keys off right_vertex_index and can
 * be oriented differently. Returns 0 if the span/vertices are unusable. */
int td5_track_get_span_route_frame(int span_index, int *lx, int *lz,
                                   int *rx, int *rz)
{
    const TD5_StripSpan *sp;
    TD5_StripVertex *v_left, *v_right;
    int lane_count, type_offset;

    if (lx) *lx = 0;
    if (lz) *lz = 0;
    if (rx) *rx = 0;
    if (rz) *rz = 0;
    if (!s_span_array || !s_vertex_table ||
        span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];
    lane_count = span_lane_count(sp);
    type_offset = 0;
    if (sp->span_type >= 0 && sp->span_type < 12)
        type_offset = k_target_vertex_offsets[sp->span_type][0];

    v_left  = vertex_at((int)sp->left_vertex_index);
    v_right = vertex_at((int)sp->left_vertex_index + type_offset + lane_count);
    if (!v_left || !v_right)
        return 0;

    if (lx) *lx = (int32_t)v_left->x  + sp->origin_x;
    if (lz) *lz = (int32_t)v_left->z  + sp->origin_z;
    if (rx) *rx = (int32_t)v_right->x + sp->origin_x;
    if (rz) *rz = (int32_t)v_right->z + sp->origin_z;
    return 1;
}

/* ========================================================================
 * Target-span junction remap
 * Port of the walker inside UpdateActorTrackBehavior @
 * 0x00435180-0x00435260. Only runs when actor's route_ptr != LEFT.TRK
 * (LEFT is the canonical route that uses linear span advance).
 * ======================================================================== */
int td5_track_apply_target_span_remap(int lin_span, int is_canonical_route)
{
    /* Wrap lin into [0, span_count). Mirrors original's JL/SUB at 0x004351F2. */
    int target_span;
    int lin;
    int i;

    if (s_span_count <= 0) return lin_span;

    lin = lin_span;
    if (lin >= s_span_count) lin -= s_span_count;
    if (lin < 0) lin += s_span_count;
    target_span = lin;

    /* Canonical (LEFT) route skips the walker — linear advance only. */
    if (is_canonical_route) return target_span;

    if (!s_jump_entries || s_jump_entry_count <= 0) return target_span;

    for (i = 0; i < s_jump_entry_count; ++i) {
        /* [CONFIRMED @ 0x00435218] walker field layout (stride 6, per entry):
         *   u16 remap_dst           at +0
         *   u16 remap_end_exclusive at +2
         *   u16 range_lo            at +4
         * DO NOT confuse with the port's other walkers at td5_track.c:2013 and
         * td5_track.c:2829 which (currently) treat +0 as start-of-range — those
         * are separate code paths for branch-return handling; this walker uses
         * the authoritative Ghidra-confirmed layout for AI target remapping. */
        const uint8_t *entry = s_jump_entries + i * 6;
        uint32_t remap_dst     = *(const uint16_t *)(entry + 0);
        uint32_t remap_end_exc = *(const uint16_t *)(entry + 2);
        uint32_t range_lo      = *(const uint16_t *)(entry + 4);
        int len = (int)remap_end_exc - (int)remap_dst;
        int range_hi;
        int cand;

        if (len <= 0) continue;
        range_hi = (int)range_lo + len - 1;

        if (i < s_cmap_n && s_cmap[i].n > 0) {                  /* [R1016 K] */
            range_hi = (int)range_lo + s_cmap[i].m - 2;
            if (lin < (int)range_lo || lin > range_hi) continue;
            target_span = (int)remap_dst + (int)s_cmap[i].first_k[lin - (int)range_lo];
            break;
        }
        if (lin < (int)range_lo || lin > range_hi) continue;

        cand = ((int)remap_dst - (int)range_lo) + lin;
        if (cand != -1) target_span = cand;
        /* Original breaks on first range match regardless of cand sentinel. */
        break;
    }

    return target_span;
}

/* [round Z ZA] TD6 branch exit route byte (PORT-ONLY, TD6 tracks).
 * The AI reads its lane byte from the route table at the MAIN row it is level with
 * (UpdateActorTrackBehavior 0x00434FE0). Stock TD5 RIGHT.TRK carries the branch's own
 * line in those rows; the TD6 tables carry only the main road (spline laneB), so a
 * car in the last four spans of a branch, aiming past the exit onto the main road,
 * got a main-road byte. This gives the byte at the branch MOUTH instead: the centre
 * of the far edge of the branch's type-10 exit span, projected onto main_span's
 * sampler rails (left = vtx[lv], right = vtx[lv + type_off + lanes], as in
 * td5_track_sample_target_point). Jump record layout as the walker above:
 * u16 dst, u16 end, u16 range_lo. */
int td5_track_td6_branch_mouth_rb(int branch_span, int main_span, int fallback)
{
    int i, e = -1;
    if (!s_span_array || !s_jump_entries || s_jump_entry_count <= 0) return fallback;
    if (branch_span < 0 || branch_span >= s_span_count || main_span < 0 || main_span >= s_span_count)
        return fallback;
    for (i = 0; i < s_jump_entry_count; ++i) {
        const uint8_t *entry = s_jump_entries + i * 6;
        int dst = (int)*(const uint16_t *)(entry + 0);
        int end = (int)*(const uint16_t *)(entry + 2);
        int k;
        if (branch_span < dst || branch_span > end) continue;
        for (k = end; k >= dst; --k)
            if (k < s_span_count && s_span_array[k].span_type == 10) { e = k; break; }
        break;
    }
    if (e < 0) return fallback;
    {
        const TD5_StripSpan *se = &s_span_array[e];
        const TD5_StripSpan *sm = &s_span_array[main_span];
        int ne = span_lane_count(se), nm = span_lane_count(sm);
        int toff = (sm->span_type < 12) ? k_target_vertex_offsets[sm->span_type][0] : 0;
        TD5_StripVertex *fl = vertex_at((int)se->right_vertex_index);
        TD5_StripVertex *fr = vertex_at((int)se->right_vertex_index + ne);
        TD5_StripVertex *ml = vertex_at((int)sm->left_vertex_index);
        TD5_StripVertex *mr = vertex_at((int)sm->left_vertex_index + toff + nm);
        double px, pz, lx, lz, ex, ez, ww, u;
        int rb;
        if (!fl || !fr || !ml || !mr) return fallback;
        px = 0.5 * ((double)fl->x + (double)fr->x) + (double)se->origin_x;
        pz = 0.5 * ((double)fl->z + (double)fr->z) + (double)se->origin_z;
        lx = (double)ml->x + (double)sm->origin_x;  lz = (double)ml->z + (double)sm->origin_z;
        ex = (double)mr->x + (double)sm->origin_x - lx;
        ez = (double)mr->z + (double)sm->origin_z - lz;
        ww = ex * ex + ez * ez;
        if (ww < 1.0) return fallback;
        u = ((px - lx) * ex + (pz - lz) * ez) / ww;
        rb = (int)(u * 256.0 + 0.5);
        if (rb < 16)  rb = 16;     /* keep the aim off the rails */
        if (rb > 240) rb = 240;
        return rb;
    }
}

/* [round Z ZA] heading of a TD6 branch at branch_span, as the converter's heading byte
 * (convert_td6_tracks.py heading_byte: centre of the left/right rail vertices, tangent
 * over +-3 spans) but kept inside the branch [dst, end] so it never reads the main road. */
static int za_span_centre(int i, double *x, double *z)
{
    const TD5_StripSpan *sp = &s_span_array[i];
    TD5_StripVertex *l = vertex_at((int)sp->left_vertex_index);
    TD5_StripVertex *r = vertex_at((int)sp->right_vertex_index);
    if (!l || !r) return 0;
    *x = 0.5 * ((double)l->x + (double)r->x) + (double)sp->origin_x;
    *z = 0.5 * ((double)l->z + (double)r->z) + (double)sp->origin_z;
    return 1;
}
int td5_track_td6_branch_heading(int branch_span)
{
    int i;
    if (!s_span_array || !s_jump_entries || s_jump_entry_count <= 0) return -1;
    if (branch_span < 0 || branch_span >= s_span_count) return -1;
    for (i = 0; i < s_jump_entry_count; ++i) {
        const uint8_t *entry = s_jump_entries + i * 6;
        int dst = (int)*(const uint16_t *)(entry + 0);
        int end = (int)*(const uint16_t *)(entry + 2);
        int a, b;
        double ax, az, bx, bz, h;
        if (branch_span < dst || branch_span > end) continue;
        if (end >= s_span_count) end = s_span_count - 1;
        a = branch_span - 3; if (a < dst) a = dst;
        b = branch_span + 3; if (b > end) b = end;
        if (b <= a) return -1;
        if (!za_span_centre(a, &ax, &az) || !za_span_centre(b, &bx, &bz)) return -1;
        if (bx == ax && bz == az) return -1;
        h = atan2(bx - ax, bz - az) * (4096.0 / (2.0 * 3.14159265358979323846));
        return ((int)floor(h + 0.5)) & 0xFFF;
    }
    return -1;
}

/* [round Z ZA] see td5_track.h. target_span must lie on a branch (a jump record's [dst, end]).
 * A car ON that branch checks the edges raw+1..target_span; a car still on the MAIN road (its
 * aim already remapped into the branch, 0x00434FE0) checks dst..target_span, dst's near edge
 * being the branch mouth. Anything else is reported clear. */
int td5_track_td6_branch_sight(int raw, int target_span, int32_t ax, int32_t az, int32_t tx, int32_t tz)
{
    int i, j, dst = -1, end = -1;
    double px, pz, qx, qz;
    if (!s_span_array || !s_jump_entries || s_jump_entry_count <= 0) return -1;
    int first, last;
    const int ring = g_td5.track_span_ring_length;
    if (raw < 0 || raw >= s_span_count || target_span < 0 || target_span >= s_span_count) return -1;
    /* the record holding the aim, or (aim already on the main road) the one holding the car */
    const int key = (target_span > ring) ? target_span : raw;
    for (i = 0; i < s_jump_entry_count; ++i) {
        const uint8_t *entry = s_jump_entries + i * 6;
        dst = (int)*(const uint16_t *)(entry + 0);
        end = (int)*(const uint16_t *)(entry + 2);
        if (key >= dst && key <= end) break;
    }
    if (i >= s_jump_entry_count) return -1;
    last = target_span;
    if (target_span <= ring) {
        /* leaving: the aim is on the main road past the exit. Check the branch edges up to
         * the mouth, the far edge of the type-10 exit span (= the near edge of the next one). */
        int k, e = -1;
        if (raw < dst || raw > end) return -1;
        for (k = end; k >= dst; --k) if (s_span_array[k].span_type == 10) { e = k; break; }
        if (e < 0 || e + 1 > end) return -1;
        last = e + 1;
        first = raw + 1;
    } else if (raw >= dst && raw <= end) first = raw + 1;        /* on the branch */
    else if (raw < dst && raw <= ring) first = dst;                /* approaching it */
    else return -1;
    if (last < first) return -1;
    if (last - first > 8) last = first + 8;
    px = (double)ax / 256.0; pz = (double)az / 256.0;
    qx = (double)tx / 256.0; qz = (double)tz / 256.0;
    for (j = first; j <= last; ++j) {
        const TD5_StripSpan *sp = &s_span_array[j];
        int n = span_lane_count(sp);
        TD5_StripVertex *l = vertex_at((int)sp->left_vertex_index);
        TD5_StripVertex *r = vertex_at((int)sp->left_vertex_index + n);
        double lx, lz, ex, ez, dx, dz, den, t, u;
        if (!l || !r || n <= 0) return -1;
        lx = (double)l->x + (double)sp->origin_x; lz = (double)l->z + (double)sp->origin_z;
        ex = (double)r->x + (double)sp->origin_x - lx; ez = (double)r->z + (double)sp->origin_z - lz;
        dx = qx - px; dz = qz - pz;
        den = dx * ez - dz * ex;                    /* segment p + t d  vs  edge l + u e */
        if (den > -1e-6 && den < 1e-6) return j;
        t = ((lx - px) * ez - (lz - pz) * ex) / den;
        u = ((lx - px) * dz - (lz - pz) * dx) / den;
        if (t < 0.0 || t > 1.0001 || u < 0.05 || u > 0.95) return j;
    }
    return -1;
}

/* ========================================================================
 * Signed spline distance — forwarder to td5_track_compute_signed_offset
 *
 * Both `td5_track_compute_spline_position` and `td5_track_compute_signed_offset`
 * port the same listing function 0x00434670 ComputeSignedTrackOffset. The
 * older `compute_spline_position` implementation had three divergences:
 *   1. used `span_height_offset(sp)` (high nibble of byte+3) instead of
 *      the type_offset table at 0x473c6c (col 1 of k_target_vertex_offsets);
 *   2. clamped lane_count to >=1 (listing has no clamp);
 *   3. used td5_isqrt (integer sqrt) instead of sqrt((double)) — listing
 *      uses FILD/FSQRT/__ftol on the 32-bit mag_sq, giving x87 80-bit
 *      precision then truncating.
 *
 * The newer `compute_signed_offset` is byte-faithful to the listing. Both
 * call sites in td5_ai.c pass the same listing arguments (param_2 =
 * "segment_distance"/"progress", param_3 = "route_lane"/"route_byte").
 * Forwarder eliminates the duplicate while preserving the public ABI.
 * ======================================================================== */

int32_t td5_track_compute_spline_position(int span_index, int segment_distance,
                                           int route_lane)
{
    return td5_track_compute_signed_offset(span_index, segment_distance, route_lane);
}

/* ========================================================================
 * Track Lighting (0x430150 / 0x42CE90)
 *
 * Per-vehicle zone-driven 3-light + ambient basis. Implementation moved to
 * td5_render_apply_track_lighting() in td5_render.c (2026-04-23): the prior
 * skeleton in this file used wrong struct offsets, was never wired to a
 * populated zone table, and wrote to a parallel set of globals that the
 * mesh-vertex-lighting pass did not read. The new code reuses the per-track
 * zone array generated in td5_light_zones_table.inc and writes directly to
 * s_light_dirs[]/s_ambient_intensity which the renderer already consumes.
 * ======================================================================== */

/* ========================================================================
 * Traffic Bus FIFO (0x435930 / 0x435310)
 *
 * TRAFFIC.BUS is a FIFO queue of 4-byte spawn records. The cursor
 * advances forward for spawning and wraps to provide continuous traffic.
 * ======================================================================== */

void td5_track_init_traffic_from_queue(void)
{
    int slot;

    if (!s_traffic_bus || s_traffic_bus_count <= 0)
        return;

    if (!g_td5.traffic_enabled)
        return;

    s_traffic_cursor = 0;

    /* Spawn initial traffic actors into slots 6-11 */
    for (slot = 0; slot < TRAFFIC_MAX_SLOTS; slot++) {
        TD5_TrafficBusEntry *entry;
        int cursor;

        /* Find the next valid entry (skip sentinels) */
        cursor = s_traffic_cursor;
        while (cursor < s_traffic_bus_count) {
            entry = &s_traffic_bus[cursor];
            if (entry->span_index == -1) {
                /* End sentinel: wrap around to beginning */
                cursor = 0;
                if (cursor == s_traffic_cursor)
                    break; /* Avoid infinite loop */
                continue;
            }
            break;
        }

        if (cursor >= s_traffic_bus_count)
            break;

        entry = &s_traffic_bus[cursor];

        /* The actual actor spawning would:
         * 1. Place the actor at the span_index position
         * 2. Set sub_lane_index to entry->lane
         * 3. If flags & 1: add 0x80000 to heading (oncoming)
         * 4. Call InitActorTrackSegmentPlacement
         * 5. Call ResetVehicleActorState
         *
         * Traffic actor slot = TRAFFIC_SLOT_BASE + slot */

        s_traffic_cursor = cursor + 1;
        if (s_traffic_cursor >= s_traffic_bus_count)
            s_traffic_cursor = 0;
    }
}


/* ========================================================================
 * Route Loading (LEFT.TRK / RIGHT.TRK)
 *
 * Each route file is a byte array, 3 bytes per span:
 *   [0] = lateral offset (0x00-0xFF = left-to-right)
 *   [1] = heading byte
 *   [2] = reserved
 * ======================================================================== */

int td5_track_load_routes(const void *left_data, size_t left_size,
                           const void *right_data, size_t right_size)
{
    /* [DRAG UAF FIX 2026-07-21] Defer freeing the PREVIOUS race's route buffers
     * until AFTER the new tables are installed and td5_ai_set_route_tables()'s
     * refresh has run. Freeing them up front is a use-after-free: the refresh
     * (td5_ai_refresh_route_state_slot PATH 2b, td5_ai.c:1571) leaves
     * rs[RS_ROUTE_TABLE_PTR] pointing at the previous race's buffer and
     * dereferences it at td5_ai.c:1650. On normal levels the freed page stays
     * mapped (garbage read, no fault), but the drag-extend path mallocs/frees
     * LARGE buffers that get individually unmapped -> hard fault (0xC0000005)
     * when two consecutive drag-level loads occur (drag game_type leaking onto
     * a non-drag track + traffic/cops raising the active-slot count). Building
     * the new buffers first and freeing the old ones LAST keeps the page mapped
     * while the premature refresh reads the SAME bytes (free() doesn't zero
     * memory), so golden traces are byte-identical. */
    uint8_t *old_left  = s_route_left;
    uint8_t *old_right = s_route_right;

    /* Detach the globals from the old allocations WITHOUT freeing them yet; the
     * new buffers are built from scratch below. */
    s_route_left = NULL;
    s_route_right = NULL;
    s_route_left_size = 0;
    s_route_right_size = 0;
    td5_ai_set_route_tables(NULL, 0, NULL, 0);

    /* Load LEFT.TRK */
    if (left_data && left_size > 0) {
        s_route_left = (uint8_t *)malloc(left_size);
        if (!s_route_left) {
            free(old_left);
            free(old_right);
            return 0;
        }
        memcpy(s_route_left, left_data, left_size);
        s_route_left_size = left_size;
    }

    /* Load RIGHT.TRK */
    if (right_data && right_size > 0) {
        s_route_right = (uint8_t *)malloc(right_size);
        if (!s_route_right) {
            free(s_route_left);
            s_route_left = NULL;
            s_route_left_size = 0;
            td5_ai_set_route_tables(NULL, 0, NULL, 0);
            free(old_left);
            free(old_right);
            return 0;
        }
        memcpy(s_route_right, right_data, right_size);
        s_route_right_size = right_size;
    }

    /* [DRAG LENGTHEN 2026-06-29] The drag route (LEFT/RIGHT.TRK) is SHORTER than
     * the strip (~239 spans vs 301+), so the walker reaches the route end and the
     * car physically can't drive to a finish placed beyond it (the LONG/EPIC
     * options, and EPIC's repeated spans). Extend BOTH route tables to cover the
     * whole (possibly lengthened) strip by repeating a steady mid-strip straight
     * entry — the drag strip is uniform, so every route entry is the same
     * centred/straight value. Runs after load_strip (which set s_span_count), so
     * the strip length is already final here. */
    if (g_td5.drag_race_enabled && s_span_count > 0) {
        int want = s_span_count;
        int sidx;
        uint8_t **tbl[2]   = { &s_route_left, &s_route_right };
        size_t  *tsz[2]    = { &s_route_left_size, &s_route_right_size };
        for (sidx = 0; sidx < 2; sidx++) {
            uint8_t *old = *tbl[sidx];
            int have = (int)(*tsz[sidx] / 3);
            if (!old || have >= want) continue;
            {
                int tmpl = (have > 8) ? (have / 2) : 0;   /* mid-strip steady entry */
                uint8_t *nw = (uint8_t *)malloc((size_t)want * 3);
                int s;
                if (!nw) continue;
                memcpy(nw, old, *tsz[sidx]);
                for (s = have; s < want; s++) {
                    nw[s * 3 + 0] = old[tmpl * 3 + 0];
                    nw[s * 3 + 1] = old[tmpl * 3 + 1];
                    nw[s * 3 + 2] = old[tmpl * 3 + 2];
                }
                free(old);
                *tbl[sidx] = nw;
                *tsz[sidx] = (size_t)want * 3;
            }
        }
        TD5_LOG_I(LOG_TAG, "drag route extend: -> %d spans (left=%u right=%u bytes)",
                  want, (unsigned)s_route_left_size, (unsigned)s_route_right_size);
    }

    td5_ai_set_route_tables(s_route_left, s_route_left_size,
                            s_route_right, s_route_right_size);

    /* [DRAG UAF FIX 2026-07-21] The install + refresh above have finished
     * reading the previous race's buffers via the stale rs[RS_ROUTE_TABLE_PTR]
     * (PATH 2b). td5_ai_initialize_runtime re-points every slot's rs ptr at the
     * NEW tables afterwards, so the old buffers are now unreferenced -> free
     * them last. free(NULL) is a no-op on the first-ever load. */
    free(old_left);
    free(old_right);

    TD5_LOG_I(LOG_TAG, "Route data loaded: left=%u bytes right=%u bytes",
              (unsigned int)s_route_left_size, (unsigned int)s_route_right_size);

    return 1;
}


/* ========================================================================
 * [NATIVE BANNERS 2026-07-04] Geometry-detected double-sided sign panels
 *
 * Track sign/banner panels (e.g. Tokyo's "STAGE 3" overhead banners) are
 * authored as flat DOUBLE-SIDED meshes: a front quad plus a coincident,
 * reverse-wound back quad occupying the SAME model-space positions. The
 * original relied on hardware backface culling (D3D default CULL_CCW) to show
 * only the camera-facing side. The D3D11 wrapper forces CullMode=NONE globally
 * (track and car meshes have opposite winding conventions, so a single
 * hardware cull can't pick one sign), so BOTH faces rasterize at the same
 * depth and z-fight — the back face reads MIRRORED, garbling the banner text
 * ("rendering of banners is wrong in most tracks", 2026-07-04).
 *
 * The port already one-sided-culls TD6 banners via a hardcoded texture-page
 * list (k_td6_banner_pages in td5_render.c), but that returns nothing for
 * native TD5 tracks (g_active_td6_level==0). This one-shot load pass DETECTS
 * the banner pages of a native track from geometry instead of a hand list:
 * within each small MODELS.DAT mesh, any two primitives sharing the same set
 * of quantized vertex positions with OPPOSITE winding (antiparallel normals)
 * form a double-sided panel, and their texture pages are flagged.
 * clip_and_submit_polygon then applies the SAME screen-winding one-sided cull
 * (see s_banner_cull) to the flagged pages.
 *
 * Matching is PER MESH so front+back (which share the mesh origin) coincide in
 * model space exactly; no world-space / origin math is needed, and a mesh that
 * is reused across several display-list blocks can never collide with itself.
 * Only small blob meshes are scanned (banner gantries are small; the vertex
 * cap skips the big road/building meshes cheaply). TD5RE_BANNER_PAIR_CULL=0
 * disables detection entirely; the flagged page list is logged for verification.
 * ======================================================================== */
#define TD5_BANNER_PAGE_MAX 1024   /* texture-page id range for the bitset */
static uint8_t  s_native_banner_page[TD5_BANNER_PAGE_MAX / 8];
static int      s_native_banner_page_count = 0;
/* Per-page count of coincident double-sided pairs found this scan. A localized
 * overhead SIGN yields only a few (<=4 across Moscow/Tokyo); a repeated roadside
 * GUARDRAIL/BARRIER run yields many (Edinburgh page 294: 151). Used post-scan to
 * un-flag structural runs so guardrails stay two-sided. */
static uint16_t s_native_banner_pair_count[TD5_BANNER_PAGE_MAX];

/* [HAND-AUTHORED NATIVE BANNER PAGES 2026-08-10] Curated per-level list of the
 * texture pages that carry a localized double-sided overhead SIGN on a native
 * TD5 track (level = td5_asset_level_number() zip numbering, NOT the frontend
 * track index). The general geometry pair-scan below RELIABLY detects these,
 * but it is default-OFF (TD5RE_BANNER_PAIR_CULL) because it also false-flags
 * fences/guardrails on other native tracks. So the pages here are one-sided-
 * culled ALWAYS (applied before the scan's default-off early-return) — precise,
 * with no false positives. Each entry was verified by running the geometry scan
 * on that track (race.log "native banner pages: N", after fence pages are
 * excluded) plus an A/B framedump of the sign reading crisp vs mirrored.
 * Extend one row per newly-verified track/page. */
static const struct { short level, page; } k_native_banner_pages[] = {
    /* Keswick (native level 1) START gantry banner — a segmented double-sided
     * cloth (page 338, ~8 coincident pairs) that z-fought under CULL_NONE. Its
     * page is ALSO one the geometry scan's structural-run exclusion un-flags, so
     * it must be listed here to be culled at all. Keep-side needs flipping to
     * show the front "START" face (see k_native_banner_flip_pages). */ {1, 338},
    /* Blue Ridge (native level 17 = level017.zip; frontend DefaultTrack=3) START
     * gantry banner — same double-sided/CULL_NONE bleed. Scan flags exactly
     * page 156 here (fence page 228 excluded as a structural run). Default
     * keep-side reads forward "START" — NO flip needed (verified by framedump,
     * unlike Keswick). */ {17, 156},
};

int td5_track_is_native_banner_page(int page)
{
    if (page < 0 || page >= TD5_BANNER_PAGE_MAX) return 0;
    return (s_native_banner_page[page >> 3] >> (page & 7)) & 1;
}

static void native_banner_flag_page(int page)
{
    uint8_t bit;
    if (page < 0 || page >= TD5_BANNER_PAGE_MAX) return;
    bit = (uint8_t)(1u << (page & 7));
    if (!(s_native_banner_page[page >> 3] & bit)) {
        s_native_banner_page[page >> 3] |= bit;
        s_native_banner_page_count++;
    }
}

static void native_banner_unflag_page(int page)
{
    uint8_t bit;
    if (page < 0 || page >= TD5_BANNER_PAGE_MAX) return;
    bit = (uint8_t)(1u << (page & 7));
    if (s_native_banner_page[page >> 3] & bit) {
        s_native_banner_page[page >> 3] &= (uint8_t)~bit;
        if (s_native_banner_page_count > 0) s_native_banner_page_count--;
    }
}

/* Lexicographic compare of two quantized vertex positions (for canonical sort
 * so a primitive and its reverse-wound twin hash identically). */
static int banner_vlt(int64_t ax, int64_t ay, int64_t az,
                      int64_t bx, int64_t by, int64_t bz)
{
    if (ax != bx) return ax < bx;
    if (ay != by) return ay < by;
    return az < bz;
}

/* [HAND-AUTHORED NATIVE BANNER PAGES 2026-08-10] Flag the curated per-level sign
 * pages (k_native_banner_pages) for the current native track. Applied ALWAYS,
 * independent of the geometry scan: once before the TD5RE_BANNER_PAIR_CULL
 * early-return (so it works with the scan default-OFF), and once more after the
 * scan's structural-run un-flag pass (so a hand-authored page that the scan
 * would otherwise un-flag as a "barrier run" stays flagged when the scan is on).
 * Returns how many pages it flagged. */
static int native_banner_apply_hardcoded(void)
{
    int lvl = td5_asset_level_number(g_td5.track_index);
    int n = 0;
    size_t i;
    for (i = 0; i < sizeof(k_native_banner_pages) / sizeof(k_native_banner_pages[0]); i++) {
        if (k_native_banner_pages[i].level == lvl) {
            native_banner_flag_page(k_native_banner_pages[i].page);
            TD5_LOG_I("track", "native banner: hand-authored page=%d flagged (level %d)",
                      k_native_banner_pages[i].page, lvl);
            n++;
        }
    }
    return n;
}

void td5_track_scan_banner_pages(void)
{
    /* per-mesh coincident-primitive hash, reused across meshes via a
     * generation stamp (so it never has to be memset per mesh) */
    #define BANNER_HASH_SLOTS 32768u  /* pow2; >= max prim count of a 65536-vert mesh so probing never saturates */
    static uint64_t s_key[BANNER_HASH_SLOTS];
    static int16_t  s_pg [BANNER_HASH_SLOTS];
    static float    s_nx [BANNER_HASH_SLOTS];
    static float    s_ny [BANNER_HASH_SLOTS];
    static float    s_nz [BANNER_HASH_SLOTS];
    static uint32_t s_gen[BANNER_HASH_SLOTS];   /* 0 = never used; first gen is 1 */
    static uint32_t s_cur_gen = 0;

    int scanned_meshes = 0, pairs = 0;
    int dl;

    memset(s_native_banner_page, 0, sizeof(s_native_banner_page));
    memset(s_native_banner_pair_count, 0, sizeof(s_native_banner_pair_count));
    s_native_banner_page_count = 0;

    /* TD6 tracks keep the hand-authored k_td6_banner_pages list. */
    if (g_active_td6_level != 0) {
        TD5_LOG_I("track", "native banner scan: skipped (TD6 level %d uses page list)",
                  g_active_td6_level);
        return;
    }

    /* [HAND-AUTHORED NATIVE BANNER PAGES 2026-08-10] Flag the curated per-level
     * sign pages FIRST — always, regardless of the TD5RE_BANNER_PAIR_CULL knob
     * below — so e.g. Keswick's START gantry (level 1 page 338) is one-sided-
     * culled even with the geometry scan default-OFF. Precise, no fence false-
     * positives. Re-applied after the scan's un-flag pass below. */
    native_banner_apply_hardcoded();

    /* [native-banner mis-flag fix 2026-07-11] DEFAULT OFF. The geometry pair
     * detector cannot reliably tell a localized double-sided SIGN from roadside
     * fences / guardrails / scenery that also form coincident reverse-wound
     * panels, so it false-flagged fence & foliage pages (and pages SHARED with
     * scenery) on native tracks. The one-sided cull then removed the camera-
     * facing side of those meshes -> "fences render on one side only / missing
     * textures in a lot of places" on every native track (Edinburgh, etc.). The
     * pair-count exclusion (TD5RE_BANNER_MAX_PAIRS) only caught the big
     * structural runs, not small panels or shared pages. Net, this feature broke
     * far more (scenery everywhere) than it fixed (z-fighting on a handful of
     * native TD5 overhead banners), so it is now opt-in: set TD5RE_BANNER_PAIR_
     * CULL=1 to re-enable the geometry scan. TD6 tracks are unaffected — they
     * keep the hand-authored k_td6_banner_pages one-sided cull. */
    if (!td5_env_flag_off("TD5RE_BANNER_PAIR_CULL")) {
        TD5_LOG_I("track", "native banner scan: geometry pass OFF (default; hand-authored "
                  "pages still applied; TD5RE_BANNER_PAIR_CULL=1 to enable geometry scan)");
        return;
    }
    if (!s_models_blob || s_models_display_list_count <= 0)
        return;

    for (dl = 0; dl < s_models_display_list_count; dl++) {
        uint8_t *block_base;
        uint32_t sub_count, j;
        if (s_models_entry_offsets[dl] == 0) continue;
        block_base = s_models_blob + s_models_entry_offsets[dl];
        sub_count = *(const uint32_t *)block_base;
        if (sub_count == 0 || sub_count > 256) continue;

        for (j = 0; j < sub_count; j++) {
            uint32_t mesh_ptr_val = *(const uint32_t *)(block_base + 4 + j * 4);
            TD5_MeshHeader *mesh;
            const TD5_PrimitiveCmd *cmds;
            TD5_MeshVertex *base_verts;
            int count, cmd_count, cursor, c;

            if (mesh_ptr_val == 0) continue;
            mesh = td5_track_runtime_mesh_for(mesh_ptr_val);
            if (!mesh) continue;
            if (!mesh->commands || !mesh->vertices) continue;
            /* Billboard meshes (tag 1/2) are camera-facing sprites, never signs. */
            if (mesh->texture_page_id == 1 || mesh->texture_page_id == 2) continue;
            count = mesh->total_vertex_count;
            cmd_count = mesh->command_count;
            if (count <= 0 || count > 65536 || cmd_count <= 0 || cmd_count > 4096) continue;

            cmds = mesh->commands;
            base_verts = mesh->vertices;
            if ((uintptr_t)cmds < 0x10000u || (uintptr_t)base_verts < 0x10000u) continue;
            if (!td5_track_is_ptr_in_blob(cmds, (size_t)cmd_count * sizeof(TD5_PrimitiveCmd))) continue;
            if (!td5_track_is_ptr_in_blob(base_verts, (size_t)count * sizeof(TD5_MeshVertex))) continue;

            scanned_meshes++;
            s_cur_gen++;
            if (s_cur_gen == 0) { memset(s_gen, 0, sizeof(s_gen)); s_cur_gen = 1; }

            /* Walk commands with the SAME sequential-cursor rules as
             * td5_render_prepared_mesh / td5_track_derive_missing_normals so a
             * primitive's vertices line up 1:1 with what actually renders
             * (vertex_data_ptr: 0 => sequential cursor, small => mesh+offset,
             * large => absolute pointer). */
            cursor = 0;
            for (c = 0; c < cmd_count; c++) {
                int opcode = cmds[c].dispatch_type;
                int page   = cmds[c].texture_page_id;
                int n_tri  = cmds[c].triangle_count;
                int n_quad = cmds[c].quad_count;
                int needed = n_tri * 3 + n_quad * 4;
                int idx0, p;

                if (opcode < 0 || opcode > 6) continue;
                if (cmds[c].vertex_data_ptr != 0) {
                    uintptr_t vp = (uintptr_t)cmds[c].vertex_data_ptr;
                    const TD5_MeshVertex *cv = (vp < 0x10000u)
                        ? (const TD5_MeshVertex *)((uint8_t *)mesh + vp)
                        : (const TD5_MeshVertex *)vp;
                    idx0 = (int)(cv - base_verts);
                    if (idx0 < 0 || idx0 + needed > count) continue;
                } else {
                    idx0 = cursor;
                    if (cursor + needed > count) break;
                    cursor += needed;
                }
                if (opcode == 4) continue;   /* billboard: different stride, not a sign */
                if (page < 0 || page >= TD5_BANNER_PAGE_MAX) continue;
                if (needed <= 0) continue;

                /* triangles first, then quads (base_verts + idx0 layout) */
                for (p = 0; p < n_tri + n_quad; p++) {
                    const TD5_MeshVertex *pv;
                    int nv, a, b, k;
                    int64_t qx[4], qy[4], qz[4];
                    uint64_t h;
                    float ux, uy, uz, vx, vy, vz, nx, ny, nz;
                    uint32_t slot, probe;

                    if (p < n_tri) { pv = base_verts + idx0 + p * 3; nv = 3; }
                    else           { pv = base_verts + idx0 + n_tri * 3 + (p - n_tri) * 4; nv = 4; }

                    for (k = 0; k < nv; k++) {
                        qx[k] = (int64_t)floorf(pv[k].pos_x + 0.5f);
                        qy[k] = (int64_t)floorf(pv[k].pos_y + 0.5f);
                        qz[k] = (int64_t)floorf(pv[k].pos_z + 0.5f);
                    }
                    /* geometric normal from the ORIGINAL (unsorted) winding —
                     * the reverse-wound twin yields an antiparallel normal. */
                    ux = pv[1].pos_x - pv[0].pos_x; uy = pv[1].pos_y - pv[0].pos_y; uz = pv[1].pos_z - pv[0].pos_z;
                    vx = pv[2].pos_x - pv[0].pos_x; vy = pv[2].pos_y - pv[0].pos_y; vz = pv[2].pos_z - pv[0].pos_z;
                    nx = uy * vz - uz * vy;
                    ny = uz * vx - ux * vz;
                    nz = ux * vy - uy * vx;
                    if (nx * nx + ny * ny + nz * nz < 1e-3f) continue;  /* degenerate */

                    /* canonical key: sort quantized verts, then FNV-1a hash */
                    for (a = 1; a < nv; a++)
                        for (b = a; b > 0 && banner_vlt(qx[b], qy[b], qz[b],
                                                        qx[b-1], qy[b-1], qz[b-1]); b--) {
                            int64_t t;
                            t = qx[b]; qx[b] = qx[b-1]; qx[b-1] = t;
                            t = qy[b]; qy[b] = qy[b-1]; qy[b-1] = t;
                            t = qz[b]; qz[b] = qz[b-1]; qz[b-1] = t;
                        }
                    h = 1469598103934665603ULL;
                    for (k = 0; k < nv; k++) {
                        uint64_t comp[3]; int w;
                        comp[0] = (uint64_t)qx[k]; comp[1] = (uint64_t)qy[k]; comp[2] = (uint64_t)qz[k];
                        for (w = 0; w < 3; w++) { h ^= comp[w]; h *= 1099511628211ULL; }
                    }
                    h ^= (uint64_t)nv;   /* keep tri and quad key spaces distinct */

                    slot = (uint32_t)(h & (BANNER_HASH_SLOTS - 1));
                    for (probe = 0; probe < 64; probe++) {
                        uint32_t s = (slot + probe) & (BANNER_HASH_SLOTS - 1);
                        if (s_gen[s] != s_cur_gen) {
                            s_key[s] = h; s_pg[s] = (int16_t)page;
                            s_nx[s] = nx; s_ny[s] = ny; s_nz[s] = nz;
                            s_gen[s] = s_cur_gen;
                            break;
                        }
                        if (s_key[s] == h) {
                            /* coincident primitive in this mesh: opposite winding
                             * => a double-sided panel (banner); same winding => a
                             * harmless exact duplicate, left alone. */
                            float dot = s_nx[s] * nx + s_ny[s] * ny + s_nz[s] * nz;
                            if (dot < 0.0f) {
                                native_banner_flag_page(page);
                                native_banner_flag_page(s_pg[s]);
                                pairs++;
                                /* Tally coincident double-sided pairs per page so
                                 * the post-scan pass can tell a localized sign from
                                 * a repeated guardrail/barrier run. */
                                if (s_native_banner_pair_count[page] < 0xFFFF)
                                    s_native_banner_pair_count[page]++;
                                if (s_pg[s] >= 0 && s_pg[s] < TD5_BANNER_PAGE_MAX &&
                                    s_pg[s] != (int16_t)page &&
                                    s_native_banner_pair_count[s_pg[s]] < 0xFFFF)
                                    s_native_banner_pair_count[s_pg[s]]++;
                            }
                            break;
                        }
                    }
                }
            }
        }
    }

    /* [guardrail mis-flag fix 2026-07-07] The double-sided-panel geometry test
     * cannot by itself tell an overhead SIGN from a roadside GUARDRAIL/BARRIER —
     * both are flat panels with a front + reverse-wound back face. But a sign is
     * a LOCALIZED object (a handful of coincident pairs — Moscow's/Tokyo's real
     * signs measured 2-4), whereas a guardrail is a REPEATED structural run of
     * the same panel down the track (Edinburgh's page 294: 151 pairs; other
     * barrier runs 8-15). One-sided-culling a guardrail leaves it visible only
     * from the backface, and where its page is shared with scenery it culls that
     * scenery's camera-facing side too ("missing textures in a lot of places").
     * So un-flag any page whose pair count reaches the structural threshold: it
     * renders two-sided (CULL_NONE) like the rest of the track, while genuine
     * localized signs (below the threshold) keep their one-sided banner cull.
     * TD5RE_BANNER_MAX_PAIRS tunes the cutoff (0 disables the exclusion). */
    {
        int max_pairs = td5_env_int("TD5RE_BANNER_MAX_PAIRS", 6, 0, 4096);
        if (max_pairs > 0) {
            int pg2;
            for (pg2 = 0; pg2 < TD5_BANNER_PAGE_MAX; pg2++) {
                if (s_native_banner_pair_count[pg2] >= (uint16_t)max_pairs &&
                    td5_track_is_native_banner_page(pg2)) {
                    TD5_LOG_I("track",
                        "native banner: page=%d has %d pairs (>= %d) => structural "
                        "guardrail/barrier run, un-flagged (kept two-sided)",
                        pg2, s_native_banner_pair_count[pg2], max_pairs);
                    native_banner_unflag_page(pg2);
                }
            }
        }
    }

    /* Re-assert the curated pages: the exclusion pass above would otherwise
     * un-flag a hand-authored page that happens to be a high-pair-count run
     * (Keswick's segmented START cloth on page 338 measures ~8 pairs). */
    native_banner_apply_hardcoded();

    TD5_LOG_I("track",
        "native banner scan: %d meshes, %d double-sided pairs, %d banner pages flagged",
        scanned_meshes, pairs, s_native_banner_page_count);
    if (s_native_banner_page_count > 0) {
        char buf[256]; int n = 0, pg; buf[0] = 0;
        for (pg = 0; pg < TD5_BANNER_PAGE_MAX && n < (int)sizeof(buf) - 8; pg++)
            if (td5_track_is_native_banner_page(pg))
                n += snprintf(buf + n, sizeof(buf) - n, "%d ", pg);
        TD5_LOG_I("track", "native banner pages: %s", buf);
    }
    #undef BANNER_HASH_SLOTS
}

/* ========================================================================
 * [LIGHT2] Street-lamp light registration
 *
 * The track's light fixtures are additive glow billboards (mesh header tag
 * 1/2, first command on a type-3 page) — the SAME detection the billboard
 * dim pass above uses. Their bounding_center is authored in ABSOLUTE world
 * float space [CONFIRMED @ 0x42dcad — the frustum cull reads +0x10/14/18
 * directly with no origin add], i.e. exactly the space the dynamic-light
 * registry wants. Register each fixture so td5_light_emit_street_lamps can
 * promote the nearest few to real point lights per frame.
 *
 * One-shot per track load; call AFTER td5_asset_load_track_textures (needs
 * the page transparency table, like the dim pass).
 * ======================================================================== */
void td5_track_register_lamp_lights(void)
{
    td5_light_lamps_reset();
    if (!td5_light2_active()) return;

    static int s_reg_dbg = -1;
    if (s_reg_dbg < 0) { const char *e = getenv("TD5RE_LAMP_LOG"); s_reg_dbg = (e && e[0] && e[0] != '0') ? 1 : 0; }

    /* ALL lamp lights now come from RENDER-TIME capture of additive glow
     * quads (td5_light_lamps_capture from clip_and_submit_polygon) — the
     * content-verified glow pages (Moscow: 474 post halos, 253..256 quadrant
     * halos) are additive, and static extraction of their positions from the
     * display lists lands wrong (placement folds; several documented dead
     * ends in the memory topic file). This pass now only resets the registry
     * on track load; the s_reg_dbg knob is consumed by the capture logs. */
    (void)s_reg_dbg;
    /* The material page->class cache fills lazily and pages queried BEFORE
     * this track's textures loaded are cached with stale classes (page 474's
     * GLOW class was cached as DEFAULT from a frontend-era query — no glow
     * captures at all). Reset it now that the transparency table is fresh. */
    td5_material_reset_cache();
    /* Select the level's content-classified glow pages for the capture gate. */
    td5_light_lamps_set_level(td5_asset_level_number(g_td5.track_index));
    TD5_LOG_I("track", "street lamps: registry reset (render-time capture active)");

    /* [Route B: STATIC tunnel-lamp extraction 2026-08-11] Render-time capture
     * (clip_and_submit_polygon) only registers a tunnel lamp once its wall patch
     * polygon has actually been drawn, so lamps far ahead / around the S-bend
     * POP ON as the camera nears. Unlike the street-lamp GLOW BILLBOARDS (whose
     * skyline placement folds defeat static extraction, see above), the Keswick
     * tunnel WALL patches (pages 152/153/155) are ordinary track meshes with
     * ROTATION IDENTITY -- world = origin/256 + local vert (td5_render_mesh.c:
     * "track verts are world-space offset by origin"). So every patch centroid
     * extracts correctly from MODELS.DAT up front. Walk every command on every
     * loaded mesh once and register each as a persistent tunnel lamp; the
     * per-frame nearest-N emit budget (TD5RE_TUNNEL_LAMP_COUNT) then always picks
     * from the FULL set (ahead + behind), so the tunnel is lit from the start.
     * The dedup in td5_light_lamps_capture_tunnel (650u) merges a patch's several
     * quads into one lamp. Keswick (track 10) only; TD5RE_TUNNEL_LAMP_STATIC=0
     * falls back to render-time capture. */
    {
        static int s_tstatic = -1;
        if (s_tstatic < 0) {
            const char *e = getenv("TD5RE_TUNNEL_LAMP_STATIC");
            s_tstatic = (e && e[0] == '0') ? 0 : 1;
        }
        if (s_tstatic && g_td5.track_index == 10) {
            int registered = 0;
            for (int dl = 0; dl < s_models_display_list_count; dl++) {
                if (s_models_entry_offsets[dl] == 0) continue;
                uint8_t *bb = s_models_blob + s_models_entry_offsets[dl];
                uint32_t sc = *(const uint32_t *)bb;
                if (sc == 0 || sc > 256) continue;
                for (uint32_t j = 0; j < sc; j++) {
                    uint32_t mp = *(const uint32_t *)(bb + 4 + j * 4);
                    if (mp == 0) continue;
                    TD5_MeshHeader *m = td5_track_runtime_mesh_for(mp);
                    if (!m || !m->commands || !m->vertices) continue;
                    int cnt = m->total_vertex_count, cc = m->command_count;
                    if (cnt <= 0 || cnt > 65536 || cc <= 0 || cc > 4096) continue;
                    TD5_MeshVertex *bv = m->vertices;
                    const TD5_PrimitiveCmd *cd = m->commands;
                    if ((uintptr_t)bv < 0x10000u || (uintptr_t)cd < 0x10000u) continue;
                    float ox = m->origin_x / 256.0f, oy = m->origin_y / 256.0f,
                          oz = m->origin_z / 256.0f;
                    int cur = 0;
                    for (int ci = 0; ci < cc; ci++) {
                        int need = cd[ci].triangle_count * 3 + cd[ci].quad_count * 4;
                        int i0;
                        if (cd[ci].vertex_data_ptr != 0) {
                            uintptr_t vp2 = (uintptr_t)cd[ci].vertex_data_ptr;
                            const TD5_MeshVertex *cv2 = (vp2 < 0x10000u)
                                ? (const TD5_MeshVertex *)((uint8_t *)m + vp2)
                                : (const TD5_MeshVertex *)vp2;
                            i0 = (int)(cv2 - bv);
                            if (i0 < 0 || i0 + need > cnt) continue;
                        } else {
                            i0 = cur;
                            if (cur + need > cnt) break;
                            cur += need;
                        }
                        if (need <= 0) continue;
                        /* Distinct glow PATCH pages only (the fixture spots),
                         * matching the render-time capture. 155 is the broad wall
                         * FACE texture (would register a lamp on every wall quad),
                         * so it's excluded here even though plainify still knocks
                         * its baked glow. */
                        int pg = (int)cd[ci].texture_page_id;
                        if (pg != 152 && pg != 153) continue;
                        float ax = 0, ay = 0, az = 0;
                        for (int v = 0; v < need; v++) {
                            ax += bv[i0 + v].pos_x;
                            ay += bv[i0 + v].pos_y;
                            az += bv[i0 + v].pos_z;
                        }
                        float ninv = 1.0f / (float)need;
                        td5_light_lamps_capture_tunnel(ox + ax * ninv,
                                                       oy + ay * ninv,
                                                       oz + az * ninv);
                        registered++;
                    }
                }
            }
            TD5_LOG_I("track",
                      "tunnel lamps: static extraction scanned %d patch command(s) "
                      "(level001 pages 152/153) -> %d lamp(s) after dedup",
                      registered, td5_light_lamps_count());
        }
    }

    /* TD5RE_LAMP_SCAN="x,z": one-shot dump of every mesh whose origin sits
     * within 5000 world units of the given XZ — per-command page ids,
     * transparency classes, counts and local geometry extents. Asset
     * identification aid (what IS a lamp post made of?). Dev-only. */
    const char *scan = getenv("TD5RE_LAMP_SCAN");
    if (scan && scan[0]) {
        float tx = 0.0f, tz = 0.0f;
        if (sscanf(scan, "%f,%f", &tx, &tz) == 2) {
            TD5_LOG_I("track", "SCAN: %d display lists total", s_models_display_list_count);
            for (int dl = 0; dl < s_models_display_list_count; dl++) {
                if (s_models_entry_offsets[dl] == 0) continue;
                uint8_t *bb = s_models_blob + s_models_entry_offsets[dl];
                uint32_t sc = *(const uint32_t *)bb;
                if (sc > 256) { TD5_LOG_I("track", "SCAN: dl=%d sub_count=%u SKIPPED(>256)", dl, sc); continue; }
                if (sc == 0) continue;
                for (uint32_t j = 0; j < sc; j++) {
                    uint32_t mp = *(const uint32_t *)(bb + 4 + j * 4);
                    if (mp == 0) continue;
                    TD5_MeshHeader *m = td5_track_runtime_mesh_for(mp);
                    if (!m)
                        continue;
                    if (!m->commands || !m->vertices) continue;
                    int cnt = m->total_vertex_count, cc = m->command_count;
                    if (cnt <= 0 || cnt > 65536 || cc <= 0 || cc > 4096) continue;
                    TD5_MeshVertex *bv = m->vertices;
                    const TD5_PrimitiveCmd *cd = m->commands;
                    if ((uintptr_t)bv < 0x10000u || (uintptr_t)cd < 0x10000u) continue;
                    float ox = m->origin_x / 256.0f, oy = m->origin_y / 256.0f,
                          oz = m->origin_z / 256.0f;
                    /* PER-COMMAND filter: near-road fixtures often live as a
                     * few commands inside big merged meshes centered far away. */
                    static int s_scan_lines = 0;
                    int cur = 0;
                    for (int ci = 0; ci < cc; ci++) {
                        int need = cd[ci].triangle_count * 3 + cd[ci].quad_count * 4;
                        int i0;
                        if (cd[ci].vertex_data_ptr != 0) {
                            uintptr_t vp2 = (uintptr_t)cd[ci].vertex_data_ptr;
                            const TD5_MeshVertex *cv2 = (vp2 < 0x10000u)
                                ? (const TD5_MeshVertex *)((uint8_t *)m + vp2)
                                : (const TD5_MeshVertex *)vp2;
                            i0 = (int)(cv2 - bv);
                            if (i0 < 0 || i0 + need > cnt) continue;
                        } else {
                            i0 = cur;
                            if (cur + need > cnt) break;
                            cur += need;
                        }
                        if (need <= 0) continue;
                        float ax = 0, ay = 0, az = 0, miny = 1e9f, maxy = -1e9f;
                        for (int v = 0; v < need; v++) {
                            float y = bv[i0 + v].pos_y;
                            ax += bv[i0 + v].pos_x; ay += y; az += bv[i0 + v].pos_z;
                            if (y < miny) miny = y;
                            if (y > maxy) maxy = y;
                        }
                        float ninv = 1.0f / (float)need;
                        float wx = ox + ax * ninv, wy = oy + ay * ninv, wz = oz + az * ninv;
                        float ddx = wx - tx, ddz = wz - tz;
                        if (ddx * ddx + ddz * ddz <= 2500.0f * 2500.0f) {
                            if (s_scan_lines < 70) {
                                s_scan_lines++;
                                TD5_LOG_I("track", "SCAN dl=%d sub=%u tag=%d cmd=%d/%d op=%d page=%d trans=%d tri=%d quad=%d wpos=(%.0f,%.0f,%.0f) wY=[%.0f..%.0f]",
                                          dl, j, (int)m->texture_page_id, ci, cc,
                                          (int)cd[ci].dispatch_type, (int)cd[ci].texture_page_id,
                                          td5_asset_get_page_transparency(cd[ci].texture_page_id),
                                          (int)cd[ci].triangle_count, (int)cd[ci].quad_count,
                                          wx, wy, wz, oy + miny, oy + maxy);
                            }
                        }
                        /* QUAD-LEVEL: individual quads near the target and
                         * 400..2000 units ABOVE the road (up = -Y) — lamp
                         * halos / post tops inside merged commands. */
                        int qb = i0 + cd[ci].triangle_count * 3;
                        for (int q = 0; q < cd[ci].quad_count; q++) {
                            const TD5_MeshVertex *qv = bv + qb + q * 4;
                            float qx = ox + 0.25f * (qv[0].pos_x + qv[1].pos_x + qv[2].pos_x + qv[3].pos_x);
                            float qy = oy + 0.25f * (qv[0].pos_y + qv[1].pos_y + qv[2].pos_y + qv[3].pos_y);
                            float qz = oz + 0.25f * (qv[0].pos_z + qv[1].pos_z + qv[2].pos_z + qv[3].pos_z);
                            float qdx = qx - tx, qdz = qz - tz;
                            if (qdx * qdx + qdz * qdz > 2500.0f * 2500.0f) continue;
                            if (qy > -9000.0f || qy < -13000.0f) continue;  /* not ~0..4200 above road */
                            if (s_scan_lines >= 70) break;
                            s_scan_lines++;
                            TD5_LOG_I("track", "SCANQ dl=%d sub=%u tag=%d cmd=%d page=%d trans=%d q=%d qpos=(%.0f,%.0f,%.0f)",
                                      dl, j, (int)m->texture_page_id, ci,
                                      (int)cd[ci].texture_page_id,
                                      td5_asset_get_page_transparency(cd[ci].texture_page_id),
                                      q, qx, qy, qz);
                        }
                    }
                }
            }
        }
    }
}

/* ========================================================================
 * [LIGHT2 P1] Derived face normals for normal-less track meshes
 *
 * Most MODELS.DAT track meshes ship WITHOUT a normals stream (the original
 * never runtime-lights track geometry — vertex intensity is baked). The
 * lighting rework's G-buffer, sun-shadow backface skip and SSR reflections
 * all want per-pixel normals, so this one-shot post-load pass computes FLAT
 * per-face normals (assigned to each expanded corner vertex; corners are
 * never shared so no smoothing is possible) for every mesh whose
 * normals_offset is 0, oriented to the upper hemisphere (+Y up — the same
 * convention the TD6 converter uses so ground/roofs light correctly).
 *
 * The derived stream is tagged by setting BIT 0 of the stored pointer
 * (mallocs are >= 8-aligned so the bit is free). Consumers mask it off;
 * td5_render_compute_vertex_lighting treats tagged streams as "G-buffer
 * feed ONLY" — the artist-baked vertex lighting stays byte-identical, the
 * mesh is never re-lit (matching the original's behavior).
 *
 * Allocations live for one track load and are freed at the start of the
 * next pass; any still-tagged header offset encountered during the walk is
 * reset first (covers a cached blob being re-passed).
 * ======================================================================== */
static TD5_VertexNormal **s_derived_norms = NULL;
static int s_derived_norm_count = 0, s_derived_norm_cap = 0;

static void track_derived_norms_free_all(void)
{
    for (int i = 0; i < s_derived_norm_count; i++)
        free(s_derived_norms[i]);
    s_derived_norm_count = 0;
}

static int track_derived_norms_register(TD5_VertexNormal *p)
{
    if (s_derived_norm_count >= s_derived_norm_cap) {
        int cap = s_derived_norm_cap > 0 ? s_derived_norm_cap * 2 : 256;
        TD5_VertexNormal **nn =
            (TD5_VertexNormal **)realloc(s_derived_norms, (size_t)cap * sizeof(*nn));
        if (!nn) return 0;
        s_derived_norms = nn;
        s_derived_norm_cap = cap;
    }
    s_derived_norms[s_derived_norm_count++] = p;
    return 1;
}

/* Unit face normal from three corners, flipped into the upper hemisphere
 * (winding is mixed in MODELS.DAT — CullMode is NONE — so the raw sign is
 * meaningless; preferring +Y matches how the zone sun lights ground). Zero
 * output = degenerate face (consumer leaves those vertices "no normal"). */
static void track_face_normal_up(const TD5_MeshVertex *a,
                                 const TD5_MeshVertex *b,
                                 const TD5_MeshVertex *c,
                                 float out[3])
{
    float ux = b->pos_x - a->pos_x, uy = b->pos_y - a->pos_y, uz = b->pos_z - a->pos_z;
    float vx = c->pos_x - a->pos_x, vy = c->pos_y - a->pos_y, vz = c->pos_z - a->pos_z;
    float nx = uy * vz - uz * vy;
    float ny = uz * vx - ux * vz;
    float nz = ux * vy - uy * vx;
    float len2 = nx * nx + ny * ny + nz * nz;
    if (len2 < 1e-12f) { out[0] = out[1] = out[2] = 0.0f; return; }
    float inv = 1.0f / sqrtf(len2);
    nx *= inv; ny *= inv; nz *= inv;
    if (ny < -0.01f) { nx = -nx; ny = -ny; nz = -nz; }
    out[0] = nx; out[1] = ny; out[2] = nz;
}

void td5_track_derive_missing_normals(void)
{
    track_derived_norms_free_all();
    if (!td5_light2_active()) return;

    int derived_meshes = 0, skipped_have = 0, total_faces = 0;

    for (int dl = 0; dl < s_models_display_list_count; dl++) {
        if (s_models_entry_offsets[dl] == 0) continue;
        uint8_t *block_base = s_models_blob + s_models_entry_offsets[dl];
        uint32_t sub_count = *(const uint32_t *)block_base;
        if (sub_count == 0 || sub_count > 256) continue;

        for (uint32_t j = 0; j < sub_count; j++) {
            uint32_t mesh_ptr_val = *(const uint32_t *)(block_base + 4 + j * 4);
            if (mesh_ptr_val == 0) continue;

            TD5_MeshHeader *mesh = td5_track_runtime_mesh_for(mesh_ptr_val);
            if (!mesh)
                continue;

            /* Stale tag from a previous pass over a cached blob: the memory
             * was just freed above — reset and re-derive. */
            if (mesh->runtime_flags & TD5_MESH_NORMALS_DERIVED) {
                mesh->runtime_flags &= ~TD5_MESH_NORMALS_DERIVED;
                mesh->normals = NULL;
            }

            if (mesh->normals) { skipped_have++; continue; }
            /* Billboard meshes (tag 1/2) are camera-facing sprites — skip. */
            if (mesh->texture_page_id == 1 || mesh->texture_page_id == 2)
                continue;
            if (!mesh->commands || !mesh->vertices)
                continue;
            int count = mesh->total_vertex_count;
            int cmd_count = mesh->command_count;
            if (count <= 0 || count > 65536 || cmd_count <= 0 || cmd_count > 4096)
                continue;

            TD5_MeshVertex *base_verts = mesh->vertices;
            TD5_PrimitiveCmd *cmds = mesh->commands;
            if ((uintptr_t)base_verts < 0x10000u || (uintptr_t)cmds < 0x10000u)
                continue;

            TD5_VertexNormal *nn =
                (TD5_VertexNormal *)calloc((size_t)count, sizeof(TD5_VertexNormal));
            if (!nn) return;                 /* OOM — stop deriving, keep what we have */
            if (!track_derived_norms_register(nn)) { free(nn); return; }

            /* Walk commands with the SAME sequential-cursor rules as
             * td5_render_prepared_mesh so corner indices line up 1:1. */
            int cursor = 0;
            for (int ci = 0; ci < cmd_count; ci++) {
                const TD5_PrimitiveCmd *cmd = &cmds[ci];
                int opcode = cmd->dispatch_type;
                if (opcode < 0 || opcode > 6) continue;
                int needed = cmd->triangle_count * 3 + cmd->quad_count * 4;

                int idx0;
                if (cmd->vertex_data_ptr != 0) {
                    uintptr_t vp = (uintptr_t)cmd->vertex_data_ptr;
                    const TD5_MeshVertex *cv;
                    if (vp < 0x10000u)
                        cv = (const TD5_MeshVertex *)((uint8_t *)mesh + vp);
                    else
                        cv = (const TD5_MeshVertex *)vp;
                    idx0 = (int)(cv - base_verts);
                    if (idx0 < 0 || idx0 + needed > count) continue;
                } else {
                    idx0 = cursor;
                    if (cursor + needed > count) break;
                    cursor += needed;
                }

                /* Opcode 4 = depth-sorted billboards (camera-facing) — leave
                 * their corners at zero ("no normal"); all other opcodes are
                 * plain tri/quad geometry. */
                if (opcode == 4) continue;

                float fn[3];
                for (int t = 0; t < cmd->triangle_count; t++) {
                    const TD5_MeshVertex *v = base_verts + idx0 + t * 3;
                    track_face_normal_up(&v[0], &v[1], &v[2], fn);
                    for (int k = 0; k < 3; k++) {
                        nn[idx0 + t * 3 + k].nx = fn[0];
                        nn[idx0 + t * 3 + k].ny = fn[1];
                        nn[idx0 + t * 3 + k].nz = fn[2];
                    }
                    total_faces++;
                }
                int qbase = idx0 + cmd->triangle_count * 3;
                for (int q = 0; q < cmd->quad_count; q++) {
                    const TD5_MeshVertex *v = base_verts + qbase + q * 4;
                    track_face_normal_up(&v[0], &v[1], &v[2], fn);
                    for (int k = 0; k < 4; k++) {
                        nn[qbase + q * 4 + k].nx = fn[0];
                        nn[qbase + q * 4 + k].ny = fn[1];
                        nn[qbase + q * 4 + k].nz = fn[2];
                    }
                    total_faces++;
                }
            }

            /* Publish. [x64 Stage 2] The DERIVED tag used to ride in bit 0 of
             * the pointer, which meant every reader that did not mask it saw a
             * mis-aligned address. It is now a runtime_flags bit, so the
             * pointer is just a pointer. */
            mesh->normals = nn;
            mesh->runtime_flags |= TD5_MESH_NORMALS_DERIVED;
            derived_meshes++;
        }
    }

    TD5_LOG_I("track",
        "derived normals: %d meshes (%d faces) got flat face normals; "
        "%d meshes already had authored normals",
        derived_meshes, total_faces, skipped_have);
}

/* ========================================================================
 * Track Runtime Data Loading (0x42FB90 LoadTrackRuntimeData)
 * ======================================================================== */

/* LEVELINF.DAT mirror table -- generated from exe VA 0x0046bb1c by
 * re/tools/extract_environs_table.py. Defines TD5_EnvironsTrack and the
 * static td5_environs_per_track[TD5_ENVIRONS_TRACK_COUNT] array. Also
 * included by td5_asset.c and td5_render.c; each TU gets its own const
 * copy (small read-only table). */
#include "td5_environs_table.inc"

/**
 * InitializeTrackStripMetadata (0x42FAD0). L5 promotion sweep audit (2026-05-18).
 *
 * [CONFIRMED @ 0x0042FAD0] Byte-faithful with orig InitializeTrackStripMetadata.
 *
 * Orig reads the per-track LEVELINF.DAT blob at
 *   g_trackEnvironmentMetadataBlob = (&g_perTrackEnvironmentMetadataPtrs)[track_index]
 * then iterates 4 light entries at offsets 0x40 / 0x60 / 0x80 / 0xA0,
 * testing each entry's name prefix via _strnicmp(entry_name, "sun", 3):
 *   match    -> writes light_type = 3 at offset 0x14/0x18/0x1C/0x20
 *   no match -> writes light_type = 1
 *
 * Port: the LEVELINF.DAT pointer table at exe VA 0x0046bb1c is already
 * mirrored statically into td5_environs_per_track[] (generated by
 * re/tools/extract_environs_table.py from the original exe). The extractor
 * applies the SAME case-insensitive "sun" prefix rule when populating the
 * .flag field, so e[i].flag already holds the same {1,3} value the orig
 * would write into the blob at runtime. We mirror that into the local
 * s_strip_metadata[] so the array reflects what the orig writes, instead
 * of leaving it stubbed to all-1.
 *
 * Note on consumers: ConfigureActorProjectionEffect (td5_render.c) reads
 * env->e[light_index].flag directly from the static table, not via
 * s_strip_metadata[]. Mirroring here keeps the local array in step with
 * orig semantics for any future consumer that might query it (e.g. the
 * "mode-2 chrome is dead" branch in td5_render.c:3396 cross-refs this
 * function specifically).
 *
 * Defensive fallback: for out-of-range track_index (or the count==0
 * sentinel rows at indices 0 and 41) we write 1 to all 4 entries, which
 * matches the orig's behaviour on an empty / NULL entry name (the
 * _strnicmp against a zero byte returns non-zero -> writes 1).
 */
static void initialize_strip_metadata(int track_index)
{
    int i;

    if (track_index < 0 || track_index >= TD5_ENVIRONS_TRACK_COUNT) {
        for (i = 0; i < 4; i++)
            s_strip_metadata[i] = 1;
        return;
    }

    const TD5_EnvironsTrack *t = &td5_environs_per_track[track_index];
    for (i = 0; i < 4; i++) {
        const char *name = t->e[i].name;
        /* _strnicmp(name, "sun", 3) == 0 -> light_type 3 (sun directional);
         * any other prefix (including empty / NULL) -> light_type 1. */
        if (name && name[0] &&
            (name[0] == 'S' || name[0] == 's') &&
            (name[1] == 'U' || name[1] == 'u') &&
            (name[2] == 'N' || name[2] == 'n')) {
            s_strip_metadata[i] = 3;
        } else {
            s_strip_metadata[i] = 1;
        }
    }
}

int td5_track_load_runtime_data(int track_index, int reverse)
{
    (void)reverse;

    /* Initialize strip metadata */
    initialize_strip_metadata(track_index);

    /* Store track config in global state */
    g_td5.track_index = track_index;
    g_td5.reverse_direction = reverse;

    /* Initialize race order array to identity */
    {
        int i;
        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            s_race_order[i] = (uint8_t)i;
        }
    }

    /* Ensure renderer-owned fallback geometry is always available even when
     * the level archive is missing or the real display-list builder has not
     * been wired in yet. */
    if (!s_display_lists && !build_strip_display_lists() && !build_placeholder_display_lists())
        return 0;

    /* In the original, this function loads:
     *   - STRIP.DAT from the level ZIP (calls td5_track_load_strip)
     *   - LEFT.TRK / RIGHT.TRK route data (calls td5_track_load_routes)
     *   - TRAFFIC.BUS queue data
     *   - CHECKPT.NUM checkpoint remapping table
     *   - LEVELINF.DAT environment configuration
     *   - Applies the per-track surface overrides (done inside td5_track_load_strip)
     *   - Copies checkpoint timing metadata from the per-track EXE tables
     *
     * The actual file loading is delegated to the asset module (td5_asset.c).
     * This function performs the runtime initialization after all data is loaded. */

    return 1;
}

/* ========================================================================
 * Span Access and Display List
 * ======================================================================== */

int td5_track_get_span_count(void)
{
    return s_span_count;
}

int td5_track_get_ring_length(void)
{
    return g_td5.track_span_ring_length;
}

/* ===== [R1018 L] side links: block-loop mouths (see the SideLoop note at the top of the file) ====== */
#define SL_TOL 200   /* world units: the sliver between a mouth's near row and the road's rail */
static void sl_free(void)
{
    free(s_sl);    s_sl = NULL;
    free(s_sl_of); s_sl_of = NULL;
    free(s_sl_of2); s_sl_of2 = NULL;
    s_sl_n = 0;
    s_sl_jumped = 0;
}

/* [1029 X] Record loop entry `e` on main span `j`: the first free entry, else (knob on) the second one,
 * else the later loop overwrites (the pre-1029 rule). */
static void sl_mark(int j, int e)
{
    if (s_sl_of[j] < 0 || !s_sl_of2) { s_sl_of[j] = (int16_t)e; return; }
    if ((s_sl_of[j] >> 2) == (e >> 2)) return;
    if (s_sl_of2[j] < 0) { s_sl_of2[j] = (int16_t)e; return; }
    TD5_LOG_W(LOG_TAG, "side link: span %d already holds two loop mouths, loop %d dropped there", j, e >> 2);
}

/* Parse the trailer at `pos`; returns the offset just past it (pos unchanged when there is none). */
static size_t sl_parse(const uint8_t *blob, size_t size, size_t pos)
{
    uint32_t magic, nl, i;
    size_t end;
    if (s_sl_off < 0) s_sl_off = td5_env_flag_on("TD5RE_GEO_BLOCKLOOP_ENGINE") ? 0 : 1;
    if (s_sl_shared < 0) s_sl_shared = td5_env_flag_on("TD5RE_GEO_LOOP_SHARED_MOUTH");
    s_sl_jump_pct = td5_env_int("TD5RE_AI_LOOP_JUMP_PCT", 25, 0, 100);
    if (!blob || pos + 8 > size) return pos;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x4B4E4C53u) return pos;
    memcpy(&nl, blob + pos + 4, 4);
    if (nl == 0 || nl > 64u || pos + 8 + (size_t)nl * 44u > size) return pos;
    end = pos + 8 + (size_t)nl * 44u;
    if (s_sl_off) return end;                      /* knob off: skip the bytes, ignore the loops */
    s_sl = (SideLoop *)calloc((size_t)nl, sizeof(SideLoop));
    s_sl_of = (int16_t *)malloc(sizeof(int16_t) * (size_t)(s_span_count > 0 ? s_span_count : 1));
    if (!s_sl || !s_sl_of) { sl_free(); return end; }
    for (i = 0; i < (uint32_t)s_span_count; i++) s_sl_of[i] = -1;
    if (s_sl_shared) {
        s_sl_of2 = (int16_t *)malloc(sizeof(int16_t) * (size_t)(s_span_count > 0 ? s_span_count : 1));
        if (s_sl_of2) for (i = 0; i < (uint32_t)s_span_count; i++) s_sl_of2[i] = -1;
    }
    for (i = 0; i < nl; i++) {
        uint32_t w[11]; int j;
        SideLoop *L = &s_sl[s_sl_n];
        memcpy(w, blob + pos + 8 + (size_t)i * 44u, 44u);
        L->D = (int)w[0]; L->A = (int)w[1]; L->c0 = (int)w[2]; L->cN = (int)w[3];
        L->a1_lo = (int)w[4]; L->a1_hi = (int)w[5]; L->a2_lo = (int)w[6]; L->a2_hi = (int)w[7];
        L->side = (int)w[8]; L->c1_hi = (int)w[9]; L->cN_lo = (int)w[10];
        if (L->c0 < 0 || L->cN < L->c0 || L->cN >= s_span_count ||
            L->c1_hi < L->c0 || L->c1_hi > L->cN || L->cN_lo < L->c0 || L->cN_lo > L->cN ||
            L->a1_lo < 0 || L->a1_hi < L->a1_lo || L->a1_hi >= s_span_count ||
            L->a2_lo < 0 || L->a2_hi < L->a2_lo || L->a2_hi >= s_span_count) continue;
        L->mate = -1; L->fmate = -1;
        for (j = L->a1_lo; j <= L->a1_hi; j++) sl_mark(j, s_sl_n * 4 + 0);
        for (j = L->c0; j <= L->c1_hi; j++) sl_mark(j, s_sl_n * 4 + 1);
        for (j = L->a2_lo; j <= L->a2_hi; j++) sl_mark(j, s_sl_n * 4 + 2);
        for (j = L->cN_lo; j <= L->cN; j++) sl_mark(j, s_sl_n * 4 + 3);
        TD5_LOG_I(LOG_TAG, "side link: loop %d D=%d A=%d corridor %d..%d mouths %d..%d (flush %d..%d) / %d..%d (flush %d..%d) side %d",
                  s_sl_n, L->D, L->A, L->c0, L->cN, L->a1_lo, L->a1_hi, L->c0, L->c1_hi, L->a2_lo, L->a2_hi, L->cN_lo, L->cN, L->side);
        s_sl_n++;
    }
    if (s_sl_of2) {   /* [1029 X] two loops whose DEPARTURE mouths share main spans are one decision for the AI */
        int a, b;
        for (a = 0; a < s_sl_n; a++)
            for (b = a + 1; b < s_sl_n; b++)
                if (s_sl[a].a1_lo <= s_sl[b].a1_hi && s_sl[b].a1_lo <= s_sl[a].a1_hi &&
                    s_sl[a].mate < 0 && s_sl[b].mate < 0 && s_sl[a].D != s_sl[b].D) {
                    s_sl[a].mate = b; s_sl[b].mate = a;
                    TD5_LOG_I(LOG_TAG, "side link: loops %d (D=%d) and %d (D=%d) share departure spans %d..%d",
                              a, s_sl[a].D, b, s_sl[b].D,
                              s_sl[a].a1_lo > s_sl[b].a1_lo ? s_sl[a].a1_lo : s_sl[b].a1_lo,
                              s_sl[a].a1_hi < s_sl[b].a1_hi ? s_sl[a].a1_hi : s_sl[b].a1_hi);
                }
    }
    if (s_sl_n == 0) sl_free();
    return end;
}

/* Lane of `span` whose quad contains the integer world point (px, pz) within `tol` world units
 * (0 = strictly inside), or -1. The tolerance bridges the sliver that a mouth's near row leaves
 * against the road's rail: the row is a chord of the road's edge, and a probe in the sliver is on
 * neither span, so without it a slow car presses against a wall that is not there. */
static int sl_lane_at(int span, int32_t px, int32_t pz, int32_t tol)
{
    const TD5_StripSpan *sp;
    int lane, lc;
    if (span < 0 || span >= s_span_count || !s_vertex_table) return -1;
    sp = &s_span_array[span];
    lc = span_lane_count(sp); if (lc < 1) lc = 1;
    for (lane = 0; lane < lc; lane++) {
        int vl0, vl1, vr0, vr1, k, pos = 0, neg = 0;
        const TD5_StripVertex *v[4];
        int32_t x[4], z[4];
        get_quad_vertices(sp, lane, &vl0, &vl1, &vr0, &vr1);
        v[0] = vertex_at(vl0); v[1] = vertex_at(vl1); v[2] = vertex_at(vr1); v[3] = vertex_at(vr0);
        if (!v[0] || !v[1] || !v[2] || !v[3]) continue;
        for (k = 0; k < 4; k++) { x[k] = sp->origin_x + v[k]->x; z[k] = sp->origin_z + v[k]->z; }
        for (k = 0; k < 4; k++) {
            const int j = (k + 1) & 3;
            const int64_t ex = (int64_t)x[j] - x[k], ez = (int64_t)z[j] - z[k];
            const int64_t cr = ex * ((int64_t)pz - z[k]) - ez * ((int64_t)px - x[k]);
            const int64_t th = (tol > 0) ? (int64_t)tol * (int64_t)sqrt((double)(ex * ex + ez * ez)) : 0;
            if (cr > th) pos = 1; else if (cr < -th) neg = 1;
        }
        if (!(pos && neg)) return lane;
    }
    return -1;
}

/* The spans a probe on `span` may cross to through its link `k` (0, or [1029 X] 1 = the second loop on a
 * shared mouth), as an inclusive range (lo..hi); 0 when `span` has no such link. */
static int sl_targets(int span, int k, int *lo, int *hi)
{
    const int16_t *of = k ? s_sl_of2 : s_sl_of;
    const int e = (s_sl_n > 0 && of && span >= 0 && span < s_span_count) ? (int)of[span] : -1;
    const SideLoop *L;
    if (e < 0) return 0;
    L = &s_sl[e >> 2];
    switch (e & 3) {
    case 0: *lo = L->c0; *hi = L->c1_hi; return 1;
    case 1: *lo = L->a1_lo; *hi = L->a1_hi; return 1;
    case 2: *lo = L->cN_lo; *hi = L->cN; return 1;
    default: *lo = L->a2_lo; *hi = L->a2_hi; return 1;
    }
}

/* A probe that has LEFT `span` and lies inside a span on the other side of a side link: the span
 * and lane it is now on. */
static int sl_try_cross(int span, int32_t px, int32_t pz, int *new_span, int *new_sub)
{
    int lo, hi, s, k;
    if (!sl_targets(span, 0, &lo, &hi)) return 0;
    if (sl_lane_at(span, px, pz, 0) >= 0) return 0;       /* still on this span */
    for (k = 0; k < 2; k++) {                             /* [1029 X] k = 1: the other loop of a shared mouth */
        if (k && !sl_targets(span, 1, &lo, &hi)) break;
        for (s = lo; s <= hi; s++) {
            const int lane = sl_lane_at(s, px, pz, SL_TOL);
            if (lane >= 0) { *new_span = s; *new_sub = lane; return 1; }
        }
    }
    return 0;
}

/* Is the probe standing in the span across a side link of `span`? Then `span`'s rail is open there. */
static int sl_open(int span, int32_t px, int32_t pz)
{
    int lo, hi, s, k;
    for (k = 0; k < 2; k++) {
        if (!sl_targets(span, k, &lo, &hi)) break;
        for (s = lo; s <= hi; s++)
            if (sl_lane_at(s, px, pz, SL_TOL) >= 0) return 1;
    }
    return 0;
}

/* AI: `span` is the DEPARTURE span of a block loop; its first corridor span, else -1. */
int td5_track_loop_departure(int span, int *arrival)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].D == span) { if (arrival) *arrival = s_sl[i].A; return s_sl[i].c0; }
    return -1;
}

/* AI: `span` lies in a loop's DEPARTURE mouth (a1_lo..a1_hi): the first corridor span, and the departure
 * span D (the key of the car's fork commitment) in *dep; else -1. Any mouth span leads into the corridor,
 * because the car crosses the road's right rail wherever the street opening is, not only at D. */
int td5_track_loop_mouth_target(int span, int *dep)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (span >= s_sl[i].a1_lo && span <= s_sl[i].a1_hi) {
            /* the path only turns in from the middle of the opening: a car that aims into the street
             * from its first span cuts the upstream corner and meets the road's wall */
            if (span < s_sl[i].a1_lo + (s_sl[i].a1_hi - s_sl[i].a1_lo + 1) * s_sl_jump_pct / 100) return -1;
            if (dep) *dep = s_sl[i].D;
            return s_sl[i].c0;
        }
    return -1;
}

/* AI: `span` lies anywhere in a loop's departure mouth: its departure span D (the key of the car's fork
 * commitment), else -1. */
int td5_track_loop_in_mouth(int span)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (span >= s_sl[i].a1_lo && span <= s_sl[i].a1_hi) return s_sl[i].D;
    return -1;
}

/* [ROUND 1029 X] SHARED MOUTHS. The loop whose departure span is `dep`: the departure span D of the loop
 * whose departure mouth shares main spans with it (its "mate", the other side of the same cross street),
 * else -1. Only a level built with shared mouths and TD5RE_GEO_LOOP_SHARED_MOUTH on has mates. */
int td5_track_loop_mate_dep(int dep)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].D == dep) return s_sl[i].mate >= 0 ? s_sl[s_sl[i].mate].D : -1;
    return -1;
}

/* [ROUND 1029 X] `span` lies in a loop's departure mouth: that loop's D, preferring the loop whose D is
 * `prefer` when two mouths cover the span; else -1. */
int td5_track_loop_in_mouth_pref(int span, int prefer)
{
    int i, first = -1;
    for (i = 0; i < s_sl_n; i++)
        if (span >= s_sl[i].a1_lo && span <= s_sl[i].a1_hi) {
            if (s_sl[i].D == prefer) return prefer;
            if (first < 0) first = s_sl[i].D;
        }
    return first;
}

/* [ROUND 1029 X] td5_track_loop_mouth_target for ONE loop (the one departing at `dep`): its first corridor
 * span when `span` is in the turning-in part of that loop's opening, else -1. */
int td5_track_loop_mouth_target_dep(int span, int dep)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].D == dep && span >= s_sl[i].a1_lo && span <= s_sl[i].a1_hi) {
            if (span < s_sl[i].a1_lo + (s_sl[i].a1_hi - s_sl[i].a1_lo + 1) * s_sl_jump_pct / 100) return -1;
            return s_sl[i].c0;
        }
    return -1;
}

/* [ROUND 1029 X] 1 when this track has at least one pair of loops sharing a departure mouth, or a loop paired
 * with a real fork (s_sl[].fmate). */
int td5_track_loop_has_shared(void)
{
    int i;
    for (i = 0; i < s_sl_n; i++) if (s_sl[i].mate >= 0 || s_sl[i].fmate >= 0) return 1;
    return 0;
}

/* [ROUND 1029 X] A loop whose departure mouth starts inside a REAL fork's decision zone (TD5RE_AI_LOOP_FORK_PAIR spans
 * either side of the fork's span F, corridor on the other side of the road): the fork's F, else -1. The AI decides
 * the loop and the fork as one three-way choice instead of two decisions a few spans apart. */
int td5_track_loop_fork_mate(int dep)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].D == dep) return s_sl[i].fmate;
    return -1;
}

/* the loop departing at `dep`, if any, whose fork mate is real fork span `f` */
int td5_track_fork_loop_mate(int f)
{
    int i;
    if (f < 0) return -1;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].fmate == f) return s_sl[i].D;
    return -1;
}

/* [ROUND 1020 N] `span` lies within `pad` spans of any loop mouth (a1 departure, a2 arrival). */
int td5_track_loop_near_mouth(int span, int pad)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if ((span >= s_sl[i].a1_lo - pad && span <= s_sl[i].a1_hi + pad) || (span >= s_sl[i].a2_lo - pad && span <= s_sl[i].a2_hi + pad)) return 1;
    return 0;
}

/* [ROUND 1020 N] distance in spans to the nearest loop arrival mouth (a2_lo..a2_hi) ahead of `span`, 0 inside it, -1 beyond `maxd`. */
int td5_track_loop_arrival_dist(int span, int maxd)
{
    int i, best = -1;
    for (i = 0; i < s_sl_n; i++) {
        int d;
        if (span > s_sl[i].a2_hi) continue;
        d = span >= s_sl[i].a2_lo ? 0 : s_sl[i].a2_lo - span;
        if (d <= maxd && (best < 0 || d < best)) best = d;
    }
    return best;
}

/* The block loop whose corridor holds `span` (index), or -1. */
int td5_track_loop_of_corridor(int span)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (span >= s_sl[i].c0 && span <= s_sl[i].cN) return i;
    return -1;
}

int td5_track_loop_count(void) { return s_sl_n; }

/* [ROUND 1019 V] 1 when the block loop whose DEPARTURE span is `span` leaves through the road's LEFT side
 * (SLNK side word 1), else 0. */
int td5_track_loop_side(int span)
{
    int i;
    for (i = 0; i < s_sl_n; i++)
        if (s_sl[i].D == span) return s_sl[i].side == 1 ? 1 : 0;
    return 0;
}

/* [ROUND 1019 V] 1 when the corridor of the type-8 / type-11 fork span `span` lies on the LEFT of travel. */
int td5_track_fork_is_left(int span)
{
    return fork_is_left(span) ? 1 : 0;
}

/* [round F FD item 1] Which side of the road the corridor holding `span` lies on: 1 LEFT, 2 RIGHT, 0 not a
 * fork corridor span (main ring, pad, block loop, TD6). Walks the type-8 spans of the ring once per load. */
int td5_track_corridor_side(int span)
{
    static int8_t *s_cs = NULL;
    int q, j, ring = g_td5.track_span_ring_length;
    if (!s_span_array || span < 0 || span >= s_span_count) return 0;
    if (!s_corr_side_valid) {
        free(s_cs);
        s_cs = (int8_t *)calloc((size_t)s_span_count, 1);
        s_corr_side_valid = 1;
        if (ring <= 0 || ring > s_span_count) ring = s_span_count;
        for (q = 0; s_cs && q < ring; q++)
            if (s_span_array[q].span_type == 8) {
                const int b = (int)s_span_array[q].link_next, c = fork_is_left(q) ? 1 : 2;
                if (b < ring) continue;
                for (j = b; j >= 0 && j < s_span_count && j < b + 1200; j++) {
                    s_cs[j] = (int8_t)c;
                    if (s_span_array[j].span_type == 10) break;
                }
            }
        for (q = 0; s_cs && q < s_span_count; q++)
            if (td5_track_loop_of_corridor(q) >= 0) s_cs[q] = 0;
    }
    return s_cs ? s_cs[span] : 0;
}

/* [round F FD item 1] FORK LANE CONTINUITY audit (static, deterministic). For every lane of every fork-related
 * span -- F (type 8, forward, committed), a corridor end (type 10, forward), a corridor start (type 9, backward)
 * and R (type 11, backward = oncoming) -- ask the two PREDICTIVE lane steps that do not re-walk the quads, the
 * lane-assist look-ahead (laneassist_step_forward, forward only) and the traffic target
 * (td5_track_traffic_next_span), where the car lands, and measure how far the lane it is given starts from where
 * the lane it left ends: the midpoint of the source lane's exit edge against the midpoint of the destination
 * lane's entry edge (raw strip rows: near row left_vertex_index, far row right_vertex_index). More than 60 % of
 * the destination lane's width apart = a jump across lanes. Counted separately for LEFT and RIGHT forks.
 * out[0..3] = left steps, left jumps, right steps, right jumps. Logs the first jumps of each side. */
static int fla_edge_mid(int span, int lane, int far_row, double *x, double *z, double *w)
{
    const TD5_StripSpan *sp;
    const TD5_StripVertex *a, *b;
    int n, base;
    if (span < 0 || span >= s_span_count) return 0;
    sp = &s_span_array[span];
    n = span_lane_count(sp);
    if (lane < 0 || lane >= n) return 0;
    base = far_row ? (int)sp->right_vertex_index : (int)sp->left_vertex_index;
    a = vertex_at(base + lane); b = vertex_at(base + lane + 1);
    if (!a || !b) return 0;
    *x = sp->origin_x + 0.5 * ((double)a->x + (double)b->x);
    *z = sp->origin_z + 0.5 * ((double)a->z + (double)b->z);
    *w = sqrt(((double)a->x - b->x) * ((double)a->x - b->x) + ((double)a->z - b->z) * ((double)a->z - b->z));
    return 1;
}
static void fla_check(int src, int lane, int fwd, int dst, int dsub, int left, const char *who, unsigned out[4])
{
    double sx, sz, sw, dx, dz, dw, d;
    if (dst < 0) return;
    if (!fla_edge_mid(src, lane, fwd, &sx, &sz, &sw) || !fla_edge_mid(dst, dsub, !fwd, &dx, &dz, &dw)) return;
    d = sqrt((sx - dx) * (sx - dx) + (sz - dz) * (sz - dz));
    out[left ? 0 : 2]++;
    if (d > 0.6 * (dw > 1.0 ? dw : 1.0)) {
        out[left ? 1 : 3]++;
        if (out[left ? 1 : 3] <= 4u)
            TD5_LOG_I(LOG_TAG, "[FORKLANE] %s fork: %s step span %d lane %d (type %d, %s) -> span %d lane %d starts %.0f "
                      "from where it left (lane width %.0f)", left ? "LEFT" : "right", who, src, lane,
                      s_span_array[src].span_type, fwd ? "forward" : "backward", dst, dsub, d, dw);
    }
}
void td5_track_fork_lane_audit(unsigned out[4])
{
    int q, j, ring = g_td5.track_span_ring_length;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!s_span_array || !s_vertex_table) return;
    if (ring <= 0 || ring > s_span_count) ring = s_span_count;
    for (q = 0; q < s_span_count; q++) {
        const int t = s_span_array[q].span_type;
        const int n = span_lane_count(&s_span_array[q]);
        int wide = -1, loop = 0, k;
        if (t == 8 && q < ring) wide = q;
        else if (t == 11 && q < ring) wide = q;
        else if (t == 10 && q >= ring) wide = (int)s_span_array[q].link_next;   /* corridors only: the ring's */
        else if (t == 9 && q >= ring) wide = (int)s_span_array[q].link_prev;    /* 0 / ring-1 are sentinels */
        if (wide < 0 || wide >= s_span_count) continue;
        for (k = 0; k < s_sl_n; k++) if (s_sl[k].D == wide || s_sl[k].A == wide) loop = 1;
        if (loop) continue;                     /* block-loop mouths cross by containment, not by lanes */
        for (j = 0; j < n; j++) {
            const int left = fork_is_left(wide);
            int ds = -1, dsub = 0, ns = 0, nsub = 0;
            if (t == 8 || t == 10) {
                if (laneassist_step_forward(q, j, 1, &ns, &nsub)) fla_check(q, j, 1, ns, nsub, left, "lane-assist", out);
                ds = td5_track_traffic_next_span(q, j, 1, &dsub);
                if (ds >= 0) fla_check(q, j, 1, ds, dsub, left, "traffic", out);
            } else {
                ds = td5_track_traffic_next_span(q, j, 0, &dsub);
                if (ds >= 0) fla_check(q, j, 0, ds, dsub, left, "traffic", out);
            }
        }
    }
    TD5_LOG_I(LOG_TAG, "[FORKLANE] fork lane continuity: LEFT forks %u steps / %u lane jumps, right forks %u / %u",
              out[0], out[1], out[2], out[3]);
}

/* [round F FD item 1] DEV: signed distance (world units, + = inside the road) of a 24.8 point to the LEFT and
 * RIGHT rail lines of `span`, the same lines the forward wall resolver tests (left: near row point 0 -> far row
 * point 0, right: point `lanes` of each row). Returns 0 when the span has no geometry. */
int td5_track_rail_dists(int span, int32_t x, int32_t z, int *dl, int *dr)
{
    const TD5_StripSpan *sp;
    const TD5_StripVertex *ln, *lf, *rn, *rf;
    int lc;
    double px, pz, ax, az, bx, bz, cx, cz, ex, ez, sl, sr;
    if (!s_span_array || span < 0 || span >= s_span_count) return 0;
    sp = &s_span_array[span];
    lc = span_lane_count(sp); if (lc < 1) lc = 1;
    ln = vertex_at((int)sp->left_vertex_index);  lf = vertex_at((int)sp->right_vertex_index);
    rn = vertex_at((int)sp->left_vertex_index + lc); rf = vertex_at((int)sp->right_vertex_index + lc);
    if (!ln || !lf || !rn || !rf) return 0;
    px = (double)FP_TRUNC(x) - sp->origin_x; pz = (double)FP_TRUNC(z) - sp->origin_z;
    ax = ln->x; az = ln->z; bx = lf->x; bz = lf->z;          /* left rail */
    cx = rn->x; cz = rn->z; ex = rf->x; ez = rf->z;          /* right rail */
    {
        double lx = bx - ax, lz = bz - az, ll = sqrt(lx * lx + lz * lz);
        double rx = ex - cx, rz = ez - cz, rl = sqrt(rx * rx + rz * rz);
        if (ll < 1.0 || rl < 1.0) return 0;
        sl = ((px - ax) * lz - (pz - az) * lx) / ll;         /* side of the left rail line */
        sr = ((px - cx) * rz - (pz - cz) * rx) / rl;         /* side of the right rail line */
        /* orient: the right rail's near point is inside the left rail; the left rail's near point inside the right */
        if (((cx - ax) * lz - (cz - az) * lx) < 0.0) sl = -sl;
        if (((ax - cx) * rz - (az - cz) * rx) < 0.0) sr = -sr;
    }
    if (dl) *dl = (int)sl;
    if (dr) *dr = (int)sr;
    return 1;
}

/* [round F FD item 1] The EXIT of the fork corridor that holds `span`: its last span (type 10, walked forward
 * from `span`), the span it links on to (the rejoin R) and the two ends of that last span's FAR row (world
 * units: row point 0 = the corridor's left edge, point `lanes` = its right edge). Returns 0 when `span` is not
 * on a fork corridor or the walk does not reach a type 10 within 1200 spans. */
int td5_track_corridor_exit(int span, int *last, int *rejoin, int *lx, int *lz, int *rx, int *rz)
{
    int q, lc;
    const TD5_StripSpan *sp;
    const TD5_StripVertex *a, *b;
    if (!s_span_array || span < 0 || span >= s_span_count || !td5_track_corridor_side(span)) return 0;
    for (q = span; q < s_span_count && q < span + 1200; q++)
        if (s_span_array[q].span_type == 10) break;
    if (q >= s_span_count || q >= span + 1200) return 0;
    sp = &s_span_array[q];
    lc = span_lane_count(sp); if (lc < 1) lc = 1;
    a = vertex_at((int)sp->right_vertex_index);
    b = vertex_at((int)sp->right_vertex_index + lc);
    if (!a || !b) return 0;
    if (last) *last = q;
    if (rejoin) *rejoin = (int)sp->link_next;
    if (lx) *lx = sp->origin_x + a->x;
    if (lz) *lz = sp->origin_z + a->z;
    if (rx) *rx = sp->origin_x + b->x;
    if (rz) *rz = sp->origin_z + b->z;
    return 1;
}

/* [round F FD item 1] How many forks of the ring (type 8) have their corridor on the LEFT. */
int td5_track_left_fork_count(void)
{
    int q, n = 0, ring = g_td5.track_span_ring_length;
    if (!s_span_array) return 0;
    if (ring <= 0 || ring > s_span_count) ring = s_span_count;
    for (q = 0; q < ring; q++) if (s_span_array[q].span_type == 8 && fork_is_left(q)) n++;
    return n;
}

/* [round F FD item 1] The lane quad of `span` that holds the world point (24.8 x/z), -1 when outside. */
int td5_track_lane_at_world(int span, int32_t x, int32_t z)
{
    if (!s_span_array || span < 0 || span >= s_span_count) return -1;
    return sl_lane_at(span, FP_TRUNC(x), FP_TRUNC(z), 0);
}

/* ===== [R1023 D] median gaps (see the MedGap note at the top of the file) ====== */
#define MG_MIN_GAP 700   /* world units: a gap narrower than this is within SL_TOL of BOTH roads (the probe would flap) */

static void mg_free(void)
{
    free(s_mg);    s_mg = NULL;
    free(s_mg_of); s_mg_of = NULL;
    s_mg_n = 0;
}

/* The facing edge of `span` (its right edge when `right`, else its left edge): near and far end in
 * integer world units. Same quad corners as sl_lane_at (outermost lane), so type offsets agree. */
static int mg_edge(int span, int right, int32_t *nx, int32_t *nz, int32_t *fx, int32_t *fz)
{
    const TD5_StripSpan *sp;
    int lc, vl0, vl1, vr0, vr1;
    const TD5_StripVertex *a, *b, *c, *d;
    if (span < 0 || span >= s_span_count || !s_vertex_table) return 0;
    sp = &s_span_array[span];
    lc = span_lane_count(sp); if (lc < 1) lc = 1;
    get_quad_vertices(sp, right ? lc - 1 : 0, &vl0, &vl1, &vr0, &vr1);
    a = vertex_at(vl0); b = vertex_at(vl1); c = vertex_at(vr1); d = vertex_at(vr0);
    if (!a || !b || !c || !d) return 0;
    if (right) { *nx = sp->origin_x + b->x; *nz = sp->origin_z + b->z; *fx = sp->origin_x + c->x; *fz = sp->origin_z + c->z; }
    else       { *nx = sp->origin_x + a->x; *nz = sp->origin_z + a->z; *fx = sp->origin_x + d->x; *fz = sp->origin_z + d->z; }
    return 1;
}

/* The four corners of run g's paved gap: main facing edge (near of m0 .. far of m1) and the corridor's
 * facing edge (near of c0 .. far of c1), as a loop. */
static int mg_corners(const MedGap *g, int32_t x[4], int32_t z[4])
{
    int32_t anx, anz, afx, afz, bnx, bnz, bfx, bfz, t0, t1;
    if (!mg_edge(g->m0, g->side == 0, &anx, &anz, &t0, &t1)) return 0;
    if (!mg_edge(g->m1, g->side == 0, &t0, &t1, &afx, &afz)) return 0;
    if (!mg_edge(g->c0, g->side != 0, &bnx, &bnz, &t0, &t1)) return 0;
    if (!mg_edge(g->c1, g->side != 0, &t0, &t1, &bfx, &bfz)) return 0;
    x[0] = anx; z[0] = anz; x[1] = afx; z[1] = afz; x[2] = bfx; z[2] = bfz; x[3] = bnx; z[3] = bnz;
    return 1;
}

static int mg_in_tri(int32_t px, int32_t pz, int32_t ax, int32_t az, int32_t bx, int32_t bz, int32_t cx, int32_t cz)
{
    const int64_t d1 = (int64_t)(bx - ax) * (pz - az) - (int64_t)(bz - az) * (px - ax);
    const int64_t d2 = (int64_t)(cx - bx) * (pz - bz) - (int64_t)(cz - bz) * (px - bx);
    const int64_t d3 = (int64_t)(ax - cx) * (pz - cz) - (int64_t)(az - cz) * (px - cx);
    return !(((d1 < 0) || (d2 < 0) || (d3 < 0)) && ((d1 > 0) || (d2 > 0) || (d3 > 0)));
}

/* Is (px, pz) inside the paved gap of run g? */
static int mg_in_gap(const MedGap *g, int32_t px, int32_t pz)
{
    int32_t x[4], z[4];
    if (!mg_corners(g, x, z)) return 0;
    return mg_in_tri(px, pz, x[0], z[0], x[1], z[1], x[2], z[2]) ||
           mg_in_tri(px, pz, x[0], z[0], x[2], z[2], x[3], z[3]);
}

/* [ROUND 1030 E item 10] THE MEDIAN NOSE. "crashing into the median at span 62 displaces the car instead
 * of crashing". MEASURED (TD5RE_MEDIAN_DRIVE=62,300): run 0 opens the main road's right rail over spans
 * 57..61 (mg_open), so a car angling into the gap has its right probes past the rail line with no contact;
 * the tick its front probe leaves the gap's far end into the green island it is 413 units past the now
 * closed rail, and the rail response shoves the whole car 417 units SIDEWAYS in one tick (speed 300 -> 240,
 * then it slides on). The island's END FACE -- the line across the median from the main edge to the
 * corridor edge at each end of the gap -- was never a wall. A probe inside the island within
 * MG_NOSE_DEPTH of an end face is now resolved against that face when it is shallower than the rail, i.e.
 * the way it actually came in: a head-on hit on the nose, with the approach speed taken along the road.
 * TD5RE_MEDIAN_NOSE=0 restores master. */
#define MG_NOSE_DEPTH 1200   /* world units past an end face that still count as "came through the nose" */

static int mg_nose_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) s_on = td5_env_flag_on("TD5RE_MEDIAN_NOSE");
    return s_on;
}

/* The shallowest end-face penetration of (px,pz) into a median island, with the face's normal pointing
 * back into the gap (the push direction). 0 when the point is not just past any gap end. */
static int mg_nose_hit(int32_t px, int32_t pz, int32_t *pen, double *nx_out, double *nz_out)
{
    int i, end, found = 0;
    double bd = 1e30, bnx = 0.0, bnz = 0.0;
    if (s_mg_off || s_mg_n <= 0) return 0;
    for (i = 0; i < s_mg_n; i++) {
        int32_t x[4], z[4];
        if (!mg_corners(&s_mg[i], x, z)) continue;
        /* corners: 0 main near, 1 main far, 2 corridor far, 3 corridor near */
        for (end = 0; end < 2; end++) {
            const int ia = end ? 1 : 0, ib = end ? 2 : 3, ic = end ? 0 : 1;
            const double ax = x[ia], az = z[ia], ux = (double)x[ib] - ax, uz = (double)z[ib] - az;
            const double ul2 = ux * ux + uz * uz;
            double s, nx, nz, nl, d;
            if (ul2 < 1.0) continue;
            s = (((double)px - ax) * ux + ((double)pz - az) * uz) / ul2;
            if (s < 0.0 || s > 1.0) continue;                   /* not between the two carriageways */
            nl = sqrt(ul2); nx = uz / nl; nz = -ux / nl;
            if ((ax - x[ic]) * nx + (az - z[ic]) * nz < 0.0) { nx = -nx; nz = -nz; }  /* away from the gap */
            d = ((double)px - ax) * nx + ((double)pz - az) * nz;
            if (d <= 0.0 || d > MG_NOSE_DEPTH) continue;         /* in the gap, or deep in the island */
            if (d < bd) { bd = d; bnx = -nx; bnz = -nz; found = 1; }
        }
    }
    if (!found) return 0;
    *pen = -(int32_t)(bd + 0.5);
    *nx_out = bnx; *nz_out = bnz;
    return 1;
}

/* Is (px, pz) inside the paved gap of ANY linked run? (The engine knob off: never.) */
static int mg_point_in_gap(int32_t px, int32_t pz)
{
    int i;
    if (s_mg_off || s_mg_n <= 0) return 0;
    for (i = 0; i < s_mg_n; i++)
        if (mg_in_gap(&s_mg[i], px, pz)) return 1;
    return 0;
}

/* Parse the trailer at `pos`; returns the offset just past it (pos unchanged when there is none). */
static size_t mg_parse(const uint8_t *blob, size_t size, size_t pos)
{
    uint32_t magic, nr, i;
    size_t end;
    int q, bad_gap = 0, bad_type = 0;
    if (s_mg_off < 0) s_mg_off = td5_env_flag_on("TD5RE_GEO_FORK_GAP_ENGINE") ? 0 : 1;
    if (!blob || pos + 8 > size) return pos;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x5041474Du) return pos;
    memcpy(&nr, blob + pos + 4, 4);
    if (nr == 0 || nr > 256u || pos + 8 + (size_t)nr * 20u > size) return pos;
    end = pos + 8 + (size_t)nr * 20u;
    s_mg = (MedGap *)calloc((size_t)nr, sizeof(MedGap));
    s_mg_of = (int16_t *)malloc(sizeof(int16_t) * (size_t)(s_span_count > 0 ? s_span_count : 1));
    if (!s_mg || !s_mg_of) { mg_free(); return end; }
    for (q = 0; q < s_span_count; q++) s_mg_of[q] = -1;
    for (i = 0; i < nr; i++) {
        uint32_t w[5]; int j, ok = 1;
        MedGap *g = &s_mg[s_mg_n];
        int32_t x[4], z[4];
        double d0, d1;
        memcpy(w, blob + pos + 8 + (size_t)i * 20u, 20u);
        g->m0 = (int)w[0]; g->m1 = (int)w[1]; g->c0 = (int)w[2]; g->c1 = (int)w[3]; g->side = (int)w[4];
        if (g->m0 < 0 || g->m1 < g->m0 || g->m1 >= s_span_count ||
            g->c0 < 0 || g->c1 < g->c0 || g->c1 >= s_span_count || g->side < 0 || g->side > 1) continue;
        for (j = g->m0; j <= g->m1 && ok; j++) { const int t = s_span_array[j].span_type; if (t >= 8 && t <= 11) ok = 0; }
        for (j = g->c0; j <= g->c1 && ok; j++) { const int t = s_span_array[j].span_type; if (t >= 8 && t <= 11) ok = 0; }
        if (!ok) { bad_type++; continue; }
        if (!mg_corners(g, x, z)) continue;
        d0 = sqrt(((double)x[0] - x[3]) * ((double)x[0] - x[3]) + ((double)z[0] - z[3]) * ((double)z[0] - z[3]));
        d1 = sqrt(((double)x[1] - x[2]) * ((double)x[1] - x[2]) + ((double)z[1] - z[2]) * ((double)z[1] - z[2]));
        if (d0 < MG_MIN_GAP || d1 < MG_MIN_GAP) { bad_gap++; continue; }
        for (j = g->m0; j <= g->m1; j++) s_mg_of[j] = (int16_t)(s_mg_n * 2 + 0);
        for (j = g->c0; j <= g->c1; j++) s_mg_of[j] = (int16_t)(s_mg_n * 2 + 1);
        TD5_LOG_I(LOG_TAG, "median gap: run %d main %d..%d <-> corridor %d..%d side %d, gap %.0f..%.0f units",
                  s_mg_n, g->m0, g->m1, g->c0, g->c1, g->side, d0, d1);
        s_mg_n++;
    }
    TD5_LOG_I(LOG_TAG, "median gaps: %d run(s) linked of %u in the strip (%d refused: sentinel span, %d: gap < %d units)",
              s_mg_n, (unsigned)nr, bad_type, bad_gap, MG_MIN_GAP);
    if (s_mg_n == 0) mg_free();
    return end;
}

/* The spans across the gap from `span` (inclusive range lo..hi) and the run; 0 when `span` has none. */
static int mg_targets(int span, int *lo, int *hi, const MedGap **gp)
{
    /* TD5RE_GEO_FORK_GAP_ENGINE=0: the runs stay parsed (the dev driver reads them) but no span has a partner */
    const int e = (!s_mg_off && s_mg_n > 0 && s_mg_of && span >= 0 && span < s_span_count) ? (int)s_mg_of[span] : -1;
    const MedGap *g;
    if (e < 0) return 0;
    g = &s_mg[e >> 1];
    if (e & 1) { *lo = g->m0; *hi = g->m1; } else { *lo = g->c0; *hi = g->c1; }
    *gp = g;
    return 1;
}

/* A probe that has LEFT `span` and lies inside the span across the gap: the span and lane it is now on. */
static int mg_try_cross(int span, int32_t px, int32_t pz, int *new_span, int *new_sub)
{
    int lo, hi, s;
    const MedGap *g;
    if (!mg_targets(span, &lo, &hi, &g)) return 0;
    if (sl_lane_at(span, px, pz, 0) >= 0) return 0;       /* still on this span */
    for (s = lo; s <= hi; s++) {
        const int lane = sl_lane_at(s, px, pz, SL_TOL);
        if (lane >= 0) { *new_span = s; *new_sub = lane; return 1; }
    }
    return 0;
}

/* Is the probe standing in the span across the gap of `span`, or in the paved gap itself? Then the
 * rail of `span` on that side is open there. */
static int mg_open(int span, int32_t px, int32_t pz)
{
    int lo, hi, s;
    const MedGap *g;
    if (!mg_targets(span, &lo, &hi, &g)) return 0;
    for (s = lo; s <= hi; s++)
        if (sl_lane_at(s, px, pz, SL_TOL) >= 0) return 1;
    return mg_in_gap(g, px, pz);
}

/* DEV/QA: the partner span across a median gap of `span` (a main span in a gap run, or a corridor span of
 * one) and the gap's centre; -1 when `span` is in none. */
int td5_track_gap_partner(int span, int32_t *cx, int32_t *cz)
{
    int lo, hi;
    const MedGap *g;
    int32_t x[4], z[4];
    if (!mg_targets(span, &lo, &hi, &g) || !mg_corners(g, x, z)) return -1;
    if (cx) *cx = (x[0] + x[1] + x[2] + x[3]) / 4;
    if (cz) *cz = (z[0] + z[1] + z[2] + z[3]) / 4;
    return (lo + hi) / 2;
}

int td5_track_gap_count(void) { return s_mg_n; }

#ifndef TD5RE_RELEASE
/* [R1023 D] DEV: TD5RE_GAP_DRIVE=<run> -- slot 0 is driven across median gap <run> by a pure-pursuit controller
 * (steer + throttle bits, same downstream path as a keyboard) so the crossing goes through the REAL physics,
 * walker and wall resolver. Leg 0 crosses main -> corridor: the main road's outer lane until TD5RE_GAP_DRIVE_TURN (1)
 * spans before the gap, then the corridor lane TD5RE_GAP_DRIVE_AIM (3) spans into the run. TD5RE_GAP_DRIVE_BACK=1 then
 * continues along the corridor and crosses back corridor -> main through the NEXT run of the same fork (leg 1).
 * Speed hold TD5RE_GAP_DRIVE_SPEED (units/tick, default 110 = 28 km/h). One [GAPDRIVE] line per tick of a leg's
 * window, a RESULT line per leg, then a clean quit (TD5RE_GAP_DRIVE_QUIT=0 keeps the game running).
 * TD5RE_GAP_DRIVE_STEER_SIGN=-1 (default, MEASURED: STEER_LEFT turns toward +x) / 1 flips the steer sense.
 * Compiled out of RELEASE. */
uint32_t td5_track_dev_gap_drive_bits(const TD5_Actor *a)
{
    static int s_run = -2, s_leg = 0, s_done = 0, s_started = 0, s_cross_tick = -1, s_contacts = 0, s_ticks = 0;
    static int s_prev_contact = 0, s_sign = -1, s_back = 0, s_quit = 1, s_lane = -1, s_reached = 0;
    static double s_vmax = 0.0;
    const MedGap *g;
    int span, ring, lc, tx = 0, ty = 0, tz = 0, aim_span, hold, turn, aim, from_corr, ls;
    double hx, hz, dx, dz, spd, vx, vz, err, yaw, v_target;
    uint32_t bits = 0;
    if (!a) return 0;
    if (s_run == -2) {
        s_run = td5_env_int("TD5RE_GAP_DRIVE", -1, -1, 255);
        s_sign = td5_env_int("TD5RE_GAP_DRIVE_STEER_SIGN", -1, -1, 1);
        s_lane = td5_env_int("TD5RE_GAP_DRIVE_LANE", -1, -1, 7);
        s_quit = td5_env_int("TD5RE_GAP_DRIVE_QUIT", 1, 0, 1);
        s_back = td5_env_int("TD5RE_GAP_DRIVE_BACK", 0, 0, 1);
    }
    if (s_run < 0 || s_run >= s_mg_n || s_done) return 0;
    g = &s_mg[s_run];
    span = (int)a->track_span_raw;
    ring = g->m0 > 0 ? g_td5.track_span_ring_length : 0;
    if (span < 0 || span >= s_span_count || ring <= 0) return 0;
    turn = td5_env_int("TD5RE_GAP_DRIVE_TURN", 1, 0, 8);
    aim  = td5_env_int("TD5RE_GAP_DRIVE_AIM", 3, 0, 12);
    from_corr = (s_leg == 1);

    vx = (double)a->linear_velocity_x / 256.0; vz = (double)a->linear_velocity_z / 256.0;
    spd = sqrt(vx * vx + vz * vz);
    yaw = (double)(a->display_angles.yaw & 0xFFF) * (2.0 * 3.14159265358979323846 / 4096.0);
    if (spd > 20.0) { hx = vx / spd; hz = vz / spd; } else { hx = sin(yaw); hz = cos(yaw); }

    /* the aim point */
    if (!from_corr) {
        hold = (span < ring) && (span < g->m0 - turn);
        if (hold) {
            aim_span = span + 4; if (aim_span >= ring) aim_span = ring - 1;
            lc = span_lane_count(&s_span_array[aim_span]);
            ls = (g->side == 0) ? lc - 1 : 0;                         /* the main lane next to the median */
        } else {
            aim_span = g->c0 + aim;
            if (span >= ring && span + 4 > aim_span) aim_span = span + 4;   /* on the corridor: keep aiming ahead along it */
            if (aim_span >= s_span_count) aim_span = s_span_count - 1;
            lc = span_lane_count(&s_span_array[aim_span]);
            ls = (s_lane >= 0) ? s_lane : (g->side == 0 ? 0 : lc - 1); /* the corridor lane next to the median */
            if (ls >= lc) ls = lc - 1;
        }
    } else {
        hold = (span >= ring) && (span < g->c0 - turn);
        if (hold) {
            aim_span = span + 4; if (aim_span >= s_span_count) aim_span = s_span_count - 1;
            lc = span_lane_count(&s_span_array[aim_span]);
            ls = (g->side == 0) ? 0 : lc - 1;                          /* the corridor lane next to the median */
        } else {
            aim_span = g->m0 + aim;
            if (span < ring && span + 4 > aim_span) aim_span = span + 4;
            if (aim_span >= ring) aim_span = ring - 1;
            lc = span_lane_count(&s_span_array[aim_span]);
            ls = (g->side == 0) ? lc - 1 : 0;                          /* the main lane next to the median */
        }
    }
    if (!td5_track_get_span_lane_world(aim_span, ls, &tx, &ty, &tz)) return 0;
    dx = (double)FP_TRUNC(tx) - (double)FP_TRUNC(a->world_pos.x);   /* the lane centre is 24.8 */
    dz = (double)FP_TRUNC(tz) - (double)FP_TRUNC(a->world_pos.z);
    err = atan2(dx, dz) - atan2(hx, hz);
    while (err > 3.14159265358979) err -= 6.28318530717959;
    while (err < -3.14159265358979) err += 6.28318530717959;
    err *= (double)s_sign;
    /* MEASURED: STEER_LEFT turns the heading toward +x (atan2(x,z) grows), so x is on the LEFT when facing +z:
     * an angle error below zero (target toward -x) is a RIGHT turn, hence the default sign -1. */
    if (err > 0.03) bits |= (uint32_t)TD5_INPUT_STEER_RIGHT;
    else if (err < -0.03) bits |= (uint32_t)TD5_INPUT_STEER_LEFT;
    v_target = (double)td5_env_int("TD5RE_GAP_DRIVE_SPEED", 110, 20, 600);
    if (spd < v_target) bits |= (uint32_t)TD5_INPUT_THROTTLE;
    else if (spd > v_target * 1.4) bits |= (uint32_t)TD5_INPUT_BRAKE;

    /* record */
    {
        const int a0 = from_corr ? g->c0 - 6 : g->m0 - 6, a1 = from_corr ? g->m1 + 12 : g->c1 + 12;
        const int in_win = from_corr ? ((span >= ring && span >= a0) || (span < ring && span <= a1 && s_reached))
                                     : ((span < ring && span >= a0) || span >= ring);
        const int target_side = from_corr ? (span < ring) : (span >= ring);
        if (spd > 10.0) s_started = 1;
        if (s_started && in_win) {
            const int contact = (int)a->track_contact_flag;
            if (spd > s_vmax) s_vmax = spd;
            if (contact && !s_prev_contact) s_contacts++;
            s_prev_contact = contact;
            s_ticks++;
            if (from_corr && span >= ring && span >= g->c0) s_reached = 1;
            if (target_side && s_cross_tick < 0) s_cross_tick = s_ticks;
            if (s_ticks <= 500)
                TD5_LOG_I(LOG_TAG, "[GAPDRIVE] run=%d leg=%d t=%d span=%d sub=%d contact=%d spd=%.0f err=%.2f steer=%c pos=(%d,%d)",
                          s_run, s_leg, s_ticks, span, (int)((const int8_t *)a)[0x80 + 12], contact, spd, err * s_sign,
                          (bits & TD5_INPUT_STEER_RIGHT) ? 'R' : ((bits & TD5_INPUT_STEER_LEFT) ? 'L' : '-'),
                          FP_TRUNC(a->world_pos.x), FP_TRUNC(a->world_pos.z));
        }
        if (s_started && ((target_side && (from_corr ? span > g->m1 + 8 : span > g->c1 + 8)) || s_ticks > 900)) {
            TD5_LOG_I(LOG_TAG, "[GAPDRIVE] RESULT run=%d leg=%d (%s) main %d..%d corr %d..%d: crossed=%d (first on the far side at tick %d of %d), "
                      "wall contacts=%d, peak speed %.0f u/t, final span %d",
                      s_run, s_leg, from_corr ? "corridor->main" : "main->corridor", g->m0, g->m1, g->c0, g->c1,
                      s_cross_tick >= 0, s_cross_tick, s_ticks, s_contacts, s_vmax, span);
            if (s_back && s_leg == 0 && s_run + 1 < s_mg_n && s_mg[s_run + 1].c0 > g->c1) {
                s_leg = 1; s_run++; s_cross_tick = -1; s_contacts = 0; s_ticks = 0; s_prev_contact = 0; s_vmax = 0.0; s_reached = 0;
            } else {
                s_done = 1;
                if (s_quit) g_td5.quit_requested = 1;
            }
        }
    }
    return bits;
}

/* [ROUND 1030 E item 10] DEV: TD5RE_MEDIAN_DRIVE="<span>,<speed>" -- slot 0 holds the main road's lane next to
 * the median (TD5RE_MEDIAN_DRIVE_SIDE 1 = the median is on the RIGHT of travel, the shipped corridor side; 0 =
 * left) at <speed> units/tick, then from <span>-3 steers at a point 2000 units past the median-side edge of span
 * <span>+2, i.e. straight into the median. Same steer/throttle bits as a keyboard, so the impact goes through the
 * real physics, walker and wall resolver. One [MEDDRIVE] line per tick from <span>-6 (span, the wheel probes'
 * sub-lanes, wall-contact flag, speed, heading, and `edge` = how far the chassis centre is PAST the median-side
 * edge of its own span, + = in the median), a RESULT line after TD5RE_MEDIAN_DRIVE_TICKS (240), then a clean
 * quit (TD5RE_MEDIAN_DRIVE_QUIT=0 keeps running). Compiled out of RELEASE. */
static double md_edge_dist(int span, int right, int32_t px, int32_t pz)
{
    int32_t nx, nz, fx, fz, cx = 0, cy = 0, cz = 0;
    double ex, ez, el, ox, oz, s;
    if (!mg_edge(span, right, &nx, &nz, &fx, &fz)) return 0.0;
    ex = (double)fx - nx; ez = (double)fz - nz; el = sqrt(ex * ex + ez * ez);
    if (el < 1.0) return 0.0;
    ex /= el; ez /= el;
    ox = ez; oz = -ex;                                   /* a perpendicular; orient it away from the road centre */
    if (td5_track_get_span_lane_world(span, 0, &cx, &cy, &cz)) {
        s = ((double)FP_TRUNC(cx) - nx) * ox + ((double)FP_TRUNC(cz) - nz) * oz;
        if (s > 0) { ox = -ox; oz = -oz; }
    }
    return ((double)px - nx) * ox + ((double)pz - nz) * oz;
}

uint32_t td5_track_dev_median_drive_bits(const TD5_Actor *a)
{
    static int s_init = 0, s_span = -1, s_side = 1, s_quit = 1, s_done = 0, s_t = 0, s_max_t = 240;
    static int s_contacts = 0, s_prev = 0, s_first_hit = -1, s_sign = -1;
    static double s_speed = 200.0, s_vmax = 0.0, s_edge_max = -1e9, s_v_at_hit = -1.0, s_v_min_after = 1e9;
    int span, ring, lc, ls, tx = 0, ty = 0, tz = 0, aim;
    double vx, vz, spd, yaw, hx, hz, dx, dz, err, edge = 0.0;
    uint32_t bits = 0;
    if (!a) return 0;
    if (!s_init) {
        const char *e = getenv("TD5RE_MEDIAN_DRIVE");
        s_init = 1;
        if (e && e[0]) { int sp = -1, v = 200; if (sscanf(e, "%d,%d", &sp, &v) >= 1) { s_span = sp; s_speed = v; } }
        s_side  = td5_env_int("TD5RE_MEDIAN_DRIVE_SIDE", 1, 0, 1);
        s_quit  = td5_env_int("TD5RE_MEDIAN_DRIVE_QUIT", 1, 0, 1);
        s_max_t = td5_env_int("TD5RE_MEDIAN_DRIVE_TICKS", 240, 10, 5000);
        s_sign  = td5_env_int("TD5RE_GAP_DRIVE_STEER_SIGN", -1, -1, 1);
    }
    if (s_span < 0 || s_done) return 0;
    span = (int)a->track_span_raw;
    ring = g_td5.track_span_ring_length;
    if (span < 0 || span >= s_span_count || ring <= 0 || s_span + 2 >= ring) return 0;

    vx = (double)a->linear_velocity_x / 256.0; vz = (double)a->linear_velocity_z / 256.0;
    spd = sqrt(vx * vx + vz * vz);
    yaw = (double)(a->display_angles.yaw & 0xFFF) * (2.0 * 3.14159265358979323846 / 4096.0);
    if (spd > 20.0) { hx = vx / spd; hz = vz / spd; } else { hx = sin(yaw); hz = cos(yaw); }

    if (span >= ring && s_t == 0) {
        static int s_corr_logged = 0;
        if (!s_corr_logged++)
            TD5_LOG_I(LOG_TAG, "[MEDDRIVE] slot 0 entered corridor span %d before the window", span);
    }
    if (span < ring && span < s_span - 3) {
        aim = span + 4; if (aim >= ring) aim = ring - 1;
        lc = span_lane_count(&s_span_array[aim]);
        /* the MAIN half's lane next to the median: on a full-width span before /
         * at the fork the median-side half is the corridor's, so stay one lane in */
        ls = s_side ? ((lc >= 4) ? lc / 2 - 1 : lc - 1) : 0;
        if (!td5_track_get_span_lane_world(aim, ls, &tx, &ty, &tz)) return 0;
        dx = (double)FP_TRUNC(tx); dz = (double)FP_TRUNC(tz);
    } else {
        int32_t nx, nz, fx, fz, cx = 0, cy = 0, cz = 0;
        double mx, mz, ox, oz, ol;
        aim = s_span + 2;
        if (!mg_edge(aim, s_side, &nx, &nz, &fx, &fz) || !td5_track_get_span_lane_world(aim, 0, &cx, &cy, &cz)) return 0;
        mx = 0.5 * ((double)nx + fx); mz = 0.5 * ((double)nz + fz);
        ox = mx - FP_TRUNC(cx); oz = mz - FP_TRUNC(cz); ol = sqrt(ox * ox + oz * oz);
        if (ol < 1.0) return 0;
        dx = mx + ox / ol * 2000.0; dz = mz + oz / ol * 2000.0;
    }
    dx -= (double)FP_TRUNC(a->world_pos.x);
    dz -= (double)FP_TRUNC(a->world_pos.z);
    err = atan2(dx, dz) - atan2(hx, hz);
    while (err > 3.14159265358979) err -= 6.28318530717959;
    while (err < -3.14159265358979) err += 6.28318530717959;
    err *= (double)s_sign;
    if (err > 0.03) bits |= (uint32_t)TD5_INPUT_STEER_RIGHT;
    else if (err < -0.03) bits |= (uint32_t)TD5_INPUT_STEER_LEFT;
    if (spd < s_speed) bits |= (uint32_t)TD5_INPUT_THROTTLE;

    if (span < ring && span >= s_span - 6) s_t = s_t ? s_t : 1;
    if (s_t > 0) {
        const int contact = (int)a->track_contact_flag;
        if (span < ring) edge = md_edge_dist(span, s_side, FP_TRUNC(a->world_pos.x), FP_TRUNC(a->world_pos.z));
        if (spd > s_vmax) s_vmax = spd;
        if (contact && !s_prev) { s_contacts++; if (s_first_hit < 0) { s_first_hit = s_t; s_v_at_hit = spd; } }
        s_prev = contact;
        if (s_first_hit >= 0 && spd < s_v_min_after) s_v_min_after = spd;
        if (span < ring && edge > s_edge_max) s_edge_max = edge;
        TD5_LOG_I(LOG_TAG, "[MEDDRIVE] t=%d span=%d sub=%d,%d,%d,%d contact=%d spd=%.0f v=(%.0f,%.0f) yaw=%d edge=%.0f "
                  "pos=(%d,%d,%d) steer=%c", s_t, span,
                  (int)a->wheel_probes[0].sub_lane_index, (int)a->wheel_probes[1].sub_lane_index,
                  (int)a->wheel_probes[2].sub_lane_index, (int)a->wheel_probes[3].sub_lane_index,
                  contact, spd, vx, vz, (int)(a->display_angles.yaw & 0xFFF), edge,
                  FP_TRUNC(a->world_pos.x), FP_TRUNC(a->world_pos.y), FP_TRUNC(a->world_pos.z),
                  (bits & TD5_INPUT_STEER_RIGHT) ? 'R' : ((bits & TD5_INPUT_STEER_LEFT) ? 'L' : '-'));
        if (++s_t > s_max_t) {
            TD5_LOG_I(LOG_TAG, "[MEDDRIVE] RESULT span %d side %s: wall contacts=%d (first at t=%d, speed there %.0f, "
                      "lowest after %.0f), deepest chassis edge %.0f units past the median edge, peak speed %.0f, final span %d",
                      s_span, s_side ? "right" : "left", s_contacts, s_first_hit, s_v_at_hit,
                      s_first_hit >= 0 ? s_v_min_after : -1.0, s_edge_max, s_vmax, span);
            s_done = 1;
            if (s_quit) g_td5.quit_requested = 1;
        }
    }
    return bits;
}
#endif


/* ===== [R1016 K] corridor map (see the CorrMap note at the top of the file) ====== */
static void corr_map_free(void)
{
    int j;
    for (j = 0; j < s_cmap_n; j++) { free(s_cmap[j].off); free(s_cmap[j].first_k); }
    free(s_cmap);
    s_cmap = NULL;
    s_cmap_n = 0;
}

static void corr_map_parse(const uint8_t *blob, size_t size, size_t vtx_end)
{
    uint32_t magic, nf, f;
    size_t pos = vtx_end;
    int made = 0;
    if (!blob || pos + 8 > size) return;
    memcpy(&magic, blob + pos, 4);
    if (magic != 0x50524D43u) return;
    memcpy(&nf, blob + pos + 4, 4);
    pos += 8;
    if (nf == 0 || nf > 64u || s_jump_entry_count <= 0) return;
    s_cmap = (CorrMap *)calloc((size_t)s_jump_entry_count, sizeof(CorrMap));
    if (!s_cmap) return;
    s_cmap_n = s_jump_entry_count;
    for (f = 0; f < nf; f++) {
        uint32_t lo, n, m, base;
        int j, k, hit = -1;
        CorrMap *c;
        if (pos + 16 > size) break;
        memcpy(&lo, blob + pos, 4); memcpy(&n, blob + pos + 4, 4);
        memcpy(&m, blob + pos + 8, 4); memcpy(&base, blob + pos + 12, 4);
        pos += 16;
        if (n < 2 || n > 4000u || m < 1 || m > 4000u || pos + (size_t)(n + 1) * 2u > size) break;
        for (j = 0; j < s_jump_entry_count; j++)
            if ((int)((const uint16_t *)(s_jump_entries + j * 6))[0] == (int)lo) { hit = j; break; }
        if (hit < 0) { pos += (size_t)(n + 1) * 2u; continue; }
        c = &s_cmap[hit];
        c->lo = (int)lo; c->n = (int)n; c->hi = (int)lo + (int)n - 1;
        c->m = (int)m; c->base = (int)base;
        c->off = (uint16_t *)malloc((size_t)(n + 1) * 2u);
        c->first_k = (uint16_t *)malloc((size_t)(m + 1) * 2u);
        if (!c->off || !c->first_k) { free(c->off); free(c->first_k); memset(c, 0, sizeof *c); pos += (size_t)(n + 1) * 2u; continue; }
        memcpy(c->off, blob + pos, (size_t)(n + 1) * 2u);
        pos += (size_t)(n + 1) * 2u;
        /* inverse: the first corridor step standing beside main offset j; an offset no
         * step names (n < m) takes the step whose run covers it */
        for (j = 0; j <= (int)m; j++) c->first_k[j] = (uint16_t)(n - 1);
        for (k = (int)n - 1; k >= 0; k--)
            if ((int)c->off[k] <= (int)m) c->first_k[c->off[k]] = (uint16_t)k;
        for (j = (int)m - 1; j >= 0; j--)
            if (c->first_k[j] > c->first_k[j + 1]) c->first_k[j] = c->first_k[j + 1];
        made++;
        TD5_LOG_I(LOG_TAG, "corridor map: jump %d lo=%d n=%d beside main %d..%d (m=%d)",
                  hit, c->lo, c->n, c->base, c->base + c->m - 1, c->m);
    }
    if (!made) corr_map_free();
}

/* The mapped corridor span `span` belongs to (k = its step), or NULL. */
static const CorrMap *corr_map_find_span(int span, int *k)
{
    int j;
    for (j = 0; j < s_cmap_n; j++) {
        const CorrMap *c = &s_cmap[j];
        if (c->n > 0 && span >= c->lo && span <= c->hi) { if (k) *k = span - c->lo; return c; }
    }
    return NULL;
}

/* The main-road index a car on `span` has "covered": a main span is its own index, a
 * span of a mapped corridor is base + the offset it stands beside. */
static int corr_progress_index(int span)
{
    int k = 0;
    const CorrMap *c = corr_map_find_span(span, &k);
    return c ? c->base + (int)c->off[k] : span;
}

/* Change in covered main-road index for a walker step span0 -> span1, when either end
 * is in a mapped corridor; INT_MIN when the old +-1 per step is right. */
static int corr_progress_delta(int span0, int span1)
{
    if (s_cmap_n <= 0) return INT_MIN;
    if (!corr_map_find_span(span0, NULL) && !corr_map_find_span(span1, NULL)) return INT_MIN;
    return corr_progress_index(span1) - corr_progress_index(span0);
}

int td5_track_corr_variable_count(void)
{
    int j, n = 0;
    for (j = 0; j < s_cmap_n; j++) if (s_cmap[j].n > 0) n++;
    return n;
}

/* Steps of the corridor span `span` (n) and the main spans it covers (m); 0 when `span`
 * is not in a variable-length corridor. */
int td5_track_corr_ratio(int span, int *n, int *m)
{
    const CorrMap *c = corr_map_find_span(span, NULL);
    if (!c) return 0;
    if (n) *n = c->n;
    if (m) *m = c->m;
    return 1;
}

/* [task#20 2026-06-13] TD6 branch->main span remap — faithful port of TD6.exe
 * FUN_0045d040 @ ghidra_td6. A branch corridor is a PARALLEL ALTERNATE to a run
 * of main-ring spans: the segment-remap table (the corrected "jump table",
 * records [lo,hi,base]) maps any branch span s in [lo,hi] to the main span
 * s + (base - lo). Main-road spans (<= ring) are returned unchanged. This is the
 * canonical TD6 way to normalise a branch span for progress / lap / checkpoint /
 * minimap, replacing the per-span type-8/9/10/11 link chasing. Returns `span`
 * unchanged when no record matches (defensive) or the table is absent. */
int td5_track_branch_to_main_span(int span)
{
    int ring = g_td5.track_span_ring_length;
    if (span < 0 || ring <= 0 || span <= ring ||
        !s_jump_entries || s_jump_entry_count <= 0)
        return span;
    {
        const uint8_t *e = s_jump_entries;
        int j;
        for (j = 0; j < s_jump_entry_count; j++, e += 6) {
            int lo   = (int)((const uint16_t *)e)[0];
            int hi   = (int)((const uint16_t *)e)[1];
            int base = (int)((const uint16_t *)e)[2];
            if (span >= lo && span <= hi) {
                if (j < s_cmap_n && s_cmap[j].n > 0)          /* [R1016 K] variable length */
                    return base + (int)s_cmap[j].off[span - lo];
                return span + (base - lo);
            }
        }
    }
    return span;
}

/* [task#20 2026-06-13] Inverse of td5_track_branch_to_main_span: given a MAIN-ring
 * span, return the parallel BRANCH-corridor span (lo + (main - base)) of a branch
 * that bypasses it, or -1 if no branch parallels this main span. Lets the traffic
 * spawner populate branch corridors with cars parallel to the main road. */
/* [#18] Nearest DRIVABLE (non-slow) lane to `lane` within `span_index`, searching
 * outward. TD6 sidewalk/shoulder lanes report as "slow" via the surface grid, so
 * this keeps traffic on the paved band. Returns `lane` unchanged when the surface
 * grid is unavailable or every lane is slow. */
int td5_track_nearest_road_lane(int span_index, int lane)
{
    int lc, d;
    if (span_index < 0 || span_index >= s_span_count) return lane;
    lc = span_lane_count(&s_span_array[span_index]);
    if (lc < 1) return lane;
    if (lane < 0) lane = 0;
    if (lane >= lc) lane = lc - 1;
    if (!td5_track_surface_is_slow(td5_track_get_span_lane_surface(span_index, lane)))
        return lane;                                   /* already on the road */
    for (d = 1; d < lc; d++) {
        int a = lane - d, b = lane + d;
        if (a >= 0 && !td5_track_surface_is_slow(td5_track_get_span_lane_surface(span_index, a))) return a;
        if (b < lc && !td5_track_surface_is_slow(td5_track_get_span_lane_surface(span_index, b))) return b;
    }
    return lane;
}

int td5_track_main_to_branch_span(int main_span)
{
    int ring = g_td5.track_span_ring_length;
    if (main_span < 0 || ring <= 0 || main_span > ring ||
        !s_jump_entries || s_jump_entry_count <= 0)
        return -1;
    {
        const uint8_t *e = s_jump_entries;
        int j;
        for (j = 0; j < s_jump_entry_count; j++, e += 6) {
            int lo   = (int)((const uint16_t *)e)[0];
            int hi   = (int)((const uint16_t *)e)[1];
            int base = (int)((const uint16_t *)e)[2];
            int len  = hi - lo;
            if (j < s_cmap_n && s_cmap[j].n > 0) {            /* [R1016 K] variable length */
                if (main_span >= base && main_span < base + s_cmap[j].m)
                    return lo + (int)s_cmap[j].first_k[main_span - base];
                continue;
            }
            if (main_span >= base && main_span <= base + len)
                return lo + (main_span - base);
        }
    }
    return -1;
}

/* [#20] (Removed, then partially RESTORED 2026-06-18) The blanket branch
 * blacklist (off-road/displaced theory) was removed because branches are
 * connected drivable roads. But SOME individual forks on a city track really do
 * dead-end on a sidewalk/verge, and the user flags those by span while driving.
 * This restores a TARGETED, per-track blacklist: it keys on the fork's PARALLEL
 * MAIN span (the through-road point where the corridor diverges), so the same
 * physical fork is skipped whether the player drives forward or reverse. Only
 * the traffic SPAWNER consumes it (cars are never placed on a blacklisted
 * corridor); the walker/AI/player still route freely. The runtime self-heal and
 * the whole-track force-main are NOT restored.
 *
 * The flagged spans are given in the REVERSE driving direction (that's how the
 * user reported them); for a forward race we mirror each candidate base into
 * reverse coords (ring-1-base) before comparing, so one list serves both ways.
 * Env override: TD5RE_TD6_BRANCH_BLACKLIST="s1,s2,..." (spans as measured driving
 * REVERSE). A tolerance window absorbs the "around span N" imprecision. */
#define TD6_BL_TOL 24
static int s_td6_bl[48];
static int s_td6_bl_n = -1;

static void td6_bl_init(void)
{
    const char *e;
    if (s_td6_bl_n >= 0) return;
    s_td6_bl_n = 0;
    e = getenv("TD5RE_TD6_BRANCH_BLACKLIST");
    if (e && e[0]) {
        while (*e && s_td6_bl_n < 48) {
            if (*e >= '0' && *e <= '9') {
                s_td6_bl[s_td6_bl_n++] = atoi(e);
                while (*e >= '0' && *e <= '9') e++;
            } else e++;
        }
    } else if (g_active_td6_level == 12) {
        /* London (port level 12): reverse-direction fork spans the user flagged
         * as dead-end sidewalk branches (2026-06-18). */
        static const int lon[] = {
            488, 604, 668, 736, 790, 862, 1130, 1300, 1341, 1684, 1852
        };
        size_t i;
        for (i = 0; i < sizeof(lon) / sizeof(lon[0]); i++)
            s_td6_bl[s_td6_bl_n++] = lon[i];
    }
    TD5_LOG_I(LOG_TAG, "td6 branch blacklist: %d fork span(s) (level=%d; "
              "env TD5RE_TD6_BRANCH_BLACKLIST overrides)", s_td6_bl_n, g_active_td6_level);
}

/* 1 if the fork whose corridor `span` belongs to (or, for a main span, the fork
 * at `span`) is blacklisted in the current driving direction. */
int td5_track_branch_blacklisted(int span)
{
    int base, ring, cmp, i;
    if (g_active_td6_level <= 0 || span < 0) return 0;
    td6_bl_init();
    if (s_td6_bl_n <= 0) return 0;
    base = td5_track_branch_to_main_span(span);  /* branch->parallel main; main->itself */
    if (base < 0) base = span;
    /* The list is in REVERSE coords. Driving forward, mirror the base to reverse
     * coords so the same fork matches both ways (same physical road, equal ring). */
    ring = td5_track_get_ring_length();
    cmp = (!g_td5.reverse_direction && ring > 1) ? (ring - 1 - base) : base;
    for (i = 0; i < s_td6_bl_n; i++) {
        int d = cmp - s_td6_bl[i];
        if (d < 0) d = -d;
        if (d <= TD6_BL_TOL) return 1;
    }
    return 0;
}

/* [task#8 2026-06-14] Branch-corridor ENUMERATION for the traffic spawner.
 * td5_track_main_to_branch_span() above returns only the FIRST jump-table record
 * paralleling `main_span`, so when a fork has more than one alternate corridor
 * (e.g. a LEFT and a RIGHT branch overlapping the same main run) the spawner only
 * ever placed cars on that one corridor (user: "traffic only populates the RIGHT
 * track of a branch"). These two helpers expose ALL matching corridors so the
 * spawner can roll among every branch of the fork:
 *   td5_track_count_branch_corridors(main_span)        -> how many parallel branches
 *   td5_track_branch_corridor_span(main_span, which)   -> the which-th branch span
 * `which` is 0-based over the matching records in jump-table order; out-of-range
 * (or no match / no table) returns -1. Same [base, base+len] containment test as
 * td5_track_main_to_branch_span so behaviour is identical for the first match. */
int td5_track_count_branch_corridors(int main_span)
{
    int ring = g_td5.track_span_ring_length;
    int count = 0;
    if (main_span < 0 || ring <= 0 || main_span > ring ||
        !s_jump_entries || s_jump_entry_count <= 0)
        return 0;
    {
        const uint8_t *e = s_jump_entries;
        int j;
        for (j = 0; j < s_jump_entry_count; j++, e += 6) {
            int lo   = (int)((const uint16_t *)e)[0];
            int hi   = (int)((const uint16_t *)e)[1];
            int base = (int)((const uint16_t *)e)[2];
            int len  = hi - lo;
            if (j < s_cmap_n && s_cmap[j].n > 0) len = s_cmap[j].m - 1;   /* [R1016 K] */
            if (main_span >= base && main_span <= base + len)
                count++;
        }
    }
    return count;
}

int td5_track_branch_corridor_span(int main_span, int which)
{
    int ring = g_td5.track_span_ring_length;
    int seen = 0;
    if (main_span < 0 || which < 0 || ring <= 0 || main_span > ring ||
        !s_jump_entries || s_jump_entry_count <= 0)
        return -1;
    {
        const uint8_t *e = s_jump_entries;
        int j;
        for (j = 0; j < s_jump_entry_count; j++, e += 6) {
            int lo   = (int)((const uint16_t *)e)[0];
            int hi   = (int)((const uint16_t *)e)[1];
            int base = (int)((const uint16_t *)e)[2];
            int len  = hi - lo;
            if (j < s_cmap_n && s_cmap[j].n > 0) len = s_cmap[j].m - 1;   /* [R1016 K] */
            if (main_span >= base && main_span <= base + len) {
                if (seen == which)
                    return (j < s_cmap_n && s_cmap[j].n > 0)
                         ? lo + (int)s_cmap[j].first_k[main_span - base]
                         : lo + (main_span - base);
                seen++;
            }
        }
    }
    return -1;
}

/* [item#9 2026-06-15] Branch-corridor ENUMERATION (not keyed by a main span).
 * td5_track_count_branch_corridors / td5_track_branch_corridor_span above answer
 * "which branch parallels THIS main span", which only helps when the spawner has
 * already rolled a main span that happens to sit inside a fork window — a rare
 * alignment, so branch corridors stayed nearly empty (user: "traffic is still
 * not spawning on the right track of branches"). These two expose the raw
 * jump-table records so the spawner can pick a corridor DIRECTLY and place a car
 * anywhere along it:
 *   td5_track_corridor_count()                       -> number of jump-table records
 *   td5_track_corridor_info(idx, &b_lo,&b_hi,&m_lo,&m_hi)
 *       -> the idx-th corridor's BRANCH span range [b_lo,b_hi] (these are the
 *          displaced corridor spans, >= ring) and the parallel MAIN span range
 *          [m_lo,m_hi] it bypasses. Returns 1 on success, 0 if idx is out of
 *          range or no table is loaded. Same record layout as every other
 *          jump-table consumer here ([branch_lo, branch_hi, main_target], stride
 *          6; parallel main range = [main_target, main_target+(branch_hi-branch_lo)]). */
int td5_track_corridor_count(void)
{
    if (!s_jump_entries || s_jump_entry_count <= 0) return 0;
    return s_jump_entry_count;
}

int td5_track_corridor_info(int idx, int *branch_lo, int *branch_hi,
                            int *main_lo, int *main_hi)
{
    if (idx < 0 || !s_jump_entries || idx >= s_jump_entry_count)
        return 0;
    {
        const uint16_t *e = (const uint16_t *)(s_jump_entries + (size_t)idx * 6);
        int b_lo = (int)e[0];
        int b_hi = (int)e[1];
        int base = (int)e[2];
        int len  = b_hi - b_lo;            /* corridor length (>= 0 for valid records) */
        if (len < 0) return 0;             /* malformed record (lo>hi) — skip */
        if (idx < s_cmap_n && s_cmap[idx].n > 0) len = s_cmap[idx].m - 1;   /* [R1016 K] */
        if (branch_lo) *branch_lo = b_lo;
        if (branch_hi) *branch_hi = b_hi;
        if (main_lo)   *main_lo   = base;
        if (main_hi)   *main_hi   = base + len;
    }
    return 1;
}

/* Public: are TD6 branch corridors drivable? Always yes on a TD6 track — branches
 * are connected alternate roads (verified) the walker drives natively, so the AI /
 * traffic spawner targets branch lanes by default with no env toggle. [#20] */
int td5_track_td6_branches_drivable(void)
{
    return (g_active_td6_level > 0);
}

/* [task#15 2026-06-13] TD6 surface CLASS -> grip/drag coefficients, ported
 * from TD6.exe: lateral grip table @0x0049d7b8 (8.8 fixed, 0x100=1.0) and
 * rolling-drag/speed-penalty table @0x0049d7f8 (int16). class 5 (grass) and 10
 * (gravel) carry drag; class 1/7 (road/sidewalk) are full grip + zero drag.
 * [#20 2026-06-17] class 16 is the off-road/verge actually used by the migrated TD6
 * tracks (London's grid uses classes {0,1,3,4,7,16}; class 5/10 never appear). It is
 * low-grip (0.74) — added a grass-equivalent rolling drag so driving on it slows the
 * car ("grass doesn't slow down" report). The drag table is now 32 entries and the
 * lookup guard reaches it. */
static const int16_t k_td6_surface_grip[32] = {
    0x100,0x100,0x100,0x100,0x100,0x0d0,0x0e0,0x100,0x100,0x100,0x0e0,0x100,
    0x100,0x100,0x100,0x0dc,0x0be,0x0f4,0x08a,0x0ea,0x0ea,0x0ea,0x0ea,0x0ea,
    0x0ea,0x0ea,0x0ea,0x0ea,0x0ea,0x0ea,0x0ea,0x0ea
};
static const int16_t k_td6_surface_drag[32] = {
    0,0,0,0,0,2,0,0,0,0,8,0,0,0,0,0,
    16,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0  /* [16] = off-road/verge (grass): heavy rolling
                                       * drag so grass clearly bleeds speed, not just
                                       * grip (was 2 -> only +17% over the coast base,
                                       * unnoticeable while driving). grip stays 0x0be. */
};

/* Surface class at (span, lateral byte 0..255). -1 when no TD6 grid is loaded or
 * the span/row is out of range. lateral_byte>>5 picks one of the 8 lane cells. */
int td5_track_td6_surface_class(int span_index, int lateral_byte)
{
    if (!s_td6_surface_grid || s_td6_surface_grid_rows <= 0 ||
        !s_span_array || span_index < 0 || span_index >= s_span_count)
        return -1;
    {
        int surf = (int)s_span_array[span_index].surface_attribute;  /* row */
        int cell = (lateral_byte >> 5) & 7;                          /* 0..7 column */
        if (surf < 0 || surf >= s_td6_surface_grid_rows) return -1;
        return (int)s_td6_surface_grid[surf * 8 + cell];
    }
}

/* Class -> lateral grip in 8.8 fixed (0x100 = 1.0); 0x100 for an unknown class. */
int td5_track_td6_surface_grip_q8(int cls)
{
    if (cls < 0 || cls >= 32) return 0x100;
    return (int)k_td6_surface_grip[cls];
}

/* Class -> rolling-drag / per-tick speed penalty (0 = none). */
int td5_track_td6_surface_drag(int cls)
{
    if (cls < 0 || cls >= 32) return 0;
    return (int)k_td6_surface_drag[cls];
}

/* True when a TD6 per-lane surface grid is loaded for the active track, i.e. the
 * surface values from get_surface_type/get_span_lane_surface are grid CLASSES.
 * (Some TD6 tracks ship no grid; those keep the TD5 surface interpretation.) */
int td5_track_td6_surface_grid_loaded(void)
{
    return (s_td6_surface_grid != NULL && s_td6_surface_grid_rows > 0);
}

/* [task#14 2026-06-13] Parse a TD6 level<N>.tcl prop table (16-byte records,
 * 0xFF-type terminator) into s_td6_props. posX/posZ are 24.8 world coords in the
 * same space as the strip vertices (verified). td5_track_load_td6_props CLEARS
 * then loads the main LEVEL.TCL; td5_track_append_td6_props ADDS the branch
 * LEVELB.TCL (the "b"/left-route props the user found missing at span ~440 — its
 * span field indexes the b-strip, so ground Y is resolved by nearest main-strip
 * span, not the span field). Pass NULL/0 to clear (native TD5 / no props). */
void td5_track_append_td6_props(const void *data, size_t size)
{
    if (!data || size < 24) return;
    {
        const uint8_t *p = (const uint8_t *)data;
        size_t recs = size / 24;
        size_t i;
        int cap = (int)(sizeof s_td6_props / sizeof s_td6_props[0]);
        for (i = 0; i < recs && s_td6_prop_count < cap; i++) {
            const uint8_t *r = p + i * 24;   /* 24-byte level.mov record */
            int model;
            if (r[0] == 0)   continue;       /* serial 0 = terminator/empty slot */
            if (r[0] == 0xFF) break;
            model = r[4] & 0x0F;             /* low nibble = prop mesh index (native: 0..7) */
            /* Native TD6 clamps to its 8 furniture meshes + the fixed radius
             * table (unchanged -> golden-safe). CUSTOM tracks keep the raw nibble
             * (up to TD6_PROP_MESH_MAX types) and get model clamped + radius
             * sourced from PROPMESH.BIN in td5_track_td6_finalize_props(), which
             * runs AFTER the prop meshes load (the MOV table loads first). */
            if (g_active_td6_level > 0 && model > 7) model &= 7;
            {
                TD6Prop *pr = &s_td6_props[s_td6_prop_count++];
                pr->type        = r[0];
                pr->model       = (uint8_t)model;
                pr->radius      = (g_active_td6_level > 0)
                                    ? (uint8_t)(s_td6_col_radius[model] / 16)   /* native: table */
                                    : 0;                                        /* custom: finalize */
                pr->broken      = 0;
                pr->ground_y    = 0.0f;
                pr->ground_done = 0;
                pr->mass = r[6];                /* [#20 pushable] MOV byte 6 = mass/movability */
                pr->vx = pr->vz = pr->ox = pr->oz = 0;
                pr->span    = 0;
                /* [#20] X, Y, Z are ALL s32 24.8 at [12:16]/[16:20]/[20:24] (byte 18 is
                 * the Y high-byte, NOT an angle). The ROTATION is the single orientation
                 * BYTE at [9], scaled <<4 into 0x1000 (full-circle) units: it varies
                 * per-instance (benches along a curving frontage fan out a little). Byte
                 * [10] is NOT part of it — it's constant within an area (07 one plaza, 01
                 * another), so reading [9:10] as a u16 made every bench in a plaza share
                 * one angle = "all facing the same way". [8]=01 / [11]=00 are constant. */
                pr->angle   = (int16_t)(((int)r[9] << 4) & 0xFFF);
                pr->px = (int32_t)(r[12] | ((uint32_t)r[13] << 8) | ((uint32_t)r[14] << 16) | ((uint32_t)r[15] << 24));
                pr->py = (int32_t)(r[16] | ((uint32_t)r[17] << 8) | ((uint32_t)r[18] << 16) | ((uint32_t)r[19] << 24));
                pr->pz = (int32_t)(r[20] | ((uint32_t)r[21] << 8) | ((uint32_t)r[22] << 16) | ((uint32_t)r[23] << 24));
            }
        }
    }
    TD5_LOG_I(LOG_TAG, "TD6 MOV props now %d (added from %u bytes)",
              s_td6_prop_count, (unsigned)size);
}

void td5_track_load_td6_props(const void *data, size_t size)
{
    s_td6_prop_count = 0;
    td5_track_append_td6_props(data, size);
}

int td5_track_td6_prop_count(void) { return s_td6_prop_count; }

/* [custom-track props] Resolve CUSTOM-track props after PROPMESH.BIN has loaded
 * (it loads AFTER the MOV table, so append() couldn't do this): clamp each prop's
 * model to the number of loaded prop meshes (so a custom level can author up to
 * TD6_PROP_MESH_MAX distinct types, not just 8) and set its collision radius from
 * the mesh's own PROPMESH.BIN radius instead of the fixed s_td6_col_radius[8]
 * table. Native TD6 tracks (g_active_td6_level>0) are already final and untouched
 * -> byte-for-byte identical sim. Call once, right after
 * td5_render_load_td6_prop_meshes at track load. */
void td5_track_td6_finalize_props(void)
{
    int i, cnt;
    if (g_active_td6_level > 0) return;          /* native: already final (golden-safe) */
    cnt = td5_render_prop_mesh_count();
    for (i = 0; i < s_td6_prop_count; i++) {
        TD6Prop *pr = &s_td6_props[i];
        int m = pr->model;
        int rb;
        if (cnt > 0 && m >= cnt) m %= cnt;       /* clamp to available meshes */
        pr->model = (uint8_t)m;
        rb = td5_render_prop_mesh_radius(m);     /* PROPMESH.BIN radius / 16 */
        pr->radius = (uint8_t)(rb > 0 ? rb : 20);/* fallback ~320 world units */
    }
}

/* Get prop i: world pos (24.8) + collision radius (world units = byte*16) +
 * anchor span. Returns 1 on success, 0 if i out of range. */
int td5_track_td6_prop_get(int i, int32_t *out_px, int32_t *out_pz,
                           int *out_radius_w, int *out_span)
{
    if (i < 0 || i >= s_td6_prop_count) return 0;
    if (out_px)       *out_px = s_td6_props[i].px + s_td6_props[i].ox;  /* [#20] displaced when pushed */
    if (out_pz)       *out_pz = s_td6_props[i].pz + s_td6_props[i].oz;
    if (out_radius_w) *out_radius_w = (int)s_td6_props[i].radius * 16;
    if (out_span)     *out_span = (int)s_td6_props[i].span;
    return 1;
}

/* [task#14 MOV] Render-side getter: furniture model (0..7 -> COL mesh), 12-bit
 * Y-orientation, and the authored Y (24.8). Returns 1 on success. */
int td5_track_td6_prop_get_mov(int i, int32_t *out_px, int32_t *out_py, int32_t *out_pz,
                               int *out_model, int *out_angle)
{
    if (i < 0 || i >= s_td6_prop_count) return 0;
    if (out_px)    *out_px    = s_td6_props[i].px + s_td6_props[i].ox;  /* [#20] displaced when pushed */
    if (out_py)    *out_py    = s_td6_props[i].py;
    if (out_pz)    *out_pz    = s_td6_props[i].pz + s_td6_props[i].oz;
    if (out_model) *out_model = (int)s_td6_props[i].model;
    if (out_angle) *out_angle = (int)s_td6_props[i].angle;
    return 1;
}

/* [#20 pushable] Mass (MOV byte 6). 0 = immovable; larger = harder to push / slows
 * the car more. London props are 25..166. */
int td5_track_td6_prop_mass(int i)
{
    if (i < 0 || i >= s_td6_prop_count) return 0;
    return (int)s_td6_props[i].mass;
}

/* [#20 pushable] Add slide velocity to prop i (24.8 world units / tick), in the
 * same units the car integrates (world_pos += linear_velocity). Ignored once broken. */
void td5_track_td6_prop_push(int i, int32_t dvx, int32_t dvz)
{
    if (i < 0 || i >= s_td6_prop_count) return;
    if (td5_track_td6_prop_is_broken(i)) return;
    s_td6_props[i].vx += dvx;
    s_td6_props[i].vz += dvz;
}

/* [#20 pushable] Per-sim-tick integrator: slide pushed props (ox/oz += v), decay with
 * ~6%/tick rolling drag (matches TD6 v -= v*0xFA/0x1000), settle when slow so they
 * come to rest. Deterministic (no RNG) -> netplay/replay safe. Call ONCE per tick. */
void td5_track_td6_props_tick(void)
{
    int i;
    for (i = 0; i < s_td6_prop_count; i++) {
        TD6Prop *pr = &s_td6_props[i];
        if (pr->vx == 0 && pr->vz == 0) continue;
        pr->ox += pr->vx;
        pr->oz += pr->vz;
        pr->vx -= (pr->vx * 250) >> 12;
        pr->vz -= (pr->vz * 250) >> 12;
        if (pr->vx < 0x80 && pr->vx > -0x80 && pr->vz < 0x80 && pr->vz > -0x80) {
            pr->vx = 0; pr->vz = 0;            /* settle (<0.5 world units/tick) */
        }
        /* [#20] Containment: the building walls are render-only MODELS.DAT (no
         * collision), so cap the total slide distance from the prop's authored spot —
         * a prop can be shoved a believable distance but never travels through a wall /
         * off the map. Hitting the cap stops it dead. (~1200 world units.) */
        {
            const int32_t MAXSLIDE = FP_SCALE(2000);   /* 24.8 world units */
            int64_t d2 = (int64_t)pr->ox * pr->ox + (int64_t)pr->oz * pr->oz;
            if (d2 > (int64_t)MAXSLIDE * MAXSLIDE) {
                float inv = (float)MAXSLIDE / sqrtf((float)d2);
                pr->ox = (int32_t)((float)pr->ox * inv);
                pr->oz = (int32_t)((float)pr->oz * inv);
                pr->vx = 0; pr->vz = 0;
            }
        }
    }
}

/* [task#14] Per-prop "broken" one-shot state. A prop breaks on first impact:
 * the break effect (knock + crash sound + debris) fires once, then the prop
 * goes inert so the car plows through the knocked-over street furniture
 * instead of repeatedly thudding off it. Reset at race (re)start. */
static int s_td6_broken_count = 0;   /* fast early-out for the render-time query */

int td5_track_td6_prop_is_broken(int i)
{
    if (i < 0 || i >= s_td6_prop_count) return 1;   /* OOB -> treat as inert */
    return s_td6_props[i].broken;
}

void td5_track_td6_prop_set_broken(int i)
{
    if (i < 0 || i >= s_td6_prop_count) return;
    if (!s_td6_props[i].broken) s_td6_broken_count++;
    s_td6_props[i].broken = 1;
}

void td5_track_td6_props_reset_broken(void)
{
    int i;
    for (i = 0; i < s_td6_prop_count; i++) s_td6_props[i].broken = 0;
    s_td6_broken_count = 0;
}

/* [task#14] Render-time query: is the world point (wx,wz) on top of a SMASHED
 * prop? Used to HIDE the static furniture mesh (lamppost/sign) that sits on a
 * broken .tcl prop so the object visibly disappears when you smash it. Threshold
 * = prop radius + slack (the mesh bbox centre and the collision volume are
 * co-located but not identical). Cheap no-broken early-out. wx/wz are world
 * units; prop px/pz are 24.8. */
int td5_track_td6_broken_count(void) { return s_td6_broken_count; }

int td5_track_td6_prop_broken_near(float wx, float wz)
{
    int i;
    if (s_td6_broken_count <= 0) return 0;
    for (i = 0; i < s_td6_prop_count; i++) {
        float pxw, pzw, dx, dz, thr;
        if (!s_td6_props[i].broken) continue;
        pxw = (float)s_td6_props[i].px * (1.0f / 256.0f);
        pzw = (float)s_td6_props[i].pz * (1.0f / 256.0f);
        dx = wx - pxw; dz = wz - pzw;
        thr = (float)s_td6_props[i].radius * 16.0f + 350.0f;
        if (dx * dx + dz * dz < thr * thr) return 1;
    }
    return 0;
}

/* [task#14] World-float ground Y under prop i, by NEAREST loaded strip span to
 * the prop's world (px/256,pz/256). The .tcl span field can't be trusted for the
 * appended LEVELB (branch) props — it indexes the b-strip, not the loaded main
 * strip — so we search by XZ instead. Cached per prop (ground_done) so the box
 * sits planted and the scan runs at most once. Falls back to the caller's player
 * Y until the strip is loaded. */
float td5_track_td6_prop_ground_y(int prop_index, float fallback)
{
    TD6Prop *pr;
    if (prop_index < 0 || prop_index >= s_td6_prop_count) return fallback;
    pr = &s_td6_props[prop_index];
    if (pr->ground_done) return pr->ground_y;
    if (!s_span_array || !s_vertex_table || s_span_count <= 0) return fallback;
    {
        const float inv256 = 1.0f / 256.0f;
        float wx = (float)pr->px * inv256, wz = (float)pr->pz * inv256;
        /* [#20 2026-06-17] Plant at the NEAREST ROAD-SURFACE height — the centre Y of
         * the span whose centre is closest to the prop in XZ (= the actual surface the
         * car drives on near the prop). Earlier attempts read TOO HIGH: the strip
         * contact PROBE extrapolates the road plane sideways to off-road props
         * (~constant 12500 across the garden vs the ~12166 the car actually drives), and
         * the authored MOV Y is the original's terrain placement that our strip-based
         * world doesn't match. The nearest span CENTRE is the real, un-extrapolated road
         * height beside the prop, and it's lower — so benches sit on the ground (higher
         * terrain may clip through them, matching the original "highest part on the
         * ground, rest clips"). */
        float best_d2 = 1e30f; float ground = fallback; int s;
        for (s = 0; s < s_span_count; s++) {
            const TD5_StripSpan *sp = &s_span_array[s];
            int lc = span_lane_count(sp); if (lc < 1) lc = 1;
            const TD5_StripVertex *a = vertex_at((int)sp->left_vertex_index);
            const TD5_StripVertex *b = vertex_at((int)sp->left_vertex_index + lc);
            const TD5_StripVertex *c = vertex_at((int)sp->right_vertex_index);
            const TD5_StripVertex *d = vertex_at((int)sp->right_vertex_index + lc);
            float ccx, ccz, dx, dz, d2;
            if (!a || !b || !c || !d) continue;
            ccx = (float)(int32_t)sp->origin_x + ((float)a->x + (float)b->x + (float)c->x + (float)d->x) * 0.25f;
            ccz = (float)(int32_t)sp->origin_z + ((float)a->z + (float)b->z + (float)c->z + (float)d->z) * 0.25f;
            dx = ccx - wx; dz = ccz - wz; d2 = dx*dx + dz*dz;
            if (d2 < best_d2) {
                best_d2 = d2;
                ground = (float)(int32_t)sp->origin_y +
                         ((float)a->y + (float)b->y + (float)c->y + (float)d->y) * 0.25f;
            }
        }
        pr->ground_y = ground;
        pr->ground_done = 1;
        return pr->ground_y;
    }
}

/**
 * Return the lane count (low nibble of byte +0x03) for the span at span_index.
 * Returns 1 if the span is invalid or has a zero nibble.
 * Used by UpdateTrafficRoutePlan sub_lane adjustment when entering a branch.
 */
int td5_track_get_span_lane_count(int span_index)
{
    if (!s_span_array || span_index < 0 || span_index >= s_span_count)
        return 1;
    int lc = span_lane_count(&s_span_array[span_index]);
    return lc < 1 ? 1 : lc;
}

int td5_track_branch_to_junction(int span_idx)
{
    /* If span_idx is on a branch road (>= ring_length), find its main-road
     * equivalent span. Returns the main-road span index, or -1 if not found.
     *
     * Jump table entry layout [CONFIRMED @ 0x443FF0 ResolveActorSegmentBoundary]:
     *   +0x00 uint16  branch_lo     -- first span of branch range
     *   +0x02 uint16  branch_hi     -- last span of branch range
     *   +0x04 int16   main_target   -- ABSOLUTE main-road span index
     * Formula: main_equiv = main_target + (span_idx - branch_lo)
     */
    int ring = g_td5.track_span_ring_length;
    if (span_idx < ring) return span_idx;  /* already on main road */
    if (!s_jump_entries || s_jump_entry_count <= 0) return -1;

    for (int j = 0; j < s_jump_entry_count; j++) {
        uint16_t *entry_u = (uint16_t *)(s_jump_entries + j * 6);
        int16_t  *entry_s = (int16_t  *)(s_jump_entries + j * 6);
        int branch_lo   = (int)entry_u[0];
        int branch_hi   = (int)entry_u[1];
        int main_target = (int)entry_s[2];
        if (span_idx >= branch_lo && span_idx <= branch_hi) {
            if (j < s_cmap_n && s_cmap[j].n > 0)                /* [R1016 K] */
                return main_target + (int)s_cmap[j].off[span_idx - branch_lo];
            return main_target + (span_idx - branch_lo);
        }
    }
    return -1;
}

/* Mirrors orig UpdateRaceActors @ 0x00436ADB..0x00436C74 junction-check.
 *
 * Orig disasm summary (verified read-only @ Ghidra session 2026-05-17):
 *   EDX = strip_base + 0x1c       ; iterates ushort* over junction entries
 *   ESI = span_norm               ; actor.field_0x82
 *   For each entry (6-byte stride):
 *     CX  = ushort[+0x1c]         ; "main_target" (entry_s[2] in port naming)
 *     If span_norm < CX: skip (JL 0x436b26)
 *     SI  = ushort[+0x18]         ; "branch_lo" (entry_u[0])
 *     BP  = ushort[+0x1a]         ; "branch_hi" (entry_u[1])
 *     EBP -= ESI = (branch_hi - branch_lo)        ; range width
 *     max = CX + (branch_hi - branch_lo) - 1
 *     If span_norm <= max: jump to PATH 2a candidate (LAB_b51)
 *     Else: keep scanning
 *   PATH 2a candidate (LAB_436c51):
 *     BP  = ushort[entry.+0x18]   ; branch_lo  (=SI from earlier)
 *     EBP = ushort[entry.+0x1c]   ; main_target (=CX from earlier)
 *     If (branch_lo - main_target + span_norm) == -1: PATH 2b (no match)
 *     Else: PATH 2a match → write selector=0, ptr=LEFT.TRK
 *
 * Returns 1 for PATH 2a match (write ptr=LEFT), 0 for PATH 2b (keep ptr).
 */
int td5_track_route_junction_path2a_match(int span_norm)
{
    if (!s_jump_entries || s_jump_entry_count <= 0) return 0;
    if (span_norm < 0) return 0;

    for (int j = 0; j < s_jump_entry_count; j++) {
        uint16_t *entry_u = (uint16_t *)(s_jump_entries + j * 6);
        int branch_lo   = (int)entry_u[0];        /* +0x18 */
        int branch_hi   = (int)entry_u[1];        /* +0x1a */
        int main_target = (int)entry_u[2];        /* +0x1c (signed in port,
                                                     orig reads as unsigned
                                                     via MOV CX,word). */
        /* Range check: main_target <= span_norm <= main_target +
         * (branch_hi - branch_lo) - 1. Skip until in range. */
        if (span_norm < main_target) continue;
        int max_bound = main_target + (branch_hi - branch_lo) - 1;
        if (j < s_cmap_n && s_cmap[j].n > 0) max_bound = main_target + s_cmap[j].m - 2;   /* [R1016 K] */
        if (span_norm > max_bound) continue;

        /* PATH 2a candidate: confirm with the -1 sentinel check.
         * (branch_lo - main_target + span_norm) == -1 → PATH 2b (no match);
         * else PATH 2a. Both orig branches `break` out of the scan loop here. */
        int probe = branch_lo - main_target + span_norm;
        return (probe == -1) ? 0 : 1;
    }
    return 0;
}

int td5_track_get_fwd_sentinel(void)
{
    return s_boundary_fwd_sentinel;
}

int td5_track_get_junction_count(void)
{
    return s_jump_entry_count;
}

const uint8_t *td5_track_get_junction_entries(void)
{
    return s_jump_entries;
}

int td5_track_is_ptr_in_blob(const void *ptr, size_t need)
{
    if (!ptr || !s_models_blob || s_models_blob_size == 0) return 0;
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t base = (uintptr_t)s_models_blob;
    uintptr_t end  = base + s_models_blob_size;
    if (p < base || p >= end) return 0;
    if (need > 0 && p + need > end) return 0;
    return 1;
}

int td5_track_is_valid_mesh_ptr(const void *ptr)
{
    uintptr_t p;
    /* Reject NULL and anything below 1MB — no legitimate heap/blob pointer
     * on Win32 is that low.  Unrelocated MODELS.DAT offsets (relative byte
     * offsets within the file) are typically 0x100-0xFFFFF and must not be
     * dereferenced as pointers. */
    if (!ptr || (uintptr_t)ptr < 0x100000u) return 0;
    p = (uintptr_t)ptr;
    /* Check if pointer is within the models blob */
    if (s_models_blob && s_models_blob_size > 0) {
        uintptr_t base = (uintptr_t)s_models_blob;
        if (p >= base && p < base + s_models_blob_size) {
            if (p + sizeof(TD5_MeshHeader) <= base + s_models_blob_size)
                return 1;
            return 0;
        }
    }
    /* Accept heap pointers from generated strip display lists —
     * these are above 0x100000 on any normal Win32 system. */
    return 1;
}

TD5_StripSpan *td5_track_get_span(int index)
{
    if (!s_span_array || index < 0 || index >= s_span_count)
        return NULL;
    return &s_span_array[index];
}

TD5_StripVertex *td5_track_get_vertex(int index)
{
    if (!s_vertex_table || index < 0)
        return NULL;
    return &s_vertex_table[index];
}

int td5_track_get_models_display_list_count(void)
{
    return s_models_display_list_count;
}

int td5_track_get_span_display_list_index(int span_index)
{
    if (!s_span_display_list_indices || span_index < 0 || span_index >= s_span_count)
        return -1;
    return s_span_display_list_indices[span_index];
}

const void *td5_track_get_models_display_list_raw(int index, size_t *size_out)
{
    const uint8_t *entry;
    uint32_t entry_size;

    if (!get_models_display_list_entry(index, &entry, &entry_size))
        return NULL;
    if (size_out)
        *size_out = (size_t)entry_size;
    return entry;
}

/**
 * GetTrackSpanDisplayListEntry (0x431260) — entry-indexed precise port.
 *
 * Direct MODELS.DAT LUT lookup taking a PRE-DIVIDED entry index (orig's
 * `gModelsDatEntryTable[entry*8]`, exactly 13 bytes inlined at the caller).
 *
 * Orig's `RunRaceFrame @ 0x0042b580` builds `gTrackSpanDisplayListView0[]`
 * by iterating entry-by-entry — `start = (player_span - cull_window) >> 2`
 * then `for (i = 0; i < effective_spans; i++) entry = start + i`. The
 * legacy `td5_track_get_display_list(span_index)` below divides per call,
 * which when paired with a per-SPAN render loop submits each MODELS.DAT
 * block ~4× per frame (entries n*4+0..n*4+3 all map to entry n).
 *
 * This entry-indexed variant is the precise-port surface for the per-frame
 * render walk. The legacy span-indexed function remains for the STRIP
 * fallback / branch-span path (orig has no STRIP fallback — that's a
 * separate cleanup item).
 *
 * Returns NULL when the entry is outside the MODELS.DAT range (caller
 * should skip without falling back, mirroring orig's behavior).
 */
const TD5_SpanDisplayList *td5_track_get_display_list_entry(int entry_index)
{
    if (!s_models_dl || s_models_dl_count <= 0)
        return NULL;
    if (entry_index < 0 || entry_index >= s_models_dl_count)
        return NULL;
    /* An entry with no blob offset, or one whose count failed validation,
     * was left zeroed by the builder -- same "no geometry here" answer the
     * old `off == 0` test gave.
     *
     * ACQUIRE, to pair with the release fence the streaming publisher writes
     * `.count` behind: a non-zero count must imply this reader also sees the
     * resolved `.meshes` slice. Readers run on job-pool workers, so relying on
     * x86 load ordering alone would still leave the COMPILER free to hoist the
     * `.meshes` read above this test. Compiles to a plain load. */
    if (TD5_SCN_ACQUIRE(&s_models_dl[entry_index].count) == 0)
        return NULL;
    return &s_models_dl[entry_index];
}

/* Reverse of the getters above: recover the MODELS.DAT entry index of a block
 * the render walk is holding. s_models_dl is one contiguous array (both the
 * load-time and the streaming builders size it once), so the entry index is
 * simple pointer arithmetic. Used by the dev geometry picker to name a hovered
 * mesh by (entry, slot). Returns -1 if the block is not one of ours (e.g. the
 * drag finish gantry's stack-synthesized one-entry block). */
int td5_track_display_list_index(const TD5_SpanDisplayList *block)
{
    if (!s_models_dl || s_models_dl_count <= 0 || !block)
        return -1;
    if (block < s_models_dl || block >= s_models_dl + s_models_dl_count)
        return -1;
    return (int)(block - s_models_dl);
}

/**
 * GetTrackSpanDisplayListEntry (0x431260). L5 promotion sweep audit (2026-05-18).
 * Returns the display list (pre-built render command buffer) for a span.
 *
 * [ARCH-DIVERGENCE @ 0x00431260] Orig is a 13-byte direct LUT lookup:
 *   return *(uint*)(gModelsDatEntryTable + idx*8). Port absorbs caller
 *   concerns (reverse-direction mirror at 0x0042BB80, MODELS.DAT presence
 *   gate, STRIP.DAT fallback chain) for cleaner runtime semantics.
 *   Forward + MODELS.DAT-loaded path is byte-equivalent to orig.
 *
 * NOTE 2026-05-18: prefer `td5_track_get_display_list_entry(entry_idx)` in
 * the per-frame render walk to avoid 4× redundant block submission. This
 * span-indexed entrypoint remains for the STRIP fallback / branch-span
 * path (orig has no fallback — separate cleanup work item).
 */
const TD5_SpanDisplayList *td5_track_get_display_list(int span_index)
{
    /* Prefer real MODELS.DAT display lists when available.
     * Original render loop (0x42baf4) converts span_index to display list
     * index with >> 2 (divide by 4), mapping ~2789 spans to ~698 entries.
     * Original lookup (0x431260): return *(uint*)(table_base + dl_index * 8)
     * [CONFIRMED @ 0x42baf4: SHR by 2; gModelsDatEntryTable @ 0x004AEE60]
     *
     * Reverse-direction mirror [CONFIRMED @ 0x0042BB80-0x0042BB97 RunRaceFrame]:
     *   if (gReverseTrackDirection) eff = g_trackTotalSpanCount - span_index;
     *   else                        eff = span_index;
     *   dl_index = eff >> 2;
     * MODELS.DAT is loaded once per level (forward index) and shared across
     * directions; in reverse, the strip walker hands back STRIPB.DAT span
     * indices which must be re-mapped into the forward-frame MODELS.DAT slot
     * before the >>2.  Without the mirror, reverse renders MODELS.DAT
     * geometry from forward span_index>>2, which can be ~1.5M world units
     * away from the player and gets frustum-culled (Sydney-reverse 0/256). */
    if (s_models_dl && s_models_dl_count > 0 && span_index >= 0) {
        int eff_index = span_index;
        /* Reverse-direction mirror operates on the main-road ring length
         * (g_trackTotalSpanCount in the original = STRIP/STRIPB header[1]),
         * NOT on the physical span count (which includes branches).
         * Branch spans (>= ring_length) keep their raw index — they fall
         * through to the STRIP fallback below since branch geometry isn't
         * in MODELS.DAT anyway. */
        int ring = g_td5.track_span_ring_length;
        if (g_td5.reverse_direction && ring > 0 && span_index < ring)
            eff_index = ring - 1 - span_index;
        int dl_index = eff_index >> 2;  /* ~4 spans per display list block */
        if (dl_index >= 0 && dl_index < s_models_dl_count) {
            /* ACQUIRE -- see td5_track_get_display_list_entry. */
            if (TD5_SCN_ACQUIRE(&s_models_dl[dl_index].count) != 0)
                return &s_models_dl[dl_index];
        }
        /* Don't return NULL here — branch spans (>= ring_length) may have
         * dl_index outside the MODELS.DAT range. Fall through to STRIP.DAT
         * fallback so branch road geometry is still visible. */
    }

    /* Fallback: generated strip display lists from STRIP.DAT */
    if (s_display_lists && span_index >= 0) {
        if (s_span_count > 0 && span_index < s_span_count)
            return s_display_lists[span_index];
        if (s_span_count <= 0 && span_index == 0)
            return s_display_lists[0];
    }

    if (!s_display_lists && span_index == 0 && s_fallback_display_list)
        return s_fallback_display_list;

    return NULL;
}

/* ========================================================================
 * Module Lifecycle
 * ======================================================================== */

int td5_track_init(void)
{
    free_display_lists();
    free_models_dat_runtime();

    memset(s_race_order, 0, sizeof(s_race_order));
    memset(s_models, 0, sizeof(s_models));

    s_span_array = NULL;
    s_vertex_table = NULL;
    s_drag_synth_vertices = NULL;   /* freed by shutdown/load; init starts fresh */
    s_drag_synth_spans = NULL;
    s_span_count = 0;
    s_strip_blob = NULL;
    s_strip_blob_size = 0;
    s_strip_header = NULL;
    s_jump_entry_count = 0;
    s_jump_entries = NULL;
    s_attr_ov_pending_list = 0;
    s_attr_ov_pending_why = NULL;
    s_attr_ov_pending_mirror = NULL;
    s_attr_ov_pending_mirror_size = 0;
    memset(&s_attr_ov_report, 0, sizeof(s_attr_ov_report));
    s_display_lists = NULL;
    s_models_blob = NULL;
    s_models_blob_size = 0;
    s_models_entry_offsets = NULL;
    s_models_entry_sizes = NULL;
    s_models_display_list_count = 0;
    s_span_display_list_indices = NULL;
    s_route_left = NULL;
    s_route_right = NULL;
    s_route_left_size = 0;
    s_route_right_size = 0;
    s_traffic_bus = NULL;
    s_traffic_bus_count = 0;
    s_traffic_cursor = 0;
    s_model_count = 0;
    g_strip_span_count = 0;
    g_strip_total_segments = 0;
    g_strip_span_base = NULL;
    g_strip_vertex_base = NULL;

    return 1;
}

void td5_track_shutdown(void)
{
    if (s_strip_blob) {
        free(s_strip_blob);
        s_strip_blob = NULL;
    }
    if (s_drag_synth_vertices) {
        free(s_drag_synth_vertices);
        s_drag_synth_vertices = NULL;
    }
    if (s_drag_synth_spans) {
        free(s_drag_synth_spans);
        s_drag_synth_spans = NULL;
    }
    s_strip_blob_size = 0;
    s_span_array = NULL;
    s_vertex_table = NULL;
    s_span_count = 0;
    s_strip_header = NULL;
    s_jump_entry_count = 0;
    s_jump_entries = NULL;
    corr_map_free();
    g_strip_span_count = 0;
    g_strip_total_segments = 0;
    g_strip_span_base = NULL;
    g_strip_vertex_base = NULL;

    geo_free();
    free_display_lists();
    free_models_dat_runtime();

    if (s_route_left) {
        free(s_route_left);
        s_route_left = NULL;
    }
    s_route_left_size = 0;

    if (s_route_right) {
        free(s_route_right);
        s_route_right = NULL;
    }
    s_route_right_size = 0;
    td5_ai_set_route_tables(NULL, 0, NULL, 0);

    if (s_traffic_bus) {
        free(s_traffic_bus);
        s_traffic_bus = NULL;
    }
    s_traffic_bus_count = 0;
    s_traffic_cursor = 0;
}


/* ========================================================================
 * Track Probe Functions (migrated from td5re_stubs.c)
 * ======================================================================== */

void UpdateActorTrackPosition(short *probe, int *pos) {
    /*
     * Lightweight span-boundary walk for camera probes.
     *
     * probe is a TD5_TrackProbe laid out as short[]:
     *   [0] = span_index
     *   byte offset 12 = sub_lane_index (int8)
     *
     * pos = { world_x, world_z } in 24.8 fixed-point.
     */
    int span_count;
    int span_idx;
    int sub_lane;

    if (!probe || !pos) return;

    span_count = td5_track_get_span_count();
    if (span_count <= 0) return;

    span_idx = (int)probe[0];
    sub_lane = (int)((int8_t *)probe)[12];

    /* Clamp span index to valid range */
    if (span_idx < 0) span_idx = 0;
    if (span_idx >= span_count) span_idx = span_count - 1;

    /* Clamp sub_lane */
    if (sub_lane < 0) sub_lane = 0;

    /* Write back clamped values */
    probe[0] = (short)span_idx;
    ((int8_t *)probe)[12] = (int8_t)sub_lane;
}

void ComputeActorTrackContactNormal(short *probe, int *pos, int *out_y) {
    /* [GEO FREE ROAM F2-B] roam (camera, scripted/recovery mode): the provider. pos = {x, z}, the
     * same reading as the strip path below (td5_physics.c's scripted refresh passes {x, y, z}). */
    if (td5_roam_active()) { if (out_y && pos) *out_y = td5_roam_ground_xz(pos[0], pos[1], NULL); return; }
    /*
     * Compute terrain contact height at the probe's span/sub-lane
     * for the world position pos = {x, z}.
     *
     * Returns the ground Y height (24.8 fixed-point, span-local units)
     * via *out_y. The camera uses this to compute pitch/roll from
     * three sample points around the vehicle.
     *
     * [CONFIRMED @ 0x00445450] Byte-faithful with orig ComputeActorTrackContactNormal.
     *
     * Triangle-pick + barycentric math verified end-to-end against the
     * orig 2026-05-18 (L5 promotion audit):
     *   - g_trackContactNormalYLut/41 LUT mirrors `k_quad_vertex_offsets[12][2]` byte-for-byte
     *     [CONFIRMED @ 0x00474e40, dumped 2026-05-18: types 3/4 = (-1,0),
     *      6/7 = (0,-1), all others (0,0)].
     *   - Sub_lane==0 / sub_lane==max-1 / interior branches reproduce orig's
     *     per-type triangle selection (probe_span_lane_height at td5_track.c:3367).
     *     Cross-product diagonal test uses identical (vl0, vr1) pivots.
     *   - Bary plane equation matches ComputeTrackTriangleBarycentrics @ 0x004456d0:
     *     port computes `va.y - ((local-va).x*nx + (local-va).z*nz)/ny`, orig
     *     computes `va.y + ((va-local).x*nx + (va-local).z*nz)/ny`. Algebraically
     *     identical via sign distribution (port comment at td5_track.c:3137).
     *   - Final `*out_y = bary_height*256 + origin_y*256` matches orig
     *     `*param_3 = iVar9 + *piVar3 * 0x100` (port returns (origin_y + bary)<<8
     *     after triangle_height factors out the *256).
     *
     * [ARCH-DIVERGENCE — port splits orig 0x00445450 into wrapper + 2 helpers]
     *
     * Original 0x00445450 does THREE jobs in one function:
     *   (1) write probe[4]/[5] = (li/ri + sub_lane + g_trackContactNormalYLut/41[type*2]),
     *   (2) per-type triangle pick (sub_lane edge vs interior),
     *   (3) call ComputeTrackTriangleBarycentrics + write origin_y*256.
     *
     * Port splits these into:
     *   - `td5_track_compute_probe_contact_vertices` (td5_track.c:3004) — job (1).
     *   - `td5_track_compute_contact_height` / `probe_span_lane_height`
     *     (td5_track.c:3367) — jobs (2)+(3).
     *   - This thin wrapper — calls (2)+(3) only, does NOT write probe[4]/[5].
     *
     * Rationale for the split: jobs (1) and (2)+(3) have independent lifecycles
     * in the port — the physics body-probe path needs both, but the camera path
     * (td5_camera.c:624,627,630) only needs (2)+(3) on disposable temp probes.
     * Calling job (1) via the camera path would write contact_vertex_A/B to
     * stack-local probes whose memory is reclaimed before any consumer reads
     * them. Keeping (1) separate keeps the camera path clean and avoids 12
     * wasted bytes per camera-sample (4 probes × 3 ticks × ...).
     *
     * Caller adaptation:
     *   - Physics body-probe path (td5_physics.c:6913+6923) calls
     *     `td5_track_compute_probe_contact_vertices` and then this wrapper
     *     in sequence — semantically equivalent to orig.
     *   - Camera callers (td5_camera.c) call only this wrapper; probe[4]/[5]
     *     writes would be dead, so the omission is benign.
     *
     * Risk: any future caller that uses a LONG-LIVED probe AND reads
     * probe[4]/[5] downstream of this call would see stale data. None exist
     * today. Add a TODO to td5_track_compute_probe_contact_vertices' callsite
     * if a new caller pattern emerges. See
     * todo_compute_actor_track_contact_normal_2026-05-18.md for the original
     * split-discovery audit.
     */
    int span_idx;
    int sub_lane;
    int span_count;
    int32_t height;

    if (!out_y) return;
    *out_y = 0;

    if (!probe || !pos) return;

    span_count = td5_track_get_span_count();
    if (span_count <= 0) return;

    span_idx = (int)probe[0];
    sub_lane = (int)((int8_t *)probe)[12];

    if (span_idx < 0 || span_idx >= span_count) return;
    if (sub_lane < 0) sub_lane = 0;

    /* Delegate to the barycentric contact height resolver */
    height = td5_track_compute_contact_height(span_idx, sub_lane,
                                               pos[0], pos[1]);
    *out_y = (int)height;
}

/*
 * td5_track_get_primary_route_heading — compute track-forward heading for a span.
 *
 * RE basis: InitializeActorTrackPose (0x00434350) + ComputeActorTrackHeading
 *           (0x00435CE0). Both inline the same heading computation:
 *
 *   1. Load strip record at g_trackStripRecords + span_index * 0x18.
 *      [CONFIRMED @ 0x00434380: *0x18 stride used in both functions]
 *   2. Strip byte[0] = span_type; ushort[2] = left_vertex_index (+4);
 *      ushort[3] = right_vertex_index (+6). [CONFIRMED @ 0x00434390]
 *   3. Vertex pool: entry i = short[3]{x,y,z} at +i*6 bytes.
 *      [CONFIRMED @ 0x00434390: (uint)*(ushort*)(puVar1+4)*6]
 *   4. dx/dz computed by span_type switch (cases 1/2/5, 3/4, 6/7).
 *      [CONFIRMED @ 0x00434408/0x00434410/0x00434450]
 *   5. Signed divide-by-4 rounding toward zero.
 *      [CONFIRMED @ 0x00434408: (v + (v>>31 & 3)) >> 2]
 *   6. AngleFromVector12(dx, dz) & 0xFFF returns a 12-bit heading.
 *      [CONFIRMED @ 0x004344D0/0x00434501 in InitializeActorTrackPose]
 *
 * Returns the lateral (right→left) heading of the span in 12-bit angle units
 * (0x000–0xFFF = full circle). Forward heading is this value + 0x400.
 * Returns 0 on invalid span.
 */
int td5_track_get_primary_route_heading(int span_index)
{
    TD5_StripSpan   *sp;
    TD5_StripVertex *vl0, *vl1, *vr0, *vr1;
    int32_t dx, dz;

    if (!s_span_array || !s_vertex_table)
        return 0;
    if (span_index < 0 || span_index >= s_span_count)
        return 0;

    sp = &s_span_array[span_index];

    /* Base vertices — sub_lane NOT added [CONFIRMED @ 0x00434390] */
    vl0 = vertex_at(sp->left_vertex_index);
    vl1 = vertex_at(sp->left_vertex_index + 1);
    vr0 = vertex_at(sp->right_vertex_index);
    vr1 = vertex_at(sp->right_vertex_index + 1);

    switch (sp->span_type) {
    case 1: case 2: case 5:
    case 8: case 9: case 10: case 11:
        /* [CONFIRMED @ 0x00434408] standard quad */
        dx = ((int32_t)vl1->x - (int32_t)vr1->x) - (int32_t)vr0->x + (int32_t)vl0->x;
        dz = ((int32_t)vl1->z - (int32_t)vr1->z) - (int32_t)vr0->z + (int32_t)vl0->z;
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;
    case 3: case 4:
        /* [CONFIRMED @ 0x00434410] diagonal — right+2 vertex */
        {
            TD5_StripVertex *vr2 = vertex_at(sp->right_vertex_index + 2);
            dx = ((int32_t)vl1->x - (int32_t)vr2->x) - (int32_t)vr1->x + (int32_t)vl0->x;
            dz = ((int32_t)vl1->z - (int32_t)vr2->z) - (int32_t)vr1->z + (int32_t)vl0->z;
        }
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;
    case 6: case 7:
        /* [CONFIRMED @ 0x00434450] reversed winding — left+2 vertex */
        {
            TD5_StripVertex *vl2 = vertex_at(sp->left_vertex_index + 2);
            dx = ((int32_t)vl2->x - (int32_t)vr1->x) + (int32_t)vl1->x - (int32_t)vr0->x;
            dz = ((int32_t)vl2->z - (int32_t)vr1->z) + (int32_t)vl1->z - (int32_t)vr0->z;
        }
        dx = (dx + ((dx >> 31) & 3)) >> 2;
        dz = (dz + ((dz >> 31) & 3)) >> 2;
        break;
    default:
        dx = 0; dz = 1;
        break;
    }

    return AngleFromVector12(dx, dz) & 0xFFF;
}

/* ========================================================================
 * Debug overlay: collision wireframe
 *
 * Emits world-space line segments showing the rail and transverse edges of
 * spans within ±span_radius of center_span. The same geometry is what the
 * wall-contact resolvers test probes against, so this is a live view of the
 * collision world as the physics layer sees it.
 *
 * Color scheme:
 *   white   — left/right rails (the actual wall edges)
 *   cyan    — transverse near/far edges (span boundaries)
 *   yellow  — current player span (highlighted on top of white/cyan)
 * ======================================================================== */

static inline void emit_strip_line(const TD5_StripSpan *sp,
                                   const TD5_StripVertex *a,
                                   const TD5_StripVertex *b,
                                   uint32_t argb)
{
    if (!a || !b) return;
    float ax = (float)((int32_t)sp->origin_x + (int32_t)a->x);
    float ay = (float)((int32_t)sp->origin_y + (int32_t)a->y);
    float az = (float)((int32_t)sp->origin_z + (int32_t)a->z);
    float bx = (float)((int32_t)sp->origin_x + (int32_t)b->x);
    float by = (float)((int32_t)sp->origin_y + (int32_t)b->y);
    float bz = (float)((int32_t)sp->origin_z + (int32_t)b->z);
    td5_render_debug_line_world(ax, ay, az, bx, by, bz, argb);
}

/* Extrude a rail edge (a→b) upward by wall_h into a vertical wall face: the
 * raised top edge plus the two vertical posts at each end. +Y is world-up
 * (confirmed: OOB falls drive world_pos.y → -1e9; (origin_y+height)<<8 raises
 * a point). The flat base edge is drawn separately as the rail line. This is
 * what makes the collision WALLS visible as walls instead of road-edge lines. */
static inline void emit_span_wall(const TD5_StripSpan *sp,
                                  const TD5_StripVertex *a,
                                  const TD5_StripVertex *b,
                                  float wall_h, uint32_t argb)
{
    if (!a || !b) return;
    float ax = (float)((int32_t)sp->origin_x + (int32_t)a->x);
    float ay = (float)((int32_t)sp->origin_y + (int32_t)a->y);
    float az = (float)((int32_t)sp->origin_z + (int32_t)a->z);
    float bx = (float)((int32_t)sp->origin_x + (int32_t)b->x);
    float by = (float)((int32_t)sp->origin_y + (int32_t)b->y);
    float bz = (float)((int32_t)sp->origin_z + (int32_t)b->z);
    td5_render_debug_line_world(ax, ay + wall_h, az, bx, by + wall_h, bz, argb); /* top edge */
    td5_render_debug_line_world(ax, ay, az, ax, ay + wall_h, az, argb);          /* post @ a  */
    td5_render_debug_line_world(bx, by, bz, bx, by + wall_h, bz, argb);          /* post @ b  */
}

static void emit_span_wireframe(int span_index, uint32_t rail_color,
                                uint32_t cross_color, uint32_t wall_color,
                                uint32_t lane_color)
{
    if (span_index < 0 || span_index >= s_span_count) return;
    const TD5_StripSpan *sp = &s_span_array[span_index];

    /* Skip sentinels / non-geometry spans. */
    if (sp->span_type == 9 || sp->span_type == 10) return;

    int lane_count = span_lane_count(sp);
    if (lane_count < 1) lane_count = 1;

    int li = (int)sp->left_vertex_index;
    int ri = (int)sp->right_vertex_index;

    /* Layout (corrected 2026-04-28):
     *   li_base + i   = NEAR row, i in [0..lane_count] (left→right)
     *   ri_base + i   = FAR  row */
    TD5_StripVertex *nw = vertex_at(li + 0);
    TD5_StripVertex *ne = vertex_at(li + lane_count);
    TD5_StripVertex *sw = vertex_at(ri + 0);
    TD5_StripVertex *se = vertex_at(ri + lane_count);

    /* Left rail (NW→SW) and right rail (NE→SE) — the wall base edges. */
    emit_strip_line(sp, nw, sw, rail_color);
    emit_strip_line(sp, ne, se, rail_color);

    /* Vertical wall faces: extrude the left/right rails upward so the
     * collision walls show AS walls, not just road-edge lines. Height scales
     * to ~25% of the span's lateral road width so it looks right on any track. */
    if (nw && ne) {
        float wx = (float)((int32_t)ne->x - (int32_t)nw->x);
        float wz = (float)((int32_t)ne->z - (int32_t)nw->z);
        float wall_h = sqrtf(wx * wx + wz * wz) * 0.25f;
        if (wall_h < 1.0f) wall_h = 256.0f;   /* degenerate-width fallback */
        emit_span_wall(sp, nw, sw, wall_h, wall_color);   /* left wall  */
        emit_span_wall(sp, ne, se, wall_h, wall_color);   /* right wall */
    }

    /* Transverse edges (NW→NE, SW→SE) — span boundaries. */
    emit_strip_line(sp, nw, ne, cross_color);
    emit_strip_line(sp, sw, se, cross_color);

    /* Inner lane / sub-lane separators: longitudinal dividers (near→far)
     * between the span's sub-lanes. lane_count comes from the strip data, so
     * this draws lane_count-1 dividers and shows the full lane grid. */
    for (int i = 1; i < lane_count; i++) {
        TD5_StripVertex *n = vertex_at(li + i);
        TD5_StripVertex *s = vertex_at(ri + i);
        emit_strip_line(sp, n, s, lane_color);
    }
}

#define TD5_DBG_MAX_SPANS 8192

/* [task#14] Debug overlay: mark every TD6 breakable prop within max_dist world
 * units of (gx,gz). Each marker is a vertical magenta pole + a base cross sized
 * to the prop's collision radius, so you can SEE where the invisible collision
 * volumes sit and whether they line up with the baked street furniture. Broken
 * props draw dim grey. ground_y is the player's world Y (props sit near it on
 * the mostly-flat urban tracks). Pushes via td5_render_debug_line_world();
 * caller flushes. Drawn under the F12 / [Debug] Collisions overlay. */
void td5_track_debug_emit_prop_markers(float gx, float ground_y, float gz,
                                       float max_dist)
{
    int n = td5_track_td6_prop_count();
    int i;
    float d2max = max_dist * max_dist;
    for (i = 0; i < n; i++) {
        int32_t px, pz; int rw, span;
        float x, z, dx, dz, r;
        uint32_t col;
        if (!td5_track_td6_prop_get(i, &px, &pz, &rw, &span)) continue;
        x = (float)px * (1.0f / 256.0f);
        z = (float)pz * (1.0f / 256.0f);
        dx = x - gx; dz = z - gz;
        if (dx * dx + dz * dz > d2max) continue;
        r = (float)rw;                                   /* collision radius (world) */
        col = td5_track_td6_prop_is_broken(i) ? 0xFF606060u   /* grey = broken */
                                              : 0xFFFF20FFu;  /* magenta = standing */
        /* vertical pole */
        td5_render_debug_line_world(x, ground_y, z, x, ground_y + 600.0f, z, col);
        /* base cross (shows the hit radius) */
        td5_render_debug_line_world(x - r, ground_y, z, x + r, ground_y, z, col);
        td5_render_debug_line_world(x, ground_y, z - r, x, ground_y, z + r, col);
        /* a small cap so the pole top is easy to spot */
        td5_render_debug_line_world(x - 60.0f, ground_y + 600.0f, z,
                                    x + 60.0f, ground_y + 600.0f, z, col);
        td5_render_debug_line_world(x, ground_y + 600.0f, z - 60.0f,
                                    x, ground_y + 600.0f, z + 60.0f, col);
    }
}

void td5_track_debug_emit_collision_lines(int center_span, int span_radius)
{
    if (!s_span_array || !s_vertex_table || s_span_count <= 0) return;
    if (center_span < 0 || center_span >= s_span_count) return;
    if (span_radius < 0) span_radius = 0;

    const uint32_t RAIL_COLOR   = 0xFFFFFFFFu; /* white  — wall base edge */
    const uint32_t CROSS_COLOR  = 0xFF00FFFFu; /* cyan   — span boundaries */
    const uint32_t WALL_COLOR   = 0xFFFF2020u; /* red    — vertical collision wall */
    const uint32_t LANE_COLOR   = 0xFF30E030u; /* green  — lane / sub-lane dividers */
    const uint32_t PLAYER_RAIL  = 0xFFFFFF00u; /* yellow */
    const uint32_t PLAYER_CROSS = 0xFFFFA000u; /* amber  */
    const uint32_t PLAYER_WALL  = 0xFFFF8000u; /* orange   — player-span wall */
    const uint32_t PLAYER_LANE  = 0xFF90FF90u; /* lt green — player-span lanes */

    const int total = s_span_count;
    int ring_length = g_td5.track_span_ring_length;
    if (ring_length <= 0 || ring_length > total) ring_length = total;

    /* Topological BFS from the player's span so BOTH arms of a fork are drawn.
     * Neighbours = contiguous ±1 (kept within the same main/branch array
     * region) PLUS junction branch links: type 8 → link_next, type 11 →
     * link_prev, sentinels 9/10 wrap the ring [CONFIRMED @ 0x004440F0
     * resolve_neighbor]. A flat index window only follows the arm whose spans
     * are contiguous; branch spans live past ring_length and are reachable only
     * through the junction link, so the other branch was never shown. */
    if (total > TD5_DBG_MAX_SPANS) {
        /* Track exceeds the BFS scratch tables — fall back to a contiguous
         * window so we never index out of bounds. */
        int lo = center_span - span_radius, hi = center_span + span_radius;
        if (lo < 0) lo = 0;
        if (hi >= total) hi = total - 1;
        for (int s = lo; s <= hi; s++)
            if (s != center_span)
                emit_span_wireframe(s, RAIL_COLOR, CROSS_COLOR, WALL_COLOR, LANE_COLOR);
        emit_span_wireframe(center_span, PLAYER_RAIL, PLAYER_CROSS, PLAYER_WALL, PLAYER_LANE);
        return;
    }

    /* Generation-stamped visited set avoids a per-call memset of the tables. */
    static int32_t s_visit_stamp[TD5_DBG_MAX_SPANS];
    static int32_t s_visit_depth[TD5_DBG_MAX_SPANS];
    static int32_t s_visit_queue[TD5_DBG_MAX_SPANS];
    static int32_t s_visit_gen = 0;
    s_visit_gen++;

    int qh = 0, qt = 0;
    s_visit_stamp[center_span] = s_visit_gen;
    s_visit_depth[center_span] = 0;
    s_visit_queue[qt++] = center_span;

    while (qh < qt) {
        int s = s_visit_queue[qh++];
        int d = s_visit_depth[s];
        const TD5_StripSpan *sp = &s_span_array[s];

        emit_span_wireframe(s,
            (s == center_span) ? PLAYER_RAIL  : RAIL_COLOR,
            (s == center_span) ? PLAYER_CROSS : CROSS_COLOR,
            (s == center_span) ? PLAYER_WALL  : WALL_COLOR,
            (s == center_span) ? PLAYER_LANE  : LANE_COLOR);

        if (d >= span_radius) continue;

        int nbr[4], nc = 0;
        int t = (int)sp->span_type;
        /* contiguous neighbours, but never bridge the main<->branch array split */
        if (s + 1 < total && ((s < ring_length) == (s + 1 < ring_length))) nbr[nc++] = s + 1;
        if (s - 1 >= 0    && ((s < ring_length) == (s - 1 < ring_length))) nbr[nc++] = s - 1;
        /* junction / sentinel branch links (the OTHER fork arm) */
        if ((t == 8 || t == 10) && sp->link_next >= 0 && sp->link_next < total) nbr[nc++] = (int)sp->link_next;
        if ((t == 11 || t == 9) && sp->link_prev >= 0 && sp->link_prev < total) nbr[nc++] = (int)sp->link_prev;

        for (int k = 0; k < nc; k++) {
            int n = nbr[k];
            if (s_visit_stamp[n] != s_visit_gen) {
                s_visit_stamp[n] = s_visit_gen;
                s_visit_depth[n] = d + 1;
                if (qt < TD5_DBG_MAX_SPANS) s_visit_queue[qt++] = n;
            }
        }
    }

    /* Re-emit the player span last so its highlight wins at shared edges. */
    emit_span_wireframe(center_span, PLAYER_RAIL, PLAYER_CROSS, PLAYER_WALL, PLAYER_LANE);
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
 *   0x00406950  ClearTrackSegmentVisibilityTable  [ARCH-DIVERGENCE: broadphase grid array-width compaction + chain fold; L5 sweep 2026-05-21]
 *     Ghidra-verified 0x00406950: orig writes 0x100 uint32_t entries of
 *     0xFFFFFFFF into gBroadphaseSpatialGrid, then walks a separate
 *     chain-link table at gBroadphaseActorChainLinks (stride 0x14, end
 *     0x483178) zeroing/initializing each per-actor record. The port
 *     folds both passes into td5_physics.c:4041 ResolveVehicleContacts:
 *     the spatial grid is compressed from uint32_t[256] to uint8_t[256]
 *     (s_collision_grid, since chain-head fits a byte sentinel
 *     0xFF == COLLISION_CHAIN_END) and the per-actor chain link lives
 *     inside g_actor_aabb[i][4] which is unconditionally written before
 *     read each frame. Functionally equivalent; no orig-side standalone
 *     equivalent in td5_track.c.
 *   0x0040B1C0  BuildTrackTextureCache  [CONFIRMED @ 0x0040B1C0 BuildTrackTextureCache; L5 sweep 2026-05-21]
 *     Byte-faithful: 11-byte thunk that drops param_1/param_2 and tail-
 *     calls BuildTrackTextureCacheImpl(param_3). Port's
 *     td5_asset_build_track_texture_cache callers invoke the impl
 *     directly with the third argument, same effect, same drop. No port
 *     wrapper needed.
 *   0x00434740  ComputeRouteForwardOvershootScalar  [ARCH-DIVERGENCE: dead code, sole caller discards return; L5 sweep 2026-05-21]
 *     Ghidra-verified 0x00434740: orig's own header comment notes
 *     "the only caller recomputes the target vector and discards the
 *     return value", and the function has no observable side effects
 *     (pure compute returning an int). Port omits it entirely; no
 *     consumer exists. Confirmed dead from re/analysis perspective.
 *   0x0043FB70  ReadTrackStaticDataChunk  [ARCH-DIVERGENCE: streaming inflate callback removed; L5 sweep 2026-05-21]
 *     Ghidra-verified 0x0043FB70: one-line callback that fread()s 0x10000
 *     bytes into g_zipIoBuffer64K from g_zipArchiveFileHandle. Used by the
 *     original binary's chunked streaming inflate. Port uses
 *     td5_inflate.c's mem-to-mem decompressor which loads the whole
 *     compressed stream into memory before inflating, removing the
 *     streaming callback entirely.
 *   0x0043FBC0  DecompressTrackDataStream  [ARCH-DIVERGENCE: streaming inflate bit-reader removed; L5 sweep 2026-05-21]
 *     Ghidra-verified 0x0043FBC0: streaming-chunk bit-reader that
 *     consumes N bytes from a 0x10000-byte buffer, refilling via fread
 *     when g_zipCdReadCursor exhausts. Replaced wholesale by mem-to-mem
 *     inflate in td5_inflate.c -- the port reads the entire compressed
 *     blob once, so there is no chunk-refill state machine.
 */
