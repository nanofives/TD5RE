/* td5_font.c -- runtime TTF glyph cache (stb_truetype). See td5_font.h.
 *
 * [S13] Rasterises the menu font straight from its TrueType outlines at the
 * requested pixel size into a shared GPU atlas page, so menu text stays crisp
 * at any window resolution (no bitmap/MSDF round-trip). Glyphs are cached by
 * (codepoint, rounded cap-pixel size); the atlas is re-uploaded only when new
 * glyphs are added. Trial fonts (MontBlanc Trial) replace the symbol glyphs
 * they withhold with an identical "TRIAL TEXT" watermark -- those (and any
 * truly-missing glyph) are detected at init and rendered from a fallback face.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "td5_platform.h"   /* td5_plat_render_upload_texture, TD5_LOG_* */
#include "td5_mods.h"   /* [round F FF] MODS folder: td5_mods_fopen */
#include "td5_font.h"
#include "td5_config.h"     /* td5_env_* knobs */
#include "td5_page_map.h"   /* TD5_FONT_ATLAS_PAGE_A / _B */

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#define LOG_TAG "frontend"   /* route to frontend.log (the "font" tag has no sink) */

#define ATLAS_W    2048
#define ATLAS_H    2048
#define ATLAS_PAGES_MAX 2     /* [round Y YD] page A, then page B once A fills */
#define GLYPH_PAD  1
#define CACHE_N    16384      /* power of two; open-addressing glyph cache (2 pages) */
#define CACHE_FULL (CACHE_N / 4 * 3)  /* load-factor ceiling: past it, evict a page */
#define DIRTY_MAX  32         /* dirty rectangles per page between two flushes */

#define MENU_TTF      "re/assets/frontend/menu.ttf"
#define HUD_TTF       "re/assets/frontend/hud.ttf"   /* in-race HUD overlay font (Rajdhani) */
#define TITLE_TTF     "re/assets/frontend/title.ttf" /* frontend screen-header font (Lunatica) */
#define FALLBACK_TTF  "C:\\Windows\\Fonts\\arialbd.ttf"

typedef struct { int key; int used; td5_glyph g; } GlyphEntry;

static int            s_tried = 0, s_ok = 0;
static stbtt_fontinfo s_primary, s_fallback;
static int            s_have_fb = 0;
static unsigned char *s_primary_buf = NULL, *s_fallback_buf = NULL;
static float          s_cap_primary = 1.0f, s_cap_fallback = 1.0f;
static uint8_t        s_use_fb[256];        /* 1 = route codepoint to fallback
                                             * [I18N] covers Latin-1 accents too */

/* Secondary HUD face (Rajdhani). Shares the atlas + glyph cache with the menu
 * face — collisions are avoided by tagging the cache key with the face id (see
 * font_rasterize). No trial-watermark routing (Rajdhani is a complete font); any
 * truly-missing glyph routes to the same arialbd fallback. */
static int            s_hud_tried = 0, s_hud_ok = 0;
static stbtt_fontinfo s_hud_primary;
static unsigned char *s_hud_buf = NULL;
static float          s_hud_cap = 1.0f;

/* Tertiary title face (Lunatica). Same shared-atlas scheme as the HUD face;
 * cache key tagged with face id 2 (see font_rasterize). Any glyph the display
 * font lacks routes to the same arialbd fallback. */
static int            s_title_tried = 0, s_title_ok = 0;
static stbtt_fontinfo s_title_primary;
static unsigned char *s_title_buf = NULL;
static float          s_title_cap = 1.0f;

/* [round Y YD 2026-12-01] ATLAS PAGES + DIRTY RECTANGLES.
 *
 * Before: one 2048x2048 page, re-uploaded WHOLE (16 MB) by every
 * td5_font_flush_uploads() that followed a new glyph. Every text draw calls the
 * flush between its rasterise and draw passes, so a screen whose strings are
 * all new (first frame of a screen, a language switch, the geo map's street
 * names) paid 16 MB per string. A full page was wiped and rebuilt, glyph cache
 * and all, and if one frame needed more than a page it wiped again mid-frame.
 *
 * Now: each page keeps the rectangles written since the last flush and the
 * flush sends only those (td5_plat_render_update_texture_rect). A full page
 * makes room by EVICTING THE LEAST RECENTLY USED PAGE (stamp = present count
 * of the last glyph lookup that landed on it): page B is opened the first
 * time A fills; after that the LRU page is cleared, its glyphs dropped from
 * the cache, and packing restarts there. A page used in the current frame is
 * only evicted when every page was (logged), since glyph quads recorded
 * earlier in the frame may still sample it.
 *
 * A/B knobs (read once): TD5RE_FONT_RECT_UPLOAD=0 sends the whole page on
 * every flush again; TD5RE_FONT_ATLAS_PAGES=1 restores the single page wiped
 * when full. Dev diagnostics: TD5RE_FONT_STATS=1 logs every flush that sent
 * bytes (bytes, rectangles, microseconds); TD5RE_FONT_ATLAS_ROWS=N packs only
 * the top N rows of each page, to exercise the full-page path on purpose. */
typedef struct { int x0, y0, x1, y1; } DirtyRect;
typedef struct {
    uint32_t *px;               /* ATLAS_W*ATLAS_H BGRA32 (A8R8G8B8); NULL until used */
    int       cur_x, cur_y, shelf_h;
    int       uploaded;         /* has had its first whole-page upload */
    int       whole_dirty;      /* next flush sends the whole page (first use / cleared) */
    int       ndirty;
    DirtyRect dirty[DIRTY_MAX];
    uint32_t  last_used;        /* td5_plat_present_count() of the last lookup on it */
    int       glyphs;           /* glyphs with texels on this page */
} AtlasPage;

static const int      k_atlas_page_id[ATLAS_PAGES_MAX] = { TD5_FONT_ATLAS_PAGE_A, TD5_FONT_ATLAS_PAGE_B };
static AtlasPage      s_pages[ATLAS_PAGES_MAX];
static int            s_cur_page = 0;       /* page new glyphs are packed into */
static int            s_npages = ATLAS_PAGES_MAX;
static int            s_rect_upload = 1;
static int            s_stats = 0;
static int            s_atlas_rows = ATLAS_H;
static int            s_any_dirty = 0;
static int            s_cache_count = 0;
static GlyphEntry     s_cache[CACHE_N];

/* Cumulative counters, printed by the TD5RE_FONT_STATS lines. */
static uint64_t       s_st_bytes = 0, s_st_us = 0;
static unsigned       s_st_flushes = 0, s_st_rects = 0, s_st_glyphs = 0, s_st_evicts = 0;

/* ---- helpers ------------------------------------------------------------- */

static unsigned char *read_file(const char *path, long *out_len)
{
    FILE *f = td5_mods_fopen(path, "rb");   /* [round F FF] */
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    unsigned char *buf = (unsigned char *)malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return NULL; }
    if (out_len) *out_len = n;
    return buf;
}

static float cap_units(stbtt_fontinfo *fi)
{
    int x0, y0, x1, y1;
    if (stbtt_GetCodepointBox(fi, 'H', &x0, &y0, &x1, &y1) && y1 > 0)
        return (float)y1;
    int asc, desc, gap;
    stbtt_GetFontVMetrics(fi, &asc, &desc, &gap);
    return (asc > 0) ? (float)asc * 0.7f : 1.0f;
}

/* [I18N 2026-07-22] Spanish accent policy: drop the acute accent from vowels and
 * render the plain base vowel (á→a … Ú→U). The menu font (MontBlanc Trial)
 * watermarks its accented glyphs anyway, and dropping the accent reads fine in a
 * stylised game menu. ñ/Ñ and ¿/¡ are NOT folded — they carry meaning and now
 * have real outlines in menu.ttf (see re/tools/build_es_menu_font.py). Applied at
 * every codepoint entry point below so draw + measure across all three faces agree. */
static int fold_accent_cp(int cp)
{
    switch (cp) {
        case 0xE1: return 'a';  /* á */
        case 0xE9: return 'e';  /* é */
        case 0xED: return 'i';  /* í */
        case 0xF3: return 'o';  /* ó */
        case 0xFA: return 'u';  /* ú */
        case 0xC1: return 'A';  /* Á */
        case 0xC9: return 'E';  /* É */
        case 0xCD: return 'I';  /* Í */
        case 0xD3: return 'O';  /* Ó */
        case 0xDA: return 'U';  /* Ú */
        default:   return cp;
    }
}

static void pick_font(int cp, stbtt_fontinfo **fi, float *cap)
{
    if (cp >= 0 && cp < 256 && s_use_fb[cp] && s_have_fb) {
        /* Missing or trial-watermarked in the menu face (detect_watermark now
         * scans the full Latin-1 range, so accents route here too). */
        *fi = &s_fallback; *cap = s_cap_fallback;
    } else if (cp >= 256 && s_have_fb &&
               stbtt_FindGlyphIndex(&s_primary, cp) == 0) {
        /* [I18N] Out-of-table codepoints fall back per-glyph when truly
         * missing, same scheme as pick_hud_font. */
        *fi = &s_fallback; *cap = s_cap_fallback;
    } else {
        *fi = &s_primary;  *cap = s_cap_primary;
    }
}

static uint64_t fnv1a(const unsigned char *d, int n)
{
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < n; i++) { h ^= d[i]; h *= 1099511628211ULL; }
    return h;
}

/* Detect the codepoints the primary face withholds (missing, or replaced by a
 * single repeated trial-watermark glyph) and route them to the fallback. */
static void detect_watermark(void)
{
    /* [I18N 2026-07-21] Range extended 127 -> 256: MontBlanc Trial watermarks
     * its accented Latin-1 glyphs too (Ñ/Á rendered as the "TRIAL FONT" mark
     * in the es-AR menus), and those must route to the fallback the same way. */
    static uint64_t hash[256];
    static unsigned char tmp[96 * 96];
    float scale = 28.0f / s_cap_primary;
    for (int cp = 33; cp < 256; cp++) {
        hash[cp] = 0;
        if (cp >= 127 && cp < 0xA1) continue;   /* C1 controls: not glyphs */
        if (stbtt_FindGlyphIndex(&s_primary, cp) == 0) { s_use_fb[cp] = 1; continue; }
        int ix0, iy0, ix1, iy1;
        stbtt_GetCodepointBitmapBox(&s_primary, cp, scale, scale, &ix0, &iy0, &ix1, &iy1);
        int w = ix1 - ix0, h = iy1 - iy0;
        if (w <= 0 || h <= 0 || w > 96 || h > 96) continue;
        memset(tmp, 0, (size_t)(w * h));
        stbtt_MakeCodepointBitmap(&s_primary, tmp, w, h, w, scale, scale, cp);
        unsigned char hdr[2] = { (unsigned char)w, (unsigned char)h };
        uint64_t hh = fnv1a(hdr, 2) ^ fnv1a(tmp, w * h);
        hash[cp] = hh;
    }
    /* A watermark glyph maps onto many codepoints -> identical raster repeats. */
    for (int cp = 33; cp < 256; cp++) {
        if (!hash[cp]) continue;
        int n = 0;
        for (int o = 33; o < 256; o++) if (hash[o] == hash[cp]) n++;
        if (n >= 3) s_use_fb[cp] = 1;
    }
}

/* ---- public -------------------------------------------------------------- */

int td5_font_ready(void)
{
    if (s_tried) return s_ok;
    s_tried = 1;

    long len = 0;
    s_primary_buf = read_file(MENU_TTF, &len);
    if (!s_primary_buf ||
        !stbtt_InitFont(&s_primary, s_primary_buf,
                        stbtt_GetFontOffsetForIndex(s_primary_buf, 0))) {
        TD5_LOG_W(LOG_TAG, "menu TTF not loaded (%s) -- falling back to MSDF/bitmap font", MENU_TTF);
        s_ok = 0;
        return 0;
    }
    s_cap_primary = cap_units(&s_primary);

    s_fallback_buf = read_file(FALLBACK_TTF, &len);
    if (s_fallback_buf &&
        stbtt_InitFont(&s_fallback, s_fallback_buf,
                       stbtt_GetFontOffsetForIndex(s_fallback_buf, 0))) {
        s_have_fb = 1;
        s_cap_fallback = cap_units(&s_fallback);
    }

    memset(s_use_fb, 0, sizeof(s_use_fb));
    if (s_have_fb) detect_watermark();

    memset(s_pages, 0, sizeof(s_pages));
    s_pages[0].px = (uint32_t *)calloc((size_t)ATLAS_W * ATLAS_H, 4);
    if (!s_pages[0].px) { s_ok = 0; return 0; }
    s_pages[0].whole_dirty = 1;
    s_cur_page = 0;
    memset(s_cache, 0, sizeof(s_cache));
    s_cache_count = 0;
    s_rect_upload = td5_env_flag_on("TD5RE_FONT_RECT_UPLOAD");
    s_npages      = td5_env_int("TD5RE_FONT_ATLAS_PAGES", ATLAS_PAGES_MAX, 1, ATLAS_PAGES_MAX);
    s_atlas_rows  = td5_env_int("TD5RE_FONT_ATLAS_ROWS", ATLAS_H, 64, ATLAS_H);
#ifndef TD5RE_RELEASE
    s_stats       = td5_env_flag_off("TD5RE_FONT_STATS");
#endif
    TD5_LOG_I(LOG_TAG, "font atlas: %dx%d, pages=%d (%d,%d), rect uploads=%d, rows=%d",
              ATLAS_W, ATLAS_H, s_npages, k_atlas_page_id[0], k_atlas_page_id[1],
              s_rect_upload, s_atlas_rows);

    int fb_n = 0;
    for (int i = 0; i < 128; i++) fb_n += s_use_fb[i];
    TD5_LOG_I(LOG_TAG, "menu TTF loaded: %s (cap_units=%.0f, fallback=%d, watermark/missing=%d)",
              MENU_TTF, s_cap_primary, s_have_fb, fb_n);
    s_ok = 1;
    return 1;
}

static GlyphEntry *cache_slot(int key)
{
    uint32_t i = ((uint32_t)key * 2654435761u) & (CACHE_N - 1);
    for (int probe = 0; probe < CACHE_N; probe++) {
        GlyphEntry *e = &s_cache[i];
        if (!e->used || e->key == key) return e;
        i = (i + 1) & (CACHE_N - 1);
    }
    return &s_cache[0];   /* full (shouldn't happen: CACHE_FULL evicts first) */
}

static int page_index_of(int page_id)
{
    for (int i = 0; i < ATLAS_PAGES_MAX; i++)
        if (k_atlas_page_id[i] == page_id) return i;
    return -1;
}

/* Clear page `pi` and drop every cached glyph whose texels live on it. Glyphs
 * with no texels (spaces) carry only metrics and stay. The open-addressing
 * table is rebuilt rather than punched, so no probe chain is broken. With
 * `drop_all` the whole cache goes (the single-page wipe of old). */
static void atlas_clear_page(int pi, int drop_all)
{
    AtlasPage *p = &s_pages[pi];
    const int page_id = k_atlas_page_id[pi];
    int kept = 0, dropped = 0;

    if (p->px) memset(p->px, 0, (size_t)ATLAS_W * ATLAS_H * 4);
    p->cur_x = p->cur_y = p->shelf_h = 0;
    p->ndirty = 0;
    p->whole_dirty = 1;
    p->glyphs = 0;
    s_any_dirty = 1;

    if (drop_all) {
        dropped = s_cache_count;
        memset(s_cache, 0, sizeof(s_cache));
        s_cache_count = 0;
        for (int i = 0; i < ATLAS_PAGES_MAX; i++) s_pages[i].glyphs = 0;
    } else {
        GlyphEntry *keep = (GlyphEntry *)malloc(sizeof(GlyphEntry) * ((size_t)s_cache_count + 1));
        for (int i = 0; i < CACHE_N; i++) {
            GlyphEntry *e = &s_cache[i];
            if (!e->used) continue;
            if (e->g.w > 0.0f && e->g.page == page_id) { dropped++; continue; }
            if (keep) keep[kept++] = *e;
        }
        memset(s_cache, 0, sizeof(s_cache));
        s_cache_count = 0;
        for (int i = 0; i < kept; i++) {
            GlyphEntry *e = cache_slot(keep[i].key);
            *e = keep[i];
            s_cache_count++;
        }
        free(keep);
    }
    s_st_evicts++;
    TD5_LOG_I(LOG_TAG, "font atlas: page %d cleared (%s), %d glyphs dropped, %d kept, eviction #%u",
              page_id, drop_all ? "single-page wipe" : "LRU eviction", dropped, kept, s_st_evicts);
}

/* The page new glyphs go to is full (or the cache is): make room. */
static void atlas_make_room(void)
{
    const uint32_t now = td5_plat_present_count();
    int pi, victim = -1;

    if (s_npages <= 1) {                      /* TD5RE_FONT_ATLAS_PAGES=1: old wipe */
        atlas_clear_page(0, 1);
        s_cur_page = 0;
        return;
    }
    /* A page never used yet is free room: open it. */
    for (pi = 0; pi < s_npages; pi++) {
        if (!s_pages[pi].px) {
            s_pages[pi].px = (uint32_t *)calloc((size_t)ATLAS_W * ATLAS_H, 4);
            if (!s_pages[pi].px) break;        /* out of memory: evict instead */
            s_pages[pi].whole_dirty = 1;
            s_pages[pi].last_used = now;
            s_any_dirty = 1;
            TD5_LOG_I(LOG_TAG, "font atlas: page %d full, opening page %d",
                      k_atlas_page_id[s_cur_page], k_atlas_page_id[pi]);
            s_cur_page = pi;
            return;
        }
    }
    /* Least recently used page; on a tie, the page not being packed into. */
    for (pi = 0; pi < s_npages; pi++) {
        if (!s_pages[pi].px) continue;
        if (victim < 0 || s_pages[pi].last_used < s_pages[victim].last_used ||
            (s_pages[pi].last_used == s_pages[victim].last_used && victim == s_cur_page))
            victim = pi;
    }
    if (victim < 0) victim = 0;
    if (s_pages[victim].last_used == now)
        TD5_LOG_W(LOG_TAG, "font atlas: every page used this frame (%u); evicting page %d anyway",
                  now, k_atlas_page_id[victim]);
    atlas_clear_page(victim, 0);
    s_pages[victim].last_used = now;
    s_cur_page = victim;
}

/* Record that (x,y,w,h) of page `p` changed. Glyphs on one shelf arrive left
 * to right, so they extend the shelf's rectangle; past DIRTY_MAX the list
 * collapses into its bounding box. */
static void atlas_mark_dirty(AtlasPage *p, int x, int y, int w, int h)
{
    int x1 = x + w, y1 = y + h;
    if (x1 > ATLAS_W) x1 = ATLAS_W;
    if (y1 > ATLAS_H) y1 = ATLAS_H;
    s_any_dirty = 1;
    if (p->whole_dirty) return;
    if (p->ndirty > 0) {
        DirtyRect *d = &p->dirty[p->ndirty - 1];
        if (d->y0 == y && d->x1 == x) {
            d->x1 = x1;
            if (y1 > d->y1) d->y1 = y1;
            return;
        }
    }
    if (p->ndirty == DIRTY_MAX) {
        DirtyRect b = p->dirty[0];
        for (int i = 1; i < p->ndirty; i++) {
            if (p->dirty[i].x0 < b.x0) b.x0 = p->dirty[i].x0;
            if (p->dirty[i].y0 < b.y0) b.y0 = p->dirty[i].y0;
            if (p->dirty[i].x1 > b.x1) b.x1 = p->dirty[i].x1;
            if (p->dirty[i].y1 > b.y1) b.y1 = p->dirty[i].y1;
        }
        if (x  < b.x0) b.x0 = x;
        if (y  < b.y0) b.y0 = y;
        if (x1 > b.x1) b.x1 = x1;
        if (y1 > b.y1) b.y1 = y1;
        p->dirty[0] = b;
        p->ndirty = 1;
        return;
    }
    p->dirty[p->ndirty].x0 = x;  p->dirty[p->ndirty].y0 = y;
    p->dirty[p->ndirty].x1 = x1; p->dirty[p->ndirty].y1 = y1;
    p->ndirty++;
}

/* Find room for a gw x gh glyph (plus padding) on the current page, making
 * room once if it is full. Returns 0 when the glyph cannot fit at all. */
static int atlas_place(int gw, int gh, int *out_pi, int *out_x, int *out_y)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        AtlasPage *p = &s_pages[s_cur_page];
        if (p->px) {
            int cx = p->cur_x, cy = p->cur_y, sh = p->shelf_h;
            if (cx + gw + GLYPH_PAD > ATLAS_W) {   /* next shelf */
                cx = 0; cy += sh + GLYPH_PAD; sh = 0;
            }
            if (gw + GLYPH_PAD <= ATLAS_W && cy + gh + GLYPH_PAD <= s_atlas_rows) {
                p->cur_x = cx; p->cur_y = cy; p->shelf_h = sh;
                *out_pi = s_cur_page; *out_x = cx; *out_y = cy;
                return 1;
            }
        }
        if (attempt == 0) atlas_make_room();
    }
    return 0;
}

/* Rasterise `cp` at `cap_px` using face `fi` (cap-units `capu`), caching under a
 * face-tagged key (face 0 = menu, 1 = HUD, 2 = title) so the faces share the
 * atlas + cache without colliding. Face 0/1 keep the exact pre-refactor key
 * layout (face & 3 == face & 1 for those); face 2 sets the extra tag bit. */
static void font_rasterize(stbtt_fontinfo *fi, float capu, int face,
                           int cp, float cap_px, td5_glyph *out)
{
    out->valid = 0;
    if (cp < 0 || cp > 0x2FFFF) return;

    int size_q = (int)(cap_px + 0.5f);
    if (size_q < 1) size_q = 1;
    if (size_q > 0xFFF) size_q = 0xFFF;
    int key = ((face & 3) << 21) | ((cp & 0x1FF) << 12) | size_q;
    if (key == 0) key = 1;

    GlyphEntry *e = cache_slot(key);
    if (e->used && e->key == key) {
        const int hpi = page_index_of(e->g.page);
        if (hpi >= 0 && e->g.w > 0.0f) s_pages[hpi].last_used = td5_plat_present_count();
        *out = e->g;
        return;
    }

    float scale = cap_px / capu;

    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(fi, cp, &adv, &lsb);

    td5_glyph g;
    memset(&g, 0, sizeof(g));
    g.valid   = 1;
    g.advance = (float)adv * scale;

    int ix0, iy0, ix1, iy1;
    stbtt_GetCodepointBitmapBox(fi, cp, scale, scale, &ix0, &iy0, &ix1, &iy1);
    int gw = ix1 - ix0, gh = iy1 - iy0;
    if (s_cache_count >= CACHE_FULL)              /* cache full -> make room first */
        atlas_make_room();
    g.page = k_atlas_page_id[s_cur_page];
    if (gw > 0 && gh > 0) {
        int pi = 0, px = 0, py = 0;
        unsigned char *tmp = NULL;
        if (atlas_place(gw, gh, &pi, &px, &py))
            tmp = (unsigned char *)malloc((size_t)gw * gh);
        if (tmp) {
            AtlasPage *p = &s_pages[pi];
            stbtt_MakeCodepointBitmap(fi, tmp, gw, gh, gw, scale, scale, cp);
            for (int y = 0; y < gh; y++) {
                uint32_t *row = &p->px[(size_t)(py + y) * ATLAS_W + px];
                const unsigned char *src = &tmp[(size_t)y * gw];
                for (int x = 0; x < gw; x++)
                    row[x] = ((uint32_t)src[x] << 24) | 0x00FFFFFFu;
            }
            free(tmp);
            p->cur_x += gw + GLYPH_PAD;
            if (gh + GLYPH_PAD > p->shelf_h) p->shelf_h = gh + GLYPH_PAD;
            p->glyphs++;
            p->last_used = td5_plat_present_count();
            /* The padding is part of the rectangle: it is zero on the CPU and
             * must be zero on the GPU too, or bilinear taps at the glyph edge
             * would read whatever an evicted page left there. */
            atlas_mark_dirty(p, px, py, gw + GLYPH_PAD, gh + GLYPH_PAD);
            s_st_glyphs++;
            g.page = k_atlas_page_id[pi];
            g.w = (float)gw; g.h = (float)gh;
            g.xoff = (float)ix0; g.yoff = (float)iy0;
            g.u0 = (float)px / ATLAS_W;       g.v0 = (float)py / ATLAS_H;
            g.u1 = (float)(px + gw) / ATLAS_W; g.v1 = (float)(py + gh) / ATLAS_H;
        }
    }

    /* atlas_make_room may have rebuilt the table: look the slot up again. */
    e = cache_slot(key);
    if (!e->used) s_cache_count++;
    e->key = key; e->used = 1; e->g = g;
    *out = g;
}

void td5_font_get(int cp, float cap_px, td5_glyph *out)
{
    out->valid = 0;
    if (!td5_font_ready()) return;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_font(cp, &fi, &cap);
    font_rasterize(fi, cap, 0, cp, cap_px, out);
}

float td5_font_advance(int cp, float cap_px)
{
    if (!td5_font_ready()) return 0.0f;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_font(cp, &fi, &cap);
    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(fi, cp, &adv, &lsb);
    return (float)adv * (cap_px / cap);
}

/* ---- secondary HUD face (Rajdhani) -------------------------------------- */

int td5_hudfont_ready(void)
{
    if (s_hud_tried) return s_hud_ok;
    s_hud_tried = 1;
    /* The HUD face shares the menu face's atlas + cache, so the base font (and
     * thus the atlas) must be initialised first. */
    if (!td5_font_ready() || !s_pages[0].px) { s_hud_ok = 0; return 0; }

    long len = 0;
    s_hud_buf = read_file(HUD_TTF, &len);
    if (!s_hud_buf ||
        !stbtt_InitFont(&s_hud_primary, s_hud_buf,
                        stbtt_GetFontOffsetForIndex(s_hud_buf, 0))) {
        TD5_LOG_W(LOG_TAG, "HUD TTF not loaded (%s) -- HUD text falls back to SDF/bitmap", HUD_TTF);
        s_hud_ok = 0;
        return 0;
    }
    s_hud_cap = cap_units(&s_hud_primary);
    TD5_LOG_I(LOG_TAG, "HUD TTF loaded: %s (cap_units=%.0f)", HUD_TTF, s_hud_cap);
    s_hud_ok = 1;
    return 1;
}

/* Pick the HUD face for `cp`, routing a glyph the HUD font lacks to the fallback. */
static void pick_hud_font(int cp, stbtt_fontinfo **fi, float *cap)
{
    if (cp >= 0 && s_have_fb && stbtt_FindGlyphIndex(&s_hud_primary, cp) == 0) {
        *fi = &s_fallback;    *cap = s_cap_fallback;
    } else {
        *fi = &s_hud_primary; *cap = s_hud_cap;
    }
}

void td5_hudfont_get(int cp, float cap_px, td5_glyph *out)
{
    out->valid = 0;
    if (!td5_hudfont_ready()) return;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_hud_font(cp, &fi, &cap);
    font_rasterize(fi, cap, 1, cp, cap_px, out);
}

float td5_hudfont_advance(int cp, float cap_px)
{
    if (!td5_hudfont_ready()) return 0.0f;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_hud_font(cp, &fi, &cap);
    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(fi, cp, &adv, &lsb);
    return (float)adv * (cap_px / cap);
}

/* ---- [ROUND 1011 C3] exact (non-folding) HUD glyphs ---------------------- *
 *
 * The two entry points above FOLD the acute accents away (fold_accent_cp), and
 * for stylised game menus that is a deliberate, documented choice. It is the
 * wrong choice for a REAL-WORLD PROPER NOUN: the OSM street is called
 * "Azcuenaga" with an e-acute, and a street blade that silently spells it
 * without one is wrong in the way a misspelt road sign is wrong.
 *
 * These are the same calls without the fold. They are safe because
 * detect_watermark() already routes every accented Latin-1 codepoint the HUD
 * face lacks -- or watermarks -- to the fallback face, which carries real
 * outlines; and the glyph cache keys on the codepoint, so a folded 'e' and an
 * unfolded e-acute occupy different slots and cannot collide.
 *
 * SEPARATE ENTRY POINTS, not a global toggle: nothing about the existing menu
 * text changes, so this cannot regress a screen nobody re-tested. */
/* The glyph cache key keeps only 9 bits of codepoint ((cp & 0x1FF) << 12), so
 * anything from U+0200 up ALIASES onto another glyph's slot. The folding entry
 * points never saw one; these can, because a street name is whatever the map
 * says. Substituting '?' is wrong-looking but honest, and it cannot corrupt a
 * cache slot that another character is using. */
static int hudfont_exact_cp(int cp)
{
    return (cp >= 0 && cp <= 0x1FF) ? cp : '?';
}

void td5_hudfont_get_exact(int cp, float cap_px, td5_glyph *out)
{
    out->valid = 0;
    if (!td5_hudfont_ready()) return;
    cp = hudfont_exact_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_hud_font(cp, &fi, &cap);
    font_rasterize(fi, cap, 1, cp, cap_px, out);
}

float td5_hudfont_advance_exact(int cp, float cap_px)
{
    if (!td5_hudfont_ready()) return 0.0f;
    cp = hudfont_exact_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_hud_font(cp, &fi, &cap);
    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(fi, cp, &adv, &lsb);
    return (float)adv * (cap_px / cap);
}

/* ---- tertiary title face (Lunatica) ------------------------------------- */

int td5_titlefont_ready(void)
{
    if (s_title_tried) return s_title_ok;
    s_title_tried = 1;
    /* Shares the menu face's atlas + cache, so the base font must init first. */
    if (!td5_font_ready() || !s_pages[0].px) { s_title_ok = 0; return 0; }

    long len = 0;
    s_title_buf = read_file(TITLE_TTF, &len);
    if (!s_title_buf ||
        !stbtt_InitFont(&s_title_primary, s_title_buf,
                        stbtt_GetFontOffsetForIndex(s_title_buf, 0))) {
        TD5_LOG_W(LOG_TAG, "title TTF not loaded (%s) -- screen titles fall back to the strip art", TITLE_TTF);
        s_title_ok = 0;
        return 0;
    }
    s_title_cap = cap_units(&s_title_primary);
    TD5_LOG_I(LOG_TAG, "title TTF loaded: %s (cap_units=%.0f)", TITLE_TTF, s_title_cap);
    s_title_ok = 1;
    return 1;
}

/* Pick the title face for `cp`, routing a glyph the display font lacks to the
 * arialbd fallback (Lunatica is a demo font and omits many glyphs). */
static void pick_title_font(int cp, stbtt_fontinfo **fi, float *cap)
{
    if (cp >= 0 && s_have_fb && stbtt_FindGlyphIndex(&s_title_primary, cp) == 0) {
        *fi = &s_fallback;      *cap = s_cap_fallback;
    } else {
        *fi = &s_title_primary; *cap = s_title_cap;
    }
}

void td5_titlefont_get(int cp, float cap_px, td5_glyph *out)
{
    out->valid = 0;
    if (!td5_titlefont_ready()) return;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_title_font(cp, &fi, &cap);
    font_rasterize(fi, cap, 2, cp, cap_px, out);
}

float td5_titlefont_advance(int cp, float cap_px)
{
    if (!td5_titlefont_ready()) return 0.0f;
    cp = fold_accent_cp(cp);
    stbtt_fontinfo *fi; float cap;
    pick_title_font(cp, &fi, &cap);
    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(fi, cp, &adv, &lsb);
    return (float)adv * (cap_px / cap);
}

void td5_font_flush_uploads(void)
{
    uint64_t t0, bytes = 0;
    unsigned rects = 0;
    if (!s_ok || !s_any_dirty) return;
    t0 = td5_plat_time_us();
    for (int pi = 0; pi < ATLAS_PAGES_MAX; pi++) {
        AtlasPage *p = &s_pages[pi];
        const int page_id = k_atlas_page_id[pi];
        if (!p->px || (!p->whole_dirty && p->ndirty == 0)) continue;
        if (p->whole_dirty || !p->uploaded || !s_rect_upload) {
            if (td5_plat_render_upload_texture(page_id, p->px, ATLAS_W, ATLAS_H, 2))
                p->uploaded = 1;
            bytes += (uint64_t)ATLAS_W * ATLAS_H * 4u;
            rects++;
        } else {
            for (int i = 0; i < p->ndirty; i++) {
                const DirtyRect *d = &p->dirty[i];
                td5_plat_render_update_texture_rect(page_id, p->px, ATLAS_W, ATLAS_H,
                                                    d->x0, d->y0, d->x1 - d->x0, d->y1 - d->y0);
                bytes += (uint64_t)(d->x1 - d->x0) * (uint64_t)(d->y1 - d->y0) * 4u;
                rects++;
            }
        }
        p->whole_dirty = 0;
        p->ndirty = 0;
    }
    s_any_dirty = 0;
    {
        const uint64_t us = td5_plat_time_us() - t0;
        s_st_flushes++;
        s_st_rects += rects;
        s_st_bytes += bytes;
        s_st_us    += us;
        if (s_stats)
            TD5_LOG_I(LOG_TAG, "font flush: frame=%u rects=%u bytes=%llu us=%llu | total flushes=%u "
                      "rects=%u bytes=%llu us=%llu glyphs=%u evictions=%u cache=%d",
                      td5_plat_present_count(), rects, (unsigned long long)bytes,
                      (unsigned long long)us, s_st_flushes, s_st_rects,
                      (unsigned long long)s_st_bytes, (unsigned long long)s_st_us,
                      s_st_glyphs, s_st_evicts, s_cache_count);
    }
}

/* ---- [ROUND 1021 D] generation-time text -> coverage bitmap ---------------- *
 *
 * The runtime glyph cache above rasterises into a GPU atlas and needs the
 * platform renderer up. A street-name plate is baked into a TEXTURES.DAT page
 * by the track generator, which also runs headless (geo autobuild, the tour
 * harness), so this is a self-contained path: its own face, its own scratch,
 * no atlas, no upload, no platform call. The same stb_truetype outlines, so
 * the plates and the HUD agree about what an accented capital looks like.
 *
 * Face order is a bold neo-grotesque first (Arial Bold, the closest thing on a
 * Windows box to the Helvetica Bold the real La Plata plates use), then the
 * HUD and menu faces so a machine without it still draws SOMETHING. Output is
 * deterministic for a given face, and a missing face just returns 0 so the
 * caller keeps the old unnamed traffic light. */
static int            s_plate_tried = 0, s_plate_ok = 0;
static stbtt_fontinfo s_plate;
static unsigned char *s_plate_buf = NULL;
static float          s_plate_cap = 1.0f;

static int plate_face(void)
{
    static const char *const k_face[3] = { FALLBACK_TTF, HUD_TTF, MENU_TTF };
    int i;
    if (s_plate_tried) return s_plate_ok;
    s_plate_tried = 1;
    for (i = 0; i < 3; i++) {
        long len = 0;
        unsigned char *b = read_file(k_face[i], &len);
        if (b && stbtt_InitFont(&s_plate, b, stbtt_GetFontOffsetForIndex(b, 0))) {
            s_plate_buf = b;
            s_plate_cap = cap_units(&s_plate);
            s_plate_ok  = 1;
            TD5_LOG_I(LOG_TAG, "plate font: %s (cap_units=%.0f)", k_face[i],
                      s_plate_cap);
            return 1;
        }
        free(b);
    }
    TD5_LOG_W(LOG_TAG, "plate font: no TTF found -- street-name plates disabled");
    return 0;
}

/* Decode one UTF-8 codepoint; malformed bytes come back as '?' and advance 1. */
static int plate_utf8(const char *s, int *adv)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) { *adv = 1; return p[0]; }
    if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *adv = 2; return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    }
    if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *adv = 3; return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    }
    *adv = 1;
    return '?';
}

/* Line width in cap-heights (so it scales linearly with the chosen size). */
static float plate_line_caps(const char *s)
{
    float w = 0.0f;
    int adv, cp, prev = 0;
    while (*s) {
        int a = 0, l = 0;
        cp = plate_utf8(s, &adv);
        s += adv;
        if (cp > 0xFFFF) cp = '?';
        stbtt_GetCodepointHMetrics(&s_plate, cp, &a, &l);
        w += (float)a;
        if (prev) w += (float)stbtt_GetCodepointKernAdvance(&s_plate, prev, cp);
        prev = cp;
    }
    return w / s_plate_cap;
}

float td5_font_plate_fit_cap(const char *line, int w, int pad)
{
    float caps;
    if (!line || !line[0] || !plate_face()) return 0.0f;
    caps = plate_line_caps(line);
    if (caps <= 0.0f) return 0.0f;
    return (float)(w - 2 * pad) / caps;
}

/* Does the line carry an accented CAPITAL (U+00C0..U+00DE)? Those stand about
 * 28% above the cap line, so the block needs headroom a plain line does not. */
static int plate_has_tall(const char *s)
{
    int adv;
    while (*s) {
        const int cp = plate_utf8(s, &adv);
        s += adv;
        if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return 1;
    }
    return 0;
}

int td5_font_plate_raster(const char *line1, const char *line2, int w, int h,
                          int pad, unsigned char *cov, float *cap_used)
{
    const char *line[2];
    int nlines, k, tall = 0;
    float cap, capmax, gap, block, top;

    if (!cov || w <= 0 || h <= 0 || !line1 || !line1[0] || !plate_face())
        return 0;
    memset(cov, 0, (size_t)w * (size_t)h);
    line[0] = line1;
    line[1] = (line2 && line2[0]) ? line2 : NULL;
    nlines  = line[1] ? 2 : 1;

    for (k = 0; k < nlines; k++) tall |= plate_has_tall(line[k]);

    /* One cap size for every line, so a two-line plate reads as one block. */
    cap = 1e9f;
    for (k = 0; k < nlines; k++) {
        const float f = td5_font_plate_fit_cap(line[k], w, pad);
        if (f < cap) cap = f;
    }
    capmax = (float)(h - 2 * pad);
    if (nlines == 2) capmax = capmax / 2.4f;      /* cap + 0.4 gap + cap */
    if (tall)        capmax = capmax / 1.28f;     /* headroom for the accent */
    if (cap > capmax) cap = capmax;
    if (cap < 3.0f)   cap = 3.0f;
    if (cap_used) *cap_used = cap;
    gap   = (nlines == 2) ? cap * 0.4f : 0.0f;
    block = cap * (float)nlines + gap + (tall ? cap * 0.28f : 0.0f);
    top   = ((float)h - block) * 0.5f + (tall ? cap * 0.28f : 0.0f);

    for (k = 0; k < nlines; k++) {
        const float scale = cap / s_plate_cap;
        const float base  = top + cap * (float)(k + 1) + gap * (float)k;
        const char *s = line[k];
        float pen = ((float)w - plate_line_caps(s) * cap) * 0.5f;
        int adv, cp, prev = 0;

        while (*s) {
            int ix0, iy0, ix1, iy1, gw, gh, a = 0, l = 0;
            int pen_i;
            float shift;

            cp = plate_utf8(s, &adv);
            s += adv;
            if (cp > 0xFFFF) cp = '?';
            if (prev) pen += scale * (float)stbtt_GetCodepointKernAdvance(&s_plate, prev, cp);
            prev = cp;
            pen_i = (int)floorf(pen);
            shift = pen - (float)pen_i;
            stbtt_GetCodepointHMetrics(&s_plate, cp, &a, &l);
            stbtt_GetCodepointBitmapBoxSubpixel(&s_plate, cp, scale, scale, shift, 0.0f,
                                                &ix0, &iy0, &ix1, &iy1);
            gw = ix1 - ix0; gh = iy1 - iy0;
            if (gw > 0 && gh > 0 && gw <= 64 && gh <= 64) {
                unsigned char tmp[64 * 64];
                int x, y;
                memset(tmp, 0, (size_t)gw * (size_t)gh);
                stbtt_MakeCodepointBitmapSubpixel(&s_plate, tmp, gw, gh, gw, scale, scale,
                                                  shift, 0.0f, cp);
                for (y = 0; y < gh; y++) {
                    const int dy = (int)floorf(base) + iy0 + y;
                    if (dy < 0 || dy >= h) continue;
                    for (x = 0; x < gw; x++) {
                        const int dx = pen_i + ix0 + x;
                        unsigned char *d;
                        if (dx < 0 || dx >= w) continue;
                        d = &cov[(size_t)dy * (size_t)w + (size_t)dx];
                        if (tmp[y * gw + x] > *d) *d = tmp[y * gw + x];
                    }
                }
            }
            pen += (float)a * scale;
        }
    }
    return 1;
}
