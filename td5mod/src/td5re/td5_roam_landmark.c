/**
 * td5_roam_landmark.c -- GEO FREE ROAM: the LANDMARK LIBRARY (Tier B, PORT-ONLY, round F FE).
 * Contract: td5_roam_landmark.h. Design: docs/plans/ROUND_F_FE_landmark_library.md.
 *
 * SECTIONS
 *   names      accent folding + FNV, wikidata ids
 *   palette    page names -> host TEXTURES.DAT pages (the civic / worship / stone pages roam already wears)
 *   load       LANDMARK.JSON + MODEL.OBJ of every re/assets/library/<id>/, sorted by id
 *   match      osm id, wikidata, name
 *   writer     per-page quad batches -> one MODELS.DAT prefab record each (the anchor's sub-block)
 *   frame      minimum-area box of the ring, front by the caller's facing direction
 *   pieces     box / cyl / spire / dome / portico / steps, rings lofted row by row
 *   emit       the entry on one ring
 *
 * No file-scope mutable state: a library is owned by the scenery source that opened it (one per thread).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>

#include "td5_trackgen_internal.h"   /* TG_Buf, tg_write_prefab_mesh, TD5_TG_PAGE_*  */
#include "td5_geo_buildings.h"       /* TD5_GEOB_R3_*                                  */
#include "td5_config.h"
#include "td5_platform.h"
#include "td5_roam_scenery.h"
#include "td5_roam_landmark.h"
#include "td5_mods.h"           /* [round F FE] a mod can ship re/assets/library/<id>/ */
#include "deps/cjson/cJSON.h"

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "roam"

#define LM_UPM        430.0
#define LM_DIR        "re/assets/library"   /* TD5RE_ROAM_LM_LIB_DIR overrides (a test fixture, a modder's folder) */
#define LM_CHUNK      128          /* quads per record                         */
#define LM_PIECES_MAX 64
#define LM_IDS_MAX    8
#define LM_NAMES_MAX  6
#define LM_QIDS_MAX   4
#define LM_ROWS_MAX   10
#define LM_SIDES_MAX  32
#define LM_SINK_M     0.5          /* walls start this far under the base      */
#define LM_PI         3.14159265358979323846
#define LM_DEF_MAXQ   6000

int td5_roam_lmlib_enabled(void) { return td5_env_int("TD5RE_ROAM_LM_LIB", 1, 0, 1); }

/* ============================================================================
 * SECTION: names
 * ========================================================================== */

/* UTF-8 C3 xx (Latin-1 supplement 0xC0..0xFF) -> its base letter, 0 = drop */
static char lm_fold_c3(unsigned char b)
{
    static const char k[65] =
        "aaaaaaaceeeeiiiidnooooo/ouuuuyts"      /* 0x80..0x9F: A..s (upper case folded)  */
        "aaaaaaaceeeeiiiidnooooo/ouuuuyty";     /* 0xA0..0xBF: a..y                     */
    if (b < 0x80u || b > 0xBFu) return 0;
    return k[b - 0x80u];
}

uint32_t td5_roam_lmlib_name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    int any = 0;
    const unsigned char *p = (const unsigned char *)s;
    if (!s) return 0u;
    while (*p) {
        char ch = 0;
        if (*p == 0xC3u && p[1]) { ch = lm_fold_c3(p[1]); p += 2; }
        else if (*p >= 0x80u) { p++; while ((*p & 0xC0u) == 0x80u) p++; continue; }   /* other multibyte: dropped */
        else { ch = (char)*p; p++; }
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) continue;
        h ^= (unsigned char)ch; h *= 16777619u;
        any = 1;
    }
    return any ? (h ? h : 1u) : 0u;
}

uint32_t td5_roam_lmlib_qid(const char *s)
{
    unsigned long v;
    if (!s || (s[0] != 'Q' && s[0] != 'q') || s[1] < '0' || s[1] > '9') return 0u;
    v = strtoul(s + 1, NULL, 10);
    return (uint32_t)v;
}

/* ============================================================================
 * SECTION: palette
 * ========================================================================== */

typedef struct { const char *name; int page; double cell_w_m, row_h_m; } LmPal;

/* local indices into the shipped landmark page block are the ones td5_tg_s3d.c (civic, k_s3d_civic) and
 * td5_tg_city.c (worship, TD5_TG_LM_WORSHIP_*) already use; looked at on their contact sheets there */
static int lm_pal_page(int k)
{
    switch (k) {
    case 0: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_PLASTER);       /* cream plaster, pilasters         */
    case 1: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_PALACE);        /* white palace front, seven bays   */
    case 2: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_STONE);         /* rusticated cream stone           */
    case 3: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_STONE_GREY);    /* rusticated grey stone            */
    case 4: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_BRICK);         /* red brick + white lancets        */
    case 5: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_STONE_GABLE);   /* stone gable                      */
    case 6: return TD5_TG_LMFIX_PAGE(TD5_TG_LMFIX_SLATE);         /* dark slate roof                  */
    case 7: return TD5_TG_PAGE_R4_PIER;          /* cast: smooth cast stone / concrete           */
    case 8: return TD5_TG_PAGE_R11_SIGN_POST;    /* metal: brushed metal                         */
    default: return TD5_TG_PAGE_SNOW;            /* white: near-white, every tint reads          */
    }
}
static const LmPal k_lm_pal[] = {
    { "plaster", 0, 12.0, 9.0 }, { "palace", 1, 24.0, 9.0 }, { "stone", 2, 12.0, 9.0 }, { "stone_grey", 3, 12.0, 9.0 },
    { "brick", 4, 7.0, 10.0 }, { "stone_gable", 5, 7.0, 10.0 }, { "slate", 6, 6.0, 6.0 }, { "cast", 7, 4.0, 4.0 },
    { "metal", 8, 2.0, 2.0 }, { "white", 9, 4.0, 4.0 },
};
#define LM_NPAL ((int)(sizeof k_lm_pal / sizeof k_lm_pal[0]))
#define LM_PAL_WHITE 9
#define LM_PAL_RAW   100           /* page:N -> LM_PAL_RAW + N */

static int lm_pal_of(const char *s, int def)
{
    int k;
    if (!s) return def;
    if (!strncmp(s, "page:", 5)) {
        const int p = atoi(s + 5);
        return (p >= 0 && p < TD5_PAGE_LEVEL_CEIL) ? LM_PAL_RAW + p : def;
    }
    for (k = 0; k < LM_NPAL; k++) if (!strcmp(s, k_lm_pal[k].name)) return k;
    return def;
}
static int lm_page(int pal) { return pal >= LM_PAL_RAW ? pal - LM_PAL_RAW : lm_pal_page(k_lm_pal[pal].page); }
static double lm_cell_w(int pal) { return pal >= LM_PAL_RAW ? 4.0 : k_lm_pal[pal].cell_w_m; }
static double lm_row_h(int pal)  { return pal >= LM_PAL_RAW ? 4.0 : k_lm_pal[pal].row_h_m; }

/* ============================================================================
 * SECTION: load
 * ========================================================================== */

enum { LK_BOX = 0, LK_CYL, LK_SPIRE, LK_DOME, LK_PORTICO, LK_STEPS };
enum { LMC_FLAT = 0, LMC_PYRAMID, LMC_HIP, LMC_GABLE, LMC_MANSARD, LMC_DOME, LMC_BARREL, LMC_CONE, LMC_SPIRE, LMC_ONION, LMC_NONE };

typedef struct {
    int kind, cap, sides, columns, steps, detail, align, axis;
    double u, v, w, d, y0, y1, cap_m;
    int wfrac, dfrac;              /* size given as a fraction of the box                 */
    int page, cap_page;
    unsigned int col, cap_col;
} LmPiece;

typedef struct { float p[4][3], t[4][2]; int page; } LmMQuad;   /* a drop-in mesh face, metres, local frame */

typedef struct {
    char id[48], place[64];
    double osm[LM_IDS_MAX]; unsigned char osm_rel[LM_IDS_MAX]; int nosm;
    uint32_t qid[LM_QIDS_MAX]; int nqid;
    uint32_t nameh[LM_NAMES_MAX]; int nname;
    TD5_RoamLmBase base;
    LmPiece p[LM_PIECES_MAX]; int np;
    LmMQuad *mq; int nmq; int mesh_fit;
    float mx0, mx1, mz0, mz1;      /* the mesh's plan extent (fit = box)                    */
    int max_quads;
    int by_name;                   /* name / wikidata also match an entry that lists osm ids */
} LmEntry;

struct TD5_RoamLmLib { LmEntry *e; int n; uint32_t fnv; int detail; };

static const char *lm_dir(void)
{
    const char *d = getenv("TD5RE_ROAM_LM_LIB_DIR");
    return (d && d[0]) ? d : LM_DIR;
}

static unsigned int lm_rgb(const cJSON *j, unsigned int def)
{
    const char *s = cJSON_GetStringValue(j);
    unsigned long v;
    if (!s) return def;
    if (s[0] == '#') s++;
    if (strlen(s) != 6) return def;
    v = strtoul(s, NULL, 16);
    return 0xFF000000u | (unsigned int)(v & 0xFFFFFFu);
}

static double lm_num(const cJSON *o, const char *k, double def)
{
    const cJSON *j = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(j) ? j->valuedouble : def;
}

static int lm_cap_of(const char *s, int def)
{
    static const char *const k[] = { "flat", "pyramid", "hip", "gable", "mansard", "dome", "barrel", "cone", "spire",
                                     "onion", "none" };
    int i;
    if (!s) return def;
    for (i = 0; i <= LMC_NONE; i++) if (!strcmp(s, k[i])) return i;
    return def;
}

static int lm_roof3d_of(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "flat")) return TD5_GEOB_R3_FLAT;
    if (!strcmp(s, "gabled")) return TD5_GEOB_R3_GABLED;
    if (!strcmp(s, "hipped")) return TD5_GEOB_R3_HIPPED;
    if (!strcmp(s, "pyramidal")) return TD5_GEOB_R3_PYRAMIDAL;
    if (!strcmp(s, "mansard")) return TD5_GEOB_R3_MANSARD;
    if (!strcmp(s, "dome")) return TD5_GEOB_R3_DOME;
    if (!strcmp(s, "round")) return TD5_GEOB_R3_ROUND;
    if (!strcmp(s, "skillion")) return TD5_GEOB_R3_SKILLION;
    return -1;
}

static int lm_piece_parse(const cJSON *o, LmPiece *p)
{
    const char *k = cJSON_GetStringValue(cJSON_GetObjectItem(o, "kind"));
    const cJSON *at = cJSON_GetObjectItem(o, "at"), *sz = cJSON_GetObjectItem(o, "size_m"), *fr = cJSON_GetObjectItem(o, "size");
    const cJSON *ym = cJSON_GetObjectItem(o, "y_m");
    const char *al = cJSON_GetStringValue(cJSON_GetObjectItem(o, "align"));
    const char *ax = cJSON_GetStringValue(cJSON_GetObjectItem(o, "axis"));
    memset(p, 0, sizeof *p);
    if (!k) return 0;
    if (!strcmp(k, "box")) p->kind = LK_BOX;
    else if (!strcmp(k, "cyl")) p->kind = LK_CYL;
    else if (!strcmp(k, "spire")) p->kind = LK_SPIRE;
    else if (!strcmp(k, "dome")) p->kind = LK_DOME;
    else if (!strcmp(k, "portico")) p->kind = LK_PORTICO;
    else if (!strcmp(k, "steps")) p->kind = LK_STEPS;
    else return 0;
    if (cJSON_GetArraySize(ym) != 2) return 0;
    p->y0 = cJSON_GetArrayItem(ym, 0)->valuedouble;
    p->y1 = cJSON_GetArrayItem(ym, 1)->valuedouble;
    if (!(p->y1 > p->y0)) return 0;
    if (cJSON_GetArraySize(at) == 2) { p->u = cJSON_GetArrayItem(at, 0)->valuedouble; p->v = cJSON_GetArrayItem(at, 1)->valuedouble; }
    if (cJSON_GetArraySize(sz) == 2) { p->w = cJSON_GetArrayItem(sz, 0)->valuedouble; p->d = cJSON_GetArrayItem(sz, 1)->valuedouble; }
    else if (cJSON_GetArraySize(fr) == 2) {
        p->w = cJSON_GetArrayItem(fr, 0)->valuedouble; p->d = cJSON_GetArrayItem(fr, 1)->valuedouble;
        p->wfrac = p->dfrac = 1;
    } else return 0;
    if (!(p->w > 0.0) || !(p->d > 0.0)) return 0;
    p->align = al && !strcmp(al, "front") ? 1 : al && !strcmp(al, "back") ? -1 : 0;
    p->axis = ax && !strcmp(ax, "u") ? 1 : ax && !strcmp(ax, "v") ? 2 : 0;
    p->cap = lm_cap_of(cJSON_GetStringValue(cJSON_GetObjectItem(o, "cap")),
                       p->kind == LK_SPIRE ? LMC_SPIRE : p->kind == LK_DOME ? LMC_DOME : LMC_FLAT);
    p->cap_m = lm_num(o, "cap_m", p->kind == LK_SPIRE || p->kind == LK_DOME ? p->y1 - p->y0 : 0.0);
    if (p->cap_m > p->y1 - p->y0) p->cap_m = p->y1 - p->y0;
    if (p->cap_m < 0.0) p->cap_m = 0.0;
    p->sides = (int)lm_num(o, "sides", p->kind == LK_SPIRE ? 8 : 16);
    if (p->sides < 3) p->sides = 3;
    if (p->sides > LM_SIDES_MAX) p->sides = LM_SIDES_MAX;
    p->columns = (int)lm_num(o, "columns", 6);
    if (p->columns < 2) p->columns = 2;
    if (p->columns > 16) p->columns = 16;
    p->steps = (int)lm_num(o, "steps", 5);
    if (p->steps < 1) p->steps = 1;
    if (p->steps > 12) p->steps = 12;
    p->detail = cJSON_IsTrue(cJSON_GetObjectItem(o, "detail")) || lm_num(o, "detail", 0) > 0.5;
    p->page = lm_pal_of(cJSON_GetStringValue(cJSON_GetObjectItem(o, "page")), 0);
    p->cap_page = lm_pal_of(cJSON_GetStringValue(cJSON_GetObjectItem(o, "cap_page")), p->page);
    p->col = lm_rgb(cJSON_GetObjectItem(o, "tint"), 0xFFFFFFFFu);
    p->cap_col = lm_rgb(cJSON_GetObjectItem(o, "cap_tint"), p->col);
    return 1;
}

/* MODEL.OBJ: v / vt / f (tris, quads, n-gons fanned) / usemtl <palette name | page:N>. Metres, +X right, +Y up,
 * +Z front, origin the box centre at the base. 1 = at least one face. */
static int lm_obj_load(const char *path, LmEntry *e)
{
    FILE *f = td5_mods_fopen(path, "rb");      /* a mod's MODEL.OBJ wins */
    char line[512];
    float *v = NULL, *t = NULL;
    int nv = 0, cv = 0, nt = 0, ct = 0, cap = 0, page = LM_PAL_WHITE;
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == 'v' && line[1] == ' ') {
            float x, y, z;
            if (sscanf(line + 2, "%f %f %f", &x, &y, &z) != 3) continue;
            if (nv >= cv) { float *q; cv = cv ? cv * 2 : 256; q = (float *)realloc(v, (size_t)cv * 3 * sizeof(float)); if (!q) break; v = q; }
            v[nv * 3] = x; v[nv * 3 + 1] = y; v[nv * 3 + 2] = z; nv++;
        } else if (line[0] == 'v' && line[1] == 't') {
            float a = 0.0f, b = 0.0f;
            if (sscanf(line + 3, "%f %f", &a, &b) < 1) continue;
            if (nt >= ct) { float *q; ct = ct ? ct * 2 : 256; q = (float *)realloc(t, (size_t)ct * 2 * sizeof(float)); if (!q) break; t = q; }
            t[nt * 2] = a; t[nt * 2 + 1] = 1.0f - b; nt++;     /* OBJ V=0 bottom, pages V=0 top */
        } else if (!strncmp(line, "usemtl ", 7)) {
            char nm[64];
            if (sscanf(line + 7, "%63s", nm) == 1) page = lm_pal_of(nm, LM_PAL_WHITE);
        } else if (line[0] == 'f' && line[1] == ' ') {
            int vi[32], ti[32], m = 0, k;
            char *s = line + 2, *tok;
            for (tok = strtok(s, " \t\r\n"); tok && m < 32; tok = strtok(NULL, " \t\r\n")) {
                int a = 0, b = 0;
                if (sscanf(tok, "%d/%d", &a, &b) < 1) continue;
                vi[m] = a < 0 ? nv + a : a - 1;
                ti[m] = b < 0 ? nt + b : (b > 0 ? b - 1 : -1);
                if (vi[m] < 0 || vi[m] >= nv) continue;
                m++;
            }
            for (k = 1; k + 1 < m; k += 2) {      /* fan into quads (a tri's 4th vertex repeats its 3rd) */
                const int idx[4] = { 0, k, k + 1, (k + 2 < m) ? k + 2 : k + 1 };
                LmMQuad *q;
                int c;
                if (e->nmq >= cap) {
                    LmMQuad *nq; cap = cap ? cap * 2 : 128;
                    nq = (LmMQuad *)realloc(e->mq, (size_t)cap * sizeof(LmMQuad));
                    if (!nq) { cap = e->nmq; break; }
                    e->mq = nq;
                }
                q = &e->mq[e->nmq++];
                q->page = page;
                for (c = 0; c < 4; c++) {
                    const int a = vi[idx[c]], b = ti[idx[c]];
                    q->p[c][0] = v[a * 3]; q->p[c][1] = v[a * 3 + 1]; q->p[c][2] = v[a * 3 + 2];
                    q->t[c][0] = (b >= 0 && b < nt) ? t[b * 2] : 0.0f;
                    q->t[c][1] = (b >= 0 && b < nt) ? t[b * 2 + 1] : 0.0f;
                    if (e->nmq == 1 && c == 0) { e->mx0 = e->mx1 = q->p[c][0]; e->mz0 = e->mz1 = q->p[c][2]; }
                    if (q->p[c][0] < e->mx0) e->mx0 = q->p[c][0];
                    if (q->p[c][0] > e->mx1) e->mx1 = q->p[c][0];
                    if (q->p[c][2] < e->mz0) e->mz0 = q->p[c][2];
                    if (q->p[c][2] > e->mz1) e->mz1 = q->p[c][2];
                }
            }
        }
    }
    fclose(f);
    free(v); free(t);
    return e->nmq > 0;
}

static uint32_t lm_fnv(uint32_t h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

static int lm_entry_parse(const char *dir, const char *txt, LmEntry *e, uint32_t *fnv)
{
    cJSON *root = cJSON_Parse(txt), *m, *it, *b, *ps;
    const char *s;
    memset(e, 0, sizeof *e);
    if (!root) return 0;
    s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "id"));
    snprintf(e->id, sizeof e->id, "%s", s ? s : dir);
    s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "place"));
    if (s) snprintf(e->place, sizeof e->place, "%s", s);
    m = cJSON_GetObjectItem(root, "match");
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(m, "osm")) {
        const char *v = cJSON_GetStringValue(it);
        if (!v || (v[0] != 'w' && v[0] != 'r') || e->nosm >= LM_IDS_MAX) continue;
        e->osm[e->nosm] = atof(v + 1); e->osm_rel[e->nosm] = (unsigned char)(v[0] == 'r'); e->nosm++;
    }
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(m, "wikidata")) {
        const uint32_t q = td5_roam_lmlib_qid(cJSON_GetStringValue(it));
        if (q && e->nqid < LM_QIDS_MAX) e->qid[e->nqid++] = q;
    }
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(m, "name")) {
        const uint32_t h = td5_roam_lmlib_name_hash(cJSON_GetStringValue(it));
        if (h && e->nname < LM_NAMES_MAX) e->nameh[e->nname++] = h;
    }
    e->by_name = cJSON_IsTrue(cJSON_GetObjectItem(m, "by_name"));
    s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "replace"));
    e->base.replace = s && !strcmp(s, "all") ? TD5_LMLIB_ALL : s && !strcmp(s, "none") ? TD5_LMLIB_KEEP : TD5_LMLIB_PARTS;
    {
        const cJSON *fc = cJSON_GetObjectItem(root, "facing");
        const char *fs = cJSON_GetStringValue(fc), *fr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "front"));
        if (cJSON_IsNumber(fc)) { e->base.facing_fixed = 1; e->base.facing_deg = fc->valuedouble; }
        e->base.facing_pref = fs && !strcmp(fs, "street");
        e->base.front_side = fr && !strcmp(fr, "long") ? 1 : fr && !strcmp(fr, "short") ? 2 : 0;
    }
    b = cJSON_GetObjectItem(root, "base");
    if (cJSON_IsObject(b)) {
        int r3;
        if (cJSON_IsNumber(cJSON_GetObjectItem(b, "height_m"))) { e->base.has_h = 1; e->base.height_m = lm_num(b, "height_m", 0.0); }
        r3 = lm_roof3d_of(cJSON_GetStringValue(cJSON_GetObjectItem(b, "roof")));
        if (r3 >= 0) { e->base.has_roof = 1; e->base.roof3d = r3; e->base.roof_h_m = lm_num(b, "roof_height_m", 0.0); }
        if (cJSON_GetObjectItem(b, "wall_rgb")) e->base.wall_rgb = 0x01000000u | (lm_rgb(cJSON_GetObjectItem(b, "wall_rgb"), 0) & 0xFFFFFFu);
        if (cJSON_GetObjectItem(b, "roof_rgb")) e->base.roof_rgb = 0x01000000u | (lm_rgb(cJSON_GetObjectItem(b, "roof_rgb"), 0) & 0xFFFFFFu);
        e->base.civic = (int)lm_num(b, "civic", 1);
    } else e->base.civic = 1;
    e->max_quads = (int)lm_num(root, "max_quads", LM_DEF_MAXQ);
    if (e->max_quads < 64) e->max_quads = 64;
    ps = cJSON_GetObjectItem(root, "pieces");
    cJSON_ArrayForEach(it, ps) {
        if (e->np >= LM_PIECES_MAX) break;
        if (lm_piece_parse(it, &e->p[e->np])) e->np++;
        else TD5_LOG_W(LOG_TAG, "[ROAM LMLIB] %s: a piece is not readable (kind / y_m / size), skipped", e->id);
    }
    s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "mesh"));
    if (s && s[0] && !strchr(s, '/') && !strchr(s, '\\')) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s/%s", lm_dir(), dir, s);
        if (!lm_obj_load(path, e)) TD5_LOG_W(LOG_TAG, "[ROAM LMLIB] %s: mesh %s not loaded, the pieces stand in", e->id, path);
        s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "mesh_fit"));
        e->mesh_fit = s && !strcmp(s, "box");
    }
    cJSON_Delete(root);
    *fnv = lm_fnv(*fnv, txt, strlen(txt));
    if (e->nmq) *fnv = lm_fnv(*fnv, e->mq, (size_t)e->nmq * sizeof(LmMQuad));
    return (e->nosm + e->nqid + e->nname) > 0;
}

static int lm_entry_cmp(const void *a, const void *b) { return strcmp(((const LmEntry *)a)->id, ((const LmEntry *)b)->id); }

TD5_RoamLmLib *td5_roam_lmlib_open(const char *place)
{
    TD5_RoamLmLib *L;
    DIR *d;
    struct dirent *de;
    int cap = 0, bad = 0, nd = 0, k, di;
    char (*dn)[64];
    if (!td5_roam_lmlib_enabled()) return NULL;
    /* the entry folders: the library's own, plus every library/<id>/ an enabled mod ships (td5_mods_list_dirs;
     * not with the TD5RE_ROAM_LM_LIB_DIR override, which is a folder of its own). A mod's file of the same path
     * replaces the base one through td5_mods_fopen, like every other re/assets read. */
    dn = (char (*)[64])calloc(256, sizeof *dn);
    if (!dn) return NULL;
    d = opendir(lm_dir());
    while (d && (de = readdir(d)) != NULL && nd < 256) {
        if (de->d_name[0] == '.' || de->d_name[0] == '_' || strlen(de->d_name) >= 48) continue;
        snprintf(dn[nd++], 64, "%s", de->d_name);
    }
    if (d) closedir(d);
    if (!strcmp(lm_dir(), LM_DIR)) {
        char (*mn)[64] = (char (*)[64])calloc(128, sizeof *mn);
        const int nm = mn ? td5_mods_list_dirs("library", NULL, mn, 128) : 0;
        for (k = 0; k < nm && nd < 256; k++) {
            int dup = 0, j;
            if (strlen(mn[k]) >= 48 || mn[k][0] == '.' || mn[k][0] == '_') continue;
            for (j = 0; j < nd && !dup; j++) dup = !_stricmp(dn[j], mn[k]);
            if (!dup) snprintf(dn[nd++], 64, "%s", mn[k]);
        }
        free(mn);
    }
    if (nd == 0) { free(dn); return NULL; }
    L = (TD5_RoamLmLib *)calloc(1, sizeof *L);
    if (!L) { free(dn); return NULL; }
    L->fnv = 2166136261u;
    L->detail = td5_env_int("TD5RE_ROAM_LM_LIB_DETAIL", 1, 0, 1);
    for (di = 0; di < nd; di++) {
        char path[512];
        FILE *f;
        long len;
        char *txt;
        LmEntry tmp;
        uint32_t h = 2166136261u;
        const char *dname = dn[di];
        snprintf(path, sizeof path, "%s/%s/LANDMARK.JSON", lm_dir(), dname);
        f = td5_mods_fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
        txt = (len > 0 && len < (1L << 20)) ? (char *)malloc((size_t)len + 1u) : NULL;
        if (txt && fread(txt, 1, (size_t)len, f) != (size_t)len) { free(txt); txt = NULL; }
        fclose(f);
        if (!txt) { bad++; continue; }
        txt[len] = '\0';
        if (!lm_entry_parse(dname, txt, &tmp, &h)) {
            TD5_LOG_W(LOG_TAG, "[ROAM LMLIB] %s: no readable match (osm / wikidata / name), entry skipped", path);
            free(tmp.mq); free(txt); bad++;
            continue;
        }
        free(txt);
        if (tmp.place[0] && place && strcmp(tmp.place, place)) { free(tmp.mq); continue; }
        if (L->n >= cap) {
            LmEntry *ne; cap = cap ? cap * 2 : 16;
            ne = (LmEntry *)realloc(L->e, (size_t)cap * sizeof(LmEntry));
            if (!ne) { free(tmp.mq); break; }
            L->e = ne;
        }
        L->e[L->n++] = tmp;
        (void)h;
    }
    free(dn);
    if (L->n == 0) { free(L->e); free(L); return NULL; }
    qsort(L->e, (size_t)L->n, sizeof(LmEntry), lm_entry_cmp);
    {
        int i;
        for (i = 0; i < L->n; i++) {         /* the library hash in id order (directory order never enters) */
            const LmEntry *e = &L->e[i];
            L->fnv = lm_fnv(L->fnv, e->id, strlen(e->id));
            L->fnv = lm_fnv(L->fnv, e->p, (size_t)e->np * sizeof(LmPiece));
            L->fnv = lm_fnv(L->fnv, &e->base, sizeof e->base);
            if (e->nmq) L->fnv = lm_fnv(L->fnv, e->mq, (size_t)e->nmq * sizeof(LmMQuad));
        }
    }
    TD5_LOG_I(LOG_TAG, "[ROAM LMLIB] library: %d entr%s from %s (%d skipped), hash %08X, detail %d",
              L->n, L->n == 1 ? "y" : "ies", lm_dir(), bad, L->fnv, L->detail);
    return L;
}

void td5_roam_lmlib_close(TD5_RoamLmLib *L)
{
    int i;
    if (!L) return;
    for (i = 0; i < L->n; i++) free(L->e[i].mq);
    free(L->e);
    free(L);
}

int td5_roam_lmlib_count(const TD5_RoamLmLib *L) { return L ? L->n : 0; }
const char *td5_roam_lmlib_id(const TD5_RoamLmLib *L, int e) { return (L && e >= 0 && e < L->n) ? L->e[e].id : "?"; }
uint32_t td5_roam_lmlib_fnv(const TD5_RoamLmLib *L) { return L ? L->fnv : 0u; }

/* ============================================================================
 * SECTION: match
 * ========================================================================== */

int td5_roam_lmlib_match(const TD5_RoamLmLib *L, double osm_id, int is_rel, uint32_t name_hash, uint32_t qid)
{
    int i, k;
    if (!L) return -1;
    for (i = 0; i < L->n; i++)
        for (k = 0; k < L->e[i].nosm; k++)
            if (L->e[i].osm[k] == osm_id && L->e[i].osm_rel[k] == (unsigned char)(is_rel != 0)) return i;
    /* a name / wikidata only stands for an entry that names no osm id (or says by_name): a name repeats (three
     * footprints in the partido are called "Municipalidad de La Plata"), an id does not */
    if (qid)
        for (i = 0; i < L->n; i++) {
            if (L->e[i].nosm && !L->e[i].by_name) continue;
            for (k = 0; k < L->e[i].nqid; k++) if (L->e[i].qid[k] == qid) return i;
        }
    if (name_hash)
        for (i = 0; i < L->n; i++) {
            if (L->e[i].nosm && !L->e[i].by_name) continue;
            for (k = 0; k < L->e[i].nname; k++) if (L->e[i].nameh[k] == name_hash) return i;
        }
    return -1;
}

void td5_roam_lmlib_base(const TD5_RoamLmLib *L, int e, TD5_RoamLmBase *out)
{
    memset(out, 0, sizeof *out);
    if (L && e >= 0 && e < L->n) *out = L->e[e].base;
}

/* ============================================================================
 * SECTION: writer
 * ========================================================================== */

#define LM_BATCHES 12
typedef struct { int page, nq; float v[LM_CHUNK * 4 * 5]; unsigned int light[LM_CHUNK * 4]; } LmBatch;

typedef struct {
    TG_TileCtx *c;
    TD5_RoamLmLibStats *st;
    LmBatch *bat;
    int nb, sb, oom, quads;
    /* the frame: anchor (tile-local units), right / front units, half extents (m), base y (units) */
    double ax, az, rxu, rzu, fxu, fzu, hw, hd, by;
} LmEm;

static int lm_flush(LmEm *e, LmBatch *q)
{
    unsigned short cmd[3];
    TG_Buf *b;
    if (q->nq <= 0) return 1;
    b = (TG_Buf *)roam_ctx_mesh_begin(e->c, e->sb);
    if (!b) { e->oom = 1; return 0; }
    cmd[0] = (unsigned short)q->page; cmd[1] = 0; cmd[2] = (unsigned short)q->nq;
    if (!tg_write_prefab_mesh(b, q->v, q->light, q->nq * 4, cmd, 1, 0, 0.0, 0.0, 0.0, 1.0, 0.0) || b->oom) { e->oom = 1; return 0; }
    e->st->meshes++;
    q->nq = 0;
    return 1;
}

static LmBatch *lm_batch(LmEm *e, int page)
{
    int k;
    for (k = 0; k < e->nb; k++) if (e->bat[k].page == page) return &e->bat[k];
    if (e->nb < LM_BATCHES) { e->bat[e->nb].page = page; e->bat[e->nb].nq = 0; return &e->bat[e->nb++]; }
    if (!lm_flush(e, &e->bat[0])) return NULL;      /* more pages than batches: recycle the first */
    e->bat[0].page = page;
    return &e->bat[0];
}

/* a colour darkened by how the face turns from a fixed sun (td5_roam_stadium.c sp_shade) */
static unsigned int lm_shade(unsigned int col, const double *x, const double *y, const double *z)
{
    double ax = x[1] - x[0], ay = y[1] - y[0], az = z[1] - z[0];
    double bx = x[3] - x[0], by = y[3] - y[0], bz = z[3] - z[0];
    double nx, ny, nz, L, f;
    unsigned int r, g, b;
    if (fabs(bx) + fabs(by) + fabs(bz) < 1e-6) { bx = x[2] - x[0]; by = y[2] - y[0]; bz = z[2] - z[0]; }
    nx = ay * bz - az * by; ny = az * bx - ax * bz; nz = ax * by - ay * bx;
    L = sqrt(nx * nx + ny * ny + nz * nz);
    if (L < 1e-9) return col;
    nx /= L; ny /= L; nz /= L;
    f = 0.60 + 0.40 * fabs(nx * 0.42 + ny * 0.80 + nz * 0.43);
    if (f > 1.0) f = 1.0;
    r = (unsigned int)(((col >> 16) & 0xFFu) * f + 0.5);
    g = (unsigned int)(((col >> 8) & 0xFFu) * f + 0.5);
    b = (unsigned int)((col & 0xFFu) * f + 0.5);
    return (col & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

/* one quad in the LOCAL frame (metres: X right, Y up from the base, Z front), UVs given */
static int lm_quad(LmEm *e, int pal, const double *X, const double *Y, const double *Z, const double *U, const double *V,
                   unsigned int col)
{
    double x[4], y[4], z[4];
    LmBatch *q;
    int k;
    if (e->oom) return 0;
    for (k = 0; k < 4; k++) {
        x[k] = e->ax + (X[k] * e->rxu + Z[k] * e->fxu) * LM_UPM;
        z[k] = e->az + (X[k] * e->rzu + Z[k] * e->fzu) * LM_UPM;
        y[k] = e->by + Y[k] * LM_UPM;
    }
    q = lm_batch(e, lm_page(pal));
    if (!q) return 0;
    if (q->nq >= LM_CHUNK && !lm_flush(e, q)) return 0;
    col = lm_shade(col, x, y, z);
    for (k = 0; k < 4; k++) {
        const int o = (q->nq * 4 + k) * 5;
        q->v[o + 0] = (float)x[k]; q->v[o + 1] = (float)y[k]; q->v[o + 2] = (float)z[k];
        q->v[o + 3] = (float)U[k]; q->v[o + 4] = (float)V[k];
        q->light[q->nq * 4 + k] = col;
    }
    q->nq++;
    e->quads++;
    e->st->quads++;
    return 1;
}

/* a vertical wall from (x0,z0) to (x1,z1), y0..y1 at both ends (ya/yb tops may differ: a gable end) */
static int lm_wall(LmEm *e, int pal, double x0, double z0, double x1, double z1, double y0, double ya, double yb,
                   double u0, unsigned int col)
{
    const double L = sqrt((x1 - x0) * (x1 - x0) + (z1 - z0) * (z1 - z0));
    const double cw = lm_cell_w(pal), rh = lm_row_h(pal);
    const double X[4] = { x0, x1, x1, x0 }, Y[4] = { y0, y0, yb, ya }, Zc[4] = { z0, z1, z1, z0 };
    double U[4], V[4];
    int k;
    U[0] = U[3] = u0 / cw; U[1] = U[2] = (u0 + L) / cw;
    for (k = 0; k < 4; k++) V[k] = 1.0 - Y[k] / rh;
    return lm_quad(e, pal, X, Y, Zc, U, V, col);
}

/* a planar (roof / cap) quad, UVs from the plan position */
static int lm_cap_quad(LmEm *e, int pal, const double *X, const double *Y, const double *Z, unsigned int col)
{
    const double cw = lm_cell_w(pal);
    double U[4], V[4];
    int k;
    for (k = 0; k < 4; k++) { U[k] = (X[k] + Y[k] * 0.5) / cw; V[k] = (Z[k] - Y[k] * 0.5) / cw; }
    return lm_quad(e, pal, X, Y, Z, U, V, col);
}

/* ============================================================================
 * SECTION: frame
 * ========================================================================== */

/* minimum-area box of the ring (rotating over the convex hull's edges): unit axis (ux, uz), centre, half sizes
 * along the axis (ha) and across it (hb), all tile-local units */
static int lm_min_box(const double *x, const double *z, int n, double *ux, double *uz, double *cx, double *cz,
                      double *ha, double *hb)
{
    double hx[TD5_GEOB_RING_MAX], hz[TD5_GEOB_RING_MAX], best = 1e300;
    int idx[TD5_GEOB_RING_MAX], nh = 0, i, j, start = 0;
    if (n < 3 || n > TD5_GEOB_RING_MAX) return 0;
    /* gift wrap (n <= 64): the leftmost point, then the most clockwise successor */
    for (i = 1; i < n; i++) if (x[i] < x[start] || (x[i] == x[start] && z[i] < z[start])) start = i;
    i = start;
    do {
        int q = (i + 1) % n;
        idx[nh] = i; hx[nh] = x[i]; hz[nh] = z[i]; nh++;
        for (j = 0; j < n; j++) {
            const double c = (x[q] - x[i]) * (z[j] - z[i]) - (z[q] - z[i]) * (x[j] - x[i]);
            if (c < 0.0 || (c == 0.0 && hypot(x[j] - x[i], z[j] - z[i]) > hypot(x[q] - x[i], z[q] - z[i]))) q = j;
        }
        i = q;
    } while (i != start && nh < TD5_GEOB_RING_MAX);
    (void)idx;
    if (nh < 3) return 0;
    for (i = 0; i < nh; i++) {
        const int k2 = (i + 1) % nh;
        double ex = hx[k2] - hx[i], ez = hz[k2] - hz[i], L = sqrt(ex * ex + ez * ez);
        double a0 = 1e300, a1 = -1e300, b0 = 1e300, b1 = -1e300, A;
        if (L < 1e-6) continue;
        ex /= L; ez /= L;
        for (j = 0; j < nh; j++) {
            const double a = hx[j] * ex + hz[j] * ez, b = -hx[j] * ez + hz[j] * ex;
            if (a < a0) a0 = a;
            if (a > a1) a1 = a;
            if (b < b0) b0 = b;
            if (b > b1) b1 = b;
        }
        A = (a1 - a0) * (b1 - b0);
        if (A < best - 1e-6) {
            const double ma = 0.5 * (a0 + a1), mb = 0.5 * (b0 + b1);
            best = A;
            *ux = ex; *uz = ez;
            *cx = ma * ex - mb * ez; *cz = ma * ez + mb * ex;
            *ha = 0.5 * (a1 - a0); *hb = 0.5 * (b1 - b0);
        }
    }
    return best < 1e299;
}

/* ============================================================================
 * SECTION: pieces
 * ========================================================================== */

/* a ring of `n` points about (cx, cz): rectangle (n = 4, half sizes a / b) or ellipse (n sides), local metres */
static void lm_ring(int n, double cx, double cz, double a, double b, double *x, double *z)
{
    int k;
    if (n == 4) {
        x[0] = cx - a; z[0] = cz - b; x[1] = cx + a; z[1] = cz - b;
        x[2] = cx + a; z[2] = cz + b; x[3] = cx - a; z[3] = cz + b;
        return;
    }
    for (k = 0; k < n; k++) {
        const double t = 2.0 * LM_PI * ((double)k + 0.5) / (double)n;
        x[k] = cx + a * cos(t); z[k] = cz + b * sin(t);
    }
}

/* the band between ring rows A (scale sa about the centre, height ya) and B; walls when both scales are 1 */
static int lm_band(LmEm *e, int pal, const double *x, const double *z, int n, double cx, double cz,
                   double sa, double ya, double sb, double yb, unsigned int col)
{
    int k;
    double u0 = 0.0;
    for (k = 0; k < n; k++) {
        const int k2 = (k + 1) % n;
        const double ax0 = cx + (x[k] - cx) * sa, az0 = cz + (z[k] - cz) * sa;
        const double ax1 = cx + (x[k2] - cx) * sa, az1 = cz + (z[k2] - cz) * sa;
        const double bx0 = cx + (x[k] - cx) * sb, bz0 = cz + (z[k] - cz) * sb;
        const double bx1 = cx + (x[k2] - cx) * sb, bz1 = cz + (z[k2] - cz) * sb;
        if (sa == 1.0 && sb == 1.0) {
            if (!lm_wall(e, pal, ax0, az0, ax1, az1, ya, yb, yb, u0, col)) return 0;
            u0 += hypot(ax1 - ax0, az1 - az0);
        } else {
            const double X[4] = { ax0, ax1, bx1, bx0 }, Y[4] = { ya, ya, yb, yb }, Z[4] = { az0, az1, bz1, bz0 };
            if (!lm_cap_quad(e, pal, X, Y, Z, col)) return 0;
        }
    }
    return 1;
}

/* flat lid of a ring (a fan of degenerate quads from the centre: rings here are convex) */
static int lm_lid(LmEm *e, int pal, const double *x, const double *z, int n, double cx, double cz, double s, double y,
                  unsigned int col)
{
    int k;
    for (k = 0; k < n; k++) {
        const int k2 = (k + 1) % n;
        const double X[4] = { cx, cx + (x[k] - cx) * s, cx + (x[k2] - cx) * s, cx + (x[k2] - cx) * s };
        const double Z[4] = { cz, cz + (z[k] - cz) * s, cz + (z[k2] - cz) * s, cz + (z[k2] - cz) * s };
        const double Y[4] = { y, y, y, y };
        if (!lm_cap_quad(e, pal, X, Y, Z, col)) return 0;
    }
    return 1;
}

/* a ring prism with a cap: walls y0..yw, then the cap's rows to y1 */
static int lm_prism(LmEm *e, const LmPiece *p, const double *x, const double *z, int n, double cx, double cz,
                    double y0, double yw, double y1, int cap)
{
    static const double k_dome_s[] = { 1.0, 0.966, 0.866, 0.707, 0.5, 0.259, 0.0 };
    static const double k_dome_h[] = { 0.0, 0.259, 0.5, 0.707, 0.866, 0.966, 1.0 };
    static const double k_onion_s[] = { 1.0, 1.15, 1.2, 1.08, 0.82, 0.5, 0.22, 0.08, 0.0 };
    static const double k_onion_h[] = { 0.0, 0.12, 0.26, 0.4, 0.55, 0.68, 0.8, 0.9, 1.0 };
    const int wp = p->page, cp = p->cap_page;
    const unsigned int wc = p->col, cc = p->cap_col;
    int k;
    if (yw > y0 && !lm_band(e, wp, x, z, n, cx, cz, 1.0, y0, 1.0, yw, wc)) return 0;
    if (cap == LMC_NONE) return 1;
    if (cap == LMC_FLAT || !(y1 > yw)) return lm_lid(e, cp, x, z, n, cx, cz, 1.0, yw, cc);
    switch (cap) {
    case LMC_PYRAMID: case LMC_CONE: case LMC_SPIRE:
        return lm_band(e, cp, x, z, n, cx, cz, 1.0, yw, 0.0, y1, cc);
    case LMC_MANSARD:
        if (!lm_band(e, cp, x, z, n, cx, cz, 1.0, yw, 0.72, y1, cc)) return 0;
        return lm_lid(e, cp, x, z, n, cx, cz, 0.72, y1, cc);
    case LMC_ONION:
        for (k = 0; k + 1 < (int)(sizeof k_onion_s / sizeof k_onion_s[0]); k++)
            if (!lm_band(e, cp, x, z, n, cx, cz, k_onion_s[k], yw + (y1 - yw) * k_onion_h[k],
                         k_onion_s[k + 1], yw + (y1 - yw) * k_onion_h[k + 1], cc)) return 0;
        return 1;
    default:     /* dome (and hip / gable / barrel on a non-rectangle) */
        for (k = 0; k + 1 < (int)(sizeof k_dome_s / sizeof k_dome_s[0]); k++)
            if (!lm_band(e, cp, x, z, n, cx, cz, k_dome_s[k], yw + (y1 - yw) * k_dome_h[k],
                         k_dome_s[k + 1], yw + (y1 - yw) * k_dome_h[k + 1], cc)) return 0;
        return 1;
    }
}

/* a rectangle (centre cx/cz, half a along X, b along Z) with a ridge cap: hip, gable or barrel along the long
 * axis (axis: 1 = X, 2 = Z, 0 = the longer) */
static int lm_ridge_box(LmEm *e, const LmPiece *p, double cx, double cz, double a, double b, double y0, double yw,
                        double y1, int cap, int axis)
{
    double x[4], z[4];
    const int alongx = axis == 1 || (axis == 0 && a >= b);
    const double L = alongx ? a : b, W = alongx ? b : a;          /* half length along the ridge, half width */
    const int cp = p->cap_page;
    const unsigned int cc = p->cap_col;
    int k;
    lm_ring(4, cx, cz, a, b, x, z);
    if (yw > y0 && !lm_band(e, p->page, x, z, 4, cx, cz, 1.0, y0, 1.0, yw, p->col)) return 0;
    /* local helpers in (s along the ridge, t across) -> (X, Z) */
#define LM_PX(s, t) (alongx ? cx + (s) : cx + (t))
#define LM_PZ(s, t) (alongx ? cz + (t) : cz + (s))
    if (cap == LMC_BARREL) {
        const int R = 6;
        for (k = 0; k < R; k++) {
            const double t0 = LM_PI * k / R, t1 = LM_PI * (k + 1) / R;
            const double c0 = -W * cos(t0), c1 = -W * cos(t1), h0 = yw + (y1 - yw) * sin(t0), h1 = yw + (y1 - yw) * sin(t1);
            const double X[4] = { LM_PX(-L, c0), LM_PX(L, c0), LM_PX(L, c1), LM_PX(-L, c1) };
            const double Z[4] = { LM_PZ(-L, c0), LM_PZ(L, c0), LM_PZ(L, c1), LM_PZ(-L, c1) };
            const double Y[4] = { h0, h0, h1, h1 };
            if (!lm_cap_quad(e, cp, X, Y, Z, cc)) return 0;
            {   /* the two end lunettes, a fan from the base midpoint */
                const double s2[2] = { -L, L };
                int q;
                for (q = 0; q < 2; q++) {
                    const double Xe[4] = { LM_PX(s2[q], 0.0), LM_PX(s2[q], c0), LM_PX(s2[q], c1), LM_PX(s2[q], c1) };
                    const double Ze[4] = { LM_PZ(s2[q], 0.0), LM_PZ(s2[q], c0), LM_PZ(s2[q], c1), LM_PZ(s2[q], c1) };
                    const double Ye[4] = { yw, h0, h1, h1 };
                    if (!lm_cap_quad(e, p->page, Xe, Ye, Ze, p->col)) return 0;
                }
            }
        }
        return 1;
    }
    {
        const double rs = (cap == LMC_HIP) ? (L > W ? L - W : 0.0) : L;     /* ridge half length */
        /* the two long slopes */
        const double X1[4] = { LM_PX(-L, -W), LM_PX(L, -W), LM_PX(rs, 0.0), LM_PX(-rs, 0.0) };
        const double Z1[4] = { LM_PZ(-L, -W), LM_PZ(L, -W), LM_PZ(rs, 0.0), LM_PZ(-rs, 0.0) };
        const double X2[4] = { LM_PX(L, W), LM_PX(-L, W), LM_PX(-rs, 0.0), LM_PX(rs, 0.0) };
        const double Z2[4] = { LM_PZ(L, W), LM_PZ(-L, W), LM_PZ(-rs, 0.0), LM_PZ(rs, 0.0) };
        const double Y[4] = { yw, yw, y1, y1 };
        int q;
        if (!lm_cap_quad(e, cp, X1, Y, Z1, cc) || !lm_cap_quad(e, cp, X2, Y, Z2, cc)) return 0;
        for (q = 0; q < 2; q++) {           /* the ends: a hip triangle (roof page) or a gable (wall page) */
            const double sg = q ? 1.0 : -1.0;
            const double Xe[4] = { LM_PX(sg * L, -W), LM_PX(sg * L, W), LM_PX(sg * rs, 0.0), LM_PX(sg * rs, 0.0) };
            const double Ze[4] = { LM_PZ(sg * L, -W), LM_PZ(sg * L, W), LM_PZ(sg * rs, 0.0), LM_PZ(sg * rs, 0.0) };
            const double Ye[4] = { yw, yw, y1, y1 };
            if (!lm_cap_quad(e, cap == LMC_HIP ? cp : p->page, Xe, Ye, Ze, cap == LMC_HIP ? cc : p->col)) return 0;
        }
    }
#undef LM_PX
#undef LM_PZ
    return 1;
}

/* a box piece with any cap, centre (cx, cz), half a along X, b along Z */
static int lm_box(LmEm *e, const LmPiece *p, double cx, double cz, double a, double b, double y0, double y1, int cap,
                  double cap_m)
{
    const double yw = y1 - (cap == LMC_FLAT || cap == LMC_NONE ? 0.0 : cap_m);
    double x[LM_SIDES_MAX], z[LM_SIDES_MAX];
    if (cap == LMC_HIP || cap == LMC_GABLE || cap == LMC_BARREL) return lm_ridge_box(e, p, cx, cz, a, b, y0, yw, y1, cap, p->axis);
    if (cap == LMC_DOME || cap == LMC_ONION) {           /* walls square, the dome on an inscribed 16-gon */
        double ex[16], ez[16];
        lm_ring(4, cx, cz, a, b, x, z);
        if (yw > y0 && !lm_band(e, p->page, x, z, 4, cx, cz, 1.0, y0, 1.0, yw, p->col)) return 0;
        if (!lm_lid(e, p->page, x, z, 4, cx, cz, 1.0, yw, p->col)) return 0;
        lm_ring(16, cx, cz, a, b, ex, ez);
        return lm_prism(e, p, ex, ez, 16, cx, cz, yw, yw, y1, cap);
    }
    lm_ring(4, cx, cz, a, b, x, z);
    return lm_prism(e, p, x, z, 4, cx, cz, y0, yw, y1, cap);
}

static int lm_cyl(LmEm *e, const LmPiece *p, double cx, double cz, double a, double b, double y0, double y1, int cap,
                  double cap_m)
{
    double x[LM_SIDES_MAX], z[LM_SIDES_MAX];
    const double yw = y1 - (cap == LMC_FLAT || cap == LMC_NONE ? 0.0 : cap_m);
    lm_ring(p->sides, cx, cz, a, b, x, z);
    return lm_prism(e, p, x, z, p->sides, cx, cz, y0, yw, y1, cap);
}

/* a portico on the piece rectangle: stylobate, a row of columns near its front (+Z) edge, entablature, pediment */
static int lm_portico(LmEm *e, const LmPiece *p, double cx, double cz, double a, double b, double y0, double y1)
{
    const double h = y1 - y0;
    double sty = 0.06 * h, ent = 0.12 * h, ped = p->cap_m > 0.0 ? p->cap_m : 0.18 * h;
    const int N = p->columns;
    const double pitch = 2.0 * a / (double)N;
    double r = 0.22 * pitch, ycol0, ycol1;
    LmPiece q = *p;
    int k;
    if (sty < 0.3) sty = 0.3;
    if (sty > 1.2) sty = 1.2;
    if (r > 0.8) r = 0.8;
    if (r > 0.45 * b) r = 0.45 * b;
    ycol0 = y0 + sty; ycol1 = y1 - ent - ped;
    if (!(ycol1 > ycol0 + 1.0)) { ped = 0.0; ycol1 = y1 - ent; }
    q.cap_page = q.page; q.cap_col = q.col;
    if (!lm_box(e, &q, cx, cz, a, b, y0, ycol0, LMC_FLAT, 0.0)) return 0;                     /* stylobate */
    q.sides = 8;
    for (k = 0; k < N; k++) {
        const double px = cx - a + pitch * (k + 0.5), pz = cz + b - 1.6 * r;
        if (!lm_cyl(e, &q, px, pz, r, r, ycol0, ycol1, LMC_NONE, 0.0)) return 0;
    }
    if (!lm_box(e, &q, cx, cz, a, b, ycol1, ycol1 + ent, LMC_FLAT, 0.0)) return 0;           /* entablature */
    if (ped > 0.0) {                        /* the pediment: a gable across X, its triangle facing front */
        LmPiece g = *p;
        g.axis = 1;
        if (!lm_ridge_box(e, &g, cx, cz, a, b, ycol1 + ent, ycol1 + ent, ycol1 + ent + ped, LMC_GABLE, 1)) return 0;
    }
    return 1;
}

/* stairs: `steps` slabs rising toward the back, the lowest the whole depth */
static int lm_steps(LmEm *e, const LmPiece *p, double cx, double cz, double a, double b, double y0, double y1)
{
    const int N = p->steps;
    const double sh = (y1 - y0) / N, sd = 2.0 * b / N;
    LmPiece q = *p;
    int k;
    q.cap_page = q.page; q.cap_col = q.col;
    for (k = 0; k < N; k++) {
        const double d = 2.0 * b - k * sd;                 /* this step's depth, back edge fixed */
        if (!lm_box(e, &q, cx, cz - b + 0.5 * d, a, 0.5 * d, y0 + k * sh, y0 + (k + 1) * sh, LMC_FLAT, 0.0)) return 0;
    }
    return 1;
}

/* ============================================================================
 * SECTION: emit
 * ========================================================================== */

int td5_roam_lmlib_emit(TG_TileCtx *c, const TD5_RoamLmLib *L, int ei, const double *rx, const double *rz, int n,
                        double by, const double *plaza, const double *street, int sb, TD5_RoamLmLibStats *st)
{
    double fdx = 0.0, fdz = 0.0;
    int facing_rule = 1;
    const LmEntry *E;
    LmEm em;
    double ux = 1.0, uz = 0.0, bcx = 0.0, bcz = 0.0, ha = 0.0, hb = 0.0, fx, fz;
    int k, ok = 1, dropped_detail = 0, warned = 0, q0, n_laid = 0, n_road = 0, n_det = 0;
    if (!L || ei < 0 || ei >= L->n || n < 3) return 1;
    E = &L->e[ei];
    if (!lm_min_box(rx, rz, n, &ux, &uz, &bcx, &bcz, &ha, &hb)) return 1;
    /* the front: of the box's four sides, the one whose outward normal best meets the facing direction */
    if (E->base.facing_fixed) {
        const double t = E->base.facing_deg * LM_PI / 180.0;
        fdx = -sin(t); fdz = cos(t);           /* compass -> game frame (x = -east, z = north) */
        facing_rule = 2;
    } else {
        const double *first = E->base.facing_pref ? street : plaza, *second = E->base.facing_pref ? plaza : street;
        const double *d = first ? first : second;
        if (d) { fdx = d[0]; fdz = d[1]; }
        facing_rule = d == plaza && d ? 0 : 1;
    }
    {
        const double cand[4][2] = { { ux, uz }, { -ux, -uz }, { -uz, ux }, { uz, -ux } };
        double best = -1e300;
        int bi = 0;
        if (fdx == 0.0 && fdz == 0.0) { fdx = -uz; fdz = ux; }     /* no direction: across the long axis */
        for (k = 0; k < 4; k++) {
            /* front "long": a side along the box axis of the larger extent (k 0/1 face along +-u, so their side runs
             * across: long when hb > ha); "short" the other pair */
            const int side_long = (k < 2) ? (hb >= ha) : (ha > hb);
            const double d = cand[k][0] * fdx + cand[k][1] * fdz;
            if (E->base.front_side == 1 && !side_long) continue;
            if (E->base.front_side == 2 && side_long) continue;
            if (d > best) { best = d; bi = k; }
        }
        fx = cand[bi][0]; fz = cand[bi][1];
        memset(&em, 0, sizeof em);
        em.hd = (bi < 2 ? ha : hb) / LM_UPM;
        em.hw = (bi < 2 ? hb : ha) / LM_UPM;
    }
    if (facing_rule == 0) st->facing_plaza++; else if (facing_rule == 1) st->facing_road++; else st->facing_fixed++;
    em.c = c; em.st = st; em.sb = sb;
    em.ax = bcx; em.az = bcz; em.fxu = fx; em.fzu = fz;
    em.rxu = fz; em.rzu = -fx;                                     /* right = front turned a quarter clockwise */
    em.by = by;
    em.bat = (LmBatch *)malloc(LM_BATCHES * sizeof(LmBatch));
    if (!em.bat) return 0;
    st->placed++;
    q0 = st->quads;
    if (E->nmq > 0) {                                   /* a drop-in mesh wins over the pieces */
        const double sx = (E->mesh_fit && E->mx1 > E->mx0) ? 2.0 * em.hw / (E->mx1 - E->mx0) : 1.0;
        const double sz = (E->mesh_fit && E->mz1 > E->mz0) ? 2.0 * em.hd / (E->mz1 - E->mz0) : 1.0;
        double plx[4], plz[4];
        int j0;
        k = 0;
        for (j0 = 0; j0 < 4; j0++) {            /* the guard: the mesh's fitted plan against the drivable surface */
            const double lx = ((j0 == 1 || j0 == 2) ? E->mx1 : E->mx0) * sx, lz = (j0 >= 2 ? E->mz1 : E->mz0) * sz;
            plx[j0] = em.ax + (lx * em.rxu + lz * em.fxu) * LM_UPM;
            plz[j0] = em.az + (lx * em.rzu + lz * em.fzu) * LM_UPM;
        }
        if (roam_ctx_on_road(c, plx, plz, 4)) { st->piece_road++; n_road++; k = E->nmq; }
        else st->by_mesh++;
        for (k = (k == E->nmq) ? k : 0; k < E->nmq && ok; k++) {
            const LmMQuad *m = &E->mq[k];
            double X[4], Y[4], Z[4], U[4], V[4];
            int j;
            for (j = 0; j < 4; j++) {
                X[j] = m->p[j][0] * sx; Y[j] = m->p[j][1]; Z[j] = m->p[j][2] * sz;
                U[j] = m->t[j][0]; V[j] = m->t[j][1];
            }
            ok = lm_quad(&em, m->page, X, Y, Z, U, V, 0xFFFFFFFFu);
        }
    } else {
        int pass;
        for (pass = 0; pass < 2 && ok; pass++)          /* the main pieces first, the detail after (the budget) */
            for (k = 0; k < E->np && ok; k++) {
                const LmPiece *p = &E->p[k];
                const double w = p->wfrac ? p->w * 2.0 * em.hw : p->w, d = p->dfrac ? p->d * 2.0 * em.hd : p->d;
                const double a = 0.5 * w, b = 0.5 * d;
                const double cx = p->u * em.hw;
                double cz = p->v * em.hd;
                double plx[4], plz[4];
                int j;
                if ((p->detail != 0) != (pass == 1)) continue;
                if (p->detail && (!L->detail || em.quads > E->max_quads)) {
                    st->detail_drop++;
                    dropped_detail = 1;
                    n_det++;
                    continue;
                }
                if (p->align == 1) cz = p->v * em.hd - b;          /* its front face on the line v */
                else if (p->align == -1) cz = p->v * em.hd + b;
                /* the guard: the piece's plan at its base height against the drivable surface */
                for (j = 0; j < 4; j++) {
                    const double lx = cx + ((j == 1 || j == 2) ? a : -a), lz = cz + (j >= 2 ? b : -b);
                    plx[j] = em.ax + (lx * em.rxu + lz * em.fxu) * LM_UPM;
                    plz[j] = em.az + (lx * em.rzu + lz * em.fzu) * LM_UPM;
                }
                /* the census rule (td5_roam_scenery.c sc_census_record): no face's plan on the drivable surface at any
                 * height, so a vault or a cornice over a drive counts as standing on it */
                if (roam_ctx_on_road(c, plx, plz, 4)) {
                    st->piece_road++;
                    n_road++;
                    continue;
                }
                {
                    const double y0 = p->y0 <= 0.0 ? -LM_SINK_M : p->y0;
                    switch (p->kind) {
                    case LK_BOX:     ok = lm_box(&em, p, cx, cz, a, b, y0, p->y1, p->cap, p->cap_m); break;
                    case LK_CYL:     ok = lm_cyl(&em, p, cx, cz, a, b, y0, p->y1, p->cap, p->cap_m); break;
                    case LK_SPIRE:   ok = lm_cyl(&em, p, cx, cz, a, b, y0, p->y1, LMC_SPIRE, p->y1 - p->y0); break;
                    case LK_DOME:    ok = lm_cyl(&em, p, cx, cz, a, b, y0, p->y1, p->cap, p->cap_m); break;
                    case LK_PORTICO: ok = lm_portico(&em, p, cx, cz, a, b, y0, p->y1); break;
                    default:         ok = lm_steps(&em, p, cx, cz, a, b, y0, p->y1); break;
                    }
                }
                st->pieces++;
                n_laid++;
                if (em.quads > E->max_quads && !warned) { warned = 1; st->cap_warn++; }
            }
    }
    for (k = 0; k < em.nb && ok; k++) ok = lm_flush(&em, &em.bat[k]);
    free(em.bat);
    if (dropped_detail && !warned && em.quads > E->max_quads) st->cap_warn++;
    TD5_LOG_I(LOG_TAG, "[ROAM LMLIB] %s laid: %s, box %.0f x %.0f m, front (%.2f,%.2f) by %s, pieces %d laid / %d on a "
              "road / %d detail dropped, %d quads%s", E->id, E->nmq ? "mesh" : "pieces", 2.0 * em.hw, 2.0 * em.hd, fx, fz,
              facing_rule == 0 ? "plaza" : facing_rule == 1 ? "street" : "entry", n_laid, n_road, n_det, st->quads - q0,
              warned ? " (OVER max_quads)" : "");
    return ok && !em.oom;
}
