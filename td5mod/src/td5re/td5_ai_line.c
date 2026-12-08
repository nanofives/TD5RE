/* ========================================================================
 * td5_ai_line.c -- SMART racing line (PORT-ONLY, round Z ZC)
 *
 * See td5_ai_line.h for the contract. History: the line and the sqrt(R) corner
 * cap were written for the DRIVER model (td5_ai_driver.c C2+C3, 2026-08-19),
 * which was opt-in because one Newcastle corner (span 744) spun or stalled on a
 * knife-edge RREF. Measured cause (round Z ZC): DRIVER added the line offset,
 * in TRACK units, to an aim point in 24.8 WORLD units, so the car steered 1/256
 * of the offset: it drove the road centre while its corner speed came from the
 * WIDER line's radius. Every corner was entered faster than its driven radius
 * allowed, and whether a marginal corner held depended on where in the corner
 * the overspeed landed. Here the line is the path SMART actually aims at, the
 * radius is the radius of that path, and the speed at a span is planned
 * backwards from every corner ahead (braking distance), not read at the span.
 *
 * Knobs (read at race init):
 *   TD5RE_AI_SMART_LINE          1 = on (default), 0 = off (SMART as before)
 *   TD5RE_AI_SMART_LINE_TRACKS   comma list of tracks the line runs on ("5",
 *                                "0r" = reverse), "all" (the default since
 *                                round G GC), or "shiplist" = the round F FF
 *                                measured list k_line_tracks_shiplist below
 *   TD5RE_AI_SMART_LINE_EXCLUDE  comma list of tracks kept off on top of that
 *                                (default k_line_exclude_default, "none" = none)
 *   TD5RE_AI_SMART_LINE_SPEED    0 = the line speed is an extra cap on top of
 *                                SMART's own corner slow-in (default), 1 = it
 *                                replaces the authored coast gate and the slow-in
 *                                (measured worse: overspeed into hairpins), 2 = off
 *   TD5RE_AI_SMART_LINE_AIM      1 = SMART aims at the line (default), 0 = not
 *   TD5RE_AI_SMART_LINE_RREF     radius (track units) where the line allows the
 *                                authored full speed 1024 u/t (default 80000 since
 *                                round F FF; 34000 before: it allowed ~960 u/t at
 *                                R 30000, where the cars slide at ~620 (Jarash 229),
 *                                so the planned speed almost never capped anything)
 *   TD5RE_AI_SMART_LINE_BRAKE    braking decel, 1/100 units/tick^2
 *   TD5RE_AI_SMART_LINE_FLOOR    planned-speed floor, units/tick
 *   TD5RE_AI_SMART_LINE_MARGIN   rail margin, % of the road width
 *   TD5RE_AI_SMART_LINE_MARGIN_ABS  rail margin floor, track units
 *   TD5RE_AI_SMART_LINE_RLO      below this line radius the line blends back
 *                                to the route line (0 = never)
 *   TD5RE_AI_SMART_LINE_ITERS    relaxation iterations
 *   TD5RE_AI_SMART_LINE_MODE     1 = minimum curvature (default), 0 = the DRIVER
 *                                taut string (neighbour midpoint = shortest path)
 *   TD5RE_AI_SMART_LINE_SAG      pursuit-cut inside margin, % of the aim chord
 *                                sagitta L^2/(8R) (0 = off)
 *   TD5RE_AI_SMART_LINE_DEV      max deviation from the authored route line, %
 *                                of the road width (100 = unbounded)
 *   TD5RE_AI_SMART_LINE_PAD      spans over which the line returns to the
 *                                authored line at a lane-count / width jump
 *                                (fork, merge, TD6 plaza gate); 0 = off
 *   TD5RE_AI_SMART_LINE_SPEED_S  [round H HB] configs the two speed rules below (KAVG, AUTH_ACCEL) apply to
 *                                (default k_line_speed_s_default = "26,34"; "all", "none"); every other
 *                                config plans its speed exactly as before round H
 *   TD5RE_AI_SMART_LINE_KAVG     [round H HB] the speed comes from the line's curvature averaged over
 *                                +-K spans (the aim chord the car steers through), default 4; 0 = the
 *                                3-point radius at the span (before round H).
 *                                TD5RE_AI_SMART_LINE_KAVG_MODE 1 = median (default), 0 = mean, 2 = median in the pads only
 *   TD5RE_AI_SMART_LINE_AUTH_ACCEL  [round H HB] % of the authored corner accel (route byte 2 on the
 *                                authored line, p50 over >= 100 corner spans) the line may corner at when
 *                                that is above RREF's, default 125 (TD6 tracks: RREF 41k-73k, TD5 tracks
 *                                unchanged); 0 = RREF everywhere. TD5RE_AI_SMART_LINE_AUTH_PCTL = percentile
 *   TD5RE_AI_SMART_LINE_AUTH_FLOOR  [round H HB, measured worse, default 0] the planned corner speed is
 *                                never under this % of the authored coast gate at the span
 *   TD5RE_AI_SMART_LINE_PAD_SPEED  [round F FF] 1 = inside that pad the planned
 *                                speed comes from the radius of the path the car
 *                                drives there (the line blended with the authored
 *                                route by the weight), 0 = full speed (the line
 *                                does not cap speed inside the pad)
 * ======================================================================== */

#include "td5_ai_line.h"

#include "td5_types.h"
#include "td5re.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_race_state.h"
#include "td5_track.h"
#include "../../../re/include/td5_actor_struct.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define LOG_TAG "ai"

#define LINE_VREF 1024.0   /* authored full speed: route byte 255 -> 0x400 u/t */

static int     s_count;        /* ring spans in the table, 0 = inactive */
static int     s_circuit;
static double *s_u;            /* line lateral fraction per span */
static double *s_r;            /* line radius per span (track units) */
static double *s_v;            /* planned speed per span (u/t) */
static double *s_g;            /* line weight per span: 0 at a road discontinuity .. 1 */

static int     s_speed_mode = 0;
static int     s_aim_on = 1;
static double  s_rref = 80000.0, s_brake = 4.0, s_floor = 160.0;
static double  s_margin = 0.14, s_margin_abs = 0.0, s_rlo = 0.0;
static int     s_iters = 600;
static int     s_mode = 1;
static double  s_sag = 2.0, s_dev = 1.0;
static int     s_pad = 12;
static int     s_pad_speed = 1;   /* [round F FF item 3] see TD5RE_AI_SMART_LINE_PAD_SPEED */
static int     s_kavg = 4;        /* [round H HB] see TD5RE_AI_SMART_LINE_KAVG */
static int     s_kavg_med = 1;    /* [round H HB] TD5RE_AI_SMART_LINE_KAVG_MODE: 0 = mean, 1 = median, 2 = median in the pads only */
static int     s_auth_floor = 0;  /* [round H HB] see TD5RE_AI_SMART_LINE_AUTH_FLOOR */
static int     s_auth_accel = 125;  /* [round H HB] see TD5RE_AI_SMART_LINE_AUTH_ACCEL */
static int     s_auth_pctl = 50;  /* [round H HB] see TD5RE_AI_SMART_LINE_AUTH_PCTL */
static double  s_rref_eff = 80000.0;   /* the RREF this race's line was planned with */
static int     s_speed_s = 0;     /* [round H HB] this race's config is on the speed-S list (TD5RE_AI_SMART_LINE_SPEED_S) */

static void line_read_knobs(void)
{
    s_speed_mode = td5_env_int("TD5RE_AI_SMART_LINE_SPEED", 0, 0, 2);
    s_aim_on     = td5_env_int("TD5RE_AI_SMART_LINE_AIM", 1, 0, 1);
    s_rref       = (double)td5_env_int("TD5RE_AI_SMART_LINE_RREF", 80000, 1000, 4000000);
    s_brake      = (double)td5_env_int("TD5RE_AI_SMART_LINE_BRAKE", 400, 50, 4000) / 100.0;
    s_floor      = (double)td5_env_int("TD5RE_AI_SMART_LINE_FLOOR", 160, 0, 1024);
    s_margin     = (double)td5_env_int("TD5RE_AI_SMART_LINE_MARGIN", 14, 2, 45) / 100.0;
    s_margin_abs = (double)td5_env_int("TD5RE_AI_SMART_LINE_MARGIN_ABS", 0, 0, 4000);
    s_rlo        = (double)td5_env_int("TD5RE_AI_SMART_LINE_RLO", 0, 0, 2000000);
    s_iters      = td5_env_int("TD5RE_AI_SMART_LINE_ITERS", 600, 0, 5000);
    s_mode       = td5_env_int("TD5RE_AI_SMART_LINE_MODE", 1, 0, 1);
    s_sag        = (double)td5_env_int("TD5RE_AI_SMART_LINE_SAG", 200, 0, 400) / 100.0;
    s_dev        = (double)td5_env_int("TD5RE_AI_SMART_LINE_DEV", 100, 0, 100) / 100.0;
    s_pad        = td5_env_int("TD5RE_AI_SMART_LINE_PAD", 12, 0, 200);
    s_pad_speed  = td5_env_int("TD5RE_AI_SMART_LINE_PAD_SPEED", 1, 0, 1);
    s_kavg       = td5_env_int("TD5RE_AI_SMART_LINE_KAVG", 4, 0, 16);
    s_kavg_med   = td5_env_int("TD5RE_AI_SMART_LINE_KAVG_MODE", 1, 0, 2);
    s_auth_floor = td5_env_int("TD5RE_AI_SMART_LINE_AUTH_FLOOR", 0, 0, 100);
    s_auth_accel = td5_env_int("TD5RE_AI_SMART_LINE_AUTH_ACCEL", 125, 0, 400);
    s_auth_pctl  = td5_env_int("TD5RE_AI_SMART_LINE_AUTH_PCTL", 50, 1, 99);
}

/* The tracks the line runs on by default ("<track_index>" forward, "<idx>r"
 * reverse): exactly the configurations where the round Z ZC evidence table
 * (verify/zc_smart_line.py, 3 race seeds x traffic OFF and 3, full AI field,
 * 2026-12-02) measured it NOT slower on average AND NOT adding stalls, in both
 * traffic settings:
 *   0 Moscow, 1r Edinburgh rev, 2 Sydney, 4 Jarash, 7 Courmayeur, 9 Tokyo,
 *   10r Keswick rev, 11r San Francisco rev, 12 / 12r Bern, 14 / 14r Washington,
 *   15 / 15r Munich, 16, 28 Lake Tahoe (TD6), 60 the auto track (seed 99991).
 * Every other track is off: 19 measured configurations failed the rule (slower
 * on average, or more stall episodes: 0r 1 2r 3 3r 5 6 8 8r 9r 10 11 13 13r 17
 * 18 26 32 33), and the rest (other TD6 slots, custom tracks, geo slots) were
 * not measured. In effect this is the per-track exclusion list of the brief,
 * with "not measured" counted as excluded.
 * [integ round Z, check 3] Re-measured on the integrated build (per-car AI-then-physics order,
 * ZA's branch rules, ZB, the ring wrap, race-to-race resets) with the same runner, rule and
 * seeds: 9 of the 17 came OFF (0 Moscow +1.5%/+3.4%, stalls 6>9; 1r stalls 7>8; 2 stalls
 * 0>2; 4 +3.3%, stalls 0>6; 9 stalls 9>10; 10r +3.4% with traffic; 12 stalls 0>6 with
 * traffic; 12r stalls 3>12; 28 +2.3%, stalls 9>18). Kept: 7, 11r, 14, 14r, 15, 15r, 16, 60
 * (docs/plans/ROUND_Z_INTEGRATION.md). */
/* [round F FF item 3] Re-measured with RREF 80000 + PAD_SPEED 1 (verify/out/zc f3_A_* vs f3_C_*,
 * 36 configurations x traffic 0 / 3 x seeds default / 11 / 22, verify/ff_line_shiplist.py):
 * 13 pass the same rule. Off now: 7 (stalls 0>3, 1>4), 14 (traffic 3: stalls 6>9), 14r (traffic 3:
 * 0>3), 15r (0>3). New: 1r, 2r, 3r, 4, 5, 6, 10r, 11, 12r, 13. Over the whole field the new line
 * gives stalls 1095 -> 947 and spins 546 -> 263 against the line off (the old line: 1154 / 410). */
static const char *k_line_tracks_shiplist = "1r,2r,3r,4,5,6,10r,11,12r,13,15,16,60";
/* [round G GC item 5] Mariano 2026-12-06: the line runs on EVERY track and direction (stock, TD6, custom, geo, the auto
 * track). TD5RE_AI_SMART_LINE_TRACKS=shiplist gives the round F FF list above back; any other list or "all" as before.
 * The per-configuration evidence of the switch: docs/plans/ROUND_G_GC_smart_line_everywhere.md. */
static const char *k_line_tracks_default = "all";
/* [round G GC item 5] ...except where the sweep measured the line clearly worse (docs/plans/ROUND_G_GC_smart_line_everywhere.md):
 * 3 Blue Ridge (stall episodes 14 -> 54 / 17 -> 60), 9r Tokyo reverse (+3.7%, stalls 15 -> 26), 26 Pelton (+12 / +14%),
 * 35 / 35r Hong Kong (+6 .. +16%); and where the full suite failed with it: 0 Moscow forward (police: an AI shoves the
 * busted player in the hold) and 34 Rome forward (zf1-td6-timer-budget-rome: a car runs out of checkpoint time after a
 * recovery at span 1748). TD5RE_AI_SMART_LINE_EXCLUDE replaces this list ("none" = no exclusion). */
/* [round H HB] Pelton (26) and Rome forward (34) came off with speed S below (docs/plans/ROUND_H_HB_smart_line_excluded.md,
 * final A/B: Pelton +2.3% / -0.9%, Rome -7.5% / -1.0%, no more stalls or spins). Blue Ridge (3) came off with sibling HA's
 * branch frame under the line (TD5RE_AI_BRANCH_FRAME_LINE_TRACKS): it passes only with HA's commit merged. Still off:
 * 0 Moscow forward (with traffic +5.4%, stalls 7 -> 13 on the final exe; per seed -1.7% .. +8.9% across builds),
 * 9r Tokyo reverse (fork -> branch pin at spans 2150-2161), 35 / 35r Hong Kong (+2.9% / +3.2%; 35r a width-halving +
 * fork stretch at spans 1258-1290, +4.2% / +2.3%). */
static const char *k_line_exclude_default = "0,9r,35,35r";
/* [round H HB] SPEED S = the two speed rules KAVG (median curvature over the aim chord) + AUTH_ACCEL (the authored corner
 * accel, TD6 only), on these configs only. They are the ones S takes off the exclude list (Pelton, Rome forward;
 * Moscow forward passed with S on one build and failed with traffic on the final one, so it stays excluded and off
 * this list); on the 28 configs already on, S adds spins / stalls on the TD6 city sprints (Switzerland, New York,
 * London reverse: 5-9% faster, see docs/plans/ROUND_H_HB_smart_line_excluded.md), so they keep the round G speed rule.
 * TD5RE_AI_SMART_LINE_SPEED_S replaces the list ("all" = every config, "none" = nowhere). */
static const char *k_line_speed_s_default = "26,34";

static int list_has(const char *list, const char *key)
{
    size_t kl = strlen(key);
    const char *p = list;
    while (p && *p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        if (strncmp(p, key, kl) == 0 && (p[kl] == ',' || p[kl] == ' ' || p[kl] == 0))
            return 1;
        while (*p && *p != ',') p++;
    }
    return 0;
}

int td5_ai_line_wanted(int track_index, int reverse, int td6_level)
{
    char key[16];
    const char *ex, *on;
    (void)td6_level;
    line_read_knobs();
    if (!td5_env_flag_on("TD5RE_AI_SMART_LINE")) return 0;
    snprintf(key, sizeof key, "%d%s", track_index, reverse ? "r" : "");
    on = getenv("TD5RE_AI_SMART_LINE_TRACKS");
    if (!on || !*on) on = k_line_tracks_default;
    if (strcmp(on, "shiplist") == 0) on = k_line_tracks_shiplist;   /* [round G GC item 5] the round F FF list */
    if (strcmp(on, "all") != 0 && !list_has(on, key)) {
        TD5_LOG_I(LOG_TAG, "smart_line: track %s is not on the line's track list -> off", key);
        return 0;
    }
    {   /* [round H HB] speed S on this config? */
        const char *sl = getenv("TD5RE_AI_SMART_LINE_SPEED_S");
        if (!sl || !*sl) sl = k_line_speed_s_default;
        s_speed_s = strcmp(sl, "all") == 0 ? 1 : (strcmp(sl, "none") == 0 ? 0 : list_has(sl, key));
    }
    ex = getenv("TD5RE_AI_SMART_LINE_EXCLUDE");
    if (!ex || !*ex) ex = k_line_exclude_default;   /* [round G GC item 5] */
    if (strcmp(ex, "none") != 0 && list_has(ex, key)) {
        TD5_LOG_I(LOG_TAG, "smart_line: track %s is on the exclude list (%s) -> off", key,
                  ex == k_line_exclude_default ? "default: measured worse, round G GC" : "TD5RE_AI_SMART_LINE_EXCLUDE");
        return 0;
    }
    return 1;
}

void td5_ai_line_clear(void)
{
    free(s_g); s_g = NULL;
    free(s_u); s_u = NULL;
    free(s_r); s_r = NULL;
    free(s_v); s_v = NULL;
    s_count = 0;
}

int td5_ai_line_active(void)      { return s_count > 0; }
int td5_ai_line_speed_mode(void)  { return s_speed_mode; }
int td5_ai_line_aim_on(void)      { return s_count > 0 && s_aim_on; }

static int wrap(int s, int n) { s %= n; return s < 0 ? s + n : s; }

double td5_ai_line_u(int span)      { return s_count > 0 ? s_u[wrap(span, s_count)] : -1.0; }
double td5_ai_line_speed(int span)  { return s_count > 0 ? s_v[wrap(span, s_count)] : -1.0; }
double td5_ai_line_radius(int span) { return s_count > 0 ? s_r[wrap(span, s_count)] : -1.0; }
double td5_ai_line_weight(int span) { return s_count > 0 ? s_g[wrap(span, s_count)] : 0.0; }

double td5_ai_line_skill_scale(float skill)
{
    /* Easy (skill ~0.42) ~0.96, Medium (~0.63) ~0.98, Hard (~0.86) ~1.00 */
    return 0.92 + 0.09 * (double)skill;
}

/* Radius of the circle through three points (track units); 1e12 when straight. */
static double circ_radius(double ax, double az, double bx, double bz, double cx, double cz)
{
    double abx = bx - ax, abz = bz - az, bcx = cx - bx, bcz = cz - bz, cax = ax - cx, caz = az - cz;
    double a = sqrt(abx * abx + abz * abz), b = sqrt(bcx * bcx + bcz * bcz), c = sqrt(cax * cax + caz * caz);
    double cross = abx * (cz - az) - abz * (cx - ax);   /* 2 * signed area */
    if (cross < 0) cross = -cross;
    if (cross < 1e-6) return 1e12;
    return (a * b * c) / (2.0 * cross);
}

/* Relaxation: each point moves toward its target, projected on its own rail
 * segment, clamped to its bounds. Point-to-point rings pin both ends.
 * Mode 1 (default) targets zero second difference: a MINIMUM-CURVATURE line,
 * smooth through apexes and S-bends. Mode 0 is the DRIVER model's neighbour
 * midpoint, which is a taut string (shortest path): it bends sharply where it
 * touches a bound and crosses the road in a few spans between corners, which
 * pinned SMART's steering at full lock (Newcastle 514-521: target bias -1059 ->
 * +983 units in 18 ticks, steering -98304, brake on 12 ticks). */
static void line_relax(int n, int circuit, const double *lx, const double *lz,
                       const double *rx, const double *rz, double *t,
                       const double *bl, const double *bh, int iters)
{
    int it, s;
    for (it = 0; it < iters; it++) {
        for (s = 0; s < n; s++) {
            int sp = wrap(s - 1, n), sn = wrap(s + 1, n);
            double dx = rx[s] - lx[s], dz = rz[s] - lz[s], len2 = dx * dx + dz * dz;
            double ax, az, cx, cz, mx, mz, ts;
            if (!circuit && (s == 0 || s == n - 1)) continue;
            if (len2 < 1.0) continue;
            ax = lx[sp] + t[sp] * (rx[sp] - lx[sp]); az = lz[sp] + t[sp] * (rz[sp] - lz[sp]);
            cx = lx[sn] + t[sn] * (rx[sn] - lx[sn]); cz = lz[sn] + t[sn] * (rz[sn] - lz[sn]);
            if (s_mode == 1 && (circuit || (s >= 2 && s <= n - 3))) {
                /* minimum curvature: the point that zeroes the second difference
                 * over the 5-point stencil, (-p[s-2] + 4p[s-1] + 4p[s+1] - p[s+2]) / 6 */
                int sp2 = wrap(s - 2, n), sn2 = wrap(s + 2, n);
                double a2x = lx[sp2] + t[sp2] * (rx[sp2] - lx[sp2]), a2z = lz[sp2] + t[sp2] * (rz[sp2] - lz[sp2]);
                double c2x = lx[sn2] + t[sn2] * (rx[sn2] - lx[sn2]), c2z = lz[sn2] + t[sn2] * (rz[sn2] - lz[sn2]);
                mx = (-a2x + 4.0 * ax + 4.0 * cx - c2x) / 6.0;
                mz = (-a2z + 4.0 * az + 4.0 * cz - c2z) / 6.0;
            } else {
                mx = 0.5 * (ax + cx); mz = 0.5 * (az + cz);   /* taut string (shortest path) */
            }
            ts = ((mx - lx[s]) * dx + (mz - lz[s]) * dz) / len2;
            if (ts < bl[s]) ts = bl[s];
            if (ts > bh[s]) ts = bh[s];
            t[s] += 0.5 * (ts - t[s]);
        }
    }
}

/* Line points from t, and the line radius per span (three-point circle over +-2 spans). */
static void line_points(int n, int circuit, const double *lx, const double *lz,
                        const double *rx, const double *rz, const double *t,
                        double *px, double *pz, double *r)
{
    int s;
    for (s = 0; s < n; s++) {
        px[s] = lx[s] + t[s] * (rx[s] - lx[s]);
        pz[s] = lz[s] + t[s] * (rz[s] - lz[s]);
    }
    for (s = 0; s < n; s++) {
        int a = wrap(s - 2, n), c = wrap(s + 2, n);
        r[s] = circ_radius(px[a], pz[a], px[s], pz[s], px[c], pz[c]);
        if (!circuit && (s < 2 || s > n - 3)) r[s] = 1e12;
    }
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* [round H HB] AUTH_ACCEL: the corner accel the track's authors gave their own line. Over the corner spans of the
 * reference (authored) line (its coast gate auth < 98% of full speed, its 3-point radius rr < 200000, line weight 1),
 * a = auth^2 / rr; returns the s_auth_pctl percentile, or 0 when fewer than 100 corner spans (a short circuit's
 * handful of gated spans is noise: Newcastle has 12, Courmayeur 18). Measured (verify/hb_auth.py): the TD6 tracks are
 * authored at a p50 of 11-20 u/t^2 (Pelton 14.0, Rome 16.4, Hong Kong 13.1 / 11.4, Paris 15.1, New York 14.8), the
 * TD5 tracks at 3-9 (Moscow 8.1, Bern 5.9, Tokyo rev 7.4): one RREF (80000 = 13.1 u/t^2) is above every TD5 track's
 * authored corners and below most TD6 tracks', where the line then plans 30-40% under the authored gate (Pelton mean
 * line v 551 vs authored 763) and the field runs 8-15% slower with the line than without it. */
static double line_auth_accel(int n, const float *auth, const double *rr, const double *g)
{
    double *a = (double *)malloc((size_t)n * sizeof(double));
    int s, k = 0;
    double out = 0.0;
    if (!a) return 0.0;
    for (s = 0; s < n; s++) {
        if (!(auth[s] < 0.98 * LINE_VREF) || !(rr[s] > 0.0 && rr[s] < 200000.0) || g[s] < 1.0) continue;
        a[k++] = (double)auth[s] * (double)auth[s] / rr[s];
    }
    if (k >= 100) {
        qsort(a, (size_t)k, sizeof(double), cmp_double);
        out = a[(k * s_auth_pctl) / 100];
    }
    TD5_LOG_I(LOG_TAG, "smart_line: authored corner accel p%d = %.1f u/t^2 over %d corner spans%s",
              s_auth_pctl, out, k, k >= 100 ? "" : " (< 100: not used)");
    free(a);
    return out;
}

/* [round H HB] The radius the car DRIVES through a line point. SMART steers at an aim point ~4 spans ahead
 * (lin_span = span + 4), so the path it follows is the line with its curvature spread over that chord: a
 * one-span kink of the line (a 3-point circle over +-2 spans of a path whose u jumps at a road discontinuity,
 * or a pad blend whose weight ramps) is not a corner the car takes. The line's own radius at Pelton 121 is
 * 6262 between 29419 and 176149, and the backward braking pass spread that spike over the approach: the line
 * planned 334 u/t at span 118, where every car holds ~550 with the line off. Curvature (1/R) averaged over
 * +-k spans; k = 0 returns r unchanged. P2P rings clamp the window at the ends. */
static void line_radius_avg(int n, int circuit, int k, const double *r, double *out)
{
    int s, j;
    double win[33];
    for (s = 0; s < n; s++) {
        double kap = 0.0;
        int cnt = 0;
        if (k <= 0) { out[s] = r[s]; continue; }
        for (j = -k; j <= k; j++) {
            int q = s + j;
            if (circuit) q = wrap(q, n);
            else if (q < 0 || q >= n) continue;
            win[cnt] = 1.0 / (r[q] > 1.0 ? r[q] : 1.0);
            kap += win[cnt];
            cnt++;
        }
        if (s_kavg_med && cnt > 0) {
            /* median curvature: a kink narrower than k+1 spans is dropped, a corner longer than that is kept whole */
            qsort(win, (size_t)cnt, sizeof(double), cmp_double);
            kap = win[cnt / 2];
            out[s] = kap > 0.0 ? 1.0 / kap : 1e12;
        } else {
            out[s] = (cnt > 0 && kap > 0.0) ? (double)cnt / kap : 1e12;
        }
    }
}

void td5_ai_line_build(int ring, int circuit, const float *lo, const float *hi, const float *ref, const float *auth)
{
    int n = ring, s, ok = 1;
    double *lx, *lz, *rx, *rz, *t, *bl, *bh, *px, *pz, *seg;
    td5_ai_line_clear();
    line_read_knobs();
    if (n < 8) return;

    lx = (double *)malloc((size_t)n * sizeof(double));
    lz = (double *)malloc((size_t)n * sizeof(double));
    rx = (double *)malloc((size_t)n * sizeof(double));
    rz = (double *)malloc((size_t)n * sizeof(double));
    t  = (double *)malloc((size_t)n * sizeof(double));
    bl = (double *)malloc((size_t)n * sizeof(double));
    bh = (double *)malloc((size_t)n * sizeof(double));
    px = (double *)malloc((size_t)n * sizeof(double));
    pz = (double *)malloc((size_t)n * sizeof(double));
    seg = (double *)malloc((size_t)n * sizeof(double));
    s_u = (double *)malloc((size_t)n * sizeof(double));
    s_r = (double *)malloc((size_t)n * sizeof(double));
    s_v = (double *)malloc((size_t)n * sizeof(double));
    s_g = (double *)malloc((size_t)n * sizeof(double));
    if (!lx || !lz || !rx || !rz || !t || !bl || !bh || !px || !pz || !seg || !s_u || !s_r || !s_v || !s_g)
        ok = 0;

    if (ok) {
        int bad = 0;
        for (s = 0; s < n; s++) {
            int ilx, ilz, irx, irz;
            double w, m, b0, b1, r0;
            if (!td5_track_get_span_route_frame(s, &ilx, &ilz, &irx, &irz)) { bad++; ilx = ilz = irx = irz = 0; }
            lx[s] = ilx; lz[s] = ilz; rx[s] = irx; rz[s] = irz;
            w = sqrt((rx[s] - lx[s]) * (rx[s] - lx[s]) + (rz[s] - lz[s]) * (rz[s] - lz[s]));
            m = s_margin;
            if (w > 1.0 && s_margin_abs / w > m) m = s_margin_abs / w;
            if (m > 0.45) m = 0.45;
            b0 = m; b1 = 1.0 - m;
            if (lo && (double)lo[s] > b0) b0 = (double)lo[s];
            if (hi && (double)hi[s] < b1) b1 = (double)hi[s];
            r0 = ref ? (double)ref[s] : 0.5;
            if (r0 - s_dev > b0) b0 = r0 - s_dev;       /* max deviation from the reference */
            if (r0 + s_dev < b1) b1 = r0 + s_dev;
            if (b1 < b0) { double c = 0.5 * (b0 + b1); b0 = b1 = c; }
            if (w < 1.0) { b0 = b1 = r0; }              /* degenerate rails: hold the reference */
            if (r0 < b0) r0 = b0;
            if (r0 > b1) r0 = b1;
            bl[s] = b0; bh[s] = b1; t[s] = r0;
        }
        if (bad > n / 4) ok = 0;
    }

    if (ok) for (s = 0; s < n; s++) s_g[s] = 1.0;
    if (ok && s_pad > 0) {
        /* Road discontinuities: a lane-count change or a >30% width change to the
         * next span (a fork's widened approach, a merge, a TD6 plaza gate). Near
         * one the rails do not describe one road, so a free line can steer into
         * the other carriageway (Honolulu reverse, native forks: cars parked at
         * spans 2476 / 2529). Within s_pad spans of a jump the line WEIGHT ramps
         * down to 0 at the jump: SMART then blends back to the car's own authored
         * line (its LEFT or RIGHT route table), and the line's radius does not
         * cap the speed there. (Pinning the single line to the LEFT table instead
         * dragged a RIGHT-table car across a road that halves in width at
         * Moscow reverse 882-884, and it parked on the rail.) */
        int *dist = (int *)malloc((size_t)n * sizeof(int));
        int njump = 0;
        if (dist) {
            int pass;
            for (s = 0; s < n; s++) dist[s] = 1 << 20;
            for (s = 0; s < n; s++) {
                int sn = wrap(s + 1, n);
                int la = td5_track_get_span_lane_count(s), lb = td5_track_get_span_lane_count(sn);
                double wa = sqrt((rx[s] - lx[s]) * (rx[s] - lx[s]) + (rz[s] - lz[s]) * (rz[s] - lz[s]));
                double wb = sqrt((rx[sn] - lx[sn]) * (rx[sn] - lx[sn]) + (rz[sn] - lz[sn]) * (rz[sn] - lz[sn]));
                double wr = (wa > wb) ? (wb > 1.0 ? wa / wb : 99.0) : (wa > 1.0 ? wb / wa : 99.0);
                if (!circuit && s == n - 1) continue;
                if (la != lb || wr > 1.3) { dist[s] = 0; dist[sn] = 0; njump++; }
            }
            for (pass = 0; pass < 2; pass++) {       /* distance to the nearest jump, both ways */
                int i;
                for (i = 0; i < n; i++) {
                    int a = i, b = wrap(i - 1, n);
                    if (!circuit && i == 0) continue;
                    if (dist[b] + 1 < dist[a]) dist[a] = dist[b] + 1;
                }
                for (i = n - 1; i >= 0; i--) {
                    int a = i, b = wrap(i + 1, n);
                    if (!circuit && i == n - 1) continue;
                    if (dist[b] + 1 < dist[a]) dist[a] = dist[b] + 1;
                }
            }
            for (s = 0; s < n; s++)
                s_g[s] = (dist[s] >= s_pad) ? 1.0 : (double)dist[s] / (double)s_pad;
            free(dist);
        }
        TD5_LOG_I(LOG_TAG, "smart_line: %d road discontinuities (lane count / width jumps), pad %d spans",
                  njump, s_pad);
    }

    if (ok) {
        line_relax(n, circuit, lx, lz, rx, rz, t, bl, bh, s_iters);
        line_points(n, circuit, lx, lz, rx, rz, t, px, pz, s_r);
        /* Pursuit-cut margin. SMART's steering cascade turns the car's HEADING at
         * an aim point ~4 spans ahead (td5_ai_update_track_behavior), so on a
         * corner the car runs inside the line by about the sagitta of that chord,
         * L^2 / (8 R). A line that already sits on the inside rail margin then
         * puts the car on the inside wall (Newcastle 274-282 and 552-558: line at
         * u 0.139 for 9 spans, the cars at u 0.12-0.15, four stalls at span 276).
         * Grow the INSIDE bound by that sagitta and solve again. */
        if (s_sag > 0.0) {
            for (s = 0; s < n; s++) {
                int a = wrap(s - 2, n), c = wrap(s + 2, n), k;
                double L = 0.0, sag, w, ex, ez, cx, cz;
                if (!circuit && (s < 2 || s > n - 3)) continue;
                if (s_r[s] > 1e11) continue;
                for (k = 0; k < 4; k++) {
                    int q = wrap(s + k, n), q1 = wrap(s + k + 1, n);
                    L += sqrt((px[q1] - px[q]) * (px[q1] - px[q]) + (pz[q1] - pz[q]) * (pz[q1] - pz[q]));
                }
                if (L > 20000.0) continue;
                sag = s_sag * L * L / (8.0 * s_r[s]);
                ex = rx[s] - lx[s]; ez = rz[s] - lz[s];
                w = sqrt(ex * ex + ez * ez);
                if (w < 1.0) continue;
                /* the circle centre lies on the side of the chord midpoint */
                cx = 0.5 * (px[a] + px[c]) - px[s]; cz = 0.5 * (pz[a] + pz[c]) - pz[s];
                if (cx * ex + cz * ez > 0.0) {      /* inside is the +u (right rail) side */
                    double b = 1.0 - s_margin - sag / w;
                    if (b < bh[s]) bh[s] = b;
                } else {
                    double b = s_margin + sag / w;
                    if (b > bl[s]) bl[s] = b;
                }
                if (bh[s] < bl[s]) { double m = 0.5 * (bl[s] + bh[s]); bl[s] = bh[s] = m; }
                if (t[s] < bl[s]) t[s] = bl[s];
                if (t[s] > bh[s]) t[s] = bh[s];
            }
            line_relax(n, circuit, lx, lz, rx, rz, t, bl, bh, s_iters);
            line_points(n, circuit, lx, lz, rx, rz, t, px, pz, s_r);
        }
        /* Optional tight-corner blend back to the reference line. */
        if (s_rlo > 0.0) {
            for (s = 0; s < n; s++) {
                double f = (s_r[s] - s_rlo) / s_rlo, r0 = ref ? (double)ref[s] : 0.5;
                if (f < 0.0) f = 0.0;
                if (f > 1.0) f = 1.0;
                t[s] = r0 + (t[s] - r0) * f;
            }
            line_points(n, circuit, lx, lz, rx, rz, t, px, pz, s_r);
        }
        /* [round F FF item 3] radius of the path driven inside a discontinuity pad: the line
         * blended toward the authored route by the weight (g = 0 at the jump itself = the
         * route, whose rails do not describe one road there: no cap). */
        double *rb = NULL;
        if (s_pad_speed && ref) {
            double *tb = (double *)malloc((size_t)n * sizeof(double));
            double *bx = (double *)malloc((size_t)n * sizeof(double));
            double *bz = (double *)malloc((size_t)n * sizeof(double));
            rb = (double *)malloc((size_t)n * sizeof(double));
            if (tb && bx && bz && rb) {
                for (s = 0; s < n; s++) tb[s] = (double)ref[s] + s_g[s] * (t[s] - (double)ref[s]);
                line_points(n, circuit, lx, lz, rx, rz, tb, bx, bz, rb);
            } else {
                free(rb); rb = NULL;
            }
            free(tb); free(bx); free(bz);
        }
        /* [round H HB] the radius the car drives (curvature over the aim chord), for the speed only */
        double *ra = (double *)malloc((size_t)n * sizeof(double));
        double *rba = rb ? (double *)malloc((size_t)n * sizeof(double)) : NULL;
        const int kavg = s_speed_s ? s_kavg : 0;              /* [round H HB] speed S only (see k_line_speed_s_default) */
        const int auth_accel = s_speed_s ? s_auth_accel : 0;
        if (ra) line_radius_avg(n, circuit, kavg, s_r, ra);
        if (rba) line_radius_avg(n, circuit, kavg, rb, rba);
        s_rref_eff = s_rref;
        if (auth_accel > 0 && auth && ref) {
            /* [round H HB] the line corners at least as hard as K% of the authored corners (see line_auth_accel) */
            double *tr = (double *)malloc((size_t)n * sizeof(double));
            double *rr = (double *)malloc((size_t)n * sizeof(double));
            double *qx = (double *)malloc((size_t)n * sizeof(double));
            double *qz = (double *)malloc((size_t)n * sizeof(double));
            if (tr && rr && qx && qz) {
                double aa;
                for (s = 0; s < n; s++) tr[s] = (double)ref[s];
                line_points(n, circuit, lx, lz, rx, rz, tr, qx, qz, rr);
                aa = line_auth_accel(n, auth, rr, s_g) * (double)auth_accel / 100.0;
                if (aa > LINE_VREF * LINE_VREF / s_rref) {
                    s_rref_eff = LINE_VREF * LINE_VREF / aa;
                    if (s_rref_eff < 20000.0) s_rref_eff = 20000.0;
                }
            }
            free(tr); free(rr); free(qx); free(qz);
            TD5_LOG_I(LOG_TAG, "smart_line: TD5RE_AI_SMART_LINE_AUTH_ACCEL=%d%% -> RREF %.0f (default %.0f)",
                      auth_accel, s_rref_eff, s_rref);
        }
        for (s = 0; s < n; s++) {
            int sn = wrap(s + 1, n);
            double dx = px[sn] - px[s], dz = pz[sn] - pz[s];
            const double rs = (ra && s_kavg_med != 2) ? ra[s] : s_r[s];   /* mode 2: the pads only */
            seg[s] = sqrt(dx * dx + dz * dz);
            if (seg[s] < 1.0) seg[s] = 1.0;
            if (seg[s] > 20000.0) seg[s] = 20000.0;   /* a P2P ring's end -> start jump */
            s_u[s] = t[s];
            if (s_g[s] >= 1.0)    s_v[s] = LINE_VREF * sqrt(rs / s_rref_eff);
            else if (rb && s_g[s] > 0.0) s_v[s] = LINE_VREF * sqrt((rba ? rba[s] : rb[s]) / s_rref_eff);
            else                  s_v[s] = LINE_VREF;
            if (s_v[s] > LINE_VREF) s_v[s] = LINE_VREF;
            /* [round H HB] AUTH_FLOOR (% of the authored coast gate of the reference line at this span): the
             * line's corner speed is never planned below what the authors gave their own line there, which the
             * whole field drives with the line off. The braking pass below still slows the approach to a
             * slower span ahead. */
            if (s_auth_floor > 0 && auth && s_v[s] < (double)auth[s] * s_auth_floor / 100.0)
                s_v[s] = (double)auth[s] * s_auth_floor / 100.0;
            if (s_v[s] < s_floor) s_v[s] = s_floor;
        }
        free(rb); free(ra); free(rba);
        /* Backward braking pass: v[s] <= sqrt(v[s+1]^2 + 2 * a * seg[s]). */
        {
            int passes = circuit ? 2 : 1, p, i;
            for (p = 0; p < passes; p++) {
                for (i = 0; i < n; i++) {
                    int a = n - 1 - i, b = wrap(a + 1, n);
                    double lim;
                    if (!circuit && a == n - 1) continue;
                    lim = sqrt(s_v[b] * s_v[b] + 2.0 * s_brake * seg[a]);
                    if (lim < s_v[a]) s_v[a] = lim;
                }
            }
        }
        s_count = n;
        s_circuit = circuit;
        {
            double vmin = 1e9, rmin = 1e12, umin = 1.0, umax = 0.0;
            int smin = 0;
            for (s = 0; s < n; s++) {
                if (s_v[s] < vmin) { vmin = s_v[s]; smin = s; }
                if (s_r[s] < rmin) rmin = s_r[s];
                if (s_u[s] < umin) umin = s_u[s];
                if (s_u[s] > umax) umax = s_u[s];
            }
            TD5_LOG_I(LOG_TAG, "smart_line: built spans=%d circuit=%d rref=%.0f (eff %.0f) brake=%.2f floor=%.0f "
                      "margin=%.2f/%.0f rlo=%.0f sag=%.2f dev=%.2f speed_mode=%d speed_s=%d kavg=%d/%s auth_floor=%d | Rmin=%.0f vmin=%.0f at span %d u=[%.2f..%.2f]",
                      n, circuit, s_rref, s_rref_eff, s_brake, s_floor, s_margin, s_margin_abs, s_rlo, s_sag, s_dev, s_speed_mode, s_speed_s, s_speed_s ? s_kavg : 0, s_kavg_med == 2 ? "median-pads" : (s_kavg_med ? "median" : "mean"), s_auth_floor,
                      rmin, vmin, smin, umin, umax);
        }
#ifndef TD5RE_RELEASE
        if (td5_env_flag_off("TD5RE_AI_SMART_LINE_DUMP")) {
            double *rr = (double *)malloc((size_t)n * sizeof(double));
            double *tr = (double *)malloc((size_t)n * sizeof(double));
            if (rr && tr && ref) {
                for (s = 0; s < n; s++) tr[s] = (double)ref[s];
                line_points(n, circuit, lx, lz, rx, rz, tr, px, pz, rr);
            } else if (rr) {
                for (s = 0; s < n; s++) rr[s] = -1.0;
            }
            for (s = 0; s < n; s++)
                TD5_LOG_I(LOG_TAG, "smart_line_dump: span=%d u=%.3f R=%.0f v=%.0f g=%.2f seg=%.0f w=%.0f auth=%.0f Rref=%.0f",
                          s, s_u[s], s_r[s], s_v[s], s_g[s], seg[s],
                          sqrt((rx[s] - lx[s]) * (rx[s] - lx[s]) + (rz[s] - lz[s]) * (rz[s] - lz[s])),
                          auth ? (double)auth[s] : -1.0, rr ? rr[s] : -1.0);
            free(rr); free(tr);
        }
#endif
    }

    free(lx); free(lz); free(rx); free(rz); free(t); free(bl); free(bh);
    free(px); free(pz); free(seg);
    if (!ok) {
        td5_ai_line_clear();
        TD5_LOG_W(LOG_TAG, "smart_line: geometry unusable -> line off this race");
    }
}

/* ===== [round I ID item 1] CREST SPEED LIMIT ================================
 * The racing line's speed profile knows the road's plan (line radius), not its height. Measured (round H HA
 * dossier, round I verify/id_crest.py + the id_air flight log): on the TD6 tracks cars leave the ground at a
 * crest and come down on the next hazard. Cape Hatteras reverse: a dune at spans 676-678 (the slope goes from
 * +0.16 to -0.20 in three spans) taken at 367 u/t = 28 ticks in the air, then a second crest at 683-684 and the
 * corridor's lane drops at 688 / 690 / 692; London forward corridor 2491-2508: kinks of 0.14 / 0.17 at 2497 / 2503,
 * the corridor ends at 2508; Switzerland forward: 365 (a lane ends ON the crest), 369, 372-373, lanes end at
 * 375-378.
 *
 * Model. The strip is flat quads, so a crest is a KINK between two spans: the road's slope drops by dth. A car
 * crossing it at v (u/t) leaves along the incoming slope and comes down where its parabola (gravity g, the race's
 * own: g_gravity_constant / 256 u/t^2) meets the road again; over one kink that is 2 v^2 dth / g further on, and
 * the walk below follows the real profile span by span, so a crest spread over several spans or a landing on an
 * up-slope are measured, not assumed. In the air the car neither steers nor brakes.
 *
 * Rule (no per-track numbers). At a kink the allowed speed is the highest v for which
 *   (i)  the flight plus SETTLE ticks of rolling ends before the first HAZARD ahead (a flight shorter than
 *        IGNORE ticks is a hop and never limits: the first cut ignored only flights under 700 units, limited
 *        218 of London's 240 crests and 120 of Switzerland's 120, and cost Switzerland reverse 13.5% of its
 *        race time), and
 *   (ii) every later limit can still be met braking ON THE GROUND from the landing point (a second crest right
 *        after the landing: Cape 683 after 677).
 *   (iii) the car, which flies straight, comes down no further than DRIFT % of the road's width from the line it
 *        would have driven (a crest in or before a bend).
 * A HAZARD is geometry only: the far end of a fork span (type 8, the divider's nose) or of a corridor's last span
 * (type 10), and the far end of a span from which the road loses NARROW % of its width within 4 spans (Cape
 * Hatteras reverse 688-692: 7 lanes to 4; a single lane that ends on a road that keeps its width is not one: the
 * TD6 strips have such a span every few spans). A crest with none of this inside its landing distance is left
 * alone: the field may fly there as the original's did. Then the usual backward braking pass.
 *
 * Knobs (TD5RE_AI_CREST itself, the track scope, is read by td5_ai.c):
 *   TD5RE_AI_CREST_SETTLE   ticks on the ground the car needs after a landing before a hazard (default 20)
 *   TD5RE_AI_CREST_IGNORE   a flight shorter than this many ticks never limits (default 6)
 *   TD5RE_AI_CREST_NARROW   width loss within 4 spans that makes a narrowing road a hazard, % (default 20)
 *   TD5RE_AI_CREST_DRIFT    sideways distance from the road's line at the landing, % of the road width (default
 *                           25; 0 = rule (iii) off)
 *   TD5RE_AI_CREST_BRAKE    braking decel on the ground, 1/100 u/t^2 (default 400 = the racing line's)
 *   TD5RE_AI_CREST_FLOOR    the limit is never under this, u/t (default 140)
 *   TD5RE_AI_CREST_DUMP=1   DEV: one log line per limited crest
 * ========================================================================== */
#define CREST_CHAIN 64          /* spans looked at past a kink */
static int    s_cr_n;           /* spans in the table, 0 = no table */
static float *s_cr_v;           /* allowed speed per raw span (LINE_VREF = no limit) */

void td5_ai_crest_clear(void) { free(s_cr_v); s_cr_v = NULL; s_cr_n = 0; }
double td5_ai_crest_speed(int span_raw)
{
    return (s_cr_n > 0 && span_raw >= 0 && span_raw < s_cr_n) ? (double)s_cr_v[span_raw] : -1.0;
}

/* Flight off the kink at the start of chain[0]: the car leaves along slope m0 at speed v; returns the distance (track
 * units along the road) at which its parabola meets the road again. cs[] / cl[] = slope and length of the chain's
 * spans. Past the chain's end the flight counts as the chain's length. */
static double crest_flight(double v, double g, double m0, const double *cs, const double *cl, int nc)
{
    const double A = g / (2.0 * v * v);
    double x0 = 0.0, h0 = 0.0;      /* start of the chain span: distance from the kink, road height there */
    int k;
    for (k = 0; k < nc; k++) {
        /* y_par(x) - y_road(x) = -A x^2 + (m0 - m) x - (h0 - m x0) = 0 on [x0, x0 + len] */
        const double m = cs[k], B = m0 - m, C = -(h0 - m * x0);
        const double disc = B * B + 4.0 * A * C;
        if (disc >= 0.0) {
            const double x = (B + sqrt(disc)) / (2.0 * A);      /* the far root: where the car comes down */
            if (x <= x0 + cl[k] + 1e-6) return x > x0 ? x : x0;
        } else if (k > 0) {
            return x0;      /* already under the road at this span's start (numerical): landed */
        }
        h0 += m * cl[k]; x0 += cl[k];
    }
    return x0;
}

void td5_ai_crest_build(int gravity_fp8, int verbose)
{
    const int n = td5_track_get_span_count();
    const double g = (double)gravity_fp8 / 256.0;
    const double settle = (double)td5_env_int("TD5RE_AI_CREST_SETTLE", 20, 0, 200);
    const double ignore = (double)td5_env_int("TD5RE_AI_CREST_IGNORE", 6, 0, 200);
    const double narrow = 1.0 - (double)td5_env_int("TD5RE_AI_CREST_NARROW", 20, 1, 90) / 100.0;
    const double drift  = (double)td5_env_int("TD5RE_AI_CREST_DRIFT", 25, 0, 100) / 100.0;
    const double brake  = (double)td5_env_int("TD5RE_AI_CREST_BRAKE", 400, 50, 4000) / 100.0;
    const double vfloor = (double)td5_env_int("TD5RE_AI_CREST_FLOOR", 140, 0, 1024);
    const int    dump   = td5_env_flag_off("TD5RE_AI_CREST_DUMP");
    double *slope, *len, *wid, *nx, *nz, *ux, *uz;
    int *succ, *pred;
    unsigned char *haz, *ok;
    int s, pass, kinks = 0, capped = 0, smin = -1;
    double vmin = LINE_VREF;
    td5_ai_crest_clear();
    if (n < 8 || g <= 0.0) return;
    slope = (double *)malloc((size_t)n * sizeof(double));
    len   = (double *)malloc((size_t)n * sizeof(double));
    wid   = (double *)malloc((size_t)n * sizeof(double));
    succ  = (int *)malloc((size_t)n * sizeof(int));
    pred  = (int *)malloc((size_t)n * sizeof(int));
    nx    = (double *)malloc((size_t)n * sizeof(double));     /* near-row centre */
    nz    = (double *)malloc((size_t)n * sizeof(double));
    ux    = (double *)malloc((size_t)n * sizeof(double));     /* unit direction near -> far centre */
    uz    = (double *)malloc((size_t)n * sizeof(double));
    haz   = (unsigned char *)calloc((size_t)n, 1);
    ok    = (unsigned char *)calloc((size_t)n, 1);
    s_cr_v = (float *)malloc((size_t)n * sizeof(float));
    if (!slope || !len || !wid || !succ || !pred || !nx || !nz || !ux || !uz || !haz || !ok || !s_cr_v) {
        free(slope); free(len); free(wid); free(succ); free(pred); free(nx); free(nz); free(ux); free(uz); free(haz); free(ok);
        td5_ai_crest_clear();
        return;
    }
    for (s = 0; s < n; s++) {
        double a[3], b[3], dx, dz;
        int lx, lz, rx, rz;
        s_cr_v[s] = (float)LINE_VREF;
        succ[s] = td5_track_span_succ(s);
        pred[s] = td5_track_span_pred(s);
        slope[s] = 0.0; len[s] = 1500.0; wid[s] = 0.0; nx[s] = nz[s] = 0.0; ux[s] = 0.0; uz[s] = 1.0;
        if (!td5_track_span_row_centres(s, a, b)) continue;
        dx = b[0] - a[0]; dz = b[2] - a[2];
        len[s] = sqrt(dx * dx + dz * dz);
        if (len[s] < 100.0 || len[s] > 6000.0) { len[s] = len[s] < 100.0 ? 100.0 : 6000.0; continue; }   /* a degenerate / filler span */
        slope[s] = (b[1] - a[1]) / len[s];
        nx[s] = a[0]; nz[s] = a[2]; ux[s] = dx / len[s]; uz[s] = dz / len[s];
        if (td5_track_get_span_route_frame(s, &lx, &lz, &rx, &rz))
            wid[s] = sqrt(((double)rx - lx) * ((double)rx - lx) + ((double)rz - lz) * ((double)rz - lz));
        ok[s] = 1;
    }
    for (s = 0; s < n; s++) {       /* hazards */
        const int t = td5_track_span_type(s);
        int q = s, k;
        if (!ok[s]) continue;
        if (t == 8 || t == 10) { haz[s] = 1; continue; }       /* at the span's far end */
        for (k = 0; k < 4; k++) {                              /* the road narrows from here */
            const int tq = td5_track_span_type(q);
            if (tq == 8 || tq == 10) break;                    /* a fork / corridor end: another road beyond */
            q = succ[q];
            if (q < 0 || !ok[q] || td5_track_span_type(q) == 11) break;
            if (wid[s] > 1.0 && wid[q] < narrow * wid[s]) { haz[s] = 2; break; }
        }
    }
    for (pass = 0; pass < 3; pass++) {
        kinks = 0;
        for (s = n - 1; s >= 0; s--) {
            const int p = pred[s];
            double cs[CREST_CHAIN], cl[CREST_CHAIN], cd[CREST_CHAIN];   /* slope, length, distance to the span's start */
            int cq[CREST_CHAIN], nc = 0, q, k, hz = -1;
            double dth, lo, hi, d = 0.0, vcap, hzd = 0.0;
            int it;
            if (!ok[s] || p < 0 || !ok[p]) { s_cr_v[s] = (float)LINE_VREF; continue; }
            dth = slope[p] - slope[s];
            if (dth < 0.02) { s_cr_v[s] = (float)LINE_VREF; continue; }     /* not a crest (under ~1 degree) */
            kinks++;
            for (q = s, d = 0.0; q >= 0 && nc < CREST_CHAIN; q = succ[q]) {
                if (!ok[q]) break;
                cq[nc] = q; cs[nc] = slope[q]; cl[nc] = len[q]; cd[nc] = d;
                if (hz < 0 && haz[q]) { hz = nc; hzd = d + len[q]; }
                d += len[q]; nc++;
                if (nc > 1 && q == s) break;
            }
            /* highest v in [vfloor, VREF] that meets (i) and (ii): both get harder as v grows */
            lo = vfloor; hi = LINE_VREF; vcap = LINE_VREF;
            for (it = 0; it < 24; it++) {
                const double v = it == 0 ? LINE_VREF : 0.5 * (lo + hi);
                const double fl = crest_flight(v, g, slope[p], cs, cl, nc);
                int good = 1;
                if (fl >= ignore * v) {
                    if (hz >= 0 && fl + v * settle > hzd) good = 0;
                    if (good && drift > 0.0) {      /* (iii) where the straight flight comes down against the road's line */
                        for (k = nc - 1; k > 0 && cd[k] > fl; k--) { }
                        {
                            const int ql = cq[k];
                            const double t = fl - cd[k];
                            const double rxp = nx[ql] + ux[ql] * t - nx[s], rzp = nz[ql] + uz[ql] * t - nz[s];
                            double off = ux[p] * rzp - uz[p] * rxp;
                            if (off < 0.0) off = -off;
                            if (wid[ql] > 1.0 && off > drift * wid[ql]) good = 0;
                        }
                    }
                    for (k = 1; good && k < nc; k++) {
                        const double c = (double)s_cr_v[cq[k]];
                        if (c < v) {
                            const double room = cd[k] - fl;
                            if (v * v > c * c + 2.0 * brake * (room > 0.0 ? room : 0.0)) good = 0;
                        }
                    }
                }
                if (it == 0) { if (good) break; vcap = vfloor; continue; }
                if (good) { lo = v; vcap = v; } else hi = v;
            }
            s_cr_v[s] = (float)vcap;
            if (pass == 2 && vcap < LINE_VREF - 1.0) {
                capped++;
                if (vcap < vmin) { vmin = vcap; smin = s; }
                if (dump)
                    TD5_LOG_I(LOG_TAG, "crest: span=%d kink=%.3f (slope %.3f -> %.3f) limit=%.0f u/t, flight there %.0f units; "
                              "hazard %s at span %d, %.0f units on", s, dth, slope[p], slope[s], vcap,
                              crest_flight(vcap, g, slope[p], cs, cl, nc),
                              hz < 0 ? "none (a bend, or a later limit)" : haz[cq[hz]] == 2 ? "narrower road" :
                              td5_track_span_type(cq[hz]) == 8 ? "fork" : "corridor end",
                              hz < 0 ? -1 : cq[hz], hz < 0 ? 0.0 : hzd);
            }
        }
    }
    {   /* backward braking pass on the ground: v[s] <= sqrt(v[succ]^2 + 2 a len[s]) */
        int p2;
        for (p2 = 0; p2 < 3; p2++)
            for (s = n - 1; s >= 0; s--) {
                const int q = succ[s];
                double lim;
                if (q < 0) continue;
                lim = sqrt((double)s_cr_v[q] * (double)s_cr_v[q] + 2.0 * brake * len[s]);
                if (lim < (double)s_cr_v[s]) s_cr_v[s] = (float)lim;
            }
    }
    s_cr_n = n;
    if (verbose)
        TD5_LOG_I(LOG_TAG, "crest: %d spans, %d crests (slope drop >= 0.02), %d limited by a hazard in their landing distance "
                  "(lowest %.0f u/t at span %d); g=%.2f u/t^2 settle=%.0f ticks ignore=%.0f ticks drift=%.0f%% brake=%.2f floor=%.0f",
                  n, kinks, capped, capped ? vmin : 0.0, smin, g, settle, ignore, drift * 100.0, brake, vfloor);
    free(slope); free(len); free(wid); free(succ); free(pred); free(nx); free(nz); free(ux); free(uz); free(haz); free(ok);
}

/* ------------------------------------------------------------------------
 * DEV stats: read-only observation of the racers for the evidence table.
 * ---------------------------------------------------------------------- */
#ifndef TD5RE_RELEASE
#define LINE_MILES 512   /* progress milestones every LINE_MILE_STEP spans */
#define LINE_MILE_STEP 10
typedef struct {
    int seen, launched, finished, fin_tick;
    int launch_tick, launch_prog, fin_prog;
    int stall_run, stalls, stall_ticks;
    int pw_anchor, pw_live;     /* [integ round Z] progress-watch stall: accumulated-span anchor */
    int spin_run, spin_out, spinning, spins;
    int wall_ticks, ticks;
    int mile_n;
    int mile[LINE_MILES];
} LineStat;
static LineStat s_st[TD5_MAX_RACER_SLOTS];
static int s_stats_on = -1;
static int s_reported;

void td5_ai_line_stats_force(int on) { s_stats_on = on ? 1 : 0; }

int td5_ai_line_stats_get(int slot, int *fin_tick, int *stalls, int *spins)
{
    const LineStat *st;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    st = &s_st[slot];
    if (fin_tick) *fin_tick = st->fin_tick;
    if (stalls) *stalls = st->stalls;
    if (spins) *spins = st->spins;
    return st->finished;
}

void td5_ai_line_stats_reset(void)
{
    memset(s_st, 0, sizeof s_st);
    s_reported = 0;
    if (s_stats_on < 0) s_stats_on = td5_env_flag_off("TD5RE_AI_LINE_STATS");
}

void td5_ai_line_stats_tick(int slot)
{
    TD5_Actor *a;
    LineStat *st;
    int32_t v;
    double vx, vz, sp2;
    if (s_stats_on <= 0 || slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    a = td5_game_get_actor(slot);
    if (!a) return;
    st = &s_st[slot];
    st->seen = 1;
    if (st->finished) return;
    if (td5_game_slot_is_finished(slot)) {
        st->finished = 1;
        st->fin_tick = g_td5.simulation_tick_counter;
        st->fin_prog = td5_game_get_slot_progress(slot);
        TD5_LOG_I(LOG_TAG, "line_stats_finish: slot=%d tick=%d", slot, st->fin_tick);
        return;
    }
    v = a->longitudinal_speed;
    if (v < 0) v = -v;
    if (v > 0x3000 && !st->launched) {
        st->launched = 1;
        st->launch_tick = g_td5.simulation_tick_counter;
        st->launch_prog = td5_game_get_slot_progress(slot);
    }
    if (!st->launched) return;
    {   /* [integ round Z] DEV: TD5RE_AI_LINE_TRACE=<slot> logs that slot's speed and track position
         * every tick (the evidence that a counted stall is a stop and a slow corner is not) */
        static int s_trace = -2;
        if (s_trace == -2) s_trace = td5_env_int("TD5RE_AI_LINE_TRACE", -1, -1, TD5_MAX_RACER_SLOTS - 1);
        if (slot == s_trace)
            TD5_LOG_I(LOG_TAG, "line_trace: slot=%d tick=%d span=%d acc=%d lspd=%d brk=%d thr=%d",
                      slot, g_td5.simulation_tick_counter, (int)a->track_span_normalized,
                      (int)(int16_t)a->track_span_accumulated, (int)a->longitudinal_speed,
                      (int)a->brake_flag, (int)a->encounter_steering_cmd);
    }
    {   /* progress milestones: tick at which launch + k*STEP spans was first reached */
        int cov = td5_game_get_slot_progress(slot) - st->launch_prog;
        while (st->mile_n < LINE_MILES && cov >= st->mile_n * LINE_MILE_STEP)
            st->mile[st->mile_n++] = g_td5.simulation_tick_counter;
    }
    st->ticks++;
    if (a->track_contact_flag) st->wall_ticks++;
    /* [integ round Z] STALL = the progress watch's definition (round Y, td5_ai_progress_watch_tick):
     * the car's accumulated span (+0x84) stays within TD5RE_PROGRESS_WATCH_SPANS (2) spans of its
     * anchor for TD5RE_PROGRESS_WATCH_TICKS (90) ticks = it is not getting anywhere (stopped, wedged,
     * rocking on a wall). A car braking hard into a corner on a clear road still moves along the
     * track and is not a stall. The old rule (crawling < 24 u/t for 45 ticks, speed only) counted
     * exactly that braking: TD5RE_AI_LINE_STALL_SPEED=1 brings it back (A/B). */
    {
        static int s_rule = -1, s_pw_ticks, s_pw_spans;
        if (s_rule < 0) {
            s_rule     = td5_env_flag_off("TD5RE_AI_LINE_STALL_SPEED");
            s_pw_ticks = td5_env_int("TD5RE_PROGRESS_WATCH_TICKS", 90, 10, 100000);
            s_pw_spans = td5_env_int("TD5RE_PROGRESS_WATCH_SPANS", 2, 1, 1000);
            TD5_LOG_I(LOG_TAG, "line_stats: stall = %s", s_rule ? "< 24 u/t for 45 ticks (old)"
                      : "progress watch (< TD5RE_PROGRESS_WATCH_SPANS spans in TD5RE_PROGRESS_WATCH_TICKS ticks)");
        }
        if (!s_rule) {
            const int acc = (int)(int16_t)a->track_span_accumulated;
            int d;
            if (!st->pw_live) { st->pw_live = 1; st->pw_anchor = acc; st->stall_run = 0; }
            d = acc - st->pw_anchor; if (d < 0) d = -d;
            if (d >= s_pw_spans) { st->pw_anchor = acc; st->stall_run = 0; }
            else if (++st->stall_run == s_pw_ticks) {
                st->stalls++;
                TD5_LOG_I(LOG_TAG, "line_stats_stall: slot=%d tick=%d span=%d cov=%d (no 2 spans in %d ticks)",
                          slot, g_td5.simulation_tick_counter, (int)a->track_span_normalized,
                          td5_game_get_slot_progress(slot) - st->launch_prog, s_pw_ticks);
            }
            if (st->stall_run >= s_pw_ticks) st->stall_ticks++;
            goto spin_check;
        }
    }
    /* old: crawling (< 24 u/t) for 45 ticks after the launch */
    if (v < 0x1800) {
        if (++st->stall_run == 45) {
            st->stalls++;
            TD5_LOG_I(LOG_TAG, "line_stats_stall: slot=%d tick=%d span=%d cov=%d",
                      slot, g_td5.simulation_tick_counter, (int)a->track_span_normalized,
                      td5_game_get_slot_progress(slot) - st->launch_prog);
        }
        if (st->stall_run >= 45) st->stall_ticks++;
    } else {
        st->stall_run = 0;
    }
spin_check:
    /* spin: velocity more than 0x600 (135 deg) off the heading, at speed, 3 ticks */
    vx = (double)a->linear_velocity_x; vz = (double)a->linear_velocity_z;
    sp2 = sqrt(vx * vx + vz * vz);
    {
        int head = ((int)a->euler_accum.yaw >> 8) & 0xFFF;
        int vh = (int)(atan2(vx, vz) * (4096.0 / (2.0 * 3.14159265358979323846))) & 0xFFF;
        int mis = (vh - head) & 0xFFF;
        if (mis > 0x800) mis -= 0x1000;
        if (mis < 0) mis = -mis;
        if (sp2 > 8192.0 && mis > 0x600) {
            if (!st->spinning && ++st->spin_run >= 3) {
                st->spinning = 1; st->spins++; st->spin_out = 0;
                TD5_LOG_I(LOG_TAG, "line_stats_spin: slot=%d tick=%d span=%d cov=%d",
                          slot, g_td5.simulation_tick_counter, (int)a->track_span_normalized,
                          td5_game_get_slot_progress(slot) - st->launch_prog);
            }
        } else {
            st->spin_run = 0;
            if (st->spinning && mis < 0x280 && ++st->spin_out >= 15) st->spinning = 0;
        }
    }
}

void td5_ai_line_stats_report(const char *why)
{
    int s, ring = td5_track_get_ring_length();
    if (s_stats_on <= 0 || s_reported) return;
    s_reported = 1;
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        LineStat *st = &s_st[s];
        if (!st->seen) continue;
        TD5_LOG_I(LOG_TAG, "line_stats: why=%s slot=%d fin=%d fin_tick=%d end_tick=%d progress=%d ring=%d laps=%d "
                  "circuit=%d stalls=%d stall_ticks=%d spins=%d wall_pct=%.1f line=%d launch_tick=%d launch_prog=%d fin_prog=%d",
                  why, s, st->finished, st->fin_tick, g_td5.simulation_tick_counter,
                  td5_game_get_slot_progress(s), ring, g_td5.circuit_lap_count,
                  g_td5.track_type == TD5_TRACK_CIRCUIT, st->stalls, st->stall_ticks, st->spins,
                  st->ticks ? 100.0 * st->wall_ticks / st->ticks : 0.0, s_count > 0,
                  st->launch_tick, st->launch_prog, st->fin_prog);
        {   /* milestones, 100 per line (the log line buffer is 2 KB) */
            int k0;
            for (k0 = 0; k0 < st->mile_n; k0 += 100) {
                char buf[1024];
                int k, o = 0;
                for (k = k0; k < st->mile_n && k < k0 + 100 && o < (int)sizeof buf - 12; k++)
                    o += snprintf(buf + o, sizeof buf - (size_t)o, k > k0 ? ",%d" : "%d", st->mile[k]);
                buf[o] = 0;
                TD5_LOG_I(LOG_TAG, "line_stats_mile: slot=%d step=%d k0=%d ticks=%s",
                          s, LINE_MILE_STEP, k0, buf);
            }
        }
    }
}
#else
void td5_ai_line_stats_reset(void) {}
void td5_ai_line_stats_tick(int slot) { (void)slot; }
void td5_ai_line_stats_report(const char *why) { (void)why; }
void td5_ai_line_stats_force(int on) { (void)on; }
int td5_ai_line_stats_get(int slot, int *fin_tick, int *stalls, int *spins)
{ (void)slot; if (fin_tick) *fin_tick = 0; if (stalls) *stalls = 0; if (spins) *spins = 0; return 0; }
#endif
