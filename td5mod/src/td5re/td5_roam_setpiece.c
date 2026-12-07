/**
 * td5_roam_setpiece.c -- GEO FREE ROAM: the shipped SET PIECES in the city's parks (PORT-ONLY, round F FE feature 3).
 * Rule and contract: td5_roam_setpiece.h. No file-scope mutable state (the stream worker builds tiles with it).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "td5_trackgen_internal.h"   /* TG_Buf, TD5_TG_PREFAB_N, tg_prefab_half_width / _depth, tg_prefab_name */
#include "td5_tg_geo_bld.h"          /* tg_prefab_write_piece, tg_prefab_city_ok                               */
#include "td5_geo_buildings.h"       /* td5_geob_point_in_ring                                                 */
#include "td5_config.h"
#include "td5_platform.h"
#include "td5_roam_scenery.h"
#include "td5_roam_setpiece.h"

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "roam"

#define SP_UPM      430.0
#define SP_MIN_M2   1200.0
#define SP_MARGIN   (3.0 * SP_UPM)       /* clear ring round a piece inside the park                 */
#define SP_STEP     (3.0 * SP_UPM)       /* the spot grid                                             */
#define SP_TREE_PAD (1.5 * SP_UPM)       /* trees keep this far off a piece                            */
#define SP_GRID_MAX 1500                 /* grid points tried per yaw (a 115 m park at 3 m; coarser past it) */
#define SP_PI       3.14159265358979323846

int td5_roam_setpiece_enabled(void) { return td5_env_int("TD5RE_ROAM_SETPIECES", 1, 0, 1); }

static unsigned int sp_hash(double id)
{
    unsigned long long v;
    unsigned int h = 2166136261u;
    int k;
    memcpy(&v, &id, sizeof v);
    for (k = 0; k < 8; k++) { h ^= (unsigned int)((v >> (8 * k)) & 0xFFu); h *= 16777619u; }
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h;
}

static double sp_seg_dist(double px, double pz, double ax, double az, double bx, double bz)
{
    const double ex = bx - ax, ez = bz - az, L2 = ex * ex + ez * ez;
    double t = L2 > 1e-9 ? ((px - ax) * ex + (pz - az) * ez) / L2 : 0.0;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return hypot(px - (ax + ex * t), pz - (az + ez * t));
}

/* the polygon's minimum-area-box axis angle (radians), over its edges (n <= 48) */
static double sp_axis(const double *x, const double *z, int n)
{
    double best = 1e300, ang = 0.0;
    int i, j;
    for (i = 0; i < n; i++) {
        const int i2 = (i + 1) % n;
        double ux = x[i2] - x[i], uz = z[i2] - z[i], L = hypot(ux, uz), a0 = 1e300, a1 = -1e300, b0 = 1e300, b1 = -1e300;
        if (L < 1e-6) continue;
        ux /= L; uz /= L;
        for (j = 0; j < n; j++) {
            const double a = x[j] * ux + z[j] * uz, b = -x[j] * uz + z[j] * ux;
            if (a < a0) a0 = a;
            if (a > a1) a1 = a;
            if (b < b0) b0 = b;
            if (b > b1) b1 = b;
        }
        if ((a1 - a0) * (b1 - b0) < best - 1e-6) { best = (a1 - a0) * (b1 - b0); ang = atan2(uz, ux); }
    }
    return ang;
}

/* the 4 corners of a piece footprint (half hx along local x, hz along local z, + pad) at (ox, oz), yaw (ca, sa):
 * tg_write_prefab_mesh's rotation, w = o + (lx ca - lz sa, lx sa + lz ca) */
static void sp_rect(double ox, double oz, double ca, double sa, double hx, double hz, double pad, double *x, double *z)
{
    static const double sx[4] = { -1, 1, 1, -1 }, sz[4] = { -1, -1, 1, 1 };
    int k;
    for (k = 0; k < 4; k++) {
        const double lx = sx[k] * (hx + pad), lz = sz[k] * (hz + pad);
        x[k] = ox + lx * ca - lz * sa;
        z[k] = oz + lx * sa + lz * ca;
    }
}

static int sp_pt_in_quad(const double *x, const double *z, double px, double pz)
{
    int k, pos = 0, neg = 0;
    for (k = 0; k < 4; k++) {
        const int k2 = (k + 1) % 4;
        const double c = (x[k2] - x[k]) * (pz - z[k]) - (z[k2] - z[k]) * (px - x[k]);
        if (c > 0) pos = 1; else if (c < 0) neg = 1;
    }
    return !(pos && neg);
}

/* the footprint stands inside the park: every corner inside, no outline vertex inside the footprint, no outline edge
 * crossing a footprint edge; returns the clearance (smallest corner / mid-edge distance to the outline), < 0 = no */
static double sp_fit(const double *rx, const double *rz, int n, const double *x, const double *z)
{
    double cl = 1e300;
    int k, j;
    for (k = 0; k < 4; k++) if (!td5_geob_point_in_ring(rx, rz, n, x[k], z[k])) return -1.0;
    for (j = 0; j < n; j++) if (sp_pt_in_quad(x, z, rx[j], rz[j])) return -1.0;
    for (k = 0; k < 4; k++) {
        const int k2 = (k + 1) % 4;
        const double mx = 0.5 * (x[k] + x[k2]), mz = 0.5 * (z[k] + z[k2]);
        for (j = 0; j < n; j++) {
            const int j2 = (j + 1) % n;
            const double d1 = sp_seg_dist(x[k], z[k], rx[j], rz[j], rx[j2], rz[j2]);
            const double d2 = sp_seg_dist(mx, mz, rx[j], rz[j], rx[j2], rz[j2]);
            if (d1 < cl) cl = d1;
            if (d2 < cl) cl = d2;
        }
    }
    return cl;
}

/* [round G GC item 4] one grid spot of the best-first search */
typedef struct { double cl, gx, gz, ca, sa; int idx; } SpCand;
static int sp_cand_cmp(const void *a, const void *b)
{
    const SpCand *p = (const SpCand *)a, *q = (const SpCand *)b;
    if (p->cl > q->cl) return -1;
    if (p->cl < q->cl) return 1;
    return p->idx - q->idx;
}

int td5_roam_setpiece_area(TG_TileCtx *c, double area_id, double area_m2, const double *rx, const double *rz, int n,
                           TD5_RoamSpBlockFn blocked, void *u, TD5_RoamSetpieceStats *st, double rect[8], double bare[8])
{
    const unsigned int h = sp_hash(area_id);
    /* [round G GC item 4] Mariano 2026-12-06: a set piece in EVERY park with room (100); 35 = round F FE's one in three */
    const int pct = td5_env_int("TD5RE_ROAM_SETPIECE_PCT", 100, 0, 100);
    int pool[TD5_TG_PREFAB_N], np = 0, i, pi;
    double step = SP_STEP;
    double x0 = rx[0], x1 = rx[0], z0 = rz[0], z1 = rz[0];
    const double axis = sp_axis(rx, rz, n);
    st->parks++;
    if (area_m2 < SP_MIN_M2 || n < 3) return 0;
    st->eligible++;
    if ((int)(h % 100u) >= pct) return 0;
    st->gated++;
    {   /* [round G GC2 item 8] DEV: TD5RE_ROAM_SETPIECE_ONLY=<prefab name> = the pool is that one piece (frames of a
         * candidate standing in real parks) */
        const char *only = getenv("TD5RE_ROAM_SETPIECE_ONLY");
        for (i = 0; i < TD5_TG_PREFAB_N; i++)
            if (tg_prefab_city_ok(i) && (!only || !*only || strcmp(tg_prefab_name(i), only) == 0)) pool[np++] = i;
    }
    if (np == 0) { st->no_fit++; return 0; }
    for (i = 1; i < n; i++) {
        if (rx[i] < x0) x0 = rx[i];
        if (rx[i] > x1) x1 = rx[i];
        if (rz[i] < z0) z0 = rz[i];
        if (rz[i] > z1) z1 = rz[i];
    }
    {   /* a big park: a coarser grid, so every row of it is tried (no raster-order bias) */
        double stp = SP_STEP;
        while (((x1 - x0) / stp) * ((z1 - z0) / stp) > (double)SP_GRID_MAX) stp *= 1.25;
        step = stp;
    }
    {
        /* every pool piece's best spot, then the tg_prefab_fit choice: the pieces within 25 % of the biggest footprint
         * that fits are the candidates, the park's hash picks one (a big park gets a grand piece, a small one a small) */
        double sbest[TD5_TG_PREFAB_N], sx[TD5_TG_PREFAB_N], sz[TD5_TG_PREFAB_N], sca[TD5_TG_PREFAB_N], ssa[TD5_TG_PREFAB_N];
        double amax = 0.0;
        int nc = 0, pick, chosen = -1;
        SpCand *cand = (SpCand *)malloc((size_t)(2 * SP_GRID_MAX) * sizeof(SpCand));   /* [round G GC item 4] best-first */
        uint64_t us_score = 0, us_test = 0, tq;   /* [round G GC item 4] where the search spends its time */
        long n_score = 0, n_test = 0;
        for (pi = 0; pi < np; pi++) {
            const int pf = pool[pi];
            const double hx = tg_prefab_half_width(pf), hz = tg_prefab_half_depth(pf);
            double best = -1.0, bx = 0.0, bz = 0.0, bca = 1.0, bsa = 0.0;
            int q;
            sbest[pi] = -1.0;
            if (!(hx > 0.0) || !(hz > 0.0)) continue;
            if (td5_env_int("TD5RE_ROAM_SETPIECE_BESTFIRST", 1, 0, 1) && cand) {
                /* [round G GC item 4] the same choice, cheaper: every grid spot's clearance first (cheap), then the
                 * blocked / road tests (expensive: every footway, building and plaza item of the 3x3) best-first,
                 * stopping at the first that passes. The scan below keeps the spot of greatest clearance that passes,
                 * the earliest in scan order among equals: so does this order (clearance down, scan index up). With
                 * every park hosting a piece the scan cost up to 1.4 s on a tile; =0 = the scan. */
                int ncand = 0, ci;
                tq = td5_plat_time_us();
                for (q = 0; q < 2; q++) {
                    const double yaw = axis + (double)q * (SP_PI * 0.5) + (double)((h >> 4) & 1u) * SP_PI;
                    const double ca = cos(yaw), sa = sin(yaw);
                    double gx, gz;
                    int ng = 0;
                    for (gz = z0 + step * 0.5; gz < z1 && ng < SP_GRID_MAX; gz += step)
                        for (gx = x0 + step * 0.5; gx < x1 && ng < SP_GRID_MAX; gx += step) {
                            double x[4], z[4], cl;
                            ng++;
                            if (!td5_geob_point_in_ring(rx, rz, n, gx, gz)) continue;
                            sp_rect(gx, gz, ca, sa, hx, hz, SP_MARGIN, x, z);
                            cl = sp_fit(rx, rz, n, x, z);
                            if (cl <= -1.0) continue;
                            cand[ncand].cl = cl; cand[ncand].gx = gx; cand[ncand].gz = gz; cand[ncand].ca = ca; cand[ncand].sa = sa;
                            cand[ncand].idx = ncand;
                            ncand++;
                        }
                }
                qsort(cand, (size_t)ncand, sizeof cand[0], sp_cand_cmp);
                n_score += ncand;
                us_score += td5_plat_time_us() - tq;
                tq = td5_plat_time_us();
                for (ci = 0; ci < ncand; ci++) {
                    double x[4], z[4];
                    const SpCand *k = &cand[ci];
                    n_test++;
                    sp_rect(k->gx, k->gz, k->ca, k->sa, hx, hz, SP_MARGIN, x, z);
                    if (blocked && blocked(u, x, z)) continue;
                    sp_rect(k->gx, k->gz, k->ca, k->sa, hx, hz, 0.0, x, z);
                    if (roam_ctx_on_road(c, x, z, 4)) continue;
                    best = k->cl; bx = k->gx; bz = k->gz; bca = k->ca; bsa = k->sa;
                    break;
                }
                us_test += td5_plat_time_us() - tq;
            } else
            for (q = 0; q < 2; q++) {           /* a rectangle fits the same turned 180 deg: two yaws, the flip by the hash */
                const double yaw = axis + (double)q * (SP_PI * 0.5) + (double)((h >> 4) & 1u) * SP_PI;
                const double ca = cos(yaw), sa = sin(yaw);
                double gx, gz;
                int ng = 0;
                for (gz = z0 + step * 0.5; gz < z1 && ng < SP_GRID_MAX; gz += step)
                    for (gx = x0 + step * 0.5; gx < x1 && ng < SP_GRID_MAX; gx += step) {
                        double x[4], z[4], cl;
                        ng++;
                        if (!td5_geob_point_in_ring(rx, rz, n, gx, gz)) continue;
                        sp_rect(gx, gz, ca, sa, hx, hz, SP_MARGIN, x, z);
                        cl = sp_fit(rx, rz, n, x, z);
                        if (cl <= best) continue;
                        if (blocked && blocked(u, x, z)) continue;          /* footways / plaza items / buildings: the margin too */
                        sp_rect(gx, gz, ca, sa, hx, hz, 0.0, x, z);
                        if (roam_ctx_on_road(c, x, z, 4)) continue;
                        best = cl; bx = gx; bz = gz; bca = ca; bsa = sa;
                    }
            }
            if (best < 0.0) continue;
            sbest[pi] = best; sx[pi] = bx; sz[pi] = bz; sca[pi] = bca; ssa[pi] = bsa;
            if (4.0 * hx * hz > amax) amax = 4.0 * hx * hz;
        }
        for (pi = 0; pi < np; pi++)
            if (sbest[pi] >= 0.0 && 4.0 * tg_prefab_half_width(pool[pi]) * tg_prefab_half_depth(pool[pi]) >= 0.75 * amax) nc++;
        if (nc > 0) {
            int hash_pick = -1;
            pick = (int)((h >> 8) % (unsigned)nc);
            for (pi = 0; pi < np && hash_pick < 0; pi++)
                if (sbest[pi] >= 0.0 && 4.0 * tg_prefab_half_width(pool[pi]) * tg_prefab_half_depth(pool[pi]) >= 0.75 * amax && pick-- == 0)
                    hash_pick = pi;
            chosen = hash_pick;
            if (td5_env_int("TD5RE_ROAM_SETPIECE_SPREAD", 1, 0, 1)) {
                /* [round G GC2 item 8] SPREAD: with 12 kinds, neighbouring parks should not repeat one when another fits.
                 * The pool order is rotated by the park's world cell (200 m) ((3 cx + 7 cz) mod n: two cells that touch
                 * start from different kinds), and a kind this tile already stamped is passed over while another
                 * fits. Every input is the park's own (centroid, area id) and this tile's earlier parks, so a tile
                 * builds the same on any thread, in any order. TD5RE_ROAM_SETPIECE_SPREAD=0: the hash pick. */
                int tx, tz, k, best = -1, best_used = 2, best_rank = 1 << 30;
                int32_t ox, oz;
                double mx = 0.0, mz = 0.0;
                long long cx, cz;
                int rot;
                /* [round G GC2 item 8] any kind that fits and passes the audit (orchestrator 2026-12-07: a small piece reads
                 * fine on a big lawn; variety, not grandeur, is the goal). TD5RE_ROAM_SETPIECE_SPREAD_CLASS = the smallest
                 * share of the biggest fitting footprint a kind may have: 0 (default) = every kind that fits; 75 = FE's
                 * size class. With 13 kinds (prime) the cell rotation 3 cx + 7 cz gives touching cells, diagonals
                 * included, different first choices. */
                const double cls = td5_env_int("TD5RE_ROAM_SETPIECE_SPREAD_CLASS", 0, 0, 100) / 100.0;
                roam_ctx_origin(c, &tx, &tz, &ox, &oz);
                for (k = 0; k < n; k++) { mx += rx[k]; mz += rz[k]; }
                mx = mx / n + (double)ox; mz = mz / n + (double)oz;
                {   /* the spread's world cell, m (TD5RE_ROAM_SETPIECE_SPREAD_CELL_M; 200 measured: all 13 kinds, none over 7 of 40 parks) */
                    const double cell = (double)td5_env_int("TD5RE_ROAM_SETPIECE_SPREAD_CELL_M", 200, 100, 2000) * SP_UPM;
                    cx = (long long)floor(mx / cell); cz = (long long)floor(mz / cell);
                }
                rot = (int)((((3 * cx + 7 * cz) % np) + np) % np);
                for (pi = 0; pi < np; pi++) {
                    const int pf2 = pool[pi];
                    int used, rank;
                    if (!(sbest[pi] >= 0.0 && 4.0 * tg_prefab_half_width(pf2) * tg_prefab_half_depth(pf2) >= cls * amax)) continue;
                    used = (pf2 < 48 && st->by_piece[pf2] > 0) ? 1 : 0;
                    rank = (pi - rot + np) % np;
                    if (used < best_used || (used == best_used && rank < best_rank)) { best = pi; best_used = used; best_rank = rank; }
                }
                if (best >= 0) {
                    if (best != hash_pick) st->spread_moved++;
                    chosen = best;
                }
            }
        }
        if (chosen >= 0) {
            const int pf = pool[chosen];
            const double hx = tg_prefab_half_width(pf), hz = tg_prefab_half_depth(pf);
            const double best = sbest[chosen], bx = sx[chosen], bz = sz[chosen];
            double bca = sca[chosen], bsa = ssa[chosen];
            {   /* [round F FE feature 4] THE FACING RULE: a shipped piece faces its street with local -Z (td5_tg_prefab.c
                 * tg_prefab_place stands it on the road's normal with local +Z away from the road). Of the two flips that
                 * fit the same, the one whose -Z meets the nearest street; TD5RE_ROAM_SETPIECE_FACING=0: the hash flip. */
                int edge = -1, side = 1;
                double along = 0.0, lat = 0.0;
                RoamFrame f;
                if (td5_env_flag_on("TD5RE_ROAM_SETPIECE_FACING")
                    && roam_nearest_edge(c, bx, bz, 200.0 * SP_UPM, &edge, &side, &along, &lat)
                    && roam_edge_frame(c, edge, side, along, &f)) {
                    const double dx = f.px - bx, dz = f.pz - bz;
                    if (bsa * dx - bca * dz < 0.0) { bca = -bca; bsa = -bsa; st->turned++; }   /* local -Z = (sa, -ca) */
                    st->faced++;
                }
            }
            double x[4], z[4], oy = 1e300, y;
            int k;
            TG_Buf *b;
            sp_rect(bx, bz, bca, bsa, hx, hz, 0.0, x, z);
            for (k = 0; k < 5; k++) {          /* the lowest of the lawn / ground under the corners and the centre */
                const double px = k < 4 ? x[k] : bx, pz = k < 4 ? z[k] : bz;
                if (!roam_ctx_lawn_y(c, px, pz, &y)) y = roam_ctx_drawn_ground(c, px, pz);
                if (y < oy) oy = y;
            }
            b = (TG_Buf *)roam_ctx_mesh_begin(c, roam_ctx_sb_of(c, bx, bz));
            free(cand); cand = NULL;
            if (!b) return -1;
            if (!tg_prefab_write_piece_park(b, pf, bx, oy, bz, bca, bsa) || b->oom) return -1;
            st->placed++;
            if (pf < 48) st->by_piece[pf]++;
            sp_rect(bx, bz, bca, bsa, hx, hz, 0.0, x, z);
            for (k = 0; k < 4; k++) { bare[k] = x[k]; bare[4 + k] = z[k]; }
            sp_rect(bx, bz, bca, bsa, hx, hz, SP_TREE_PAD, x, z);
            for (k = 0; k < 4; k++) { rect[k] = x[k]; rect[4 + k] = z[k]; }
            {
                int tx, tz; int32_t ox, oz;
                roam_ctx_origin(c, &tx, &tz, &ox, &oz);
                TD5_LOG_I(LOG_TAG, "[ROAM SETPIECE] tile %d,%d park %.0f (%.0f m2) -> %s at place (%.0f,%.0f) yaw %.0f deg, "
                          "clearance %.1f m, %d candidate(s); search %d piece(s) score %ld spots %.1f ms, tested %ld %.1f ms",
                          tx, tz, area_id, area_m2, tg_prefab_name(pf), bx + (double)ox,
                          bz + (double)oz, atan2(bsa, bca) * 180.0 / SP_PI, (best + SP_MARGIN) / SP_UPM, nc, np, n_score,
                          (double)us_score / 1000.0, n_test, (double)us_test / 1000.0);
            }
            return 1;
        }
        free(cand);
        {
            int tx, tz; int32_t ox, oz;
            roam_ctx_origin(c, &tx, &tz, &ox, &oz);
            TD5_LOG_I(LOG_TAG, "[ROAM SETPIECE] tile %d,%d park %.0f (%.0f m2): no spot; search %d piece(s) score %ld spots %.1f ms, "
                      "tested %ld %.1f ms", tx, tz, area_id, area_m2, np, n_score, (double)us_score / 1000.0, n_test,
                      (double)us_test / 1000.0);
        }
    }
    st->no_fit++;
    return 0;
}
