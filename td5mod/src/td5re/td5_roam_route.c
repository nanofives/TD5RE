/**
 * td5_roam_route.c -- GEO FREE ROAM: the route model + planner (PORT-ONLY, F5-A).
 * Contract: td5_roam_route.h. Design: docs/plans/GEO_FREE_ROAM.md "Route, race and barriers".
 *
 * Sections: planner graph (ROAMTILE EDGE records -> compact graph) / snap grid / A* over
 * directed edges / waypoint edits + undo / save + load. Drawing and input are
 * td5_roam_route_ui.c.
 *
 * DETERMINISM. Runs are sorted by (edge key, row0) before they are merged, nodes by key, the
 * snap grid by (cell, segment), so the planner never depends on file order or a pointer.
 * Ties in Dijkstra break on the state index.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "td5_platform.h"
#include "td5_config.h"
#include "td5re.h"              /* [round Y YK] g_td5.simulation_tick_counter: the graph adopted at sim ticks */
#include "td5_geo.h"
#include "td5_track.h"          /* td5_track_quad_vertices */
#include "td5_roam_tile.h"
#include "td5_roam_mode.h"
#include "td5_roam_route.h"
#include "td5_fp.h"
#include "td5_types.h"
#include "td5_race_state.h"     /* [F9b] td5_game_get_actor: the region follows the car */
#include "td5_roam_partido.h"   /* [F9b] which tiles are in the place */
#include "td5_roam_stream.h"    /* [F9b] missing region tiles are built by the stream worker */
#include "td5_roam_race.h"      /* [F9b] no replan under a running race */
#include "td5_roam_rules.h"     /* [roam LG] speed limits + turn restrictions */
#include "deps/cjson/cJSON.h"
#include "../../../re/include/td5_actor_struct.h"

#define LOG_TAG "roam"

#define RR_UPM          430.0
#define RR_SNAP_CELL    55040.0        /* 128 m, place frame units */
#define RR_SNAP_MAX_M   250.0
#define RR_UNDO_MAX     32

/* ============================================================ planner graph == */

typedef struct {
    uint64_t key;
    int64_t  end_key[2];
    int      node[2];
    int      pt0, npt;
    int32_t  minx, maxx, minz, maxz;   /* polyline bbox, place frame */
    double   plen;               /* polyline length, units */
    int8_t   oneway;             /* 0 two-way, +1 a->b, -1 b->a */
    uint8_t  klass, lanes, flags;
    uint8_t  maxspeed;           /* [roam LG] posted limit km/h, 0 = untagged (the EDGE record's maxspeed_kph) */
    double   w;                  /* [roam LG] A* cost per unit: 40 / limit km/h (time), 1 with TD5RE_ROAM_ROUTE_TIME=0 */
    int8_t   rb_dir;             /* [roam QD] a roundabout piece OSM leaves untagged: its implied one-way (+1 a->b, -1 b->a), 0 none */
} RrEdge;

typedef struct {
    int64_t key;
    double  x, z;
    int     first, ninc;         /* slice of g.inc[]: edge*2 + end */
    uint8_t cent;                /* x,z came from a NODE record (cluster centroid), not the key cell */
    double  cx, cz;              /* [G2] where the A* connector goes through the node: x,z, or a point ON the patch (x,z stay the junction centre: the traffic's stop lines use it) */
    int     turn0;               /* [G2] 1 + offset of this node's ninc x ninc turn table in g.turn[], 0 = none */
    uint8_t ban;                 /* [roam LG] 1 = some (arm in, arm out) pair here is banned (g.ban[]) */
} RrNode;

/* [G2] how the A* joins two arms of a node whose centre is not enough: mode 0 = through the node position,
 * 1 = straight from arm end to arm end, 2 = through (x, z) */
typedef struct { int8_t mode; double x, z, x2, z2; } RrTurn;

/* [G2] one cluster's patch triangles (place frame, 3 x,z pairs each), kept while the tiles are read so the
 * connector point of a node can be put ON its patch (rr_fix_centres) */
typedef struct { int64_t key; int first, n; } RrPatch;
typedef struct { int32_t p[6]; } RrPatchTri;

typedef struct { int64_t cell; int seg; } RrCellSeg;

static int64_t rr_cell(int cx, int cz) { return (int64_t)(((uint64_t)(uint32_t)cx << 32) | (uint64_t)(uint32_t)cz); }

typedef struct {
    int      ready;
    char     place[64];
    RrEdge  *edge;  int nedge;
    RrNode  *node;  int nnode;
    int     *inc;   int ninc;
    int32_t *pt;    int npt;     /* x,z pairs, place frame */
    double  *cum;                /* per point: units from the edge's first point */
    int     *seg_edge;           /* per point: edge index (segment j = pt j .. j+1 of that edge) */
    RrCellSeg *cs;  int ncs;
    double   ms, km;
    int      ntiles;
    int    (*tiles)[2];          /* [F9b] the tiles read, sorted (tx, tz): the region this graph covers */
    struct RrSig *sig; int nsig; /* [F8] signalised clusters (SIGN records), sorted by key */
    RrTurn  *turn;  int nturn;   /* [G2] per-pair connectors of the nodes that need one */
    struct RrBan *ban; int nban; /* [roam LG] banned turns, sorted (node, in, out) */
    TD5_RouteRestrCensus rc;     /* [roam LG] how the restrictions matched this graph */
    int      time_cost;          /* [roam LG] 1 = edge costs are times (TD5RE_ROAM_ROUTE_TIME) */
} RrGraph;

/* [roam LG] one banned turn at node `node`: arriving through inc `in` (edge*2 + the end at the node), leaving
 * through inc `out` (node_view inc[] values, both) */
typedef struct RrBan { int node, in, out; } RrBan;

/* [F8] one signalised cluster: its arms in the tile's ARM order (the furniture's order) */
#define RR_SIG_ARMS 16
typedef struct RrSig { int64_t key; int narm; int16_t bear[RR_SIG_ARMS]; uint64_t ekey[RR_SIG_ARMS]; } RrSig;

static RrGraph g;

typedef struct { uint64_t key; int row0, n, off; int64_t ek0, ek1; int8_t oneway; uint8_t klass, lanes, flags, maxspeed; } RrRun;
typedef struct { int64_t key; double x, z; } RrCent;

typedef struct { void *p; int n, cap; size_t sz; } RrVec;

static void *rr_vec_add(RrVec *v)
{
    if (v->n >= v->cap) {
        int nc = v->cap ? v->cap * 2 : 1024;
        void *np = realloc(v->p, (size_t)nc * v->sz);
        if (!np) return NULL;
        v->p = np; v->cap = nc;
    }
    return (char *)v->p + (size_t)v->n++ * v->sz;
}

static int rr_cmp_run(const void *a, const void *b)
{
    const RrRun *x = (const RrRun *)a, *y = (const RrRun *)b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    if (x->row0 != y->row0) return x->row0 < y->row0 ? -1 : 1;
    return 0;
}
static int rr_cmp_i64(const void *a, const void *b)
{
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}
static int rr_cmp_cent(const void *a, const void *b)
{
    const RrCent *x = (const RrCent *)a, *y = (const RrCent *)b;
    return x->key < y->key ? -1 : (x->key > y->key ? 1 : 0);
}
static int rr_cmp_sig(const void *a, const void *b)
{
    const RrSig *x = (const RrSig *)a, *y = (const RrSig *)b;
    return x->key < y->key ? -1 : (x->key > y->key ? 1 : 0);
}
static int rr_cmp_cs(const void *a, const void *b)
{
    const RrCellSeg *x = (const RrCellSeg *)a, *y = (const RrCellSeg *)b;
    if (x->cell != y->cell) return x->cell < y->cell ? -1 : 1;
    return x->seg < y->seg ? -1 : (x->seg > y->seg ? 1 : 0);
}

/* node key (td5_roam_node_key): (kx << 32) | (uint32)kz, 10-unit cells */
static void rr_key_pos(int64_t key, double *x, double *z)
{
    *x = (double)(int32_t)(key >> 32) * 10.0;
    *z = (double)(int32_t)(uint32_t)(key & 0xFFFFFFFFll) * 10.0;
}

static int rr_find_node_in(const RrGraph *gp, int64_t key)
{
    int lo = 0, hi = gp->nnode - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (gp->node[mid].key == key) return mid;
        if (gp->node[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}
static int rr_find_node(int64_t key) { return rr_find_node_in(&g, key); }

static int rr_cmp_tile(const void *a, const void *b)
{
    const int *x = (const int *)a, *y = (const int *)b;
    if (x[0] != y[0]) return x[0] < y[0] ? -1 : 1;
    return x[1] < y[1] ? -1 : (x[1] > y[1] ? 1 : 0);
}

static void rr_graph_free(RrGraph *gp)
{
    free(gp->edge); free(gp->node); free(gp->inc); free(gp->pt); free(gp->cum); free(gp->seg_edge); free(gp->cs);
    free(gp->tiles);
    free(gp->turn);
    free(gp->sig);
    free(gp->ban);
    memset(gp, 0, sizeof *gp);
}

int td5_roam_route_graph_ready(void) { return g.ready; }

/* [F6-A] ribbon ends the planner graph has at node/cluster `key` (-1 = unknown key): an
 * independent count for the barrier census (td5_roam_barrier.c). */
int td5_roam_route_graph_node_degree(int64_t key)
{
    const int n = g.ready ? rr_find_node(key) : -1;
    return n < 0 ? -1 : g.node[n].ninc;
}


void td5_roam_route_graph_stats(int *nedge, int *nnode, int *nseg, double *ms, double *km)
{
    if (nedge) *nedge = g.nedge;
    if (nnode) *nnode = g.nnode;
    if (nseg)  *nseg  = g.ncs;
    if (ms)    *ms    = g.ms;
    if (km)    *km    = g.km;
}

/* ---- [G2] node connector points ON the junction patch ------------------------------------------------------
 * The A* joins two edges through the node position (rr_connector), and the traffic / AI / cops follow that
 * polyline. The position was the cluster centroid, which on a divided avenue or a concave / holed patch sits in the
 * median or on the island (170 of 2538 casco nodes off the surface, turns of up to 200 m with no road under them).
 * Here each node with a patch gets the candidate point (its own position, the patch mean, a few triangle
 * barycentres, the mean of the arm ends) whose turn paths (arm end -> point -> arm end, every pair) have the
 * least length off the patch triangles of that node. A node that already scores 0 is not touched.
 * A node with NO record (the cluster is owned by a tile outside the region) whose arm ends are all far from the
 * key cell takes the mean of its arm ends instead of a point up to 100 m from the road. */
#define RR_FX_TOL      215.0        /* 0.5 m: arm ends lie on the patch boundary */
#define RR_FX_STEP     1290.0       /* 3 m samples */
#define RR_FX_CAND     12

static int rr_cmp_patch(const void *a, const void *b)
{
    const RrPatch *x = (const RrPatch *)a, *y = (const RrPatch *)b;
    return x->key < y->key ? -1 : (x->key > y->key ? 1 : 0);
}

static int rr_fx_in(const RrPatchTri *T, int nt, double x, double z)
{
    int i;
    for (i = 0; i < nt; i++) {
        const int32_t *p = T[i].p;
        if (x < (double)(p[0] < p[2] ? (p[0] < p[4] ? p[0] : p[4]) : (p[2] < p[4] ? p[2] : p[4])) - RR_FX_TOL ||
            x > (double)(p[0] > p[2] ? (p[0] > p[4] ? p[0] : p[4]) : (p[2] > p[4] ? p[2] : p[4])) + RR_FX_TOL ||
            z < (double)(p[1] < p[3] ? (p[1] < p[5] ? p[1] : p[5]) : (p[3] < p[5] ? p[3] : p[5])) - RR_FX_TOL ||
            z > (double)(p[1] > p[3] ? (p[1] > p[5] ? p[1] : p[5]) : (p[3] > p[5] ? p[3] : p[5])) + RR_FX_TOL)
            continue;
        const double area2 = ((double)p[2] - p[0]) * ((double)p[5] - p[1]) - ((double)p[3] - p[1]) * ((double)p[4] - p[0]);
        int j, in = 1;
        if (area2 == 0.0) continue;
        for (j = 0; j < 3; j++) {
            const double ax = p[2 * j], az = p[2 * j + 1], bx = p[2 * ((j + 1) % 3)], bz = p[2 * ((j + 1) % 3) + 1];
            const double l = hypot(bx - ax, bz - az);
            const double e = (area2 > 0.0 ? 1.0 : -1.0) * ((bx - ax) * (z - az) - (bz - az) * (x - ax)) / (l > 0.0 ? l : 1.0);
            if (e < -RR_FX_TOL) { in = 0; break; }
        }
        if (in) return 1;
    }
    return 0;
}

/* length (units) of the segment a -> b that lies outside the patch */
static double rr_fx_off(const RrPatchTri *T, int nt, double ax, double az, double bx, double bz)
{
    const double len = hypot(bx - ax, bz - az);
    const int n = (int)(len / RR_FX_STEP) + 1;
    double off = 0.0;
    int i;
    for (i = 0; i <= n; i++) {
        const double t = (double)i / n;
        if (!rr_fx_in(T, nt, ax + t * (bx - ax), az + t * (bz - az))) off += len / n;
    }
    return off;
}

/* a car can arrive through arm `inc` (edge * 2 + end) / leave through it: one-way respected */
static int rr_fx_in_ok(const RrGraph *gp, int inc)
{
    const int8_t ow = gp->edge[inc >> 1].oneway;
    const int d = (inc & 1) ? 0 : 1;           /* arriving at end 1 = travelling node0 -> node1 */
    return ow == 0 || (ow > 0 ? d == 0 : d == 1);
}
static int rr_fx_out_ok(const RrGraph *gp, int inc)
{
    const int8_t ow = gp->edge[inc >> 1].oneway;
    const int d = (inc & 1) ? 1 : 0;
    return ow == 0 || (ow > 0 ? d == 0 : d == 1);
}
/* a turn between the two arms exists in at least one direction (the A* never U-turns on one edge) */
static int rr_fx_legal(const RrGraph *gp, int ia, int ib)
{
    if ((ia >> 1) == (ib >> 1)) return 0;
    return (rr_fx_in_ok(gp, ia) && rr_fx_out_ok(gp, ib)) || (rr_fx_in_ok(gp, ib) && rr_fx_out_ok(gp, ia));
}

static double rr_fx_score(const RrGraph *gp, const RrPatchTri *T, int nt, const RrNode *nd, double cx, double cz)
{
    double score = 0.0;
    int a, b;
    for (a = 0; a < nd->ninc; a++) {
        const int ia = gp->inc[nd->first + a];
        const RrEdge *ea = &gp->edge[ia >> 1];
        const int pa = (ia & 1) ? ea->pt0 + ea->npt - 1 : ea->pt0;
        const double ax = gp->pt[2 * pa], az = gp->pt[2 * pa + 1];
        for (b = a + 1; b < nd->ninc; b++) {
            const int ib = gp->inc[nd->first + b];
            const RrEdge *eb = &gp->edge[ib >> 1];
            const int pb = (ib & 1) ? eb->pt0 + eb->npt - 1 : eb->pt0;
            const double bx = gp->pt[2 * pb], bz = gp->pt[2 * pb + 1];
            if (!rr_fx_legal(gp, ia, ib)) continue;
            if ((cx - ax) * (cx - ax) + (cz - az) * (cz - az) > (3.0 * RR_UPM) * (3.0 * RR_UPM) ||
                (cx - bx) * (cx - bx) + (cz - bz) * (cz - bz) > (3.0 * RR_UPM) * (3.0 * RR_UPM))
                score += rr_fx_off(T, nt, ax, az, cx, cz) + rr_fx_off(T, nt, cx, cz, bx, bz);
            else
                score += rr_fx_off(T, nt, ax, az, bx, bz);
        }
    }
    return score;
}

static void rr_fix_centres(RrGraph *gp, RrPatch *pa, int npa, const RrPatchTri *pt, int *moved, int *no_rec, int *pair_fix)
{
    int n;
    *moved = 0; *no_rec = 0; *pair_fix = 0;
    if (npa > 1) qsort(pa, (size_t)npa, sizeof *pa, rr_cmp_patch);
    for (n = 0; n < gp->nnode; n++) {
        RrNode *nd = &gp->node[n];
        double mx = 0.0, mz = 0.0, near_end = 1e300;
        int k;
        if (nd->ninc < 2) continue;
        for (k = 0; k < nd->ninc; k++) {
            const int in = gp->inc[nd->first + k];
            const RrEdge *ed = &gp->edge[in >> 1];
            const int p = (in & 1) ? ed->pt0 + ed->npt - 1 : ed->pt0;
            const double ex = gp->pt[2 * p], ez = gp->pt[2 * p + 1];
            const double d = hypot(ex - nd->cx, ez - nd->cz);
            mx += ex; mz += ez;
            if (d < near_end) near_end = d;
        }
        mx /= nd->ninc; mz /= nd->ninc;
        if (!nd->cent) {
            if (near_end > 25.0 * RR_UPM) { nd->cx = mx; nd->cz = mz; (*no_rec)++; }
            continue;
        }
        {
            const RrPatch *hit = NULL;
            const RrPatchTri *T;
            int nt, lo = 0, hi = npa - 1;
            double best, cur, bx = nd->cx, bz = nd->cz;
            double cx[RR_FX_CAND + 3], cz[RR_FX_CAND + 3];
            char used[512];
            int nc = 0, i, ti, want, w;
            while (lo <= hi) {
                const int mid = (lo + hi) / 2;
                if (pa[mid].key == nd->key) { hit = &pa[mid]; break; }
                if (pa[mid].key < nd->key) lo = mid + 1; else hi = mid - 1;
            }
            if (!hit || hit->n <= 0) continue;
            T = pt + hit->first; nt = hit->n;
            cur = rr_fx_score(gp, T, nt, nd, nd->cx, nd->cz);
            if (cur <= 0.0) continue;
            best = cur;
            /* candidates: the mean of the arm ends, the mean of the triangle barycentres, then the triangle barycentres
             * nearest the current point (selection by distance, ties by index) */
            cx[nc] = mx; cz[nc] = mz; nc++;
            {
                double sx = 0.0, sz = 0.0;
                for (ti = 0; ti < nt; ti++) { sx += (T[ti].p[0] + T[ti].p[2] + T[ti].p[4]) / 3.0; sz += (T[ti].p[1] + T[ti].p[3] + T[ti].p[5]) / 3.0; }
                cx[nc] = sx / nt; cz[nc] = sz / nt; nc++;
            }
            want = nt < RR_FX_CAND ? nt : RR_FX_CAND;
            if (nt > (int)sizeof used) want = 0;
            memset(used, 0, sizeof used);
            for (w = 0; w < want; w++) {
                double bd = 1e300;
                int bi = -1;
                for (ti = 0; ti < nt; ti++) {
                    const double tx = (T[ti].p[0] + T[ti].p[2] + T[ti].p[4]) / 3.0, tz = (T[ti].p[1] + T[ti].p[3] + T[ti].p[5]) / 3.0;
                    const double d = (tx - nd->cx) * (tx - nd->cx) + (tz - nd->cz) * (tz - nd->cz);
                    if (!used[ti] && d < bd) { bd = d; bi = ti; }
                }
                if (bi < 0) break;
                used[bi] = 1;
                cx[nc] = (T[bi].p[0] + T[bi].p[2] + T[bi].p[4]) / 3.0; cz[nc] = (T[bi].p[1] + T[bi].p[3] + T[bi].p[5]) / 3.0; nc++;
            }
            for (i = 0; i < nc; i++) {
                const double s = rr_fx_score(gp, T, nt, nd, cx[i], cz[i]);
                if (s < best - 1e-9) { best = s; bx = cx[i]; bz = cz[i]; }
            }
            if (best < cur) { nd->cx = bx; nd->cz = bz; (*moved)++; }
            /* arms no single point serves (a concave patch, 5-8 arms): a connector of their own */
            {
                int a, b;
                for (a = 0; a < nd->ninc; a++) {
                    const int ia = gp->inc[nd->first + a];
                    const RrEdge *ea = &gp->edge[ia >> 1];
                    const int pa_ = (ia & 1) ? ea->pt0 + ea->npt - 1 : ea->pt0;
                    const double ax = gp->pt[2 * pa_], az = gp->pt[2 * pa_ + 1];
                    for (b = a + 1; b < nd->ninc; b++) {
                        const int ib = gp->inc[nd->first + b];
                        const RrEdge *eb = &gp->edge[ib >> 1];
                        const int pb_ = (ib & 1) ? eb->pt0 + eb->npt - 1 : eb->pt0;
                        const double bx2 = gp->pt[2 * pb_], bz2 = gp->pt[2 * pb_ + 1];
                        const int far_c = (nd->cx - ax) * (nd->cx - ax) + (nd->cz - az) * (nd->cz - az) > (3.0 * RR_UPM) * (3.0 * RR_UPM) ||
                                          (nd->cx - bx2) * (nd->cx - bx2) + (nd->cz - bz2) * (nd->cz - bz2) > (3.0 * RR_UPM) * (3.0 * RR_UPM);
                        const double off0 = far_c ? rr_fx_off(T, nt, ax, az, nd->cx, nd->cz) + rr_fx_off(T, nt, nd->cx, nd->cz, bx2, bz2)
                                                  : rr_fx_off(T, nt, ax, az, bx2, bz2);
                        int8_t mode = 0;
                        double vx = 0.0, vz = 0.0, vx2 = 0.0, vz2 = 0.0, bo = off0;
                        if (off0 <= 0.0 || !rr_fx_legal(gp, ia, ib)) continue;
                        {
                            const double d = rr_fx_off(T, nt, ax, az, bx2, bz2);
                            if (d < bo - 1e-9) { bo = d; mode = 1; }
                        }
                        for (i = 0; i < nc; i++) {
                            const double o = rr_fx_off(T, nt, ax, az, cx[i], cz[i]) + rr_fx_off(T, nt, cx[i], cz[i], bx2, bz2);
                            if (o < bo - 1e-9) { bo = o; mode = 2; vx = cx[i]; vz = cz[i]; }
                        }
                        if (bo > 0.0) {
                            /* still off the patch: two via points (a concave patch, an island between the arms): the cheapest
                             * a -> ci -> cj -> b over the candidates (segment costs once each) */
                            double ca[RR_FX_CAND + 3], cb[RR_FX_CAND + 3];
                            int j;
                            for (i = 0; i < nc; i++) { ca[i] = rr_fx_off(T, nt, ax, az, cx[i], cz[i]); cb[i] = rr_fx_off(T, nt, cx[i], cz[i], bx2, bz2); }
                            for (i = 0; i < nc; i++) {
                                if (ca[i] >= bo) continue;
                                for (j = 0; j < nc; j++) {
                                    double o;
                                    if (j == i || cb[j] + ca[i] >= bo) continue;
                                    o = ca[i] + rr_fx_off(T, nt, cx[i], cz[i], cx[j], cz[j]) + cb[j];
                                    if (o < bo - 1e-9) { bo = o; mode = 3; vx = cx[i]; vz = cz[i]; vx2 = cx[j]; vz2 = cz[j]; }
                                }
                            }
                        }
                        if (mode == 0) continue;
                        if (!nd->turn0) {
                            RrTurn *nt2 = (RrTurn *)realloc(gp->turn, (size_t)(gp->nturn + nd->ninc * nd->ninc) * sizeof *nt2);

                            if (!nt2) break;
                            gp->turn = nt2;
                            nd->turn0 = gp->nturn + 1;
                            memset(&gp->turn[gp->nturn], 0, (size_t)(nd->ninc * nd->ninc) * sizeof *gp->turn);
                            gp->nturn += nd->ninc * nd->ninc;
                        }
                        {
                            RrTurn *fw = &gp->turn[nd->turn0 - 1 + a * nd->ninc + b], *bw = &gp->turn[nd->turn0 - 1 + b * nd->ninc + a];
                            fw->mode = bw->mode = mode;
                            fw->x = vx; fw->z = vz; fw->x2 = vx2; fw->z2 = vz2;
                            bw->x = mode == 3 ? vx2 : vx; bw->z = mode == 3 ? vz2 : vz;      /* the way back visits them in reverse */
                            bw->x2 = vx; bw->z2 = vz;
                        }
                        (*pair_fix)++;
                    }
                }
            }
        }
    }
}

/* ============================================================ [roam LG] road rules == */

#define RR_RESTR_R_M     60.0         /* a via node this close to a graph node (a cluster centre can sit off it) */
#define RR_RESTR_TAN_M   10.0         /* an arm's direction: from its end point to the point this far along */

static int rr_in_set(int64_t id, const int64_t *set, int n)
{
    int i;
    for (i = 0; i < n; i++) if (set[i] == id) return 1;
    return 0;
}
static int64_t rr_inc_way(const RrGraph *gp, int inc) { return (int64_t)(gp->edge[inc >> 1].key >> 16); }

/* unit direction AWAY from the node along edge e from its end k (0 = node[0] side) */
static void rr_end_dir(const RrGraph *gp, int e, int k, double *dx, double *dz)
{
    const RrEdge *ed = &gp->edge[e];
    const int32_t *P = gp->pt + 2 * ed->pt0;
    const double *C = gp->cum + ed->pt0;
    const double want = RR_RESTR_TAN_M * RR_UPM;
    int a = k == 0 ? 0 : ed->npt - 1, b = a;
    double L;
    if (k == 0) { while (b + 1 < ed->npt && C[b] - C[a] < want) b++; }
    else        { while (b > 0 && C[a] - C[b] < want) b--; }
    *dx = (double)P[2 * b] - P[2 * a];
    *dz = (double)P[2 * b + 1] - P[2 * a + 1];
    L = sqrt(*dx * *dx + *dz * *dz);
    if (L > 0.0) { *dx /= L; *dz /= L; } else { *dx = 1.0; *dz = 0.0; }
}

/* the turn from arm `in` into arm `out` at a node (inc values) as TD5_RESTR_NO_LEFT / _RIGHT / _STRAIGHT / _U, in the
 * sign convention of td5_roam_traffic.c rt_plan_next (cross > 0 = a right turn, game frame, td5_geo_frame.h) */
static int rr_turn_class(const RrGraph *gp, int in, int out)
{
    double ix, iz, ox, oz, cr, dt, ang;
    rr_end_dir(gp, in >> 1, in & 1, &ix, &iz);
    ix = -ix; iz = -iz;                                  /* travelling INTO the node */
    rr_end_dir(gp, out >> 1, out & 1, &ox, &oz);
    cr = ix * oz - iz * ox;
    dt = ix * ox + iz * oz;
    ang = atan2(cr, dt);
    if (fabs(ang) <= 0.785) return TD5_RESTR_NO_STRAIGHT;
    if (fabs(ang) >= 2.62) return TD5_RESTR_NO_U;
    return ang > 0.0 ? TD5_RESTR_NO_RIGHT : TD5_RESTR_NO_LEFT;
}
static int rr_kind_turn(int kind)       /* the turn class a kind names, 0 = any (no_entry / no_exit) */
{
    switch (kind) {
    case TD5_RESTR_NO_LEFT:     case TD5_RESTR_ONLY_LEFT:     return TD5_RESTR_NO_LEFT;
    case TD5_RESTR_NO_RIGHT:    case TD5_RESTR_ONLY_RIGHT:    return TD5_RESTR_NO_RIGHT;
    case TD5_RESTR_NO_STRAIGHT: case TD5_RESTR_ONLY_STRAIGHT: return TD5_RESTR_NO_STRAIGHT;
    case TD5_RESTR_NO_U:        case TD5_RESTR_ONLY_U:        return TD5_RESTR_NO_U;
    default: return 0;
    }
}
/* inc arriving at its node legally / leaving it legally (one-way) */
static int rr_inc_arrive_ok(const RrGraph *gp, int inc)
{
    const int8_t ow = gp->edge[inc >> 1].oneway;
    return ow == 0 || (ow > 0 ? (inc & 1) == 1 : (inc & 1) == 0);
}
static int rr_inc_leave_ok(const RrGraph *gp, int inc)
{
    const int8_t ow = gp->edge[inc >> 1].oneway;
    return ow == 0 || (ow > 0 ? (inc & 1) == 0 : (inc & 1) == 1);
}

static int rr_cmp_ban(const void *a, const void *b)
{
    const RrBan *x = (const RrBan *)a, *y = (const RrBan *)b;
    if (x->node != y->node) return x->node < y->node ? -1 : 1;
    if (x->in != y->in) return x->in < y->in ? -1 : 1;
    return x->out < y->out ? -1 : (x->out > y->out ? 1 : 0);
}

#define RR_PAIRS_MAX 64
#define RR_ARM_COS   0.819          /* an arm matches a way's direction within 35 deg */

/* arm `inc` of a node against a restriction's way set: 2 = the arm's edge key IS one of the ways (exact), 1 = its
 * direction away from the node is within 35 deg of one of the ways' directions away from the via, 0 = no */
static int rr_arm_match(const RrGraph *gp, int inc, const int64_t *ids, const TD5_RoamRestrDir *dirs, int n)
{
    double ax, az;
    int i, j;
    if (rr_in_set(rr_inc_way(gp, inc), ids, n)) return 2;
    rr_end_dir(gp, inc >> 1, inc & 1, &ax, &az);
    for (i = 0; i < n; i++)
        for (j = 0; j < dirs[i].n; j++)
            if (ax * dirs[i].dx[j] + az * dirs[i].dz[j] >= RR_ARM_COS) return 1;
    return 0;
}

/* the from arms (arriving legally) and to arms (leaving legally) of node n; returns the weaker of the two best match
 * strengths (0 = one side has none). in[] / out[] keep only the arms of the best strength on each side. */
static int rr_node_arms(const RrGraph *gp, int n, const TD5_RoamRestr *q, int *in, int *nin, int *out, int *nout)
{
    const RrNode *nd = &gp->node[n];
    int a, bf = 0, bt = 0;
    *nin = *nout = 0;
    for (a = 0; a < nd->ninc; a++) {
        const int inc = gp->inc[nd->first + a];
        const int mf = rr_inc_arrive_ok(gp, inc) ? rr_arm_match(gp, inc, q->from, q->from_dir, q->nfrom) : 0;
        const int mt = rr_inc_leave_ok(gp, inc) ? rr_arm_match(gp, inc, q->to, q->to_dir, q->nto) : 0;
        if (mf > bf) { bf = mf; *nin = 0; }
        if (mf && mf == bf && *nin < 16) in[(*nin)++] = inc;
        if (mt > bt) { bt = mt; *nout = 0; }
        if (mt && mt == bt && *nout < 16) out[(*nout)++] = inc;
    }
    return bf < bt ? bf : bt;
}

typedef struct { double x; int n; } RrNodeX;
static int rr_cmp_nodex(const void *a, const void *b)
{
    const RrNodeX *p = (const RrNodeX *)a, *q = (const RrNodeX *)b;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    return p->n - q->n;
}

/* Match every restriction to the graph and fill gp->ban (sorted, unique) + gp->rc. A restriction is matched at the
 * graph node nearest its via (node, or the via way end points), within RR_RESTR_R_M, that has an arm of a FROM way
 * arriving and an arm of a TO way leaving. An arm is a way's when its edge key is that way's id, or (the graph's edges
 * are ribbon chains keyed by their first way: one OSM way per block joins through) when its direction away from the
 * node is within 35 deg of the way's own direction away from the via. A junction cluster is one node, so a via way
 * inside one junction (a divided avenue's median link) collapses onto it. A via way that is a street between two
 * nodes is counted and NOT enforced (the A* turn state is one node deep). Several pairs keep the ones whose turn
 * matches the kind (a from way that runs THROUGH the via: left from one side is right from the other). */
static void rr_restrict_build(RrGraph *gp, const char *place)
{
    const uint32_t t0 = td5_plat_time_ms();
    const TD5_RoamRestr *R;
    TD5_RoamRestrLoad ld;
    RrVec bans = { NULL, 0, 0, sizeof(RrBan) };
    int nr = 0, i, dbg = 0;
    RrNodeX *byx = NULL;
    const double r_units = RR_RESTR_R_M * RR_UPM;
    memset(&gp->rc, 0, sizeof gp->rc);
    if (td5_env_int("TD5RE_ROAM_TURN_RESTRICT", 1, 0, 1) == 0) return;
#ifndef TD5RE_RELEASE
    dbg = td5_env_int("TD5RE_ROAM_RULES_LOG", 0, 0, 1);    /* DEV: why restrictions did not match */
#endif
    R = td5_roam_rules_restrictions(place, &nr, &ld);
    gp->rc.loaded = nr;
    if (nr == 0 || gp->nnode == 0) return;
    byx = (RrNodeX *)malloc((size_t)gp->nnode * sizeof(RrNodeX));
    if (!byx) return;
    for (i = 0; i < gp->nnode; i++) { byx[i].x = gp->node[i].x; byx[i].n = i; }
    qsort(byx, (size_t)gp->nnode, sizeof(RrNodeX), rr_cmp_nodex);
    for (i = 0; i < nr; i++) {
        const TD5_RoamRestr *q = &R[i];
        double qx[TD5_RESTR_VIAPTS], qz[TD5_RESTR_VIAPTS], minx = 1e300, maxx = -1e300, best_d = 1e300;
        int nq = 0, lo, hi, k, best = -1, best_m = 0, n_near = 0;
        int pin[RR_PAIRS_MAX], pout[RR_PAIRS_MAX], ok[RR_PAIRS_MAX], np = 0, nok = 0, want, j;
        int in[16], nin = 0, out[16], nout = 0;
        if (q->via_node) { qx[0] = q->vx; qz[0] = q->vz; nq = 1; }
        else for (k = 0; k < q->nvpt; k++) { qx[nq] = q->vpx[k]; qz[nq] = q->vpz[k]; nq++; }
        for (k = 0; k < nq; k++) { if (qx[k] < minx) minx = qx[k]; if (qx[k] > maxx) maxx = qx[k]; }
        lo = 0; hi = gp->nnode;
        while (lo < hi) { const int mid = (lo + hi) / 2; if (byx[mid].x < minx - r_units) lo = mid + 1; else hi = mid; }
        for (; lo < gp->nnode && byx[lo].x <= maxx + r_units; lo++) {
            const int n = byx[lo].n;
            double d = 1e300;
            int m, ti[16], tn, to2[16], tn2;
            for (k = 0; k < nq; k++) { const double dd = hypot(gp->node[n].x - qx[k], gp->node[n].z - qz[k]); if (dd < d) d = dd; }
            if (d > r_units) continue;
            n_near++;
            m = rr_node_arms(gp, n, q, ti, &tn, to2, &tn2);
            if (m == 0) continue;
            /* the strongest match first (both sides by id), then the nearest */
            if (m > best_m || (m == best_m && (d < best_d || (d == best_d && n < best)))) {
                best_m = m; best_d = d; best = n;
                nin = tn; nout = tn2;
                memcpy(in, ti, sizeof(int) * (size_t)tn); memcpy(out, to2, sizeof(int) * (size_t)tn2);
            }
        }
        if (best < 0) {
            if (!n_near) gp->rc.outside++;
            else if (q->nvia_way > 0) gp->rc.via_way_chain++;
            else gp->rc.no_node++;
#ifndef TD5RE_RELEASE
            if (dbg && gp->rc.outside + gp->rc.no_node + gp->rc.via_way_chain <= 24)
                TD5_LOG_I(LOG_TAG, "ROUTE_RESTRICT dbg: %lld %s unmatched (%s): from %lld to %lld, %d nodes within %.0f m",
                          (long long)q->id, td5_roam_rules_kind_name(q->kind), !n_near ? "no node near" :
                          (q->nvia_way > 0 ? "via-way chain" : "no node with both arms"), (long long)q->from[0],
                          (long long)q->to[0], n_near, RR_RESTR_R_M);
#endif
            continue;
        }
        gp->rc.matched++;
        if (best_m == 2) gp->rc.matched_by_id++;
        if (!q->via_node) gp->rc.matched_via_way++;
        for (k = 0; k < nin; k++)
            for (j = 0; j < nout && np < RR_PAIRS_MAX; j++) {
                if ((out[j] >> 1) == (in[k] >> 1) && !(q->kind == TD5_RESTR_NO_U || q->kind == TD5_RESTR_ONLY_U)) continue;
                pin[np] = in[k]; pout[np] = out[j]; np++;
            }
        if (np == 0) { gp->rc.no_pair++; continue; }
        want = rr_kind_turn(q->kind);
        for (j = 0; j < np; j++) { ok[j] = !want || rr_turn_class(gp, pin[j], pout[j]) == want; nok += ok[j]; }
        if (np == 1) {
            if (want) { if (ok[0]) gp->rc.geom_agree++; else gp->rc.geom_differ++; }
#ifndef TD5RE_RELEASE
            if (dbg && want && !ok[0])
                TD5_LOG_I(LOG_TAG, "ROUTE_RESTRICT dbg: %lld %s differs: the one pair turns %s (match %s) at node (%.0f,%.0f), "
                          "%.0f m from the via", (long long)q->id, td5_roam_rules_kind_name(q->kind),
                          td5_roam_rules_kind_name(rr_turn_class(gp, pin[0], pout[0])), best_m == 2 ? "id" : "direction",
                          gp->node[best].x, gp->node[best].z, best_d / RR_UPM);
#endif
            /* [roam LG] a pair that turns differently from the kind is enforced only when both ways matched by
             * edge key: a direction match there may be the wrong arm (a no_left that computes as straight on
             * would ban legal straight-on driving) */
            if (want && !ok[0] && best_m != 2) { gp->rc.geom_skipped++; continue; }
            ok[0] = 1;
        }
        else if (nok > 0 && nok < np) gp->rc.filtered++;
        else if (nok == 0) {
            if (best_m != 2) { gp->rc.geom_skipped++; continue; }
            for (j = 0; j < np; j++) ok[j] = 1;
        }
        for (j = 0; j < np; j++) {
            const RrNode *nd = &gp->node[best];
            int b;
            if (!ok[j]) continue;
            if (!q->only) {
                RrBan *bn = (RrBan *)rr_vec_add(&bans);
                if (!bn) break;
                bn->node = best; bn->in = pin[j]; bn->out = pout[j];
                continue;
            }
            /* only_*: from this arm every OTHER way out is banned */
            for (b = 0; b < nd->ninc; b++) {
                const int o = gp->inc[nd->first + b];
                RrBan *bn;
                int t, is_to = 0;
                for (t = 0; t < nout; t++) if (out[t] == o) is_to = 1;
                if (is_to || !rr_inc_leave_ok(gp, o) || (o >> 1) == (pin[j] >> 1)) continue;
                bn = (RrBan *)rr_vec_add(&bans);
                if (!bn) break;
                bn->node = best; bn->in = pin[j]; bn->out = o;
            }
        }
    }
    free(byx);
    if (bans.n > 0) {
        RrBan *B = (RrBan *)bans.p;
        int u = 0;
        qsort(B, (size_t)bans.n, sizeof(RrBan), rr_cmp_ban);
        for (i = 0; i < bans.n; i++)
            if (u == 0 || rr_cmp_ban(&B[i], &B[u - 1]) != 0) B[u++] = B[i];
        gp->ban = B; gp->nban = u;
        for (i = 0; i < u; i++) gp->node[B[i].node].ban = 1;
    }
    gp->rc.bans = gp->nban;
    gp->rc.ms = (double)(td5_plat_time_ms() - t0);
    TD5_LOG_I(LOG_TAG, "ROUTE_RESTRICT: %d restrictions for cars, matched %d (%d with both ways by id, %d via a way inside one "
              "junction), no graph node within %.0f m %d, no node with both arms %d, via-way chain not enforced %d, no drivable "
              "pair %d | banned turns %d | one-pair geometry agrees %d differs %d (skipped: geometry disagrees, not matched by id %d), "
              "several pairs filtered by the turn %d | %.0f ms",
              gp->rc.loaded, gp->rc.matched, gp->rc.matched_by_id, gp->rc.matched_via_way, RR_RESTR_R_M, gp->rc.outside,
              gp->rc.no_node, gp->rc.via_way_chain, gp->rc.no_pair, gp->rc.bans, gp->rc.geom_agree, gp->rc.geom_differ,
              gp->rc.geom_skipped, gp->rc.filtered, gp->rc.ms);
}

static int rr_banned_in(const RrGraph *gp, int node, int in, int out)
{
    int lo = 0, hi = gp->nban - 1;
    RrBan key;
    if (node < 0 || node >= gp->nnode || !gp->node[node].ban) return 0;
    key.node = node; key.in = in; key.out = out;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const int c = rr_cmp_ban(&gp->ban[mid], &key);
        if (c == 0) return 1;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

/* per-edge A* weight: time at the street's limit (40 km/h = 1.0 per unit) */
/* [roam QD] OSM's junction=roundabout implies oneway=yes, and 219 of La Plata's 288 roundabout ways carry no oneway tag,
 * so their graph edges read two-way. Every roundabout way of the place runs counter-clockwise about its ring
 * (_archive/roam/QD/rb_ccw_check.py: 288 of 288, the right-hand-traffic rule), so the implied direction of a piece is the
 * one that sweeps counter-clockwise (real map) about the centroid of its ring: the roundabout edges joined through their
 * nodes. In the game frame (x = -east) counter-clockwise is a NEGATIVE sweep. Only the traffic's edge view reads it
 * (oneway_rb); the route planner and the cops keep the tagged one-way. A piece whose sweep is ~0 keeps 0. */
static void rr_roundabout_dirs(RrGraph *gp)
{
    int *par, e, n = gp->nnode, set = 0, flat = 0, comps = 0;
    double *sx, *sz, *sl;
    if (n <= 0) return;
    par = (int *)malloc((size_t)n * sizeof(int));
    sx = (double *)calloc((size_t)n * 3, sizeof(double));
    if (!par || !sx) { free(par); free(sx); return; }
    sz = sx + n; sl = sz + n;
    for (e = 0; e < n; e++) par[e] = e;
#define RR_FIND(v) do { while (par[v] != v) { par[v] = par[par[v]]; v = par[v]; } } while (0)
    for (e = 0; e < gp->nedge; e++) {
        const RrEdge *ed = &gp->edge[e];
        int a = ed->node[0], b = ed->node[1];
        if (!(ed->flags & ROAM_EF_ROUNDABOUT) || a < 0 || b < 0) continue;
        RR_FIND(a); RR_FIND(b);
        if (a != b) par[a] = b;
    }
    for (e = 0; e < gp->nedge; e++) {
        const RrEdge *ed = &gp->edge[e];
        int r = ed->node[0], q;
        if (!(ed->flags & ROAM_EF_ROUNDABOUT) || r < 0) continue;
        RR_FIND(r);
        if (sl[r] == 0.0) comps++;
        for (q = 0; q + 1 < ed->npt; q++) {
            const int32_t *P = gp->pt + 2 * (ed->pt0 + q);
            const double l = hypot((double)P[2] - P[0], (double)P[3] - P[1]);
            sx[r] += 0.5 * ((double)P[0] + P[2]) * l; sz[r] += 0.5 * ((double)P[1] + P[3]) * l; sl[r] += l;
        }
    }
    for (e = 0; e < gp->nedge; e++) {
        RrEdge *ed = &gp->edge[e];
        int r = ed->node[0], q;
        double cx, cz, sw = 0.0;
        ed->rb_dir = 0;
        if (!(ed->flags & ROAM_EF_ROUNDABOUT) || ed->oneway || r < 0) continue;
        RR_FIND(r);
        if (sl[r] <= 0.0) continue;
        cx = sx[r] / sl[r]; cz = sz[r] / sl[r];
        for (q = 0; q + 1 < ed->npt; q++) {
            const int32_t *P = gp->pt + 2 * (ed->pt0 + q);
            const double mx = 0.5 * ((double)P[0] + P[2]) - cx, mz = 0.5 * ((double)P[1] + P[3]) - cz;
            sw += mx * ((double)P[3] - P[1]) - mz * ((double)P[2] - P[0]);
        }
        if (fabs(sw) < 1.0 * RR_UPM * RR_UPM) { flat++; continue; }
        ed->rb_dir = sw < 0.0 ? 1 : -1;
        set++;
    }
#undef RR_FIND
    free(par); free(sx);
    TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: [roam QD] roundabout rings %d, untagged pieces given the counter-clockwise one-way %d, "
              "no sweep (kept two-way) %d", comps, set, flat);
}

static void rr_edge_weights(RrGraph *gp)
{
    const int time_cost = td5_env_int("TD5RE_ROAM_ROUTE_TIME", 1, 0, 1);
    const int use_tag = td5_env_int("TD5RE_ROAM_MAXSPEED", 1, 0, 1);
    int e, tagged = 0;
    for (e = 0; e < gp->nedge; e++) {
        RrEdge *ed = &gp->edge[e];
        const int lim = td5_roam_limit_kmh(ed->klass, use_tag ? ed->maxspeed : 0);
        if (ed->maxspeed) tagged++;
        ed->w = time_cost ? 40.0 / (double)(lim > 5 ? lim : 5) : 1.0;
    }
    gp->time_cost = time_cost;
    TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: edge costs %s, %d of %d edges carry a posted limit%s",
              time_cost ? "TIME (length / limit)" : "DISTANCE", tagged, gp->nedge,
              use_tag ? "" : " (ignored: TD5RE_ROAM_MAXSPEED=0)");
}

static int rr_build_into(RrGraph *gp, const char *place, int (*tiles)[2], int ntiles)
{
    RrVec runs = { NULL, 0, 0, sizeof(RrRun) };
    RrVec pts  = { NULL, 0, 0, sizeof(int32_t) };
    RrVec cents = { NULL, 0, 0, sizeof(RrCent) };
    RrVec sigs  = { NULL, 0, 0, sizeof(RrSig) };    /* [F8] */
    RrVec patches = { NULL, 0, 0, sizeof(RrPatch) };       /* [G2] */
    RrVec ptris   = { NULL, 0, 0, sizeof(RrPatchTri) };    /* [G2] */
    int i, e;
    const uint32_t t0 = td5_plat_time_ms();
    int64_t *keys = NULL;
    int nkeys = 0;
    uint32_t t_read = 0, t_merge = 0, t_nodes = 0;
    int gap_dropped = 0;

    if (!place || !place[0]) return 0;
    rr_graph_free(gp);
    if (ntiles <= 0) {
        TD5_LOG_W(LOG_TAG, "ROUTE_GRAPH: no ROAMTILE files for '%s' in the region", place);
        return 0;
    }
    for (i = 0; i < ntiles; i++) {
        char path[512], err[128];
        RoamTile t;
        uint32_t k;
        td5_roam_tile_path(path, sizeof path, NULL, place, tiles[i][0], tiles[i][1]);
        memset(&t, 0, sizeof t);
        if (!td5_roam_tile_read(path, &t, 0, err, sizeof err)) {
            TD5_LOG_W(LOG_TAG, "ROUTE_GRAPH: tile %d,%d unreadable (%s)", tiles[i][0], tiles[i][1], err);
            continue;
        }
        for (k = 0; k < t.nedge; k++) {
            const RoamEdgeRec *er = &t.edge[k];
            RrRun *r;
            uint32_t q;
            if (er->span_count == 0 || (uint32_t)er->span_first + er->span_count > t.nspan) continue;
            r = (RrRun *)rr_vec_add(&runs);
            if (!r) goto oom;
            r->key = er->key; r->row0 = er->row0; r->n = er->span_count; r->off = pts.n / 2;
            r->ek0 = er->end_key[0]; r->ek1 = er->end_key[1];
            r->oneway = (int8_t)er->oneway; r->klass = er->klass; r->lanes = er->lanes; r->flags = er->flags;
            r->maxspeed = er->maxspeed_kph;
            for (q = 0; q <= er->span_count; q++) {
                int32_t *pp;
                int vl0, vl1, vr0, vr1, L;
                const TD5_StripSpan *sp;
                double cx, cz;
                if (q < er->span_count) {
                    sp = &t.span[er->span_first + q];
                    L = sp->pad_02[1] & 0x0F; if (L < 1) L = 1;
                    td5_track_quad_vertices(sp, 0, &vl0, &vl1, &vr0, &vr1);
                    cx = 0.5 * (t.vert[vl0].x + t.vert[vl0 + L].x);
                    cz = 0.5 * (t.vert[vl0].z + t.vert[vl0 + L].z);
                } else {
                    sp = &t.span[er->span_first + q - 1];
                    L = sp->pad_02[1] & 0x0F; if (L < 1) L = 1;
                    td5_track_quad_vertices(sp, 0, &vl0, &vl1, &vr0, &vr1);
                    cx = 0.5 * (t.vert[vr0].x + t.vert[vr0 + L].x);
                    cz = 0.5 * (t.vert[vr0].z + t.vert[vr0 + L].z);
                }
                pp = (int32_t *)rr_vec_add(&pts); if (!pp) goto oom;
                *pp = t.org_x + sp->origin_x + (int32_t)floor(cx + 0.5);
                pp = (int32_t *)rr_vec_add(&pts); if (!pp) goto oom;
                *pp = t.org_z + sp->origin_z + (int32_t)floor(cz + 0.5);
            }
        }
        /* [F8] signalised clusters: the SIGN records' clusters with their ARM bearings (traffic) */
        for (k = 0; k < t.nsign; k++) {
            const int64_t sk = t.sign[k].cluster_key;
            uint32_t q, j;
            if (k > 0 && t.sign[k - 1].cluster_key == sk) continue;
            for (j = 0; j < k; j++) if (t.sign[j].cluster_key == sk) break;
            if (j < k) continue;
            for (q = 0; q < t.nnode; q++) {
                const RoamNodeRec *nr = &t.node[q];
                RrSig *sg;
                int a;
                if (nr->cluster_key != sk) continue;
                sg = (RrSig *)rr_vec_add(&sigs);
                if (!sg) goto oom;
                sg->key = sk;
                sg->narm = nr->narm > RR_SIG_ARMS ? RR_SIG_ARMS : (int)nr->narm;
                for (a = 0; a < sg->narm; a++) {
                    if ((uint32_t)nr->arm_first + (uint32_t)a >= t.narm) { sg->narm = a; break; }
                    sg->bear[a] = t.arm[nr->arm_first + (uint32_t)a].bearing12;
                    sg->ekey[a] = t.arm[nr->arm_first + (uint32_t)a].edge_key;
                }
                break;
            }
        }
        for (k = 0; k < t.nnode; k++) {
            RrCent *c = (RrCent *)rr_vec_add(&cents);
            if (!c) goto oom;
            c->key = t.node[k].cluster_key;
            c->x = (double)t.org_x + t.node[k].x;
            c->z = (double)t.org_z + t.node[k].z;
            {   /* [G2] the patch triangles of this owned cluster */
                const RoamNodeRec *nr = &t.node[k];
                RrPatch *pa = (RrPatch *)rr_vec_add(&patches);
                uint32_t q;
                if (!pa) goto oom;
                pa->key = nr->cluster_key; pa->first = ptris.n; pa->n = 0;
                for (q = 0; q < nr->tri_count && (uint32_t)nr->tri_first + q < t.ntri; q++) {
                    const RoamTri *tr = &t.tri[nr->tri_first + q];
                    RrPatchTri *pt;
                    int j, okv = 1;
                    for (j = 0; j < 3; j++) if (tr->v[j] >= t.nvert) okv = 0;
                    if (!okv) continue;
                    pt = (RrPatchTri *)rr_vec_add(&ptris);
                    if (!pt) goto oom;
                    for (j = 0; j < 3; j++) {
                        pt->p[2 * j]     = t.org_x + tr->ox + t.vert[tr->v[j]].x;
                        pt->p[2 * j + 1] = t.org_z + tr->oz + t.vert[tr->v[j]].z;
                    }
                    pa->n++;
                }
            }
        }
        td5_roam_tile_free(&t);
    }
    gp->ntiles = ntiles;
    gp->tiles = (int (*)[2])malloc((size_t)ntiles * sizeof *gp->tiles);
    if (!gp->tiles) goto oom;
    memcpy(gp->tiles, tiles, (size_t)ntiles * sizeof *gp->tiles);
    qsort(gp->tiles, (size_t)ntiles, sizeof *gp->tiles, rr_cmp_tile);
    t_read = td5_plat_time_ms() - t0;
    if (runs.n == 0) goto fail;

    /* ---- merge runs by edge key ------------------------------------------------ */
    qsort(runs.p, (size_t)runs.n, sizeof(RrRun), rr_cmp_run);
    {
        const RrRun *R = (const RrRun *)runs.p;
        const int32_t *P = (const int32_t *)pts.p;
        int nedge = 0, total_pts = 0;
        for (i = 0; i < runs.n; i++) {
            if (i == 0 || R[i].key != R[i - 1].key) nedge++;
            total_pts += R[i].n + 1;
        }
        gp->edge = (RrEdge *)calloc((size_t)nedge, sizeof(RrEdge));
        gp->pt = (int32_t *)malloc((size_t)total_pts * 2 * sizeof(int32_t));
        gp->cum = (double *)malloc((size_t)total_pts * sizeof(double));
        gp->seg_edge = (int *)malloc((size_t)total_pts * sizeof(int));
        if (!gp->edge || !gp->pt || !gp->cum || !gp->seg_edge) goto oom;
        gp->nedge = 0; gp->npt = 0;
        for (i = 0; i < runs.n;) {
            int j = i;
            RrEdge *ed = &gp->edge[gp->nedge];
            int prev_end_row = -1, gap = 0;
            ed->key = R[i].key; ed->end_key[0] = R[i].ek0; ed->end_key[1] = R[i].ek1;
            ed->oneway = R[i].oneway; ed->klass = R[i].klass; ed->lanes = R[i].lanes; ed->flags = R[i].flags;
            ed->maxspeed = R[i].maxspeed;
            ed->pt0 = gp->npt;
            while (j < runs.n && R[j].key == R[i].key) {
                int first = (prev_end_row == R[j].row0) ? 1 : 0;   /* shared row: drop the duplicate */
                if (prev_end_row >= 0 && !first) gap = 1;          /* [G2] rows missing between two runs: their tile is not in the region */
                int a;
                for (a = first; a <= R[j].n; a++) {
                    gp->pt[2 * gp->npt]     = P[2 * (R[j].off + a)];
                    gp->pt[2 * gp->npt + 1] = P[2 * (R[j].off + a) + 1];
                    gp->npt++;
                }
                prev_end_row = R[j].row0 + R[j].n;
                j++;
            }
            ed->npt = gp->npt - ed->pt0;
            /* [G2] An edge with rows missing in the middle would be joined by a straight chord across the tile that has
             * them (its ribbon is outside the region): no road under that line. It enters the graph once the tile does. */
            if (gap) { gp->npt = ed->pt0; gap_dropped++; }
            else if (ed->npt >= 2) gp->nedge++; else gp->npt = ed->pt0;   /* a one-point edge is no edge */
            i = j;
        }
    }
    if (gap_dropped > 0) TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: %d edges left out, a run of their ribbon is in a tile outside the region", gap_dropped);
    /* cumulative distance + per-point edge index + length */
    gp->km = 0.0;
    for (e = 0; e < gp->nedge; e++) {
        RrEdge *ed = &gp->edge[e];
        int a;
        gp->cum[ed->pt0] = 0.0;
        gp->seg_edge[ed->pt0] = e;
        for (a = 1; a < ed->npt; a++) {
            const double dx = (double)gp->pt[2 * (ed->pt0 + a)]     - gp->pt[2 * (ed->pt0 + a - 1)];
            const double dz = (double)gp->pt[2 * (ed->pt0 + a) + 1] - gp->pt[2 * (ed->pt0 + a - 1) + 1];
            gp->cum[ed->pt0 + a] = gp->cum[ed->pt0 + a - 1] + sqrt(dx * dx + dz * dz);
            gp->seg_edge[ed->pt0 + a] = e;
        }
        ed->plen = gp->cum[ed->pt0 + ed->npt - 1];
        gp->km += ed->plen / RR_UPM / 1000.0;
        ed->minx = ed->maxx = gp->pt[2 * ed->pt0]; ed->minz = ed->maxz = gp->pt[2 * ed->pt0 + 1];
        for (a = 1; a < ed->npt; a++) {
            const int32_t x = gp->pt[2 * (ed->pt0 + a)], z = gp->pt[2 * (ed->pt0 + a) + 1];
            if (x < ed->minx) ed->minx = x;
            if (x > ed->maxx) ed->maxx = x;
            if (z < ed->minz) ed->minz = z;
            if (z > ed->maxz) ed->maxz = z;
        }
    }

    t_merge = td5_plat_time_ms() - t0;
    /* ---- nodes ------------------------------------------------------------------ */
    keys = (int64_t *)malloc((size_t)gp->nedge * 2 * sizeof(int64_t));
    if (!keys) goto oom;
    for (e = 0; e < gp->nedge; e++) { keys[nkeys++] = gp->edge[e].end_key[0]; keys[nkeys++] = gp->edge[e].end_key[1]; }
    qsort(keys, (size_t)nkeys, sizeof(int64_t), rr_cmp_i64);
    {
        int u = 0;
        for (i = 0; i < nkeys; i++) if (i == 0 || keys[i] != keys[i - 1]) keys[u++] = keys[i];
        nkeys = u;
    }
    gp->node = (RrNode *)calloc((size_t)nkeys, sizeof(RrNode));
    if (!gp->node) goto oom;
    gp->nnode = nkeys;
    for (i = 0; i < nkeys; i++) { gp->node[i].key = keys[i]; rr_key_pos(keys[i], &gp->node[i].x, &gp->node[i].z); }
    if (cents.n > 0) {
        const RrCent *C;
        qsort(cents.p, (size_t)cents.n, sizeof(RrCent), rr_cmp_cent);
        C = (const RrCent *)cents.p;
        for (i = 0; i < cents.n; i++) {
            const int ni = rr_find_node_in(gp, C[i].key);
            if (ni >= 0) { gp->node[ni].x = C[i].x; gp->node[ni].z = C[i].z; gp->node[ni].cent = 1; }
        }
    }
    for (e = 0; e < gp->nedge; e++) {
        gp->edge[e].node[0] = rr_find_node_in(gp, gp->edge[e].end_key[0]);
        gp->edge[e].node[1] = rr_find_node_in(gp, gp->edge[e].end_key[1]);
        gp->node[gp->edge[e].node[0]].ninc++;
        gp->node[gp->edge[e].node[1]].ninc++;
    }
    {
        int off = 0;
        for (i = 0; i < gp->nnode; i++) { gp->node[i].first = off; off += gp->node[i].ninc; gp->node[i].ninc = 0; }
        gp->inc = (int *)malloc((size_t)off * sizeof(int));
        if (!gp->inc) goto oom;
        gp->ninc = off;
        for (e = 0; e < gp->nedge; e++) {
            int k;
            for (k = 0; k < 2; k++) {
                RrNode *nd = &gp->node[gp->edge[e].node[k]];
                gp->inc[nd->first + nd->ninc++] = e * 2 + k;
            }
        }
    }

    {   /* [G2] connector points on the junction patches */
        int moved = 0, no_rec = 0, pair_fix = 0;
        for (i = 0; i < gp->nnode; i++) { gp->node[i].cx = gp->node[i].x; gp->node[i].cz = gp->node[i].z; }
#ifndef TD5RE_RELEASE
        if (!td5_env_flag_off("TD5RE_ROAM_GRAPH_NOFIX"))     /* DEV: the pre-G2 graph, for the census before / after */
#endif
            rr_fix_centres(gp, (RrPatch *)patches.p, patches.n, (const RrPatchTri *)ptris.p, &moved, &no_rec, &pair_fix);
        TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: node connector points moved onto the patch %d, turn pairs with their own connector %d, "
                  "no cluster record %d", moved, pair_fix, no_rec);
    }
    t_nodes = td5_plat_time_ms() - t0;
    /* ---- snap grid: every polyline segment into the cells its bbox touches ------- */
    {
        RrVec cs = { NULL, 0, 0, sizeof(RrCellSeg) };
        for (e = 0; e < gp->nedge; e++) {
            const RrEdge *ed = &gp->edge[e];
            int a;
            for (a = 0; a + 1 < ed->npt; a++) {
                const int s = ed->pt0 + a;
                const double x0 = gp->pt[2 * s], z0 = gp->pt[2 * s + 1], x1 = gp->pt[2 * s + 2], z1 = gp->pt[2 * s + 3];
                const int cx0 = (int)floor((x0 < x1 ? x0 : x1) / RR_SNAP_CELL), cx1 = (int)floor((x0 < x1 ? x1 : x0) / RR_SNAP_CELL);
                const int cz0 = (int)floor((z0 < z1 ? z0 : z1) / RR_SNAP_CELL), cz1 = (int)floor((z0 < z1 ? z1 : z0) / RR_SNAP_CELL);
                int cx, cz;
                for (cz = cz0; cz <= cz1; cz++)
                    for (cx = cx0; cx <= cx1; cx++) {
                        RrCellSeg *c = (RrCellSeg *)rr_vec_add(&cs);
                        if (!c) { free(cs.p); goto oom; }
                        c->cell = rr_cell(cx, cz);
                        c->seg = s;
                    }
            }
        }
        qsort(cs.p, (size_t)cs.n, sizeof(RrCellSeg), rr_cmp_cs);
        gp->cs = (RrCellSeg *)cs.p; gp->ncs = cs.n;
    }

    if (sigs.n > 0) {
        RrSig *S = (RrSig *)sigs.p;
        int u = 0;
        qsort(S, (size_t)sigs.n, sizeof(RrSig), rr_cmp_sig);
        for (i = 0; i < sigs.n; i++) if (i == 0 || S[i].key != S[u - 1].key) S[u++] = S[i];
        gp->sig = S; gp->nsig = u;
        sigs.p = NULL;
    }
    rr_edge_weights(gp);              /* [roam LG] */
    rr_restrict_build(gp, place);     /* [roam LG] */
    rr_roundabout_dirs(gp);           /* [roam QD] */
    free(keys); free(runs.p); free(pts.p); free(cents.p); free(patches.p); free(ptris.p);
    snprintf(gp->place, sizeof gp->place, "%s", place);
    gp->ms = (double)(td5_plat_time_ms() - t0);
    gp->ready = 1;
    TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: place=%s tiles=%d edges=%d nodes=%d segments=%d road=%.1f km built in %.0f ms "
              "(read %u, merge %u, nodes %u, grid %u) signal clusters=%d",
              place, ntiles, gp->nedge, gp->nnode, gp->ncs, gp->km, gp->ms, (unsigned)t_read, (unsigned)(t_merge - t_read),
              (unsigned)(t_nodes - t_merge), (unsigned)((uint32_t)gp->ms - t_nodes), gp->nsig);
    return 1;

oom:
    TD5_LOG_E(LOG_TAG, "ROUTE_GRAPH: out of memory");
fail:
    free(sigs.p);
    free(keys); free(runs.p); free(pts.p); free(cents.p); free(patches.p); free(ptris.p);
    rr_graph_free(gp);
    return 0;
}

/* [F9b] the region manager (async build, swap, poll) lives after the route state below */
static int rr_region_ensure(const char *place);

int td5_roam_route_graph_ensure(const char *place)
{
    return rr_region_ensure(place);
}

int td5_roam_route_graph_query(double minx, double minz, double maxx, double maxz,
                               TD5_RouteGfxCb cb, void *user)
{
    int e, n = 0;
    if (!g.ready || !cb) return 0;
    for (e = 0; e < g.nedge; e++) {
        const RrEdge *ed = &g.edge[e];
        if ((double)ed->maxx < minx || (double)ed->minx > maxx || (double)ed->maxz < minz || (double)ed->minz > maxz)
            continue;
        cb(user, ed->klass, ed->lanes, ed->oneway, g.pt + 2 * ed->pt0, ed->npt);
        n++;
    }
    return n;
}

int td5_roam_route_graph_links(double minx, double minz, double maxx, double maxz,
                               TD5_RouteLinkCb cb, void *user)
{
    int n, k, cnt = 0;
    if (!g.ready || !cb) return 0;
    for (n = 0; n < g.nnode; n++) {
        const RrNode *nd = &g.node[n];
        if (nd->x < minx || nd->x > maxx || nd->z < minz || nd->z > maxz) continue;
        for (k = 0; k < nd->ninc; k++) {
            const int inc = g.inc[nd->first + k];
            const RrEdge *ed = &g.edge[inc >> 1];
            const int p = (inc & 1) ? ed->pt0 + ed->npt - 1 : ed->pt0;
            const double ex = g.pt[2 * p], ez = g.pt[2 * p + 1];
            const double dx = ex - nd->x, dz = ez - nd->z;
            if (dx * dx + dz * dz < (1.5 * RR_UPM) * (1.5 * RR_UPM)) continue;
            cb(user, ed->klass, nd->x, nd->z, ex, ez);
            cnt++;
        }
    }
    return cnt;
}

/* ============================================================ snap ============ */

typedef struct {
    int    edge, seg;
    double t, along;             /* units from the edge's first point */
    double x, z, d;              /* snapped point (place), distance moved (units) */
} RrSnap;

static int rr_cs_lower(int64_t cell)
{
    int lo = 0, hi = g.ncs;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (g.cs[mid].cell < cell) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static void rr_try_cell(int cx, int cz, double px, double pz, RrSnap *best)
{
    const int64_t cell = rr_cell(cx, cz);
    int i = rr_cs_lower(cell);
    for (; i < g.ncs && g.cs[i].cell == cell; i++) {
        const int s = g.cs[i].seg;
        const double ax = g.pt[2 * s], az = g.pt[2 * s + 1];
        const double bx = g.pt[2 * s + 2], bz = g.pt[2 * s + 3];
        const double dx = bx - ax, dz = bz - az;
        const double l2 = dx * dx + dz * dz;
        double t = l2 > 0.0 ? ((px - ax) * dx + (pz - az) * dz) / l2 : 0.0;
        double qx, qz, d;
        if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
        qx = ax + t * dx; qz = az + t * dz;
        d = sqrt((px - qx) * (px - qx) + (pz - qz) * (pz - qz));
        if (d < best->d || (d == best->d && s < best->seg)) {
            const int e = g.seg_edge[s];
            best->d = d; best->seg = s; best->edge = e; best->t = t;
            best->x = qx; best->z = qz;
            best->along = g.cum[s] + t * sqrt(l2);
        }
    }
}

static int rr_snap(double px, double pz, double max_m, RrSnap *out)
{
    const int cx = (int)floor(px / RR_SNAP_CELL), cz = (int)floor(pz / RR_SNAP_CELL);
    const int rmax = (int)ceil(max_m * RR_UPM / RR_SNAP_CELL) + 1;
    int r, dx, dz;
    RrSnap best;
    memset(&best, 0, sizeof best);
    best.edge = -1; best.d = 1e30;
    if (!g.ready) return 0;
    for (r = 0; r <= rmax; r++) {
        if (r >= 2 && best.edge >= 0 && best.d <= (double)(r - 1) * RR_SNAP_CELL) break;
        for (dz = -r; dz <= r; dz++)
            for (dx = -r; dx <= r; dx++) {
                if ((dx < 0 ? -dx : dx) != r && (dz < 0 ? -dz : dz) != r) continue;   /* ring only */
                rr_try_cell(cx + dx, cz + dz, px, pz, &best);
            }
    }
    if (best.edge < 0 || best.d > max_m * RR_UPM) return 0;
    *out = best;
    return 1;
}

int td5_roam_route_snap_xz(double px, double pz, double max_m, double *sx, double *sz,
                           uint64_t *edge_key, double *dist_m)
{
    RrSnap s;
    if (!rr_snap(px, pz, max_m, &s)) return 0;
    if (sx) *sx = s.x;
    if (sz) *sz = s.z;
    if (edge_key) *edge_key = g.edge[s.edge].key;
    if (dist_m) *dist_m = s.d / RR_UPM;
    return 1;
}

/* ============================================================ A* over edges === */

typedef struct { double *x, *z; int n, cap; } RrPoly;
typedef struct { TD5_RouteEdgeRef *r; int n, cap; } RrERefs;

static void rr_poly_add(RrPoly *p, double x, double z)
{
    if (p->n > 0) {
        const double dx = x - p->x[p->n - 1], dz = z - p->z[p->n - 1];
        if (dx * dx + dz * dz < 0.25) return;
    }
    if (p->n >= p->cap) {
        const int nc = p->cap ? p->cap * 2 : 1024;
        double *nx = (double *)realloc(p->x, (size_t)nc * sizeof(double));
        double *nz = (double *)realloc(p->z, (size_t)nc * sizeof(double));
        if (!nx || !nz) { if (nx) p->x = nx; if (nz) p->z = nz; return; }
        p->x = nx; p->z = nz; p->cap = nc;
    }
    p->x[p->n] = x; p->z[p->n] = z; p->n++;
}

static void rr_eref_add(RrERefs *r, uint64_t key, int dir)
{
    if (r->n > 0 && r->r[r->n - 1].key == key && r->r[r->n - 1].dir == dir) return;
    if (r->n >= r->cap) {
        const int nc = r->cap ? r->cap * 2 : 256;
        TD5_RouteEdgeRef *nr = (TD5_RouteEdgeRef *)realloc(r->r, (size_t)nc * sizeof *nr);
        if (!nr) return;
        r->r = nr; r->cap = nc;
    }
    r->r[r->n].key = key; r->r[r->n].dir = dir; r->n++;
}

/* The point of edge e at arc length a (clamped to the edge). */
static void rr_point_at(int e, double a, double *x, double *z)
{
    const RrEdge *ed = &g.edge[e];
    const int pt0 = ed->pt0;
    int lo = 0, hi = ed->npt - 2;
    double l, t;
    if (a < 0.0) a = 0.0;
    if (a > ed->plen) a = ed->plen;
    while (lo < hi) {                     /* last segment whose start cum <= a */
        const int mid = (lo + hi + 1) / 2;
        if (g.cum[pt0 + mid] <= a) lo = mid; else hi = mid - 1;
    }
    l = g.cum[pt0 + lo + 1] - g.cum[pt0 + lo];
    t = l > 0.0 ? (a - g.cum[pt0 + lo]) / l : 0.0;
    if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
    *x = g.pt[2 * (pt0 + lo)]     + t * (g.pt[2 * (pt0 + lo + 1)]     - g.pt[2 * (pt0 + lo)]);
    *z = g.pt[2 * (pt0 + lo) + 1] + t * (g.pt[2 * (pt0 + lo + 1) + 1] - g.pt[2 * (pt0 + lo) + 1]);
}

/* The polyline of edge e between two arc lengths, in the order a0 -> a1. */
static void rr_slice(RrPoly *p, int e, double a0, double a1)
{
    const RrEdge *ed = &g.edge[e];
    const int pt0 = ed->pt0;
    double x, z;
    int i;
    rr_point_at(e, a0, &x, &z);
    rr_poly_add(p, x, z);
    if (a0 <= a1) {
        for (i = 0; i < ed->npt; i++)
            if (g.cum[pt0 + i] > a0 && g.cum[pt0 + i] < a1)
                rr_poly_add(p, g.pt[2 * (pt0 + i)], g.pt[2 * (pt0 + i) + 1]);
    } else {
        for (i = ed->npt - 1; i >= 0; i--)
            if (g.cum[pt0 + i] < a0 && g.cum[pt0 + i] > a1)
                rr_poly_add(p, g.pt[2 * (pt0 + i)], g.pt[2 * (pt0 + i) + 1]);
    }
    rr_point_at(e, a1, &x, &z);
    rr_poly_add(p, x, z);
}

/* [G2] The via points a turn from arm `in_inc` to arm `out_inc` (g.inc values, edge * 2 + end) of node `node` goes
 * through, v = x0, z0, x1, z1: 1 point (the node position) unless rr_fix_centres gave that pair a connector of its own,
 * which is 0 points (arm end straight to arm end), 1 or 2 points. Returns the count. */
static int rr_turn_via(int node, int in_inc, int out_inc, double v[4])
{
    const RrNode *nd = &g.node[node];
    int a = -1, b = -1, k;
    v[0] = nd->cx; v[1] = nd->cz; v[2] = v[3] = 0.0;
    if (!nd->turn0) return 1;
    for (k = 0; k < nd->ninc; k++) {
        if (g.inc[nd->first + k] == in_inc) a = k;
        if (g.inc[nd->first + k] == out_inc) b = k;
    }
    if (a < 0 || b < 0 || a == b) return 1;
    {
        const RrTurn *t = &g.turn[nd->turn0 - 1 + a * nd->ninc + b];
        if (t->mode == 1) return 0;
        if (t->mode >= 2) { v[0] = t->x; v[1] = t->z; v[2] = t->x2; v[3] = t->z2; }
        return t->mode == 3 ? 2 : 1;
    }
}

/* the connector between two edges: the turn's via points, each added when it is not at the end of the edge before (a patch) */
static void rr_connector(RrPoly *p, int node, int in_inc, int out_inc)
{
    double v[4];
    int n, k;
    if (p->n < 1) return;
    n = rr_turn_via(node, in_inc, out_inc, v);
    for (k = 0; k < n; k++) {
        const double lx = p->x[p->n - 1], lz = p->z[p->n - 1];
        if ((v[2 * k] - lx) * (v[2 * k] - lx) + (v[2 * k + 1] - lz) * (v[2 * k + 1] - lz) > (3.0 * RR_UPM) * (3.0 * RR_UPM))
            rr_poly_add(p, v[2 * k], v[2 * k + 1]);
    }
}

int td5_roam_route_graph_turn_via(int node, int in_inc, int out_inc, double v[4])
{
    double w[4];
    int n, k;
    if (!g.ready || node < 0 || node >= g.nnode) return 0;
    n = rr_turn_via(node, in_inc, out_inc, w);
    if (v) for (k = 0; k < 4; k++) v[k] = w[k];
    return n;
}

static int rr_allowed(int e, int d)
{
    const int8_t ow = g.edge[e].oneway;
    if (ow > 0) return d == 0;
    if (ow < 0) return d == 1;
    return 1;
}
static int rr_end_node(int e, int d) { return g.edge[e].node[d == 0 ? 1 : 0]; }
static int rr_start_node(int e, int d) { return g.edge[e].node[d == 0 ? 0 : 1]; }

typedef struct { double c; int s; } RrHeapItem;
typedef struct { RrHeapItem *h; int n, cap; } RrHeap;

static void rr_heap_push(RrHeap *hp, double c, int s)
{
    int i;
    if (hp->n >= hp->cap) {
        const int nc = hp->cap ? hp->cap * 2 : 4096;
        RrHeapItem *nh = (RrHeapItem *)realloc(hp->h, (size_t)nc * sizeof *nh);
        if (!nh) return;
        hp->h = nh; hp->cap = nc;
    }
    i = hp->n++;
    while (i > 0) {
        const int par = (i - 1) / 2;
        if (hp->h[par].c < c || (hp->h[par].c == c && hp->h[par].s < s)) break;
        hp->h[i] = hp->h[par]; i = par;
    }
    hp->h[i].c = c; hp->h[i].s = s;
}
static int rr_heap_pop(RrHeap *hp, RrHeapItem *out)
{
    RrHeapItem last;
    int i = 0;
    if (hp->n == 0) return 0;
    *out = hp->h[0];
    last = hp->h[--hp->n];
    while (1) {
        int ch = 2 * i + 1;
        if (ch >= hp->n) break;
        if (ch + 1 < hp->n && (hp->h[ch + 1].c < hp->h[ch].c ||
                               (hp->h[ch + 1].c == hp->h[ch].c && hp->h[ch + 1].s < hp->h[ch].s))) ch++;
        if (last.c < hp->h[ch].c || (last.c == hp->h[ch].c && last.s < hp->h[ch].s)) break;
        hp->h[i] = hp->h[ch]; i = ch;
    }
    if (hp->n > 0) hp->h[i] = last;
    return 1;
}

static int rr_uturn(int e, int d, int e2, int d2, int node)
{
    return e == e2 && d != d2 && g.node[node].ninc > 1;
}

/* [F10] the optional edge mask of a pursuit leg (NULL = every street): S's and T's own edges are always usable */
static int rr_mask_ok(const uint8_t *edge_ok, int e, const RrSnap *S, const RrSnap *T)
{
    return !edge_ok || edge_ok[e] || e == S->edge || e == T->edge;
}

/* One leg S -> T. Appends to poly + refs. 1 on success. [F10] edge_ok: NULL, or a per-edge mask the leg
 * must stay on (the cops' race corridor); start_dir: -1 = leave S either way, 0 / 1 = only along / against
 * the edge (a car keeps its heading); ignore_ow: one-way streets usable both ways (a pursuing cop close to
 * its target). The route planner passes NULL, -1, 0: unchanged. */
#define RR_OK(e, d) (ignore_ow || rr_allowed((e), (d)))
/* [roam LG] the turn bans apply to a leg unless it ignores one-ways (a cop close to its target) or the planner
 * is retrying a leg that has no legal path (rr_no_bans) */
static int  rr_no_bans;
static long rr_ban_fallbacks;
/* [roam LG] 1 while td5_roam_route_plan_path runs: a cop's leg (and the test drives on the same call) costs DISTANCE,
 * a pursuer takes the shortest way to a car a few hundred metres off; the route (a race) costs time */
static int  rr_cost_dist;
#define RR_W(e) (rr_cost_dist ? 1.0 : g.edge[(e)].w)
#define RR_BANNED(n, in, out) (bans_on && rr_banned_in(&g, (n), (in), (out)))
static int rr_plan_leg(const RrSnap *S, const RrSnap *T, RrPoly *poly, RrERefs *refs, const uint8_t *edge_ok, int start_dir,
                       int ignore_ow)
{
    const int ns = g.nedge * 2;
    double *cost = (double *)malloc((size_t)ns * sizeof(double));
    int *parent = (int *)malloc((size_t)ns * sizeof(int));
    RrHeap hp = { NULL, 0, 0 };
    RrHeapItem it;
    double best = 1e300;
    int best_state = -2, best_dw = 0, k;
    const RrEdge *te = &g.edge[T->edge];
    const double ws = RR_W(S->edge), wt = RR_W(T->edge);       /* [roam LG] time per unit (1 = distance) */
    const double extra[2] = { T->along * wt, (te->plen - T->along) * wt };
    const int bans_on = g.nban > 0 && !ignore_ow && !rr_no_bans;
    int ok = 0;

    if (!cost || !parent) { free(cost); free(parent); return 0; }
    for (k = 0; k < ns; k++) { cost[k] = 1e300; parent[k] = -1; }

    if (S->edge == T->edge) {
        if (RR_OK(S->edge, 0) && start_dir != 1 && T->along >= S->along) { best = (T->along - S->along) * ws; best_state = -1; best_dw = 0; }
        if (RR_OK(S->edge, 1) && start_dir != 0 && T->along <= S->along && (S->along - T->along) * ws < best) {
            best = (S->along - T->along) * ws; best_state = -1; best_dw = 1;
        }
    }
    {
        const RrEdge *se = &g.edge[S->edge];
        if (RR_OK(S->edge, 0) && start_dir != 1) { cost[S->edge * 2] = (se->plen - S->along) * ws; rr_heap_push(&hp, cost[S->edge * 2], S->edge * 2); }
        if (RR_OK(S->edge, 1) && start_dir != 0) { cost[S->edge * 2 + 1] = S->along * ws; rr_heap_push(&hp, cost[S->edge * 2 + 1], S->edge * 2 + 1); }
    }
    while (rr_heap_pop(&hp, &it)) {
        const int s = it.s, e = s >> 1, d = s & 1;
        int n, dw, q, in_inc;
        if (it.c >= best) break;
        if (it.c > cost[s]) continue;
        n = rr_end_node(e, d);
        in_inc = e * 2 + (d == 0 ? 1 : 0);              /* [roam LG] the arm (edge, end at n) the car arrives by */
        for (dw = 0; dw < 2; dw++) {
            if (!RR_OK(T->edge, dw) || rr_start_node(T->edge, dw) != n) continue;
            if (rr_uturn(e, d, T->edge, dw, n)) continue;
            if (RR_BANNED(n, in_inc, T->edge * 2 + dw)) continue;
            if (it.c + extra[dw] < best) { best = it.c + extra[dw]; best_state = s; best_dw = dw; }
        }
        for (q = 0; q < g.node[n].ninc; q++) {
            const int inc = g.inc[g.node[n].first + q];
            const int e2 = inc >> 1, d2 = inc & 1;     /* leaving through end d2 = travelling in direction d2 */
            const int s2 = e2 * 2 + d2;
            double c2;
            if (!RR_OK(e2, d2) || rr_uturn(e, d, e2, d2, n) || !rr_mask_ok(edge_ok, e2, S, T)) continue;
            if (RR_BANNED(n, in_inc, inc)) continue;
            c2 = it.c + g.edge[e2].plen * RR_W(e2);
            if (c2 < cost[s2]) { cost[s2] = c2; parent[s2] = s; rr_heap_push(&hp, c2, s2); }
        }
    }
    if (best_state == -2) goto done;

    if (best_state == -1) {
        rr_slice(poly, S->edge, S->along, T->along);
        rr_eref_add(refs, g.edge[S->edge].key, best_dw == 0 ? 1 : -1);
    } else {
        int chain[8192], nc = 0, s = best_state, a;
        while (s >= 0 && nc < 8192) { chain[nc++] = s; s = parent[s]; }
        if (s >= 0) goto done;                           /* chain too long: refuse */
        for (a = nc - 1; a >= 0; a--) {
            const int e = chain[a] >> 1, d = chain[a] & 1;
            const RrEdge *ed = &g.edge[e];
            if (a == nc - 1) {
                rr_slice(poly, e, S->along, d == 0 ? ed->plen : 0.0);
            } else {
                rr_connector(poly, rr_start_node(e, d), (chain[a + 1] >> 1) * 2 + ((chain[a + 1] & 1) == 0 ? 1 : 0), e * 2 + (d == 0 ? 0 : 1));
                rr_slice(poly, e, d == 0 ? 0.0 : ed->plen, d == 0 ? ed->plen : 0.0);
            }
            rr_eref_add(refs, ed->key, d == 0 ? 1 : -1);
        }
        rr_connector(poly, rr_start_node(T->edge, best_dw), (best_state >> 1) * 2 + ((best_state & 1) == 0 ? 1 : 0),
                     T->edge * 2 + (best_dw == 0 ? 0 : 1));
        rr_slice(poly, T->edge, best_dw == 0 ? 0.0 : te->plen, T->along);
        rr_eref_add(refs, te->key, best_dw == 0 ? 1 : -1);
    }
    ok = 1;
done:
    free(cost); free(parent); free(hp.h);
    return ok;
}

#undef RR_OK
#undef RR_BANNED
#undef RR_W

/* [roam LG] a leg under the turn bans, else (no legal path: a restriction mapped wrongly, a region edge) the same
 * leg without them, counted */
static int rr_plan_leg_rules(const RrSnap *S, const RrSnap *T, RrPoly *poly, RrERefs *refs, const uint8_t *edge_ok,
                             int start_dir, int ignore_ow)
{
    const int n0 = poly->n, r0 = refs->n;
    int ok;
    if (rr_plan_leg(S, T, poly, refs, edge_ok, start_dir, ignore_ow)) return 1;
    if (g.nban == 0 || ignore_ow) return 0;
    poly->n = n0; refs->n = r0;
    rr_no_bans = 1;
    ok = rr_plan_leg(S, T, poly, refs, edge_ok, start_dir, ignore_ow);
    rr_no_bans = 0;
    if (ok) {
        rr_ban_fallbacks++;
        TD5_LOG_I(LOG_TAG, "ROUTE_RESTRICT: a leg has no path under the turn bans, planned without them (%ld so far)",
                  rr_ban_fallbacks);
    }
    return ok;
}

int td5_roam_route_graph_turn_banned(int node, int in_inc, int out_inc)
{
    return g.ready && rr_banned_in(&g, node, in_inc, out_inc);
}
void td5_roam_route_graph_restr_census(TD5_RouteRestrCensus *out)
{
    if (out) *out = g.rc;
}
long td5_roam_route_restr_fallbacks(void) { return rr_ban_fallbacks; }

/* [roam M] U-turns (td5_roam_route.h). Geometry in the frame of the approach: d = the heading before the turn, sv the
 * unit sideways from the approach carriageway A (point i-1) to the return one B (point i+1), M their midpoint, w half
 * their separation, h the depth of the junction vertex ahead of M. */
#define RR_UTURN_MIN_W_M  1.0       /* half separation: carriageways >= 2 m apart (not an out-and-back spike) */
#define RR_UTURN_R_M      5.0       /* the circle's radius at least this (a car's turning circle), or w        */
#define RR_UTURN_STEP_M   1.5
#define RR_PI_            3.14159265358979323846

static int rr_uturn_frame(const double *x, const double *z, int n, int i, double *d, double *sv, double *w, double *h)
{
    double ax, az, bx, bz, qx, qz, la, lb, l, ex, ez, along, lx, lz, ll;
    if (i < 1 || i + 1 >= n) return 0;
    ax = x[i] - x[i - 1]; az = z[i] - z[i - 1]; qx = x[i + 1] - x[i]; qz = z[i + 1] - z[i];
    la = sqrt(ax * ax + az * az); lb = sqrt(qx * qx + qz * qz);
    if (la <= 0.0 || lb <= 0.0 || (ax * qx + az * qz) / (la * lb) >= 0.0 || (la >= 15.0 * RR_UPM && lb >= 15.0 * RR_UPM)) return 0;
    /* the headings before and after the turn; at an end of the polyline (a cop's leg planned from just short of
     * the junction it turns round in) the leg into / out of the vertex stands in */
    if (i >= 2) { ax = x[i - 1] - x[i - 2]; az = z[i - 1] - z[i - 2]; }
    if (i + 2 < n) { bx = x[i + 2] - x[i + 1]; bz = z[i + 2] - z[i + 1]; } else { bx = qx; bz = qz; }
    la = sqrt(ax * ax + az * az); lb = sqrt(bx * bx + bz * bz);
    if (la <= 0.0 || lb <= 0.0 || (ax * bx + az * bz) / (la * lb) >= -0.5) return 0;     /* not reversed: a jog */
    /* the approach heading, averaged with the reversed return heading */
    d[0] = ax / la - bx / lb; d[1] = az / la - bz / lb;
    l = sqrt(d[0] * d[0] + d[1] * d[1]);
    if (l <= 0.0) return 0;
    d[0] /= l; d[1] /= l;
    ex = x[i + 1] - x[i - 1]; ez = z[i + 1] - z[i - 1];
    along = ex * d[0] + ez * d[1];
    lx = ex - d[0] * along; lz = ez - d[1] * along;
    ll = sqrt(lx * lx + lz * lz);
    *w = 0.5 * ll;
    if (*w < RR_UTURN_MIN_W_M * RR_UPM) return 0;
    sv[0] = lx / ll; sv[1] = lz / ll;
    *h = (x[i] - 0.5 * (x[i - 1] + x[i + 1])) * d[0] + (z[i] - 0.5 * (z[i - 1] + z[i + 1])) * d[1];
    return 1;
}

int td5_roam_route_is_uturn(const double *x, const double *z, int n, int i)
{
    double d[2], sv[2], w, h;
    return rr_uturn_frame(x, z, n, i, d, sv, &w, &h);
}

/* a cubic from p0 (tangent t0) to p3 (tangent t3), both tangents unit, handles q long; samples t in (0, 1] */
static int rr_uturn_cubic(double p0x, double p0z, double t0x, double t0z, double p3x, double p3z, double t3x, double t3z,
                          double q, double *ox, double *oz, int k, int cap)
{
    const double p1x = p0x + t0x * q, p1z = p0z + t0z * q, p2x = p3x - t3x * q, p2z = p3z - t3z * q;
    const double len = hypot(p3x - p0x, p3z - p0z) + q;
    const int ns = 1 + (int)(len / (RR_UTURN_STEP_M * RR_UPM));
    int s;
    for (s = 1; s <= ns && k < cap; s++) {
        const double t = (double)s / ns, u = 1.0 - t;
        ox[k] = u * u * u * p0x + 3.0 * u * u * t * p1x + 3.0 * u * t * t * p2x + t * t * t * p3x;
        oz[k] = u * u * u * p0z + 3.0 * u * u * t * p1z + 3.0 * u * t * t * p2z + t * t * t * p3z;
        k++;
    }
    return k;
}

int td5_roam_route_uturn_arc(const double *x, const double *z, int n, int i, double *ox, double *oz, int cap)
{
    double d[2], sv[2], w, h, R, depth, mx, mz, cx, cz, lx, lz, rx, rz, qa, qb;
    int k = 0, s, ns;
    if (!rr_uturn_frame(x, z, n, i, d, sv, &w, &h)) return 0;
    R = RR_UTURN_R_M * RR_UPM;
    if (R < w) R = w;
    if (h < R) h = R;                                   /* the circle never ends short of its own radius */
    depth = h - R;                                      /* circle centre ahead of M */
    if (depth < 2.0 * (R - w)) depth = 2.0 * (R - w);   /* room for the swing out from w to R */
    mx = 0.5 * (x[i - 1] + x[i + 1]); mz = 0.5 * (z[i - 1] + z[i + 1]);
    cx = mx + d[0] * depth; cz = mz + d[1] * depth;
    lx = cx - sv[0] * R; lz = cz - sv[1] * R;           /* the circle's point on the A side, heading d   */
    rx = cx + sv[0] * R; rz = cz + sv[1] * R;           /* ... on the B side, heading -d                  */
    /* A (i-1) -> L: straight on, swinging out to the circle */
    qa = 0.5 * ((lx - x[i - 1]) * d[0] + (lz - z[i - 1]) * d[1]);
    if (qa > 0.5 * RR_UPM) k = rr_uturn_cubic(x[i - 1], z[i - 1], d[0], d[1], lx, lz, d[0], d[1], qa, ox, oz, k, cap);
    else if (k < cap) { ox[k] = lx; oz[k] = lz; k++; }
    /* round the far half of the circle, L -> R */
    ns = 1 + (int)(RR_PI_ * R / (RR_UTURN_STEP_M * RR_UPM));
    for (s = 1; s <= ns && k < cap; s++) {
        const double th = RR_PI_ * s / ns;
        ox[k] = cx - sv[0] * R * cos(th) + d[0] * R * sin(th);
        oz[k] = cz - sv[1] * R * cos(th) + d[1] * R * sin(th);
        k++;
    }
    /* R -> B (i+1): back down into the return carriageway (its last sample is i+1 itself: left to the caller) */
    qb = 0.5 * ((rx - x[i + 1]) * d[0] + (rz - z[i + 1]) * d[1]);
    if (qb > 0.5 * RR_UPM) {
        k = rr_uturn_cubic(rx, rz, -d[0], -d[1], x[i + 1], z[i + 1], -d[0], -d[1], qb, ox, oz, k, cap);
        if (k > 0) k--;                                 /* drop the end point: it is i+1 */
    }
    return k >= cap ? 0 : k;
}

/* [F10] A driver's line from a planned polyline, td5_roam_ai.c's two cleanups (F7): (1) the junction-connector
 * jogs, a point that turns back more than 90 degrees with a leg under 15 m; (2) the LATERAL jogs through a cluster
 * centre that sits in a divided avenue's median 7..14 m off the carriageway: a vertex whose heading before and after
 * agree within 20 degrees, more than 1.5 m off the chord of its neighbours, that chord under 150 m. Returns the count. */
#define RR_UTURN_CAP 96                 /* points one U-turn arc may add */
static int rr_driver_line(double **px, double **pz, int n)
{
    const double *x = *px, *z = *pz;
    int i, m = 0, changed = 1, guard = 0, nu = 0;
    double *ox, *oz;
    for (i = 0; i < n; i++) nu += td5_roam_route_is_uturn(x, z, n, i);
    ox = (double *)malloc((size_t)(n + nu * RR_UTURN_CAP + 1) * sizeof(double));
    oz = (double *)malloc((size_t)(n + nu * RR_UTURN_CAP + 1) * sizeof(double));
    if (!ox || !oz) { free(ox); free(oz); ox = *px; oz = *pz; nu = -1; }
    for (i = 0; i < n; i++) {
        if (i >= 1 && i + 1 < n) {
            const double ax = x[i] - x[i - 1], az = z[i] - z[i - 1], qx = x[i + 1] - x[i], qz = z[i + 1] - z[i];
            const double la = sqrt(ax * ax + az * az), lb = sqrt(qx * qx + qz * qz);
            if (la > 0.0 && lb > 0.0 && (ax * qx + az * qz) / (la * lb) < 0.0 && (la < 15.0 * RR_UPM || lb < 15.0 * RR_UPM)) {
                /* [roam M] a U-turn: its drivable arc instead of the vertex (a jog is just dropped) */
                if (nu > 0) m += td5_roam_route_uturn_arc(x, z, n, i, ox + m, oz + m, RR_UTURN_CAP);
                continue;
            }
        }
        if (m > 0 && fabs(x[i] - ox[m - 1]) < 1.0 && fabs(z[i] - oz[m - 1]) < 1.0) continue;
        ox[m] = x[i]; oz[m] = z[i]; m++;
    }
    if (nu >= 0) { free(*px); free(*pz); *px = ox; *pz = oz; }
    while (changed && guard++ < 16) {
        changed = 0;
        for (i = 2; i + 2 < m; i++) {
            const double ax = ox[i - 1] - ox[i - 2], az = oz[i - 1] - oz[i - 2];
            const double bx = ox[i + 2] - ox[i + 1], bz = oz[i + 2] - oz[i + 1];
            const double cx = ox[i + 1] - ox[i - 1], cz = oz[i + 1] - oz[i - 1];
            const double la = sqrt(ax * ax + az * az), lb = sqrt(bx * bx + bz * bz), lc = sqrt(cx * cx + cz * cz);
            if (la <= 0.0 || lb <= 0.0 || lc <= 0.0 || lc > 150.0 * RR_UPM) continue;
            if ((ax * bx + az * bz) / (la * lb) < cos(20.0 * 3.14159265358979323846 / 180.0)) continue;
            if (fabs((ox[i] - ox[i - 1]) * cz - (oz[i] - oz[i - 1]) * cx) / lc <= 1.5 * RR_UPM) continue;
            memmove(&ox[i], &ox[i + 1], (size_t)(m - i - 1) * sizeof(double));
            memmove(&oz[i], &oz[i + 1], (size_t)(m - i - 1) * sizeof(double));
            m--;
            changed = 1;
        }
    }
    return m;
}

/* [F10] ONE leg between two PLACE points for a pursuit (td5_roam_route.h). */
int td5_roam_route_plan_path(double sx, double sz, double dir_x, double dir_z, double tx, double tz, double snap_m,
                             const uint8_t *edge_ok, int ignore_ow, double **px, double **pz, int *npt, double *len_m)
{
    RrSnap S, T;
    RrPoly poly = { NULL, NULL, 0, 0 };
    RrERefs refs = { NULL, 0, 0 };
    int start_dir = -1, i;
    double L = 0.0;
    if (px) *px = NULL;
    if (pz) *pz = NULL;
    if (npt) *npt = 0;
    if (len_m) *len_m = 0.0;
    if (!g.ready || !rr_snap(sx, sz, snap_m, &S) || !rr_snap(tx, tz, snap_m, &T)) return 0;
    if (dir_x != 0.0 || dir_z != 0.0) {
        /* the snapped segment's node0 -> node1 tangent against the car's heading */
        const int sg = S.seg;
        const double ex = (double)g.pt[2 * sg + 2] - g.pt[2 * sg], ez = (double)g.pt[2 * sg + 3] - g.pt[2 * sg + 1];
        start_dir = (ex * dir_x + ez * dir_z) >= 0.0 ? 0 : 1;
        if (!ignore_ow && !rr_allowed(S.edge, start_dir)) start_dir = -1;      /* a one-way the wrong way: either way out */
    }
    rr_cost_dist = 1;
    if (!rr_plan_leg_rules(&S, &T, &poly, &refs, edge_ok, start_dir, ignore_ow) &&
        (start_dir < 0 || !rr_plan_leg_rules(&S, &T, &poly, &refs, edge_ok, -1, ignore_ow))) {
        rr_cost_dist = 0;
        free(poly.x); free(poly.z); free(refs.r);
        return 0;
    }
    rr_cost_dist = 0;
    free(refs.r);
    poly.n = rr_driver_line(&poly.x, &poly.z, poly.n);
    for (i = 1; i < poly.n; i++) L += hypot(poly.x[i] - poly.x[i - 1], poly.z[i] - poly.z[i - 1]);
    if (px) *px = poly.x; else free(poly.x);
    if (pz) *pz = poly.z; else free(poly.z);
    if (npt) *npt = poly.n;
    if (len_m) *len_m = L / RR_UPM;
    return poly.n >= 2;
}

/* ============================================================ the route ======= */

typedef struct {
    TD5_RouteWp wp[TD5_ROUTE_MAX_WP];
    int nwp;
    int type, laps;
} RrWpSet;

static struct {
    RrWpSet cur;
    RrWpSet undo[RR_UNDO_MAX];
    int nundo;
    TD5_RouteResult res;
    char name[TD5_ROUTE_NAME_MAX];
    int map_changed;
    uint32_t loaded_hash;
} rt;

static void rr_result_free(void)
{
    free(rt.res.edge); free(rt.res.px); free(rt.res.pz); free(rt.res.dist_m);
    memset(&rt.res, 0, sizeof rt.res);
}

const char *td5_roam_route_place(void)
{
    const TD5_RoamSpawn *sp = td5_roam_spawn();
    return (sp && sp->place[0]) ? sp->place : "la_plata_partido";
}

double td5_roam_route_upm(void) { return RR_UPM; }

int td5_roam_route_place_to_latlon(double px, double pz, double *lat, double *lon)
{
    return td5_roam_place_to_latlon(td5_roam_route_place(), px, pz, lat, lon);
}
int td5_roam_route_latlon_to_place(double lat, double lon, int32_t *px, int32_t *pz)
{
    return td5_roam_latlon_to_place(td5_roam_route_place(), lat, lon, px, pz);
}

/* ============================================================ the region ====== */
/* [F9b] THE PLANNER GRAPH COVERS A REGION, NOT EVERY TILE OF THE PLACE. The partido holds ~13,500
 * lattice tiles and most have no ROAMTILE file until something builds it, so the graph is built from
 * the files of a REGION: the casco list (always, so casco routes plan exactly as before), a ring round
 * the car (RR_REG_CAR tiles), a ring round every waypoint (RR_REG_WP) and a corridor RR_REG_CORRIDOR_M
 * either side of every leg (closing leg of a circuit included). A region tile with no file is queued
 * on the stream worker (td5_roam_stream_plan_tile: build + write, below every load). The graph is
 * rebuilt OFF the main thread from the files present and swapped in between frames
 * (td5_roam_route_graph_poll); a swap bumps the generation, re-snaps the waypoints and replans.
 * A waypoint whose tile the graph does not cover yet is kept unsnapped (the route is "mapping") until
 * a swap covers it. */
#define RR_REG_CAR          6            /* tiles round the car (1.5 km)                */
#define RR_REG_WP           4            /* tiles round a waypoint (1 km)               */
#define RR_REG_CORRIDOR_M   1500.0       /* either side of a leg                        */
#define RR_REG_POLL_MS      400u
#define RR_REG_REBUILD_MS   4000u        /* rebuild with what is there while builds still run */
#define RR_POLL_TICKS       12L          /* [round Y YK] the same 400 ms in sim ticks       */
#define RR_REBUILD_TICKS    120L         /* [round Y YK] the same 4 s in sim ticks          */
#define RR_SWAP_TICKS       30L          /* [round Y YK] a rebuild is adopted 1 s of game time after it starts */

typedef struct { int tx, tz; uint8_t st; } RrRegTile;    /* st: 0 unknown, 1 queued, 2 file present, 3 absent */

static struct {
    char       place[64];
    RoamGrid   grid;
    int        grid_ok;
    RrRegTile *t;  int n, cap;           /* the wanted region, sorted (tx, tz)            */
    uint32_t   key;                       /* hash of the inputs it was computed from       */
    int        queued, present;
#ifdef _WIN32
    volatile LONG building, next_ready;
#else
    int        building, next_ready;
#endif
    RrGraph    next;                      /* built off-thread, swapped in by the poll      */
    int      (*blist)[2]; int nb;         /* the list the running build reads (owned)      */
    char       bplace[64];
    uint32_t   next_poll_ms, last_build_ms;
    long       gen;
    /* [round Y YK] tick-exact adoption (TD5RE_ROAM_GRAPH_SYNC): the region is polled and a rebuild started at sim ticks,
     * and the result swapped in RR_SWAP_TICKS after its start, waiting for the thread when it is late */
    long       next_poll_tick, last_build_tick, req_tick;
    long       waits; uint32_t wait_ms_max;
    int        hash_check, have_hash;     /* a loaded route whose stored hash is judged once it plans */
    uint32_t   want_hash;
    /* [F9b x F8] the previous generation's edge / node keys by index: an index a consumer (traffic) kept from
     * generation gen - 1 is translated through its key */
    uint64_t  *prev_ekey; int prev_ne;
    int64_t   *prev_nkey; int prev_nn;
} rg;

static int  rr_wp_snap(TD5_RouteWp *w);
static void rr_region_swap(void);

static const RoamGrid *rr_grid(const char *place)
{
    if (!rg.grid_ok || strcmp(rg.place, place) != 0) {
        char path[512];
        TD5_File *f;
        snprintf(rg.place, sizeof rg.place, "%s", place);
        rg.grid_ok = 0;
        td5_geo_source_path(path, sizeof path, place, "roam/ROAMGRID.JSON");
        f = td5_plat_file_open(path, "rb");
        if (f) {
            const int64_t n = td5_plat_file_size(f);
            char *buf = (n > 0 && n < 65536) ? (char *)malloc((size_t)n + 1u) : NULL;
            if (buf && td5_plat_file_read(f, buf, (size_t)n) == (size_t)n) { buf[n] = '\0'; rg.grid_ok = roam_grid_parse(buf, &rg.grid); }
            free(buf);
            td5_plat_file_close(f);
        }
        td5_roam_partido_load(place);
    }
    return rg.grid_ok ? &rg.grid : NULL;
}

static int rr_reg_cmp(const void *a, const void *b)
{
    const RrRegTile *x = (const RrRegTile *)a, *y = (const RrRegTile *)b;
    if (x->tx != y->tx) return x->tx < y->tx ? -1 : 1;
    return x->tz < y->tz ? -1 : (x->tz > y->tz ? 1 : 0);
}

static void rr_reg_add(int tx, int tz)
{
    if (rg.n >= rg.cap) {
        const int nc = rg.cap ? rg.cap * 2 : 2048;
        RrRegTile *nt = (RrRegTile *)realloc(rg.t, (size_t)nc * sizeof *nt);
        if (!nt) return;
        rg.t = nt; rg.cap = nc;
    }
    rg.t[rg.n].tx = tx; rg.t[rg.n].tz = tz; rg.t[rg.n].st = 0;
    rg.n++;
}

static void rr_reg_ring(const RoamGrid *gr, double px, double pz, int R)
{
    int ctx, ctz, dx, dz;
    roam_grid_tile_of(gr, px, pz, &ctx, &ctz);
    for (dz = -R; dz <= R; dz++)
        for (dx = -R; dx <= R; dx++)
            if (td5_roam_partido_tile_ok(gr, ctx + dx, ctz + dz)) rr_reg_add(ctx + dx, ctz + dz);
}

/* every tile whose centre lies within RR_REG_CORRIDOR_M (+ half a tile diagonal) of segment a-b */
static void rr_reg_corridor(const RoamGrid *gr, double ax, double az, double bx, double bz)
{
    const double M = RR_REG_CORRIDOR_M * RR_UPM + 0.71 * (double)gr->tile, S = (double)gr->tile;
    const double ex = bx - ax, ez = bz - az, l2 = ex * ex + ez * ez;
    double ua, va, ub, vb;
    int tx, tz, tx0, tx1, tz0, tz1;
    roam_grid_uv(gr, ax, az, &ua, &va);
    roam_grid_uv(gr, bx, bz, &ub, &vb);
    tx0 = (int)floor(((ua < ub ? ua : ub) - M) / S); tx1 = (int)floor(((ua > ub ? ua : ub) + M) / S);
    tz0 = (int)floor(((va < vb ? va : vb) - M) / S); tz1 = (int)floor(((va > vb ? va : vb) + M) / S);
    if ((long)(tx1 - tx0 + 1) * (long)(tz1 - tz0 + 1) > 400000L) return;      /* a waypoint pair across the world */
    for (tx = tx0; tx <= tx1; tx++)
        for (tz = tz0; tz <= tz1; tz++) {
            double c[4][2], cx = 0.0, cz = 0.0, t, qx, qz;
            int k;
            roam_grid_corners(gr, tx, tz, c);
            for (k = 0; k < 4; k++) { cx += 0.25 * c[k][0]; cz += 0.25 * c[k][1]; }
            t = l2 > 0.0 ? ((cx - ax) * ex + (cz - az) * ez) / l2 : 0.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            qx = ax + ex * t - cx; qz = az + ez * t - cz;
            if (qx * qx + qz * qz > M * M) continue;
            if (td5_roam_partido_tile_ok(gr, tx, tz)) rr_reg_add(tx, tz);
        }
}

/* the car's PLACE position (slot 0), else the session spawn */
static int rr_reg_car(double *px, double *pz)
{
    const TD5_Actor *a = td5_roam_active() ? td5_game_get_actor(0) : NULL;
    if (a) {
        int32_t ox, oz;
        td5_roam_world_origin(&ox, &oz);
        *px = (double)FP_TRUNC(a->world_pos.x) + ox;
        *pz = (double)FP_TRUNC(a->world_pos.z) + oz;
        return 1;
    }
    {
        const TD5_RoamSpawn *sp = td5_roam_spawn();
        if (!sp) return 0;
        *px = (double)sp->spawn_px; *pz = (double)sp->spawn_pz;
        return 1;
    }
}

/* Recompute the wanted region when its inputs changed (car tile in 2-tile steps, waypoints, type). */
static void rr_region_update(const char *place)
{
    const RoamGrid *gr = rr_grid(place);
    uint32_t h = 2166136261u;
    double cx = 0.0, cz = 0.0;
    int have_car, ctx = 0, ctz = 0, i, nlegs;
    RrRegTile *old;
    int nold;
    if (!gr) return;
    have_car = rr_reg_car(&cx, &cz);
    if (have_car) roam_grid_tile_of(gr, cx, cz, &ctx, &ctz);
#define RR_H(v) do { h ^= (uint32_t)(v); h *= 16777619u; } while (0)
    RR_H(have_car); RR_H(ctx >> 1); RR_H(ctz >> 1);
    RR_H(rt.cur.nwp); RR_H(rt.cur.type);
    for (i = 0; i < rt.cur.nwp; i++) { RR_H(rt.cur.wp[i].px); RR_H(rt.cur.wp[i].pz); }
#undef RR_H
    if (rg.n > 0 && h == rg.key) return;
    rg.key = h;
    /* keep the known states of tiles that stay wanted */
    old = rg.t; nold = rg.n;
    rg.t = NULL; rg.n = 0; rg.cap = 0;
    {
        int (*casco)[2] = (int (*)[2])malloc(2048u * sizeof *casco);
        const int nc = casco ? td5_roam_casco_tiles(gr, casco, 2048) : 0;
        for (i = 0; i < nc; i++) rr_reg_add(casco[i][0], casco[i][1]);
        free(casco);
    }
    if (have_car) rr_reg_ring(gr, cx, cz, RR_REG_CAR);
    for (i = 0; i < rt.cur.nwp; i++) rr_reg_ring(gr, (double)rt.cur.wp[i].px, (double)rt.cur.wp[i].pz, RR_REG_WP);
    nlegs = rt.cur.nwp - 1;
    if (rt.cur.type == TD5_ROUTE_CIRCUIT && rt.cur.nwp > 1 && rt.cur.wp[rt.cur.nwp - 1].kind == TD5_ROUTE_WP_FINISH) nlegs++;
    for (i = 0; i < nlegs; i++) {
        const TD5_RouteWp *a = &rt.cur.wp[i], *b = &rt.cur.wp[(i + 1) % rt.cur.nwp];
        rr_reg_corridor(gr, (double)a->px, (double)a->pz, (double)b->px, (double)b->pz);
    }
    if (rg.n > 1) {
        int u = 0;
        qsort(rg.t, (size_t)rg.n, sizeof *rg.t, rr_reg_cmp);
        for (i = 0; i < rg.n; i++)
            if (i == 0 || rg.t[i].tx != rg.t[u - 1].tx || rg.t[i].tz != rg.t[u - 1].tz) rg.t[u++] = rg.t[i];
        rg.n = u;
    }
    if (old) {
        int j = 0;
        for (i = 0; i < rg.n; i++) {
            while (j < nold && rr_reg_cmp(&old[j], &rg.t[i]) < 0) j++;
            if (j < nold && old[j].tx == rg.t[i].tx && old[j].tz == rg.t[i].tz) rg.t[i].st = old[j].st;
        }
        free(old);
    }
}

/* File states: present / queued on the stream worker / absent. */
static void rr_region_refresh(const char *place)
{
    int i;
    rg.queued = rg.present = 0;
    for (i = 0; i < rg.n; i++) {
        RrRegTile *t = &rg.t[i];
        if (t->st == 0 || t->st == 1) {
            const int r = td5_roam_stream_plan_tile(t->tx, t->tz);
            if (r == 1) t->st = 2;
            else if (r == 0) t->st = 1;
            else {
                char path[512];
                td5_roam_tile_path(path, sizeof path, NULL, place, t->tx, t->tz);
                t->st = td5_plat_file_exists(path) ? 2 : 3;
            }
        }
        if (t->st == 1) rg.queued++;
        if (t->st == 2) rg.present++;
    }
}

/* 1 when the present region tiles are exactly the graph's tiles */
static int rr_region_matches_graph(void)
{
    int i, k = 0;
    if (!g.ready || g.ntiles != rg.present) return 0;
    for (i = 0; i < rg.n; i++) {
        if (rg.t[i].st != 2) continue;
        if (k >= g.ntiles || g.tiles[k][0] != rg.t[i].tx || g.tiles[k][1] != rg.t[i].tz) return 0;
        k++;
    }
    return 1;
}

static void rr_region_take_list(const char *place)
{
    int i;
    free(rg.blist);
    rg.blist = (int (*)[2])malloc((size_t)(rg.present > 0 ? rg.present : 1) * sizeof *rg.blist);
    rg.nb = 0;
    for (i = 0; rg.blist && i < rg.n; i++)
        if (rg.t[i].st == 2) { rg.blist[rg.nb][0] = rg.t[i].tx; rg.blist[rg.nb][1] = rg.t[i].tz; rg.nb++; }
    snprintf(rg.bplace, sizeof rg.bplace, "%s", place);
}

#ifdef _WIN32
static DWORD WINAPI rr_region_thread(LPVOID unused)
{
    (void)unused;
    rr_build_into(&rg.next, rg.bplace, rg.blist, rg.nb);
    MemoryBarrier();
    InterlockedExchange(&rg.next_ready, 1);
    InterlockedExchange(&rg.building, 0);
    return 0;
}
#endif

static void rr_region_start_build(const char *place)
{
    rr_region_take_list(place);
    rg.last_build_ms = td5_plat_time_ms();
#ifdef _WIN32
    {
        HANDLE h;
        InterlockedExchange(&rg.building, 1);
        h = CreateThread(NULL, 0, rr_region_thread, NULL, 0, NULL);
        if (h) { CloseHandle(h); return; }
        InterlockedExchange(&rg.building, 0);
    }
#endif
    rr_build_into(&rg.next, rg.bplace, rg.blist, rg.nb);
    rg.next_ready = 1;
}

static void rr_region_wait(void)
{
#ifdef _WIN32
    while (rg.building) Sleep(1);
    MemoryBarrier();
#endif
}

/* swap the off-thread graph in (main thread, between frames), re-snap, replan */
static void rr_region_swap(void)
{
    int i;
    if (!rg.next_ready) return;
    rg.next_ready = 0;
    if (!rg.next.ready) { rr_graph_free(&rg.next); return; }
    {   /* [F9b x F8] keep the outgoing generation's keys for td5_roam_route_graph_remap_* */
        int k;
        free(rg.prev_ekey); free(rg.prev_nkey);
        rg.prev_ekey = g.nedge > 0 ? (uint64_t *)malloc((size_t)g.nedge * sizeof(uint64_t)) : NULL;
        rg.prev_nkey = g.nnode > 0 ? (int64_t *)malloc((size_t)g.nnode * sizeof(int64_t)) : NULL;
        rg.prev_ne = rg.prev_ekey ? g.nedge : 0;
        rg.prev_nn = rg.prev_nkey ? g.nnode : 0;
        for (k = 0; k < rg.prev_ne; k++) rg.prev_ekey[k] = g.edge[k].key;
        for (k = 0; k < rg.prev_nn; k++) rg.prev_nkey[k] = g.node[k].key;
    }
    rr_graph_free(&g);
    g = rg.next;
    memset(&rg.next, 0, sizeof rg.next);
    rg.gen++;
    TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH_SWAP gen=%ld tiles=%d edges=%d %.1f km (region %d tiles, %d still queued)", rg.gen,
              g.ntiles, g.nedge, g.km, rg.n, rg.queued);
    if (rt.cur.nwp > 0 && td5_roam_race_state() < TD5_RRACE_COUNTDOWN) {
        const uint32_t h0 = rt.res.hash;
        const int ok0 = rt.res.ok;
        for (i = 0; i < rt.cur.nwp; i++) rr_wp_snap(&rt.cur.wp[i]);
        td5_roam_route_replan();
        if (rg.hash_check && rt.res.ok) {
            rt.map_changed = rg.have_hash && rg.want_hash != rt.res.hash;
            rg.hash_check = 0;
            TD5_LOG_I(LOG_TAG, "ROUTE_LOAD: '%s' planned once mapped: hash=%08X stored=%08X%s", rt.name,
                      (unsigned)rt.res.hash, (unsigned)rg.want_hash, rt.map_changed ? " MAP CHANGED" : " (matches)");
        }
        if (rt.res.ok != ok0 || rt.res.hash != h0)
            TD5_LOG_I(LOG_TAG, "ROUTE_PLAN after the graph swap: ok %d -> %d, hash %08X -> %08X", ok0, rt.res.ok,
                      (unsigned)h0, (unsigned)rt.res.hash);
    }
}

static int rr_graph_sync(void);

static int rr_region_ensure(const char *place)
{
    if (!place || !place[0]) return 0;
    /* [round Y YK] tick-exact: a graph for this place is there; a rebuild in flight is swapped in at its tick by
     * td5_roam_route_graph_sim_tick, not by whichever frame asked first */
    if (rr_graph_sync() && g.ready && strcmp(g.place, place) == 0) return 1;
    rr_region_wait();
    rr_region_swap();
    if (g.ready && strcmp(g.place, place) == 0) return 1;
    rr_region_update(place);
    rr_region_refresh(place);
    rr_region_take_list(place);
    rr_build_into(&rg.next, rg.bplace, rg.blist, rg.nb);
    rg.last_build_ms = td5_plat_time_ms();
    rg.next_ready = 1;
    rr_region_swap();
    return g.ready;
}

void td5_roam_route_graph_begin_async(const char *place)
{
    if (!place || !place[0] || rg.building) return;
    if (g.ready && strcmp(g.place, place) == 0) return;
    rr_region_update(place);
    rr_region_refresh(place);
    rr_region_start_build(place);
}

int  td5_roam_route_graph_building(void) { return rg.building != 0; }
long td5_roam_route_graph_gen(void) { return rg.gen; }
int  td5_roam_route_graph_pending(void) { return rg.queued; }

/* [F9b x F8] An edge / node index of generation from_gen in the current graph: -1 when that key is not in it
 * (or the index was -1), -2 when from_gen is not the previous generation (the caller re-resolves by position). */
int td5_roam_route_graph_remap_edge(long from_gen, int e)
{
    int lo = 0, hi = g.nedge - 1;
    uint64_t key;
    if (from_gen == rg.gen) return e;
    if (from_gen != rg.gen - 1) return -2;
    if (e < 0 || e >= rg.prev_ne) return -1;
    key = rg.prev_ekey[e];
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (g.edge[mid].key == key) return mid;
        if (g.edge[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

int td5_roam_route_graph_remap_node(long from_gen, int n)
{
    if (from_gen == rg.gen) return n;
    if (from_gen != rg.gen - 1) return -2;
    if (n < 0 || n >= rg.prev_nn) return -1;
    return rr_find_node(rg.prev_nkey[n]);
}
int  td5_roam_route_graph_settled(void)
{
    return g.ready && rg.queued == 0 && !rg.building && !rg.next_ready && rr_region_matches_graph();
}

void td5_roam_route_graph_free(void)
{
    rr_region_wait();
    rr_graph_free(&g);
    rr_graph_free(&rg.next);
    rg.next_ready = 0;
    free(rg.t); rg.t = NULL; rg.n = rg.cap = 0;
    free(rg.blist); rg.blist = NULL; rg.nb = 0;
    free(rg.prev_ekey); free(rg.prev_nkey); rg.prev_ekey = NULL; rg.prev_nkey = NULL; rg.prev_ne = rg.prev_nn = 0;
    rg.key = 0;
    rg.hash_check = 0;
}

/* [round Y YK] TD5RE_ROAM_GRAPH_SYNC (default 1): the planner graph the sim reads (traffic edges, cop legs, the AI's
 * route, the sprint route) is adopted at sim ticks: the first one before the session's first tick runs, every rebuild
 * RR_SWAP_TICKS after the tick it started at, waiting for its thread then when it is late. Before, the poll ran per
 * rendered frame by the wall clock and a rebuild was swapped in on the first frame after its thread finished, so the
 * tick traffic and cops first spawned on, and every later graph generation, followed thread timing: two runs of one
 * `roam` row split at sim tick 5 (traffic slot 6), two of `roam-cops` at tick 4 (cop slot 30). 0 = the old rules. */
static int s_rr_sync = -1;
static int rr_graph_sync(void)
{
    if (s_rr_sync < 0) {
        s_rr_sync = td5_env_int("TD5RE_ROAM_GRAPH_SYNC", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: graph_sync: TD5RE_ROAM_GRAPH_SYNC=%d (1 = adopted at sim ticks, %ld after the "
                  "rebuild starts; 0 = when its thread is done)", s_rr_sync, RR_SWAP_TICKS);
    }
    return s_rr_sync;
}

static void rr_sync_wait(const char *why, long tick)
{
    if (rg.building) {
        const uint32_t w0 = td5_plat_time_ms();
        uint32_t w;
        rr_region_wait();
        w = td5_plat_time_ms() - w0;
        rg.waits++;
        if (w > rg.wait_ms_max) rg.wait_ms_max = w;
        if (rg.waits <= 5 || w > 50u)
            TD5_LOG_I(LOG_TAG, "ROUTE_GRAPH: %s at sim tick %ld waited %u ms for the graph thread (waits %ld, longest %u ms)",
                      why, tick, (unsigned)w, rg.waits, (unsigned)rg.wait_ms_max);
    }
}

void td5_roam_route_graph_sim_tick(void)
{
    const char *place;
    const long tick = (long)g_td5.simulation_tick_counter;
    if (!td5_roam_active() || !rr_graph_sync()) return;
    place = td5_roam_route_place();
    if (!place || !place[0]) return;
    if (!g.ready || strcmp(g.place, place) != 0) {
        /* the first graph of the session: there before the first tick runs */
        rr_sync_wait("first graph", tick);
        if (rg.next_ready) rr_region_swap();
        if (!g.ready || strcmp(g.place, place) != 0) rr_region_ensure(place);
        rg.next_poll_tick = tick + RR_POLL_TICKS;
        rg.last_build_tick = tick;
        return;
    }
    if ((rg.building || rg.next_ready) && tick - rg.req_tick >= RR_SWAP_TICKS) {
        rr_sync_wait("rebuild", tick);
        if (rg.next_ready) rr_region_swap();
    }
    if (tick < rg.next_poll_tick || rg.building || rg.next_ready) return;
    rg.next_poll_tick = tick + RR_POLL_TICKS;
    rr_region_update(place);
    rr_region_refresh(place);
    if (rr_region_matches_graph() || rg.present <= 0) return;
    if (rg.queued > 0 && tick - rg.last_build_tick < RR_REBUILD_TICKS) return;
    rr_region_start_build(place);
    rg.req_tick = tick;
    rg.last_build_tick = tick;
}

void td5_roam_route_graph_poll(void)
{
    const char *place;
    uint32_t now;
    if (!td5_roam_active()) return;
    if (rr_graph_sync()) return;   /* [round Y YK] td5_roam_route_graph_sim_tick does it at sim ticks */
    if (rg.next_ready && !rg.building) rr_region_swap();
    now = td5_plat_time_ms();
    if ((int)(now - rg.next_poll_ms) < 0) return;
    rg.next_poll_ms = now + RR_REG_POLL_MS;
    place = td5_roam_route_place();
    rr_region_update(place);
    rr_region_refresh(place);
    if (rg.building || rg.next_ready || rr_region_matches_graph() || rg.present <= 0) return;
    if (rg.queued > 0 && g.ready && (uint32_t)(now - rg.last_build_ms) < RR_REG_REBUILD_MS) return;
    rr_region_start_build(place);
}

/* 1 when the graph covers the tile of a PLACE point (or the point is outside the place: nothing to wait for) */
static int rr_covers(double px, double pz)
{
    const RoamGrid *gr = rr_grid(td5_roam_route_place());
    int tx, tz, lo, hi;
    if (!gr || !g.ready) return 0;
    roam_grid_tile_of(gr, px, pz, &tx, &tz);
    if (!td5_roam_partido_tile_ok(gr, tx, tz)) return 1;
    lo = 0; hi = g.ntiles - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (g.tiles[mid][0] == tx && g.tiles[mid][1] == tz) return 1;
        if (g.tiles[mid][0] < tx || (g.tiles[mid][0] == tx && g.tiles[mid][1] < tz)) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

/* A degree is held as an integer count of 1e-8 deg (1.1 mm). The game runs with a non-default FP
 * rounding mode, so printf / strtod of a double does not round trip; integers do. */
static int64_t rr_to_n(double v) { return (int64_t)floor(v * 1e8 + 0.5); }
static double  rr_from_n(int64_t n) { return (double)n / 1e8; }
static double  rr_canon(double v) { return rr_from_n(rr_to_n(v)); }

/* "-34.92257679" from the integer count of 1e-8 deg */
static void rr_fmt_deg(char *out, size_t cap, double v)
{
    const int64_t n = rr_to_n(v), a = n < 0 ? -n : n;
    snprintf(out, cap, "%s%lld.%08lld", n < 0 ? "-" : "", (long long)(a / 100000000), (long long)(a % 100000000));
}

/* a decimal degree text -> canonical double (8 decimals, the 9th rounds); exact in any FP mode */
static double rr_parse_deg(const char *p)
{
    int neg = 0, nd = 0, round_up = 0;
    int64_t whole = 0, frac = 0, n;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    while (*p >= '0' && *p <= '9') { whole = whole * 10 + (*p - '0'); p++; }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            if (nd < 8) { frac = frac * 10 + (*p - '0'); nd++; }
            else if (nd == 8) { round_up = (*p >= '5'); nd++; }
            p++;
        }
    }
    while (nd < 8) { frac *= 10; nd++; }
    n = whole * 100000000 + frac + (round_up ? 1 : 0);
    return rr_from_n(neg ? -n : n);
}

static void rr_wp_from_latlon(TD5_RouteWp *w, double lat, double lon, int kind)
{
    memset(w, 0, sizeof *w);
    w->lat = rr_canon(lat); w->lon = rr_canon(lon); w->kind = kind;
    td5_roam_route_latlon_to_place(w->lat, w->lon, &w->px, &w->pz);
}

static int rr_wp_snap(TD5_RouteWp *w)
{
    RrSnap s;
    w->snapped = 0;
    if (!rr_snap((double)w->px, (double)w->pz, RR_SNAP_MAX_M, &s)) return 0;
    w->snapped = 1; w->sx = s.x; w->sz = s.z; w->edge_key = g.edge[s.edge].key;
    w->snap_m = s.d / RR_UPM;
    return 1;
}

void td5_roam_route_replan(void)
{
    RrPoly poly = { NULL, NULL, 0, 0 };
    RrERefs refs = { NULL, 0, 0 };
    const RrWpSet *w = &rt.cur;
    const uint32_t t0 = td5_plat_time_ms();
    int i, nlegs, ok_legs = 0;
    rr_result_free();
    if (!g.ready || w->nwp < 2) return;
    nlegs = w->nwp - 1;
    if (w->type == TD5_ROUTE_CIRCUIT && w->wp[w->nwp - 1].kind == TD5_ROUTE_WP_FINISH) nlegs++;
    for (i = 0; i < nlegs; i++) {
        const TD5_RouteWp *a = &w->wp[i], *b = &w->wp[(i + 1) % w->nwp];
        RrSnap sa, sb;
        /* [F9b] a waypoint the region graph does not cover yet: the leg waits for the next swap */
        if (!rr_covers((double)a->px, (double)a->pz) || !rr_covers((double)b->px, (double)b->pz)) break;
        if (!rr_snap((double)a->px, (double)a->pz, RR_SNAP_MAX_M, &sa) ||
            !rr_snap((double)b->px, (double)b->pz, RR_SNAP_MAX_M, &sb)) break;
        if (!rr_plan_leg_rules(&sa, &sb, &poly, &refs, NULL, -1, 0)) break;
        ok_legs++;
    }
    rt.res.legs = nlegs; rt.res.legs_ok = ok_legs; rt.res.ok = (ok_legs == nlegs);
    rt.res.closed = rt.res.ok && w->type == TD5_ROUTE_CIRCUIT && w->wp[w->nwp - 1].kind == TD5_ROUTE_WP_FINISH;
    rt.res.edge = refs.r; rt.res.nedge = refs.n;
    rt.res.px = poly.x; rt.res.pz = poly.z; rt.res.npt = poly.n;
    if (poly.n > 0) {
        int a;
        uint32_t h = 2166136261u;
        rt.res.dist_m = (double *)malloc((size_t)poly.n * sizeof(double));
        if (rt.res.dist_m) {
            rt.res.dist_m[0] = 0.0;
            for (a = 1; a < poly.n; a++) {
                const double dx = poly.x[a] - poly.x[a - 1], dz = poly.z[a] - poly.z[a - 1];
                rt.res.dist_m[a] = rt.res.dist_m[a - 1] + sqrt(dx * dx + dz * dz) / RR_UPM;
            }
            rt.res.length_m = rt.res.dist_m[poly.n - 1];
        }
        for (a = 0; a < refs.n; a++) {
            int b;
            for (b = 0; b < 8; b++) { h ^= (uint32_t)((refs.r[a].key >> (8 * b)) & 0xFF); h *= 16777619u; }
            h ^= (uint32_t)(refs.r[a].dir > 0 ? 1 : 2); h *= 16777619u;
        }
        rt.res.hash = h;
    }
    rt.res.plan_ms = (double)(td5_plat_time_ms() - t0);
    TD5_LOG_I(LOG_TAG, "ROUTE_PLAN: waypoints=%d legs=%d/%d edges=%d length=%.1f m points=%d hash=%08X (%.0f ms)",
              w->nwp, ok_legs, nlegs, rt.res.nedge, rt.res.length_m, rt.res.npt, (unsigned)rt.res.hash, rt.res.plan_ms);
}

void td5_roam_route_reset(void)
{
    rr_result_free();
    memset(&rt.cur, 0, sizeof rt.cur);
    rt.cur.type = TD5_ROUTE_SPRINT; rt.cur.laps = 1;
    rt.nundo = 0;
    rt.name[0] = '\0';
    rt.map_changed = 0;
    rt.loaded_hash = 0;
}

int td5_roam_route_wp_count(void) { return rt.cur.nwp; }
const TD5_RouteWp *td5_roam_route_wp(int i) { return (i >= 0 && i < rt.cur.nwp) ? &rt.cur.wp[i] : NULL; }
const TD5_RouteResult *td5_roam_route_result(void) { return &rt.res; }

/* [HE] The route as DRAWN on the road (td5_roam_route.h). Mariano: "the sprint arrows are doing weird twists on
 * intersections". The planner polyline goes through each junction's connector point, which on a straight crossing is
 * a short sideways jog (or a 7..14 m out-and-back spike, or a step into a divided avenue's median): fine for
 * progress, but a band and chevrons drawn along it zig-zag across the junction. The drawn line is the driver line
 * (rr_driver_line: those jogs dropped), its corners then rounded with a quadratic arc (up to 12 m of tangent, never
 * more than 45% of either leg) sampled every 1.5 m. Rebuilt when the result changes. */
static struct {
    const double *src_x;
    int      src_n;
    uint32_t src_hash;
    double   src_len;
    double  *x, *z, *d;
    int      cap;
    TD5_RouteResult r;
} s_disp;

static int disp_push(int n, double x, double z)
{
    if (n >= s_disp.cap) {
        const int nc = s_disp.cap ? s_disp.cap * 2 : 512;
        double *a = (double *)realloc(s_disp.x, (size_t)nc * sizeof(double));
        double *b, *c;
        if (!a) return n;
        s_disp.x = a;
        b = (double *)realloc(s_disp.z, (size_t)nc * sizeof(double));
        if (!b) return n;
        s_disp.z = b;
        c = (double *)realloc(s_disp.d, (size_t)nc * sizeof(double));
        if (!c) return n;
        s_disp.d = c;
        s_disp.cap = nc;
    }
    if (n > 0 && fabs(s_disp.x[n - 1] - x) < 1.0 && fabs(s_disp.z[n - 1] - z) < 1.0) return n;
    s_disp.x[n] = x; s_disp.z[n] = z;
    return n + 1;
}

const TD5_RouteResult *td5_roam_route_display(void)
{
    const TD5_RouteResult *r = &rt.res;
    double *lx, *lz;
    int m, i, n = 0;
    if (!r->ok || r->npt < 2) return r;
#ifndef TD5RE_RELEASE
    if (td5_env_int("TD5RE_ROAM_ROUTE_DISPLAY_RAW", 0, 0, 1)) return r;   /* DEV A/B: draw the planner polyline */
#endif
    if (s_disp.src_x == r->px && s_disp.src_n == r->npt && s_disp.src_hash == r->hash && s_disp.src_len == r->length_m)
        return &s_disp.r;
    lx = (double *)malloc((size_t)r->npt * sizeof(double));
    lz = (double *)malloc((size_t)r->npt * sizeof(double));
    if (!lx || !lz) { free(lx); free(lz); return r; }
    memcpy(lx, r->px, (size_t)r->npt * sizeof(double));
    memcpy(lz, r->pz, (size_t)r->npt * sizeof(double));
    m = rr_driver_line(&lx, &lz, r->npt);
    for (i = 0; i < m; i++) {
        if (i == 0 || i == m - 1) { n = disp_push(n, lx[i], lz[i]); continue; }
        {
            const double ax = lx[i - 1] - lx[i], az = lz[i - 1] - lz[i], bx = lx[i + 1] - lx[i], bz = lz[i + 1] - lz[i];
            const double la = sqrt(ax * ax + az * az), lb = sqrt(bx * bx + bz * bz);
            double c, th, f;
            int k, ns;
            if (la < 1.0 || lb < 1.0) { n = disp_push(n, lx[i], lz[i]); continue; }
            c = -(ax * bx + az * bz) / (la * lb);              /* cos of the heading change */
            if (c > 1.0) c = 1.0; else if (c < -1.0) c = -1.0;
            th = acos(c);
            if (th < 0.14) { n = disp_push(n, lx[i], lz[i]); continue; }     /* < 8 degrees: keep the vertex */
            f = 12.0 * RR_UPM * tan(0.5 * th);
            if (f > 12.0 * RR_UPM) f = 12.0 * RR_UPM;
            if (f > 0.45 * la) f = 0.45 * la;
            if (f > 0.45 * lb) f = 0.45 * lb;
            {
                const double p0x = lx[i] + ax / la * f, p0z = lz[i] + az / la * f;
                const double p2x = lx[i] + bx / lb * f, p2z = lz[i] + bz / lb * f;
                ns = 1 + (int)(2.0 * f / (1.5 * RR_UPM));
                for (k = 0; k <= ns; k++) {
                    const double t = (double)k / ns, u = 1.0 - t;
                    n = disp_push(n, u * u * p0x + 2.0 * u * t * lx[i] + t * t * p2x, u * u * p0z + 2.0 * u * t * lz[i] + t * t * p2z);
                }
            }
        }
    }
    free(lx); free(lz);
    if (n < 2) return r;
    s_disp.d[0] = 0.0;
    for (i = 1; i < n; i++) s_disp.d[i] = s_disp.d[i - 1] + hypot(s_disp.x[i] - s_disp.x[i - 1], s_disp.z[i] - s_disp.z[i - 1]) / RR_UPM;
    s_disp.r = *r;
    s_disp.r.px = s_disp.x; s_disp.r.pz = s_disp.z; s_disp.r.dist_m = s_disp.d; s_disp.r.npt = n;
    s_disp.r.length_m = s_disp.d[n - 1];
    s_disp.src_x = r->px; s_disp.src_n = r->npt; s_disp.src_hash = r->hash; s_disp.src_len = r->length_m;
    TD5_LOG_I(LOG_TAG, "ROUTE: display line %d points (planner %d, %d after the jog cleanup), %.1f m (planner %.1f m)",
              n, r->npt, m, s_disp.r.length_m, r->length_m);
    return &s_disp.r;
}
int td5_roam_route_type(void) { return rt.cur.type; }
int td5_roam_route_laps(void) { return rt.cur.laps; }
const char *td5_roam_route_current_name(void) { return rt.name; }
int td5_roam_route_map_changed(void) { return rt.map_changed; }

void td5_roam_route_set_type(int type, int laps)
{
    const int t = type == TD5_ROUTE_CIRCUIT ? TD5_ROUTE_CIRCUIT : TD5_ROUTE_SPRINT;
    const int changed = t != rt.cur.type;
    rt.cur.type = t;
    rt.cur.laps = laps < 1 ? 1 : (laps > TD5_ROUTE_MAX_LAPS ? TD5_ROUTE_MAX_LAPS : laps);
    if (changed) td5_roam_route_replan();      /* the laps alone never change the polyline */
}

static void rr_push_undo(void)
{
    if (rt.nundo >= RR_UNDO_MAX) {
        memmove(&rt.undo[0], &rt.undo[1], (RR_UNDO_MAX - 1) * sizeof rt.undo[0]);
        rt.nundo = RR_UNDO_MAX - 1;
    }
    rt.undo[rt.nundo++] = rt.cur;
}

static int rr_ready_for_edit(void)
{
    if (g.ready && strcmp(g.place, td5_roam_route_place()) == 0) return 1;
    return td5_roam_route_graph_ensure(td5_roam_route_place());
}

/* build a snapped waypoint from a place point; 0 when no street is within reach */
static int rr_make_wp(TD5_RouteWp *w, int32_t px, int32_t pz, int kind)
{
    double lat, lon;
    if (!rr_ready_for_edit()) return 0;
    if (!td5_roam_route_place_to_latlon((double)px, (double)pz, &lat, &lon)) return 0;
    rr_wp_from_latlon(w, lat, lon, kind);
    if (!rr_wp_snap(w)) {
        /* [F9b] a point of the place the region graph does not reach yet: kept unsnapped, the region grows
         * round it (td5_roam_route_graph_poll) and the next swap snaps it and plans the route */
        if (!rr_covers((double)w->px, (double)w->pz)) {
            TD5_LOG_I(LOG_TAG, "ROUTE_EDIT: place (%d,%d) is beyond the mapped region: waypoint kept, mapping streets there",
                      (int)px, (int)pz);
            rg.next_poll_ms = 0;
            return 1;
        }
        TD5_LOG_W(LOG_TAG, "ROUTE_EDIT: no street within %.0f m of place (%d,%d)", RR_SNAP_MAX_M, (int)px, (int)pz);
        return 0;
    }
    return 1;
}

static void rr_commit_change(const char *what)
{
    rt.name[0] = '\0';
    rt.map_changed = 0;
    td5_roam_route_replan();
    TD5_LOG_I(LOG_TAG, "ROUTE_EDIT: %s -> %d waypoint(s)", what, rt.cur.nwp);
}

int td5_roam_route_set_start_at(int32_t px, int32_t pz)
{
    TD5_RouteWp w;
    if (!rr_make_wp(&w, px, pz, TD5_ROUTE_WP_START)) return 0;
    rr_push_undo();
    if (rt.cur.nwp > 0 && rt.cur.wp[0].kind == TD5_ROUTE_WP_START) {
        rt.cur.wp[0] = w;
    } else {
        if (rt.cur.nwp >= td5_route_max_pins()) { rt.nundo--; return 0; }
        memmove(&rt.cur.wp[1], &rt.cur.wp[0], (size_t)rt.cur.nwp * sizeof rt.cur.wp[0]);
        rt.cur.wp[0] = w; rt.cur.nwp++;
    }
    rr_commit_change("START");
    return 1;
}

int td5_roam_route_set_finish_at(int32_t px, int32_t pz)
{
    TD5_RouteWp w;
    if (!rr_make_wp(&w, px, pz, TD5_ROUTE_WP_FINISH)) return 0;
    rr_push_undo();
    if (rt.cur.nwp > 0 && rt.cur.wp[rt.cur.nwp - 1].kind == TD5_ROUTE_WP_FINISH) {
        rt.cur.wp[rt.cur.nwp - 1] = w;
    } else {
        if (rt.cur.nwp >= td5_route_max_pins()) { rt.nundo--; return 0; }
        rt.cur.wp[rt.cur.nwp++] = w;
    }
    rr_commit_change("FINISH");
    return 1;
}

/* [round F FB item 4] the planner's pin cap: TD5_ROUTE_MAX_WP (32, the geo map's own limit), or the old 24 */
int td5_route_max_pins(void)
{
    static int logged;
    const int v = td5_env_int("TD5RE_ROUTE_MAX_PINS", TD5_ROUTE_MAX_WP, 24, TD5_ROUTE_MAX_WP);
    if (!logged) {
        logged = 1;
        TD5_LOG_I(LOG_TAG, "ROUTE: max_pins: TD5RE_ROUTE_MAX_PINS=%d (32=the geo map's limit, 24=the old city cap)", v);
    }
    return v;
}

int td5_roam_route_add_at(int32_t px, int32_t pz)
{
    TD5_RouteWp w;
    int at;
    if (rt.cur.nwp == 0) return td5_roam_route_set_start_at(px, pz);   /* the first point is the start */
    if (!rr_make_wp(&w, px, pz, TD5_ROUTE_WP_MID)) return 0;
    if (rt.cur.nwp >= td5_route_max_pins()) return 0;
    rr_push_undo();
    at = rt.cur.nwp;
    if (rt.cur.wp[at - 1].kind == TD5_ROUTE_WP_FINISH) at--;
    memmove(&rt.cur.wp[at + 1], &rt.cur.wp[at], (size_t)(rt.cur.nwp - at) * sizeof rt.cur.wp[0]);
    rt.cur.wp[at] = w; rt.cur.nwp++;
    rr_commit_change("WAYPOINT");
    return 1;
}

int td5_roam_route_move(int idx, int32_t px, int32_t pz)
{
    TD5_RouteWp w;
    if (idx < 0 || idx >= rt.cur.nwp) return 0;
    if (!rr_make_wp(&w, px, pz, rt.cur.wp[idx].kind)) return 0;
    rr_push_undo();
    rt.cur.wp[idx] = w;
    rr_commit_change("MOVE");
    return 1;
}

int td5_roam_route_remove(int idx)
{
    if (idx < 0 || idx >= rt.cur.nwp) return 0;
    rr_push_undo();
    memmove(&rt.cur.wp[idx], &rt.cur.wp[idx + 1], (size_t)(rt.cur.nwp - idx - 1) * sizeof rt.cur.wp[0]);
    rt.cur.nwp--;
    rr_commit_change("REMOVE");
    return 1;
}

int td5_roam_route_undo(void)
{
    if (rt.nundo <= 0) return 0;
    rt.cur = rt.undo[--rt.nundo];
    rr_commit_change("UNDO");
    return 1;
}

int td5_roam_route_clear(void)
{
    if (rt.cur.nwp == 0) return 0;
    rr_push_undo();
    rt.cur.nwp = 0;
    rr_commit_change("CLEAR");
    return 1;
}

int td5_roam_route_pick(double px, double pz, double max_m)
{
    int i, best = -1;
    double bd = max_m * RR_UPM;
    for (i = 0; i < rt.cur.nwp; i++) {
        const double dx = rt.cur.wp[i].px - px, dz = rt.cur.wp[i].pz - pz;
        const double d = sqrt(dx * dx + dz * dz);
        if (d <= bd) { bd = d; best = i; }
    }
    return best;
}

/* ============================================================ save / load ===== */

int td5_roam_route_name_ok(const char *name)
{
    size_t n, i;
    if (!name) return 0;
    n = strlen(name);
    if (n < 1 || n >= TD5_ROUTE_NAME_MAX) return 0;
    for (i = 0; i < n; i++) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int rr_route_path(char *out, size_t cap, const char *name)
{
    char rel[96];
    snprintf(rel, sizeof rel, "routes/%s.json", name);
    return td5_geo_source_path(out, cap, td5_roam_route_place(), rel) != NULL;
}

#ifndef TD5RE_RELEASE
/* DEV: the waypoints + the full ordered edge list to <log dir>roam_route_<what>_<name>.txt, so a
 * save and a later load (another process) can be compared byte for byte. */
static void rr_dump_edges(const char *what, const char *name)
{
    char path[512];
    FILE *f;
    const char *dir = td5_plat_log_dir();
    int i;
    snprintf(path, sizeof path, "%sroam_route_%s_%s.txt", dir ? dir : "", what, name);
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "place=%s type=%d laps=%d waypoints=%d edges=%d length_m=%.1f hash=%08X\n", td5_roam_route_place(),
            rt.cur.type, rt.cur.laps, rt.cur.nwp, rt.res.nedge, rt.res.length_m, (unsigned)rt.res.hash);
    for (i = 0; i < rt.cur.nwp; i++) {
        char la[32], lo[32];
        rr_fmt_deg(la, sizeof la, rt.cur.wp[i].lat); rr_fmt_deg(lo, sizeof lo, rt.cur.wp[i].lon);
        fprintf(f, "wp %d kind=%d lat=%s lon=%s\n", i, rt.cur.wp[i].kind, la, lo);
    }
    for (i = 0; i < rt.res.nedge; i++)
        fprintf(f, "edge %llu dir=%d\n", (unsigned long long)rt.res.edge[i].key, rt.res.edge[i].dir);
    fclose(f);
}
#else
#define rr_dump_edges(w, n) ((void)0)
#endif

int td5_roam_route_save(const char *name)
{
    char path[512], dir[512], *sl;
    char *buf;
    size_t cap, n = 0;
    TD5_File *f;
    int i;
    if (!td5_roam_route_name_ok(name) || rt.cur.nwp < 2) return 0;
    if (!rr_route_path(path, sizeof path, name)) return 0;
    snprintf(dir, sizeof dir, "%s", path);
    sl = strrchr(dir, '/');
    { char *bs = strrchr(dir, '\\'); if (!sl || (bs && bs > sl)) sl = bs; }
    if (sl) { *sl = '\0'; td5_roam_mkdirs(dir); }
    cap = 1024 + (size_t)rt.cur.nwp * 160;
    buf = (char *)malloc(cap);
    if (!buf) return 0;
    n += (size_t)snprintf(buf + n, cap - n,
        "{\n  \"format\": 1,\n  \"place\": \"%s\",\n  \"name\": \"%s\",\n  \"type\": \"%s\",\n  \"laps\": %d,\n"
        "  \"edge_count\": %d,\n  \"edge_hash\": \"%08X\",\n  \"length_m\": %.1f,\n  \"waypoints\": [\n",
        td5_roam_route_place(), name, rt.cur.type == TD5_ROUTE_CIRCUIT ? "circuit" : "sprint", rt.cur.laps,
        rt.res.nedge, (unsigned)rt.res.hash, rt.res.length_m);
    for (i = 0; i < rt.cur.nwp; i++) {
        const TD5_RouteWp *w = &rt.cur.wp[i];
        char la[32], lo[32];
        rr_fmt_deg(la, sizeof la, w->lat); rr_fmt_deg(lo, sizeof lo, w->lon);
        n += (size_t)snprintf(buf + n, cap - n, "    { \"lat\": %s, \"lon\": %s, \"role\": \"%s\" }%s\n",
            la, lo, w->kind == TD5_ROUTE_WP_START ? "start" : (w->kind == TD5_ROUTE_WP_FINISH ? "finish" : "via"),
            i + 1 < rt.cur.nwp ? "," : "");
    }
    n += (size_t)snprintf(buf + n, cap - n, "  ]\n}\n");
    f = td5_plat_file_open(path, "wb");
    if (!f) { free(buf); TD5_LOG_E(LOG_TAG, "ROUTE_SAVE: cannot write %s", path); return 0; }
    td5_plat_file_write(f, buf, n);
    td5_plat_file_close(f);
    free(buf);
    snprintf(rt.name, sizeof rt.name, "%s", name);
    rt.map_changed = 0;
    rr_dump_edges("save", name);
    TD5_LOG_I(LOG_TAG, "ROUTE_SAVE: '%s' waypoints=%d edges=%d length=%.1f m hash=%08X -> %s",
              name, rt.cur.nwp, rt.res.nedge, rt.res.length_m, (unsigned)rt.res.hash, path);
    return 1;
}

int td5_roam_route_load(const char *name)
{
    char path[512];
    TD5_File *f;
    int64_t sz;
    char *txt;
    cJSON *root, *wps, *it;
    RrWpSet set;
    uint32_t want_hash = 0;
    int have_hash = 0, n = 0;
    if (!td5_roam_route_name_ok(name) || !rr_route_path(path, sizeof path, name)) return 0;
    f = td5_plat_file_open(path, "rb");
    if (!f) { TD5_LOG_W(LOG_TAG, "ROUTE_LOAD: '%s' not found (%s)", name, path); return 0; }
    sz = td5_plat_file_size(f);
    if (sz <= 0 || sz > 1024 * 1024) { td5_plat_file_close(f); return 0; }
    txt = (char *)malloc((size_t)sz + 1u);
    if (!txt) { td5_plat_file_close(f); return 0; }
    if (td5_plat_file_read(f, txt, (size_t)sz) != (size_t)sz) { free(txt); td5_plat_file_close(f); return 0; }
    txt[sz] = '\0';
    td5_plat_file_close(f);
    root = cJSON_Parse(txt);
    if (!root) { free(txt); TD5_LOG_W(LOG_TAG, "ROUTE_LOAD: '%s' is not JSON", name); return 0; }
    memset(&set, 0, sizeof set);
    set.type = TD5_ROUTE_SPRINT; set.laps = 1;
    it = cJSON_GetObjectItem(root, "type");
    if (cJSON_IsString(it) && strcmp(it->valuestring, "circuit") == 0) set.type = TD5_ROUTE_CIRCUIT;
    it = cJSON_GetObjectItem(root, "laps");
    if (cJSON_IsNumber(it)) set.laps = it->valueint < 1 ? 1 : (it->valueint > TD5_ROUTE_MAX_LAPS ? TD5_ROUTE_MAX_LAPS : it->valueint);
    it = cJSON_GetObjectItem(root, "edge_hash");
    if (cJSON_IsString(it)) { want_hash = (uint32_t)strtoul(it->valuestring, NULL, 16); have_hash = 1; }
    wps = cJSON_GetObjectItem(root, "waypoints");
    if (cJSON_IsArray(wps)) {
        cJSON *w;
        /* lat / lon are read from the text with strtod: the vendored cJSON number parse is off by up to
         * ~1e-8 on a 8-decimal degree, which would move a waypoint between a save and a load */
        const char *scan = strstr(txt, "\"waypoints\"");
        cJSON_ArrayForEach(w, wps) {
            double rlat = 0.0, rlon = 0.0;
            int have_raw = 0;
            if (scan) {
                const char *a = strstr(scan, "\"lat\"");
                const char *b = a ? strstr(a, "\"lon\"") : NULL;
                const char *ca = a ? strchr(a, ':') : NULL, *cb = b ? strchr(b, ':') : NULL;
                if (ca && cb) { rlat = rr_parse_deg(ca + 1); rlon = rr_parse_deg(cb + 1); have_raw = 1; scan = cb + 1; }
            }
            cJSON *la = cJSON_GetObjectItem(w, "lat"), *lo = cJSON_GetObjectItem(w, "lon"), *ro = cJSON_GetObjectItem(w, "role");
            int kind = TD5_ROUTE_WP_MID;
            if (n >= TD5_ROUTE_MAX_WP || !cJSON_IsNumber(la) || !cJSON_IsNumber(lo)) continue;
            if (cJSON_IsString(ro)) {
                if (strcmp(ro->valuestring, "start") == 0) kind = TD5_ROUTE_WP_START;
                else if (strcmp(ro->valuestring, "finish") == 0) kind = TD5_ROUTE_WP_FINISH;
            }
            rr_wp_from_latlon(&set.wp[n], have_raw ? rlat : la->valuedouble, have_raw ? rlon : lo->valuedouble, kind);
            n++;
        }
    }
    set.nwp = n;
    cJSON_Delete(root);
    free(txt);
    if (n < 2) { TD5_LOG_W(LOG_TAG, "ROUTE_LOAD: '%s' has %d waypoint(s)", name, n); return 0; }
    if (!rr_ready_for_edit()) return 0;
    {
        int i;
        for (i = 0; i < n; i++) rr_wp_snap(&set.wp[i]);
    }
    rt.cur = set; rt.nundo = 0;
    td5_roam_route_replan();
    snprintf(rt.name, sizeof rt.name, "%s", name);
    rt.loaded_hash = want_hash;
    rt.map_changed = have_hash && want_hash != rt.res.hash;
    /* [F9b] a route reaching beyond the mapped region plans after a graph swap: judge its hash then */
    rg.hash_check = 0;
    if (!rt.res.ok) {
        int i, out = 0;
        for (i = 0; i < n; i++) out += !rr_covers((double)set.wp[i].px, (double)set.wp[i].pz);
        if (out) {
            rt.map_changed = 0;
            rg.hash_check = 1; rg.have_hash = have_hash; rg.want_hash = want_hash;
            rg.next_poll_ms = 0;
            TD5_LOG_I(LOG_TAG, "ROUTE_LOAD: '%s' reaches %d waypoint(s) beyond the mapped region: mapping streets", name, out);
            return 1;
        }
    }
    rr_dump_edges("load", name);
    TD5_LOG_I(LOG_TAG, "ROUTE_LOAD: '%s' waypoints=%d edges=%d length=%.1f m hash=%08X stored=%08X%s",
              name, n, rt.res.nedge, rt.res.length_m, (unsigned)rt.res.hash, (unsigned)want_hash,
              rt.map_changed ? " MAP CHANGED" : (have_hash ? " (matches)" : " (no stored hash)"));
    return rt.res.ok;
}

int td5_roam_route_delete_file(const char *name)
{
    char path[512];
    if (!td5_roam_route_name_ok(name) || !rr_route_path(path, sizeof path, name)) return 0;
    return td5_plat_file_delete(path) == 0 || !td5_plat_file_exists(path);
}

static int rr_cmp_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

int td5_roam_route_list(char names[][TD5_ROUTE_NAME_MAX], int max)
{
    int n = 0;
#ifdef _WIN32
    char path[512], pat[560];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char *sl;
    if (!td5_geo_source_path(path, sizeof path, td5_roam_route_place(), "routes/x.json")) return 0;
    sl = strrchr(path, '/');
    { char *bs = strrchr(path, '\\'); if (!sl || (bs && bs > sl)) sl = bs; }
    if (!sl) return 0;
    sl[1] = '\0';
    snprintf(pat, sizeof pat, "%s*.json", path);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        char base[TD5_ROUTE_NAME_MAX];
        size_t len = strlen(fd.cFileName);
        if (len < 6 || len - 5 >= TD5_ROUTE_NAME_MAX) continue;
        memcpy(base, fd.cFileName, len - 5); base[len - 5] = '\0';
        if (!td5_roam_route_name_ok(base)) continue;
        if (n < max) { memcpy(names[n], base, sizeof base); n++; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, (size_t)n, TD5_ROUTE_NAME_MAX, rr_cmp_name);
#else
    (void)names; (void)max;
#endif
    return n;
}

/* [round G GE item 4] how many files of the place's `rel_dir` match `pattern` (e.g. "routes/tt", "*.best") */
int td5_roam_route_count_files(const char *rel_dir, const char *pattern)
{
    int n = 0;
#ifdef _WIN32
    char rel[256], path[512];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(rel, sizeof rel, "%s/%s", rel_dir, pattern);
    if (!td5_geo_source_path(path, sizeof path, td5_roam_route_place(), rel)) return 0;
    h = FindFirstFileA(path, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++; } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    (void)rel_dir; (void)pattern;
#endif
    return n;
}

/* ============================================================ dev test ======== */

#ifndef TD5RE_RELEASE
static int rr_find_edge_key(uint64_t key)
{
    int lo = 0, hi = g.nedge - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (g.edge[mid].key == key) return mid;
        if (g.edge[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

static void rr_mid_of_edge(int e, int32_t *x, int32_t *z)
{
    const int p = g.edge[e].pt0 + g.edge[e].npt / 2;
    *x = g.pt[2 * p]; *z = g.pt[2 * p + 1];
}

/* TD5RE_ROAM_ROUTE_TEST=1 (F5-A): builds the planner graph, plans N random edge-to-edge routes,
 * checks one-way compliance, determinism (plan twice -> same hash) and a save / load round trip,
 * logs the census and exits. TD5RE_ROAM_ROUTE_TEST_N sets the pair count (default 40). */
int td5_roam_route_dev_test(void)
{
    const int N = td5_env_int("TD5RE_ROAM_ROUTE_TEST_N", 40, 2, 2000);
    uint32_t rng = 12345u;
    int i, pairs = 0, planned = 0, bad_oneway = 0, nondet = 0, snapfail = 0, unknown_key = 0;
    int bad_turn = 0, turns = 0;                    /* [roam LG] consecutive edge pairs through a banned turn */
    double time_sum = 0.0;                          /* [roam LG] the routes' time at the limits, seconds   */
    const long fb0 = rr_ban_fallbacks;
    double ratio_sum = 0.0, ratio_max = 0.0, ms_sum = 0.0, ms_max = 0.0, len_sum = 0.0;
    int edges_sum = 0;
    if (td5_env_int("TD5RE_ROAM_ROUTE_TEST", 0, 0, 1) != 1) return 0;
    td5_roam_route_reset();
    if (!td5_roam_route_graph_ensure(td5_roam_route_place())) {
        TD5_LOG_E(LOG_TAG, "ROUTE_TEST: graph build failed");
        return 1;
    }
    for (i = 0; i < N; i++) {
        int32_t ax, az, bx, bz;
        int ea, eb, k;
        double dx, dz, straight;
        rng = rng * 1664525u + 1013904223u; ea = (int)((rng >> 8) % (uint32_t)g.nedge);
        rng = rng * 1664525u + 1013904223u; eb = (int)((rng >> 8) % (uint32_t)g.nedge);
        rr_mid_of_edge(ea, &ax, &az); rr_mid_of_edge(eb, &bx, &bz);
        td5_roam_route_reset();
        if (!td5_roam_route_set_start_at(ax, az) || !td5_roam_route_set_finish_at(bx, bz)) { snapfail++; continue; }
        pairs++;
        dx = (double)(bx - ax); dz = (double)(bz - az);
        straight = sqrt(dx * dx + dz * dz) / RR_UPM;
        if (!rt.res.ok) continue;
        {
            const uint32_t h1 = rt.res.hash;
            planned++;
            ms_sum += rt.res.plan_ms; if (rt.res.plan_ms > ms_max) ms_max = rt.res.plan_ms;
            len_sum += rt.res.length_m; edges_sum += rt.res.nedge;
            if (straight > 50.0) {
                const double r = rt.res.length_m / straight;
                ratio_sum += r; if (r > ratio_max) ratio_max = r;
            }
            for (k = 0; k < rt.res.nedge; k++) {
                const int ei = rr_find_edge_key(rt.res.edge[k].key);
                if (ei < 0) { unknown_key++; continue; }
                if (!rr_allowed(ei, rt.res.edge[k].dir > 0 ? 0 : 1)) bad_oneway++;
                time_sum += g.edge[ei].plen / RR_UPM / (td5_roam_limit_kmh(g.edge[ei].klass, g.edge[ei].maxspeed) / 3.6);
                if (k + 1 < rt.res.nedge) {      /* [roam LG] the turn into the next edge */
                    const int ej = rr_find_edge_key(rt.res.edge[k + 1].key);
                    const int d = rt.res.edge[k].dir > 0 ? 0 : 1, d2 = rt.res.edge[k + 1].dir > 0 ? 0 : 1;
                    if (ej >= 0 && ej != ei && rr_end_node(ei, d) == rr_start_node(ej, d2)) {
                        turns++;
                        if (rr_banned_in(&g, rr_end_node(ei, d), ei * 2 + (d == 0 ? 1 : 0), ej * 2 + d2)) bad_turn++;
                    }
                }
            }
            td5_roam_route_replan();
            if (rt.res.hash != h1) nondet++;
        }
    }
    TD5_LOG_I(LOG_TAG, "ROUTE_TEST: pairs=%d planned=%d snapfail=%d oneway_violations=%d unknown_keys=%d nondeterministic=%d "
              "mean_len=%.0f m mean_edges=%.1f detour mean=%.2f max=%.2f plan ms mean=%.2f max=%.0f",
              pairs, planned, snapfail, bad_oneway, unknown_key, nondet,
              planned ? len_sum / planned : 0.0, planned ? (double)edges_sum / planned : 0.0,
              planned ? ratio_sum / planned : 0.0, ratio_max, planned ? ms_sum / planned : 0.0, ms_max);
    TD5_LOG_I(LOG_TAG, "ROUTE_TEST: rules: costs %s | mean time at the limits %.1f s | turns %d, through a banned turn %d, "
              "legs planned without the bans %ld | restrictions %d matched %d (via way %d) outside %d no-node %d via-way-chain %d "
              "no-pair %d, banned turns %d, one-pair geometry agrees %d differs %d, skipped (geometry disagrees) %d, filtered %d",
              g.time_cost ? "TIME" : "DISTANCE", planned ? time_sum / planned : 0.0,
              turns, bad_turn, rr_ban_fallbacks - fb0, g.rc.loaded, g.rc.matched, g.rc.matched_via_way, g.rc.outside,
              g.rc.no_node, g.rc.via_way_chain, g.rc.no_pair, g.rc.bans, g.rc.geom_agree, g.rc.geom_differ, g.rc.geom_skipped,
              g.rc.filtered);
    /* connected components of the undirected edge graph */
    {
        int *comp = (int *)calloc((size_t)g.nnode, sizeof(int)), *stack = (int *)malloc((size_t)g.nnode * sizeof(int));
        int ncomp = 0, big = 0, n_in_big = 0, nn;
        if (comp && stack) {
            for (nn = 0; nn < g.nnode; nn++) {
                int sp = 0, count = 0;
                if (comp[nn]) continue;
                comp[nn] = ++ncomp; stack[sp++] = nn;
                while (sp > 0) {
                    const int cur = stack[--sp];
                    int q;
                    count++;
                    for (q = 0; q < g.node[cur].ninc; q++) {
                        const int inc = g.inc[g.node[cur].first + q];
                        const int other = g.edge[inc >> 1].node[(inc & 1) ^ 1];
                        if (!comp[other]) { comp[other] = ncomp; stack[sp++] = other; }
                    }
                }
                if (count > n_in_big) { n_in_big = count; big = ncomp; }
            }
            TD5_LOG_I(LOG_TAG, "ROUTE_TEST: graph components=%d largest=%d of %d nodes (id %d)", ncomp, n_in_big, g.nnode, big);
        }
        free(comp); free(stack);
    }
    /* save / load round trip: 3 waypoints */
    {
        int32_t x[3], z[3];
        uint32_t h0;
        int n0, ok = 0;
        rr_mid_of_edge(g.nedge / 7, &x[0], &z[0]);
        rr_mid_of_edge(g.nedge / 2, &x[1], &z[1]);
        rr_mid_of_edge(g.nedge - g.nedge / 5, &x[2], &z[2]);
        td5_roam_route_reset();
        td5_roam_route_set_start_at(x[0], z[0]);
        td5_roam_route_add_at(x[1], z[1]);
        td5_roam_route_set_finish_at(x[2], z[2]);
        h0 = rt.res.hash; n0 = rt.res.nedge;
        if (td5_roam_route_save("zz_devtest")) {
            td5_roam_route_reset();
            if (td5_roam_route_load("zz_devtest") && rt.res.hash == h0 && rt.res.nedge == n0 && !rt.map_changed) ok = 1;
            td5_roam_route_delete_file("zz_devtest");
        }
        TD5_LOG_I(LOG_TAG, "ROUTE_TEST: save/load round trip %s (edges %d hash %08X)", ok ? "PASS" : "FAIL", n0, (unsigned)h0);
    }
    return 1;
}
#endif

/* ============================================================ [F8] graph view ===
 * Read-only access to the planner graph for the ambient traffic (td5_roam_traffic.c): the
 * same directed street graph the A* walks, one-way included. Pointers stay valid until the
 * graph is freed (session end). */

int td5_roam_route_graph_nedge(void) { return g.ready ? g.nedge : 0; }
int td5_roam_route_graph_nnode(void) { return g.ready ? g.nnode : 0; }

int td5_roam_route_graph_edge_view(int e, TD5_RouteGEdge *out)
{
    const RrEdge *ed;
    if (!g.ready || e < 0 || e >= g.nedge || !out) return 0;
    ed = &g.edge[e];
    out->key = ed->key;
    out->node[0] = ed->node[0]; out->node[1] = ed->node[1];
    out->pt = g.pt + 2 * ed->pt0;
    out->cum = g.cum + ed->pt0;
    out->npt = ed->npt;
    out->plen = ed->plen;
    out->oneway = ed->oneway;
    out->oneway_rb = ed->rb_dir;
    out->klass = ed->klass; out->lanes = ed->lanes; out->flags = ed->flags;
    out->maxspeed = ed->maxspeed;
    return 1;
}

int td5_roam_route_graph_node_view(int n, TD5_RouteGNode *out)
{
    const RrNode *nd;
    if (!g.ready || n < 0 || n >= g.nnode || !out) return 0;
    nd = &g.node[n];
    out->key = nd->key; out->x = nd->x; out->z = nd->z;
    out->inc = g.inc + nd->first; out->ninc = nd->ninc;
    return 1;
}

int td5_roam_route_graph_snap_edge(double px, double pz, double max_m, int *edge, double *along, double *dist_m)
{
    RrSnap s;
    if (!rr_snap(px, pz, max_m, &s)) return 0;
    if (edge) *edge = s.edge;
    if (along) *along = s.along;
    if (dist_m) *dist_m = s.d / RR_UPM;
    return 1;
}

int td5_roam_route_graph_signal(int64_t key, int16_t *bear, uint64_t *ekey, int cap)
{
    int lo = 0, hi = g.nsig - 1;
    if (!g.ready) return 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (g.sig[mid].key == key) {
            const RrSig *sg = &g.sig[mid];
            int a, n = sg->narm < cap ? sg->narm : cap;
            for (a = 0; a < n; a++) { if (bear) bear[a] = sg->bear[a]; if (ekey) ekey[a] = sg->ekey[a]; }
            return n > 0 ? n : 1;          /* signalised even with no arm record */
        }
        if (g.sig[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

int td5_roam_route_graph_nsignal(void) { return g.ready ? g.nsig : 0; }

/* [F10] edge index of a key (the edges are sorted by key), -1 when unknown */
int td5_roam_route_graph_edge_index(uint64_t key)
{
    int lo = 0, hi = g.nedge - 1;
    if (!g.ready) return -1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (g.edge[mid].key == key) return mid;
        if (g.edge[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}
