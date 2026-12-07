/* td5_tg_prefab.c -- auto-track PREFABS: shipped set-piece geometry lifted out
 * of a real TD5 track and stamped beside the generated road (PORT-ONLY).
 *
 * The generator authors everything it places. This module is the exception: the
 * geometry in td5_tg_prefab_data.h is real Moscow architecture, exported by
 * re/tools/td5_geomlib.py prefabs, with its own textures in the
 * TD5_TG_PAGE_LM_BASE page block.
 *
 * TWO PHASES, because placement and emission happen at different times.
 *
 *   DECIDE  tg_landmarks_place (td5_trackgen.c) runs after elevation and before
 *           scenery, walking MERGED biome runs. It calls tg_prefab_add to
 *           record what goes where. It cannot emit: there is no mesh buffer at
 *           that point, and needs_flat can only be judged once elevation is in.
 *   EMIT    tg_scenery_entry walks spans with a live TG_Buf and calls
 *           tg_prefab_emit_span, which drains whatever was recorded for that
 *           span.
 *
 * Placement consumes NO RNG -- every choice is a hash of the build seed and the
 * row's own salt, the same discipline the biome layout and the R21 rolls use.
 * Adding or removing a landmark therefore cannot move the road, which is the
 * property that makes this safe to iterate on.
 *
 * The guard is deliberately left ARMED: prefabs are marked TG_GK_BUILDING, an
 * ordinary scenery kind, so tg_guard_validate_entry will reject one that
 * overlaps the carriageway rather than let it swallow the road. A rejected
 * landmark is a placement bug worth seeing in race.log, not something to
 * silence with an exemption.
 */
#include "td5_trackgen_internal.h"   /* also supplies LOG_TAG */
#include "td5_tg_geo_bld.h"         /* [roam F4a] tg_prefab_write_piece */
#include "td5_tg_world.h"
#include "td5_geo.h"            /* [1014 C] geo track: is a place loaded */
#include "td5_tg_prefab_fill_data.h" /* [round F FE] authored fills (symmetry completion) */

/* One recorded placement. Small and flat: the table is walked once per span
 * during emit, so a linear scan over a handful of entries costs nothing. */
typedef struct {
    int    si;                  /* span that owns the emit */
    int    pf;                  /* index into k_tg_prefabs */
    double ox, oy, oz;          /* world placement */
    double ca, sa;              /* yaw, pre-resolved to cos/sin */
} TG_PrefabPlace;

enum { TG_PREFAB_MAX = 64 };

static TG_PrefabPlace s_pf[TG_PREFAB_MAX];
static int s_pf_n;
static long s_pf_emitted;
/* [ROUND 1012 D2] how many hash-chosen sites were refused for standing in a
 * real square. Reported, because "the landmark moved" and "the landmark never
 * had anywhere to go" are different tracks. */
static int s_pf_plaza_refused;

/* [J7 item 1] "todavia hay edificios que no tienen lados" (Mariano,
 * 2026-10-03). Some of the shipped set pieces in td5_tg_prefab_data.h are OPEN
 * SHELLS: lifted verbatim out of L23, where a piece that only ever faced the
 * road needs no back and no roof. In the original that is invisible. Standing
 * one alone beside a generated road, it is a building you can see straight
 * through, and the MODELS.DAT census found exactly that -- 2 instances of the
 * same prefab open on seed 4172065417, with closed_same_pages=0, i.e. open on
 * EVERY instance rather than in some branch.
 *
 * re/tools/tg_prefab_audit.py measures the table offline and generates
 * td5_tg_prefab_close_data.h: for each open component, the quads that complete
 * its own BOUNDING BOX on the planes it does not already wall, carrying that
 * component's dominant texture page. 7 open components across 5 of the 24
 * prefabs, 25 quads in total. Doing it offline rather than at runtime keeps the
 * analysis (vertex welding, wall clustering) out of the generator entirely and
 * makes the added geometry reviewable as data.
 *
 * The closure is the component's bbox, so a piece whose open part is L-shaped
 * comes out as the enclosing block rather than the L. That is a deliberate
 * trade: it is a slight simplification of the silhouette, and it is the only
 * shape derivable from the piece itself without inventing architecture.
 *
 * TD5RE_TG_PREFAB_CLOSE=0 takes the plain path below and is byte-identical to
 * the build before this change. */
/* [round F FE feature 2] AUTHORED FILLS. re/tools/tg_prefab_fill.py completes the set pieces parked as OPEN
 * (GEO_LANDMARKS.md 6.1) from their OWN symmetry: a face whose mirror / point / quarter-turn image is missing is
 * copied there with the sibling's page, UVs and light, when the copy closes a free edge, stays in the bounding
 * box and covers no existing face. The smallest symmetry set that makes the piece pass the parking rule wins;
 * a piece no set closes gets nothing. td5_tg_prefab_fill_data.h, appended after the J7 quads, one command per
 * face. Only parked pieces carry fills, so a stamped (unparked) piece is unchanged.
 * TD5RE_TG_PREFAB_FILLS=0 drops them. */
static int tg_prefab_fills_on(void) { return td5_env_flag_on("TD5RE_TG_PREFAB_FILLS"); }

/* [round F FE feature 3] the piece's own GROUND PLATE: every face lying within TG_PF_GROUND_EPS of its ground level
 * (k_pfcity_ground, re/tools/tg_prefab_fill.py ground_level: the L23 terrain / plaza plate it was lifted with, darker
 * than a roam lawn) or under it. A piece standing in a park is lowered by that level so the plate meets the lawn,
 * and the plate is dropped (TD5RE_ROAM_SETPIECE_GROUND=1 keeps both as shipped); the strip path never asks. Rebuilt
 * face by face, every command keeping its tris-before-quads order. */
#define TG_PF_GROUND_EPS 172.0f     /* 0.4 m at 430 units/m */
#define TG_PF_TERRAIN_H  645.0f     /* 1.5 m: a sloped face of a plate page this low is plate */
/* [round G GC item 4] with a set piece in EVERY park the leftovers of the L23 ground showed: every L23 grass page is
 * Moscow's dark grass (pages 14-17, 36/37 the tree-shadow grass, 48/49), and the faces the plate rule keeps (a page it
 * did not see in the plate, a bank higher than TG_PF_TERRAIN_H) drew as dark sheared patches on the roam lawn (lm02,
 * lm03). In a park the lawn is the ground, so every near-horizontal face (|normal y| > 0.7) whose top is within
 * TG_PF_FLAT_H of the ground level goes too (TD5RE_ROAM_SETPIECE_FLAT_DROP=0: not). Of the roam pool only lm02 and lm03
 * have such faces (scratchpad pf_faces.py over lm00/01/02/03/11/17/20). */
#define TG_PF_FLAT_H 1075.0f        /* 2.5 m */
/* [round G GC item 4] commands a park drops by hand: lm03's boundary wall (page 45, cmds 7 + 14: two long thin quads
 * standing 1.3 m up on the L23 terrain, west of the church, detached once the plate is gone) */
static int tg_prefab_park_drop_cmd(const char *name, int c)
{
    if (!td5_env_flag_on("TD5RE_ROAM_SETPIECE_HAND_DROP")) return 0;
    return strcmp(name, "L23.lm03") == 0 && (c == 7 || c == 14);
}
static int tg_prefab_drop_ground(float *v, unsigned int *lgt, unsigned short *cmd, int *nv_io, int *ncmd_io, float level,
                                 const char *name, int ncmd_orig)
{
    const int flat = td5_env_flag_on("TD5RE_ROAM_SETPIECE_FLAT_DROP");
    const float vmin = level - TG_PF_GROUND_EPS;
    int c, ncmd = *ncmd_io, rd = 0, wr = 0, nc = 0, dropped = 0;
    unsigned char terrain[256];
    /* the TERRAIN pages: those the plate itself uses. A non-vertical face on one of them up to TG_PF_TERRAIN_H over the
     * level is the same plate, sloped (lm03's bank: page 14/15 faces rising 1.26 m) */
    memset(terrain, 0, sizeof terrain);
    for (c = 0; c < ncmd; c++) {
        const int nt = cmd[c * 3 + 1], nq = cmd[c * 3 + 2];
        int f;
        for (f = 0; f < nt + nq; f++) {
            const int n = f < nt ? 3 : 4;
            int k, ground = 1;
            for (k = 0; k < n && ground; k++) if (v[(rd + k) * 5 + 1] > level + TG_PF_GROUND_EPS) ground = 0;
            if (ground) terrain[cmd[c * 3 + 0] & 0xFF] = 1;
            rd += n;
        }
    }
    rd = 0;
    for (c = 0; c < ncmd; c++) {
        const int nt = cmd[c * 3 + 1], nq = cmd[c * 3 + 2];
        int kt = 0, kq = 0, f;
        for (f = 0; f < nt + nq; f++) {
            const int n = f < nt ? 3 : 4;
            int k, ground = 1;
            for (k = 0; k < n && ground; k++) {
                const float y = v[(rd + k) * 5 + 1];
                if (y > level + TG_PF_GROUND_EPS) ground = 0;
            }
            if (!ground && c < ncmd_orig && tg_prefab_park_drop_cmd(name, c)) ground = 1;   /* [round G GC item 4] */
            if (!ground && flat) {   /* [round G GC item 4] a flat face near the ground: the lawn replaces it */
                const float *a = &v[rd * 5], *b = &v[(rd + 1) * 5], *q = &v[(rd + 2) * 5];
                const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
                const float wx = q[0] - a[0], wy = q[1] - a[1], wz = q[2] - a[2];
                const float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
                const float L = sqrtf(nx * nx + ny * ny + nz * nz);
                int low = 1;
                for (k = 0; k < n && low; k++) if (v[(rd + k) * 5 + 1] > level + TG_PF_FLAT_H) low = 0;
                if (low && L > 1e-6f && fabsf(ny) > 0.7f * L) ground = 1;
            }
            if (!ground && terrain[cmd[c * 3 + 0] & 0xFF]) {
                const float *a = &v[rd * 5], *b = &v[(rd + 1) * 5], *q = &v[(rd + 2) * 5];
                const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
                const float wx = q[0] - a[0], wy = q[1] - a[1], wz = q[2] - a[2];
                const float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
                const float L = sqrtf(nx * nx + ny * ny + nz * nz);
                int low = 1;
                for (k = 0; k < n && low; k++) if (v[(rd + k) * 5 + 1] > level + TG_PF_TERRAIN_H) low = 0;
                if (low && L > 1e-6f && fabsf(ny) > 0.2f * L) ground = 1;     /* not a wall: the plate, sloped */
            }
            if (ground) dropped++;
            else {
                if (wr != rd) {
                    memmove(&v[wr * 5], &v[rd * 5], (size_t)n * 5 * sizeof(float));
                    memmove(&lgt[wr], &lgt[rd], (size_t)n * sizeof(unsigned int));
                }
                wr += n;
                if (f < nt) kt++; else kq++;
            }
            rd += n;
        }
        if (kt + kq > 0) {
            cmd[nc * 3 + 0] = cmd[c * 3 + 0];
            cmd[nc * 3 + 1] = (unsigned short)kt;
            cmd[nc * 3 + 2] = (unsigned short)kq;
            nc++;
        }
    }
    (void)vmin;
    *nv_io = wr;
    *ncmd_io = nc;
    return dropped;
}


/* ============================================================================
 * SECTION: landmark page SLOTS ([round F FD feature 6])
 * ========================================================================== */
/* The TD5_TG_LM_PAGES landmark pages are SLOTS. Identity (the default, and what free roam and the geo track
 * always use): slot i holds pool page i, so the block is exactly what it always was. A custom map (the auto
 * track with TD5RE_TG_SETPIECES on) starts with only the FIXED slots filled and admits pieces while their pages
 * fit. Set before the scenery writes a piece and before the pages are emitted, read-only afterwards (the roam
 * stream workers only ever read it). */
static int   s_slot_custom;
static short s_slot_pool[TD5_TG_LM_PAGES];          /* slot -> pool page, -1 empty */
static short s_pool_slot[TD5_TG_PREFAB_PAGES];      /* pool page -> slot, -1 none  */
static const unsigned char k_lmfix[TD5_TG_LMFIX_N] = {
    TD5_TG_LMFIX_STONE_GABLE, TD5_TG_LMFIX_SLATE, TD5_TG_LMFIX_PLASTER, TD5_TG_LMFIX_PALACE,
    TD5_TG_LMFIX_BRICK, TD5_TG_LMFIX_STONE, TD5_TG_LMFIX_STONE_GREY,
};

void tg_lmslot_identity(void) { s_slot_custom = 0; }
int  tg_lmslot_is_custom(void) { return s_slot_custom; }

int tg_lmslot_pool_of(int slot)
{
    if (slot < 0 || slot >= TD5_TG_LM_PAGES) return -1;
    if (!s_slot_custom) return slot < TD5_TG_PREFAB_PAGES ? slot : -1;
    return s_slot_pool[slot];
}

int tg_lmslot_of(int pool)
{
    if (pool < 0 || pool >= TD5_TG_PREFAB_PAGES) return -1;
    if (!s_slot_custom) return pool < TD5_TG_LM_PAGES ? pool : -1;
    return s_pool_slot[pool];
}

void tg_lmslot_begin(void)
{
    int i;
    s_slot_custom = 1;
    for (i = 0; i < TD5_TG_LM_PAGES; i++) s_slot_pool[i] = -1;
    for (i = 0; i < TD5_TG_PREFAB_PAGES; i++) s_pool_slot[i] = -1;
    for (i = 0; i < TD5_TG_LMFIX_N; i++) {
        s_slot_pool[k_lmfix[i]] = (short)k_lmfix[i];
        s_pool_slot[k_lmfix[i]] = (short)k_lmfix[i];
    }
}

int tg_lmslot_used(void)
{
    int i, n = 0;
    for (i = 0; i < TD5_TG_LM_PAGES; i++) n += tg_lmslot_pool_of(i) >= 0;
    return n;
}

int tg_pool_src(int pool, int *level, int *page)
{
    if (pool < 0 || pool >= TD5_TG_PREFAB_PAGES) return 0;
    if (level) *level = (int)k_tg_pool_src[pool][0];
    if (page)  *page  = (int)k_tg_pool_src[pool][1];
    return 1;
}

/* ============================================================================
 * [round G GC2 item 8] ROAM EXTRA PAGES: set pieces from other levels and the generator in the free-roam parks.
 * The roam host keeps the identity map (level023's pool pages in the landmark block, so nothing roam already wears
 * moves). Its TEXTURES.DAT gets up to TD5_TG_ROAM_EXTRA_MAX more pages appended after TD5_TG_PAGE_COUNT (roam never
 * writes mast-arm street plates there: its own plate atlas starts at TD5_TG_PAGE_COUNT + TD5_TG_MASTARM_PAGES_MAX),
 * holding the other pool pages of the pieces named in TD5RE_ROAM_SETPIECE_EXTRA (comma list of k_tg_prefabs names,
 * in order; a piece is admitted only when all its pages fit; "none" = none). Strip builds never see the map: it is
 * read only by the roam park pool (tg_prefab_city_ok) and by the mesh writer for a page the identity map lacks.
 * Built once on the main thread (tg_roam_extra_init: the roam host prepare, the scenery dev CLI) before any worker
 * reads it. */
#define TD5_TG_ROAM_EXTRA_MAX TD5_TG_MASTARM_PAGES_MAX
/* [round G GC2 item 8] the six the orchestrator read in frames and let in (2026-12-07): L4.lm08 (12 pages, an open
 * side face) and L6.lm08 (a plain townhouse block) stay out. 24 of the 32 pages. */
static const char *k_roam_extra_default = "B.chapel,B.watertower,B.windmill,L10.lm05,L16.lm02,L17.lm13";
static int           s_rx_init, s_rx_n;
static short         s_rx_pool[TD5_TG_ROAM_EXTRA_MAX];        /* extra page j -> pool page        */
static short         s_rx_of[TD5_TG_PREFAB_PAGES];            /* pool page -> extra page j, -1    */
static unsigned char s_rx_piece[TD5_TG_PREFAB_N];             /* 1 = the piece's pages all mapped */
static int sp_piece_pages(int pf, short *out, int cap);

void tg_roam_extra_init(void)
{
    const char *list;
    char buf[512];
    char *tok, *ctx = NULL;
    int i;
    if (s_rx_init) return;
    s_rx_n = 0;
    for (i = 0; i < TD5_TG_PREFAB_PAGES; i++) s_rx_of[i] = -1;
    memset(s_rx_piece, 0, sizeof s_rx_piece);
    list = getenv("TD5RE_ROAM_SETPIECE_EXTRA");
    if (!list || !*list) list = k_roam_extra_default;
    snprintf(buf, sizeof buf, "%s", list);
    for (tok = strtok_s(buf, ", ", &ctx); tok; tok = strtok_s(NULL, ", ", &ctx)) {
        short pg[128];
        int pf = -1, n, need = 0, k;
        if (strcmp(tok, "none") == 0) break;
        for (i = 0; i < TD5_TG_PREFAB_N; i++) if (strcmp(k_tg_prefabs[i].name, tok) == 0) { pf = i; break; }
        if (pf < 0) { TD5_LOG_W(LOG_TAG, "[ROAM EXTRA] '%s' is not a prefab name", tok); continue; }
        n = sp_piece_pages(pf, pg, 128);
        for (k = 0; k < n; k++) if (pg[k] >= TD5_TG_LM_PAGES && pg[k] < TD5_TG_PREFAB_PAGES && s_rx_of[pg[k]] < 0) need++;
        if (s_rx_n + need > TD5_TG_ROAM_EXTRA_MAX) {
            TD5_LOG_W(LOG_TAG, "[ROAM EXTRA] %s needs %d more page(s), %d of %d used: left out", tok, need, s_rx_n,
                      TD5_TG_ROAM_EXTRA_MAX);
            continue;
        }
        for (k = 0; k < n; k++)
            if (pg[k] >= TD5_TG_LM_PAGES && pg[k] < TD5_TG_PREFAB_PAGES && s_rx_of[pg[k]] < 0) {
                s_rx_pool[s_rx_n] = pg[k];
                s_rx_of[pg[k]] = (short)s_rx_n++;
            }
        s_rx_piece[pf] = 1;
        TD5_LOG_I(LOG_TAG, "[ROAM EXTRA] %s admitted (%d new page(s), %d of %d used)", tok, need, s_rx_n, TD5_TG_ROAM_EXTRA_MAX);
    }
    s_rx_init = 1;
}

int tg_roam_extra_count(void) { return s_rx_init ? s_rx_n : 0; }
int tg_roam_extra_pool(int j) { return (s_rx_init && j >= 0 && j < s_rx_n) ? s_rx_pool[j] : -1; }
static int tg_roam_extra_piece(int pf) { return s_rx_init && pf >= 0 && pf < TD5_TG_PREFAB_N && s_rx_piece[pf]; }

/* Every prefab mesh goes through here: each command names a POOL page, written as its SLOT. A page with no slot
 * means the piece was never admitted: nothing is written (and that is logged once, it is a placement bug). In
 * identity mode a level023 page maps to itself, so the call is the one it always was, byte for byte. */
static int tg_prefab_mesh_slotted(TG_Buf *blk, const float *v, const unsigned int *l, int nv,
                                  const unsigned short *c, int ncmd, double ox, double oy, double oz,
                                  double ca, double sa)
{
    unsigned short cm[(64 + 32 + 64) * 3];
    int i;
    if (ncmd <= 0 || ncmd > (int)(sizeof(cm) / sizeof(cm[0]) / 3)) return 1;
    for (i = 0; i < ncmd; i++) {
        int sl = tg_lmslot_of((int)c[i * 3]);
        if (sl < 0 && !s_slot_custom && s_rx_init && (int)c[i * 3] < TD5_TG_PREFAB_PAGES && s_rx_of[c[i * 3]] >= 0)
            sl = TD5_TG_PAGE_COUNT + s_rx_of[c[i * 3]] - TD5_TG_PAGE_LM_BASE;   /* [round G GC2 item 8] roam extra page */
        if (sl < 0) {
            static int s_warned;
            if (!s_warned) { s_warned = 1; TD5_LOG_W(LOG_TAG, "[SETPIECE] a piece names pool page %d with no slot: not written", (int)c[i * 3]); }
            return 1;
        }
        cm[i * 3 + 0] = (unsigned short)sl;
        cm[i * 3 + 1] = c[i * 3 + 1];
        cm[i * 3 + 2] = c[i * 3 + 2];
    }
    return tg_write_prefab_mesh(blk, v, l, nv, cm, ncmd, TD5_TG_PAGE_LM_BASE, ox, oy, oz, ca, sa);
}

static int tg_prefab_write_ex(TG_Buf *blk, const TG_PrefabDef *d, int pf,
                              double ox, double oy, double oz,
                              double ca, double sa, int drop_ground);

static int tg_prefab_write(TG_Buf *blk, const TG_PrefabDef *d, int pf,
                           double ox, double oy, double oz,
                           double ca, double sa)
{
    return tg_prefab_write_ex(blk, d, pf, ox, oy, oz, ca, sa, 0);
}

static int tg_prefab_write_ex(TG_Buf *blk, const TG_PrefabDef *d, int pf,
                              double ox, double oy, double oz,
                              double ca, double sa, int drop_ground)
{
    /* Big enough for the largest prefab (lm00, 975 verts) plus the most
     * closing quads any one piece takes (lm15, 8 -> 32 verts) plus its authored
     * fills (lm00, 44 faces -> 176 verts). */
    /* [roam F4a] automatic, not static: the roam stream worker writes set pieces
     * too, and every element read below is written first */
    float        v[(1024 + 256) * 5];
    unsigned int lgt[1024 + 256];
    unsigned short cmd[(64 + 32 + 64) * 3];
    int nq, first, i, k, nv, ncmd, ff = 0, fn = 0;

    if (pf >= 0 && pf < TD5_TG_PREFAB_N && tg_prefab_fills_on()) {
        ff = (int)k_pffill[pf][0];
        fn = (int)k_pffill[pf][1];
    }
    if (pf < 0 || pf >= TD5_TG_PREFAB_N
        || (!td5_env_flag_on("TD5RE_TG_PREFAB_CLOSE") && fn <= 0 && !drop_ground))
        return tg_prefab_mesh_slotted(blk, d->v, d->l, d->nv, d->c, d->ncmd, ox, oy, oz, ca, sa);

    first = (int)k_pfclose[pf][0];
    nq    = td5_env_flag_on("TD5RE_TG_PREFAB_CLOSE") ? (int)k_pfclose[pf][1] : 0;
    if ((nq <= 0 && fn <= 0 && !drop_ground)
        || d->nv + nq * 4 + fn * 4 > (int)(sizeof(lgt) / sizeof(lgt[0]))
        || d->ncmd + nq + fn > (int)(sizeof(cmd) / sizeof(cmd[0]) / 3))
        return tg_prefab_mesh_slotted(blk, d->v, d->l, d->nv, d->c, d->ncmd, ox, oy, oz, ca, sa);

    /* The prefab first, UNCHANGED, so the closure can only ever add faces. */
    memcpy(v, d->v, (size_t)d->nv * 5 * sizeof(float));
    memcpy(lgt, d->l, (size_t)d->nv * sizeof(unsigned int));
    memcpy(cmd, d->c, (size_t)d->ncmd * 3 * sizeof(unsigned short));
    nv = d->nv;
    ncmd = d->ncmd;

    for (i = 0; i < nq; i++) {
        const TG_PrefabCloseQuad *q = &k_pfclose_quads[first + i];
        for (k = 0; k < 20; k++) v[nv * 5 + k] = q->v[k];
        /* 0xFFA0A0A0 is the dominant baked value across this corpus, so a
         * closing wall sits at the same brightness as the piece it closes
         * instead of flaring white next to it. */
        for (k = 0; k < 4; k++) lgt[nv + k] = 0xFFA0A0A0u;
        cmd[ncmd * 3 + 0] = q->page_local;
        cmd[ncmd * 3 + 1] = 0;            /* triangles */
        cmd[ncmd * 3 + 2] = 1;            /* quads     */
        nv += 4;
        ncmd++;
    }
    if (fn > 0)                           /* once per stamped piece, at build time */
        TD5_LOG_I(LOG_TAG, "[PREFAB FILL] %s: %d authored fill face(s) (TD5RE_TG_PREFAB_FILLS)", d->name, fn);
    for (i = 0; i < fn; i++) {            /* [round F FE] the authored fills, a command each */
        const TG_PrefabFillFace *f = &k_pffill_faces[ff + i];
        const int n = f->nv == 3 ? 3 : 4;
        for (k = 0; k < n * 5; k++) v[nv * 5 + k] = f->v[k];
        for (k = 0; k < n; k++) lgt[nv + k] = f->l[k];
        cmd[ncmd * 3 + 0] = f->page_local;
        cmd[ncmd * 3 + 1] = (unsigned short)(n == 3);   /* triangles */
        cmd[ncmd * 3 + 2] = (unsigned short)(n == 4);   /* quads     */
        nv += n;
        ncmd++;
    }
    if (drop_ground) tg_prefab_drop_ground(v, lgt, cmd, &nv, &ncmd, k_pfcity_ground[pf], d->name, d->ncmd);
    if (nv <= 0 || ncmd <= 0) return 1;
    return tg_prefab_mesh_slotted(blk, v, lgt, nv, cmd, ncmd, ox, oy, oz, ca, sa);
}

/* Per-BUILD, exactly like tg_acct_reset and the R12 flora ledgers: a second
 * generation in the same process must not inherit the first one's placements.
 * That is the R9 water-table crash class (stale gen-1 span indices read against
 * a shorter gen-2 track), so this is not a theoretical tidy-up. */
void tg_prefab_reset(void)
{
    s_pf_n = 0;
    s_pf_emitted = 0;
    s_pf_plaza_refused = 0;
}

int tg_prefab_count(void) { return s_pf_n; }

int tg_prefab_add(int si, int pf, double ox, double oy, double oz, double yaw_c,
                  double yaw_s)
{
    if (s_pf_n >= TG_PREFAB_MAX) return 0;
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return 0;
    s_pf[s_pf_n].si = si;
    s_pf[s_pf_n].pf = pf;
    s_pf[s_pf_n].ox = ox;
    s_pf[s_pf_n].oy = oy;
    s_pf[s_pf_n].oz = oz;
    s_pf[s_pf_n].ca = yaw_c;
    s_pf[s_pf_n].sa = yaw_s;
    s_pf_n++;
    return 1;
}

/* Footprint half-extent ACROSS the road, i.e. along the prefab's local Z, which
 * tg_prefab_place aligns with the road normal. Used to set the standoff so the
 * near face lands on the clearance line rather than the centre doing. */
double tg_prefab_half_width(int pf)
{
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return 0.0;
    return k_tg_prefabs[pf].fx * 0.5;
}

double tg_prefab_half_depth(int pf)
{
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return 0.0;
    return k_tg_prefabs[pf].fz * 0.5;
}

const char *tg_prefab_name(int pf)
{
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return "?";
    return k_tg_prefabs[pf].name;
}

/* [GEO PHASE 5] The BIGGEST set piece that fits inside a given footprint,
 * with `salt` deciding between equally good candidates.
 *
 * WHY "FITS INSIDE" IS THE RULE. The geo landmark fallback stamps one of
 * these on a real OSM footprint that has already been nudged clear of the
 * carriageway (td5_tg_city.c tg_geo_emit_one). If the piece stays inside that
 * footprint it inherits the clearance for free, and the question "can the
 * fallback land on the road" is answered by construction rather than by a
 * second standoff calculation that could disagree with the first.
 *
 * Biggest-that-fits, because a 9 m set piece rattling around inside a 40 m
 * civic block reads as a model on a car park. `salt` is a hash of the OSM way
 * id at the call site, so two similar footprints do not both get lm00 -- and
 * it is a hash, not a draw, so the standing no-RNG rule holds.
 *
 * Returns -1 when nothing fits, which is an ordinary answer: the caller then
 * extrudes the real footprint as it always did. */
/* [J7] Is this set piece selectable at all?
 *
 * Four of the five open prefabs are closed by td5_tg_prefab_close_data.h. The
 * fifth, lm12, cannot be: its open island spans 21.7 x 17.8 m while the walls
 * inside it span only 5.5 x 14.2 m, so a box drawn from either extent lands in
 * open air rather than against the architecture. Rendering the emitted mesh
 * confirmed it -- the closure buried the piece at one yaw and stood in front of
 * its detailed face at another, which is worse than the hole it was closing.
 *
 * So lm12 is not closed, it is withdrawn, and tg_prefab_fit's documented
 * "nothing fits" answer takes over: the caller extrudes the real footprint, as
 * it did before any prefab existed. One piece of 24. */
/* [ROUND 1014 D5] PARKED set pieces: withdrawn from the selectable pool by an
 * explicit decision, with the assets and the generated data left on disk so a
 * piece can come back by deleting its row here.
 *
 * Distinct from k_pfclose_exclude above: that table is GENERATED by
 * re/tools/tg_prefab_audit.py from a measurement ("cannot be closed soundly")
 * and is rewritten wholesale on every audit run, so a hand decision stored in
 * it would be lost the next time the audit ran. This one is hand-owned.
 *
 *   L23.lm17  327 verts / 16 cmds / 11625 x 17883 raw. Mariano, round 1014
 *             (free-cam pick "level091 L91 e15 s15 building p608+693+609+694
 *             +611+589 pos 74996,10659,-52853 r13841 v327 c16"): "its geometry
 *             is incomplete and we'll reimplement it later". The pick's pages
 *             are lm17's local pages 49/134/50/52/135/30/31 + LM_BASE 559.
 *             Parked from BOTH users of the pool -- the geo footprint fallback
 *             (tg_prefab_fit) and the synthetic landmark table's named row 17
 *             (tg_landmarks_place) -- because the geometry is incomplete
 *             wherever it stands. Recorded in docs/plans/GEO_LANDMARKS.md.
 *
 * TD5RE_TG_PREFAB_PARK=0 un-parks everything, for an A/B or to look at a piece
 * while it is being reworked. The TD5RE_ prefix feeds the build-stamp env hash,
 * so flipping it regenerates instead of reusing a cached level. */
static const unsigned char k_pf_parked[TD5_TG_PREFAB_N] = {
    [17] = 1,   /* L23.lm17 -- round 1014, Mariano's pick                           */
    [2]  = 1,   /* L23.lm02 -- round 1021 C item 13, Mariano's pick (456 v / 42 cmds, local
                 * pages 18 + 30..35 = 577 591..594 589 + LM_BASE): "this geometry should not
                 * be here, and it's incomplete, don't put it in the pool". The round 1015
                 * audit passed it (1 tall free end, rule was >= 2); 11 free wall ends hang
                 * 50.0 m of wall in the air in total, see DANGLE_H_M in
                 * verify/r1015c_prefab_audit.py                                         */
    [5]  = 1,   /* L23.lm05 -- round 1015 C item 8, Mariano's pick (311 v / 18 cmds,
                 * local pages 55..60 + LM_BASE = 614..619): free-standing wall
                 * sheets and an unroofed ring tower                                */
};

/* [ROUND 1015 C item 8] "audit EVERY prefab in the landmark/set-piece pools for
 * open geometry". verify/r1015c_prefab_audit.py, rule and the full table in
 * docs/plans/GEO_LANDMARKS.md section 1: a piece is OPEN when >= 2 building-height
 * (>= 6 m) wall edges end free in the air on the EFFECTIVE geometry (the shipped
 * faces + the J7 closing quads). These are the pieces the audit finds open that
 * Mariano did not name; kept in their own table so one knob
 * (TD5RE_TG_PREFAB_PARK_AUDIT=0) takes them back out of the parked set while his
 * two named pieces stay parked. */
static const unsigned char k_pf_parked_audit[TD5_TG_PREFAB_N] = {
    [0]  = 1,   /* L23.lm00 */
    [6]  = 1,   /* L23.lm06 */
    [8]  = 1,   /* L23.lm08 */
    [9]  = 1,   /* L23.lm09 */
    [13] = 1,   /* L23.lm13 */
    [14] = 1,   /* L23.lm14 */
    [16] = 1,   /* L23.lm16 */
    [18] = 1,   /* L23.lm18 */
    [19] = 1,   /* L23.lm19 */
    [21] = 1,   /* L23.lm21 */
    [22] = 1,   /* L23.lm22 */
    [23] = 1,   /* L23.lm23 */
};

int tg_prefab_in_identity(int pf);

static int tg_prefab_usable_ex(int i, int roam_extra)
{
    if (i < 0 || i >= TD5_TG_PREFAB_N) return 0;
    /* [round F FD feature 6] a piece from another level has pages only a custom slot map gives it
     * [round G GC2 item 8] ...or, in a free-roam park, the roam extra page block */
    if (!s_slot_custom && !tg_prefab_in_identity(i) && !(roam_extra && tg_roam_extra_piece(i))) return 0;
    /* [ROUND 1021 C item 13] lm02 has its own un-park knob so the round can be A/B'd against master. */
    if (k_pf_parked[i] && td5_env_flag_on("TD5RE_TG_PREFAB_PARK") &&
        (i != 2 || td5_env_flag_on("TD5RE_TG_PREFAB_PARK_1021"))) return 0;
    if (k_pf_parked_audit[i] && td5_env_flag_on("TD5RE_TG_PREFAB_PARK")
        && td5_env_flag_on("TD5RE_TG_PREFAB_PARK_AUDIT")) return 0;
    if (!td5_env_flag_on("TD5RE_TG_PREFAB_CLOSE")) return 1;
    return !k_pfclose_exclude[i];
}

int tg_prefab_usable(int i) { return tg_prefab_usable_ex(i, 0); }

int tg_prefab_fit(double fx_max, double fz_max, unsigned int salt)
{
    int i, best = -1, nfit = 0, pick;
    double best_area = 0.0;

    if (!(fx_max > 0.0) || !(fz_max > 0.0)) return -1;
    for (i = 0; i < TD5_TG_PREFAB_N; i++) {
        const double fx = k_tg_prefabs[i].fx, fz = k_tg_prefabs[i].fz;
        if (!tg_prefab_usable(i)) continue;
        if (!(fx > 0.0) || !(fz > 0.0)) continue;
        if (fx > fx_max || fz > fz_max) continue;
        if (fx * fz > best_area) best_area = fx * fz;
        nfit++;
    }
    if (nfit == 0 || !(best_area > 0.0)) return -1;
    /* Everything within 25% of the best area is "as good"; the salt chooses
     * among them so the same civic block does not always draw the same piece. */
    nfit = 0;
    for (i = 0; i < TD5_TG_PREFAB_N; i++) {
        const double a = (double)k_tg_prefabs[i].fx * k_tg_prefabs[i].fz;
        if (!tg_prefab_usable(i)) continue;
        if (k_tg_prefabs[i].fx > fx_max || k_tg_prefabs[i].fz > fz_max) continue;
        if (a >= best_area * 0.75) nfit++;
    }
    pick = (int)(salt % (unsigned)(nfit > 0 ? nfit : 1));
    for (i = 0; i < TD5_TG_PREFAB_N; i++) {
        const double a = (double)k_tg_prefabs[i].fx * k_tg_prefabs[i].fz;
        if (!tg_prefab_usable(i)) continue;
        if (k_tg_prefabs[i].fx > fx_max || k_tg_prefabs[i].fz > fz_max) continue;
        if (a < best_area * 0.75) continue;
        best = i;
        if (pick-- <= 0) break;
    }
    return best;
}

/* Write ONE set piece straight into a live scenery buffer, no DECIDE phase.
 *
 * The two-phase table above exists because tg_landmarks_place runs before any
 * mesh buffer does; the geo fallback runs INSIDE the scenery loop with a buffer
 * already in hand, and its site comes from a footprint rather than from a
 * standoff, so it has nothing to defer. The caller owns moff/nmesh/guard
 * bookkeeping exactly as it does for a footprint it extrudes itself. */
int tg_prefab_write_at(TG_Buf *blk, int pf, double ox, double oy, double oz,
                       double ca, double sa)
{
    if (!blk || pf < 0 || pf >= TD5_TG_PREFAB_N) return 1;
    if (!tg_prefab_write_piece(blk, pf, ox, oy, oz, ca, sa))
        return 0;
    s_pf_emitted++;
    return 1;
}

/* [roam F4a] the same write with no counter: safe on the roam stream worker */
/* [round F FE feature 3] the FREE ROAM city pool: a piece that passes the parking audit (GEO_LANDMARKS.md 6.1)
 * with what the generator stamps -- one usable today, or one the authored fills close (k_pffill). The strip's
 * parking tables stay as they are, so the synthetic track does not move. */
int tg_prefab_city_ok(int pf)
{
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return 0;
    if (tg_roam_extra_piece(pf)) {
        /* [round G GC2 item 8] a piece named in TD5RE_ROAM_SETPIECE_EXTRA: the list is the curation (each one was looked
         * at standing in a park), so the standalone heuristic does not apply; it must still pass the parking audit */
        return tg_prefab_usable_ex(pf, 1) || (k_pffill[pf][1] > 0 && tg_prefab_fills_on() && !k_pfclose_exclude[pf]);
    }
    if (!tg_prefab_in_identity(pf)) return 0;     /* [round F FD feature 6] free roam: level023's pages only */
    /* standing ALONE in a park needs more than a closed shell: a facade sheet or a block that floated on an L23
     * building reads as broken in the open (round F FE frames: lm10, lm04, lm15); TD5RE_ROAM_SETPIECE_STANDALONE=0
     * drops this test */
    if (td5_env_flag_on("TD5RE_ROAM_SETPIECE_STANDALONE") && !k_pfcity_ok[pf]) return 0;
    /* [round G GC item 4] L23.lm02 is a fragment on its own: 140 m2 of plain grey gradient wall (its page 32 is that, not a
     * missing texture), dark glass panels up top, a fence and dark grass. Out of the park pool
     * (TD5RE_ROAM_SETPIECE_KEEP_LM02=1 keeps it) */
    if (strcmp(k_tg_prefabs[pf].name, "L23.lm02") == 0 && !td5_env_int("TD5RE_ROAM_SETPIECE_KEEP_LM02", 0, 0, 1)) return 0;
    if (tg_prefab_usable(pf)) return 1;
    return k_pffill[pf][1] > 0 && tg_prefab_fills_on() && !k_pfclose_exclude[pf];
}

int tg_prefab_write_piece(TG_Buf *blk, int pf, double ox, double oy, double oz,
                          double ca, double sa)
{
    if (!blk || pf < 0 || pf >= TD5_TG_PREFAB_N) return 1;
    return tg_prefab_write(blk, &k_tg_prefabs[pf], pf, ox, oy, oz, ca, sa);
}

int tg_prefab_write_piece_park(TG_Buf *blk, int pf, double ox, double oy, double oz,
                               double ca, double sa)
{
    if (!blk || pf < 0 || pf >= TD5_TG_PREFAB_N) return 1;
    const int drop = !td5_env_flag_off("TD5RE_ROAM_SETPIECE_GROUND");
    /* lowered by its ground level: the plate meets the lawn, the foundations go under it */
    return tg_prefab_write_ex(blk, &k_tg_prefabs[pf], pf, ox, drop ? oy - (double)k_pfcity_ground[pf] : oy, oz, ca, sa, drop);
}

/* Drain every placement recorded for span si into this entry's mesh buffer.
 * Mirrors the surrounding loop's contract: record the offset in moff BEFORE
 * appending, keep moff ascending, and guard-mark the byte range just written. */
int tg_prefab_emit_span(int si, TG_Buf *meshes, size_t *moff, int *nmesh,
                        int entry)
{
    int i, ok = 1;

    if (!meshes || !moff || !nmesh) return 1;
    for (i = 0; i < s_pf_n && ok; i++) {
        const TG_PrefabDef *d;
        size_t m0;
        if (s_pf[i].si != si) continue;
        if (*nmesh >= TG_MAX_MESHES_PER_ENTRY) break;
        d = &k_tg_prefabs[s_pf[i].pf];
        m0 = meshes->len;
        moff[*nmesh] = m0;
        ok = tg_prefab_write(meshes, d, s_pf[i].pf,
                             s_pf[i].ox, s_pf[i].oy, s_pf[i].oz,
                             s_pf[i].ca, s_pf[i].sa);
        if (!ok) {
            /* tg_write_prefab_mesh only fails its own cursor check, which means
             * the two generated headers disagree. Say so loudly: silently
             * skipping would leave a landmark missing with no explanation. */
            TD5_LOG_E(LOG_TAG, "trackgen: [PREFAB] %s REFUSED at span %d -- its "
                      "commands do not account for %d vertices; regenerate "
                      "td5_tg_prefab_data.h", d->name, si, d->nv);
            break;
        }
        tg_guard_mark(m0, meshes->len, TG_GK_BUILDING, si);
        tg_meshtag_set(entry, *nmesh, TG_GK_BUILDING);
        (*nmesh)++;
        s_pf_emitted++;
    }
    return ok;
}

void tg_prefab_report(void)
{
    int i;
    TD5_LOG_I(LOG_TAG, "trackgen: [PREFAB] %d placed, %ld emitted (of %d "
              "available set pieces), %d site(s) refused for standing in a "
              "real square", s_pf_n,
              s_pf_emitted, TD5_TG_PREFAB_N, s_pf_plaza_refused);
    /* Name them. A bare count cannot distinguish "six plazas" from "four
     * landmarks and two plazas", and those are very different tracks. */
    for (i = 0; i < s_pf_n; i++) {
        const TG_PrefabDef *d = &k_tg_prefabs[s_pf[i].pf];
        TD5_LOG_I(LOG_TAG, "trackgen:   [PREFAB] span %4d  %-16s %d verts, "
                  "%d cmds, %.0fx%.0f h=%.0f at (%.0f,%.0f,%.0f)",
                  s_pf[i].si, d->name, d->nv, d->ncmd, d->fx, d->fz, d->height,
                  s_pf[i].ox, s_pf[i].oy, s_pf[i].oz);
    }
}

/* Resolve one landmark row to a world placement beside the road.
 *
 * Returns 0 when the span is unusable, which is a normal outcome rather than an
 * error: the caller tries a bounded number of hash-chosen spans in the run and
 * gives up quietly. Reasons a span is refused are all "the piece would not sit
 * right there" -- off the end of the walk, or on a bridge or in a tunnel, where
 * there is no ground to stand a building on.
 */
int tg_prefab_place(const TG_NodeList *nl, int nspans, int si, int pf,
                    int side, double clearance)
{
    const TG_Node *n;
    double tx, tz, nx, nz, off, x, z, y;

    if (!nl || si < 1 || si >= nspans - 1) return 0;
    if (tg_span_in_bridge_run(si) || tg_span_in_tunnel(si)) return 0;

    n = &nl->v[si];
    tx = n->tx; tz = n->tz;
    if (!(tx * tx + tz * tz > 0.0)) return 0;

    /* (-tz, tx): the road frame's +lateral (LEFT of travel) is (tz, -tx) (td5_tg_bridge.c "+lateral = LEFT of
     * travel"), so side +1 here puts the piece RIGHT of the direction of travel, -1 left. [round H HD: verified on
     * screen, seed 2001's water tower (side -1) stands left of the car; the old comment and log said the reverse] */
    nx = -tz * (double)side;
    nz =  tx * (double)side;

    off = n->width * 0.5 + clearance + tg_prefab_half_depth(pf);
    x = n->x + nx * off;
    z = n->z + nz * off;
    /* Stand it on the WORLD, not on the road: beside a graded road the terrain
     * has already been conformed near the verge and falls away past it, so
     * using the road's y would float or bury a piece set back this far. */
    y = tg_world_h(x, z);

    /* [ROUND 1012 D2] NOT IN A REAL SQUARE. "there were landmarks on the plaza
     * at the beginning of the race." These are the SHIPPED TD5 set pieces, laid
     * by the synthetic landmark walk, which knows nothing about the real world
     * -- so on a geo track a 34 x 27 m building lands in the middle of Plaza
     * Miguel de Azcuenaga because the hash said span 20. A square is where a
     * city does NOT build; the real geometry that belongs there (a mapped
     * monument, a lawn) comes from the geo emitters. Refusing here is enough on
     * its own: the caller already tries several hash-chosen spans and gives up
     * quietly, so the landmark simply moves down the street or does not appear.
     *
     * tg_geo_open_space_at returns 0 before touching anything on a synthetic
     * build, so the synthetic byte-identity contract is unaffected. */
    if (td5_env_flag_on("TD5RE_GEO_PREFAB_PLAZA")
        && tg_geo_open_space_at(si, x, z, tg_prefab_half_depth(pf))) {
        s_pf_plaza_refused++;
        return 0;
    }

    /* Local +X runs along the road and local +Z along the normal, so a building
     * exported facing its original street still faces this one. */
    return tg_prefab_add(si, pf, x, y, z, tx * (double)side, tz * (double)side);
}

/* ============================================================================
 * SECTION: SET PIECES on the auto track ([round F FD feature 6])
 * ========================================================================== */
/* TD5RE_TG_SETPIECES: 0 = the old Moscow-only landmark table (identity page map), -1 = rolled 3..8 per seed,
 * N = N. A custom page map is started (only the fixed slots filled) and every placed piece's pages are
 * ADMITTED into free slots, in placement order; a piece whose pages do not fit is left out. Every choice is a
 * hash of the build seed (tg_roll_hash_at), never tg_rand(): the pieces and their pages are a pure function of
 * the seed and the knobs, the same on every PC. */
#define SP_CITY      (1u << 0)
#define SP_FIELDS    (1u << 1)
#define SP_FOREST    (1u << 2)
#define SP_INDUSTRY  (1u << 3)
#define SP_ALPINE    (1u << 4)
#define SP_COAST     (1u << 5)
#define SP_ORIENTAL  (1u << 6)
#define SP_ALPTOWN   (1u << 7)
#define SP_URBAN     (SP_CITY | SP_INDUSTRY | SP_ALPTOWN)
#define SP_SALT      0x5E7F1EC6u
#define SP_RUN_MIN   16                   /* spans: a run shorter than this gets no piece */
#define SP_CLEAR     1500.0               /* clearance from the verge, as the 1200-2200 the table uses */
#define SP_CLEAR_LIFT (8.0 * SP_UPM)      /* a lifted building: 8 m MEASURED from the strip edge (the rail line) to
                                           * its nearest vertex, not a wall at the rail (feature 6 frames, seed 1001) */
#define SP_UPM       411.0                /* world units per metre: TD5_TG_LANE_WIDTH 1500 over a 3.65 m lane */

/* Which areas a lifted piece belongs in, and how high it floats (the balloons). A level023 piece not listed
 * keeps the old table's URBAN mask. Biome bits are k_biomes order (CITY FIELDS FOREST INDUSTRIAL ALPINE COAST
 * ORIENTAL ALPTOWN). */
static const struct { const char *name; unsigned areas; float lift_m; } k_sp_meta[] = {
    { "L1.lm00",  SP_FIELDS | SP_FOREST | SP_ALPINE | SP_COAST, 32.0f },   /* Keswick balloon, purple */
    { "L1.lm05",  SP_FIELDS | SP_FOREST | SP_ALPINE | SP_COAST, 24.0f },   /* Keswick balloon, orange */
    /* lifted buildings stay out of CITY / INDUSTRIAL / ALPTOWN (the town's building masses behind the facades
     * cut into them: seed 1015, the Bern house in a block wall) and out of FOREST (its solid tree band stands
     * through them: seed 1001, the Bern house behind a wall of foliage); the balloons float above both */
    { "L4.lm08",  SP_ORIENTAL | SP_FIELDS, 0.0f },                         /* Kyoto: house, forecourt   */
    { "L6.lm08",  SP_FIELDS | SP_ALPINE, 0.0f },                           /* Munich: tower house       */
    { "L10.lm05", SP_FIELDS | SP_COAST, 0.0f },                            /* dome                      */
    { "L16.lm02", SP_FIELDS | SP_COAST | SP_ORIENTAL, 0.0f },              /* Edinburgh: monument       */
    { "L17.lm13", SP_FIELDS | SP_COAST, 0.0f },                            /* Blue Ridge: white house   */
    /* GENERATOR-BUILT (re/tools/tg_built_pieces.py, Keswick pages): the country, the coast, the mountains */
    { "B.lighthouse", SP_COAST, 0.0f },
    { "B.windmill",   SP_FIELDS, 0.0f },
    { "B.watertower", SP_FIELDS | SP_COAST, 0.0f },
    { "B.barn",       SP_FIELDS | SP_ALPINE, 0.0f },
    { "B.chapel",     SP_FIELDS | SP_ALPINE | SP_COAST, 0.0f },
    { "B.cottage",    SP_FIELDS | SP_ALPINE | SP_COAST, 0.0f },
    { "B.petrol",     SP_FIELDS | SP_ALPINE | SP_COAST, 0.0f },
};

static int sp_meta(int pf, unsigned *areas, double *lift)
{
    int i;
    const char *nm = k_tg_prefabs[pf].name;
    for (i = 0; i < (int)(sizeof k_sp_meta / sizeof k_sp_meta[0]); i++)
        if (!strcmp(k_sp_meta[i].name, nm)) {
            *areas = k_sp_meta[i].areas; *lift = k_sp_meta[i].lift_m * SP_UPM; return 1;
        }
    *areas = SP_URBAN; *lift = 0.0;
    return !strncmp(nm, "L23.", 4);
}

/* every pool page a piece writes: its commands, its J7 closing quads, its authored fills */
static int sp_piece_pages(int pf, short *out, int cap)
{
    int n = 0, i, k;
    const TG_PrefabDef *d = &k_tg_prefabs[pf];
#define SP_ADD(p) do { const short p_ = (short)(p); for (k = 0; k < n && out[k] != p_; k++) {} \
                       if (k == n && n < cap) out[n++] = p_; } while (0)
    for (i = 0; i < d->ncmd; i++) SP_ADD(d->c[i * 3]);
    if (td5_env_flag_on("TD5RE_TG_PREFAB_CLOSE"))
        for (i = 0; i < (int)k_pfclose[pf][1]; i++) SP_ADD(k_pfclose_quads[k_pfclose[pf][0] + i].page_local);
    if (tg_prefab_fills_on())
        for (i = 0; i < (int)k_pffill[pf][1]; i++) SP_ADD(k_pffill_faces[k_pffill[pf][0] + i].page_local);
#undef SP_ADD
    return n;
}

/* Admit a piece's pages into free slots: all or nothing. 1 = every page has a slot now. */
static int tg_lmslot_admit(int pf)
{
    short pg[128];
    int n = sp_piece_pages(pf, pg, 128), need = 0, i, s = 0;
    if (!s_slot_custom) return 0;
    for (i = 0; i < n; i++) need += s_pool_slot[pg[i]] < 0;
    {
        int fr = 0;
        for (i = 0; i < TD5_TG_LM_PAGES; i++) fr += s_slot_pool[i] < 0;
        if (need > fr) return 0;
    }
    for (i = 0; i < n; i++) {
        if (s_pool_slot[pg[i]] >= 0) continue;
        while (s_slot_pool[s] >= 0) s++;
        s_slot_pool[s] = pg[i];
        s_pool_slot[pg[i]] = (short)s;
    }
    return 1;
}

/* A piece every one of whose pages has a slot in the identity map (level023's): the only pieces free roam,
 * the geo track and the old landmark table may use. */
int tg_prefab_in_identity(int pf)
{
    short pg[128];
    int n, i;
    if (pf < 0 || pf >= TD5_TG_PREFAB_N) return 0;
    n = sp_piece_pages(pf, pg, 128);
    for (i = 0; i < n; i++) if (pg[i] >= TD5_TG_LM_PAGES) return 0;
    return 1;
}

int tg_setpieces_knob(void) { return td5_env_int("TD5RE_TG_SETPIECES", -1, -1, 16); }   /* default ON (rolled 3..8) since round F FD */

/* The spans and side each placed set piece stands beside: facades, trees and props stay off them
 * (tg_side_blocked), so a lifted house is not swallowed by a generated street wall (round F FD feature 6 frames,
 * seed 1015: the Bern house inside a town facade). Custom map only: the old table is untouched. */
static struct { int a, b; int side; } s_sp_res[TG_PREFAB_MAX];   /* side: the ROAD frame's sign (+1 = left) */
static int s_sp_res_n;
/* [round H HE item 1] tg_prefab_place's side is the opposite of the road frame's (its normal is (-tz, tx), the
 * road's +lateral is (tz, -tx)), while tg_side_blocked asks in the road frame. Since round F FD feature 6 the
 * reservation was stored in the prefab's sign, so it kept trees, props and facades off the verge OPPOSITE each
 * piece and left the piece's own verge open. TD5RE_TG_SETPIECE_SIDE_FIX=0 gives the old (mirrored) reservation. */
static int tg_setpiece_side_fix(void) { return td5_env_flag_on("TD5RE_TG_SETPIECE_SIDE_FIX"); }

int tg_setpiece_covers(double x, double z, double margin)
{
    int i;
    if (!s_slot_custom) return 0;
    for (i = 0; i < s_pf_n; i++) {
        const TG_PrefabPlace *p = &s_pf[i];
        const double dx = x - p->ox, dz = z - p->oz;
        const double lx = dx * p->ca + dz * p->sa;           /* inverse of the writer's rotation */
        const double lz = -dx * p->sa + dz * p->ca;
        if (fabs(lx) <= k_tg_prefabs[p->pf].fx * 0.5 + margin + 600.0
            && fabs(lz) <= k_tg_prefabs[p->pf].fz * 0.5 + margin + 600.0) return 1;
    }
    return 0;
}

/* A point inside a placed, standing set piece's CORE (a circle of 0.45 x its smaller side about its centre),
 * between 0.5 m over its base and its top. Floating pieces (the balloons) have no core. */
int tg_setpiece_core_hit(double x, double y, double z)
{
    int i;
    if (!s_slot_custom) return 0;
    for (i = 0; i < s_pf_n; i++) {
        const TG_PrefabPlace *p = &s_pf[i];
        const TG_PrefabDef *d = &k_tg_prefabs[p->pf];
        unsigned areas; double lift;
        const double r = 0.45 * (d->fx < d->fz ? d->fx : d->fz);
        sp_meta(p->pf, &areas, &lift);
        if (lift > 0.0) continue;
        if (y < p->oy + 200.0 || y > p->oy + d->height) continue;
        if ((x - p->ox) * (x - p->ox) + (z - p->oz) * (z - p->oz) < r * r) return 1;
    }
    return 0;
}

int tg_setpiece_side_reserved(int si, double side)
{
    int i;
    if (!s_slot_custom) return 0;        /* the old table (and a build after a feature-6 build) reserves nothing */
    for (i = 0; i < s_sp_res_n; i++)
        if (si >= s_sp_res[i].a && si <= s_sp_res[i].b && side * (double)s_sp_res[i].side > 0.0) return 1;
    return 0;
}

/* DEV, frames: TD5RE_TG_SETPIECE_ONLY="L1.lm00,L3.lm03" limits the pool to those pieces (area rule kept) */
static int sp_only(int pf, int *active)
{
    const char *only = getenv("TD5RE_TG_SETPIECE_ONLY");
    const char *nm = k_tg_prefabs[pf].name, *q;
    const size_t n = strlen(nm);
    *active = only && only[0];
    if (!*active) return 1;
    for (q = strstr(only, nm); q; q = strstr(q + 1, nm))
        if ((q == only || q[-1] == ',') && (q[n] == ',' || q[n] == '\0')) return 1;
    return 0;
}

/* The piece's footprint (local X along the road = fx, local Z along the normal = fz) sampled on a 5 x 5 grid:
 * any sample on a street, a drivable corridor (a fork, the oncoming carriageway of a divided stretch, a
 * roundabout half) or water refuses the site. The main carriageway is the on-road guard's (it is armed). A
 * floating piece (a balloon) may hang over water. */
/* A standing piece also needs level ground: a lifted building was modelled on its own flat plot, so on a slope
 * one side buries its ground floor (round F FD feature 6 frames: the Blue Ridge house on a hillside). The
 * ground under the footprint may vary by SP_SLOPE_MAX at most, and the piece stands on the LOWEST sample, so
 * no corner floats. TD5RE_TG_SETPIECE_SLOPE (units, default SP_SLOPE_MAX) sets it. */
#define SP_SLOPE_MAX 800.0
/* distance from (px,pz) to the segment a-b */
static double sp_seg_dist(double px, double pz, double ax, double az, double bx, double bz)
{
    const double L = (bx - ax) * (bx - ax) + (bz - az) * (bz - az);
    double t = L > 0.0 ? ((px - ax) * (bx - ax) + (pz - az) * (bz - az)) / L : 0.0;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return hypot(px - (ax + t * (bx - ax)), pz - (az + t * (bz - az)));
}

/* The smallest distance from any vertex of the placed piece to the STRIP's own edge lines (tg_road_edge, where the
 * guard rail stands) of the spans around it. Measured against the edge, not the node half width: the strip is
 * wider than that (seed 1001: 7.4 m from the half width was 1.6 m from the rail). */
static double sp_measured_gap(const TG_NodeList *nl, int nspans, int at, int pf, const TG_PrefabPlace *p)
{
    const TG_PrefabDef *d = &k_tg_prefabs[pf];
    const int m = (int)(d->fx * 0.5 / 1000.0) + 8;
    double best = 1e30;
    int i, s2;
    for (s2 = at - m; s2 <= at + m; s2++) {
        double l0x, l0y, l0z, r0x, r0y, r0z, l1x, l1y, l1z, r1x, r1y, r1z;
        if (s2 < 0 || s2 + 1 >= nspans || s2 + 1 >= nl->count) continue;
        tg_road_edge(nl, s2, 0.0, 0.0, 1.0, &l0x, &l0y, &l0z, &r0x, &r0y, &r0z);
        tg_road_edge(nl, s2, 1.0, 0.0, 1.0, &l1x, &l1y, &l1z, &r1x, &r1y, &r1z);
        for (i = 0; i < d->nv; i++) {
            const double lx = d->v[i * 5 + 0], lz = d->v[i * 5 + 2];
            const double wx = p->ox + lx * p->ca - lz * p->sa;
            const double wz = p->oz + lx * p->sa + lz * p->ca;
            const double dl = sp_seg_dist(wx, wz, l0x, l0z, l1x, l1z);
            const double dr = sp_seg_dist(wx, wz, r0x, r0z, r1x, r1z);
            if (dl < best) best = dl;
            if (dr < best) best = dr;
        }
    }
    return best;
}
static int s_arch_ok;           /* [round F FD feature 6] the arch section below */
#define SP_END_CLEAR 24       /* spans kept free at the start and the end of the lap (grid, gantry, run-off) */

/* Does this new placement (the LAST entry) come within 15 m of a piece already placed? (seed 1001: the dome and
 * the Kyoto house at spans 6 and 8 stood in each other) */
static int sp_overlaps_placed(int pf, const TG_PrefabPlace *p)
{
    const double r = 0.5 * sqrt(k_tg_prefabs[pf].fx * k_tg_prefabs[pf].fx + k_tg_prefabs[pf].fz * k_tg_prefabs[pf].fz);
    int i;
    for (i = 0; i < s_pf_n - 1; i++) {
        const TG_PrefabPlace *q = &s_pf[i];
        const double rq = 0.5 * sqrt(k_tg_prefabs[q->pf].fx * k_tg_prefabs[q->pf].fx
                                     + k_tg_prefabs[q->pf].fz * k_tg_prefabs[q->pf].fz);
        if (hypot(p->ox - q->ox, p->oz - q->oz) < r + rq + 6000.0) return 1;
    }
    return 0;
}
static const TG_NodeList *s_sp_nl;     /* the build's node list, for the water-rectangle test below */
static int sp_footprint_blocked(int pf, TG_PrefabPlace *p, int floating)
{
    const double hx = k_tg_prefabs[pf].fx * 0.5, hz = k_tg_prefabs[pf].fz * 0.5;
    const unsigned bits = TG_WO_STREET | TG_WO_DRIVABLE | (floating ? 0u : TG_WO_WATER);
    const double slope = (double)td5_env_int("TD5RE_TG_SETPIECE_SLOPE", (int)SP_SLOPE_MAX, 0, 100000);
    static const double f[5] = { -0.95, -0.5, 0.0, 0.5, 0.95 };
    double ylo = 1e30, yhi = -1e30;
    int a, b;
    for (a = 0; a < 5; a++)
        for (b = 0; b < 5; b++) {
            const double lx = hx * f[a], lz = hz * f[b];
            const double wx = p->ox + p->ca * lx - p->sa * lz;
            const double wz = p->oz + p->sa * lx + p->ca * lz;
            const double y = tg_world_h(wx, wz);
            /* the cell the sample lies IN as well: occ_near only reads cells whose centres lie within its radius, and
             * a 150-unit radius on 1500-unit cells reads none for most samples (seed 36: B.petrol passed standing on
             * the roundabout corridor of F=1214, its kerb inside the piece) */
            if ((tg_world_occ(wx, wz) & bits) || tg_world_occ_near(wx, wz, 150.0, bits)) return 1;
            if (!floating) {                       /* not in the sea or a river, whatever the raster cached */
                const TG_WorldClass wc = tg_world_class(wx, wz);
                if (wc == TG_WC_SEA || wc == TG_WC_RIVER) return 1;
                if (tg_r9_point_under_water(s_sp_nl, wx, wz, y + 100.0)) return 1;   /* under a bridge's water plane */
            }
            if (y < ylo) ylo = y;
            if (y > yhi) yhi = y;
        }
    if (!floating) {
        if (yhi - ylo > slope) return 1;
        /* the ground under it stands clear of the sea plane (seed 2039: a lighthouse inside a sea plane drawn over
         * low land beside the coast) */
        if (ylo < tg_world_sea_y() + 200.0) return 1;
        p->oy = ylo;
    }
    return 0;
}

static void tg_arch_check(const TG_NodeList *nl, int nspans);

void tg_setpieces_place(const TG_NodeList *nl, int nspans)
{
    enum { SP_RUNS_MAX = 96 };
    int ra[SP_RUNS_MAX], rb[SP_RUNS_MAX], nr = 0, si, k;
    int want, rolled = 0, admitted = 0, no_site = 0, for_pages = 0, fixed = 0;
    unsigned char used[TD5_TG_PREFAB_N];
    const int knob = tg_setpieces_knob();
    const int sp_fix = tg_setpiece_side_fix();

    tg_prefab_reset();
    tg_lmslot_begin();
    s_sp_res_n = 0;
    s_sp_nl = nl;
    TD5_LOG_I(LOG_TAG, "[SETPIECE] side reservation in the road frame: %s (TD5RE_TG_SETPIECE_SIDE_FIX)",
              sp_fix ? "on" : "off, mirrored as before round H");
    memset(used, 0, sizeof used);
    if (!nl || nspans <= 0) return;
    for (si = 0; si < nspans && nr < SP_RUNS_MAX; ) {
        int a = si, b = si;
        tg_biome_run_bounds(si, &a, &b);
        if (b < a) break;
        if (b - a + 1 >= SP_RUN_MIN) { ra[nr] = a; rb[nr] = b; nr++; }
        si = b + 1;
    }
    tg_arch_check(nl, nspans);                     /* the road-through arch first: its verges are reserved */
    want = knob > 0 ? knob : 3 + (int)(tg_roll_hash_at(SP_SALT, 0) % 6u);
    for (k = 0; k < want && nr > 0; k++) {
        const unsigned h = tg_roll_hash_at(SP_SALT + 1u, k);
        int cand[TD5_TG_PREFAB_N], nc = 0, r = 0, t, pf, tries, placed = 0, mr[6], nm = 0;
        rolled++;
        for (t = 0; t < nr && nc == 0; t++) {
            unsigned mask;
            int i;
            r = (int)((h + (unsigned)t) % (unsigned)nr);
            mask = 1u << tg_biome_cell_index(ra[r]);
            for (i = 0; i < TD5_TG_PREFAB_N; i++) {
                unsigned areas; double lift;
                int only_on;   /* the area rule still holds: frames show only sites the game can roll */
                if (!sp_only(i, &only_on)) continue;
                if (used[i] || !sp_meta(i, &areas, &lift) || !(areas & mask)) continue;
                if (!tg_prefab_usable(i)) continue;
                cand[nc++] = i;
            }
        }
        if (nc == 0) { no_site++; continue; }
        pf = cand[(h >> 8) % (unsigned)nc];
        used[pf] = 1;
        {   /* the runs this piece may stand in, starting with the one it was picked for: 8 sites in each of up to
             * 6 (round F FD feature 6 sweep: 90 of 230 rolled pieces found no site in their first run alone) */
            unsigned areas1; double lift1;
            int t3;
            nm = 0;
            sp_meta(pf, &areas1, &lift1);
            for (t3 = 0; t3 < nr && nm < 6; t3++) {
                const int q3 = (r + t3) % nr;
                if (areas1 & (1u << tg_biome_cell_index(ra[q3]))) mr[nm++] = q3;
            }
            if (nm == 0) mr[nm++] = r;
        }
        for (tries = 0; tries < 8 * nm && !placed; tries++) {
            const unsigned h2 = tg_roll_hash_at(SP_SALT + 2u, k * 32 + tries);
            const int rr = mr[tries / 8];
            const int len = rb[rr] - ra[rr] + 1;
            const int at = ra[rr] + (int)(h2 % (unsigned)len);
            const int side = (h2 & 0x10000u) ? 1 : -1;
            /* the setback clears every carriageway on that side over the spans the piece runs along (a fork, the
             * oncoming carriageway of a divided stretch, a roundabout half): the same authority the scenery uses */
            unsigned areas0; double lift0;
            const int lifted = strncmp(k_tg_prefabs[pf].name, "L23.", 4) != 0;
            double clr;
            sp_meta(pf, &areas0, &lift0);
            clr = (lifted && lift0 <= 0.0) ? SP_CLEAR_LIFT : SP_CLEAR;
            {
                const int m = (int)(k_tg_prefabs[pf].fx * 0.5 / 1000.0) + 2;
                int s2;
                for (s2 = at - m; s2 <= at + m; s2++)
                    if (s2 >= 0 && s2 < nspans) {
                        /* both sides: tg_carriageway_reach's lateral sign is not tg_prefab_place's side */
                        const double g1 = tg_carriageway_clear_gap(nl, s2, 1.0, clr, 600.0);
                        const double g2 = tg_carriageway_clear_gap(nl, s2, -1.0, clr, 600.0);
                        if (g1 > clr) clr = g1;
                        if (g2 > clr) clr = g2;
                    }
            }
            if (at < SP_END_CLEAR || at > nspans - 1 - SP_END_CLEAR) continue;   /* the start / finish area */
            if (s_arch_ok && at > tg_arch_span() - 12 && at < tg_arch_span() + 12) continue;   /* the arch's own stretch */
            {   /* MEASURED setback: the piece's nearest vertex to the road edge. A long piece on a bend, or one whose
                 * footprint is not aligned the way half-depth assumes, comes nearer than `clr`; push it out by the
                 * shortfall (twice at most) so the gap logged is the gap there is (seed 1001: dome, Munich house) */
                int pass;
                double got = 0.0;
                int ok = 0;
                for (pass = 0; pass < 3; pass++) {
                    if (!tg_prefab_place(nl, nspans, at, pf, side, clr)) break;
                    got = sp_measured_gap(nl, nspans, at, pf, &s_pf[s_pf_n - 1]);
                    if (got >= (lifted && lift0 <= 0.0 ? SP_CLEAR_LIFT : SP_CLEAR) - 50.0 || pass == 2) { ok = 1; break; }
                    s_pf_n--;
                    clr += (lifted && lift0 <= 0.0 ? SP_CLEAR_LIFT : SP_CLEAR) - got + 100.0;
                }
                if (ok && got < (lifted && lift0 <= 0.0 ? SP_CLEAR_LIFT : SP_CLEAR) - 50.0) { s_pf_n--; ok = 0; }
                if (!ok) continue;
                clr = got;
            }
            {
                unsigned areas; double lift;
                sp_meta(pf, &areas, &lift);
                if (sp_footprint_blocked(pf, &s_pf[s_pf_n - 1], lift > 0.0)        /* a street, corridor, water */
                    || sp_overlaps_placed(pf, &s_pf[s_pf_n - 1])) {               /* another set piece        */
                    s_pf_n--;
                    continue;
                }
                if (!tg_lmslot_admit(pf)) {          /* placed, but its pages do not fit: take it back */
                    s_pf_n--;
                    for_pages++;
                    placed = -1;
                    break;
                }
                s_pf[s_pf_n - 1].oy += lift;
                if (s_sp_res_n < TG_PREFAB_MAX) {
                    const int m = (int)(k_tg_prefabs[pf].fx * 0.5 / 1000.0) + 2;
                    const TG_PrefabPlace *pp = &s_pf[s_pf_n - 1];
                    s_sp_res[s_sp_res_n].a = at - m;
                    s_sp_res[s_sp_res_n].b = at + m;
                    s_sp_res[s_sp_res_n].side = sp_fix ? -side : side;   /* road frame (fixed) / prefab sign (old) */
                    s_sp_res_n++;
                    /* the verge the piece stands on, in the road frame (verify/sp_side_audit.py reads this line) */
                    TD5_LOG_I(LOG_TAG, "[SETPIECE] verge %s spans %d-%d road side %+d reserved %+d fix %d: "
                              "node %.0f %.0f t %.4f %.4f half %.0f centre %.0f %.0f fp %.0f %.0f",
                              k_tg_prefabs[pf].name, at - m, at + m, -side, s_sp_res[s_sp_res_n - 1].side, sp_fix,
                              nl->v[at].x, nl->v[at].z, nl->v[at].tx, nl->v[at].tz, nl->v[at].width * 0.5,
                              pp->ox, pp->oz, k_tg_prefabs[pf].fx, k_tg_prefabs[pf].fz);
                }
                placed = 1;
                admitted++;
                TD5_LOG_I(LOG_TAG, "[SETPIECE] %s at span %d side %c (%s run %d-%d) gap %.1f m%s", k_tg_prefabs[pf].name,
                          at, side > 0 ? 'R' : 'L', k_biomes[tg_biome_cell_index(ra[rr])].name, ra[rr], rb[rr],
                          clr / SP_UPM, lift > 0.0 ? " floating" : "");
            }
        }
        if (!placed) no_site++;
    }
    for (k = 0; k < TD5_TG_LMFIX_N; k++) fixed++;
    TD5_LOG_I(LOG_TAG, "[SETPIECE] rolled %d (knob %d), admitted %d, left out for pages %d, no site %d, "
              "pages %d/%d", rolled, knob, admitted, for_pages, no_site, tg_lmslot_used() - fixed,
              TD5_TG_LM_PAGES - TD5_TG_LMFIX_N);
}

/* ============================================================================
 * SECTION: the ROAD-THROUGH ARCH ([round F FD feature 6])
 * ========================================================================== */
/* The walk kept a narrowed straight for it (td5_tg_road.c tg_arch_span). Here, after the network, the site is
 * checked once more (no fork or divided corridor, roundabout, bridge or tunnel within 8 spans, not in the start /
 * finish area); then the verges either side are reserved (facades, trees, props keep off) and the scenery entry
 * of that span emits it: two stone piers just outside the strip edges -- the strip walls are the solid walls the
 * cars pass between -- a lintel with 6.6 m of headroom and a cornice, marked GANTRY like the start gantry (it is
 * authored across the road). */
int tg_arch_built(void) { return s_slot_custom && s_arch_ok; }
int td5_trackgen_arch_span(void) { return tg_arch_built() ? tg_arch_span() : -1; }

static void tg_arch_check(const TG_NodeList *nl, int nspans)
{
    const int s = tg_arch_span();
    int q, why = 0;
    s_arch_ok = 0;
    if (s < 0) return;
    if (s < SP_END_CLEAR || s > nspans - 1 - SP_END_CLEAR) why = 1;
    for (q = s - 8; !why && q <= s + 8; q++) {
        if (q < 0 || q >= nspans) { why = 1; break; }
        if (tg_span_in_bridge_run(q) || tg_span_in_tunnel(q) || tg_underpass_span(q) >= 0) why = 2;   /* -1 = none */
        else if (tg_span_in_fork_run(q)) why = 3;
        else if (tg_div_span(q)) why = 4;
    }
    (void)nl;
    if (why) {
        TD5_LOG_I(LOG_TAG, "[SETPIECE] arch at span %d refused (%s)", s,
                  why == 1 ? "start / finish area" : why == 2 ? "bridge or tunnel" : why == 3 ? "fork or roundabout"
                  : "divided stretch");
        return;
    }
    s_arch_ok = 1;
    if (s_sp_res_n + 2 <= TG_PREFAB_MAX) {
        s_sp_res[s_sp_res_n].a = s - 4; s_sp_res[s_sp_res_n].b = s + 4; s_sp_res[s_sp_res_n].side = 1; s_sp_res_n++;
        s_sp_res[s_sp_res_n].a = s - 4; s_sp_res[s_sp_res_n].b = s + 4; s_sp_res[s_sp_res_n].side = -1; s_sp_res_n++;
    }
    TD5_LOG_I(LOG_TAG, "[SETPIECE] arch at span %d: %d lane(s) through the opening (narrowed from %d)", s,
              tg_arch_lanes(), tg_arch_narrowed_from());
}

int tg_arch_emit(const TG_NodeList *nl, int si, TG_Buf *meshes, size_t *moff, int *nmesh, int maxmesh)
{
    double lx, ly, lz, rx, ry, rz, fx, fz, len, cx, cy, cz, hw, ux, uz;
    const double post_hx = 350.0, post_hz = 600.0, post_h = 3700.0, gap = 600.0;
    int k;
    if (!tg_arch_built() || si != tg_arch_span() || si + 1 >= nl->count) return 1;
    if (*nmesh + 5 >= maxmesh) return 1;
    tg_road_edge(nl, si, 0.5, 0.0, 1.0, &lx, &ly, &lz, &rx, &ry, &rz);
    fx = nl->v[si + 1].x - nl->v[si].x; fz = nl->v[si + 1].z - nl->v[si].z;
    len = sqrt(fx * fx + fz * fz);
    if (len < 1e-6) return 1;
    fx /= len; fz /= len;
    cx = (lx + rx) * 0.5; cz = (lz + rz) * 0.5; cy = (ly + ry) * 0.5;
    hw = 0.5 * sqrt((lx - rx) * (lx - rx) + (lz - rz) * (lz - rz));
    ux = fz; uz = -fx;                                     /* the box frame's "right" */
    for (k = -1; k <= 1; k += 2) {                         /* the two piers */
        const double o = (double)k * (hw + gap + post_hx);
        moff[(*nmesh)++] = meshes->len;
        if (!tg_emit_box_mesh(meshes, cx + ux * o, cy - 200.0 + post_h * 0.5, cz + uz * o, post_hx, post_h * 0.5,
                              post_hz, fx, fz, TD5_TG_PAGE_R4_PIER, 1200.0, 0xFFFFFFFFu)) return 0;
    }
    moff[(*nmesh)++] = meshes->len;                        /* lintel */
    if (!tg_emit_box_mesh(meshes, cx, cy - 200.0 + post_h - 400.0, cz, hw + gap + 2.0 * post_hx, 400.0, post_hz + 100.0,
                          fx, fz, TD5_TG_PAGE_R4_PIER, 1200.0, 0xFFFFFFFFu)) return 0;
    moff[(*nmesh)++] = meshes->len;                        /* cornice */
    if (!tg_emit_box_mesh(meshes, cx, cy - 200.0 + post_h + 150.0, cz, hw + gap + 2.0 * post_hx + 250.0, 150.0,
                          post_hz + 250.0, fx, fz, TD5_TG_PAGE_R4_PIER, 1200.0, 0xFFFFFFFFu)) return 0;
    TD5_LOG_I(LOG_TAG, "[SETPIECE] arch emitted at span %d: opening %.1f m, headroom %.1f m", si,
              2.0 * (hw + gap) / SP_UPM, (post_h - 200.0 - 800.0) / SP_UPM);
    return 1;
}
