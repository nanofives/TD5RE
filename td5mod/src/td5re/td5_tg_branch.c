/**
 * td5_tg_branch.c -- auto-track BRANCHES: fork corridors, long diverging branch, carriageway query, branch pavement + avenue divider
 *
 * Split from the td5_trackgen.c monolith (2026-09-06); shared declarations
 * live in td5_trackgen_internal.h. Element map: docs/plans/AUTOTRACK_ELEMENT_CATALOG.md.
 */
#include "td5_trackgen_internal.h"
int tg_branches_enabled(void)
{
    /* Default ON (2026-08-26); set TD5RE_AUTOTRACK_BRANCHES=0 to disable. */
    return td5_env_flag_on("TD5RE_AUTOTRACK_BRANCHES");
}

/* True if span si lies in ANY fork's cleared region (approach through rejoin):
 * the corridor bows into the side<0 lateral, so verge scenery there would sit in
 * the branch. Used by the facade/prop/water suppression. */
int tg_span_in_fork_clear(int si)
{
    int i;
    for (i = 0; i < s_fork_count; i++) {
        if (si >= s_forks[i].F - TD5_TG_BRANCH_WIDEN - 2 &&
            si <= s_forks[i].R + 2)
            return 1;
    }
    return 0;
}

/* [R6 item 10] Largest per-span heading change (radians) over a fork's span
 * range, read from the already-built centreline tangents. A fork narrows the
 * main road to its LEFT half and shifts it a quarter-road toward the inside of
 * the bend (TD5_TG_MAIN_SHIFT) while the branch bows a full road-width the
 * other way; on a tight/acute curve the shifted carriageway folds over its own
 * inner edge, which lifts a car driving it -- the user's "span 570 collision is
 * LIFTING the car" (fork 2 on seed 99991 lands on an acute S-bend) and the
 * paired request to "avoid this kind of curve". The placement loop slides a
 * fork forward until this stays under TD5_TG_FORK_MAX_TURN, i.e. onto a
 * sweeping stretch where the shift cannot fold. Covers the widened approach
 * (F-WIDEN) through the rejoin span (R). */
double tg_fork_region_max_curve(const TG_NodeList *nl, int F, int L, int ring)
{
    /* Scan exactly the span range the walk-time clamp (tg_span_in_fork_run)
     * gentles, so the logged number reflects what was actually straightened --
     * a span one past either end is ordinary single road (no fork geometry) and
     * its curvature is not a fold risk. */
    int lo = F - TD5_TG_BRANCH_WIDEN;
    int hi = F + 1 + L;
    double worst = 0.0;
    int i;
    if (lo < 1) lo = 1;
    if (hi > ring - 1) hi = ring - 1;
    for (i = lo; i <= hi && i + 1 < nl->count; i++) {
        double d = nl->v[i].tx * nl->v[i + 1].tx + nl->v[i].tz * nl->v[i + 1].tz;
        double a;
        if (d > 1.0) d = 1.0; else if (d < -1.0) d = -1.0;
        a = acos(d);
        if (a > worst) worst = a;
    }
    return worst;
}

/* Append one vertex row of (lanes+1) points for node n, relative to (ox,oy,oz),
 * laterally shifted by `shift` (world units, +ve = left of travel) and using
 * `width`. Returns the row's first vertex index. */
int tg_append_row(TG_Buf *verts, int *vtx_count, const TG_Node *n,
                         int lanes, double width, double shift,
                         int ox, int oy, int oz)
{
    const double lx = n->tz, lz = -n->tx;
    const int first = *vtx_count;
    int j;
    for (j = 0; j <= lanes; j++) {
        double t = shift + (width * 0.5) - (width * (double)j / (double)lanes);
        int dx = tg_round(n->x + lx * t) - ox;
        int dy = tg_round(n->y) - oy;
        int dz = tg_round(n->z + lz * t) - oz;
        tg_put_u16(verts, (unsigned)(dx & 0xFFFF));
        tg_put_u16(verts, (unsigned)(dy & 0xFFFF));
        tg_put_u16(verts, (unsigned)(dz & 0xFFFF));
    }
    *vtx_count += lanes + 1;
    return first;
}

/* Overwrite fields of an already-emitted span record in place. */
void tg_patch_span(TG_Buf *spans, int si, int type, int lanes,
                          int lvi, int rvi, int link_next, int link_prev,
                          int ox, int oy, int oz)
{
    unsigned char *r = spans->b + (size_t)si * 24;
    r[0] = (unsigned char)type;
    r[3] = (unsigned char)((TD5_TG_HEIGHT_NIBBLE << 4) | (lanes & 0x0F));
    r[4] = (unsigned char)(lvi & 0xFF);       r[5] = (unsigned char)(lvi >> 8);
    r[6] = (unsigned char)(rvi & 0xFF);       r[7] = (unsigned char)(rvi >> 8);
    r[8] = (unsigned char)(link_next & 0xFF); r[9] = (unsigned char)((link_next >> 8) & 0xFF);
    r[10]= (unsigned char)(link_prev & 0xFF); r[11]= (unsigned char)((link_prev >> 8) & 0xFF);
    {   /* origin: these spans own their rows, so they own their origin too */
        int i, v[3];
        v[0] = ox; v[1] = oy; v[2] = oz;
        for (i = 0; i < 3; i++) {
            unsigned int u = (unsigned int)v[i];
            r[12 + i*4 + 0] = (unsigned char)(u & 0xFF);
            r[12 + i*4 + 1] = (unsigned char)((u >> 8) & 0xFF);
            r[12 + i*4 + 2] = (unsigned char)((u >> 16) & 0xFF);
            r[12 + i*4 + 3] = (unsigned char)((u >> 24) & 0xFF);
        }
    }
}

/* Append a whole span record (used for the pad span and the corridor).
 *
 * `attr` is the surface byte, passed in rather than hardcoded so an appended
 * corridor span carries the SAME surface class as the main-ring span it runs
 * beside (biome grip included) -- the branch is the same road, not a different
 * one.
 *
 * MASK 0, deliberately. The old body wrote `1 | (1 << (lanes - 1))`, i.e. "the
 * two outer lanes use the ALTERNATE surface", copied from shipped level001. On
 * a HALF carriageway br_lanes is 2, so bit0 | bit1 = 0x03 marks BOTH lanes --
 * the whole branch became the 0x10 alternate class, and
 * td5_track_surface_is_slow returns 1 for anything with 0x10 set. That is the
 * reported "some branches spawn with slow lane attribute, like driving on a
 * sidewalk": every lane of the corridor was the slow class while textured like
 * tarmac. tg_emit_span_range was already fixed to write 0 for the main ring
 * (see the note there); this is the same fix for the appended spans, which were
 * missed because they go through a different writer. */
void tg_append_span(TG_Buf *spans, int type, int attr, int lanes,
                           int lvi, int rvi, int link_next, int link_prev,
                           int ox, int oy, int oz)
{
    tg_put_u8 (spans, (unsigned)type);
    tg_put_u8 (spans, (unsigned)attr);
    tg_put_u8 (spans, 0);
    tg_put_u8 (spans, (unsigned)((TD5_TG_HEIGHT_NIBBLE << 4) | (lanes & 0x0F)));
    tg_put_u16(spans, (unsigned)lvi);
    tg_put_u16(spans, (unsigned)rvi);
    tg_put_u16(spans, (unsigned)(link_next & 0xFFFF));
    tg_put_u16(spans, (unsigned)(link_prev & 0xFFFF));
    tg_put_i32(spans, ox);
    tg_put_i32(spans, oy);
    tg_put_i32(spans, oz);
}

int tg_branch_min_len(void)
{
    return td5_env_int("TD5RE_AUTOTRACK_BRANCH_MINLEN",
                       TD5_TG_BRANCH_MIN_LEN, 8, 400);
}

int tg_r8_longbranch_enabled(void)
{
    /* DEFAULT OFF -- td5_env_flag_OFF, not flag_on. This is deliberate and it is
     * not a confidence problem: the feature works, races finish on both seeds,
     * and the geometry checks are clean (see the R8 SHAPE notes in
     * td5_changelog.h). It is parked because it REPARTITIONS THE MAIN RING.
     *
     * MEASURED on seed 99991, this knob alone against a purged environment:
     * fork 2's rejoin moves from ring span 631 to 771, so ring spans 631-770
     * stop being full road and become the fork's main half; the fork-back
     * backdrop grows from 122 to 262 spans (last span 633 -> 773); and the
     * main-ring scenery counts move with it -- buildings 2245->2228, fences
     * 1829->1698, crossings 377->341, props 669->622, cross-furn 505->452,
     * step-walls 75->69. Round 8's user-reported items are span-referenced
     * ("tiles spilling over the road around 627"), and item 7's span sits
     * directly inside the range this moves. Shipping it default ON would mean
     * the user re-drives a different track from the one they reported, and
     * could not verify the other seven areas' fixes where they reported them.
     *
     * TD5RE_R8_SHAPE_LONGBRANCH=1 turns it on. Flip the default to
     * td5_env_flag_on once the round's span-referenced items are closed. */
    /* [round F FD item 2] DEFAULT ON since round F FD (R8's span-referenced items are long closed; the one defect
     * it exposed, an underpass crossing inside the fork window, is fixed). TD5RE_R8_SHAPE_LONGBRANCH=0 = 120 spans. */
    return td5_env_flag_on("TD5RE_R8_SHAPE_LONGBRANCH");
}

/* THE fork length table. Both the stateless run gate (tg_span_in_fork_run,
 * consulted by the centreline walk BEFORE s_forks exists) and the placement
 * loop in tg_emit_strip read it, and they MUST agree -- a mismatch straightens
 * the wrong span range. One function so they cannot drift. */
/* [FORK KINDS] The plan ladder. Six shapes in census proportions (the
 * symmetric ones are the majority), rotated by the seed so two tracks do not
 * open with the same fork. The seed is captured by tg_srand, which every build
 * path calls before the centreline walk, so the rotation is known before
 * s_forks exists. TD5RE_AUTOTRACK_BRANCH_COUNT (default 6, 0..8) sets how
 * many of the ladder are placed; TD5RE_AUTOTRACK_BRANCH_KINDS=0 pins the
 * pre-kinds ladder (3 symmetric forks of 24/40/120 spans) for an A/B. */
unsigned int s_fork_plan_seed;

static const struct { int kind; int len; double sep; } k_fork_plan[6] = {
    { TG_FORK_AVENUE, 40,  0.20 },
    { TG_FORK_ISLAND,  6,  0.16 },
    { TG_FORK_WIDE,  120,  1.00 },
    { TG_FORK_SLIP,   32,  0.55 },
    { TG_FORK_MAJOR,  60,  0.45 },
    { TG_FORK_ISLAND,  5,  0.16 },
};

const char *tg_fork_kind_name(int kind)
{
    static const char *const k_names[TG_FORK_KIND_COUNT] =
        { "AVENUE", "ISLAND", "WIDE", "SLIP", "MAJOR", "BYPASS", "SHORTCUT", "ROUNDABOUT", "DIVIDED" };
    return (kind >= 0 && kind < TG_FORK_KIND_COUNT) ? k_names[kind] : "?";
}

static int tg_fork_kinds_enabled(void)
{
    return td5_env_flag_on("TD5RE_AUTOTRACK_BRANCH_KINDS");
}

int tg_fork_count_planned(void)
{
    if (!tg_fork_kinds_enabled()) return 3;
    return td5_env_int("TD5RE_AUTOTRACK_BRANCH_COUNT", 6, 0, TD5_TG_BRANCH_MAX);
}

void tg_fork_plan(int index, int *kind, int *len, double *sep)
{
    if (!tg_fork_kinds_enabled()) {
        /* pre-kinds ladder: three symmetric forks, the old sep ladder */
        static const int k_lens[3] = { 8, 40, 120 };
        int L = (index >= 0 && index < 3) ? k_lens[index] : 0;
        if (index == 2 && tg_r8_longbranch_enabled())
            L = td5_env_int("TD5RE_R8_SHAPE_LONGBRANCH_LEN",
                            TD5_TG_R8_LONG_LEN, 24, 400);
        if (kind) *kind = TG_FORK_WIDE;
        if (len)  *len  = L;
        if (sep)  *sep  = tg_fork_sep_for(index);
        return;
    }
    {
        const int n = (int)(sizeof(k_fork_plan) / sizeof(k_fork_plan[0]));
        const unsigned int rng = s_fork_plan_seed * 2654435761u;
        /* [R20 FORK VARIETY] The old rotation `rng >> 29` yields 0..7 but the
         * ladder has only n==6 entries, so rot 6 folds onto 0 and rot 7 onto 1
         * -- rotations 0 and 1 land twice as often, and most seeds picked the
         * same shape (measured: 4 of 5 test seeds -> effective rotation 1).
         * Take high bits and take them modulo n (derived from the table) so all
         * n rotations are equally likely. Knob OFF restores the skewed shift for
         * A/B; ON changes the chosen shape on most seeds. Deterministic in the
         * plan seed. */
        const int rot = td5_env_flag_on("TD5RE_R20_FORK_ROT")
                            ? (int)((rng >> 16) % (unsigned int)n)   /* 0..n-1 */
                            : (int)(rng >> 29);                      /* old 0..7 */
        const int e = ((index < 0 ? 0 : index) + rot) % n;
        int L = k_fork_plan[e].len;
        if (k_fork_plan[e].kind == TG_FORK_WIDE && tg_r8_longbranch_enabled())
            L = td5_env_int("TD5RE_R8_SHAPE_LONGBRANCH_LEN",
                            TD5_TG_R8_LONG_LEN, 24, 400);
        /* [round F FD feature 4] TD5RE_TG_ROUNDABOUTS: the ladder's ISLAND entries become ROUNDABOUTS, entry 5 first,
         * then entry 1 (tg_roundabout_count: 0, 1 or 2 per seed); the window is as long as the rolled ring */
        if ((e == 5 && tg_roundabout_count() >= 1) || (e == 1 && tg_roundabout_count() >= 2)) {
            if (kind) *kind = TG_FORK_ROUNDABOUT;
            if (len)  *len  = tg_roundabout_len(index);
            if (sep)  *sep  = 1.0;
            return;
        }
        if (kind) *kind = k_fork_plan[e].kind;
        if (len)  *len  = L;
        if (sep)  *sep  = k_fork_plan[e].sep;
    }
}

/* [round F FD feature 4] ROUNDABOUTS.
 * TD5RE_TG_ROUNDABOUTS: 0 off (default until accepted), -1 rolled 0..2 per seed, 1 or 2 forced.
 * The island radius is ROLLED per roundabout, 15..100 m (TD5RE_TG_ROUNDABOUT_R_MIN / _R_MAX, or TD5RE_TG_ROUNDABOUT_R
 * fixes it), and the space at the entry caps it (tg_roundabout_fit: water or a steep bank on either half shrinks the
 * ring in 2 m steps); the window is planned for the rolled ring and a smaller one is centred in it, the rest of the
 * window running as a plain split. The main road's path is three arcs: an entry arc of radius Rt bending away from the
 * straight line by phi, the ring (radius Rc = island + half a carriageway) bending back by 2 phi round the island,
 * an exit arc of Rt; Rt = Rc * TD5RE_TG_ROUNDABOUT_TAPER / 100 (default 50, at least 6000: tg_ra_rt), so the split
 * and merge tapers scale with the ring. The corridor takes the mirror path (tg_fork_place), so the island is round. */
#define TD5_TG_RA_RAW_PER_M (1500.0 / 3.65)
static double s_ra_used_m[TD5_TG_BRANCH_MAX];   /* used island radius per plan index, set by tg_roundabout_fit */

int tg_roundabout_count(void)
{
    const int k = td5_env_int("TD5RE_TG_ROUNDABOUTS", -1, -1, 2);   /* default: rolled 0..2 per seed */
    if (k >= 0) return k;
    return (int)(((s_fork_plan_seed * 2246822519u + 0x52414Bu) >> 15) % 3u);   /* rolled 0..2 */
}
static double tg_ra_rolled_m(int index)
{
    const int fixed = td5_env_int("TD5RE_TG_ROUNDABOUT_R", 0, 0, 100);
    const int lo = td5_env_int("TD5RE_TG_ROUNDABOUT_R_MIN", 15, 15, 100);
    int hi = td5_env_int("TD5RE_TG_ROUNDABOUT_R_MAX", 100, 15, 100);
    if (fixed > 0) return (double)(fixed < lo ? lo : fixed);
    if (hi < lo) hi = lo;
    return (double)lo + (double)(((s_fork_plan_seed * 2654435761u + (unsigned)index * 40503u + 0x9E37u) >> 12)
                                 % (unsigned)(hi - lo + 1));
}
static double tg_ra_taper(void) { return (double)td5_env_int("TD5RE_TG_ROUNDABOUT_TAPER", 50, 20, 300) / 100.0; }
/* entry / exit arc radius: TAPER % of the ring (default 50: a 100 m ring's island stays round, its tips short), never
 * under 6000 units (the walk's minimum corner, TD5RE_TG_ACUTE_MIN_RADIUS) nor over the ring itself unless TAPER asks */
static double tg_ra_rt(double rc)
{
    double rt = rc * tg_ra_taper();
    const double fl = (rc < 6000.0) ? rc : 6000.0;
    return (rt < fl) ? fl : rt;
}
/* the ring's centreline radius and the arc length of the whole path for an island of r_m metres */
static double tg_ra_rc(double r_m) { return r_m * TD5_TG_RA_RAW_PER_M + 2.0 * TD5_TG_LANE_WIDTH; }
static double tg_ra_path_len(double r_m)
{
    const double rc = tg_ra_rc(r_m), rt = tg_ra_rt(rc), phi = acos(rt / (rt + rc));
    return 2.0 * rt * phi + 2.0 * rc * phi;
}
int tg_roundabout_len(int index)   /* L: the path covers spans F .. R = F + 1 + L, i.e. L + 1 spans */
{
    const int n = (int)ceil(tg_ra_path_len(tg_ra_rolled_m(index)) / (double)TD5_TG_SPAN_LENGTH);
    return (n < 8 ? 8 : n) - 1;
}
/* Heading offset (radians, toward the bow side) of span j (1 .. L + 1) of plan index `index`'s window. */
double tg_roundabout_heading(int index, int j, int L)
{
    const double r_m = (index >= 0 && index < TD5_TG_BRANCH_MAX && s_ra_used_m[index] > 0.0) ? s_ra_used_m[index]
                                                                                             : tg_ra_rolled_m(index);
    const double rc = tg_ra_rc(r_m), rt = tg_ra_rt(rc), phi = acos(rt / (rt + rc));
    const double S = 2.0 * rt * phi + 2.0 * rc * phi, W = (double)(L + 1) * (double)TD5_TG_SPAN_LENGTH;
    const double s = ((double)j - 0.5) * (double)TD5_TG_SPAN_LENGTH - 0.5 * (W - S);   /* centred in the window */
    if (s <= 0.0 || s >= S) return 0.0;
    if (s < rt * phi) return s / rt;
    if (s < rt * phi + 2.0 * rc * phi) return phi - (s - rt * phi) / rc;
    return -phi + (s - rt * phi - 2.0 * rc * phi) / rt;
}
/* At the window's first node: the largest island radius <= the rolled one whose path (main road on `side`, corridor
 * mirrored) stays off water and has at most a quarter of it over ground steeper than TG_WORLD_STEEP_SLOPE (30 degrees).
 * Logs rolled vs used. */
void tg_roundabout_fit(int index, int L, int side, double x0, double z0, double hd)
{
    const double rolled = tg_ra_rolled_m(index);
    double r_m = rolled;
    int why = 0;
    if (index < 0 || index >= TD5_TG_BRANCH_MAX) return;
    for (; r_m >= 15.0; r_m -= 2.0) {
        int j, bad = 0, tested = 0, steep = 0;
        double h = hd, px = x0, pz = z0;
        s_ra_used_m[index] = r_m;
        for (j = 1; j <= L + 1 && !bad; j++) {
            const double off = tg_roundabout_heading(index, j, L);
            double ox, oz, d;
            h = hd + (double)side * off;
            px += sin(h) * TD5_TG_SPAN_LENGTH; pz += cos(h) * TD5_TG_SPAN_LENGTH;
            /* the mirrored point across the entry line */
            d = (px - x0) * cos(hd) - (pz - z0) * sin(hd);
            ox = px - 2.0 * d * cos(hd); oz = pz + 2.0 * d * sin(hd);
            /* within 4000 of the entry line both halves still lie on the road's own bed: only test where the ring
             * leaves it */
            if (fabs(d) < 4000.0) continue;
            tested++;
            if (tg_world_is_water(px, pz) || tg_world_is_water(ox, oz)) bad = 1;
            else if (tg_world_slope(px, pz) >= TG_WORLD_STEEP_SLOPE || tg_world_slope(ox, oz) >= TG_WORLD_STEEP_SLOPE) steep++;
        }
        /* the ring is laid on a conformed road bed like any corridor: a few steep cells are cut away; more than a
         * quarter of the ring over ground the road cannot follow is a hillside */
        if (!bad && tested > 0 && steep * 4 > tested) bad = 2;
        if (!bad) break;
        why = bad;
    }
    {
        const int forced = r_m < 15.0;   /* even the smallest ring meets it: built at 15 m on a conformed bed */
        if (forced) r_m = 15.0;
        s_ra_used_m[index] = r_m;
        TD5_LOG_I(LOG_TAG, "trackgen: [ROUNDABOUT] plan %d side %+d radius rolled %.0f m used %.0f m%s%s (window %d spans, path %.0f)",
                  index, side, rolled, r_m, (r_m < rolled) ? (why == 1 ? " (water)" : " (steep bank)") : "",
                  forced ? " (still there at 15 m: built at the minimum)" : "", L + 1,
                  tg_ra_path_len(r_m) / (double)TD5_TG_SPAN_LENGTH);
    }
}

/* The planned ROUNDABOUT window holding main node `si`, stateless like tg_span_in_fork_run: first = F, len = L (the
 * path runs over spans F .. R = F + 1 + L), side = which way the main road bows (+1 / -1, from the plan seed; the
 * corridor takes the other side), plan = the plan index. Returns 0 when si is in none. */
int tg_roundabout_window(int si, int *first, int *len, int *side, int *plan)
{
    int pos, gap, i;
    if (!tg_branches_enabled() || tg_roundabout_count() <= 0) return 0;   /* the plan's own count (the knob is -1..2) */
    pos = TD5_TG_GRID_SPAN + tg_fork_first_off();
    gap = tg_fork_gap();
    for (i = 0; i < tg_branch_count_max(); i++) {
        int kind, kl, L, F, R;
        tg_fork_plan(i, &kind, &kl, NULL);
        L = (kind == TG_FORK_ISLAND) ? (kl < 3 ? 3 : kl) : (kl < tg_branch_min_len() ? tg_branch_min_len() : kl);
        if (kind == TG_FORK_ROUNDABOUT) L = kl;
        F = pos; R = F + 1 + L;
        if (kind == TG_FORK_ROUNDABOUT && si >= F && si <= R) {
            if (plan) *plan = i;
            if (first) *first = F;
            if (len) *len = L;
            if (side) *side = (((s_fork_plan_seed * 2654435761u) ^ ((unsigned)F * 2246822519u)) >> 17) & 1u ? 1 : -1;
            return 1;
        }
        pos = R + gap;
    }
    return 0;
}


/* [round F FD feature 3] TRUE SHORTCUTS. After the planned forks, look for big main-road BENDS whose chord is much
 * shorter than the road, and lay a side road across the chord: a TG_FORK_SHORTCUT fork whose corridor laterals
 * (s_bypass_lat, one per main node, like a BYPASS) put corridor node k where main node k's normal meets the chord, on
 * the inside of the bend. Same span count as the window, so progress, checkpoints and the walker are untouched; the
 * corridor's spans are physically shorter, which is the gain. Knobs (play choices are values):
 *   TD5RE_TG_SHORTCUTS          how many per track (default -1 = rolled 0..2 per seed, round F FD feature 3; 0 = off)
 *   TD5RE_TG_SHORTCUT_SAVE_MIN  % of the window's road length the corridor must save (default 15, Mariano)
 *   TD5RE_TG_SHORTCUT_SURFACE   1 dirt (default), 0 the main road's (td5_tg_terrain.c)
 *   TD5RE_TG_SHORTCUT_SAVE_MAX  % it may save at most (default 60)
 *   TD5RE_TG_SHORTCUT_LANES     lanes of the shortcut (default 1; the main road keeps the rest)
 * A window qualifies when: 30..160 spans, one lane count over the whole fork window and more lanes than the shortcut
 * takes, no structure in it, clear of the grid, the finish run-off and every fork (+-12), the chord lies on one side
 * (every normal meets it, laterals <= TD5_TG_R8_LAT_MAX less the corridor), and every corridor point keeps clear of
 * water, steep ground, scenery streets and the main road elsewhere. Best saving first. */
#define TG_SC_MARGIN 500.0
static long s_sc_rej[8];   /* 0 side/cap, 1 water, 2 steep, 3 street, 4 main road, 5 saving, 6 fold */
static double s_sc_best_seen;   /* the best saving any geometrically valid window reached (log) */
static double s_sc_last_arc, s_sc_last_ins, s_sc_last_cor;   /* the last evaluated window's lengths (log) */
static const char *s_sc_last_why;   /* why the last evaluated window failed (log) */
static int s_sc_last_k;             /* at which corridor node */
static double s_sc_last_t;          /* the distance to the chord there */
static int tg_shortcut_eval(const TG_NodeList *nl, int F, int L, int lanes, int br, double *lat_out, double *save_out,
                            int *side_out)
{
    const int A = F + 1, B = F + 1 + L;
    const TG_Node *na = &nl->v[A], *nb = &nl->v[B], *nm = &nl->v[A + L / 2];
    const double w = nl->v[F].width, fb = (double)br / (double)lanes;
    const double mouth = w * (1.0 - fb) * 0.5, halfb = w * fb * 0.5;
    const double cap = TD5_TG_R8_LAT_MAX - halfb - 1500.0;
    /* how fast the shortcut leaves the road (lateral per span): its own knob, because a chord leaves a bend at an
     * angle by nature (TD5RE_TG_SHORTCUT_RATE, % of a span, default 80 = ~39 degrees; the bypass rate is 35) */
    const double rate = td5_env_int("TD5RE_TG_SHORTCUT_RATE", 80, 20, 150) / 100.0 * (double)TD5_TG_SPAN_LENGTH;
    const double dx = nb->x - na->x, dz = nb->z - na->z;
    double fs, mag[TD5_TG_BYPASS_MAXK], arc = 0.0, cor = 0.0, px0 = 0, pz0 = 0, ax0 = 0, az0 = 0;
    double ins = 0.0, ix0 = 0, iz0 = 0;   /* the INSIDE racing line: the main road's inner lane centre */
    int k, j;
    s_sc_last_why = "window too long"; s_sc_last_k = -1; s_sc_last_t = 0.0;
    if (L + 1 >= TD5_TG_BYPASS_MAXK || B >= nl->count) return 0;
    {   /* which side the chord lies on, from the middle of the bend */
        const double cx = (na->x + nb->x) * 0.5 - nm->x, cz = (na->z + nb->z) * 0.5 - nm->z;
        fs = (cx * nm->tz - cz * nm->tx) > 0.0 ? 1.0 : -1.0;
    }
    for (k = 0; k <= L; k++) {
        const TG_Node *n = &nl->v[A + k];
        const double nx = n->tz * fs, nz = -n->tx * fs;               /* this node's normal toward the chord */
        const double den = nx * dz - nz * dx;
        double t;
        if (k == 0 || k == L) { mag[k] = mouth; continue; }
        if (fabs(den) < 1e-6) { s_sc_last_why = "normal parallel to the chord"; s_sc_last_k = k; return 0; }
        t = ((na->x - n->x) * dz - (na->z - n->z) * dx) / den;         /* distance along the normal to the chord */
        /* a small wiggle the other way (near a mouth) puts the chord just behind the node: hold the mouth there */
        if (t < 0.0 && t > -6000.0) t = 0.0;
        if (t < 0.0 || t > cap) { s_sc_rej[0]++; s_sc_last_why = t < 0.0 ? "chord behind the road" : "chord past the lateral cap";
                                  s_sc_last_k = k; s_sc_last_t = t; return 0; }
        mag[k] = t < mouth ? mouth : t;
    }
    for (k = 1; k <= L; k++)  if (mag[k] > mag[k - 1] + rate) mag[k] = mag[k - 1] + rate;
    for (k = L - 1; k >= 0; k--) if (mag[k] > mag[k + 1] + rate) mag[k] = mag[k + 1] + rate;
    {   /* round the mouths: the bypass smoothing (erode then average over 5, twice, never above the plan) */
        static double ero[TD5_TG_BYPASS_MAXK], tmp[TD5_TG_BYPASS_MAXK];
        int pass;
        for (pass = 0; pass < 2; pass++) {
            for (k = 0; k <= L; k++) {
                double m = mag[k];
                for (j = k - 2; j <= k + 2; j++) { const int jj = j < 0 ? 0 : (j > L ? L : j); if (mag[jj] < m) m = mag[jj]; }
                ero[k] = m;
            }
            for (k = 0; k <= L; k++) {
                double acc = 0.0; int c = 0;
                for (j = k - 2; j <= k + 2; j++) { const int jj = j < 0 ? 0 : (j > L ? L : j); acc += ero[jj]; c++; }
                tmp[k] = acc / (double)c;
            }
            for (k = 1; k < L; k++) if (tmp[k] < mag[k]) mag[k] = tmp[k];
        }
        mag[0] = mouth; mag[L] = mouth;
    }
    {   /* NO FOLD: the corridor points must advance along the chord. On a bend tighter than the chord is far, the
         * normals cross before they reach it (they meet at the bend's centre), the points come out of order and the
         * corridor folds into a V at the apex (seed 99991 F=1507, rate 150). */
        const double dl = hypot(dx, dz);
        double prev = -1e30;
        for (k = 0; k <= L; k++) {
            const TG_Node *n = &nl->v[A + k];
            const double px = n->x + n->tz * fs * mag[k], pz = n->z - n->tx * fs * mag[k];
            const double along = ((px - na->x) * dx + (pz - na->z) * dz) / dl;
            if (k > 0 && along < prev + 300.0) { s_sc_rej[6]++; s_sc_last_why = "fold"; s_sc_last_k = k; s_sc_last_t = mag[k]; return 0; }
            prev = along;
        }
    }
    for (k = 0; k <= L; k++) {
        const TG_Node *n = &nl->v[A + k];
        const double px = n->x + n->tz * fs * mag[k], pz = n->z - n->tx * fs * mag[k];
        const double io = w * 0.5 - 0.5 * (double)TD5_TG_SPAN_LENGTH;   /* inner lane centre, on the chord's side */
        const double ix = n->x + n->tz * fs * io, iz = n->z - n->tx * fs * io;
        if (k > 0) {
            arc += hypot(n->x - ax0, n->z - az0);
            cor += hypot(px - px0, pz - pz0);
            ins += hypot(ix - ix0, iz - iz0);
        }
        ax0 = n->x; az0 = n->z; px0 = px; pz0 = pz; ix0 = ix; iz0 = iz;
        if (k < 4 || k > L - 4) continue;                              /* the mouths sit on the road by design */
        s_sc_last_k = k; s_sc_last_t = mag[k];
        if (tg_world_is_water(px, pz)) { s_sc_rej[1]++; s_sc_last_why = "water"; return 0; }
        if (tg_world_slope(px, pz) >= TG_WORLD_STEEP_SLOPE) { s_sc_rej[2]++; s_sc_last_why = "steep"; return 0; }
        if (tg_world_occ_near(px, pz, halfb + TG_SC_MARGIN, TG_WO_STREET)) { s_sc_rej[3]++; s_sc_last_why = "street"; return 0; }
        for (j = 0; j < nl->count - 1; j += 2) {                       /* the main road elsewhere */
            const double r = w * 0.5 + halfb + TG_SC_MARGIN;
            if (j >= A + k - 8 && j <= A + k + 8) continue;           /* the road beside this point, mouths included */
            if ((nl->v[j].x - px) * (nl->v[j].x - px) + (nl->v[j].z - pz) * (nl->v[j].z - pz) < r * r) { s_sc_rej[4]++; s_sc_last_why = "main road"; return 0; }
        }
    }
    s_sc_last_why = "";
    if (arc <= 1.0 || ins <= 1.0) { s_sc_last_why = "zero length"; return 0; }
    for (k = 0; k <= L; k++) lat_out[k] = fs * mag[k];
    /* [round F FD feature 3, orchestrator] the saving is measured against what a racer drives: the INSIDE line of
     * the main road, not its centreline (a corridor one road width inside a shallow bend saves 15% of the centreline
     * and ~0% of the inside line). TD5RE_TG_SHORTCUT_MEASURE=0 = the centreline (old). */
    s_sc_last_arc = arc; s_sc_last_ins = ins; s_sc_last_cor = cor;
    *save_out = 1.0 - cor / (td5_env_flag_on("TD5RE_TG_SHORTCUT_MEASURE") ? ins : arc);
    *side_out = fs > 0.0 ? 1 : -1;
    return 1;
}
/* [round F FD feature 3] MARKING of a shortcut's mouths (TD5RE_TG_SHORTCUT_MARK: 1 default, 0 hidden): no guardrail on
 * the shortcut's side from the widening before F to F + 10 and from R - 10 to R + 2 (the rail gap a driver reads as
 * "a road leaves here"), and a direction sign on that kerb 5 spans before the widening, its arrow toward the shortcut.
 * 0 = neither: the rails and signs of any other road. */
int tg_shortcut_mark(void)
{
    static int s_mark = -2;
    if (s_mark == -2) s_mark = td5_env_int("TD5RE_TG_SHORTCUT_MARK", 1, 0, 1);
    return s_mark;
}
int tg_shortcut_rail_gap(int si, double side)
{
    int f;
    if (!tg_shortcut_mark()) return 0;
    for (f = 0; f < s_fork_count; f++) {
        const TG_Fork *fk = &s_forks[f];
        if (fk->kind != TG_FORK_SHORTCUT || side * (double)fk->side <= 0.0) continue;
        if ((si >= fk->F - TD5_TG_BRANCH_WIDEN - 2 && si <= fk->F + 10) || (si >= fk->R - 10 && si <= fk->R + 2)) return 1;
    }
    return 0;
}
/* the sign's spot: 5 spans before the widening, else 3, 6 .. 15 spans farther back (rank 0..5), when a side street's
 * mouth takes the nearer spot (seeds 17 and 35: a street at spans 669..673); returns the side, 0 when si is no spot.
 * *first_spot = the rank-0 span. */
int tg_shortcut_sign_side(int si, int *rank, int *first_spot)
{
    int f, r;
    if (!tg_shortcut_mark()) return 0;
    for (f = 0; f < s_fork_count; f++) {
        if (s_forks[f].kind != TG_FORK_SHORTCUT) continue;
        for (r = 0; r < TG_SC_SIGN_SPOTS; r++)
            if (si == s_forks[f].F - TD5_TG_BRANCH_WIDEN - 5 - TG_SC_SIGN_STEP * r) {
                if (rank) *rank = r;
                if (first_spot) *first_spot = s_forks[f].F - TD5_TG_BRANCH_WIDEN - 5;
                return s_forks[f].side;
            }
    }
    return 0;
}
/* [round F FD feature 3] the shortcut of a DELIBERATE DETOUR: a STRAIGHT corridor on the chord, its rows spaced
 * evenly along it and carried by the corridor's own frame (s_ra_frame, as a roundabout's), not by laterals on the
 * main nodes' normals. Across a detour's arc those normals converge on the arc's centre, which lies only a few
 * thousand units past the chord, so laterals bunched the corridor's rows to ~240 units at the apex and the window
 * failed the fold check (seed 99991, detour at 1374: 67 degrees, arc radius 26937, depth 22672). The detour leaves
 * and rejoins its entry line on that line's heading (td5_tg_road.c), so the chord is tangent to the road at both
 * mouths. Fills the row centres + tangents (s_sc_cx/cz/tx/tz), the equivalent laterals (|row - main node|, signed by
 * side, for the code that asks a lateral), the saving and the side. Same checks as tg_shortcut_eval. */
/* [round F FD feature 3] how much of a detour's chord may cross steep ground (%, TD5RE_TG_SHORTCUT_STEEP_PCT, default
 * 20): the corridor's rows take the road's heights and the network conforms the ground to them, so a little steep
 * ground is a cutting, not a cliff; any steep point refused 7 of 9 detours in a 7-seed test */
int tg_shortcut_steep_pct(void)
{
    static int s_pct = -2;
    if (s_pct == -2) s_pct = td5_env_int("TD5RE_TG_SHORTCUT_STEEP_PCT", 20, 0, 100);
    return s_pct;
}
/* [round F FD feature 3] Does a disc (x, z, r) touch a shortcut's chord, its carriageway plus `pad`? The on-road guard
 * asks it for scenery: every flank setback is measured along a MAIN node's normal against tg_carriageway_reach, and a
 * chord crosses those normals at an angle, so a tree set back "past the corridor" can stand on the dirt (seed 99991:
 * a tree line across corridor span 2200). No shortcut: 0, no work. */
int tg_shortcut_chord_touch(double x, double z, double r, double pad)
{
    int f;
    for (f = 0; f < s_fork_count; f++) {
        const TG_RaFrame *fr = &s_ra_frame[f];
        double ax, az, dx, dz, l2, t, hw;
        if (s_forks[f].kind != TG_FORK_SHORTCUT || fr->n < 2) continue;
        ax = fr->cx[0]; az = fr->cz[0]; dx = fr->cx[fr->n - 1] - ax; dz = fr->cz[fr->n - 1] - az;
        l2 = dx * dx + dz * dz;
        t = l2 > 0.0 ? ((x - ax) * dx + (z - az) * dz) / l2 : 0.0;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        hw = 0.5 * (double)TD5_TG_LANE_WIDTH * (double)(s_forks[f].br_lanes > 0 ? s_forks[f].br_lanes : 1);
        if (hypot(x - (ax + t * dx), z - (az + t * dz)) < hw + pad + r) return 1;
    }
    return 0;
}
int tg_shortcut_any(void)
{
    int f;
    for (f = 0; f < s_fork_count; f++) if (s_forks[f].kind == TG_FORK_SHORTCUT && s_ra_frame[f].n >= 2) return 1;
    return 0;
}
/* [round F FD feature 3] The point of fork fi's shortcut EDGE facing (x, z): (x, z) projected square onto the chord
 * (clamped to its ends), then moved out from the chord's centre line toward (x, z) by `half` (the carriageway's half
 * width less the gore underlap), never past (x, z) itself. The height is the corridor row's at that point (rows are
 * evenly spaced along the chord and carry their main node's height). Returns 0 when fi has no chord. */
int tg_shortcut_edge_toward(const TG_NodeList *nl, int fi, double x, double z, double half, double *ox, double *oy,
                            double *oz)
{
    const TG_RaFrame *fr;
    double ax, az, dx, dz, l2, t, fx, fz, nx, nz, d, rk;
    int k0, k1;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_SHORTCUT) return 0;
    fr = &s_ra_frame[fi];
    if (fr->n < 2) return 0;
    ax = fr->cx[0]; az = fr->cz[0]; dx = fr->cx[fr->n - 1] - ax; dz = fr->cz[fr->n - 1] - az;
    l2 = dx * dx + dz * dz;
    if (!(l2 > 1.0)) return 0;
    t = ((x - ax) * dx + (z - az) * dz) / l2;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    fx = ax + t * dx; fz = az + t * dz;
    nx = x - fx; nz = z - fz; d = hypot(nx, nz);
    if (half < 0.0) half = 0.0;
    if (d <= half || d < 1e-6) { *ox = x; *oz = z; }
    else { *ox = fx + nx / d * half; *oz = fz + nz / d * half; }
    rk = t * (double)(fr->n - 1);
    k0 = (int)floor(rk); if (k0 > fr->n - 2) k0 = fr->n - 2; if (k0 < 0) k0 = 0;
    k1 = k0 + 1;
    {
        const int m0 = s_forks[fi].F + 1 + k0, m1 = s_forks[fi].F + 1 + k1;
        if (m0 < 0 || m1 >= nl->count) return 0;
        *oy = nl->v[m0].y + fr->dy[k0] + (nl->v[m1].y + fr->dy[k1] - nl->v[m0].y - fr->dy[k0]) * (rk - (double)k0);
    }
    return 1;
}
/* [round F FD feature 3] Signed distance of (x, z) from fork fi's chord centre line (its sign says the side), 0 when
 * fi has no chord. */
double tg_shortcut_chord_side(int fi, double x, double z)
{
    const TG_RaFrame *fr;
    double dx, dz, l;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_SHORTCUT) return 0.0;
    fr = &s_ra_frame[fi];
    if (fr->n < 2) return 0.0;
    dx = fr->cx[fr->n - 1] - fr->cx[0]; dz = fr->cz[fr->n - 1] - fr->cz[0]; l = hypot(dx, dz);
    if (!(l > 1.0)) return 0.0;
    return ((x - fr->cx[0]) * dz - (z - fr->cz[0]) * dx) / l;
}
/* [round F FD feature 3] The point of fork fi's shortcut edge on the side `sgn` of its chord (the sign
 * tg_shortcut_chord_side gives that side) square to (x, z), clamped to the chord's ends, `half` from its centre line,
 * with the corridor row's height there. Returns 0 when fi has no chord. */
int tg_shortcut_edge_side(const TG_NodeList *nl, int fi, double x, double z, double half, double sgn, double *ox,
                          double *oy, double *oz)
{
    const TG_RaFrame *fr;
    double ax, az, dx, dz, l, t, rk;
    int k0, k1;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_SHORTCUT) return 0;
    fr = &s_ra_frame[fi];
    if (fr->n < 2) return 0;
    ax = fr->cx[0]; az = fr->cz[0]; dx = fr->cx[fr->n - 1] - ax; dz = fr->cz[fr->n - 1] - az;
    l = hypot(dx, dz);
    if (!(l > 1.0)) return 0;
    t = ((x - ax) * dx + (z - az) * dz) / (l * l);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    if (half < 0.0) half = 0.0;
    sgn = (sgn < 0.0) ? -1.0 : 1.0;
    *ox = ax + t * dx + dz / l * half * sgn;
    *oz = az + t * dz - dx / l * half * sgn;
    rk = t * (double)(fr->n - 1);
    k0 = (int)floor(rk); if (k0 > fr->n - 2) k0 = fr->n - 2; if (k0 < 0) k0 = 0;
    k1 = k0 + 1;
    {
        const int m0 = s_forks[fi].F + 1 + k0, m1 = s_forks[fi].F + 1 + k1;
        if (m0 < 0 || m1 >= nl->count) return 0;
        *oy = nl->v[m0].y + fr->dy[k0] + (nl->v[m1].y + fr->dy[k1] - nl->v[m0].y - fr->dy[k0]) * (rk - (double)k0);
    }
    return 1;
}
/* ===================== [round F FD feature 3] ground under a shortcut's dirt =====================
 * The ground emitters work in the MAIN road's frame. Inside a detour the terrain, the city ground, the skirt and the
 * gore lay quads (some of them fans 15000 units long) straight across the chord, at heights that know nothing of it:
 * seed 38 had TERRAIN 278 and CITY 559 units over the dirt, seed 3 the skirt 129. While a ground emitter runs, its
 * writer (tg_write_quad_mesh) passes every quad through here. Each of its two triangles (0,1,2) and (0,2,3) that
 * reaches a chord's band loses the part over the dirt's inner half (|lateral| < half/2 between the chord's ends), is
 * split again at the dirt's edge (|lateral| = half), and every vertex inside the dirt's footprint is pressed under
 * the row height there: 12 units at the cut, 3 at the edge. The strip under the edge and a bank strip past it (to
 * half + TD5RE_TG_SHORTCUT_BANK, 1500) are sliced at every corridor row, so no piece spans more than one row
 * interval, where the dirt is planar: a long sliver along the chord rose over a dirt that dips between its ends
 * (seed 3, 109 units). The bank strip's outer line stays on the original plane, so it meets the untouched ground
 * without a crack. So the ground runs under the dirt's edges and meets it from below, and nothing of it stands over
 * the dirt. A wall-like triangle (steep) is pressed only where it is over the dirt (|lateral| <= half): on the bank
 * and past it it is only cut.
 * TD5RE_TG_SHORTCUT_GROUND_CLIP=0 = no cut (the bytes before). */
static TG_SlotInt s_sc_clip_x[TG_ACCT_SLOTS];
static long s_sc_clip_tris;   /* telemetry: triangles cut (main thread view; racy across workers, log only) */
void tg_sc_clip_set(int on)
{
    s_sc_clip_x[tg_tslot()].v = on && tg_shortcut_any() && td5_env_int("TD5RE_TG_SHORTCUT_GROUND_CLIP", 1, 0, 1);
}
int tg_sc_clip_on(void) { return s_sc_clip_x[tg_tslot()].v; }

typedef struct { double x, y, z, u, v; } TG_ScV;
#define TG_SC_PMAX 16
#define TG_SC_NPC 4096
/* keep the part of polygon P (np) where a*x + b*z + c >= 0 (a < 0 keeps the other side through the caller's sign) */
static int tg_sc_halfplane(const TG_ScV *P, int np, double a, double b, double c, TG_ScV *out)
{
    int i, no = 0;
    for (i = 0; i < np && no < TG_SC_PMAX - 1; i++) {
        const TG_ScV *p = &P[i], *q = &P[(i + 1) % np];
        const double fp = a * p->x + b * p->z + c, fq = a * q->x + b * q->z + c;
        if (fp >= 0.0) out[no++] = *p;
        if ((fp >= 0.0) != (fq >= 0.0) && no < TG_SC_PMAX) {
            /* canonical order: the same edge seen from either neighbour gives the same point (no crack) */
            const int sw = (p->x > q->x) || (p->x == q->x && p->z > q->z);
            const TG_ScV *e0 = sw ? q : p, *e1 = sw ? p : q;
            const double f0 = sw ? fq : fp, f1 = sw ? fp : fq, t = f0 / (f0 - f1);
            TG_ScV r;
            r.x = e0->x + (e1->x - e0->x) * t; r.y = e0->y + (e1->y - e0->y) * t; r.z = e0->z + (e1->z - e0->z) * t;
            r.u = e0->u + (e1->u - e0->u) * t; r.v = e0->v + (e1->v - e0->v) * t;
            out[no++] = r;
        }
    }
    return no >= 3 ? no : 0;
}
/* one chord's frame: start (ax, az), unit along (ux, uz), length l; lateral = (x-ax)*uz - (z-az)*ux */
typedef struct { int fi; double ax, az, ux, uz, l, half, bank; } TG_ScBand;
static double tg_sc_band_y(const TG_ScBand *bd, double t)
{
    const TG_RaFrame *fr = &s_ra_frame[bd->fi];
    double rk = t * (double)(fr->n - 1);
    int k0;
    if (rk < 0.0) rk = 0.0;
    if (rk > (double)(fr->n - 1)) rk = (double)(fr->n - 1);
    k0 = (int)floor(rk); if (k0 > fr->n - 2) k0 = fr->n - 2; if (k0 < 0) k0 = 0;
    return fr->ry[k0] + (fr->ry[k0 + 1] - fr->ry[k0]) * (rk - (double)k0);
}
static void tg_sc_press(const TG_ScBand *bd, TG_ScV *P, int np)
{
    int i;
    for (i = 0; i < np; i++) {
        const double dx = P[i].x - bd->ax, dz = P[i].z - bd->az;
        const double t = (dx * bd->ux + dz * bd->uz) / bd->l, s = fabs(dx * bd->uz - dz * bd->ux);
        if (t < -1e-6 || t > 1.0 + 1e-6 || s > bd->half + 0.5) continue;
        {
            const double cap = tg_sc_band_y(bd, t) - (s <= 0.5 * bd->half + 0.5 ? 12.0 : 3.0);
            if (P[i].y > cap) P[i].y = cap;
        }
    }
}
/* Emit piece P sliced at every corridor row between the chord's ends (the parts before and after them whole), each
 * slice pressed under the dirt unless the piece is a wall. */
static void tg_sc_put(const TG_ScBand *bd, const TG_ScV *Q, int nq, int press, TG_ScV (*pc)[TG_SC_PMAX], int *pn,
                      int *npc, int maxpc)
{
    if (nq < 3 || *npc >= maxpc) return;
    memcpy(pc[*npc], Q, sizeof(TG_ScV) * (size_t)nq);
    if (press) tg_sc_press(bd, pc[*npc], nq);
    pn[*npc] = nq;
    (*npc)++;
}
static void tg_sc_slice_emit(const TG_ScBand *bd, const TG_ScV *P, int np, int wall, TG_ScV (*pc)[TG_SC_PMAX], int *pn,
                             int *npc, int maxpc)
{
    const int nr = s_ra_frame[bd->fi].n;
    const double ta = bd->ux, tb = bd->uz, tc = -(bd->ax * bd->ux + bd->az * bd->uz);
    double tmin = 1e30, tmax = -1e30;
    TG_ScV M[TG_SC_PMAX], M2[TG_SC_PMAX], S1[TG_SC_PMAX], S2[TG_SC_PMAX];
    int i, nm, k, k0, k1;
    for (i = 0; i < np; i++) {
        const double tv = (ta * P[i].x + tb * P[i].z + tc) / bd->l;
        if (tv < tmin) tmin = tv;
        if (tv > tmax) tmax = tv;
    }
    if (nr < 2 || tmax <= 0.0 || tmin >= 1.0) { tg_sc_put(bd, P, np, !wall, pc, pn, npc, maxpc); return; }
    if (tmin < 0.0) tg_sc_put(bd, S1, tg_sc_halfplane(P, np, -ta, -tb, -tc, S1), 0, pc, pn, npc, maxpc);         /* t <= 0 */
    if (tmax > 1.0) tg_sc_put(bd, S1, tg_sc_halfplane(P, np, ta, tb, tc - bd->l, S1), 0, pc, pn, npc, maxpc);    /* t >= 1 */
    nm = tg_sc_halfplane(P, np, ta, tb, tc, M2);                                                                 /* t >= 0 */
    if (!nm) return;
    nm = tg_sc_halfplane(M2, nm, -ta, -tb, -tc + bd->l, M);                                                       /* t <= 1 */
    if (!nm) return;
    k0 = (int)floor((tmin < 0.0 ? 0.0 : tmin) * (double)(nr - 1));
    k1 = (int)ceil((tmax > 1.0 ? 1.0 : tmax) * (double)(nr - 1));
    if (k0 < 0) k0 = 0;
    if (k1 > nr - 1) k1 = nr - 1;
    for (k = k0; k < k1; k++) {
        const double tl = (double)k / (double)(nr - 1) * bd->l, th = (double)(k + 1) / (double)(nr - 1) * bd->l;
        const int n2 = tg_sc_halfplane(M, nm, ta, tb, tc - tl, S1);                                               /* t >= row k */
        if (!n2) continue;
        tg_sc_put(bd, S2, tg_sc_halfplane(S1, n2, -ta, -tb, -tc + th, S2), !wall, pc, pn, npc, maxpc);            /* t <= row k+1 */
    }
}
/* cut one triangle against one band; appends the pieces (convex polygons) to pc/pn. Returns 0 = untouched. */
static int tg_sc_cut_tri(const TG_ScBand *bd, const TG_ScV *T, TG_ScV (*pc)[TG_SC_PMAX], int *pn, int *npc, int maxpc)
{
    double smin = 1e30, smax = -1e30, tmin = 1e30, tmax = -1e30;
    const double h0 = 0.5 * bd->half, h1 = bd->half, h2 = bd->half + bd->bank;
    /* lateral s = a*x + b*z + c with a = uz, b = -ux; along t*l = ux*x + uz*z + d */
    const double a = bd->uz, b = -bd->ux, c = -(bd->ax * bd->uz - bd->az * bd->ux);
    const double ta = bd->ux, tb = bd->uz, tc = -(bd->ax * bd->ux + bd->az * bd->uz);
    TG_ScV A[TG_SC_PMAX], B[TG_SC_PMAX], C[TG_SC_PMAX];
    int i, na, nb, nc, wall;
    for (i = 0; i < 3; i++) {
        const double sv = a * T[i].x + b * T[i].z + c, tv = (ta * T[i].x + tb * T[i].z + tc) / bd->l;
        if (sv < smin) smin = sv;
        if (sv > smax) smax = sv;
        if (tv < tmin) tmin = tv;
        if (tv > tmax) tmax = tv;
    }
    if (smax < -h1 || smin > h1 || tmax < 0.0 || tmin > 1.0) return 0;
    {   /* steep (a wall): cut only */
        const double e1x = T[1].x - T[0].x, e1y = T[1].y - T[0].y, e1z = T[1].z - T[0].z;
        const double e2x = T[2].x - T[0].x, e2y = T[2].y - T[0].y, e2z = T[2].z - T[0].z;
        const double nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
        const double nl = sqrt(nx * nx + ny * ny + nz * nz);
        wall = !(nl > 1e-9) || fabs(ny) < 0.3 * nl;
    }
#define TG_SC_EMIT(P_, n_) do { if ((n_) >= 3 && *npc < maxpc) { if (!wall) tg_sc_press(bd, (P_), (n_)); \
        memcpy(pc[*npc], (P_), sizeof(TG_ScV) * (size_t)(n_)); pn[*npc] = (n_); (*npc)++; } } while (0)
    for (i = 0; i < 2; i++) {   /* the two sides: s <= -h0 and s >= h0, split at |s| = h1 and h2 */
        const double sg = i ? 1.0 : -1.0;
        TG_ScV D[TG_SC_PMAX];
        int nd;
        na = tg_sc_halfplane(T, 3, sg * a, sg * b, sg * c - h0, A);                  /* sg*s >= h0 */
        if (!na) continue;
        nc = tg_sc_halfplane(A, na, -sg * a, -sg * b, -sg * c + h1, C);              /* h0 <= sg*s <= h1: under it */
        /* over the dirt a steep face is pressed too: a skirt falling from a main road higher than the dirt hung
         * over it, unpressed (seed 2017, +479 near the rejoin) */
        if (nc) tg_sc_slice_emit(bd, C, nc, 0, pc, pn, npc, maxpc);
        nb = tg_sc_halfplane(A, na, sg * a, sg * b, sg * c - h1, B);                 /* sg*s >= h1: past the edge */
        if (!nb) continue;
        nd = tg_sc_halfplane(B, nb, -sg * a, -sg * b, -sg * c + h2, D);              /* h1 <= sg*s <= h2: the bank */
        if (nd) tg_sc_slice_emit(bd, D, nd, wall, pc, pn, npc, maxpc);
        nd = tg_sc_halfplane(B, nb, sg * a, sg * b, sg * c - h2, D);                 /* past the bank: as it was */
        if (nd && *npc < maxpc) { memcpy(pc[*npc], D, sizeof(TG_ScV) * (size_t)nd); pn[*npc] = nd; (*npc)++; }
    }
    /* the middle (|s| < h0) past the chord's two ends */
    na = tg_sc_halfplane(T, 3, a, b, c + h0, A);                                      /* s >= -h0 */
    if (na) {
        nb = tg_sc_halfplane(A, na, -a, -b, -c + h0, B);                              /* s <= h0 */
        if (nb) {
            nc = tg_sc_halfplane(B, nb, -ta, -tb, -tc, C);                            /* t <= 0 */
            TG_SC_EMIT(C, nc);
            nc = tg_sc_halfplane(B, nb, ta, tb, tc - bd->l, C);                       /* t >= 1 */
            TG_SC_EMIT(C, nc);
        }
    }
#undef TG_SC_EMIT
    return 1;
}
/* grow the 5-array vertex block X (cap each) so `need` more fit after `no`; returns 0 when out of memory */
static int tg_sc_grow(double **X, int *cap, int no, int need)
{
    double *nx;
    int nc, i;
    if (no + need <= *cap) return 1;
    nc = (*cap) * 2 + need + 64;
    nx = (double *)malloc(sizeof(double) * (size_t)nc * 5);
    if (!nx) return 0;
    for (i = 0; i < 5; i++) memcpy(nx + (size_t)i * nc, *X + (size_t)i * (*cap), sizeof(double) * (size_t)no);
    free(*X);
    *X = nx; *cap = nc;
    return 1;
}
int tg_sc_clip_quads(const double *px, const double *py, const double *pz, const double *uu, const double *vv, int n,
                     const int *seg_page, const int *seg_nq, int nseg, double **opx, double **opy, double **opz,
                     double **ouu, double **ovv, int *on, int **oseg_page, int **oseg_nq, int *onseg)
{
    TG_ScBand band[TD5_TG_BRANCH_MAX];
    int nband = 0, f, q, s, qbase, cap, no = 0, touched = 0;
    double *X = NULL, *Y = NULL, *Z = NULL, *U = NULL, *V = NULL;
    int *SP = NULL, *SQ = NULL;
    TG_ScV (*pcb)[TG_SC_PMAX] = NULL, (*pc[2])[TG_SC_PMAX];
    int pn[2][TG_SC_NPC];
    if (!tg_sc_clip_on() || n < 4 || (n & 3)) return 0;
    for (f = 0; f < s_fork_count; f++) {
        const TG_RaFrame *fr = &s_ra_frame[f];
        double dx, dz, l;
        if (s_forks[f].kind != TG_FORK_SHORTCUT || fr->n < 2 || !(fr->half > 0.0)) continue;
        dx = fr->cx[fr->n - 1] - fr->cx[0]; dz = fr->cz[fr->n - 1] - fr->cz[0]; l = hypot(dx, dz);
        if (!(l > 1.0)) continue;
        band[nband].fi = f; band[nband].ax = fr->cx[0]; band[nband].az = fr->cz[0];
        band[nband].ux = dx / l; band[nband].uz = dz / l; band[nband].l = l; band[nband].half = fr->half;
        band[nband].bank = (double)td5_env_int("TD5RE_TG_SHORTCUT_BANK", 1500, 0, 20000);
        nband++;
    }
    if (!nband) return 0;
    {   /* cheap first pass: does any quad come near a band at all? */
        int hit = 0;
        for (q = 0; q < n / 4 && !hit; q++) {
            int b;
            for (b = 0; b < nband && !hit; b++) {
                const TG_ScBand *bd = &band[b];
                double smin = 1e30, smax = -1e30, tmin = 1e30, tmax = -1e30;
                int i;
                for (i = 0; i < 4; i++) {
                    const double dx = px[q * 4 + i] - bd->ax, dz = pz[q * 4 + i] - bd->az;
                    const double sv = dx * bd->uz - dz * bd->ux, tv = (dx * bd->ux + dz * bd->uz) / bd->l;
                    if (sv < smin) smin = sv;
                    if (sv > smax) smax = sv;
                    if (tv < tmin) tmin = tv;
                    if (tv > tmax) tmax = tv;
                }
                if (!(smax < -bd->half || smin > bd->half || tmax < 0.0 || tmin > 1.0)) hit = 1;
            }
        }
        if (!hit) return 0;
    }
    cap = n * 4 + 64;
    X = (double *)malloc(sizeof(double) * (size_t)cap * 5);
    SP = (int *)malloc(sizeof(int) * (size_t)(nseg > 0 ? nseg : 1) * 2);
    pcb = (TG_ScV (*)[TG_SC_PMAX])malloc(sizeof(TG_ScV) * TG_SC_PMAX * 2 * TG_SC_NPC);   /* per call: workers run this */
    if (!X || !SP || !pcb) { free(X); free(SP); free(pcb); return 0; }
    pc[0] = pcb; pc[1] = pcb + TG_SC_NPC;
    Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap; SQ = SP + nseg;
    qbase = 0;
    for (s = 0; s < nseg; s++) {
        int nq_out = 0;
        SP[s] = seg_page[s];
        for (q = qbase; q < qbase + seg_nq[s] && q < n / 4; q++) {
            /* the pieces of this quad: start with its two triangles, cut by each band in turn */
            int cur = 0, npc = 0, b, i, k, cut = 0;
            for (i = 0; i < 2; i++) {
                static const int tri[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
                for (k = 0; k < 3; k++) {
                    const int vi = q * 4 + tri[i][k];
                    pc[0][npc][k].x = px[vi]; pc[0][npc][k].y = py[vi]; pc[0][npc][k].z = pz[vi];
                    pc[0][npc][k].u = uu[vi]; pc[0][npc][k].v = vv[vi];
                }
                pn[0][npc++] = 3;
            }
            for (b = 0; b < nband; b++) {
                int nn = 0, p;
                for (p = 0; p < npc; p++) {
                    /* fan the piece into triangles and cut each (a piece is convex) */
                    int t;
                    for (t = 1; t + 1 < pn[cur][p]; t++) {
                        TG_ScV T[3];
                        T[0] = pc[cur][p][0]; T[1] = pc[cur][p][t]; T[2] = pc[cur][p][t + 1];
                        if (tg_sc_cut_tri(&band[b], T, pc[cur ^ 1], pn[cur ^ 1], &nn, TG_SC_NPC)) cut = 1;
                        else if (nn < TG_SC_NPC) { memcpy(pc[cur ^ 1][nn], T, sizeof T); pn[cur ^ 1][nn++] = 3; }
                    }
                }
                cur ^= 1; npc = nn;
            }
            if (!cut) {   /* untouched: the quad as it was */
                if (!tg_sc_grow(&X, &cap, no, 4)) break;
                Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap;
                for (k = 0; k < 4; k++) {
                    const int vi = q * 4 + k;
                    X[no] = px[vi]; Y[no] = py[vi]; Z[no] = pz[vi]; U[no] = uu[vi]; V[no] = vv[vi]; no++;
                }
                nq_out++;
                continue;
            }
            touched = 1;
            s_sc_clip_tris++;
            for (i = 0; i < npc; i++) {
                int t;
                for (t = 1; t + 1 < pn[cur][i]; t++) {   /* a triangle as a quad with its last corner doubled */
                    const TG_ScV *tv[4];
                    if (!tg_sc_grow(&X, &cap, no, 4)) break;
                    Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap;
                    tv[0] = &pc[cur][i][0]; tv[1] = &pc[cur][i][t]; tv[2] = &pc[cur][i][t + 1]; tv[3] = tv[2];
                    for (k = 0; k < 4; k++) { X[no] = tv[k]->x; Y[no] = tv[k]->y; Z[no] = tv[k]->z; U[no] = tv[k]->u; V[no] = tv[k]->v; no++; }
                    nq_out++;
                }
            }
        }
        SQ[s] = nq_out;
        qbase += seg_nq[s];
    }
    free(pcb);
    if (!touched) { free(X); free(SP); return 0; }
    if (no == 0) {   /* everything was over the dirt: one degenerate quad keeps the mesh (its offset is recorded) */
        for (q = 0; q < 4; q++) { X[q] = px[0]; Y[q] = py[0] - 50.0; Z[q] = pz[0]; U[q] = uu[0]; V[q] = vv[0]; }
        no = 4; SQ[0] = 1;
        for (s = 1; s < nseg; s++) SQ[s] = 0;
    }
    {   /* drop empty commands */
        int w = 0;
        for (s = 0; s < nseg; s++) if (SQ[s] > 0) { SP[w] = SP[s]; SQ[w] = SQ[s]; w++; }
        /* SQ and SP share a buffer; SQ starts at SP + nseg and w <= nseg, so the copies above never overlap wrongly */
        *onseg = w;
    }
    *opx = X; *opy = Y; *opz = Z; *ouu = U; *ovv = V; *on = no; *oseg_page = SP; *oseg_nq = SQ;
    return 1;
}
long tg_sc_clip_count(void) { return s_sc_clip_tris; }

/* [round I IC item 5] THE RING CUT. The far TERRAIN band of a main span is laid along that span's normal and reaches
 * ~30000 units out; at a roundabout's first rows the corridor has barely parted, so tg_carriageway_reach is small
 * there and one band triangle sweeps over rows far round the ring, above the corridor half and the island (seed 3
 * F=407: a 30000-unit band triangle at y 1500..1700 over the corridor road at ~1330, the carriageway under grass from
 * the driver's seat; seed 2: 14% of the island outline under terrain). The footprint of every ring (rung quads from
 * the main half's OUTER edge to the corridor's OUTER edge: both carriageways, the flush fill and the island) is
 * built once on the main thread (tg_ra_clip_prepare), and a terrain-band quad loses what lies inside it
 * (tg_ra_clip_set around tg_emit_fb_terrain only: skirts, fills and underlays are never cut). Everything in the
 * footprint is covered by the road, the fill or the island, so nothing opens. TD5RE_TG_RA_TERRAIN_CLIP=0 = no cut. */
#define TG_RA_CLIP_RINGS 8
typedef struct { int n; double x0, x1, z0, z1; double mo[TD5_TG_BYPASS_MAXK + 2][2], co[TD5_TG_BYPASS_MAXK + 2][2]; } TG_RaClipRing;
static TG_RaClipRing s_ra_clip[TG_RA_CLIP_RINGS];
static int s_ra_clip_n;
static TG_SlotInt s_ra_clip_x[TG_ACCT_SLOTS];
static long s_ra_clip_tris;   /* telemetry (main thread view; racy across workers, log only) */
void tg_ra_clip_prepare(const TG_NodeList *nl)
{
    int f;
    s_ra_clip_n = 0;
    if (!nl || !td5_env_int("TD5RE_TG_RA_TERRAIN_CLIP", 0, 0, 1)) return;   /* WIP, unverified: default OFF */
    for (f = 0; f < s_fork_count && s_ra_clip_n < TG_RA_CLIP_RINGS; f++) {
        const TG_Fork *fk = &s_forks[f];
        TG_RaClipRing *r = &s_ra_clip[s_ra_clip_n];
        const double sd = (fk->side > 0) ? 1.0 : -1.0;
        int k;
        if (fk->kind != TG_FORK_ROUNDABOUT || fk->len < 2 || fk->len + 1 > TD5_TG_BYPASS_MAXK + 1) continue;
        if (fk->F + 2 + fk->len > nl->count) continue;
        r->n = 0; r->x0 = r->z0 = 1e300; r->x1 = r->z1 = -1e300;
        for (k = 0; k <= fk->len; k++) {
            const TG_Node *n = &nl->v[fk->F + 1 + k];
            const double w = n->width;
            const double ms = -sd * w * (1.0 - fk->fm) * 0.5, hm = w * fk->fm * 0.5;
            const double hb = w * tg_fork_br_wscale(f, k) * 0.5;
            TG_Node t;
            double sh = 0.0, a[4];
            const TG_Node *c = tg_fork_corr_node(f, k, n, &t, &sh);
            int q;
            r->mo[k][0] = n->x + n->tz * (ms - sd * hm); r->mo[k][1] = n->z - n->tx * (ms - sd * hm);
            r->co[k][0] = c->x + c->tz * (sh + sd * hb); r->co[k][1] = c->z - c->tx * (sh + sd * hb);
            a[0] = r->mo[k][0]; a[1] = r->co[k][0]; a[2] = r->mo[k][1]; a[3] = r->co[k][1];
            for (q = 0; q < 2; q++) {
                if (a[q] < r->x0) r->x0 = a[q];
                if (a[q] > r->x1) r->x1 = a[q];
                if (a[2 + q] < r->z0) r->z0 = a[2 + q];
                if (a[2 + q] > r->z1) r->z1 = a[2 + q];
            }
            r->n++;
        }
        s_ra_clip_n++;
    }
    s_ra_clip_tris = 0;
    if (s_ra_clip_n)
        TD5_LOG_I(LOG_TAG, "trackgen: [RA TERRAIN CLIP] %d ring footprint(s) prepared (TD5RE_TG_RA_TERRAIN_CLIP=1)",
                  s_ra_clip_n);
}
void tg_ra_clip_set(int on) { s_ra_clip_x[tg_tslot()].v = on && s_ra_clip_n > 0; }
static int tg_ra_clip_on(void) { return s_ra_clip_x[tg_tslot()].v; }
long tg_ra_clip_count(void) { return s_ra_clip_tris; }

/* P minus the convex triangle T (x,z): what is left of P (all of it when P misses T) is appended to out; returns 1
 * when P was split or lost a part, 0 when it was appended whole */
static int tg_ra_subtract_tri(const TG_ScV *P, int np, const double T[3][2], TG_ScV (*out)[TG_SC_PMAX], int *on,
                              int *nout, int maxo)
{
    double V[3][2];
    TG_ScV rem[TG_SC_PMAX], tmp[TG_SC_PMAX], piece[TG_SC_PMAX];
    int nr = np, i, np2;
    const double ar = (T[1][0] - T[0][0]) * (T[2][1] - T[0][1]) - (T[1][1] - T[0][1]) * (T[2][0] - T[0][0]);
    if (fabs(ar) < 1.0) {                                /* degenerate rung half: P whole */
        if (*nout < maxo) { memcpy(out[*nout], P, sizeof(TG_ScV) * (size_t)np); on[*nout] = np; (*nout)++; }
        return 0;
    }
    for (i = 0; i < 3; i++) {                            /* counter-clockwise in (x, z) */
        const int j = ar > 0.0 ? i : 2 - i;
        V[i][0] = T[j][0]; V[i][1] = T[j][1];
    }
    memcpy(rem, P, sizeof(TG_ScV) * (size_t)np);
    for (i = 0; i < 3; i++) {
        const double ax = V[i][0], az = V[i][1], bx = V[(i + 1) % 3][0], bz = V[(i + 1) % 3][1];
        /* inside of edge a->b: (b - a) x (p - a) >= 0, i.e. a*x + b*z + c >= 0 with: */
        const double la = -(bz - az), lb = (bx - ax), lc = (bz - az) * ax - (bx - ax) * az;
        np2 = tg_sc_halfplane(rem, nr, -la, -lb, -lc, piece);   /* outside this edge: kept */
        if (np2 && *nout < maxo) { memcpy(out[*nout], piece, sizeof(TG_ScV) * (size_t)np2); on[*nout] = np2; (*nout)++; }
        nr = tg_sc_halfplane(rem, nr, la, lb, lc, tmp);
        if (!nr) return i > 0 || np2 != np;              /* nothing left inside: P was outside T (split or whole) */
        memcpy(rem, tmp, sizeof(TG_ScV) * (size_t)nr);
    }
    return 1;                                            /* rem lies inside T: dropped */
}

int tg_ra_clip_quads(const double *px, const double *py, const double *pz, const double *uu, const double *vv, int n,
                     const int *seg_page, const int *seg_nq, int nseg, double **opx, double **opy, double **opz,
                     double **ouu, double **ovv, int *on, int **oseg_page, int **oseg_nq, int *onseg)
{
    int q, s, r, k, cap, no = 0, touched = 0, qbase;
    double *X = NULL, *Y, *Z, *U, *V;
    int *SP = NULL, *SQ;
    TG_ScV (*pcb)[TG_SC_PMAX] = NULL, (*pc[2])[TG_SC_PMAX];
    int *pn[2];
    if (!tg_ra_clip_on() || n < 4 || (n & 3)) return 0;
    {   /* cheap first pass: does any quad come near a ring at all? */
        int hit = 0;
        for (q = 0; q < n / 4 && !hit; q++) {
            double x0 = 1e300, x1 = -1e300, z0 = 1e300, z1 = -1e300;
            int i;
            for (i = 0; i < 4; i++) {
                const double x = px[q * 4 + i], z = pz[q * 4 + i];
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (z < z0) z0 = z;
                if (z > z1) z1 = z;
            }
            for (r = 0; r < s_ra_clip_n && !hit; r++)
                if (!(x1 < s_ra_clip[r].x0 || x0 > s_ra_clip[r].x1 || z1 < s_ra_clip[r].z0 || z0 > s_ra_clip[r].z1)) hit = 1;
        }
        if (!hit) return 0;
    }
    cap = n * 4 + 64;
    X = (double *)malloc(sizeof(double) * (size_t)cap * 5);
    SP = (int *)malloc(sizeof(int) * (size_t)(nseg > 0 ? nseg : 1) * 2);
    pcb = (TG_ScV (*)[TG_SC_PMAX])malloc(sizeof(TG_ScV) * TG_SC_PMAX * 2 * TG_SC_NPC);
    pn[0] = (int *)malloc(sizeof(int) * 2 * TG_SC_NPC);
    if (!X || !SP || !pcb || !pn[0]) { free(X); free(SP); free(pcb); free(pn[0]); return 0; }
    pn[1] = pn[0] + TG_SC_NPC;
    pc[0] = pcb; pc[1] = pcb + TG_SC_NPC;
    Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap; SQ = SP + nseg;
    qbase = 0;
    for (s = 0; s < nseg; s++) {
        int nq_out = 0;
        SP[s] = seg_page[s];
        for (q = qbase; q < qbase + seg_nq[s] && q < n / 4; q++) {
            int cur = 0, npc = 0, i, kk, cut = 0;
            for (i = 0; i < 2; i++) {
                static const int tri[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
                for (kk = 0; kk < 3; kk++) {
                    const int vi = q * 4 + tri[i][kk];
                    pc[0][npc][kk].x = px[vi]; pc[0][npc][kk].y = py[vi]; pc[0][npc][kk].z = pz[vi];
                    pc[0][npc][kk].u = uu[vi]; pc[0][npc][kk].v = vv[vi];
                }
                pn[0][npc++] = 3;
            }
            for (r = 0; r < s_ra_clip_n; r++) {
                const TG_RaClipRing *rg = &s_ra_clip[r];
                for (k = 0; k + 1 < rg->n; k++) {
                    const double T0[3][2] = { { rg->mo[k][0], rg->mo[k][1] }, { rg->co[k][0], rg->co[k][1] },
                                              { rg->co[k + 1][0], rg->co[k + 1][1] } };
                    const double T1[3][2] = { { rg->mo[k][0], rg->mo[k][1] }, { rg->co[k + 1][0], rg->co[k + 1][1] },
                                              { rg->mo[k + 1][0], rg->mo[k + 1][1] } };
                    int h;
                    for (h = 0; h < 2; h++) {
                        const double (*T)[2] = h ? T1 : T0;
                        double tx0 = T[0][0], tx1 = T[0][0], tz0 = T[0][1], tz1 = T[0][1];
                        int nn = 0, p, j;
                        for (j = 1; j < 3; j++) {
                            if (T[j][0] < tx0) tx0 = T[j][0];
                            if (T[j][0] > tx1) tx1 = T[j][0];
                            if (T[j][1] < tz0) tz0 = T[j][1];
                            if (T[j][1] > tz1) tz1 = T[j][1];
                        }
                        for (p = 0; p < npc; p++) {
                            double bx0 = 1e300, bx1 = -1e300, bz0 = 1e300, bz1 = -1e300;
                            for (j = 0; j < pn[cur][p]; j++) {
                                const TG_ScV *v = &pc[cur][p][j];
                                if (v->x < bx0) bx0 = v->x;
                                if (v->x > bx1) bx1 = v->x;
                                if (v->z < bz0) bz0 = v->z;
                                if (v->z > bz1) bz1 = v->z;
                            }
                            if (bx1 < tx0 || bx0 > tx1 || bz1 < tz0 || bz0 > tz1) {
                                if (nn < TG_SC_NPC) {   /* nowhere near: carried over whole */
                                    memcpy(pc[cur ^ 1][nn], pc[cur][p], sizeof(TG_ScV) * (size_t)pn[cur][p]);
                                    pn[cur ^ 1][nn++] = pn[cur][p];
                                }
                            } else if (tg_ra_subtract_tri(pc[cur][p], pn[cur][p], T, pc[cur ^ 1], pn[cur ^ 1], &nn,
                                                          TG_SC_NPC)) {
                                cut = 1;   /* the function wrote what is left of the piece (whole when untouched) */
                            }
                        }
                        cur ^= 1; npc = nn;
                    }
                }
            }
            if (!cut) {
                if (!tg_sc_grow(&X, &cap, no, 4)) break;
                Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap;
                for (kk = 0; kk < 4; kk++) {
                    const int vi = q * 4 + kk;
                    X[no] = px[vi]; Y[no] = py[vi]; Z[no] = pz[vi]; U[no] = uu[vi]; V[no] = vv[vi]; no++;
                }
                nq_out++;
                continue;
            }
            touched = 1;
            s_ra_clip_tris++;
            for (i = 0; i < npc; i++) {
                int t;
                for (t = 1; t + 1 < pn[cur][i]; t++) {   /* a triangle as a quad with its last corner doubled */
                    const TG_ScV *tv[4];
                    if (!tg_sc_grow(&X, &cap, no, 4)) break;
                    Y = X + cap; Z = Y + cap; U = Z + cap; V = U + cap;
                    tv[0] = &pc[cur][i][0]; tv[1] = &pc[cur][i][t]; tv[2] = &pc[cur][i][t + 1]; tv[3] = tv[2];
                    for (kk = 0; kk < 4; kk++) { X[no] = tv[kk]->x; Y[no] = tv[kk]->y; Z[no] = tv[kk]->z; U[no] = tv[kk]->u; V[no] = tv[kk]->v; no++; }
                    nq_out++;
                }
            }
        }
        SQ[s] = nq_out;
        qbase += seg_nq[s];
    }
    free(pcb); free(pn[0]);
    if (!touched) { free(X); free(SP); return 0; }
    if (no == 0) {   /* everything was inside a ring: one degenerate quad keeps the mesh (its offset is recorded) */
        for (q = 0; q < 4; q++) { X[q] = px[0]; Y[q] = py[0] - 50.0; Z[q] = pz[0]; U[q] = uu[0]; V[q] = vv[0]; }
        no = 4; SQ[0] = 1;
        for (s = 1; s < nseg; s++) SQ[s] = 0;
    }
    {
        int w = 0;
        for (s = 0; s < nseg; s++) if (SQ[s] > 0) { SP[w] = SP[s]; SQ[w] = SQ[s]; w++; }
        *onseg = w;
    }
    *opx = X; *opy = Y; *opz = Z; *ouu = U; *ovv = V; *on = no; *oseg_page = SP; *oseg_nq = SQ;
    return 1;
}
static double s_sc_cx[TD5_TG_BYPASS_MAXK], s_sc_cz[TD5_TG_BYPASS_MAXK], s_sc_tx[TD5_TG_BYPASS_MAXK], s_sc_tz[TD5_TG_BYPASS_MAXK];
static int tg_shortcut_eval_chord(const TG_NodeList *nl, int F, int L, int lanes, int br, double *lat_out, double *save_out,
                                  int *side_out)
{
    const int A = F + 1, B = F + 1 + L;
    const TG_Node *na, *nb, *nm;
    const double w = nl->v[F].width, fb = (double)br / (double)lanes;
    const double mouth = w * (1.0 - fb) * 0.5, halfb = w * fb * 0.5;
    const double cap = TD5_TG_R8_LAT_MAX - halfb - 1500.0;
    const double io = w * 0.5 - 0.5 * (double)TD5_TG_SPAN_LENGTH;   /* inner lane centre, on the chord's side */
    double fs, m0x, m0z, m1x, m1z, dx, dz, dl, ux, uz, arc = 0.0, ins = 0.0, ax0 = 0, az0 = 0, ix0 = 0, iz0 = 0;
    int k, j, n_steep = 0;
    s_sc_last_why = "window too long"; s_sc_last_k = -1; s_sc_last_t = 0.0;
    if (L + 1 >= TD5_TG_BYPASS_MAXK || B >= nl->count || L < 8) return 0;
    na = &nl->v[A]; nb = &nl->v[B]; nm = &nl->v[A + L / 2];
    {   /* which side the chord lies on, from the middle of the bend */
        const double cx = (na->x + nb->x) * 0.5 - nm->x, cz = (na->z + nb->z) * 0.5 - nm->z;
        fs = (cx * nm->tz - cz * nm->tx) > 0.0 ? 1.0 : -1.0;
    }
    m0x = na->x + na->tz * fs * mouth; m0z = na->z - na->tx * fs * mouth;
    m1x = nb->x + nb->tz * fs * mouth; m1z = nb->z - nb->tx * fs * mouth;
    dx = m1x - m0x; dz = m1z - m0z; dl = hypot(dx, dz);
    if (dl < 1500.0) { s_sc_last_why = "mouths too close"; return 0; }
    ux = dx / dl; uz = dz / dl;
    /* the road must run along the chord at both mouths (a detour does; 10 degrees of slack) */
    if (na->tx * ux + na->tz * uz < 0.985 || nb->tx * ux + nb->tz * uz < 0.985) {
        s_sc_last_why = "the road leaves the chord line at a mouth"; return 0;
    }
    for (k = 0; k <= L; k++) {
        const TG_Node *n = &nl->v[A + k];
        const double px = m0x + dx * (double)k / (double)L, pz = m0z + dz * (double)k / (double)L;
        const double ix = n->x + n->tz * fs * io, iz = n->z - n->tx * fs * io;
        const double lat = hypot(px - n->x, pz - n->z);
        if (k > 0) { arc += hypot(n->x - ax0, n->z - az0); ins += hypot(ix - ix0, iz - iz0); }
        ax0 = n->x; az0 = n->z; ix0 = ix; iz0 = iz;
        s_sc_cx[k] = px; s_sc_cz[k] = pz; s_sc_tx[k] = ux; s_sc_tz[k] = uz;
        lat_out[k] = fs * lat;
        s_sc_last_k = k; s_sc_last_t = lat;
        if (lat > cap) { s_sc_rej[0]++; s_sc_last_why = "chord past the lateral cap"; return 0; }
        if (k < 4 || k > L - 4) continue;                              /* the mouths sit on the road by design */
        if (tg_world_is_water(px, pz)) { s_sc_rej[1]++; s_sc_last_why = "water"; return 0; }
        if (tg_world_slope(px, pz) >= TG_WORLD_STEEP_SLOPE &&
            ++n_steep * 100 > tg_shortcut_steep_pct() * (L - 7)) { s_sc_rej[2]++; s_sc_last_why = "steep"; return 0; }
        if (tg_world_occ_near(px, pz, halfb + TG_SC_MARGIN, TG_WO_STREET)) { s_sc_rej[3]++; s_sc_last_why = "street"; return 0; }
        for (j = 0; j < nl->count - 1; j += 2) {                       /* the main road elsewhere */
            const double r = w * 0.5 + halfb + TG_SC_MARGIN;
            if (j >= A + k - 8 && j <= A + k + 8) continue;           /* the road beside this point, mouths included */
            if ((nl->v[j].x - px) * (nl->v[j].x - px) + (nl->v[j].z - pz) * (nl->v[j].z - pz) < r * r) {
                s_sc_rej[4]++; s_sc_last_why = "main road"; return 0;
            }
        }
    }
    /* the end rows take the main nodes' own tangents, so they meet the fork and rejoin rows exactly */
    s_sc_tx[0] = na->tx; s_sc_tz[0] = na->tz; s_sc_tx[L] = nb->tx; s_sc_tz[L] = nb->tz;
    s_sc_last_why = "";
    if (arc <= 1.0 || ins <= 1.0) { s_sc_last_why = "zero length"; return 0; }
    s_sc_last_arc = arc; s_sc_last_ins = ins; s_sc_last_cor = dl;
    *save_out = 1.0 - dl / (td5_env_flag_on("TD5RE_TG_SHORTCUT_MEASURE") ? ins : arc);
    *side_out = fs > 0.0 ? 1 : -1;
    return 1;
}
/* [round F FD feature 3] The chord's row heights where it runs along the main road. Row k sits at k/L of the chord
 * but takes main node F+1+k's height, and the rows are spaced along the short chord while the nodes run along the long
 * arc. At a mouth the chord rides the main road's own straight, so on a grade the dirt sat under the main road there
 * (seed 2007: 334 units at the rejoin, the main road and its skirt over the dirt). A row now takes the main road's
 * height at its own point, in full where the dirt overlaps the main carriageway, fading to the node's height over
 * TD5RE_TG_SHORTCUT_MOUTH_BLEND (4000) units past it. 0 = the node heights. */
static void tg_shortcut_mouth_heights(const TG_NodeList *nl, int fi)
{
    TG_RaFrame *fr = &s_ra_frame[fi];
    const TG_Fork *fk = &s_forks[fi];
    const double blend = (double)td5_env_int("TD5RE_TG_SHORTCUT_MOUTH_BLEND", 4000, 0, 40000);
    const int L = fr->n - 1, A = fk->F + 1;
    const double halfb = nl->v[fk->F].width * fk->fb * 0.5;
    int k, j, moved = 0;
    double worst = 0.0;
    fr->half = halfb;
    for (k = 0; k <= L && A + k < nl->count; k++) fr->ry[k] = nl->v[A + k].y;
    if (blend <= 0.0 || L < 2) return;
    for (k = 0; k <= L; k++) {
        const double px = fr->cx[k], pz = fr->cz[k];
        const int j0 = (k <= L / 2) ? fk->F - 8 : A + L / 2, j1 = (k <= L / 2) ? A + L / 2 : fk->R + 8;
        double bd = 1e30, bh = 0.0, bw = 0.0, wgt;
        if (A + k >= nl->count) break;
        for (j = j0; j < j1; j++) {
            const TG_Node *a, *b;
            double sx, sz, l2, t, d;
            if (j < 0 || j + 1 >= nl->count) continue;
            a = &nl->v[j]; b = &nl->v[j + 1];
            sx = b->x - a->x; sz = b->z - a->z; l2 = sx * sx + sz * sz;
            t = l2 > 1.0 ? ((px - a->x) * sx + (pz - a->z) * sz) / l2 : 0.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            d = hypot(px - (a->x + t * sx), pz - (a->z + t * sz));
            if (d < bd) { bd = d; bh = a->y + (b->y - a->y) * t; bw = a->width + (b->width - a->width) * t; }
        }
        if (bd >= 1e29) continue;
        {
            const double u = (bd - (0.5 * bw + halfb)) / blend;
            wgt = u <= 0.0 ? 1.0 : (u >= 1.0 ? 0.0 : 1.0 - u * u * (3.0 - 2.0 * u));
        }
        if (wgt <= 0.0) continue;
        fr->dy[k] = wgt * (bh - nl->v[A + k].y);
        fr->ry[k] = nl->v[A + k].y + fr->dy[k];
        if (fabs(fr->dy[k]) > fabs(worst)) worst = fr->dy[k];
        if (fabs(fr->dy[k]) > 1.0) moved++;
    }
    TD5_LOG_I(LOG_TAG, "trackgen: [SHORTCUT] heights of F=%d: %d of %d rows follow the main road, largest change %.0f",
              fk->F, moved, L + 1, worst);
}
static void tg_shortcut_place(const TG_NodeList *nl, int ring)
{
    static double lat[TD5_TG_BYPASS_MAXK], best_lat[TD5_TG_BYPASS_MAXK];
    /* -1 = rolled per seed, 0..2 (the recommended pick); 0 = off (default until accepted); N = exactly N wanted */
    int want = td5_env_int("TD5RE_TG_SHORTCUTS", -1, -1, 8);   /* [round F FD feature 3] on: rolled 0..2 */
    const double smin = td5_env_int("TD5RE_TG_SHORTCUT_SAVE_MIN", 15, 5, 90) / 100.0;   /* Mariano: 15% (2026-12-04) */
    const double smax = td5_env_int("TD5RE_TG_SHORTCUT_SAVE_MAX", 60, 10, 95) / 100.0;
    const int fin = tg_finish_span(ring);
    int made = 0, i, f, tried = 0;
    if (want < 0) want = (int)(tg_roll_hash_at(0x2205F003u, 0) % 3u);
    if (want <= 0) return;
    {   /* [round F FD feature 3] DELIBERATE DETOURS first: the walk bent the main road out and back over each live
         * window (td5_tg_road.c); the shortcut is that window's chord */
        int d, nd = tg_detour_count();
        for (d = 0; d < nd && made < want && s_fork_count < TD5_TG_BRANCH_MAX; d++) {
            int first, L, dside, q, ok = 1, side, lanes, br, mainl;
            double save = -0.01;
            const char *why = "";
            if (!tg_detour_get(d, &first, &L, &dside)) continue;
            i = first - 1;
            if (i < 1 || i + 1 + L + 24 >= fin || i + 1 + L + 2 >= nl->count) { why = "past the finish"; ok = 0; }
            lanes = ok ? nl->v[i].lanes : 0;
            if (ok) {
                tg_fork_split_lanes(TG_FORK_SHORTCUT, lanes, &mainl, &br);
                if (mainl < 1) { why = "too few lanes"; ok = 0; }
            }
            for (f = 0; f < s_fork_count && ok; f++)
                if (i - TD5_TG_BRANCH_WIDEN - 14 <= s_forks[f].R + 12 && i + 1 + L + 14 >= s_forks[f].F - TD5_TG_BRANCH_WIDEN - 12) { why = "a fork"; ok = 0; }
            for (q = i - TD5_TG_BRANCH_WIDEN - 2; ok && q <= i + 1 + L + 2; q++) {
                if (nl->v[q].lanes != lanes) { why = "lane change"; ok = 0; }
                else if (tg_struct_kind(q) != TG_ST_NONE) { why = "bridge/tunnel"; ok = 0; }
            }
            if (ok && !tg_shortcut_eval_chord(nl, i, L, lanes, br, lat, &save, &side)) { why = s_sc_last_why; ok = 0; }
            if (ok && (save < smin || save > smax)) { why = "saving"; ok = 0; }
            if (!ok) {
                TD5_LOG_I(LOG_TAG, "trackgen: [SHORTCUT] detour %d (node %d, %d spans) has no shortcut: %s (corridor node %d, "
                          "lateral %.0f, saving %.0f%%)", d, first, L, why, s_sc_last_k, s_sc_last_t, save * 100.0);
                continue;
            }
            {
                TG_Fork *fk = &s_forks[s_fork_count];
                memset(fk, 0, sizeof *fk);
                fk->F = i; fk->len = L; fk->R = i + 1 + L; fk->sep = 1.0;
                fk->lanes = lanes; fk->kind = TG_FORK_SHORTCUT; fk->main_lanes = mainl; fk->br_lanes = br;
                fk->fm = (double)mainl / (double)lanes; fk->fb = (double)br / (double)lanes;
                fk->side = side; fk->clen = L;
                for (f = 0; f <= L; f++) s_bypass_lat[s_fork_count][f] = lat[f];
                {   /* the chord's rows ride their own frame (tg_fork_corr_node) */
                    TG_RaFrame *fr = &s_ra_frame[s_fork_count];
                    memset(fr, 0, sizeof *fr);
                    for (f = 0; f <= L; f++) { fr->cx[f] = s_sc_cx[f]; fr->cz[f] = s_sc_cz[f]; fr->tx[f] = s_sc_tx[f]; fr->tz[f] = s_sc_tz[f]; }
                    fr->n = L + 1;
                }
                tg_shortcut_mouth_heights(nl, s_fork_count);
                TD5_LOG_I(LOG_TAG, "trackgen: [SHORTCUT] detour %d: F=%d L=%d R=%d side=%s saves %.0f%% (centreline %.0f, "
                          "inside line %.0f, shortcut %.0f units; vs centreline %.0f%%) lanes %d -> main %d + shortcut %d",
                          d, fk->F, L, fk->R, side > 0 ? "L" : "R", save * 100.0, s_sc_last_arc, s_sc_last_ins,
                          s_sc_last_cor, (1.0 - s_sc_last_cor / s_sc_last_arc) * 100.0, lanes, mainl, br);
                s_fork_count++; made++;
            }
        }
    }
    for (i = TD5_TG_GRID_SPAN + 60; made < want && s_fork_count < TD5_TG_BRANCH_MAX && i < ring - 60; i += 10) {
        int L, best_L = -1, best_side = 0, lanes = nl->v[i].lanes, br, mainl;
        double best_save = 0.0, best_arc = 0.0, best_ins = 0.0, best_cor = 0.0;
        tg_fork_split_lanes(TG_FORK_SHORTCUT, lanes, &mainl, &br);
        if (mainl < 1) continue;
        for (L = 30; L <= 160; L += 2) {
            const int R = i + 1 + L;
            int q, ok = 1, side;
            double save;
            if (R + 24 >= fin || R + 2 >= nl->count) break;
            for (f = 0; f < s_fork_count && ok; f++)                   /* clear of every fork, planned or placed */
                if (i - TD5_TG_BRANCH_WIDEN - 14 <= s_forks[f].R + 12 && R + 14 >= s_forks[f].F - TD5_TG_BRANCH_WIDEN - 12) ok = 0;
            for (q = i - TD5_TG_BRANCH_WIDEN - 2; ok && q <= R + 2; q++)
                if (nl->v[q].lanes != lanes || tg_struct_kind(q) != TG_ST_NONE) ok = 0;
            if (!ok) break;                                            /* longer windows only add to the conflict */
            tried++;
            if (!tg_shortcut_eval(nl, i, L, lanes, br, lat, &save, &side)) continue;
            if (save > s_sc_best_seen && save <= smax) s_sc_best_seen = save;
            if (save < smin || save > smax) { s_sc_rej[5]++; continue; }
            if (save <= best_save) continue;
            best_save = save; best_L = L; best_side = side;
            best_arc = s_sc_last_arc; best_ins = s_sc_last_ins; best_cor = s_sc_last_cor;
            for (q = 0; q <= L; q++) best_lat[q] = lat[q];
        }
        if (best_L < 0) continue;
        {
            TG_Fork *fk = &s_forks[s_fork_count];
            memset(fk, 0, sizeof *fk);
            fk->F = i; fk->len = best_L; fk->R = i + 1 + best_L; fk->sep = 1.0;
            fk->lanes = lanes; fk->kind = TG_FORK_SHORTCUT; fk->main_lanes = mainl; fk->br_lanes = br;
            fk->fm = (double)mainl / (double)lanes; fk->fb = (double)br / (double)lanes;
            fk->side = best_side; fk->clen = best_L;
            for (f = 0; f <= best_L; f++) s_bypass_lat[s_fork_count][f] = best_lat[f];
            s_ra_frame[s_fork_count].n = 0;   /* a bend shortcut rides laterals on the main nodes */
            TD5_LOG_I(LOG_TAG, "trackgen: [SHORTCUT] F=%d L=%d R=%d side=%s saves %.0f%% (centreline %.0f, inside line %.0f, "
                      "shortcut %.0f units; vs centreline %.0f%%, vs inside line %.0f%%) lanes %d -> main %d + shortcut %d",
                      fk->F, best_L, fk->R, best_side > 0 ? "L" : "R", best_save * 100.0, best_arc, best_ins, best_cor,
                      (1.0 - best_cor / best_arc) * 100.0, (1.0 - best_cor / best_ins) * 100.0, lanes, mainl, br);
            s_fork_count++; made++;
            i = fk->R + 24;
        }
    }
    if (made > 0) {   /* fork order = F order; corridors are appended after the ring in that order (cbase) */
        int a, b, off = ring;
        for (a = 1; a < s_fork_count; a++)
            for (b = a; b > 0 && s_forks[b].F < s_forks[b - 1].F; b--) {
                TG_Fork t = s_forks[b]; s_forks[b] = s_forks[b - 1]; s_forks[b - 1] = t;
                { TG_RaFrame u = s_ra_frame[b]; s_ra_frame[b] = s_ra_frame[b - 1]; s_ra_frame[b - 1] = u; }
                for (f = 0; f < TD5_TG_BYPASS_MAXK; f++) {
                    double u = s_bypass_lat[b][f]; s_bypass_lat[b][f] = s_bypass_lat[b - 1][f]; s_bypass_lat[b - 1][f] = u;
                }
            }
        for (a = 0; a < s_fork_count; a++) {
            s_forks[a].cbase = off + 1;
            off += 1 + tg_fork_clen(a);
        }
    }
    TD5_LOG_I(LOG_TAG, "trackgen: [SHORTCUT] %d placed of %d wanted (%d windows tried, save %.0f..%.0f%%; rejected: "
              "side/cap %ld water %ld steep %ld street %ld main road %ld saving %ld fold %ld; best valid saving %.0f%%)",
              made, want, tried, smin * 100.0, smax * 100.0, s_sc_rej[0], s_sc_rej[1], s_sc_rej[2], s_sc_rej[3],
              s_sc_rej[4], s_sc_rej[5], s_sc_rej[6], s_sc_best_seen * 100.0);
    s_sc_best_seen = 0.0;
    memset(s_sc_rej, 0, sizeof s_sc_rej);
}

/* [TOPOLOGY-FIRST] Fork PLACEMENT, moved out of tg_emit_strip so it can run
 * before the street network (which paints the corridors into the raster and
 * may turn a fork into a BYPASS). Fills s_forks / s_fork_count for a main
 * ring of `ring` spans; corridors are appended after the ring in fork order,
 * which is what cbase records. Sets s_fork_placed so tg_emit_strip keeps the
 * table instead of placing again. */
void tg_fork_place(const TG_NodeList *nl, int ring)
{
    s_fork_count = 0;
    s_fork_placed = 0;
    if (!nl || !tg_branches_enabled()) { s_fork_placed = 1; return; }
    {
        const int min_len = tg_branch_min_len();
        int off = ring;                          /* append cursor after ring */
        /* [R20 FORK VARIETY] Placement USED to be constant: first fork at
         * GRID_SPAN+120 and a fixed 150-span gap, so every seed that shared a
         * plan rotation produced a byte-identical fork layout. The first-fork
         * offset and the inter-fork gap now come from tg_fork_first_off() /
         * tg_fork_gap() -- the SAME helpers the walk's stateless gates
         * (tg_span_in_fork_run, tg_fork_window_ahead) consult, so the walk
         * widens the road ahead of and keeps lane changes out of the SAME
         * seed-varied spans this loop commits to. (The first attempt moved the
         * loop only and left the gates on the old constants; the walk then
         * protected the old positions while the loop placed at new ones, and
         * every moved fork hit a lane change -> "lane count changes inside its
         * window" rejects, costing forks. Sharing the helpers is the fix.)
         * Knob OFF pins the old 120/150 (byte-identical). Deterministic in the
         * plan seed. NB: ON changes span counts and every fork position on
         * every seed. */
        const int first_off = tg_fork_first_off();
        const int fork_gap  = tg_fork_gap();
        int pos = TD5_TG_GRID_SPAN + first_off;  /* first fork, past the grid */
        unsigned int i;

        for (i = 0; i < (unsigned int)tg_branch_count_max() &&
                    s_fork_count < TD5_TG_BRANCH_MAX; i++) {
            int kind, kl; double ksep;
            tg_fork_plan((int)i, &kind, &kl, &ksep);
            /* [FORK KINDS] same floor rule as tg_span_in_fork_run */
            int L = (kind == TG_FORK_ISLAND) ? (kl < 3 ? 3 : kl)
                                             : (kind == TG_FORK_ROUNDABOUT) ? kl   /* [round F FD feature 4] */
                                             : (kl < min_len ? min_len : kl);
            int F = pos;
            int R;
            R = F + 1 + L;
            const int R_plan = R;   /* [round F FD item C] the planned rejoin: the next fork's position comes from it */
            const int lanes = nl->v[F].lanes;
            int main_half, br_lanes;
            int q, uniform = 1;
            tg_fork_split_lanes(kind, lanes, &main_half, &br_lanes);
            if (main_half < 1 || br_lanes < 1) break;
            if (lanes < tg_fork_kind_min_lanes(kind)) {
                /* [FORK KINDS] backstop: the walk widens the road ahead of a
                 * fork window, but a rejected section can leave it narrow. */
                TD5_LOG_W(LOG_TAG, "trackgen: fork %u %s at F=%d skipped: %d "
                          "lanes, needs %d", i, tg_fork_kind_name(kind), F,
                          lanes, tg_fork_kind_min_lanes(kind));
                pos = R + fork_gap;   /* [R20] same gap rule as the success path */
                continue;
            }
            if (R + 24 >= ring) break;           /* must fit on the ring */
            /* [LANES] fork arithmetic (lanes(F) = lanes(F+1) + lanes(B0),
             * all 147 shipped forks obey it) needs ONE lane count across
             * the widened approach, the split and the rejoin. */
            for (q = F - TD5_TG_BRANCH_WIDEN - 2; q <= R + 2; q++)
                if (q >= 0 && q < nl->count && nl->v[q].lanes != lanes) uniform = 0;
            if (!uniform) {
                TD5_LOG_W(LOG_TAG, "trackgen: fork %u at F=%d skipped: lane "
                          "count changes inside its window", i, F);
                pos = R + fork_gap;   /* [R20] same gap rule as the success path */
                continue;
            }
            /* [round F FD item C] a water deck may now sit in a planned window (tg_road_classify): no fork over it.
             * The zone is the fork proper, from the first widened span (F - WIDEN) to the rejoin: a deck in the
             * 2-span margins around it is fine (seed 99991: a 2-span stream at 771..772, the margin of its left fork
             * at 779, whose widening starts at 773). A deck in the fork moves the fork forward just past it, up
             * to 24 spans, when the moved fork keeps one lane count, no structure and the curvature cap the walk's
             * straightening gives a planned window; otherwise the fork is skipped. The next fork keeps its planned
             * position (R_plan), the one the walk straightened. */
            {
                int st_at = -1, st_last = -1;
                for (q = F - TD5_TG_BRANCH_WIDEN; q <= R; q++)
                    if (q >= 0 && q < nl->count && tg_struct_kind(q) != TG_ST_NONE) { if (st_at < 0) st_at = q; st_last = q; }
                if (st_at >= 0) {
                    int F2 = st_last + TD5_TG_BRANCH_WIDEN + 1, R2 = F2 + 1 + L, ok2 = 0;
                    if (F2 - F <= 24 && R2 + 24 < ring && kind != TG_FORK_ROUNDABOUT) {   /* a ring stays where the walk bowed it */
                        ok2 = 1;
                        for (q = F2 - TD5_TG_BRANCH_WIDEN - 2; q <= R2 + 2 && ok2; q++)
                            if (q < 0 || q >= nl->count || nl->v[q].lanes != lanes ||
                                (q >= F2 - TD5_TG_BRANCH_WIDEN && q <= R2 && tg_struct_kind(q) != TG_ST_NONE))
                                ok2 = 0;
                        if (ok2 && tg_fork_region_max_curve(nl, F2, L, ring) > tg_fork_region_max_curve(nl, F, L, ring) + 0.002 &&
                            tg_fork_region_max_curve(nl, F2, L, ring) > TD5_TG_FORK_MAX_TURN + 0.002)
                            ok2 = 0;
                    }
                    if (ok2) {
                        TD5_LOG_W(LOG_TAG, "trackgen: fork %u F=%d moved to F=%d: a structure (spans %d..%d) in its "
                                  "approach", i, F, F2, st_at, st_last);
                        F = F2; R = R2;
                    } else {
                        TD5_LOG_W(LOG_TAG, "trackgen: fork %u at F=%d skipped: a structure (span %d) inside its window "
                                  "(move to F=%d: shift %d, curve %.4f vs %.4f, lanes %d..%d)", i, F, st_at, F2, F2 - F,
                                  (R2 + 24 < ring) ? tg_fork_region_max_curve(nl, F2, L, ring) : -1.0,
                                  tg_fork_region_max_curve(nl, F, L, ring),
                                  (F2 - TD5_TG_BRANCH_WIDEN - 2 >= 0 && F2 - TD5_TG_BRANCH_WIDEN - 2 < nl->count) ? nl->v[F2 - TD5_TG_BRANCH_WIDEN - 2].lanes : -1,
                                  (R2 + 2 < nl->count) ? nl->v[R2 + 2].lanes : -1);
                        pos = R_plan + fork_gap;
                        continue;
                    }
                }
            }
            /* [round F FD feature 4] a ROUNDABOUT is mirrored across its entry line, so the main road must have been
             * bowed by the walk (tg_roundabout_window) and come back onto that line: the middle node well off the line
             * F -> R, and the line along the entry heading. Otherwise (the walk did not bow it) the fork is skipped:
             * a mirror of an unbowed road is a corridor at an angle to the road, which traps cars at the mouth. */
            if (kind == TG_FORK_ROUNDABOUT && F >= 1 && R < nl->count) {
                const TG_Node *n0 = &nl->v[F], *n1 = &nl->v[R], *nm = &nl->v[F + 1 + L / 2], *np = &nl->v[F - 1];
                const double lx = n1->x - n0->x, lz = n1->z - n0->z, ll = hypot(lx, lz);
                const double ex = n0->x - np->x, ez = n0->z - np->z, el = hypot(ex, ez);
                const double dmid = (ll > 1.0) ? fabs(((nm->x - n0->x) * lz - (nm->z - n0->z) * lx) / ll) : 0.0;
                const double cosang = (ll > 1.0 && el > 1.0) ? (lx * ex + lz * ez) / (ll * el) : 0.0;
                if (dmid < 4000.0 || cosang < 0.985) {
                    TD5_LOG_W(LOG_TAG, "trackgen: fork %u ROUNDABOUT at F=%d skipped: the road is not bowed round it "
                              "(middle %.0f off the entry line, line at %.1f deg to the entry heading)", i, F, dmid,
                              acos(cosang > 1.0 ? 1.0 : (cosang < -1.0 ? -1.0 : cosang)) * 180.0 / TD5_TG_PI);
                    pos = R_plan + fork_gap;
                    continue;
                }
            }
            /* [R6 item 10] Verify the walk-time straightening (tg_span_in_fork_run
             * clamp) actually gentled this fork's span range: a fork left on a
             * sharp bend folds its shifted/bowed carriageways and lifts a car
             * (the "span 570" report). Should read <= TD5_TG_FORK_MAX_TURN. */
            TD5_LOG_I(LOG_TAG, "trackgen: fork %u %s F=%d L=%d R=%d split "
                      "%d->%d+%d region maxcurve=%.4f (cap %.3f) long=%d "
                      "sep=%.2f bow=%.2f", i, tg_fork_kind_name(kind), F, L, R,
                      lanes, main_half, br_lanes,
                      tg_fork_region_max_curve(nl, F, L, ring),
                      TD5_TG_FORK_MAX_TURN, tg_branch_is_long(L), ksep,
                      tg_branch_bow(L, nl->v[F].width));
            s_forks[s_fork_count].F = F;
            s_forks[s_fork_count].len = L;
            s_forks[s_fork_count].cbase = off + 1;  /* pad@off, corridor off+1.. */
            s_forks[s_fork_count].R = R;
            /* [FORK KINDS] shape comes from the plan (ordinal + seed), so it
             * is stable across a regen and varied across the track. */
            s_forks[s_fork_count].sep = ksep;
            s_forks[s_fork_count].lanes = lanes;
            s_forks[s_fork_count].kind = kind;
            s_forks[s_fork_count].main_lanes = main_half;
            s_forks[s_fork_count].br_lanes = br_lanes;
            s_forks[s_fork_count].fm = (double)main_half / (double)lanes;
            s_forks[s_fork_count].fb = (double)br_lanes / (double)lanes;
            s_forks[s_fork_count].side = -1;          /* [TOPOLOGY-FIRST] right unless a bypass goes left */
            s_forks[s_fork_count].clen = L;
            if (kind == TG_FORK_ROUNDABOUT && L < TD5_TG_BYPASS_MAXK) {
                /* [round F FD feature 4] the corridor is the MIRROR of the main half across the entry line (node F ->
                 * node R, both on it). A mirrored point is NOT on the main node's normal once the ring turns across
                 * the line, so the corridor gets its own frame per row (tg_ra_frame: centre + tangent), which every
                 * corridor consumer reads through tg_fork_corr_node / tg_fork_corr_centre. s_bypass_lat keeps the
                 * signed distance main node -> corridor centre, as the envelope for scenery clearance. */
                const TG_Node *n0 = &nl->v[F], *n1 = &nl->v[R];
                const double lx = n1->x - n0->x, lz = n1->z - n0->z, ll = hypot(lx, lz);
                const double ux = (ll > 1.0) ? -lz / ll : 0.0, uz = (ll > 1.0) ? lx / ll : 0.0;   /* right normal */
                const TG_Node *nm = &nl->v[F + 1 + L / 2];
                const double dmid = (nm->x - n0->x) * ux + (nm->z - n0->z) * uz;
                const int sd = (dmid > 0.0) ? 1 : -1;     /* main bows right -> corridor left (+1) */
                const double fm = s_forks[s_fork_count].fm;
                int k;
                s_forks[s_fork_count].side = sd;
                for (k = 0; k <= L; k++) {
                    const TG_Node *n = &nl->v[F + 1 + k];
                    const double ms = -(double)sd * n->width * (1.0 - fm) * 0.5;       /* tg_fork_main_shift */
                    const double mx = n->x + n->tz * ms, mz = n->z - n->tx * ms;       /* main half centre */
                    const double d = (mx - n0->x) * ux + (mz - n0->z) * uz;
                    double qx = mx - 2.0 * d * ux, qz = mz - 2.0 * d * uz;
                    const double td = n->tx * ux + n->tz * uz;
                    /* DEV TD5RE_TG_RA_SEAM (default 0 = the pure mirror): ease the first / last rows from the plain split
                     * into the mirror over N rows. Off: on a 25 m ring the eased rows pinned cars at both corridor ends
                     * (seed 99991, timer row); the tip is closed by the flush fill in tg_ra_island_span instead. */
                    const int ke = (k < L - k) ? k : L - k;
                    const int seam = td5_env_int("TD5RE_TG_RA_SEAM", 0, 0, 8);   /* 0: the pure mirror (default) */
                    const double a = (ke >= seam) ? 0.0 : 1.0 - (double)ke / (double)seam;
                    const double ex = n->x - n->tz * ms, ez = n->z + n->tx * ms;
                    double ttx = n->tx - 2.0 * td * ux, ttz = n->tz - 2.0 * td * uz;
                    ttx = ttx * (1.0 - a) + n->tx * a; ttz = ttz * (1.0 - a) + n->tz * a;
                    s_ra_frame[s_fork_count].cx[k] = qx * (1.0 - a) + ex * a;
                    s_ra_frame[s_fork_count].cz[k] = qz * (1.0 - a) + ez * a;
                    s_ra_frame[s_fork_count].tx[k] = ttx;
                    s_ra_frame[s_fork_count].tz[k] = ttz;
                    s_ra_frame[s_fork_count].dy[k] = 0.0;
                    qx = s_ra_frame[s_fork_count].cx[k]; qz = s_ra_frame[s_fork_count].cz[k];
                    s_bypass_lat[s_fork_count][k] = (double)sd * hypot(qx - n->x, qz - n->z);
                }
                /* the rows' tangents follow the centre line actually laid (a central difference): a blended tangent
                 * against blended centres twisted the first and last rows across the path on a small ring, and the
                 * twisted quads pinned cars at both ends of the corridor (seed 99991, 25 m). The end rows keep the
                 * main node's tangent so they meet the fork / rejoin span's row exactly. */
                for (k = 1; k < L && td5_env_int("TD5RE_TG_RA_SEAM", 0, 0, 8) > 0; k++) {
                    const double dx = s_ra_frame[s_fork_count].cx[k + 1] - s_ra_frame[s_fork_count].cx[k - 1];
                    const double dz = s_ra_frame[s_fork_count].cz[k + 1] - s_ra_frame[s_fork_count].cz[k - 1];
                    const double dl = hypot(dx, dz);
                    if (dl > 1.0) { s_ra_frame[s_fork_count].tx[k] = dx / dl; s_ra_frame[s_fork_count].tz[k] = dz / dl; }
                }
                if (td5_env_int("TD5RE_TG_RA_SEAM", 0, 0, 8) > 0) {
                    s_ra_frame[s_fork_count].tx[0] = nl->v[F + 1].tx; s_ra_frame[s_fork_count].tz[0] = nl->v[F + 1].tz;
                    s_ra_frame[s_fork_count].tx[L] = nl->v[F + 1 + L].tx; s_ra_frame[s_fork_count].tz[L] = nl->v[F + 1 + L].tz;
                }
                s_ra_frame[s_fork_count].n = L + 1;
                s_ra_frame[s_fork_count].arm_len[0] = s_ra_frame[s_fork_count].arm_len[1] =
                    s_ra_frame[s_fork_count].arm_len[2] = 0.0;
                TD5_LOG_I(LOG_TAG, "trackgen: [ROUNDABOUT] F=%d L=%d R=%d corridor %s, %.0f apart at the middle",
                          F, L, R, sd > 0 ? "LEFT" : "right", fabs(s_bypass_lat[s_fork_count][L / 2]));
            }
            off += 1 + s_forks[s_fork_count].clen;
            s_fork_count++;
            pos = R_plan + fork_gap;              /* [R20] gap before the next fork (planned, see item C) */
        }
        tg_shortcut_place(nl, ring);              /* [round F FD feature 3] */
        tg_div_plan(nl, ring);                    /* [round F FD feature 5] after the forks: stretches keep out of them */
    }
    s_fork_placed = 1;
}

/* Corridor length after the taper floor. Only the shapes that BOW need the
 * TD5_TG_BRANCH_MIN_LEN floor (it is what lets the bow taper within the
 * lateral-rate limit); an island barely bows (sep 0.16 over a handful of
 * spans keeps the derived bow to a few hundred units), so it keeps its length. */
static int tg_fork_len_floored(int kind, int L)
{
    const int min_len = tg_branch_min_len();
    if (kind == TG_FORK_ISLAND) return (L < 3) ? 3 : L;
    if (kind == TG_FORK_ROUNDABOUT) return L;   /* [round F FD feature 4] its length is the bow's */
    return L < min_len ? min_len : L;
}

/* How the lanes split at a fork of `kind` on a road of `lanes` lanes. Every
 * shipped fork obeys lanes(F) = lanes(F+1) + lanes(B0); these do too. */
void tg_fork_split_lanes(int kind, int lanes, int *main_lanes, int *br_lanes)
{
    int m, bl;
    switch (kind) {
    case TG_FORK_SLIP:   bl = (lanes >= 5) ? 2 : 1; m = lanes - bl; break;
    case TG_FORK_MAJOR:  m  = (lanes >= 4) ? 2 : 1; bl = lanes - m; break;
    case TG_FORK_SHORTCUT: bl = td5_env_int("TD5RE_TG_SHORTCUT_LANES", 1, 1, 3); m = lanes - bl; break;   /* [round F FD] */
    default:             m  = lanes / 2;            bl = lanes - m; break;
    }
    if (m < 1)  { m = 1;  bl = lanes - 1; }
    if (bl < 1) { bl = 1; m  = lanes - 1; }
    if (main_lanes) *main_lanes = m;
    if (br_lanes)   *br_lanes   = bl;
}

int tg_branch_len_for(int index)
{
    int kind, L;
    tg_fork_plan(index, &kind, &L, NULL);
    return L;
}
int tg_branch_count_max(void) { return tg_fork_count_planned(); }

/* Is `len` a LONG corridor (i.e. one entitled to the raised bow ceiling)? */
int tg_branch_is_long(int len)
{
    return tg_r8_longbranch_enabled() && len >= TD5_TG_R8_LONG_MIN;
}

/* [R20 FORK VARIETY] Fork PLACEMENT positions -- the SINGLE SOURCE OF TRUTH.
 * Three call sites decide where forks sit and they MUST agree, or the walk
 * protects one set of spans while the placement loop commits to another. That
 * disagreement was the measured regression: seed-derived positions in the loop
 * only, while the walk's stateless gates (tg_span_in_fork_run, keeping lane
 * changes out of fork windows; tg_fork_window_ahead, widening the road before a
 * fork) still predicted the OLD constants -- so every moved fork landed exactly
 * where the walk had left a lane change and the uniformity guard rightly
 * rejected it. Deriving all three from these two helpers makes the walk protect
 * and widen the SAME spans the loop uses, exactly as the old hardcoded 120/150
 * did by construction. Knob OFF pins the old constants (byte-identical to
 * today). Deterministic in the plan seed (set by tg_srand before the walk); the
 * bounds keep the first fork past the grid + the F-WIDEN-2 approach window and
 * the gap above that window, so no guard is weakened. */
/* [R20 PLACE] DEFAULT ON as of the A/B below. Fork positions are consumed in
 * THREE places that must agree -- the placement loop in td5_trackgen.c,
 * tg_span_in_fork_run (the walk keeps lane changes OUT of fork windows) and
 * tg_fork_window_ahead (the walk widens the road ahead of a fork). All three
 * used to hardcode grid+120 / R+150, so they agreed by construction. A first
 * attempt moved ONLY the placement loop and measured a clear regression --
 * 4 forks / 3 skipped / 1907 spans versus 6 / 1 / 2209 -- with every reject
 * logging "lane count changes inside its window", because the walk was still
 * protecting and widening the OLD spans. No guard was weakened to fix it: the
 * guard was right, the inputs disagreed. All three now call these helpers.
 * MEASURED with real assets, all else equal:
 *   seed 771144 OFF: 6 forks, 1 skipped, 2209 spans, first F=144
 *   seed 771144 ON : 6 forks, 1 skipped, 2209 spans, first F=149
 *   seed 5150   ON : 6 forks, 1 skipped, 2209 spans, first F=224
 * Count, skips and span total match the OFF path; positions now vary per seed
 * INCLUDING the first fork, which was pinned at 144 on every track before.
 * TD5RE_R20_FORK_PLACE=0 restores the old constants. */
int tg_fork_first_off(void)
{
    if (!td5_env_flag_on("TD5RE_R20_FORK_PLACE")) return 120;   /* =0 -> old */
    return 120 + (int)(((s_fork_plan_seed * 2654435761u) >> 13) % 96u);   /* 120..215 */
}
int tg_fork_gap(void)
{
    if (!td5_env_flag_on("TD5RE_R20_FORK_PLACE")) return 150;   /* =0 -> old */
    return 130 + (int)(((s_fork_plan_seed * 2246822519u + 3266489917u) >> 13) % 61u); /* 130..190 */
}

/* [R6 item 10] Is span si inside a fork's span range (widened approach through
 * rejoin)? Stateless, derived only from si and the deterministic fork placement
 * constants -- the SAME positions the placement loop in tg_emit_strip commits to
 * (pos = grid+120, then R+150; L = max(k_len, min_len)). Used by the centreline
 * walk (via the forward declaration up top) to gentle the curvature there,
 * BEFORE s_forks exists. If the placement loop later drops the last fork (ring-
 * fit / lane check), the extra straightened span range simply carries no fork --
 * gentle road, no harm. Mirrors the bridge-run gate exactly. */
int tg_span_in_fork_run(int si)
{
    int pos, gap, i;
    if (!tg_branches_enabled()) return 0;
    pos = TD5_TG_GRID_SPAN + tg_fork_first_off();   /* [R20] shared with the loop */
    gap = tg_fork_gap();
    for (i = 0; i < tg_branch_count_max(); i++) {
        int kind, kl;
        tg_fork_plan(i, &kind, &kl, NULL);
        {
        int L = tg_fork_len_floored(kind, kl);
        int F = pos;
        int R;
        R = F + 1 + L;
        /* +/-2 spans of margin past the widened approach and the rejoin so the
         * road eases INTO and OUT of the fork gently rather than meeting a sharp
         * bend right where the carriageways start to split / merge. */
        if (si >= F - TD5_TG_BRANCH_WIDEN - 2 && si <= R + 2) return 1;
        pos = R + gap;
        }
    }
    return 0;
}

static double tg_branch_gain_f(int k, int len, int base_lanes);
static int tg_branch_lane_gain(int k, int len, int base_lanes);

/* [FORK KINDS] Lanes a fork of `kind` needs on the road at F to read as its
 * kind: a slip road or a major branch needs 5 (so the narrow side is 2 and the
 * wide side 3+), everything else 4 (2+2). */
int tg_fork_kind_min_lanes(int kind)
{
    return (kind == TG_FORK_SLIP || kind == TG_FORK_MAJOR) ? 5 : 4;
}

/* Does a fork window (widened approach through rejoin) START within `within`
 * spans after span si? Returns the planned kind, or -1. Stateless like
 * tg_span_in_fork_run, so the centreline walk can widen the road ahead of a
 * fork instead of arriving at it with too few lanes to split. */
int tg_fork_window_ahead(int si, int within)
{
    int pos, gap, i;
    if (!tg_branches_enabled()) return -1;
    pos = TD5_TG_GRID_SPAN + tg_fork_first_off();   /* [R20] shared with the loop */
    gap = tg_fork_gap();
    for (i = 0; i < tg_branch_count_max(); i++) {
        int kind, kl;
        tg_fork_plan(i, &kind, &kl, NULL);
        {
        const int L = tg_fork_len_floored(kind, kl);
        int F = pos;
        int R, w0;
        R  = F + 1 + L;
        w0 = F - TD5_TG_BRANCH_WIDEN - 2;
        if (si <= w0 && w0 - si <= within) return kind;
        pos = R + gap;
        }
    }
    return -1;
}

/* [FORK KINDS] Fork-aware carriageway geometry. The symmetric case (fm = fb =
 * 0.5) reproduces the pre-kinds numbers exactly: main at +w/4 with half the
 * width, branch at -w/4 minus the bow. An asymmetric split keeps both
 * carriageways INSIDE the road's own footprint at the mouth (main centre at
 * +w(1-fm)/2, branch centre at -w(1-fb)/2, so main's left edge and branch's
 * right edge are the road's edges) and the bow carries the branch out from
 * there. Lane GAIN is a WIDE-only trait: an avenue or island must keep its
 * fixed half (the median is slim), and a slip road or a major branch is
 * defined by its lane split, so widening it would undo the shape. */
static double tg_fork_fm(int fi) { return (fi >= 0 && fi < s_fork_count) ? s_forks[fi].fm : 0.5; }
static double tg_fork_fb(int fi) { return (fi >= 0 && fi < s_fork_count) ? s_forks[fi].fb : 0.5; }
static int    tg_fork_gains(int fi)
{
    return fi >= 0 && fi < s_fork_count && s_forks[fi].kind == TG_FORK_WIDE
        && s_forks[fi].sep > TD5_TG_AVENUE_SEP_MAX;
}
double tg_fork_main_shift(int fi, double w)
{
    return -(double)tg_fork_side(fi) * w * (1.0 - tg_fork_fm(fi)) * 0.5;
}
double tg_fork_main_wscale(int fi)           { return tg_fork_fm(fi); }
double tg_fork_main_wscale_w(int fi, double w)
{
    (void)w;
    return tg_fork_fm(fi);
}
int    s_fork_placed;
double s_bypass_lat[TD5_TG_BRANCH_MAX][TD5_TG_BYPASS_MAXK];

int tg_fork_side(int fi)
{
    return (fi >= 0 && fi < s_fork_count && s_forks[fi].side > 0) ? 1 : -1;
}

int tg_fork_side_at(int si)
{
    int f;
    for (f = 0; f < s_fork_count; f++) {
        if (si >= s_forks[f].F - TD5_TG_BRANCH_WIDEN - 2 && si <= s_forks[f].R + 2)
            return s_forks[f].side > 0 ? 1 : -1;
    }
    return -1;
}

/* Flip the winding of every quad in a list (vertices 1 and 3 swapped) -- the
 * corridor emitters are written for a corridor on the RIGHT; a LEFT corridor
 * mirrors every lateral, which mirrors every winding. */
void tg_quads_mirror(double *px, double *py, double *pz, double *uu, double *vv, int n)
{
    int q;
    for (q = 0; q + 3 < n; q += 4) {
        double t;
        t = px[q+1]; px[q+1] = px[q+3]; px[q+3] = t;
        t = py[q+1]; py[q+1] = py[q+3]; py[q+3] = t;
        t = pz[q+1]; pz[q+1] = pz[q+3]; pz[q+3] = t;
        t = uu[q+1]; uu[q+1] = uu[q+3]; uu[q+3] = t;
        t = vv[q+1]; vv[q+1] = vv[q+3]; vv[q+3] = t;
    }
}

int tg_fork_is_bypass(int fi)
{
    /* [round F FD feature 3] a SHORTCUT rides the same planned-lateral geometry */
    return fi >= 0 && fi < s_fork_count && (s_forks[fi].kind == TG_FORK_BYPASS || s_forks[fi].kind == TG_FORK_SHORTCUT ||
                                            s_forks[fi].kind == TG_FORK_ROUNDABOUT || s_forks[fi].kind == TG_FORK_DIVIDED);
}

double tg_fork_br_shift(int fi, int k, double w)
{
    const int    len = (fi >= 0 && fi < s_fork_count) ? s_forks[fi].len : 1;
    /* [TOPOLOGY-FIRST] a BYPASS corridor is a planned lateral (world units,
     * right of travel negative), not a bow off the road width. */
    if (tg_fork_is_bypass(fi)) {
        if (k < 0) k = 0;
        if (k > len) k = len;
        if (k >= TD5_TG_BYPASS_MAXK) k = TD5_TG_BYPASS_MAXK - 1;
        (void)w;
        return s_bypass_lat[fi][k];
    }
    const double sep = (fi >= 0 && fi < s_fork_count) ? s_forks[fi].sep : 1.0;
    const double f   = (len > 0) ? (double)k / (double)len : 0.0;
    const double bow = sin(f * TD5_TG_PI);
    return (double)tg_fork_side(fi)
         * (w * (1.0 - tg_fork_fb(fi)) * 0.5 + w * tg_branch_bow(len, w) * sep * bow);
}
/* [round F FD feature 4] A ROUNDABOUT corridor row has its own frame (s_ra_frame); every other corridor row is its
 * main node plus tg_fork_br_shift on that node's normal. tg_fork_corr_node returns the node to build row k from
 * (main, or a copy moved onto the corridor frame in `tmp`) and the shift to apply to it (0 for a framed row). */
TG_RaFrame s_ra_frame[TD5_TG_BRANCH_MAX];
static int tg_fork_framed(int fi, int k)
{
    return fi >= 0 && fi < s_fork_count && (s_forks[fi].kind == TG_FORK_ROUNDABOUT || s_forks[fi].kind == TG_FORK_DIVIDED ||
                                            s_forks[fi].kind == TG_FORK_SHORTCUT) &&
           k >= 0 && k < s_ra_frame[fi].n;
}
const TG_Node *tg_fork_corr_node(int fi, int k, const TG_Node *main, TG_Node *tmp, double *shift)
{
    if (tg_fork_framed(fi, k)) {
        const double m = hypot(s_ra_frame[fi].tx[k], s_ra_frame[fi].tz[k]);
        *tmp = *main;
        tmp->x = s_ra_frame[fi].cx[k]; tmp->z = s_ra_frame[fi].cz[k];
        tmp->tx = (m > 1e-9) ? s_ra_frame[fi].tx[k] / m : main->tx;
        tmp->tz = (m > 1e-9) ? s_ra_frame[fi].tz[k] / m : main->tz;
        tmp->y += s_ra_frame[fi].dy[k];   /* [round F FD feature 5] split level */
        if (shift) *shift = 0.0;
        return tmp;
    }
    if (shift) *shift = tg_fork_br_shift(fi, k, main->width);
    return main;
}
void tg_fork_corr_centre(int fi, int k, const TG_Node *main, double *x, double *z)
{
    TG_Node t;
    double sh = 0.0;
    const TG_Node *n = tg_fork_corr_node(fi, k, main, &t, &sh);
    *x = n->x + n->tz * sh; *z = n->z - n->tx * sh;
}
int tg_fork_clen(int fi)
{
    if (fi < 0 || fi >= s_fork_count) return 0;
    return s_forks[fi].clen > 0 ? s_forks[fi].clen : s_forks[fi].len;
}

int tg_fork_row_node(int fi, int k)
{
    if (fi < 0 || fi >= s_fork_count) return 0;
    return s_forks[fi].F + 1 + k;
}

double tg_fork_br_wscale(int fi, int k)
{
    const double base = tg_fork_fb(fi);
    if (!tg_fork_gains(fi)) return base;
    return base + 0.25 * tg_branch_gain_f(k, s_forks[fi].len, s_forks[fi].br_lanes);
}
int tg_fork_br_lanes_at(int fi, int k)
{
    const int base = (fi >= 0 && fi < s_fork_count) ? s_forks[fi].br_lanes : 0;
    if (!tg_fork_gains(fi)) return base;
    return base + tg_branch_lane_gain(k, s_forks[fi].len, base);
}

/* Bow amplitude (x width) usable over a corridor of `len` spans without the
 * branch centre moving sideways faster than TD5_TG_BRANCH_RATE * span_length
 * per span. d/dk of the half-sine peaks at amp*width*PI/len, so
 * amp <= RATE*span_len*len / (width*PI). Never above TD5_TG_BRANCH_BOW: a long
 * fork should look like the authored one, not sail off across the map. */
double tg_branch_bow(int len, double width)
{
    /* [R8 SHAPE G5] A LONG corridor gets a raised ceiling so it can actually
     * go somewhere; everything else keeps the shipped 1.20. The RATE-derived
     * bound below is unchanged and still applies first, so a long fork that is
     * somehow not long enough to taper still gets only what it can taper to. */
    double cap = tg_branch_is_long(len) ? TD5_TG_R8_BOW_LONG
                                        : TD5_TG_BRANCH_BOW;
    double amp;
    if (len <= 0 || width < 1.0) return 0.0;
    /* [R8 SHAPE G5] HARD int16 clamp, and it is not theoretical. A corridor span
     * carries a PER-SPAN origin, and tg_append_row writes each point's offset
     * from it as an int16 with a silent `& 0xFFFF`. The outermost point of the
     * branch sits at width*(0.25 + bow) + half the branch's own (up to full)
     * width from the centreline. At the 6000-unit road of seed 99991 a bow of
     * 3.0 lands at 24000, well inside; at seed 777's 9000-unit road the same
     * 3.0 lands at 33750 -- PAST 32767, where the offset wraps sign and the
     * corridor's geometry inverts. So express the ceiling in WORLD UNITS and
     * derive the multiple from the actual road width, keeping headroom for the
     * far row's origin delta (one span step) and rounding. */
    {
        const double unit_cap = TD5_TG_R8_LAT_MAX / width - 0.75;
        if (unit_cap < cap) cap = unit_cap;
        if (cap < 0.0) cap = 0.0;
    }
    amp = TD5_TG_BRANCH_RATE * (double)TD5_TG_SPAN_LENGTH * (double)len
        / (width * TD5_TG_PI);
    return (amp > cap) ? cap : amp;
}

double tg_fork_sep_for(int fork_index)
{
    static const double k_sep[] = { 0.20, 0.60, 1.00, 0.30 };
    const int n = (int)(sizeof(k_sep) / sizeof(k_sep[0]));
    double s;
    /* Default ON: the user asked for various separation sizes. =0 pins the old
     * uniform widest (sep 1.0) for an A/B against the pre-item-10 behaviour. */
    if (!td5_env_flag_on("TD5RE_AUTOTRACK_BRANCH_VARY_SEP")) return 1.0;
    if (fork_index < 0) fork_index = 0;
    s = k_sep[(unsigned)fork_index % (unsigned)n];
    if (s < TD5_TG_BRANCH_SEP_MIN) s = TD5_TG_BRANCH_SEP_MIN;
    return s;
}

/* True where fork `fork_index` is tight enough to read as a divided avenue
 * (item 9: "a distinction of different dividers ... if it is a branch
 * representing an avenue"). Above the threshold the carriageways diverge into
 * two separate roads and a central island would just float in open ground. */
int tg_fork_is_avenue(int fork_index)
{
    if (fork_index >= 0 && fork_index < s_fork_count)
        return s_forks[fork_index].sep <= TD5_TG_AVENUE_SEP_MAX;
    return tg_fork_sep_for(fork_index) <= TD5_TG_AVENUE_SEP_MAX;
}

/* [R16 MEDIAN] "should be longer by default ... a handful of spans should
 * either extend or not exist." A raised median only reads as a divided avenue
 * over a decent length; on a short fork it is a stub -- exactly the "really
 * small median" the report picked (seed 20260907 fork 0 was ISLAND len 6). So
 * a fork shorter than TD5_TG_MEDIAN_MIN_FORK_LEN carries no median island (and
 * no end caps) at all. Length is a per-fork constant, so the placement mirror
 * (tg_median_at_raw) and the emitter get the same answer on every span of the
 * fork and cannot drift. TD5RE_MEDIAN_MIN_RUN=0 restores the old short-fork
 * medians for a single-variable A/B. */
int tg_median_fork_long_enough(int fork_index)
{
    if (!td5_env_flag_on("TD5RE_MEDIAN_MIN_RUN")) return 1;   /* =0 for A/B */
    if (fork_index >= 0 && fork_index < s_fork_count)
        return s_forks[fork_index].len >= TD5_TG_MEDIAN_MIN_FORK_LEN;
    return 1;
}

/* Lateral centre of the BRANCH (right) half carriageway at corridor step k with
 * separation scale `sep`: the right-half centre (-width/4) plus an outward bow
 * that is 0 at both ends (so it lines back up with the road halves at the fork
 * and the rejoin) and peaks in the middle, scaled by `sep`.
 *
 * SEMANTIC CHANGE 2026-08-26: the bow amplitude is length-derived
 * (tg_branch_bow) rather than the flat TD5_TG_BRANCH_BOW. 2026-08-28 (item 10):
 * split out the sep-scaled form; tg_branch_shift is now the sep=1.0 (widest)
 * case, which is what the tunnel-bore enclosure wants (it must cover the WIDEST
 * a corridor could be). Sign convention is unchanged (negative = right of
 * travel), so every reader keeps working. */
double tg_branch_shift_s(int k, int len, double width, double sep)
{
    double f   = (len > 0) ? (double)k / (double)len : 0.0;   /* 0 .. 1 */
    double bow = sin(f * TD5_TG_PI);                          /* 0 -> 1 -> 0 */
    return -width * 0.25 - width * tg_branch_bow(len, width) * sep * bow;
}

double tg_branch_shift(int k, int len, double width)
{
    return tg_branch_shift_s(k, len, width, 1.0);
}

/* ---- branch lane GAIN (feedback: "branches should be able to spawn and
 * widen their lanes") ----
 * The old corridor was a fixed half carriageway for its whole length: br_lanes
 * lanes at wscale 0.5, start to finish. A real alternate route opens out once
 * it is clear of the split.
 *
 * So the corridor now RAMPS: it must be exactly the half carriageway at k=0
 * and at k=len-1 (those two spans are where it lines up with the fork span and
 * the type-11 rejoin, both of which are full width and unchanged), and in
 * between it gains up to TD5RE_AUTOTRACK_BRANCH_GAIN extra lanes on a half sine
 * -- same shape as the bow, so the widening and the divergence peak together.
 *
 * Per-span lane counts are legal on these spans because appended corridor spans
 * own their vertex rows (see the BRANCHES design note); no shared row changes
 * point count. Default ON, TD5RE_AUTOTRACK_BRANCH_WIDEN=0 to pin the old fixed
 * half width. */
static int tg_branch_widen_enabled(void)
{
    return td5_env_flag_on("TD5RE_AUTOTRACK_BRANCH_WIDEN");
}

/* Extra lanes at corridor step k as a CONTINUOUS quantity, 0 at both ends.
 *
 * Split out from tg_branch_lane_gain (2026-08-27) because the two consumers
 * want different things and conflating them is what produced the reported
 * "sudden changes of lane widths on right track branches". The strip row needs
 * an INTEGER point count -- a row has a whole number of points -- but the road
 * WIDTH has no such constraint, and taking the width from the rounded lane
 * count quantised it to 0.5 / 0.75 / 1.0 of the road: three discrete widths
 * with a hard step at whichever span the rounding tipped over. */
static double tg_branch_gain_f(int k, int len, int base_lanes)
{
    int gain_max;
    double f;
    if (!tg_branch_widen_enabled() || len < 4) return 0.0;
    if (k <= 0 || k >= len - 1) return 0.0;
    gain_max = td5_env_int("TD5RE_AUTOTRACK_BRANCH_GAIN", 2, 0, 4);
    /* Keep the widened corridor inside the lane range the rail LUTs, edge masks
     * and suspension paths are exercised in (see td5_trackgen_apply_config's
     * 2..4 clamp): never take the branch past 4 lanes. */
    if (base_lanes + gain_max > 8) gain_max = 8 - base_lanes;   /* [LANES] was 4 */
    if (gain_max <= 0) return 0.0;
    /* Half sine over the INTERIOR of the corridor, so the widening grows in and
     * out over several spans instead of stepping at k=1. */
    f = (double)(k - 1) / (double)(len - 3 > 0 ? len - 3 : 1);
    return sin(f * TD5_TG_PI) * (double)gain_max;
}

/* Extra lanes at corridor step k (0 at both ends), rounded to a whole lane.
 * SUBDIVISION ONLY: this is the row's point count, not its width. */
static int tg_branch_lane_gain(int k, int len, int base_lanes)
{
    const double gf = tg_branch_gain_f(k, len, base_lanes);
    int g = (int)(gf + 0.5);
    if (g < 0) g = 0;
    return g;
}

/* Width scale of the branch carriageway at step k: 0.5 (the half road) plus a
 * quarter road per gained lane -- CONTINUOUS, so the widening is a taper the
 * eye reads as a smooth opening-out rather than a step at a span boundary.
 *
 * SEMANTIC CHANGE 2026-08-27: this used to quantise through tg_branch_lane_gain
 * and return one of {0.50, 0.75, 1.00}; it now returns any value in [0.5, 1.0].
 * Signature and meaning ("multiply the road's full width by this to get the
 * branch carriageway's width at step k") are unchanged, and the new value is
 * never larger than the old one by more than half a lane, so a reader using it
 * for CLEARANCE is still conservative. A reader that assumed the three discrete
 * values would now disagree. */
static double tg_branch_wscale(int k, int len, int base_lanes)
{
    return 0.5 + 0.25 * tg_branch_gain_f(k, len, base_lanes);
}

/* Separation-aware forms (item 10). The branch row is centred on tg_branch_shift
 * and extends +/- half its width, so WIDENING grows the carriageway INWARD as
 * well as outward. On a WIDE split there is room -- the bow has carried the
 * branch far enough right that its inner edge still clears the main road. On a
 * tight AVENUE there is not: gaining a lane would push the inner edge back
 * across the slim median into the oncoming main carriageway. So an avenue keeps
 * the FIXED half carriageway (a constant 2+2 divided road, which is what an
 * avenue actually is); only diverging forks open out. Both the width and the
 * point count are gated the SAME way, so the strip rows and the road mesh stay
 * point-for-point identical however the fork is classified. */
double tg_branch_wscale_s(int k, int len, int base_lanes, double sep)
{
    if (sep <= TD5_TG_AVENUE_SEP_MAX) return 0.5;
    return tg_branch_wscale(k, len, base_lanes);
}

int tg_branch_lane_gain_s(int k, int len, int base_lanes, double sep)
{
    if (sep <= TD5_TG_AVENUE_SEP_MAX) return 0;
    return tg_branch_lane_gain(k, len, base_lanes);
}

/* Half the MAIN road's width at span si, taking the wider of the span's two
 * ends so a width ramp never reports less road than the span actually has. */
double tg_road_half_width(const TG_NodeList *nl, int si)
{
    double w;
    if (!nl || si < 0 || si >= nl->count) return 0.0;
    w = nl->v[si].width;
    if (si + 1 < nl->count && nl->v[si + 1].width > w) w = nl->v[si + 1].width;
    return w * 0.5;
}

/* Outermost ROAD SURFACE lateral at span si on `side`, as a POSITIVE distance
 * from the main centerline. Never less than the main road's own half width.
 *
 * [ROUND 1010 AVENUES] "drivable" was the right word while the only thing out
 * there was a fork corridor. A GEO divided avenue now lays the OPPOSITE
 * CARRIAGEWAY as scenery beside the race road, and every caller of this
 * function -- facade setbacks, tree placement, guardrails, bridge decks --
 * wants to clear tarmac whether or not a car can be driven on it. A building
 * standing in the oncoming carriageway is the same defect as one standing in
 * the branch. So the avenue's reach folds in here, and the name of the thing
 * being measured widens with it. */
double tg_carriageway_reach(const TG_NodeList *nl, int si, double side)
{
    double reach = tg_road_half_width(nl, si);
    int i;

    {   /* [round F FD feature 5] a divided stretch's oncoming carriageway is a carriageway too */
        const double dr = (nl && si >= 0 && si + 1 < nl->count) ? tg_div_reach(nl, si, side) : 0.0;
        if (dr > reach) reach = dr;
    }
    if (!tg_branches_enabled()) return reach;
    if (!nl || si < 0 || si + 1 >= nl->count) return reach;

    for (i = 0; i < s_fork_count; i++) {
        const int F = s_forks[i].F, L = s_forks[i].len;
        int k, e;
        /* One span of slack past each mouth: at the fork and the rejoin the
         * corridor is still lined up with the road, but a caller asking about
         * the mouth span itself must not see a narrower answer than its
         * neighbour or scenery pops in for one span. */
        if (si < F - 1 || si > F + L + 1) continue;
        if (side * (double)s_forks[i].side < 0.0) continue;   /* corridor is on the other side */
        k = si - F - 1;
        if (k < 0) k = 0;
        if (k > L) k = L;
        /* BOTH ends of the span: the bow and the widening grow across it, so
         * the near end alone under-reports. */
        for (e = 0; e <= 1; e++) {
            const int    kk = (k + e > L) ? L : k + e;
            const int    ni = (si + e < nl->count) ? si + e : si;
            const double w  = nl->v[ni].width;
            /* Branch centre is NEGATIVE (right of travel); its outer edge is a
             * further half carriageway-width right of that. Uses the fork's OWN
             * separation (item 10) so a tight avenue reports a nearer reach than
             * a wide split and scenery clears the branch at its ACTUAL width. */
            const double out = fabs(tg_fork_br_shift(i, kk, w))
                             + w * tg_fork_br_wscale(i, kk) * 0.5;
            if (out > reach) reach = out;
        }
    }
    return reach;
}

/* Is `lateral` on (or within `margin` of) any carriageway at span si? */
int tg_on_carriageway(const TG_NodeList *nl, int si, double lateral,
                             double margin)
{
    const double side = (lateral >= 0.0) ? 1.0 : -1.0;
    const double lat  = (lateral >= 0.0) ? lateral : -lateral;
    return lat <= tg_carriageway_reach(nl, si, side) + margin;
}

/* Push a setback measured from the MAIN ROAD EDGE out far enough that nothing
 * standing on it overlaps a carriageway. Returns `gap` unchanged where the road
 * edge is already the outermost tarmac (which is every span on the +ve lateral,
 * and every span off a fork). */
double tg_carriageway_clear_gap(const TG_NodeList *nl, int si,
                                       double side, double gap, double margin)
{
    const double need = tg_carriageway_reach(nl, si, side)
                      - tg_road_half_width(nl, si) + margin;
    return (gap < need) ? need : gap;
}

/* [R3 item 17] Geometry-safety validation pass. "Add additional checks to avoid
 * geometry of floor and walls getting in the way of the road."
 *
 * This is a read-only diagnostic run once the strip is built. It cannot MOVE
 * geometry (the meshes are already authored to clear the carriageway through
 * tg_carriageway_clear_gap / tg_side_blocked), so its job is to make the two
 * failure modes that DO put a floor on the road VISIBLE as a number in race.log
 * instead of a silent hole you can only find by driving into it:
 *
 *   1. ROAD SELF-OVERLAP. The centreline is an OPEN wandering walk
 *      (tg_build_centerline); when the section placer runs out of retries
 *      escaping a cul-de-sac it forces a straight and can leave the road passing
 *      back over an EARLIER stretch -- two road floors sharing the same ground.
 *      Flagged when two NON-neighbour spans' road surfaces actually overlap
 *      (centre distance < 0.8*(half_i+half_j)); a clean hairpin keeps its two
 *      sides a full road-width apart (the curvature-safety floor guarantees it)
 *      so it does NOT trip this.
 *   2. SUSPECT FORK REACH. The shared carriageway authority
 *      (tg_carriageway_reach) must never report a reach narrower than the plain
 *      road nor an implausibly wide one; either means a fork put drivable
 *      surface where scenery (or another carriageway) is placed. Uses the
 *      authority read-only -- no fork arithmetic is re-derived here.
 *
 * Scoped to the MAIN RING (s_ring_len): appended branch corridors legitimately
 * run beside the main road and would false-positive the overlap test. */
void tg_validate_geometry_safety(const TG_NodeList *nl, int nspans)
{
    int i, j, ring, overlaps = 0, bad_reach = 0, checked = 0;
    double span_len;

    if (!nl || nl->count < 3 || nspans < 3) return;
    ring = (s_ring_len > 0 && s_ring_len < nspans) ? s_ring_len : nspans;
    if (ring + 1 > nl->count) ring = nl->count - 1;
    if (ring < 3) return;

    /* Approx span spacing from the first step, to size the "legitimately near"
     * exclusion window: spans within a few of each other are ALWAYS close and
     * are not an overlap. */
    {
        const double dx = nl->v[1].x - nl->v[0].x;
        const double dz = nl->v[1].z - nl->v[0].z;
        span_len = sqrt(dx * dx + dz * dz);
        if (span_len < 1.0) span_len = 1.0;
    }

    for (i = 0; i < ring; i++) {
        const double hi = tg_road_half_width(nl, i);
        const double rr = tg_carriageway_reach(nl, i, -1.0);
        /* [R8 SHAPE G5] Ceiling the fork geometry can LEGITIMATELY produce,
         * derived rather than guessed. A branch centre sits a quarter road right
         * of the centreline plus at most the bow ceiling, and its own carriageway
         * extends up to half a road further. The old bound was a flat 6x the road
         * half width -- a number that sat above the then-current 1.20 bow ceiling
         * and below nothing in particular, so raising that ceiling for long forks
         * tripped it 116 times on seed 99991 with nothing actually wrong. Note
         * this makes the check STRICTER, not looser, when the long branch is off:
         * 14700 against the old 18001 at the shipped 6000-unit road width. */
        const double w = nl->v[i].width;
        const double bowmax = tg_r8_longbranch_enabled() ? TD5_TG_R8_BOW_LONG
                                                         : TD5_TG_BRANCH_BOW;
        double lim = hi + w * (0.25 + bowmax + 0.5) + 1.0;
        {   /* [TOPOLOGY-FIRST] a bypass may reach the int16 ceiling */
            int f;
            for (f = 0; f < s_fork_count; f++)
                if (tg_fork_is_bypass(f) && i >= s_forks[f].F - 1 && i <= s_forks[f].R + 1)
                    lim = TD5_TG_R8_LAT_MAX + w + 1.0;
        }
        if (rr < hi - 1.0 || rr > lim) {
            if (bad_reach < 8)
                TD5_LOG_W(LOG_TAG, "geometry-safety: span %d carriageway reach "
                          "%.0f vs road half %.0f (suspect fork geometry)",
                          i, rr, hi);
            bad_reach++;
        }
    }

    for (i = 0; i < ring; i++) {
        const double xi = nl->v[i].x, zi = nl->v[i].z;
        const double hi = tg_road_half_width(nl, i);
        /* Exclusion window: pairs this close along the path are neighbours and
         * are supposed to be near each other. Sized off the wider of the two
         * roads so a wide road's neighbours are never mistaken for an overlap. */
        for (j = i + 1; j < ring; j++) {
            const double hj = tg_road_half_width(nl, j);
            const int window = (int)((hi + hj) / span_len) + 6;
            double dx, dz, d2, lim;
            if (j - i <= window) continue;
            dx = nl->v[j].x - xi; dz = nl->v[j].z - zi;
            d2 = dx * dx + dz * dz;
            lim = (hi + hj) * 0.8;
            checked++;
            if (d2 < lim * lim) {
                if (overlaps < 8)
                    TD5_LOG_W(LOG_TAG, "geometry-safety: road self-overlap spans "
                              "%d<->%d (dist %.0f < %.0f)", i, j, sqrt(d2), lim);
                overlaps++;
            }
        }
    }

    if (overlaps || bad_reach)
        TD5_LOG_W(LOG_TAG, "geometry-safety: %d road-overlap pair(s), %d suspect "
                  "fork span(s) over %d main-ring spans (%d pairs tested)",
                  overlaps, bad_reach, ring, checked);
    else
        TD5_LOG_I(LOG_TAG, "geometry-safety: clean -- 0 road overlaps, 0 suspect "
                  "fork spans over %d main-ring spans (%d pairs tested)",
                  ring, checked);
}

/* ============ [R14 BRANCH item 2b] PAVEMENT OUTER FACE (the back edge) ======
 * "The sidewalk face OPPOSITE the road needs height -- it is visible from some
 * angles and currently reads as zero-thickness."
 *
 * Same defect class as R12 GEOM item 7 (the avenue median had no end cap), one
 * element over: a slab given a top and ONE side. Both pavement emitters
 * (tg_emit_branch_sidewalk below and tg_city_emit_sidewalk) lay the top and the
 * ROAD-facing kerb face, and nothing at all along the outer edge, so a 130-high
 * slab presents a zero-thickness line to any camera that sees its back -- which
 * is every camera at a fork mouth, a frontage gap, a park or a junction arm,
 * because there is no facade standing there to hide it. On a branch corridor
 * nothing EVER stands behind the pavement, so its back edge is open for the
 * whole fork.
 *
 * The face runs from the slab top down PAST road level to TD5_TG_GROUND_DROP,
 * the depth the ground skirt already sits at, so it buries into the terrain
 * instead of leaving a 70-unit slit between the kerb and the ground -- the same
 * mistake the R6 item-9 branch verge fix documents.
 *
 * WINDING, derived from the faces these emitters already write rather than
 * guessed (the R12 GEOM method): the convention is normal = (v1-v0) x (v2-v1).
 * Take a road-facing kerb face with the tangent along +X, where a point at
 * lateral t maps to z = -t: its order (inner-bottom, inner-top, far-top,
 * far-bottom) gives (0,K,0) x (L,0,0) = (0,0,-KL), i.e. -Z = +lateral, which is
 * toward the road on the RIGHT side. The outer face must point the other way,
 * so it takes the MIRRORED order -- outer-top, outer-bottom, far-outer-bottom,
 * far-outer-top -- giving (0,-K,0) x (L,0,0) = (0,0,+KL) = -lateral, outward.
 * Correct by construction, and by the SAME construction as the kerb face it
 * backs onto, so the two stay consistent if either is ever re-wound.
 *
 * Emitted on EVERY pavement span-side, not only the visibly-open ones: the face
 * occupies road level..kerb height at the slab's back edge and a facade wall
 * STARTS at kerb height standing on that edge, so there is no coplanar pair to
 * z-fight and a built frontage simply gains the plinth it was missing. One
 * extra quad per span-side, and no extra MESH -- TG_MAX_MESHES_PER_ENTRY is
 * untouched. TD5RE_R14_PAVE_FACE=0 restores the open back edge for an A/B. */
long s_r14_outer_faces;      /* outer faces emitted, both emitters */

int tg_r14_pave_face(void)
{
    return td5_env_flag_on("TD5RE_R14_PAVE_FACE");
}

/* ===================== BRANCH-CORRIDOR PAVEMENT (item 9a) =====================
 * The branch carriageway of a fork is APPENDED after the ring and never sees the
 * city hooks (tg_emit_fb_city runs on main-ring spans only), so a corridor was
 * bare road meeting open ground -- the "missing gaps between road and sidewalk
 * on branches" report. This lays a pavement along the branch's OUTER edge, on
 * the shipped sidewalk page, derived from the SAME shift/width the corridor road
 * mesh used (tg_branch_shift_s / tg_branch_wscale with the fork's own sep) so it
 * follows the bow and the taper instead of a fixed quarter-road assumption.
 *
 * Coordinate frame is identical to tg_append_row and tg_emit_gore: a point at
 * lateral t (POSITIVE = left of travel) off node n is
 * (n->x + n->tz*t, n->y, n->z - n->tx*t). The branch sits at NEGATIVE lateral;
 * its outer edge is the most-negative point, so the pavement runs further
 * negative still (t decreasing).
 *
 * `mb` is the base MAIN node the corridor step rides on; `acct_si` is the
 * APPENDED corridor span, passed only so the element inventory brackets the
 * pavement at the corridor spans (>= ring) -- that is what proves, without a
 * frame, that scenery now reaches the branch. */
/* [round F FD feature 3] A SHORTCUT is a dirt track across a field: no pavement and no paved verge on either side,
 * only the grass the gore and the underlays lay (td5_tg_bridge.c). The verge band (sidewalk page) along its outer
 * edge read as a paved strip down one side of the dirt (seed 99991 top view and driver's seat, orchestrator 2026-12-06).
 * TD5RE_TG_SHORTCUT_PAVED=1 = the pavement and verge as before (A/B). */
static int tg_shortcut_unpaved(int fi)
{
    return fi >= 0 && fi < s_fork_count && s_forks[fi].kind == TG_FORK_SHORTCUT
           && !td5_env_flag_off("TD5RE_TG_SHORTCUT_PAVED");
}

static int br_sidewalk(const TG_NodeList *nl, int mb, int k, int L,
                       int fi, const TG_Biome *b,
                       TG_Buf *blk, size_t *moff, int *nmesh,
                       int acct_si, double fs);

int tg_emit_branch_sidewalk(const TG_NodeList *nl, int mb, int k, int L,
                                    int fi, const TG_Biome *b,
                                    TG_Buf *blk, size_t *moff, int *nmesh,
                                    int acct_si)
{
    return br_sidewalk(nl, mb, k, L, fi, b, blk, moff, nmesh, acct_si, (double)tg_fork_side(fi));
}

/* [round H HE item 2] A roundabout corridor leaves its pavement / verge band OPEN across an arm's mouth, and with
 * nothing there a strip of sky showed between the corridor's kerb and the ground the skirt starts at (seed 2037,
 * F=1232, 2.1 m2 across the arm's mouth). Lay a strip of the ground page in the band's place (its width + 600), 12
 * units below the skirt, so the arm still opens onto ground. TD5RE_TG_RA_MOUTH_GROUND=0 = open (the bytes before). */
static int tg_ra_arm_mouth_ground(const TG_Node *a, const TG_Node *c, double e0, double e1, double fs, double w,
                                  int mb, TG_Buf *blk, size_t *moff, int *nmesh)
{
    const double gw = w + 600.0, gd = TD5_TG_GROUND_DROP + 12.0, u = gw / (double)TD5_TG_SPAN_LENGTH;
    double px[4], py[4], pz[4], uu[4], vv[4];
    int page, nq = 1, n = 0;
    if (w <= 0.0 || !td5_env_flag_on("TD5RE_TG_RA_MOUTH_GROUND")) return 1;
    page = k_biomes[tg_biome_for_span(mb)].ground_page;
    px[n]=a->x+a->tz*e0;         py[n]=a->y-gd; pz[n]=a->z-a->tx*e0;         uu[n]=0.0; vv[n]=0.0; n++;
    px[n]=a->x+a->tz*(e0+fs*gw); py[n]=a->y-gd; pz[n]=a->z-a->tx*(e0+fs*gw); uu[n]=u;   vv[n]=0.0; n++;
    px[n]=c->x+c->tz*(e1+fs*gw); py[n]=c->y-gd; pz[n]=c->z-c->tx*(e1+fs*gw); uu[n]=u;   vv[n]=1.0; n++;
    px[n]=c->x+c->tz*e1;         py[n]=c->y-gd; pz[n]=c->z-c->tx*e1;         uu[n]=0.0; vv[n]=1.0; n++;
    if (fs > 0.0) tg_quads_mirror(px, py, pz, uu, vv, n);
    moff[(*nmesh)++] = blk->len;
    return tg_write_quad_mesh(blk, px, py, pz, uu, vv, n, &page, &nq, 1);
}

static int br_sidewalk(const TG_NodeList *nl, int mb, int k, int L,
                       int fi, const TG_Biome *b,
                       TG_Buf *blk, size_t *moff, int *nmesh,
                       int acct_si, double fs)
{
    TG_Node fa_, fc_;   /* [round F FD feature 4] a roundabout corridor's own frame */
    double sh0 = 0.0, sh1 = 0.0;
    const TG_Node *a = tg_fork_corr_node(fi, k,     &nl->v[mb],     &fa_, &sh0);
    const TG_Node *c = tg_fork_corr_node(fi, k + 1, &nl->v[mb + 1], &fc_, &sh1);
    const double sw = (tg_ra_corr_arm_at(fi, k) ? 0.0 : tg_city_sidewalk_w(b));   /* an arm's mouth: open */
    const double kh = tg_city_kerb_h(b);
    const double h0  = a->width * tg_fork_br_wscale(fi, k)     * 0.5;
    const double h1  = c->width * tg_fork_br_wscale(fi, k + 1) * 0.5;
    /* fs: [TOPOLOGY-FIRST] -1 right / +1 left (the side of the fork; the inner edge of a block loop passes the opposite) */
    (void)L;
    const double e0  = sh0 + fs * h0;            /* outer edge, near */
    const double e1  = sh1 + fs * h1;            /* outer edge, far  */
    const double u_w = sw / (double)TD5_TG_SPAN_LENGTH;
    const double u_k = kh / (double)TD5_TG_SPAN_LENGTH;
    double px[12], py[12], pz[12], uu[12], vv[12];
    int seg_page = TD5_TG_PAGE_SIDEWALK, seg_nq;
    int n = 0;

    if (tg_ra_corr_arm_at(fi, k))   /* an arm's mouth: open, with ground under it (round H HE) */
        return tg_ra_arm_mouth_ground(a, c, e0, e1, fs, tg_city_sidewalk_w(b), mb, blk, moff, nmesh);
    if (sw <= 0.0) return 1;
    if (tg_shortcut_unpaved(fi)) return 1;   /* [round F FD feature 3] a dirt shortcut: grass both sides */

    /* Top slab: near-edge, near-outer, far-outer, far-edge -- the up-facing
     * winding tg_emit_gore uses (near-high-t, near-low-t, far-low-t, far-high-t;
     * the outer point is at LOWER t because the branch is at negative lateral). */
    px[n]=a->x+a->tz*e0;        py[n]=a->y+kh; pz[n]=a->z-a->tx*e0;        uu[n]=0.0;  vv[n]=0.0; n++;
    px[n]=a->x+a->tz*(e0+fs*sw);   py[n]=a->y+kh; pz[n]=a->z-a->tx*(e0+fs*sw);   uu[n]=u_w;  vv[n]=0.0; n++;
    px[n]=c->x+c->tz*(e1+fs*sw);   py[n]=c->y+kh; pz[n]=c->z-c->tx*(e1+fs*sw);   uu[n]=u_w;  vv[n]=1.0; n++;
    px[n]=c->x+c->tz*e1;        py[n]=c->y+kh; pz[n]=c->z-c->tx*e1;        uu[n]=0.0;  vv[n]=1.0; n++;

    /* Kerb face, facing the branch carriageway (toward +lateral): base on the
     * asphalt, top at the slab. */
    px[n]=a->x+a->tz*e0; py[n]=a->y;    pz[n]=a->z-a->tx*e0; uu[n]=0.0; vv[n]=0.0; n++;
    px[n]=a->x+a->tz*e0; py[n]=a->y+kh; pz[n]=a->z-a->tx*e0; uu[n]=u_k; vv[n]=0.0; n++;
    px[n]=c->x+c->tz*e1; py[n]=c->y+kh; pz[n]=c->z-c->tx*e1; uu[n]=u_k; vv[n]=1.0; n++;
    px[n]=c->x+c->tz*e1; py[n]=c->y;    pz[n]=c->z-c->tx*e1; uu[n]=0.0; vv[n]=1.0; n++;

    /* [R14 BRANCH item 2b] OUTER FACE, the same missing back edge the main-road
     * slab had (see tg_r14_pave_face's block comment). The branch corridor is
     * where it shows worst: nothing stands behind a branch pavement at all, so
     * its back edge is open to the verge for the whole corridor.
     *
     * Winding: this emitter's kerb face runs base -> top -> far-top -> far-base
     * at the SAME lateral, which is the main slab's kerb order, so the outer
     * face takes the same mirrored order -- top, base, far-base, far-top -- and
     * points away from the carriageway by the identical derivation. The branch
     * lies at negative lateral, so its outer edge is at (e - sw). */
    if (tg_r14_pave_face()) {
        const double o0 = e0 + fs * sw, o1 = e1 + fs * sw;
        px[n]=a->x+a->tz*o0; py[n]=a->y+kh;                 pz[n]=a->z-a->tx*o0; uu[n]=0.0; vv[n]=0.0; n++;
        px[n]=a->x+a->tz*o0; py[n]=a->y-TD5_TG_GROUND_DROP; pz[n]=a->z-a->tx*o0; uu[n]=u_k; vv[n]=0.0; n++;
        px[n]=c->x+c->tz*o1; py[n]=c->y-TD5_TG_GROUND_DROP; pz[n]=c->z-c->tx*o1; uu[n]=u_k; vv[n]=1.0; n++;
        px[n]=c->x+c->tz*o1; py[n]=c->y+kh;                 pz[n]=c->z-c->tx*o1; uu[n]=0.0; vv[n]=1.0; n++;
        s_r14_outer_faces++;
    }

    if (fs > 0.0) tg_quads_mirror(px, py, pz, uu, vv, n);
    seg_nq = n / 4;
    tg_acct_n(TG_ACCT_SIDEWALK, acct_si, 1);
    moff[(*nmesh)++] = blk->len;
    {   /* [R9 CITY item 2] provenance for the pavement-uniqueness sweep */
        const size_t p0 = blk->len;
        const int r = tg_write_quad_mesh(blk, px, py, pz, uu, vv, n,
                                         &seg_page, &seg_nq, 1);
        tg_pave_mark(p0, blk->len, TG_PVS_BRANCH, acct_si);
        return r;
    }
}

/* [R5 STRUCT item 10] Flat VERGE BAND along a branch corridor's OUTER edge.
 *
 * tg_emit_branch_sidewalk above lays a raised kerb+slab, but ONLY where the
 * corridor's base main node is a PAVED (city) biome -- tg_city_sidewalk_w is 0
 * for the billboard/tree biomes. On seed 99991 fork 2 (F=510) runs its corridor
 * mostly through ORIENTAL (main nodes 511-599), so its whole start had NO edge
 * treatment at all: bare road meeting open ground on the right, the reported
 * "no sidewalk on the right side of the branch". Meanwhile the ORIENTAL MAIN
 * road gets the flat verge band (tg_city_emit_verge_band). This gives the branch
 * the SAME out-of-town margin on its outer edge, mirroring the main road, so the
 * corridor is no longer bare where its biome has no pavement. Flat (no kerb),
 * one quad, lifted TD5_TG_VERGE_LIFT off the ground like the main-road band, on
 * the shipped sidewalk page. Frame and outer-edge derivation identical to
 * tg_emit_branch_sidewalk. Default ON; TD5RE_R5_BRANCH_VERGE=0 for an A/B. */
int tg_emit_branch_verge(const TG_NodeList *nl, int mb, int k, int L,
                                int fi, double bw,
                                TG_Buf *blk, size_t *moff, int *nmesh,
                                int acct_si)
{
    TG_Node fa_, fc_;   /* [round F FD feature 4] a roundabout corridor's own frame */
    double sh0 = 0.0, sh1 = 0.0;
    const TG_Node *a = tg_fork_corr_node(fi, k,     &nl->v[mb],     &fa_, &sh0);
    const TG_Node *c = tg_fork_corr_node(fi, k + 1, &nl->v[mb + 1], &fc_, &sh1);
    const double h0  = a->width * tg_fork_br_wscale(fi, k)     * 0.5;
    const double h1  = c->width * tg_fork_br_wscale(fi, k + 1) * 0.5;
    const double fs  = (double)tg_fork_side(fi);  /* [TOPOLOGY-FIRST] */
    (void)L;
    const double e0  = sh0 + fs * h0;            /* outer edge, near */
    const double e1  = sh1 + fs * h1;            /* outer edge, far  */
    const double lift = TD5_TG_VERGE_LIFT;
    const double u_w = bw / (double)TD5_TG_SPAN_LENGTH;
    double px[4], py[4], pz[4], uu[4], vv[4];
    int seg_page = TD5_TG_PAGE_SIDEWALK, seg_nq;
    int n = 0;
    if (tg_ra_corr_arm_at(fi, k))   /* [round F FD feature 4] an arm's mouth: open (ground under it, round H HE) */
        return tg_ra_arm_mouth_ground(a, c, e0, e1, fs, bw, mb, blk, moff, nmesh);

    if (bw <= 0.0) return 1;
    if (tg_shortcut_unpaved(fi)) return 1;   /* [round F FD feature 3] a dirt shortcut: grass both sides */
    /* [R6 items 9 & 5] The INNER edge sits at ROAD LEVEL (a->y / c->y), the outer
     * edge at +lift. The band used to sit ENTIRELY at +lift, which floated its
     * whole inner edge TD5_TG_VERGE_LIFT above the carriageway it abuts. On the
     * main road the ground skirt fills behind that step, but a branch corridor
     * has NO skirt (pad + corridor carry road only), so the step was open to the
     * void -- the "small see-through gap between the branch and the sidewalk"
     * (item 9), and the floating band parallaxing against the road as the car
     * moved read as "the floor on the right side of the branch MOVES" (item 5).
     * Meeting the road edge exactly and ramping up to the lift outboard closes
     * both. Winding unchanged: near-edge, near-outer, far-outer, far-edge; the
     * branch is at negative lateral so "further out" is t decreasing (e - bw). */
    px[n]=a->x+a->tz*e0;        py[n]=a->y;      pz[n]=a->z-a->tx*e0;        uu[n]=0.0; vv[n]=0.0; n++;
    px[n]=a->x+a->tz*(e0+fs*bw);   py[n]=a->y+lift; pz[n]=a->z-a->tx*(e0+fs*bw);   uu[n]=u_w; vv[n]=0.0; n++;
    px[n]=c->x+c->tz*(e1+fs*bw);   py[n]=c->y+lift; pz[n]=c->z-c->tx*(e1+fs*bw);   uu[n]=u_w; vv[n]=1.0; n++;
    px[n]=c->x+c->tz*e1;        py[n]=c->y;      pz[n]=c->z-c->tx*e1;        uu[n]=0.0; vv[n]=1.0; n++;

    if (fs > 0.0) tg_quads_mirror(px, py, pz, uu, vv, n);
    seg_nq = n / 4;
    tg_acct_n(TG_ACCT_BRANCH_VERGE, acct_si, 1);
    moff[(*nmesh)++] = blk->len;
    {   /* [R9 CITY item 2] provenance for the pavement-uniqueness sweep */
        const size_t p0 = blk->len;
        const int r = tg_write_quad_mesh(blk, px, py, pz, uu, vv, n,
                                         &seg_page, &seg_nq, 1);
        tg_pave_mark(p0, blk->len, TG_PVS_BRVERGE, acct_si);
        return r;
    }
}

/* [R7 item 10] SCENERY on the branch corridor's GRASS verge. tg_emit_branch_verge
 * lays a flat grass band along the corridor's outer edge, but nothing DRESSES it,
 * so a fork through a tree biome (seed 99991 fork 2 runs its corridor through
 * ORIENTAL) showed bare grass and nothing else beside the branch -- "barely any
 * grass to the side and nothing else ... add more scenery on the side if it is
 * grass" (item 10, span 569). This plants the biome's OWN roadside tree billboards
 * along that verge, mirroring the main road's roadside trees (tg_building_for_span
 * tree path), so the branch flank reads like the main road's instead of a bald
 * strip.
 *
 * PLACEMENT clears the branch through the shared carriageway authority: the
 * setback is measured from the MAIN road edge and pushed out past the bowed
 * corridor's CURRENT width by tg_carriageway_clear_gap on the RIGHT side, so a
 * trunk can never land on the branch carriageway (the GUARD contract -- the same
 * adoption facades, terrain skirts and the fork backdrop use). Billboard (grass)
 * biomes only; where the biome has no trees nothing is added and the verge is
 * unchanged. `mb` is the base MAIN node the corridor step rides on; `acct_si` is
 * the appended corridor span, so the inventory brackets the tree at the corridor
 * spans (>= ring) -- what proves, without a frame, that scenery now reaches the
 * branch flank. Default ON; TD5RE_R7_BRANCH_FLORA=0 for an A/B. */
int tg_emit_branch_flora(const TG_NodeList *nl, int mb,
                                const TG_Biome *b, TG_Buf *blk,
                                size_t *moff, int *nmesh, int acct_si)
{
    const TG_Node *n = &nl->v[mb];
    unsigned int h = (unsigned)mb * 2654435761u;
    const TG_TreePage *tp;
    double jit, tw, th, gap, set, cx, cz;
    int tv;

    if (!b->billboard || b->tree_n <= 0) return 1;
    if (!td5_env_flag_on("TD5RE_R7_BRANCH_FLORA")) return 1;
    /* One tree in roughly half of the corridor spans: a dressed verge, not a
     * solid wall of trunks hugging the branch. */
    if ((h >> 28) & 1u) return 1;

    tv  = b->tree_set[(h >> 13) % (unsigned)b->tree_n];
    tp  = &k_tree_pages[tv];
    jit = 0.8 + (double)((h >> 9) % 41) * 0.01;        /* 0.80 .. 1.20 */
    tw  = (double)tp->w * jit;
    th  = (double)tp->h * jit;
    /* Base gap past the branch's own grass verge, then clear_gap lifts it past
     * the bowed corridor so the trunk clears the branch at its ACTUAL width. */
    gap = tg_verge_band_w(b) + 500.0 + (double)((h >> 5) % 1800);
    {
        const double fs = (double)tg_fork_side_at(mb);   /* [TOPOLOGY-FIRST] */
        set = n->width * 0.5
            + tg_carriageway_clear_gap(nl, mb, fs, gap, TD5_TG_CARRIAGEWAY_MARGIN)
            + tw * 0.5;
        /* lateral t off node n is (n->x + n->tz*t, n->y, n->z - n->tx*t) */
        cx = n->x + n->tz * (fs * set);
        cz = n->z - n->tx * (fs * set);
    }
    /* [R12 item 4] the one tree emitter that does not go through tg_flora_diag;
     * it takes the same shared spacing rule -- see tg_r12_flora_accept. */
    if (!tg_r12_flora_accept(mb, "branch", tg_tree_slot(tv), -1.0,
                             cx, cz, tw, th)) return 1;
    tg_acct_n(TG_ACCT_R7_BRANCH, acct_si, 1);
    moff[(*nmesh)++] = blk->len;
    /* [R18 EDGE item 1] "these trees are floating near the road" on a branch
     * CORRIDOR. This emitter planted the trunk at n->y -- the MAIN node's ROAD
     * height -- exactly the bug tg_flora_plant (R7 item 18 / R9 topo item 6)
     * fixed for the main-road roadside trees, but this branch-corridor emitter
     * never inherited the same drop sampling. The trunk sits out past the bowed
     * branch (set = half road + clear_gap + half canopy), where the outboard
     * skirt/far-band terrain has already fallen away from the road, so a tree
     * pinned at road height hangs in the air above it.
     *
     * Sample the ground drop at the trunk's lateral distance from the SAME
     * right-side (-1) cross-section the branch's own skirt/far-band are built
     * from, on the MAIN node mb (< ring, so tg_topo_road_cap is honoured), and
     * stand the tree on it. Uses the whole topo chain (skirt + far-band descent)
     * where topo is on -- the trunk lands past the branch clearance, i.e. out in
     * the far band -- and the plain skirt profile otherwise. Can only ever LOWER
     * the base onto terrain, never raise it. Default ON, mirroring the main-road
     * flora that already ships this behaviour; TD5RE_R18_BRANCH_FLORA_DROP=0
     * restores the flat road-height plant for an A/B. */
    {
        double base_y = n->y;
        if (td5_env_flag_on("TD5RE_R18_BRANCH_FLORA_DROP")) {
            const double d = set - n->width * 0.5;   /* trunk dist from road edge */
            if (tg_topo_enabled()) {
                TG_TopoChain c;
                tg_topo_chain(nl, mb, tg_fork_side_at(mb) > 0, &c);
                base_y = n->y - tg_topo_drop_at(&c, d);
            } else {
                const double wsd = tg_water_side(mb);
                base_y = n->y - tg_infra_ground_dy(nl, mb, (double)tg_fork_side_at(mb), d, wsd);
            }
        }
        return tg_emit_billboard_mesh(blk, cx, base_y, cz, tw * 0.5, th,
                                      tg_tree_slot(tv), 1);
    }
}

/* ===================== AVENUE DIVIDER (items 9c / 10) =====================
 * Where a fork is TIGHT -- a divided AVENUE rather than a road splitting in two
 * (tg_fork_is_avenue) -- the gore between the two carriageways is a slim central
 * strip, and a real avenue puts something ON it. This raises a median island
 * down the centre of the gore. THREE treatments, chosen by the fork's ordinal so
 * a track with several avenues shows all of them: a planted strip, a concrete
 * barrier, and a plain kerbed island ("a distinction of different dividers").
 *
 * A 3-quad prism (top + the two road-facing side walls), not a single decal,
 * because the car passes on BOTH sides and each face must be visible from its
 * carriageway even with backface culling on -- the same reasoning the guardrail
 * prism documents. Windings verified against the gore's up-facing top quad.
 *
 * The island pinches to nothing at the fork and the rejoin (the gore does too),
 * so it opens out of and closes back into the full-width road like a real
 * avenue median opening from an intersection. `sh*`/`half*` are the branch shift
 * and half width at the span's two ends, exactly as passed to tg_emit_gore. */
int tg_emit_avenue_divider(const TG_NodeList *nl, int si, int fork_index,
                                  double sh0, double sh1, double half0,
                                  double half1, int br_lanes, TG_Buf *blk,
                                  size_t *moff, int *nmesh)
{
    const TG_Node *a = &nl->v[si];
    const TG_Node *c = &nl->v[si + 1];
    /* The gore runs from the main road's right edge (lateral ~0) to the branch's
     * LEFT edge (sh+half, negative). Median centre = halfway; gore width = how
     * far that edge is from the road centre. */
    /* the corridor's side in the gore's signed frame. [round F FD item 1] It was always right (-1): a LEFT
     * corridor (+1) then read its OUTER edge as the gore edge and every span failed the sliver test, so left
     * forks had no median. With +1 every lateral below is the mirror of a right fork's, and the quads are
     * re-wound at the end (tg_quads_mirror). TD5RE_TG_LEFT_MEDIAN=0 = always right, as before. */
    const double fs  = (tg_fork_side(fork_index) > 0 && td5_env_flag_on("TD5RE_TG_LEFT_MEDIAN")) ? 1.0 : -1.0;
    const double bl0 = sh0 - fs * half0, bl1 = sh1 - fs * half1;   /* branch inner edges */
    const double gw0 = fs * bl0, gw1 = fs * bl1;         /* gore widths (>=0)  */
    /* [R22 item 11] "median only near the right track, none near the left." The
     * frame above measures the gore from lateral 0 (the ROAD CENTRE), but an
     * asymmetric split (fm != 0.5) shifts the main carriageway so its inner edge
     * sits at main_shift + fs*main_half (== w(0.5-fm) for a right fork), NOT the
     * centre. Anchoring the island at 0 left a bare strip w(0.5-fm) wide beside
     * the main carriageway -- a full lane on a 6-lane MAJOR fork. mi0/mi1 are that
     * inner edge at the span's two ends; the island is re-centred into the FULL
     * gore span [branch inner .. main inner] below. mi == 0 on a symmetric fork,
     * so every derived value is unchanged and the prism is byte-identical. The
     * DECISION gates (sliver / fill eligibility) keep reading gw = -bl so they
     * stay consistent with tg_median_at_raw's end-cap predicate; only the placed
     * geometry widens. The gore FLOOR under the island moves to the same edge in
     * tg_emit_gore under this same knob, so floor and island stay aligned.
     * TD5RE_R22_MEDIAN_FRAME=0 restores the centre-anchored island for an A/B. */
    const int    ms  = tg_fork_side(fork_index);
    const int    mfr = td5_env_flag_on("TD5RE_R22_MEDIAN_FRAME");
    const double mws = mfr ? tg_fork_main_wscale(fork_index) : 0.0;
    const double mi0 = mfr
        ? tg_fork_main_shift(fork_index, a->width) + ms * a->width * mws * 0.5 : 0.0;
    const double mi1 = mfr
        ? tg_fork_main_shift(fork_index, c->width) + ms * c->width * mws * 0.5 : 0.0;
    /* [R8 item 17] Same rule as the gore surface: a PLANTED median (treat 0,
     * grass top) is not legal inside a bore. Substitute the concrete barrier,
     * which is what a real divided tunnel carries, for the spans that are
     * actually enclosed -- the swap lands on the portal line, where a material
     * change belongs. Only the planted treatment is affected; a kerbed island
     * indoors is fine. */
    const int    treat0 = (tg_span_in_tunnel(si) &&
                           td5_env_flag_on("TD5RE_R8_BORE_MEDIAN") &&
                           (((unsigned)fork_index) % 3) == 0)
                        ? 1 : (int)(((unsigned)fork_index) % 3);
    /* [R11 CROSS item 8] "Avoid medians at the same height as the road."
     *
     * MEASURED first, on seed 20260901: the median SURFACE is tg_emit_gore's
     * floor, and it is laid at road level minus TD5_TG_GORE_DROP -- 4 units --
     * on every fork span of the track (logged rise=-4 for all of forks 0/1/2,
     * gore widths 0..5698). It is not approximately flush, it IS flush; the
     * only thing that ever stood proud of it was this island, and this island
     * ran on AVENUE forks only. Forks 1 and 2 got no island at all, so their
     * whole median was a strip of ground texture lying in the road surface --
     * the report, verbatim.
     *
     * So the island now runs on every fork (see the call site), and where the
     * gore is MEDIAN-SIZED it is widened to fill it instead of leaving flush
     * margins either side. A gore wider than TD5_TG_R11_MEDIAN_MAX is not a
     * median at all -- it is a genuine split with scenery living between the
     * two carriageways -- and is left exactly as it was.
     *
     * The FLOOR stays put, byte for byte: it underlaps both carriageways by
     * TD5_TG_GORE_OVERLAP to close the see-through slit at the fork mouth, so
     * raising it would put a kerb lip 240 units into each live lane. The island
     * is inset from both edges by TD5_TG_R11_MEDIAN_INSET (> that overlap)
     * instead, which keeps every raised face inside the gore. */
    const int    fill   = tg_r12_median_fill(gw0, gw1);
    /* A CONCRETE BARRIER is narrow by nature, so filling a 2000-unit median
     * with one would be a lie about what the material is. Where the fill
     * applies, the treatment rolls between planted and kerbed only -- and a
     * planted top is still illegal in a bore, exactly as above. */
    const int    treat  = !fill ? treat0
                        : ((((unsigned)fork_index) & 1u)
                           || (tg_span_in_tunnel(si)
                               && td5_env_flag_on("TD5RE_R8_BORE_MEDIAN")))
                          ? 2 : 0;
    const double mw_cap = (treat == 1) ? 260.0 : (fill ? 1e9 : 520.0);
    double       H      = (treat == 1) ? 360.0
                        : fill         ? TD5_TG_R11_MEDIAN_H
                        : (treat == 0) ? 220.0 : 150.0;
    /* [R16 MEDIAN] "always median with height": a surviving median must stand
     * proud enough to read. Only the kerbed treatment (150) fell below this;
     * the report's "barely visible" stub. Floor it. Purely vertical -- the top
     * quad and both side walls just get taller, no lateral change, so no lane
     * intrusion and the placement mirror (which tests position, not height) is
     * unaffected. TD5RE_MEDIAN_MIN_H=0 restores the per-treatment heights. */
    if (td5_env_flag_on("TD5RE_MEDIAN_MIN_H") && H < TD5_TG_MEDIAN_MIN_H)
        H = TD5_TG_MEDIAN_MIN_H;
    /* [R8 TERRAIN item 16] A PLANTED median (treat 0, grass top) in a snow biome
     * is a green strip between two icy carriageways -- the verbatim complaint.
     * Snow it over with the ploughed-snow page, which is distinct from the snow
     * GROUND page so the median still reads as its own surface. The barrier and
     * kerb treatments are man-made and keep their concrete. */
    const int    page   = (treat == 0) ? tg_r8_median_page(si, TD5_TG_PAGE_GREEN)
                        : (treat == 1) ? TD5_TG_PAGE_RAIL : TD5_TG_PAGE_SIDEWALK;
    /* Item 8: the two vertical side walls must NOT wear the TOP page. A planted
     * median (treat 0, GREEN top) painted grass up its walls -- verbatim "grass
     * as walls is wrong"; a kerbed island (treat 2) put paving slabs on its
     * walls. Both want a concrete KERB face on the sides. A concrete barrier
     * (treat 1, RAIL) is a wall material through and through, so it keeps RAIL on
     * every face. Per-quad paging via a 2-segment mesh: seg 0 = the single TOP
     * quad on `page`, seg 1 = the two side-wall quads on `side_page`. */
    const int    side_page = (treat == 1) ? TD5_TG_PAGE_RAIL : TD5_TG_PAGE_BRANCH_KERB;
    double mc0, mc1, mw0, mw1, cl0, cr0, cl1, cr1, base0, base1;
    /* [R12 GEOM item 7] 12 -> 20: room for the two END CAP quads. */
    double px[20], py[20], pz[20], uu[20], vv[20];
    int seg_page[2], seg_nq[2];
    int n = 0;
    /* [R12 GEOM item 7] Run ends, from the shared placement predicate. */
    const int cap    = tg_r12_median_cap();
    const int cap_in = cap && !tg_r12_median_at(nl, si - 1, br_lanes);
    const int cap_out= cap && !tg_r12_median_at(nl, si + 1, br_lanes);

    /* [R11 CROSS item 8] INSTRUMENT the height question before touching it:
     * what actually stands proud of the road on this median span, and by how
     * much? `rise` is the island top relative to the carriageway it divides --
     * the number the complaint is about ("flush with the road reads as a
     * texture stripe"). A skipped island leaves only the gore floor, which sits
     * TD5_TG_GORE_DROP *below* road level, i.e. rise = -4. */
    if (tg_r11_cross_diag())
        TD5_LOG_I(LOG_TAG, "trackgen: [R11 MEDIAN] span %4d fork %d treat %d "
                  "gw=%.0f/%.0f mw_cap=%.0f H=%.0f rise=%.0f%s",
                  si, fork_index, treat, gw0, gw1, mw_cap, H,
                  H - TD5_TG_GORE_DROP,
                  (gw0 < 200.0 && gw1 < 200.0) ? " SKIPPED(sliver)"
                                               : (fill ? " FILL" : ""));

    /* No island where the gore is a mere sliver (near the mouths): a 100-unit
     * strip of raised concrete popping in and out reads worse than nothing. */
    if (gw0 < 200.0 && gw1 < 200.0) return 1;
    /* [R16 MEDIAN] "should be longer by default": a fork too short to carry a
     * readable median carries none. Mirrored in tg_median_at_raw so end caps
     * agree. Placed with the sliver reject -- both are "this span emits no
     * island" gates. */
    if (!tg_median_fork_long_enough(fork_index)) return 1;
    /* [R11 CROSS item 8] A fork that is NOT an avenue only gains an island
     * where the fill applies. Without this the widened call site would also
     * drop the shipped 0.32-capped island into the middle of a 5000-unit
     * SPLIT, which is a different thing from a median and was never asked for.
     * The avenue path is unchanged, fill or no fill. */
    if (!fill && !tg_fork_is_avenue(fork_index)) return 1;

    /* [R22 item 11] Median centre = midpoint of the FULL gore span [bl .. mi],
     * not [bl .. 0]. mi == 0 on a symmetric fork -> bl*0.5, the shipped value. */
    mc0 = (bl0 + mi0) * 0.5; mc1 = (bl1 + mi1) * 0.5;    /* median centre lateral */
    /* [R11 CROSS item 8] FILL: half the gore less the inset, i.e. the island's
     * faces stand TD5_TG_R11_MEDIAN_INSET clear of each carriageway edge. Never
     * NARROWER than the shipped 0.32 rule, so widening can only ever add
     * raised median; the max() is what makes that a property rather than an
     * arithmetic accident at some particular width. */
    mw0 = gw0 * 0.32;
    mw1 = gw1 * 0.32;
    if (fill) {
        /* [R17 ROADMARK item 3] "this grass is overlapping with road ... the
         * median should be the same width." The gore FLOOR (tg_emit_gore, a
         * single GREEN quad) spans the whole visible gore -- road inner edge
         * (lateral 0) to branch inner edge (lateral bl) -- and underlaps each
         * carriageway a further TD5_TG_GORE_OVERLAP. The filled island stood
         * TD5_TG_R11_MEDIAN_INSET (300) clear of each edge, so a flat 300-unit
         * strip of that GREEN floor was left EXPOSED at road level on each side
         * of the raised island: grass lying beside (and, via the overlap,
         * lapping onto) the tarmac. Reaching the carriageway edge (inset 0)
         * makes the raised island cover the whole visible gore floor, so the
         * only GREEN the driver sees beside the lane is the island's own raised
         * top -- the floor's overlap now hides UNDER the main road quad on the
         * road side and UNDER the branch road quad on the branch side. The
         * raised kerb face then sits AT the lane edge (lateral 0 / bl), not in
         * the lane: those are the carriageways' own inner edges, so nothing new
         * enters a live lane. Height and placement are untouched, so the R16
         * MIN_H floor and the tg_median_at_raw end-cap mirror still agree.
         * TD5RE_R17_MEDIAN_FLUSH=0 restores the 300-unit inset for an A/B. */
        const double inset = td5_env_flag_on("TD5RE_R17_MEDIAN_FLUSH")
                           ? 0.0 : TD5_TG_R11_MEDIAN_INSET;
        /* [R22 item 11] Fill the FULL gore span [bl .. mi], so the road-side
         * face reaches the main carriageway's inner edge. (mi0-bl0)*0.5 reduces
         * to gw0*0.5 on a symmetric fork (mi == 0), keeping it byte-identical. */
        const double f0 = (-fs) * ((mi0 - bl0) * 0.5) - inset;
        const double f1 = (-fs) * ((mi1 - bl1) * 0.5) - inset;
        if (f0 > mw0) mw0 = f0;
        if (f1 > mw1) mw1 = f1;
    }
    if (mw0 > mw_cap) mw0 = mw_cap;
    if (mw0 < 0.0)    mw0 = 0.0;
    if (mw1 > mw_cap) mw1 = mw_cap;
    if (mw1 < 0.0)    mw1 = 0.0;
    /* road side / branch side. [round F FD] the road side is +lateral for a right corridor, -lateral for a left one */
    if (fs > 0.0) {
        cl0 = mc0 - mw0; cr0 = mc0 + mw0;
        cl1 = mc1 - mw1; cr1 = mc1 + mw1;
    } else {
        cl0 = mc0 + mw0; cr0 = mc0 - mw0;
        cl1 = mc1 + mw1; cr1 = mc1 - mw1;
    }
    /* Sit the base at the gore's own level so the island rises out of the median
     * rather than floating a hair above it. [R22 item 7] Track the gore FLOOR's
     * deepened drop under the same knob (tg_emit_gore lowers the floor to
     * TD5_TG_GROUND_DROP), or the island would float 66 units above it.
     * TD5RE_R22_GORE_DROP=0 keeps the shipped 4-unit base. */
    {
        const double gore_drop = td5_env_flag_on("TD5RE_R22_GORE_DROP")
                               ? TD5_TG_GROUND_DROP : (double)TD5_TG_GORE_DROP;
        base0 = a->y - gore_drop; base1 = c->y - gore_drop;
    }

    /* TOP (up-facing): near-road, near-branch, far-branch, far-road. */
    px[n]=a->x+a->tz*cl0; py[n]=base0+H; pz[n]=a->z-a->tx*cl0; uu[n]=0.0; vv[n]=0.0; n++;
    px[n]=a->x+a->tz*cr0; py[n]=base0+H; pz[n]=a->z-a->tx*cr0; uu[n]=1.0; vv[n]=0.0; n++;
    px[n]=c->x+c->tz*cr1; py[n]=base1+H; pz[n]=c->z-c->tx*cr1; uu[n]=1.0; vv[n]=1.0; n++;
    px[n]=c->x+c->tz*cl1; py[n]=base1+H; pz[n]=c->z-c->tx*cl1; uu[n]=0.0; vv[n]=1.0; n++;

    /* ROAD-side wall (faces +lateral, toward the main carriageway). */
    px[n]=a->x+a->tz*cl0; py[n]=base0;   pz[n]=a->z-a->tx*cl0; uu[n]=0.0; vv[n]=1.0; n++;
    px[n]=a->x+a->tz*cl0; py[n]=base0+H; pz[n]=a->z-a->tx*cl0; uu[n]=0.0; vv[n]=0.0; n++;
    px[n]=c->x+c->tz*cl1; py[n]=base1+H; pz[n]=c->z-c->tx*cl1; uu[n]=1.0; vv[n]=0.0; n++;
    px[n]=c->x+c->tz*cl1; py[n]=base1;   pz[n]=c->z-c->tx*cl1; uu[n]=1.0; vv[n]=1.0; n++;

    /* BRANCH-side wall (faces -lateral, toward the corridor). */
    px[n]=a->x+a->tz*cr0; py[n]=base0;   pz[n]=a->z-a->tx*cr0; uu[n]=0.0; vv[n]=1.0; n++;
    px[n]=c->x+c->tz*cr1; py[n]=base1;   pz[n]=c->z-c->tx*cr1; uu[n]=1.0; vv[n]=1.0; n++;
    px[n]=c->x+c->tz*cr1; py[n]=base1+H; pz[n]=c->z-c->tx*cr1; uu[n]=1.0; vv[n]=0.0; n++;
    px[n]=a->x+a->tz*cr0; py[n]=base0+H; pz[n]=a->z-a->tx*cr0; uu[n]=0.0; vv[n]=0.0; n++;

    /* [R12 GEOM item 7] LEADING END CAP -- the face the report is about. Only
     * where the previous span carries no island, so an interior section stays a
     * single continuous prism with nothing coincident inside it.
     *
     * WINDING, derived rather than tried: the emitted faces above establish the
     * convention as normal = (v1-v0) x (v2-v1). Check it on the road-side wall
     * with the tangent along +X (tx=1, tz=0, so lateral t maps to z = -t): its
     * corners give (0,H,0) x (L,0,0) = (0,0,-HL), i.e. -Z = +lateral, exactly
     * what its own comment claims. A cap facing BACK down the road therefore
     * needs -X, and going base-road -> base-branch -> top-branch -> top-road
     * gives (0,0,2mw) x (0,H,0) = (-2mw*H,0,0). Correct by construction.
     *
     * Concrete `side_page`, not the top's page: the nose of a median is the same
     * cast face as its walls, and a grass or paving-slab end cap is the R8
     * item-8 "grass as walls" mistake seen end-on. */
    if (cap_in) {
        px[n]=a->x+a->tz*cl0; py[n]=base0;   pz[n]=a->z-a->tx*cl0; uu[n]=0.0; vv[n]=1.0; n++;
        px[n]=a->x+a->tz*cr0; py[n]=base0;   pz[n]=a->z-a->tx*cr0; uu[n]=1.0; vv[n]=1.0; n++;
        px[n]=a->x+a->tz*cr0; py[n]=base0+H; pz[n]=a->z-a->tx*cr0; uu[n]=1.0; vv[n]=0.0; n++;
        px[n]=a->x+a->tz*cl0; py[n]=base0+H; pz[n]=a->z-a->tx*cl0; uu[n]=0.0; vv[n]=0.0; n++;
        s_r12_median_caps++;
        s_r12_median_runs++;
    }
    /* [R12 GEOM item 7] TRAILING END CAP, faces +X (the mirror order). The
     * report only names the beginning, but the trailing section is open by the
     * same three-quad construction, and it is what a driver sees in the mirror
     * and on any reverse or circuit lap -- so the CLASS is "cap every island
     * end", not "cap the one the screenshot showed". */
    if (cap_out) {
        px[n]=c->x+c->tz*cl1; py[n]=base1+H; pz[n]=c->z-c->tx*cl1; uu[n]=0.0; vv[n]=0.0; n++;
        px[n]=c->x+c->tz*cr1; py[n]=base1+H; pz[n]=c->z-c->tx*cr1; uu[n]=1.0; vv[n]=0.0; n++;
        px[n]=c->x+c->tz*cr1; py[n]=base1;   pz[n]=c->z-c->tx*cr1; uu[n]=1.0; vv[n]=1.0; n++;
        px[n]=c->x+c->tz*cl1; py[n]=base1;   pz[n]=c->z-c->tx*cl1; uu[n]=0.0; vv[n]=1.0; n++;
        s_r12_median_caps++;
    }

    /* TOP quad (verts 0..3) on `page`; the two side walls (verts 4..11) and the
     * end caps (12..19) on `side_page`. Segments consume quads sequentially in
     * vertex order, so this split matches the emit order above exactly. */
    seg_page[0] = page;      seg_nq[0] = 1;
    seg_page[1] = side_page; seg_nq[1] = 2 + (cap_in ? 1 : 0) + (cap_out ? 1 : 0);
    /* [R12 GEOM item 7] VERTEX-LEVEL EVIDENCE. Dumps the prism this call is
     * about to write: how many quads it has, which ends it closes, and the
     * near-end cross-section corners. Also self-checks the shared predicate --
     * tg_r12_median_at(si) must agree with the fact that this call reached the
     * write, or the neighbour queries above are asking a stale question. */
    if (tg_r12_geom_diag())
        TD5_LOG_I(LOG_TAG, "trackgen: [R12 MEDIAN] span %4d fork %d quads=%d "
                  "(top 1 + walls 2 + caps %d) cap_in=%d cap_out=%d self=%d "
                  "near cl=%.0f cr=%.0f base=%.0f top=%.0f",
                  si, fork_index, n / 4,
                  (cap_in ? 1 : 0) + (cap_out ? 1 : 0), cap_in, cap_out,
                  tg_r12_median_at(nl, si, br_lanes),
                  cl0, cr0, base0, base0 + H);
    /* Accounted as a FENCE (a linear median structure) rather than a new
     * inventory kind, to keep the shared enum untouched for the parallel batch. */
    tg_acct_n(TG_ACCT_FENCE, si, 1);
    if (fs > 0.0) tg_quads_mirror(px, py, pz, uu, vv, n);   /* [round F FD] left: mirrored laterals, re-wind */
    moff[(*nmesh)++] = blk->len;
    return tg_write_quad_mesh(blk, px, py, pz, uu, vv, n, seg_page, seg_nq, 2);
}

/* [round F FD feature 4] THE ISLAND of a roundabout, one main span (window row j -> j + 1) at a time: a raised top
 * between the main half's inner edge and the corridor's inner edge (the biome's ground page), kerb faces down both
 * edges, and the dressing (TD5RE_TG_ROUNDABOUT_DRESS: 0 grass only, 1 auto = a monument on a city island up to 35 m,
 * else rings of trees scaled to the island, 2 trees, 3 monument). Rows where the two edges have not yet parted (the
 * mouths) carry nothing. Each tree / the monument is emitted with the rung nearest to it along the entry line. */
static int tg_ra_edges(const TG_NodeList *nl, int fi, int k, double *mx, double *mz, double *cx, double *cz, double *y)
{
    const TG_Fork *f = &s_forks[fi];
    const TG_Node *n = &nl->v[f->F + 1 + k];
    const double sd = (f->side > 0) ? 1.0 : -1.0, w = n->width;
    const double ms = -sd * w * (1.0 - f->fm) * 0.5, hm = w * f->fm * 0.5;
    const double hb = w * tg_fork_br_wscale(fi, k) * 0.5;
    TG_Node t;
    double sh = 0.0, g;
    const TG_Node *c = tg_fork_corr_node(fi, k, n, &t, &sh);
    *mx = n->x + n->tz * (ms + sd * hm); *mz = n->z - n->tx * (ms + sd * hm);
    *cx = c->x + c->tz * (sh - sd * hb);  *cz = c->z - c->tx * (sh - sd * hb);
    *y = n->y;
    g = ((*cx - *mx) * n->tz - (*cz - *mz) * n->tx) * sd;   /* the island's width along the main normal */
    return g > 300.0;
}
static long s_ra_trees, s_ra_monuments;
/* inner edges at fraction t of the span from row k to row k+1, interpolated the way the road mesh is (tg_road_edge:
 * centre and tangent lerped, tangent renormalised), so a fill laid on them meets the mesh edge, not a chord of it */
static void tg_ra_edges_at(const TG_NodeList *nl, int fi, int k, double t, double *mx, double *mz, double *cx, double *cz)
{
    const TG_Fork *f = &s_forks[fi];
    const TG_Node *n0 = &nl->v[f->F + 1 + k], *n1 = &nl->v[f->F + 2 + k];
    const double sd = (f->side > 0) ? 1.0 : -1.0;
    TG_Node t0, t1;
    double s0 = 0.0, s1 = 0.0, x, z, tx, tz, m, w, off;
    const TG_Node *c0 = tg_fork_corr_node(fi, k, n0, &t0, &s0), *c1 = tg_fork_corr_node(fi, k + 1, n1, &t1, &s1);
    /* main half */
    x = n0->x + (n1->x - n0->x) * t; z = n0->z + (n1->z - n0->z) * t;
    tx = n0->tx + (n1->tx - n0->tx) * t; tz = n0->tz + (n1->tz - n0->tz) * t;
    m = hypot(tx, tz); if (m < 1e-9) { tx = 0.0; tz = 1.0; m = 1.0; } tx /= m; tz /= m;
    w = n0->width + (n1->width - n0->width) * t;
    off = -sd * w * (1.0 - f->fm) * 0.5 + sd * w * f->fm * 0.5;
    *mx = x + tz * off; *mz = z - tx * off;
    /* corridor */
    x = c0->x + (c1->x - c0->x) * t; z = c0->z + (c1->z - c0->z) * t;
    tx = c0->tx + (c1->tx - c0->tx) * t; tz = c0->tz + (c1->tz - c0->tz) * t;
    m = hypot(tx, tz); if (m < 1e-9) { tx = 0.0; tz = 1.0; m = 1.0; } tx /= m; tz /= m;
    off = (s0 + (s1 - s0) * t) - sd * (n0->width * tg_fork_br_wscale(fi, k) * (1.0 - t)
                                     + n1->width * tg_fork_br_wscale(fi, k + 1) * t) * 0.5;
    *cx = x + tz * off; *cz = z - tx * off;
}
int tg_ra_island_span(const TG_NodeList *nl, int fi, int j, int si, TG_Buf *blk, size_t *moff, int *nmesh, int maxmesh)
{
    const TG_Fork *f;
    const TG_Biome *bio = &k_biomes[tg_biome_for_span(si)];
    const double kh = 180.0;
    double m0x, m0z, c0x, c0z, y0, m1x, m1z, c1x, c1z, y1;
    int L, dress, ok0, ok1;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return 1;
    f = &s_forks[fi]; L = f->len;
    if (j < 0 || j + 1 > L || *nmesh + 8 >= maxmesh) return 1;
    ok0 = tg_ra_edges(nl, fi, j, &m0x, &m0z, &c0x, &c0z, &y0);
    ok1 = tg_ra_edges(nl, fi, j + 1, &m1x, &m1z, &c1x, &c1z, &y1);
#ifndef TD5RE_RELEASE
    if (td5_env_int("TD5RE_TG_RA_ISLAND_DIAG", 0, 0, 1))
        TD5_LOG_I(LOG_TAG, "trackgen: [RA ISLAND DIAG] F=%d j=%d si=%d ok %d/%d m0 %.0f %.0f c0 %.0f %.0f m1 %.0f %.0f c1 %.0f %.0f",
                  f->F, j, si, ok0, ok1, m0x, m0z, c0x, c0z, m1x, m1z, c1x, c1z);
#endif
    {
        /* FLUSH ROAD FILL under every rung where the two inner edges have parted at all (g > 0 at either end): the
         * mouth rows, the rung where the island's tip starts, and under the island itself. A rung end where the
         * halves still overlap closes to the midpoint. The raised island (below) stands on top of it, so no open
         * sliver is left between the halves anywhere (the tip "crack": the fill used to stop where the island began) */
        const TG_Node *n0 = &nl->v[f->F + 1 + j];
        const double sd = (f->side > 0) ? 1.0 : -1.0;
        const double g0 = ((c0x - m0x) * n0->tz - (c0z - m0z) * n0->tx) * sd;
        const double g1 = ((c1x - m1x) * n0->tz - (c1z - m1z) * n0->tx) * sd;
        if ((g0 > 0.0 || g1 > 0.0) && *nmesh + 2 < maxmesh) {
            const int hi_c = f->side > 0;
            double px[4 * TD5_TG_ROAD_SUBDIV], py[4 * TD5_TG_ROAD_SUBDIV], pz[4 * TD5_TG_ROAD_SUBDIV];
            double uu[4 * TD5_TG_ROAD_SUBDIV], vv[4 * TD5_TG_ROAD_SUBDIV];
            int sp = tg_road_page(si), sn = TD5_TG_ROAD_SUBDIV, q, sub, n = 0;
            for (sub = 0; sub < TD5_TG_ROAD_SUBDIV; sub++) {
                const double ta = (double)sub / TD5_TG_ROAD_SUBDIV, tb = (double)(sub + 1) / TD5_TG_ROAD_SUBDIV;
                double am_x, am_z, ac_x, ac_z, bm_x, bm_z, bc_x, bc_z, ga, gb;
                tg_ra_edges_at(nl, fi, j, ta, &am_x, &am_z, &ac_x, &ac_z);
                tg_ra_edges_at(nl, fi, j, tb, &bm_x, &bm_z, &bc_x, &bc_z);
                ga = ((ac_x - am_x) * n0->tz - (ac_z - am_z) * n0->tx) * sd;
                gb = ((bc_x - bm_x) * n0->tz - (bc_z - bm_z) * n0->tx) * sd;
                if (ga <= 0.0) { am_x = ac_x = (am_x + ac_x) * 0.5; am_z = ac_z = (am_z + ac_z) * 0.5; }
                if (gb <= 0.0) { bm_x = bc_x = (bm_x + bc_x) * 0.5; bm_z = bc_z = (bm_z + bc_z) * 0.5; }
                {   /* 60 units of underlap beneath both road edges (the fill is 3 below the road): no hairline */
                    const double ux = n0->tz * sd * 60.0, uz = -n0->tx * sd * 60.0;
                    am_x -= ux; am_z -= uz; bm_x -= ux; bm_z -= uz;
                    ac_x += ux; ac_z += uz; bc_x += ux; bc_z += uz;
                }
                {
                    const double ax[4] = { hi_c ? ac_x : am_x, hi_c ? am_x : ac_x, hi_c ? bm_x : bc_x, hi_c ? bc_x : bm_x };
                    const double az[4] = { hi_c ? ac_z : am_z, hi_c ? am_z : ac_z, hi_c ? bm_z : bc_z, hi_c ? bc_z : bm_z };
                    const double yy[2] = { y0 + (y1 - y0) * ta, y0 + (y1 - y0) * tb };
                    for (q = 0; q < 4; q++) {
                        px[n] = ax[q]; py[n] = yy[q < 2 ? 0 : 1] - 3.0; pz[n] = az[q];
                        uu[n] = ax[q] / 3000.0; vv[n] = az[q] / 3000.0; n++;
                    }
                }
            }
            moff[(*nmesh)++] = blk->len;
            if (!tg_write_quad_mesh(blk, px, py, pz, uu, vv, n, &sp, &sn, 1)) return 0;
            tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: fill between the halves (island) */
        }
    }
    if (!ok0 && !ok1) {
        ;   /* the mouth: only the flush fill above */
    } else if (!ok0 || !ok1) {
        /* the island's TIP: the end that has not parted yet closes to one point */
        if (!ok0) { m0x = c0x = (m0x + c0x) * 0.5; m0z = c0z = (m0z + c0z) * 0.5; }
        else      { m1x = c1x = (m1x + c1x) * 0.5; m1z = c1z = (m1z + c1z) * 0.5; }
        ok0 = ok1 = 1;
    }
    if (ok0 && ok1) {
        const int hi_c = f->side > 0;   /* corridor on the left = the higher lateral */
        double px[12], py[12], pz[12], uu[12], vv[12];
        int seg_page[3], seg_nq[3], n = 0, q;
        /* top: near-high, near-low, far-low, far-high (up-facing, as tg_emit_gore) */
        const double ax[4] = { hi_c ? c0x : m0x, hi_c ? m0x : c0x, hi_c ? m1x : c1x, hi_c ? c1x : m1x };
        const double az[4] = { hi_c ? c0z : m0z, hi_c ? m0z : c0z, hi_c ? m1z : c1z, hi_c ? c1z : m1z };
        const double ay[4] = { y0, y0, y1, y1 };
        for (q = 0; q < 4; q++) {
            px[n] = ax[q]; py[n] = ay[q] + kh; pz[n] = az[q]; uu[n] = ax[q] / 3000.0; vv[n] = az[q] / 3000.0; n++;
        }
        /* a planted island everywhere (town too: a paved island read as one plaza with the ring), snow-aware like the
         * planted avenue median; the walls are the concrete kerb face, not the road's paving */
        seg_page[0] = tg_r8_median_page(si, TD5_TG_PAGE_GREEN); seg_nq[0] = 1;
        /* kerb faces, both windings: main edge then corridor edge */
        {
            const double ex[2][2] = { { m0x, m1x }, { c0x, c1x } }, ez[2][2] = { { m0z, m1z }, { c0z, c1z } };
            int e;
            for (e = 0; e < 1; e++) {   /* the main edge here; the corridor edge is its own mesh below */
                const double l = hypot(ex[e][1] - ex[e][0], ez[e][1] - ez[e][0]) / 1500.0;
                int wnd;
                for (wnd = 0; wnd < 2; wnd++) {
                    const int a = wnd ? 1 : 0, b = wnd ? 0 : 1;
                    px[n] = ex[e][a]; py[n] = y0 - 200.0; pz[n] = ez[e][a]; uu[n] = 0.0; vv[n] = 0.0; n++;
                    px[n] = ex[e][b]; py[n] = y1 - 200.0; pz[n] = ez[e][b]; uu[n] = l;   vv[n] = 0.0; n++;
                    px[n] = ex[e][b]; py[n] = y1 + kh;    pz[n] = ez[e][b]; uu[n] = l;   vv[n] = 0.25; n++;
                    px[n] = ex[e][a]; py[n] = y0 + kh;    pz[n] = ez[e][a]; uu[n] = 0.0; vv[n] = 0.25; n++;
                }
            }
        }
        /* the 12-point buffer holds the top + the main kerb (both windings); the corridor kerb follows */
        seg_page[1] = TD5_TG_PAGE_BRANCH_KERB; seg_nq[1] = 2;
        moff[(*nmesh)++] = blk->len;
        if (!tg_write_quad_mesh(blk, px, py, pz, uu, vv, 12, seg_page, seg_nq, 2)) return 0;
        tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: island top + kerb */
        {
            const double l = hypot(c1x - c0x, c1z - c0z) / 1500.0;
            n = 0;
            for (q = 0; q < 2; q++) {
                const int a = q ? 1 : 0, b = q ? 0 : 1;
                const double xa = a ? c1x : c0x, za = a ? c1z : c0z, xb = b ? c1x : c0x, zb = b ? c1z : c0z;
                px[n] = xa; py[n] = y0 - 200.0; pz[n] = za; uu[n] = 0.0; vv[n] = 0.0; n++;
                px[n] = xb; py[n] = y1 - 200.0; pz[n] = zb; uu[n] = l;   vv[n] = 0.0; n++;
                px[n] = xb; py[n] = y1 + kh;    pz[n] = zb; uu[n] = l;   vv[n] = 0.25; n++;
                px[n] = xa; py[n] = y0 + kh;    pz[n] = za; uu[n] = 0.0; vv[n] = 0.25; n++;
            }
            seg_page[0] = TD5_TG_PAGE_BRANCH_KERB; seg_nq[0] = 2;
            moff[(*nmesh)++] = blk->len;
            if (!tg_write_quad_mesh(blk, px, py, pz, uu, vv, 8, seg_page, seg_nq, 1)) return 0;
            tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: island kerb */
        }
    }
    /* GIVE-WAY paint at the mouth of every arm leaving this row: two dashed white lines across the arm, 250 and 650
     * out from the ring's outer edge (the white bar of the zebra page, u 0.08..0.28) */
    {
        int a, k, ch;
        for (a = 0; a < 3 && tg_ra_arm_plan(fi, a, &k, &ch); a++) {
            double rx, rz, ry, ox, oz, dx, dz, dl, ax, az;
            double px[40], py[40], pz[40], uu[40], vv[40];
            int n = 0, ln, d, sp = TD5_TG_PAGE_CROSSING, sn;
            if (k != j || s_ra_frame[fi].arm_len[a] <= 0.0 || *nmesh + 2 >= maxmesh) continue;
            if (!tg_ra_outer_point(nl, fi, k, ch, &rx, &rz, &ry, &ox, &oz)) continue;
            dx = rx - ox; dz = rz - oz; dl = hypot(dx, dz);
            if (dl < 1.0) continue;
            dx /= dl; dz /= dl; ax = -dz; az = dx;              /* across the arm */
            for (ln = 0; ln < 2; ln++) {
                const double d0 = ln ? 650.0 : 250.0, d1 = d0 + 180.0;
                for (d = 0; d < 5 && n + 4 <= 40; d++) {
                    const double a0 = -1400.0 + (double)d * 600.0, a1 = a0 + 380.0;
                    const double cx[4] = { a0, a1, a1, a0 }, cd[4] = { d0, d0, d1, d1 };
                    int q;
                    for (q = 0; q < 4; q++) {
                        px[n] = rx + dx * cd[q] + ax * cx[q]; pz[n] = rz + dz * cd[q] + az * cx[q]; py[n] = ry + 14.0;
                        uu[n] = (q == 1 || q == 2) ? 0.28 : 0.08; vv[n] = (q >= 2) ? 1.0 : 0.0; n++;
                    }
                }
            }
            sn = n / 4;
            moff[(*nmesh)++] = blk->len;
            if (!tg_write_quad_mesh(blk, px, py, pz, uu, vv, n, &sp, &sn, 1)) return 0;
            tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_DECAL, si);   /* MESHTAG: give-way lines */
            /* the MOUTH of a ribbon arm (country, or off the corridor half; a town arm off the main half is a city
             * street with its own kerb corners): two flared corners from the ring's edge into the lane, so the lane
             * opens into the ring instead of butting square against it */
            if ((ch || tg_city_sidewalk_w(bio) <= 0.0) && *nmesh + 2 < maxmesh) {
                const double hw = TD5_TG_LANE_WIDTH, fl = 1800.0, ext = 1500.0;
                double fx[8], fy[8], fz[8], fu[8], fv[8];
                int sp2 = tg_road_page(si), sn2 = 2, sgn, m = 0;
                for (sgn = -1; sgn <= 1; sgn += 2) {   /* a triangle each side, as a quad with a repeated corner */
                    const double c0x = rx + ax * sgn * hw, c0z = rz + az * sgn * hw;
                    fx[m] = c0x; fz[m] = c0z; m++;
                    fx[m] = c0x + ax * sgn * ext; fz[m] = c0z + az * sgn * ext; m++;
                    fx[m] = c0x + dx * fl; fz[m] = c0z + dz * fl; m++;
                    fx[m] = c0x + dx * fl; fz[m] = c0z + dz * fl; m++;
                }
                for (m = 0; m < 8; m++) { fy[m] = ry + 6.0; fu[m] = fx[m] / 3000.0; fv[m] = fz[m] / 3000.0; }
                moff[(*nmesh)++] = blk->len;
                if (!tg_write_quad_mesh(blk, fx, fy, fz, fu, fv, 8, &sp2, &sn2, 1)) return 0;
                tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_BRANCHROAD, si);   /* MESHTAG: arm mouth */
            }
        }
    }
    /* dressing, placed off the middle row: centre, island radius, the entry line */
    dress = td5_env_int("TD5RE_TG_ROUNDABOUT_DRESS", 1, 0, 3);
    if (j == L - 1)
        TD5_LOG_I(LOG_TAG, "trackgen: [ROUNDABOUT] island F=%d dress=%d urbanity=%d real_tex=%d trees so far %ld monuments %ld",
                  f->F, dress, bio->urbanity, tg_real_textures_enabled(), s_ra_trees, s_ra_monuments);
    if (dress > 0) {
        double mmx, mmz, cmx, cmz, ym, ox, oz, r, lx, lz, ll, pj, pj0, pj1;
        if (!tg_ra_edges(nl, fi, L / 2, &mmx, &mmz, &cmx, &cmz, &ym)) return 1;
        ox = (mmx + cmx) * 0.5; oz = (mmz + cmz) * 0.5; r = hypot(cmx - mmx, cmz - mmz) * 0.5;
        lx = nl->v[f->R].x - nl->v[f->F].x; lz = nl->v[f->R].z - nl->v[f->F].z; ll = hypot(lx, lz);
        if (ll < 1.0 || r < 1500.0) return 1;
        lx /= ll; lz /= ll;
        /* this rung's slice of the entry line: between the projections of rows j and j+1 (row midpoints lie on it) */
        {
            double a1, a2, a3, a4, a5;
            tg_ra_edges(nl, fi, j, &a1, &a2, &a3, &a4, &a5);
            pj0 = (((a1 + a3) * 0.5) - nl->v[f->F].x) * lx + (((a2 + a4) * 0.5) - nl->v[f->F].z) * lz;
            tg_ra_edges(nl, fi, j + 1, &a1, &a2, &a3, &a4, &a5);
            pj1 = (((a1 + a3) * 0.5) - nl->v[f->F].x) * lx + (((a2 + a4) * 0.5) - nl->v[f->F].z) * lz;
        }
        if (dress == 3 || (dress == 1 && bio->urbanity >= 2 && r <= 35.0 * TD5_TG_RA_RAW_PER_M)) {
            pj = (ox - nl->v[f->F].x) * lx + (oz - nl->v[f->F].z) * lz;
            if (pj >= pj0 && pj < pj1 && *nmesh + 2 < maxmesh) {
                const double pr = (r * 0.3 < 2600.0) ? r * 0.3 : 2600.0;
                moff[(*nmesh)++] = blk->len;
                if (!tg_emit_box_mesh(blk, ox, ym + kh + 250.0, oz, pr, 250.0, pr, lx, lz,
                                      TD5_TG_PAGE_SIDEWALK, 1500.0, 0xFFFFFFFFu)) return 0;
                tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: monument plinth */
                moff[(*nmesh)++] = blk->len;
                if (!tg_emit_box_mesh(blk, ox, ym + kh + 500.0 + 3000.0, oz, 380.0, 3000.0, 380.0, lx, lz,
                                      TD5_TG_PAGE_SIDEWALK, 1500.0, 0xFFE8E0D0u)) return 0;
                tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: monument */
                s_ra_monuments++;
            }
        } else {   /* trees: the shipped upright pages, or the generator's own tree page without real textures */
            /* rings of trees: 0.72 r, then 0.38 r on islands over 25 m; one tree per ~4500 of ring */
            int ring, t;
            for (ring = 0; ring < 2; ring++) {
                const double rr = r * (ring ? 0.38 : 0.72);
                int nt;
                if (ring == 1 && r < 25.0 * TD5_TG_RA_RAW_PER_M) break;
                nt = (int)(2.0 * TD5_TG_PI * rr / 4500.0);
                if (nt < 3) nt = 3;
                if (nt > 20) nt = 20;
                for (t = 0; t < nt; t++) {
                    const unsigned int hh = (unsigned)(f->F * 2654435761u) ^ (unsigned)((ring * 64 + t) * 40503u);
                    const double an = 2.0 * TD5_TG_PI * ((double)t + 0.5 * ring) / (double)nt;
                    const double tx = ox + cos(an) * rr, tz = oz + sin(an) * rr;
                    const double jit = 1.2 + (double)((hh >> 9) % 41) * 0.01;
                    const int page = tg_real_textures_enabled() ? tg_flora_upright_tree_page(hh >> 13) : TD5_TG_PAGE_TREE;
                    pj = (tx - nl->v[f->F].x) * lx + (tz - nl->v[f->F].z) * lz;
                    if (page < 0 || pj < pj0 || pj >= pj1 || *nmesh + 2 >= maxmesh) continue;
                    moff[(*nmesh)++] = blk->len;
                    if (!tg_emit_billboard_mesh(blk, tx, ym + kh, tz, 1300.0 * jit, 5200.0 * jit, page, 1)) return 0;
                    tg_guard_mark(moff[*nmesh - 1], blk->len, TG_GK_ISLAND, si);   /* MESHTAG: island tree */
                    s_ra_trees++;
                }
            }
        }
    }
    return 1;
}

/* [round F FD feature 4] SIDE ARMS. TD5RE_TG_ROUNDABOUT_ARMS: -1 rolled 2..3 per roundabout (default), 0 none, 1..3.
 * Arm 0 leaves the main half at the middle row, arm 1 the corridor half at the middle row (with the entry and the exit
 * that is a four-way roundabout), arm 2 a quarter round on the half the hash picks. Each runs straight out from the
 * island centre; the network marches it clear of water, steep ground and other roads and lays it as a street. */
int tg_ra_arm_plan(int fi, int a, int *k, int *corr_half)
{
    int n, L;
    unsigned int h;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return 0;
    L = s_forks[fi].len;
    h = (unsigned)s_forks[fi].F * 2654435761u ^ (s_fork_plan_seed * 40503u);
    n = td5_env_int("TD5RE_TG_ROUNDABOUT_ARMS", -1, -1, 3);
    if (n < 0) n = 2 + (int)((h >> 11) & 1u);
    if (a < 0 || a >= n) return 0;
    if (a == 0) { *k = L / 2; *corr_half = 0; }
    else if (a == 1) { *k = L / 2; *corr_half = 1; }
    else { *k = ((h >> 13) & 1u) ? (L * 3) / 4 : L / 4; *corr_half = (int)((h >> 14) & 1u); }
    return 1;
}
int tg_ra_outer_point(const TG_NodeList *nl, int fi, int k, int corr_half, double *x, double *z, double *y,
                      double *ox, double *oz)
{
    const TG_Fork *f;
    const TG_Node *n;
    double mmx, mmz, cmx, cmz, ym, sd;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return 0;
    f = &s_forks[fi];
    if (k < 0 || k > f->len) return 0;
    if (!tg_ra_edges(nl, fi, f->len / 2, &mmx, &mmz, &cmx, &cmz, &ym)) return 0;
    *ox = (mmx + cmx) * 0.5; *oz = (mmz + cmz) * 0.5;
    n = &nl->v[f->F + 1 + k];
    sd = (f->side > 0) ? 1.0 : -1.0;
    *y = n->y;
    if (!corr_half) {   /* main half's outer edge: main shift - side * half width */
        const double ms = -sd * n->width * (1.0 - f->fm) * 0.5, hm = n->width * f->fm * 0.5;
        *x = n->x + n->tz * (ms - sd * hm); *z = n->z - n->tx * (ms - sd * hm);
    } else {            /* corridor's outer edge: its own frame, + side * half width */
        TG_Node t;
        double sh = 0.0;
        const TG_Node *c = tg_fork_corr_node(fi, k, n, &t, &sh);
        const double hb = n->width * tg_fork_br_wscale(fi, k) * 0.5;
        *x = c->x + c->tz * (sh + sd * hb); *z = c->z - c->tx * (sh + sd * hb);
    }
    return 1;
}

/* [round F FD feature 4] the island: centre and radius (half the gap between the inner edges at the middle row) */
int tg_ra_island(const TG_NodeList *nl, int fi, double *ox, double *oz, double *r)
{
    double mmx, mmz, cmx, cmz, ym;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return 0;
    if (!tg_ra_edges(nl, fi, s_forks[fi].len / 2, &mmx, &mmz, &cmx, &cmz, &ym)) return 0;
    *ox = (mmx + cmx) * 0.5; *oz = (mmz + cmz) * 0.5; *r = hypot(cmx - mmx, cmz - mmz) * 0.5;
    return 1;
}

/* [round F FD feature 4] main span si lies in a roundabout and `side` (+1 left) faces its island */
int tg_ra_island_side(int si, double side)
{
    int f;
    for (f = 0; f < s_fork_count; f++)
        if (s_forks[f].kind == TG_FORK_ROUNDABOUT && si >= s_forks[f].F && si <= s_forks[f].R &&
            side * (double)(s_forks[f].side > 0 ? 1 : -1) > 0.0)
            return 1;
    return 0;
}

/* [round F FD feature 4] a built arm leaves main span si on side `side` (+1 left): rails and kerb open there */
int tg_ra_arm_at(int si, double side)
{
    int f, a, k, ch;
    for (f = 0; f < s_fork_count; f++) {
        if (s_forks[f].kind != TG_FORK_ROUNDABOUT || si < s_forks[f].F || si > s_forks[f].R) continue;
        for (a = 0; a < 3 && tg_ra_arm_plan(f, a, &k, &ch); a++) {
            const int msi = s_forks[f].F + 1 + k;
            const double outer = (s_forks[f].side > 0) ? -1.0 : 1.0;   /* the main half's outer side */
            if (ch || s_ra_frame[f].arm_len[a] <= 0.0 || side * outer <= 0.0) continue;
            if (si >= msi - 2 && si <= msi + 2) return 1;
        }
    }
    return 0;
}
/* ... and corridor row k of fork fi (its outer side): the corridor's pavement / verge opens there */
int tg_ra_corr_arm_at(int fi, int k)
{
    int a, ka, ch;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return 0;
    for (a = 0; a < 3 && tg_ra_arm_plan(fi, a, &ka, &ch); a++)
        if (ch && s_ra_frame[fi].arm_len[a] > 0.0 && k >= ka - 1 && k <= ka) return 1;   /* the arm's width + flare */
    return 0;
}

/* [round F FD feature 4] main span si within `pad` spans of a roundabout */
int tg_ra_span_near(int si, int pad)
{
    int f;
    for (f = 0; f < s_fork_count; f++)
        if (s_forks[f].kind == TG_FORK_ROUNDABOUT && si >= s_forks[f].F - pad && si <= s_forks[f].R + pad) return 1;
    return 0;
}

/* [round F FD feature 4 follow-up] the island's real outline for the audit: every second row where the two halves have
 * parted, the main half's inner edge and the corridor's inner edge (verify/ra_island_audit.py builds the polygon) */
void tg_ra_log_outline(const TG_NodeList *nl, int fi)
{
    int k;
    if (fi < 0 || fi >= s_fork_count || s_forks[fi].kind != TG_FORK_ROUNDABOUT) return;
    for (k = 0; k <= s_forks[fi].len; k += 2) {
        double mx, mz, cx, cz, y;
        if (!tg_ra_edges(nl, fi, k, &mx, &mz, &cx, &cz, &y)) continue;
        TD5_LOG_I(LOG_TAG, "trackgen: [ROUNDABOUT] outline F=%d row %d: %.0f %.0f %.0f %.0f", s_forks[fi].F, k, mx, mz, cx, cz);
    }
}
