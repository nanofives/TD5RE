/* td5_roam_tvcam.c -- GEO FREE ROAM: the TV-style replay camera of a city race (PORT-ONLY, round G GE item 1).
 * Contract and rules: td5_roam_tvcam.h. */
#include "td5_roam_tvcam.h"
#include "td5_platform.h"       /* TD5_LOG_*, td5_plat_time_us */
#include "td5_replay.h"         /* td5_replay_roam_place_pos */
#include "td5_roam_mode.h"      /* td5_roam_world_origin */
#include "td5_roam_route.h"     /* the planner street graph */
#include "td5_roam_physics.h"   /* td5_roam_drivable_at */
#include "td5_roam_tile.h"      /* ROAM_EF_* */

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define LOG_TAG "replay"

#define TV_M         (430.0 * 256.0)   /* 24.8 place units per metre */
#define TV_UP_M      5.0               /* a corner eye above the street */
#define TV_KERB_UP_M 3.0               /* a kerb eye: under the kerbside tree canopies */
#define TV_FAR_M     90.0              /* farther than this: cut */
#define TV_CUT_M     60.0              /* a shot cuts in with the car at most this far */
#define TV_PAST_M    35.0              /* past the closest point and this far: cut */
#define TV_LOST_T    9                 /* ticks out of sight: cut */
#define TV_MIN_T     60                /* a shot must see the car 2 s from the cut */
#define TV_MAX_T     360               /* 12 s at most on one shot */
#define TV_CHASE_T   120               /* 4 s on the chase camera after TV_ROW shots */
#define TV_RETRY_T   45                /* no candidate: chase for 1.5 s, then search again */
#define TV_START_T   75                /* the replay opens on the chase camera */
#define TV_ROW       3
#define TV_STEP_T    6                 /* scoring samples every 6 ticks */
#define TV_NSAMP     (TV_MAX_T / TV_STEP_T + 1)
#define TV_MAX_CAND  64
#define TV_MAX_NODE  12

typedef struct {
    int     kind;          /* 0 chase, 1 street shot */
    int     k_last;        /* last solved frame + 1 */
    int     k_until;       /* chase: search for a shot at this frame */
    int     k_start;       /* street shot: its first frame */
    int     lost;          /* consecutive ticks out of sight */
    int     in_row;        /* street shots since the last chase spell */
    int     cut;
    int     src;           /* 1 corner, 2 kerb */
    double  d_min;
    int64_t eye[3];        /* 24.8 PLACE */
    int64_t node_key, last_node_key;
    int     k_close;       /* street shot: the frame of its planned closest approach */
} TvCam;

static TvCam s_tv[4];
static TD5_RoamTvcamStats s_st;

void td5_roam_tvcam_reset(void)
{
    memset(s_tv, 0, sizeof s_tv);
    memset(&s_st, 0, sizeof s_st);
    s_st.dmin_m = 1e9;
}

int td5_roam_tvcam_close_frame(int view)
{
    if (view < 0 || view >= 4 || s_tv[view].kind != 1) return -1;
    return s_tv[view].k_close;
}

int td5_roam_tvcam_current(int view)
{
    if (view < 0 || view >= 4 || s_tv[view].kind != 1) return 0;
    return s_tv[view].src;
}

void td5_roam_tvcam_stats(TD5_RoamTvcamStats *out)
{
    if (!out) return;
    *out = s_st;
    if (out->dmin_m > 1e8) out->dmin_m = 0.0;
}

/* ---- street queries (24.8 PLACE in, the resident road tiles answer) ------------------------------------------- */

static int tv_drivable(int64_t px, int64_t pz, int64_t y_ref, int32_t *h, int32_t *above)
{
    int32_t ox, oz;
    td5_roam_world_origin(&ox, &oz);
    return td5_roam_drivable_at((int32_t)(px - (int64_t)ox * 256), (int32_t)(pz - (int64_t)oz * 256), (int32_t)y_ref,
                                h, above);
}

/* the planner edge under a PLACE point is a tunnel or a building passage */
static int tv_tunnel(int64_t px, int64_t pz)
{
    int e;
    double along, dm;
    TD5_RouteGEdge ev;
    if (!td5_roam_route_graph_snap_edge((double)px / 256.0, (double)pz / 256.0, 15.0, &e, &along, &dm)) return 0;
    if (!td5_roam_route_graph_edge_view(e, &ev)) return 0;
    return (ev.flags & (ROAM_EF_BORE | ROAM_EF_PASSAGE)) != 0;
}

/* an eye over (px, pz): over a street, under no deck, on no tunnel; *ey = the street + TV_UP_M */
static int tv_eye_at(int64_t px, int64_t pz, int64_t y_ref, int64_t *ey, double up_m)
{
    int32_t h, ha;
    if (!tv_drivable(px, pz, y_ref, &h, &ha)) return 0;
    *ey = (int64_t)h + (int64_t)(up_m * TV_M);
    if (ha != INT32_MIN && (int64_t)ha < *ey + (int64_t)(1.5 * TV_M)) return 0;
    if (tv_tunnel(px, pz)) return 0;
    return 1;
}

static double tv_dist_m(const int64_t a[3], const int64_t b[3])
{
    const double dx = (double)(a[0] - b[0]), dy = (double)(a[1] - b[1]), dz = (double)(a[2] - b[2]);
    return sqrt(dx * dx + dy * dy + dz * dz) / TV_M;
}

/* the line from the eye to the car (0.8 m above its origin) stays over the streets, above them and under any deck */
static int tv_los(const int64_t e[3], const int64_t car[3])
{
    const double tx = (double)car[0], ty = (double)car[1] + 0.8 * TV_M, tz = (double)car[2];
    const double dx = tx - (double)e[0], dy = ty - (double)e[1], dz = tz - (double)e[2];
    const double lxz = sqrt(dx * dx + dz * dz) / TV_M;
    int n = (int)(lxz / 3.0) + 1, i;
    for (i = 1; i < n; i++) {
        const double f = (double)i / n;
        const double rest = (1.0 - f) * lxz;
        int32_t h, ha;
        int64_t x, y, z;
        if (rest < 2.5 || f * lxz < 1.0) continue;   /* the car's own footprint, the eye's spot */
        x = (int64_t)((double)e[0] + dx * f);
        y = (int64_t)((double)e[1] + dy * f);
        z = (int64_t)((double)e[2] + dz * f);
        if (!tv_drivable(x, z, y, &h, &ha)) return 0;                     /* off the streets: a block */
        if (y < (int64_t)h + (int64_t)(0.25 * TV_M)) return 0;            /* under the street (a crest) */
        if (ha != INT32_MIN && y > (int64_t)ha - (int64_t)TV_M) return 0;  /* through a deck */
    }
    return 1;
}

/* ---- the shot search ------------------------------------------------------------------------------------------ */

typedef struct { int64_t eye[3]; int src; int64_t node_key; int median; } TvCand;
typedef struct { int ok, tunnel; int64_t p[3]; } TvSamp;

static int tv_add(TvCand *c, int *n, const int64_t eye[3], int src, int64_t key)
{
    if (*n >= TV_MAX_CAND) return 0;
    c[*n].median = 0;
    c[*n].eye[0] = eye[0]; c[*n].eye[1] = eye[1]; c[*n].eye[2] = eye[2];
    c[*n].src = src; c[*n].node_key = key;
    (*n)++;
    return 1;
}

/* bearing (rad) of the arm `inc` leaving its node, taken 8 m out (the first vertex may sit inside the junction) */
static int tv_arm_bearing(int inc, double nx, double nz, double *ang, unsigned *flags)
{
    TD5_RouteGEdge ev;
    int i, n;
    double x = nx, z = nz;
    if (!td5_roam_route_graph_edge_view(inc >> 1, &ev) || ev.npt < 2) return 0;
    *flags = (unsigned)ev.flags;
    n = ev.npt;
    for (i = 1; i < n; i++) {
        const int j = (inc & 1) ? n - 1 - i : i;
        x = ev.pt[2 * j]; z = ev.pt[2 * j + 1];
        if ((x - nx) * (x - nx) + (z - nz) * (z - nz) >= (8.0 * 430.0) * (8.0 * 430.0)) break;
    }
    if (x == nx && z == nz) return 0;
    *ang = atan2(z - nz, x - nx);
    return 1;
}

static void tv_corners(int node, int64_t y_ref, TvCand *c, int *nc)
{
    static const double k_d[] = { 16.0, 13.0, 10.5, 8.5, 6.5 };
    TD5_RouteGNode nd;
    double ang[16], t;
    int na = 0, i, j;
    if (!td5_roam_route_graph_node_view(node, &nd) || nd.ninc < 3) return;
    for (i = 0; i < nd.ninc && na < 16; i++) {
        unsigned fl = 0;
        if (!tv_arm_bearing(nd.inc[i], nd.x, nd.z, &ang[na], &fl)) continue;
        if (fl & (ROAM_EF_BORE | ROAM_EF_PASSAGE)) return;   /* a tunnel mouth: no corner shot here */
        na++;
    }
    for (i = 1; i < na; i++)
        for (j = i; j > 0 && ang[j - 1] > ang[j]; j--) { t = ang[j]; ang[j] = ang[j - 1]; ang[j - 1] = t; }
    for (i = 0; i < na; i++) {
        const double a0 = ang[i], a1 = (i + 1 < na) ? ang[i + 1] : ang[0] + 2.0 * M_PI;
        const double gap = a1 - a0, bis = a0 + gap * 0.5;
        int d;
        if (gap < 0.6 || gap > 3.3) continue;   /* two arms almost together, or no real corner between them */
        for (d = 0; d < (int)(sizeof k_d / sizeof k_d[0]); d++) {
            int64_t e[3];
            e[0] = (int64_t)((nd.x + cos(bis) * k_d[d] * 430.0) * 256.0);
            e[2] = (int64_t)((nd.z + sin(bis) * k_d[d] * 430.0) * 256.0);
            if (tv_eye_at(e[0], e[2], y_ref, &e[1], TV_UP_M)) { tv_add(c, nc, e, 1, nd.key); break; }
            s_st.cand_bad_eye++;
        }
    }
}

static void tv_kerbs(const int64_t pf[3], const int64_t pa[3], const int64_t pb[3], TvCand *c, int *nc)
{
    const double dx = (double)(pb[0] - pa[0]), dz = (double)(pb[2] - pa[2]);
    const double L = sqrt(dx * dx + dz * dz);
    int side;
    if (L < 0.5 * TV_M) return;   /* standing still: no "beside the path" */
    for (side = -1; side <= 1; side += 2) {
        const double sx = dz / L * side, sz = -dx / L * side;
        int lat, last = -1, median = 0;
        for (lat = 2; lat <= 14; lat++) {
            int32_t h, ha;
            const int64_t x = pf[0] + (int64_t)(sx * lat * TV_M), z = pf[2] + (int64_t)(sz * lat * TV_M);
            if (tv_drivable(x, z, pf[1], &h, &ha)) last = lat;
            else if (last >= 0) break;
        }
        if (last >= 0) {   /* street again within 10 m past the kerb: a median (trees, lamp posts stand on it) */
            for (lat = last + 2; lat <= last + 10 && !median; lat++) {
                int32_t h, ha;
                if (tv_drivable(pf[0] + (int64_t)(sx * lat * TV_M), pf[2] + (int64_t)(sz * lat * TV_M), pf[1], &h, &ha))
                    median = 1;
            }
        }
        if (last >= 4) {   /* the eye 2 m in from the kerb and 3 m up: clear of the kerbside trees and posts */
            int64_t e[3];
            e[0] = pf[0] + (int64_t)(sx * (last - 2.0) * TV_M);
            e[2] = pf[2] + (int64_t)(sz * (last - 2.0) * TV_M);
            if (tv_eye_at(e[0], e[2], pf[1], &e[1], TV_KERB_UP_M)) { if (tv_add(c, nc, e, 2, 0)) c[*nc - 1].median = median; }
            else s_st.cand_bad_eye++;
        }
    }
}

/* how long (ticks) the eye sees the car from frame k on, sampled; 0 = not in sight at the cut */
static int tv_seen_ticks(const int64_t eye[3], const TvSamp *sm, int ns, double *dmin, int *jmin)
{
    int j, seen = 0;
    *dmin = 1e9;
    *jmin = 0;
    for (j = 0; j < ns; j++) {
        double d;
        if (!sm[j].ok || sm[j].tunnel) break;
        d = tv_dist_m(eye, sm[j].p);
        if (d > (j == 0 ? TV_CUT_M : TV_FAR_M) || !tv_los(eye, sm[j].p)) break;
        if (d < *dmin) { *dmin = d; *jmin = j; }
        seen = j * TV_STEP_T;
    }
    return seen;
}

static int tv_plan(TvCam *C, int slot, int k, int nfr)
{
    static TvCand cand[TV_MAX_CAND];
    TvSamp sm[TV_NSAMP];
    int nodes[TV_MAX_NODE], nn = 0, nc = 0, ns = 0, i, j, best = -1, best_seen = 0, best_jmin = 0;
    double best_score = -1e9, best_dmin = 0.0;
    const uint64_t t0 = td5_plat_time_us();
    static const int k_lc[] = { 60, 90, 120, 150 };
    static const int k_lk[] = { 75, 120 };
    s_st.plans++;
    for (j = 0; j < TV_NSAMP; j++) {   /* the car's path from now on, once for every candidate */
        const int kk = k + j * TV_STEP_T;
        if (kk >= nfr) break;
        sm[j].ok = td5_replay_roam_place_pos(kk, slot, sm[j].p);
        sm[j].tunnel = sm[j].ok ? tv_tunnel(sm[j].p[0], sm[j].p[2]) : 0;
        ns = j + 1;
    }
    if (ns < TV_MIN_T / TV_STEP_T + 1 || !sm[0].ok) { s_st.plans_empty++; return 0; }
    /* CORNERS: junctions within 40 m of where the car will be 2..5 s from now */
    for (i = 0; i < (int)(sizeof k_lc / sizeof k_lc[0]); i++) {
        int64_t pf[3];
        const int nnode = td5_roam_route_graph_nnode();
        int n;
        if (k + k_lc[i] >= nfr || !td5_replay_roam_place_pos(k + k_lc[i], slot, pf)) continue;
        for (n = 0; n < nnode && nn < TV_MAX_NODE; n++) {
            TD5_RouteGNode nd;
            double dx, dz;
            int q, dup = 0;
            if (!td5_roam_route_graph_node_view(n, &nd) || nd.ninc < 3) continue;
            dx = nd.x * 256.0 - (double)pf[0]; dz = nd.z * 256.0 - (double)pf[2];
            if (dx * dx + dz * dz > (40.0 * TV_M) * (40.0 * TV_M)) continue;
            for (q = 0; q < nn; q++) if (nodes[q] == n) dup = 1;
            if (!dup) nodes[nn++] = n;
        }
    }
    for (i = 0; i < nn; i++) tv_corners(nodes[i], sm[0].p[1], cand, &nc);
    /* KERBS beside the path 2.5 and 4 s from now */
    for (i = 0; i < (int)(sizeof k_lk / sizeof k_lk[0]); i++) {
        int64_t pf[3], pa[3], pb[3];
        const int kf = k + k_lk[i];
        if (kf + 6 >= nfr || !td5_replay_roam_place_pos(kf, slot, pf) || !td5_replay_roam_place_pos(kf - 6, slot, pa) ||
            !td5_replay_roam_place_pos(kf + 6, slot, pb)) continue;
        tv_kerbs(pf, pa, pb, cand, &nc);
    }
    for (i = 0; i < nc; i++) {
        double dmin, score;
        int jmin;
        const int seen = tv_seen_ticks(cand[i].eye, sm, ns, &dmin, &jmin);
        s_st.cand_tested++;
        if (seen < TV_MIN_T) continue;
        score = seen + (cand[i].src == 1 ? 20.0 : 0.0) + (dmin >= 6.0 && dmin <= 30.0 ? 15.0 : 0.0)
                - (cand[i].median ? 60.0 : 0.0)
                - (cand[i].node_key && cand[i].node_key == C->last_node_key ? 100.0 : 0.0);
        if (score > best_score) { best_score = score; best = i; best_seen = seen; best_dmin = dmin; best_jmin = jmin; }
    }
    {
        const double ms = (double)(td5_plat_time_us() - t0) / 1000.0;
        if (ms > s_st.plan_ms_max) s_st.plan_ms_max = ms;
    }
    if (best < 0) { s_st.plans_empty++; return 0; }
    memcpy(C->eye, cand[best].eye, sizeof C->eye);
    C->src = cand[best].src;
    C->node_key = cand[best].node_key;
    C->k_close = k + best_jmin * TV_STEP_T;
    if (C->src == 1) s_st.shots_corner++; else s_st.shots_kerb++;
    TD5_LOG_I(LOG_TAG, "roam tv camera: frame %d %s shot (%d candidate(s), %d junction(s)), sees the car %.1f s, closest %.1f m",
              k, C->src == 1 ? "CORNER" : "KERB", nc, nn, best_seen / 30.0, best_dmin);
    return 1;
}

/* ---- per tick ------------------------------------------------------------------------------------------------- */

static void tv_chase(TvCam *C, int k, int ticks)
{
    C->kind = 0;
    C->k_until = k + ticks;
    C->cut = 1;
    s_st.chase_spans++;
}

static void tv_try_shot(TvCam *C, int slot, int k, int nfr)
{
    if (tv_plan(C, slot, k, nfr)) {
        C->kind = 1;
        C->k_start = k;
        C->lost = 0;
        C->d_min = 1e9;
        C->cut = 1;
    } else {
        tv_chase(C, k, TV_RETRY_T);
    }
}

int td5_roam_tvcam_solve(int view, int slot, int k, int nfr, int64_t eye_place[3], int *cut)
{
    TvCam *C;
    int64_t car[3];
    if (cut) *cut = 0;
    if (view < 0 || view >= 4 || k < 0 || !td5_replay_roam_place_pos(k, slot, car)) return 0;
    C = &s_tv[view];
    if (C->k_last != k + 1) {   /* the plan advances once per posed frame */
        C->k_last = k + 1;
        if (C->kind == 0 && C->k_until == 0) { C->k_until = k + TV_START_T; s_st.chase_spans++; }
        if (C->kind == 1) {
            const double d = tv_dist_m(C->eye, car);
            const int vis = d <= TV_FAR_M && !tv_tunnel(car[0], car[2]) && tv_los(C->eye, car);
            const int age = k - C->k_start;
            int end = 0;
            {   /* the eye still stands over a street, under nothing (the search guaranteed it; this measures it) */
                int32_t h, ha;
                const int on = tv_drivable(C->eye[0], C->eye[2], C->eye[1] - (int64_t)((C->src == 1 ? TV_UP_M : TV_KERB_UP_M) * TV_M), &h, &ha);
                if (!on || (int64_t)h >= C->eye[1] || (ha != INT32_MIN && (int64_t)ha <= C->eye[1])) s_st.eye_bad_ticks++;
            }
            s_st.shot_ticks++;
            if (vis) {
                s_st.shot_seen++;
                if (d < s_st.dmin_m) s_st.dmin_m = d;
                if (d > s_st.dmax_m) s_st.dmax_m = d;
            }
            C->lost = vis ? 0 : C->lost + 1;
            if (d > TV_FAR_M) { end = 1; s_st.end_far++; }
            else if (age >= TV_MIN_T && d > C->d_min + 1.0 && d > TV_PAST_M) { end = 1; s_st.end_past++; }
            else if (C->lost >= TV_LOST_T) { end = 1; s_st.end_lost++; }
            else if (age >= TV_MAX_T) { end = 1; s_st.end_long++; }
            if (d < C->d_min) C->d_min = d;
            if (end) {
                C->last_node_key = C->node_key;
                if (++C->in_row >= TV_ROW) { C->in_row = 0; tv_chase(C, k, TV_CHASE_T); }
                else tv_try_shot(C, slot, k, nfr);
            }
        } else if (k >= C->k_until) {
            if (k + TV_MIN_T < nfr) tv_try_shot(C, slot, k, nfr);
            else C->k_until = nfr + 1;   /* the end is near: stay on the chase camera */
        }
    }
    if (cut) { *cut = C->cut; C->cut = 0; }
    if (C->kind != 1) return 0;
    eye_place[0] = C->eye[0]; eye_place[1] = C->eye[1]; eye_place[2] = C->eye[2];
    return 1;
}
