/*
 * td5_tg_divided.c -- auto-track DIVIDED stretches: an oncoming carriageway apart from the race road (PORT-ONLY, round F FD feature 5)
 *
 * A divided stretch is a run of main spans where the oncoming carriageway leaves the race road and runs beside it on the
 * LEFT (traffic keeps right), with its own lane count (never equal to the race road's), a median between them, and,
 * rolled, a height step (split level, retaining wall) or a short PARTING of the two alignments. At both ends the
 * oncoming carriageway tapers into the race road's left edge.
 *
 * Mariano (2026-12-04): BOTH carriageways are drivable. A stretch is a LEFT FORK of kind TG_FORK_DIVIDED: at the mouth
 * the road's left n_on lanes leave as the corridor (the oncoming carriageway) and the right n_race lanes go on as the race
 * carriageway (lanes(F) = n_race + n_on, the fork arithmetic). The walker, progress, checkpoints and the AI fork roll
 * treat it like any fork corridor; the corridor's rows are frames (s_ra_frame: centre, tangent, height) built from
 * tg_div_row, so the split level and the parting ride the same strip / mesh / network code as a roundabout corridor.
 * Traffic: the race carriageway's lanes all run forward, the corridor's all oncoming (the 'LDIR' strip trailer).
 *
 * TD5RE_TG_DIVIDED: 0 = off, -1 = rolled 0..3 stretches per seed (default), N = N stretches (town or not).
 * Where (Mariano: mostly country and outskirts, town boulevards allowed): a rolled stretch stands in town only on a
 * TD5RE_TG_DIVIDED_TOWN_PCT roll (25). The taper grows with the median, about 10 degrees at most
 * (TD5RE_TG_DIVIDED_TAPER_SCALE 8: taper = 8 x median / lane width spans, 10..20). Past the oncoming carriageway's outer
 * edge: its pavement or verge, tree line and town buildings (the fork corridor flank set, TD5RE_TG_DIVIDED_FLANK).
 * Rolled per stretch: length TD5RE_TG_DIVIDED_LEN_MIN..MAX spans (30..120), oncoming lanes 1..3 and race lanes 2..4
 * (never equal, summing to the road's lanes), median TD5RE_TG_DIVIDED_MEDIAN_MIN..MAX m (3..12), split level up to TD5RE_TG_DIVIDED_STEP m (4) where
 * the ground beside the road is that much higher or lower, parting up to TD5RE_TG_DIVIDED_PART m (60) one stretch in
 * four. Dressing by biome: concrete barrier (split level, narrow median, country), grass + trees (wide flat median),
 * kerb + lamp posts (town).
 */
#include "td5_trackgen_internal.h"
#include "td5_tg_world.h"
#include "td5_config.h"
#include "td5_platform.h"
#include <math.h>
#include <string.h>

#define LOG_TAG "track"
#define TG_DIV_MAX     8
#define TG_DIV_TAPER   10                /* least spans over which the oncoming carriageway leaves / rejoins the race road */
#define TG_DIV_PER_M   (1500.0 / 3.65)   /* raw units per metre: a 3.65 m lane is TD5_TG_LANE_WIDTH */

typedef struct {
    int    lo, hi;        /* main spans lo..hi (rows lo..hi+1) */
    int    n_on, n_race;  /* lanes: oncoming carriageway, race road */
    double median;        /* raw, flat median width at full separation */
    double step;          /* raw, oncoming carriageway height above the race road at full separation (signed) */
    double part;          /* raw, extra lateral parting at the middle of the stretch */
    int    style;         /* 0 barrier, 1 grass + trees, 2 kerb + lamps */
    int    taper;         /* spans over which it leaves / rejoins the race road (tg_div_taper) */
} TG_Div;

static TG_Div s_div[TG_DIV_MAX];
static int    s_div_n;

int tg_div_count(void) { return s_div_n; }

static int tg_div_of(int si)
{
    int i;
    for (i = 0; i < s_div_n; i++) if (si >= s_div[i].lo && si <= s_div[i].hi) return i;
    return -1;
}

int tg_div_span(int si) { return tg_div_of(si) >= 0; }

/* full-separation weight of row k of stretch d: 0 at both ends, 1 past the tapers (smoothstep) */
static double tg_div_t(const TG_Div *d, int row)
{
    const int e = (row - d->lo < d->hi + 1 - row) ? row - d->lo : d->hi + 1 - row;
    double t = (double)e / (double)(d->taper > 0 ? d->taper : TG_DIV_TAPER);
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

/* The oncoming carriageway at main row `row` (lo..hi+1): centre, height, width, and the lateral of its inner edge and
 * outer edge off the main node (+ = left). Returns 0 outside every stretch. */
int tg_div_row(const TG_NodeList *nl, int row, double *cx, double *cy, double *cz, double *w,
               double *lat_in, double *lat_out)
{
    int i;
    for (i = 0; i < s_div_n; i++) {
        const TG_Div *d = &s_div[i];
        const TG_Node *n;
        double t, hw, wo, li, pm;
        if (row < d->lo || row > d->hi + 1 || row >= nl->count) continue;
        n = &nl->v[row];
        t = tg_div_t(d, row);
        hw = n->width * 0.5;
        /* the corridor carries the road's left n_on lanes (fork split); its inner edge starts at the race carriageway's
         * left edge (hw - wo) and eases out by the median, plus the parting at the middle */
        wo = n->width * (double)d->n_on / (double)(d->n_on + d->n_race);
        pm = (d->hi > d->lo) ? sin(TD5_TG_PI * (double)(row - d->lo) / (double)(d->hi + 1 - d->lo)) : 0.0;
        li = hw - wo + d->median * t + d->part * pm * pm * t;
        if (cx) *cx = n->x + n->tz * (li + wo * 0.5);
        if (cz) *cz = n->z - n->tx * (li + wo * 0.5);
        if (cy) *cy = n->y + d->step * t;
        if (w)  *w  = wo;
        if (lat_in)  *lat_in  = li;
        if (lat_out) *lat_out = li + wo;
        return 1;
    }
    return 0;
}

/* main span si lies within `pad` spans of a stretch */
int tg_div_near(int si, int pad)
{
    int i;
    for (i = 0; i < s_div_n; i++) if (si >= s_div[i].lo - pad && si <= s_div[i].hi + pad) return 1;
    return 0;
}

/* scenery clearance: the outer edge of the oncoming carriageway on the left of main span si (both rows), or 0 */
double tg_div_reach(const TG_NodeList *nl, int si, double side)
{
    double o0 = 0.0, o1 = 0.0;
    if (side <= 0.0 || tg_div_of(si) < 0) return 0.0;
    tg_div_row(nl, si, NULL, NULL, NULL, NULL, NULL, &o0);
    if (si + 1 < nl->count) tg_div_row(nl, si + 1, NULL, NULL, NULL, NULL, NULL, &o1);
    return (o0 > o1) ? o0 : o1;
}

/* the window may hold a stretch: no fork / roundabout window (with its widening), no bridge or tunnel, one lane count,
 * away from the grid and the finish run-off */
static int tg_div_window_ok(const TG_NodeList *nl, int lo, int hi, int ring)
{
    int s, f;
    const int pad = TG_DIV_TAPER;
    if (lo - pad < TD5_TG_GRID_SPAN + 30 || hi + pad >= tg_finish_span(ring) - 20 || hi + 2 >= nl->count) return 0;
    for (f = 0; f < s_fork_count; f++)
        if (hi + pad >= s_forks[f].F - TD5_TG_BRANCH_WIDEN - 4 && lo - pad <= s_forks[f].R + 4) return 0;
    for (s = lo - TD5_TG_BRANCH_WIDEN - 3; s <= hi + 3; s++) {   /* one lane count over the fork's widened approach */
        if (tg_struct_kind(s) != TG_ST_NONE) return 0;
        if (nl->v[s].lanes != nl->v[lo].lanes) return 0;
    }
    if (nl->v[lo].lanes < 3 || nl->v[lo].lanes > 7) return 0;   /* race 2..4 + oncoming 1..3, never equal */
    for (f = 0; f < s_div_n; f++)
        if (hi + 2 * pad >= s_div[f].lo && lo - 2 * pad <= s_div[f].hi) return 0;
    return 1;
}

/* no water under the oncoming carriageway or the median */
static int tg_div_dry(const TG_NodeList *nl, const TG_Div *d)
{
    int r;
    for (r = d->lo; r <= d->hi + 1; r += 2) {
        double cx, cz, li, lo_;
        const TG_Node *n = &nl->v[r];
        if (!tg_div_row(nl, r, &cx, NULL, &cz, NULL, &li, &lo_)) continue;
        if (tg_world_is_water(cx, cz)) return 0;
        if (tg_world_is_water(n->x + n->tz * li, n->z - n->tx * li)) return 0;
    }
    return 1;
}

/* the corridor must not fold: a row's lateral times its turn per span stays well under a span */
static int tg_div_no_fold(const TG_NodeList *nl, const TG_Div *d)
{
    int r;
    for (r = d->lo; r <= d->hi; r++) {
        double lo_ = 0.0, dd;
        if (!tg_div_row(nl, r, NULL, NULL, NULL, NULL, NULL, &lo_)) continue;
        dd = nl->v[r].tx * nl->v[r + 1].tx + nl->v[r].tz * nl->v[r + 1].tz;
        if (dd > 1.0) dd = 1.0;
        if (dd < -1.0) dd = -1.0;
        if (lo_ * acos(dd) > 0.5 * (double)TD5_TG_SPAN_LENGTH) return 0;
    }
    return 1;
}

void tg_div_plan(const TG_NodeList *nl, int ring)
{
    const int knob = td5_env_int("TD5RE_TG_DIVIDED", -1, -1, TG_DIV_MAX);   /* default: rolled 0..3 per seed */
    const int lmin = td5_env_int("TD5RE_TG_DIVIDED_LEN_MIN", 30, 12, 300);
    int lmax = td5_env_int("TD5RE_TG_DIVIDED_LEN_MAX", 120, 12, 300);
    const int mmin = td5_env_int("TD5RE_TG_DIVIDED_MEDIAN_MIN", 3, 1, 40);
    int mmax = td5_env_int("TD5RE_TG_DIVIDED_MEDIAN_MAX", 12, 1, 40);
    const int stepmax = td5_env_int("TD5RE_TG_DIVIDED_STEP", 4, 0, 10);
    const int partmax = td5_env_int("TD5RE_TG_DIVIDED_PART", 60, 0, 150);
    const int townpct = td5_env_int("TD5RE_TG_DIVIDED_TOWN_PCT", 25, 0, 100);
    const unsigned salt = 0x44495644u + s_fork_plan_seed * 2654435761u;   /* 'DIVD' */
    int want, part, a = TD5_TG_GRID_SPAN + 40, b = tg_finish_span(ring) - 40, i;
    s_div_n = 0;
    if (knob == 0 || !nl || b - a < 200) {
        if (knob != 0) TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] no stretch: lap window %d..%d too short", a, b);
        return;
    }
    if (lmax < lmin) lmax = lmin;
    if (mmax < mmin) mmax = mmin;
    want = (knob > 0) ? knob : (int)(tg_roll_hash_at(salt, 0) % 4u);
    if (want <= 0) { TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] none this seed"); return; }
    for (part = 0; part < want && s_div_n < TG_DIV_MAX; part++) {
        const int p0 = a + (b - a) * part / want, p1 = a + (b - a) * (part + 1) / want;
        const int L = lmin + (int)(tg_roll_hash_at(salt, 10 + part) % (unsigned)(lmax - lmin + 1));
        /* Mariano: mostly country and outskirts, town boulevards allowed. This stretch may stand in town (biome
         * urbanity 2+) only on a TD5RE_TG_DIVIDED_TOWN_PCT roll (default 25); otherwise it looks for a country or
         * outskirts window in its part of the lap and, with none, the part gets no stretch. */
        const int town_ok = knob > 0 || (int)(tg_roll_hash_at(salt, 40 + part) % 100u) < townpct;
        int lo, found = 0, c_app = 0, c_run = 0, c_win = 0, c_town = 0, c_split = 0, c_dry = 0;
        /* pass 0: this stretch's own part of the lap; pass 1, when that part had no room (forks, lane changes and
         * structures crowd it): anywhere in the lap that is still free. The 40-seed sweep lost 26 of 43 rolled
         * stretches to "no room" with the part-only search. TD5RE_TG_DIVIDED_ANYWHERE=0 = part only. */
        int pass, s0 = p0, s1 = p1;
        for (pass = 0; pass < 2 && !found; pass++) {
        if (pass == 1) {
            if (!td5_env_flag_on("TD5RE_TG_DIVIDED_ANYWHERE")) break;
            s0 = a; s1 = b;
        }
        for (lo = s0 + (int)(tg_roll_hash_at(salt, 20 + part + 8 * pass) % 40u); lo + lmin < s1 && !found; lo += 4) {
            TG_Div d;
            /* the longest run from lo with one lane count (the fork arithmetic needs it over the widened approach too),
             * no bridge / tunnel and no lifted span (a pier brace would cross under the oncoming carriageway), capped by
             * the rolled length: the stretch is as long as the road allows, at least TD5RE_TG_DIVIDED_LEN_MIN */
            int hi = lo - 1, q;
            if (lo - TD5_TG_BRANCH_WIDEN - 3 < 1) continue;
            for (q = lo - TD5_TG_BRANCH_WIDEN - 3; q < lo; q++)
                if (nl->v[q].lanes != nl->v[lo].lanes || tg_struct_kind(q) != TG_ST_NONE) break;
            if (q < lo) { c_app++; continue; }
            for (q = lo; q < lo + L && q + 4 < nl->count && q + 4 < s1; q++) {
                if (nl->v[q + 3].lanes != nl->v[lo].lanes || tg_struct_kind(q + 3) != TG_ST_NONE) break;
                if (nl->v[q].y - tg_local_ground_y(nl, q) > TD5_TG_BRIDGE_MIN_LIFT * 0.8) break;
                hi = q;
            }
            if (hi - lo + 1 < lmin) { c_run++; continue; }
            double side_dy = 0.0;
            int r, nr = 0;
            unsigned h;
            if (!tg_div_window_ok(nl, lo, hi, ring)) { c_win++; continue; }
            if (!town_ok && k_biomes[tg_scenery_biome_index((lo + hi) / 2)].urbanity >= 2) { c_town++; continue; }
            memset(&d, 0, sizeof d);
            d.lo = lo; d.hi = hi;
            h = tg_roll_hash_at(salt, 30 + part);
            {   /* the road's lanes split as race + oncoming: oncoming 1..3 (rolled first choice), race 2..4, never equal */
                const int L0 = nl->v[lo].lanes;
                int q, ok = 0;
                for (q = 0; q < 3 && !ok; q++) {
                    const int on = 1 + (int)((h + (unsigned)q) % 3u), ra = L0 - on;
                    if (ra >= 2 && ra <= 4 && ra != on) { d.n_on = on; d.n_race = ra; ok = 1; }
                }
                if (!ok) { c_split++; continue; }
            }
            d.median = (double)(mmin + (int)((h >> 4) % (unsigned)(mmax - mmin + 1))) * TG_DIV_PER_M;
            /* the taper grows with the median: the oncoming carriageway leaves the race road at about 10 degrees at most
             * (smoothstep peak slope 1.5 * median / taper length). With a flat 10 spans an 8.9 m median left at 25
             * degrees on seed 99991 (F=1531, on a bend) and oncoming traffic backing out of it overshot into the rail at
             * the mouth, turned round and drove up the race carriageway. Each taper leaves 8 spans of full separation
             * between them; a stretch too short for its median's taper gets a narrower median (3 m at least).
             * TD5RE_TG_DIVIDED_TAPER_SCALE=0 = the flat 10 spans. */
            {
                const int sc = td5_env_int("TD5RE_TG_DIVIDED_TAPER_SCALE", 8, 0, 40);
                const int avail = (hi - lo + 2) / 2 - 4;
                int tp = TG_DIV_TAPER;
                if (sc > 0) {
                    tp = (int)(sc * d.median / TD5_TG_LANE_WIDTH + 0.5);
                    if (tp > 20) tp = 20;
                    if (tp > avail) {
                        tp = (avail > TG_DIV_TAPER) ? avail : TG_DIV_TAPER;
                        if (d.median > (double)tp * TD5_TG_LANE_WIDTH / sc) d.median = (double)tp * TD5_TG_LANE_WIDTH / sc;
                        if (d.median < (double)mmin * TG_DIV_PER_M) d.median = (double)mmin * TG_DIV_PER_M;
                    }
                    if (tp < TG_DIV_TAPER) tp = TG_DIV_TAPER;
                }
                d.taper = tp;
            }
            /* split level: the ground where the oncoming carriageway would lie, against the road */
            for (r = lo + d.taper; r <= hi + 1 - d.taper; r += 3) {
                const TG_Node *n = &nl->v[r];
                const double lat = n->width * 0.5 + d.median + (double)d.n_on * TD5_TG_LANE_WIDTH * 0.5;
                side_dy += tg_world_h(n->x + n->tz * lat, n->z - n->tx * lat) - n->y; nr++;
            }
            if (nr > 0) side_dy /= nr;
            if (stepmax > 0 && fabs(side_dy) > 1.5 * TG_DIV_PER_M) {
                const double cap = (double)stepmax * TG_DIV_PER_M;
                d.step = (side_dy > cap) ? cap : (side_dy < -cap ? -cap : side_dy);
            } else if (stepmax > 1 && ((h >> 20) & 3u) == 0) {
                /* rolled split level, one stretch in four (Mariano: a rolled mix): the ground beside the road is nearly
                 * level, so the step goes the way it leans, 1.5 m up to TD5RE_TG_DIVIDED_STEP */
                const double mag = (1.5 + (double)((h >> 22) % (unsigned)(stepmax * 2 - 2)) * 0.5) * TG_DIV_PER_M;
                d.step = (side_dy < 0.0 || (side_dy == 0.0 && ((h >> 26) & 1u))) ? -mag : mag;
            }
            /* no parting on a ONE-lane oncoming side: the S-bend it makes in a single lane jammed the field (seeds 2029
             * and 2031, partings of 29-30 m over ~34 spans: five racers piled up in one lane and in-place recovery put
             * them back into the pile) */
            if (partmax > 0 && ((h >> 12) & 3u) == 0 && (d.n_on >= 2 || !td5_env_flag_on("TD5RE_TG_DIVIDED_PART_MIN2")))
                d.part = (double)(20 + (int)((h >> 14) % (unsigned)(partmax > 20 ? partmax - 19 : 1))) * TG_DIV_PER_M;
            {   /* DEV / frames: TD5RE_TG_DIVIDED_FORCE_STEP=<m> (signed) and TD5RE_TG_DIVIDED_FORCE_PART=<m> */
                const int fs = td5_env_int("TD5RE_TG_DIVIDED_FORCE_STEP", 0, -10, 10);
                const int fp = td5_env_int("TD5RE_TG_DIVIDED_FORCE_PART", 0, 0, 150);
                if (fs != 0) d.step = (double)fs * TG_DIV_PER_M;
                if (fp > 0)  d.part = (double)fp * TG_DIV_PER_M;
            }
            {
                const int urb = k_biomes[tg_scenery_biome_index((lo + hi) / 2)].urbanity;
                d.style = (urb >= 2) ? 2 : (d.step != 0.0 || d.median < 5.0 * TG_DIV_PER_M) ? 0 : 1;
            }
            s_div[s_div_n] = d;
            s_div_n++;                                     /* tg_div_row reads it */
            if (!tg_div_dry(nl, &d) || !tg_div_no_fold(nl, &d)) {
                /* a parting too wide for this bend: narrower, 10 m at a time down to 20 m */
                int fit = 0;
                while (d.part > 20.5 * TG_DIV_PER_M && !fit) {
                    d.part -= 10.0 * TG_DIV_PER_M;
                    if (d.part < 20.0 * TG_DIV_PER_M) d.part = 20.0 * TG_DIV_PER_M;
                    s_div[s_div_n - 1] = d;
                    fit = tg_div_dry(nl, &d) && tg_div_no_fold(nl, &d);
                }
                if (fit) TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] spans %d..%d: parting narrowed to %.0f m to fit the bend",
                                   lo, hi, d.part / TG_DIV_PER_M);
                /* a parting or a step that will not fit here: the same window plain, rather than no stretch */
                else if (d.part > 0.0 || d.step != 0.0) {
                    d.part = 0.0; d.step = 0.0;
                    s_div[s_div_n - 1] = d;
                    if (!tg_div_dry(nl, &d) || !tg_div_no_fold(nl, &d)) { s_div_n--; c_dry++; continue; }
                    TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] spans %d..%d: the parting / step did not fit, built plain", lo, hi);
                } else { s_div_n--; c_dry++; continue; }
            }
            found = 1;
            TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] stretch %d spans %d..%d: race %d lanes, oncoming %d, median %.1f m "
                      "(taper %d), step %+.1f m, parting %.0f m, %s", s_div_n - 1, d.lo, d.hi, d.n_race, d.n_on,
                      d.median / TG_DIV_PER_M, d.taper, d.step / TG_DIV_PER_M, d.part / TG_DIV_PER_M,
                      d.style == 0 ? "barrier" : d.style == 1 ? "grass + trees" : "kerb + lamps");
        }
        }   /* pass */
        if (!found) TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] no room for stretch %d in %d..%d (approach %d, run %d, "
                              "window %d, town %d, lane split %d, water / fold %d)", part, p0, p1, c_app, c_run, c_win,
                              c_town, c_split, c_dry);
    }
    tg_div_log_medians(nl);
    /* each stretch becomes a LEFT fork: F = lo - 1, rows lo .. hi + 1 = F + 1 .. R, corridor frames from tg_div_row */
    for (i = 0; i < s_div_n && s_fork_count < TD5_TG_BRANCH_MAX; i++) {
        const TG_Div *d = &s_div[i];
        TG_Fork *fk = &s_forks[s_fork_count];
        const int F = d->lo - 1, L = d->hi - d->lo + 1;
        int k;
        if (L + 1 > TD5_TG_BYPASS_MAXK) continue;
        memset(fk, 0, sizeof *fk);
        fk->F = F; fk->len = L; fk->R = F + 1 + L; fk->sep = 1.0; fk->clen = L;
        fk->lanes = d->n_on + d->n_race; fk->kind = TG_FORK_DIVIDED;
        fk->main_lanes = d->n_race; fk->br_lanes = d->n_on;
        fk->fm = (double)d->n_race / (double)fk->lanes; fk->fb = (double)d->n_on / (double)fk->lanes;
        fk->side = 1;
        for (k = 0; k <= L; k++) {
            const TG_Node *n = &nl->v[F + 1 + k];
            double cx, cy, cz, w, li, lo_;
            tg_div_row(nl, F + 1 + k, &cx, &cy, &cz, &w, &li, &lo_);
            s_ra_frame[s_fork_count].cx[k] = cx; s_ra_frame[s_fork_count].cz[k] = cz;
            s_ra_frame[s_fork_count].tx[k] = n->tx; s_ra_frame[s_fork_count].tz[k] = n->tz;
            s_ra_frame[s_fork_count].dy[k] = cy - n->y;
            s_bypass_lat[s_fork_count][k] = li + w * 0.5;
        }
        s_ra_frame[s_fork_count].n = L + 1;
        s_ra_frame[s_fork_count].arm_len[0] = s_ra_frame[s_fork_count].arm_len[1] = s_ra_frame[s_fork_count].arm_len[2] = 0.0;
        TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] fork F=%d L=%d R=%d lanes %d -> race %d + oncoming %d (corridor LEFT)",
                  F, L, fk->R, fk->lanes, d->n_race, d->n_on);
        s_fork_count++;
    }
    if (s_div_n > 0) {   /* fork order = F order; corridors are appended after the ring in that order (cbase) */
        int a2, b2, off = ring, f2;
        for (a2 = 1; a2 < s_fork_count; a2++)
            for (b2 = a2; b2 > 0 && s_forks[b2].F < s_forks[b2 - 1].F; b2--) {
                TG_Fork t = s_forks[b2]; s_forks[b2] = s_forks[b2 - 1]; s_forks[b2 - 1] = t;
                { TG_RaFrame u = s_ra_frame[b2]; s_ra_frame[b2] = s_ra_frame[b2 - 1]; s_ra_frame[b2 - 1] = u; }
                for (f2 = 0; f2 < TD5_TG_BYPASS_MAXK; f2++) {
                    double u = s_bypass_lat[b2][f2]; s_bypass_lat[b2][f2] = s_bypass_lat[b2 - 1][f2]; s_bypass_lat[b2 - 1][f2] = u;
                }
            }
        for (a2 = 0; a2 < s_fork_count; a2++) { s_forks[a2].cbase = off + 1; off += 1 + tg_fork_clen(a2); }
    }
}

/* ------------------------------------------------------------------------------------------------ geometry -- */

static int tg_div_quad(TG_Buf *blk, size_t *moff, int *nmesh, int maxmesh, int page, int si, int kind,
                       const double *x, const double *y, const double *z, double ulen, double vlen)
{
    double uu[4], vv[4];
    int sn = 1;
    if (*nmesh + 1 >= maxmesh) return 1;
    uu[0] = 0.0; vv[0] = 0.0; uu[1] = ulen; vv[1] = 0.0; uu[2] = ulen; vv[2] = vlen; uu[3] = 0.0; vv[3] = vlen;
    moff[(*nmesh)++] = blk->len;
    if (!tg_write_quad_mesh(blk, x, y, z, uu, vv, 4, &page, &sn, 1)) return 0;
    tg_guard_mark(moff[*nmesh - 1], blk->len, kind, si);
    return 1;
}

/* One main span's share of a divided stretch: the oncoming carriageway's road surface, the median, a retaining wall
 * where the two carriageways are at different heights, and the median's dressing. */
int tg_div_emit_span(const TG_NodeList *nl, int si, TG_Buf *blk, size_t *moff, int *nmesh, int maxmesh)
{
    const int di = tg_div_of(si);
    const TG_Div *d;
    TG_Node q[2];
    TG_NodeList qnl;
    double cx[2], cy[2], cz[2], w[2], li[2], lo_[2];
    int r;
    if (di < 0 || si + 1 >= nl->count) return 1;
    d = &s_div[di];
    for (r = 0; r < 2; r++)
        if (!tg_div_row(nl, si + r, &cx[r], &cy[r], &cz[r], &w[r], &li[r], &lo_[r])) return 1;
    if (w[0] < 1.0 && w[1] < 1.0) return 1;
    (void)q; (void)qnl;   /* the corridor's road surface is the fork corridor's own mesh (td5_trackgen.c) */
    /* median: from the race road's left edge to the oncoming carriageway's inner edge */
    {
        const TG_Node *a = &nl->v[si], *b = &nl->v[si + 1];
        const double ha = a->width * 0.5 - w[0], hb = b->width * 0.5 - w[1];   /* the race carriageway's left edge */
        const double lift = (d->style == 1) ? 120.0 : (d->style == 2) ? 150.0 : 0.0;
        double x[4], y[4], z[4];
        const double ya = a->y, yb = b->y;
        const double gap0 = li[0] - ha, gap1 = li[1] - hb;
        if (gap0 > 50.0 || gap1 > 50.0) {
            /* top: near-inner (road edge), near-outer, far-outer, far-inner -- low lateral first, as the gore */
            x[0] = a->x + a->tz * li[0]; z[0] = a->z - a->tx * li[0]; y[0] = (d->step > 0.0 ? ya : cy[0]) + lift;
            x[1] = a->x + a->tz * ha;    z[1] = a->z - a->tx * ha;    y[1] = ya + lift;
            x[2] = b->x + b->tz * hb;    z[2] = b->z - b->tx * hb;    y[2] = yb + lift;
            x[3] = b->x + b->tz * li[1]; z[3] = b->z - b->tx * li[1]; y[3] = (d->step > 0.0 ? yb : cy[1]) + lift;
            if (!tg_div_quad(blk, moff, nmesh, maxmesh,
                             d->style == 1 ? tg_r8_median_page(si, TD5_TG_PAGE_GREEN) :
                             d->style == 2 ? TD5_TG_PAGE_SIDEWALK : TD5_TG_PAGE_SIDEWALK,
                             si, TG_GK_DIVIDED, x, y, z, (gap0 + gap1) * 0.5 / 1500.0, 1.0)) return 0;
            /* kerb faces of a raised median, both edges */
            if (lift > 0.0) {
                double kx[4], ky[4], kz[4];
                int e;
                for (e = 0; e < 2; e++) {
                    const double la = e ? li[0] : ha, lb = e ? li[1] : hb;
                    const double base_a = e ? cy[0] : ya, base_b = e ? cy[1] : yb;
                    kx[0] = a->x + a->tz * la; kz[0] = a->z - a->tx * la; ky[0] = base_a - 40.0;
                    kx[1] = b->x + b->tz * lb; kz[1] = b->z - b->tx * lb; ky[1] = base_b - 40.0;
                    kx[2] = kx[1]; kz[2] = kz[1]; ky[2] = (e && d->step > 0.0 ? yb : base_b) + lift;
                    kx[3] = kx[0]; kz[3] = kz[0]; ky[3] = (e && d->step > 0.0 ? ya : base_a) + lift;
                    if (!tg_div_quad(blk, moff, nmesh, maxmesh, TD5_TG_PAGE_BRANCH_KERB, si, TG_GK_DIVIDED,
                                     kx, ky, kz, 1.0, 0.25)) return 0;
                }
            }
        }
        /* retaining wall where the two carriageways stand at different heights: at the higher one's median edge */
        if (fabs(cy[0] - ya) > 60.0 || fabs(cy[1] - yb) > 60.0) {
            const int up = (d->step > 0.0);   /* oncoming higher: the wall faces the race road at the oncoming edge */
            const double la = up ? li[0] : ha, lb = up ? li[1] : hb;
            double wx[4], wy[4], wz[4], rx[4], ry[4], rz[4];
            int q;
            wx[0] = a->x + a->tz * la; wz[0] = a->z - a->tx * la; wy[0] = (ya < cy[0] ? ya : cy[0]) - 200.0;
            wx[1] = b->x + b->tz * lb; wz[1] = b->z - b->tx * lb; wy[1] = (yb < cy[1] ? yb : cy[1]) - 200.0;
            wx[2] = wx[1];             wz[2] = wz[1];             wy[2] = (yb > cy[1] ? yb : cy[1]) + 250.0;
            wx[3] = wx[0];             wz[3] = wz[0];             wy[3] = (ya > cy[0] ? ya : cy[0]) + 250.0;
            if (!tg_div_quad(blk, moff, nmesh, maxmesh, TD5_TG_PAGE_R4_PIER, si, TG_GK_DIVIDED,
                             wx, wy, wz, 1.0, (wy[3] - wy[0]) / 1500.0)) return 0;
            for (q = 0; q < 4; q++) {   /* the other face: the same quad wound the other way */
                const int o = (q == 0) ? 1 : (q == 1) ? 0 : (q == 2) ? 3 : 2;
                rx[q] = wx[o]; ry[q] = wy[o]; rz[q] = wz[o];
            }
            if (!tg_div_quad(blk, moff, nmesh, maxmesh, TD5_TG_PAGE_R4_PIER, si, TG_GK_DIVIDED,
                             rx, ry, rz, 1.0, (wy[3] - wy[0]) / 1500.0)) return 0;
        } else if (d->style == 0 && (gap0 > 300.0 || gap1 > 300.0)) {
            /* concrete barrier down the middle of a flat narrow median */
            const double m0 = (ha + li[0]) * 0.5, m1 = (hb + li[1]) * 0.5;
            const double mx = (a->x + a->tz * m0 + b->x + b->tz * m1) * 0.5;
            const double mz = (a->z - a->tx * m0 + b->z - b->tx * m1) * 0.5;
            const double hl = hypot((b->x + b->tz * m1) - (a->x + a->tz * m0), (b->z - b->tx * m1) - (a->z - a->tx * m0));
            if (*nmesh + 1 < maxmesh) {
                moff[(*nmesh)++] = blk->len;
                if (!tg_emit_box_mesh(blk, mx, (ya + yb) * 0.5 + 330.0, mz, 140.0, 330.0, hl * 0.5 + 20.0,
                                      a->tx, a->tz, TD5_TG_PAGE_R4_PIER, 1500.0, 0xFFE0E0E0u)) return 0;
                tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_DIVIDED, si);
            }
        }
        /* dressing: trees on a wide grass median (every second span), a lamp post on a town median (every fourth) */
        if (d->style == 1 && gap0 > 2500.0 && (si & 1) == 0 && *nmesh + 1 < maxmesh) {
            const double m0 = (ha + li[0]) * 0.5;
            const unsigned hh = (unsigned)si * 2654435761u;
            const int page = tg_real_textures_enabled() ? tg_flora_upright_tree_page(hh >> 13) : TD5_TG_PAGE_TREE;
            if (page >= 0) {
                const double jit = 1.1 + (double)((hh >> 9) % 41) * 0.01;
                moff[(*nmesh)++] = blk->len;
                if (!tg_emit_billboard_mesh(blk, a->x + a->tz * m0, ya + lift, a->z - a->tx * m0,
                                            1200.0 * jit, 4800.0 * jit, page, 1)) return 0;
                tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_DIVIDED, si);
            }
        }
        if (d->style == 2 && (si & 3) == 0 && gap0 > 400.0 && *nmesh + 1 < maxmesh) {
            const double m0 = (ha + li[0]) * 0.5;
            moff[(*nmesh)++] = blk->len;
            if (!tg_emit_box_mesh(blk, a->x + a->tz * m0, ya + lift + 1800.0, a->z - a->tx * m0, 60.0, 1800.0, 60.0,
                                  a->tx, a->tz, TD5_TG_PAGE_RAIL, 1500.0, 0xFF808080u)) return 0;
            tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_DIVIDED, si);
        }
    }
    return 1;
}

/* For the audit: one line per row with the median's two edges (race edge, oncoming inner edge) as world points. */
void tg_div_log_medians(const TG_NodeList *nl)
{
    int i, r;
    for (i = 0; i < s_div_n; i++)
        for (r = s_div[i].lo + s_div[i].taper; r <= s_div[i].hi + 1 - s_div[i].taper; r += 2) {   /* full separation */
            const TG_Node *n = &nl->v[r];
            double li, lo_;
            if (!tg_div_row(nl, r, NULL, NULL, NULL, NULL, &li, &lo_)) continue;
            TD5_LOG_I(LOG_TAG, "trackgen: [DIVIDED] median %d row %d: %.0f %.0f %.0f %.0f outer %.0f %.0f", i, r,
                      n->x + n->tz * (n->width * 0.5), n->z - n->tx * (n->width * 0.5),
                      n->x + n->tz * li, n->z - n->tx * li, n->x + n->tz * lo_, n->z - n->tx * lo_);
        }
}

/* the runtime's direction table: every lane of the race road runs forward on a divided stretch */
int tg_div_runs(int *lo, int *hi, int max)
{
    int i;
    for (i = 0; i < s_div_n && i < max; i++) { lo[i] = s_div[i].lo; hi[i] = s_div[i].hi; }
    return (s_div_n < max) ? s_div_n : max;
}
