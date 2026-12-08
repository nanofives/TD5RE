/**
 * td5_tg_world.c -- auto-track WORLD: seeded heightfield (sea, coast, rivers, mountains, flats), sparse conform/occupancy overlay, terrain classes
 *
 * [TOPOLOGY-FIRST 2026-09-08] See td5_tg_world.h for the model. This file is
 * the ONLY place that knows how terrain is synthesised; everything else asks
 * tg_world_h / tg_world_class / tg_world_is_water.
 */
#include "td5_trackgen_internal.h"
#include "td5_tg_world.h"
#include "td5_geo.h"      /* GEO TRACK: real-world terrain source */
#include "td5_config.h"   /* [round F FD follow-up] TD5RE_TG_GRID_ON_LAND */

/* ------------------------------------------------------------------ noise -- */

/* Integer lattice hash -> [0,1). Seeded per build through s_w.salt so two
 * seeds never share a lattice, and salted per layer so the layers are not
 * shifted copies of one another. */
static unsigned int tg_wn_hash(int ix, int iz, unsigned int salt)
{
    unsigned int h = salt;
    h ^= (unsigned)ix * 0x8DA6B343u;
    h ^= (unsigned)iz * 0xD8163841u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}

static double tg_wn_lattice(int ix, int iz, unsigned int salt)
{
    return (double)(tg_wn_hash(ix, iz, salt) >> 8) / 16777216.0;   /* [0,1) */
}

static double tg_wn_smooth(double t) { return t * t * (3.0 - 2.0 * t); }

/* Value noise in [0,1). x,z in LATTICE units. */
static double tg_wn_value(double x, double z, unsigned int salt)
{
    const double fx = floor(x), fz = floor(z);
    const int ix = (int)fx, iz = (int)fz;
    const double tx = tg_wn_smooth(x - fx), tz = tg_wn_smooth(z - fz);
    const double a = tg_wn_lattice(ix,     iz,     salt);
    const double b = tg_wn_lattice(ix + 1, iz,     salt);
    const double c = tg_wn_lattice(ix,     iz + 1, salt);
    const double d = tg_wn_lattice(ix + 1, iz + 1, salt);
    const double top = a + (b - a) * tx, bot = c + (d - c) * tx;
    return top + (bot - top) * tz;
}

/* fBm in [-1,1]: `oct` octaves, wavelength `wl` world units for the first. */
static double tg_wn_fbm(double x, double z, double wl, int oct, unsigned int salt)
{
    double sum = 0.0, amp = 1.0, norm = 0.0, f = 1.0 / wl;
    int o;
    for (o = 0; o < oct; o++) {
        sum  += amp * (tg_wn_value(x * f + 17.31 * o, z * f - 9.77 * o,
                                   salt + 0x9E37u * (unsigned)o) * 2.0 - 1.0);
        norm += amp;
        amp  *= 0.5;
        f    *= 2.0;
    }
    return sum / norm;
}

/* Ridged multifractal in [0,1]: sharp crests, the mountain term. */
static double tg_wn_ridged(double x, double z, double wl, int oct, unsigned int salt)
{
    double sum = 0.0, amp = 1.0, norm = 0.0, f = 1.0 / wl;
    int o;
    for (o = 0; o < oct; o++) {
        double n = tg_wn_value(x * f - 5.13 * o, z * f + 11.9 * o,
                               salt + 0x51EDu * (unsigned)o) * 2.0 - 1.0;
        n = 1.0 - fabs(n);
        sum  += amp * n * n;
        norm += amp;
        amp  *= 0.55;
        f    *= 2.05;
    }
    return sum / norm;
}

static double tg_w_smoothstep(double e0, double e1, double v)
{
    double t;
    if (e1 <= e0) return v >= e1 ? 1.0 : 0.0;
    t = (v - e0) / (e1 - e0);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return t * t * (3.0 - 2.0 * t);
}

/* ------------------------------------------------------------ parameters -- */

typedef struct {
    unsigned int seed, salt;
    double relief;        /* master amplitude, world units                  */
    double sea_abs;       /* sea level in RAW (pre-offset) height units     */
    double mtn_bias;      /* -1..1: how much of the map is mountainous      */
    double river_w;       /* channel half-width in noise units (0 = none)   */
    double ox, oz;        /* sampling offset that puts the start on land    */
    double h0;            /* raw height at the origin, subtracted           */
    int    built, frozen;
    int    target_spans;
} TG_WorldParams;

static TG_WorldParams s_w;

/* ------------------------------------------------------------ base height -- */

/* Large-scale part only (no ridges, no hills, no detail): what a river's
 * surface follows, so the water inside a channel is level ACROSS it. */
static double tg_w_large(double rx, double rz)
{
    return tg_wn_fbm(rx, rz, 420000.0, 3, s_w.salt + 0x100u) * s_w.relief * 0.8;
}

/* River channel proximity: 0 on the channel centre line, 1 at the bank and
 * beyond. Rivers follow the zero set of a low-frequency field. */
static double tg_w_river_t(double rx, double rz)
{
    double n;
    if (s_w.river_w <= 0.0) return 1.0;
    n = tg_wn_fbm(rx, rz, 380000.0, 2, s_w.salt + 0x400u);
    n = fabs(n) / s_w.river_w;
    return n > 1.0 ? 1.0 : n;
}

#define TG_W_RIVER_DEPTH   1400.0   /* bed below the river surface          */
#define TG_W_RIVER_SURF     500.0   /* surface below the large-scale ground */

/* RAW height at raw coordinates (before the start offset / h0 shift). */
static double tg_w_raw(double rx, double rz)
{
    const double R = s_w.relief;
    /* [GEO TRACK] A real place replaces the four LARGE-SCALE octaves (continental
     * 420000, mountain mask 260000, ridges 50000, hills 60000) with a real DEM,
     * and KEEPS the surface-detail octave below. That wavelength is 9000 units,
     * about 21 m, which is almost exactly where a ~30 m DEM stops having an
     * opinion -- so real relief blends into synthetic fine texture with no seam
     * and no loss of ground character. It matters most on flat ground: La Plata
     * has 71.7 m of relief over 4.4 km, so 1.5x of nearly nothing is still
     * nearly nothing, and this octave is what keeps it from reading as a
     * billiard table. See docs/plans/GEO_TRACK_OSM_PLAN.md section 2. */
    if (td5_geo_loaded()) {
        const double det = tg_wn_fbm(rx, rz, 9000.0, 2, s_w.salt + 0x600u);
        return td5_geo_height(rx, rz) + det * R * 0.01;
    }
    {
    const double cont  = tg_w_large(rx, rz);
    const double mm    = tg_w_smoothstep(0.05, 0.55,
                             tg_wn_fbm(rx, rz, 260000.0, 2, s_w.salt + 0x200u)
                             + s_w.mtn_bias);
    /* Slope budget (value noise: slope ~ amp / (wavelength/4) per octave,
     * roughly doubled by the octaves above it):
     *   ridges  1.5R over 50000  -> ~1.4 at the crests, 0.5..0.8 typical:
     *           the >= tan 30 deg terrain that forces tunnels and bridges;
     *   hills   0.12R over 60000 -> ~0.1..0.2: cut/fill country;
     *   detail  0.01R over 9000  -> ~0.07: texture, never a structure. */
    const double ridge = tg_wn_ridged(rx, rz, 50000.0, 4, s_w.salt + 0x300u);
    const double hills = tg_wn_fbm(rx, rz, 60000.0, 4, s_w.salt + 0x500u);
    const double det   = tg_wn_fbm(rx, rz, 9000.0, 2, s_w.salt + 0x600u);
    double h = cont
             + mm * ridge * R * 1.5
             + hills * R * 0.12 * (0.5 + 0.5 * mm)
             + det * R * 0.01;
    /* River: carve below the large-scale ground where the land is high
     * enough above the sea for a river to exist at all. */
    {
        const double t = tg_w_river_t(rx, rz);
        if (t < 1.0 && cont > s_w.sea_abs + 800.0) {
            const double bed  = cont - TG_W_RIVER_SURF - TG_W_RIVER_DEPTH;
            const double u    = 1.0 - t * t;          /* 1 centre .. 0 bank */
            const double want = bed + (h - bed) * (1.0 - u);
            if (want < h) h = want;
        }
    }
    return h;
    }
}

static double tg_w_river_surface_raw(double rx, double rz)
{
    return tg_w_large(rx, rz) - TG_W_RIVER_SURF;
}

double tg_world_h_base(double x, double z)
{
    if (!s_w.built) return 0.0;
    return tg_w_raw(x + s_w.ox, z + s_w.oz) - s_w.h0;
}

/* --------------------------------------------------------------- overlay -- */

#define TG_W_CELLS (TG_WORLD_CHUNK * TG_WORLD_CHUNK)

typedef struct {
    int   cx, cz;                       /* chunk coordinates                */
    float tgt[TG_W_CELLS];              /* conform target height            */
    unsigned char w  [TG_W_CELLS];      /* conform weight 0..255            */
    unsigned char occ[TG_W_CELLS];      /* TG_WO_* bits                      */
    signed char   bio[TG_W_CELLS];      /* painted biome, -1 = none         */
} TG_WChunk;

#define TG_W_MAP_CAP 4096               /* open-addressed chunk table       */
static TG_WChunk *s_w_map[TG_W_MAP_CAP];
static int        s_w_nchunks;

static unsigned int tg_w_key_hash(int cx, int cz)
{
    unsigned int h = (unsigned)cx * 0x8DA6B343u ^ (unsigned)cz * 0xD8163841u;
    h ^= h >> 13; h *= 0x2C1B3C6Du; h ^= h >> 16;
    return h;
}

static void tg_w_cell_of(double x, double z, int *cx, int *cz, int *ci)
{
    const int gx = (int)floor(x / TG_WORLD_CELL);
    const int gz = (int)floor(z / TG_WORLD_CELL);
    /* floor division into chunks, for negative coordinates too */
    const int ccx = (gx >= 0) ? gx / TG_WORLD_CHUNK : -((-gx - 1) / TG_WORLD_CHUNK) - 1;
    const int ccz = (gz >= 0) ? gz / TG_WORLD_CHUNK : -((-gz - 1) / TG_WORLD_CHUNK) - 1;
    *cx = ccx; *cz = ccz;
    *ci = (gz - ccz * TG_WORLD_CHUNK) * TG_WORLD_CHUNK + (gx - ccx * TG_WORLD_CHUNK);
}

static TG_WChunk *tg_w_chunk(int cx, int cz, int create)
{
    unsigned int i = tg_w_key_hash(cx, cz) & (TG_W_MAP_CAP - 1);
    int probes = 0;
    while (probes++ < TG_W_MAP_CAP) {
        TG_WChunk *c = s_w_map[i];
        if (!c) {
            if (!create || s_w.frozen) return NULL;
            if (s_w_nchunks >= TG_W_MAP_CAP - 64) return NULL;   /* keep probes short */
            c = (TG_WChunk *)malloc(sizeof(TG_WChunk));
            if (!c) return NULL;
            memset(c, 0, sizeof(*c));
            memset(c->bio, -1, sizeof(c->bio));
            c->cx = cx; c->cz = cz;
            s_w_map[i] = c;
            s_w_nchunks++;
            return c;
        }
        if (c->cx == cx && c->cz == cz) return c;
        i = (i + 1) & (TG_W_MAP_CAP - 1);
    }
    return NULL;
}

static const TG_WChunk *tg_w_chunk_at(double x, double z, int *ci)
{
    int cx, cz;
    tg_w_cell_of(x, z, &cx, &cz, ci);
    return tg_w_chunk(cx, cz, 0);
}

static TG_WChunk *tg_w_chunk_at_w(double x, double z, int *ci)
{
    int cx, cz;
    tg_w_cell_of(x, z, &cx, &cz, ci);
    return tg_w_chunk(cx, cz, 1);
}

/* Conform weight + target at a cell CENTRE, bilinearly blended across the
 * four cells around (x,z). Cells without a stamp contribute weight 0. */
static void tg_w_overlay_at(double x, double z, double *pw, double *ptgt)
{
    const double u = x / TG_WORLD_CELL - 0.5, v = z / TG_WORLD_CELL - 0.5;
    const double fu = floor(u), fv = floor(v);
    const double tu = u - fu, tv = v - fv;
    double wsum = 0.0, tsum = 0.0;
    int k;
    for (k = 0; k < 4; k++) {
        const int dx = k & 1, dz = k >> 1;
        const double bw = (dx ? tu : 1.0 - tu) * (dz ? tv : 1.0 - tv);
        const double cx = (fu + dx + 0.5) * TG_WORLD_CELL;
        const double cz = (fv + dz + 0.5) * TG_WORLD_CELL;
        int ci;
        const TG_WChunk *c = tg_w_chunk_at(cx, cz, &ci);
        if (c && c->w[ci]) {
            const double w = (double)c->w[ci] / 255.0;
            wsum += bw * w;
            tsum += bw * w * (double)c->tgt[ci];
        }
    }
    *pw   = wsum;
    *ptgt = (wsum > 1e-9) ? tsum / wsum : 0.0;
}

double tg_world_h(double x, double z)
{
    double base, w, tgt;
    if (!s_w.built) return 0.0;
    base = tg_world_h_base(x, z);
    if (s_w_nchunks == 0) return base;
    tg_w_overlay_at(x, z, &w, &tgt);
    if (w <= 1e-9) return base;
    if (w > 1.0) w = 1.0;
    return base * (1.0 - w) + tgt * w;
}

double tg_world_sea_y(void) { return s_w.built ? s_w.sea_abs - s_w.h0 : -1e9; }

/* [F1-T10] The last GEO build's h0, kept past tg_world_free for the roam dev
 * viewer: strip y = raw - h0, and h0 holds the synthetic detail octave at the
 * origin, which the DEM height there does not (level091: 144 units). Written
 * only by tg_world_build; read-only for everything else. */
static double s_geo_h0;
static int    s_geo_h0_ok;

int tg_world_geo_h0(double *out)
{
    if (!s_geo_h0_ok) return 0;
    if (out) *out = s_geo_h0;
    return 1;
}

double tg_world_water_y(double x, double z)
{
    const double sea = tg_world_sea_y();
    double rs;
    if (!s_w.built) return sea;
    /* [GEO TRACK] Real hydrography from WATER.R8 instead of the noise river.
     * td5_geo_water_y returns a value far below any terrain for a dry cell, so a
     * dry cell falls back to sea level -- which correctly still makes real
     * ground BELOW sea level water, rather than special-casing it. */
    if (td5_geo_loaded()) {
        const double wy = td5_geo_water_y(x + s_w.ox, z + s_w.oz);
        if (wy < -1e8) return sea;
        rs = wy - s_w.h0;
        return rs > sea ? rs : sea;
    }
    if (tg_w_river_t(x + s_w.ox, z + s_w.oz) < 1.0) {
        rs = tg_w_river_surface_raw(x + s_w.ox, z + s_w.oz) - s_w.h0;
        return rs > sea ? rs : sea;
    }
    return sea;
}

int tg_world_is_water(double x, double z)
{
    if (!s_w.built) return 0;
    /* A conformed cell is a ROAD BED (main road, corridor, gore, street): it
     * is never water, even where it lies below a neighbouring river's
     * surface (a cutting beside a river). Bridges were decided from the
     * natural ground before any conform, so they are unaffected. */
    if (s_w_nchunks > 0) {
        double w, tgt;
        tg_w_overlay_at(x, z, &w, &tgt);
        if (w >= 0.5) return 0;
    }
    return tg_world_h(x, z) < tg_world_water_y(x, z);
}

double tg_world_slope(double x, double z)
{
    const double d = TG_WORLD_CELL * 0.5;
    double gx, gz;
    if (!s_w.built) return 0.0;
    gx = (tg_world_h(x + d, z) - tg_world_h(x - d, z)) / (2.0 * d);
    gz = (tg_world_h(x, z + d) - tg_world_h(x, z - d)) / (2.0 * d);
    return sqrt(gx * gx + gz * gz);
}

double tg_world_slope_along(double x, double z, double dx, double dz)
{
    const double d = TG_WORLD_CELL * 0.5;
    if (!s_w.built) return 0.0;
    return (tg_world_h(x + dx * d, z + dz * d) - tg_world_h(x - dx * d, z - dz * d))
         / (2.0 * d);
}

/* Slope of the PRE-CONFORM natural surface (tg_world_h_base), i.e. the terrain
 * as it was before the road bed was flattened into it. tg_world_slope samples the
 * CONFORMED height, so on a road bed it reads ~flat even where the road cut
 * through a hill -- useless for asking "is this span on a hill". The ground page
 * selector needs the underlying terrain's slope, which this reports. */
double tg_world_slope_base(double x, double z)
{
    const double d = TG_WORLD_CELL * 0.5;
    double gx, gz;
    if (!s_w.built) return 0.0;
    gx = (tg_world_h_base(x + d, z) - tg_world_h_base(x - d, z)) / (2.0 * d);
    gz = (tg_world_h_base(x, z + d) - tg_world_h_base(x, z - d)) / (2.0 * d);
    return sqrt(gx * gx + gz * gz);
}

TG_WorldClass tg_world_class(double x, double z)
{
    double h, wy, s;
    if (!s_w.built) return TG_WC_FLAT;
    h  = tg_world_h(x, z);
    wy = tg_world_water_y(x, z);
    if (h < wy)
        return (wy > tg_world_sea_y() + 0.5) ? TG_WC_RIVER : TG_WC_SEA;
    if (h < tg_world_sea_y() + TG_WORLD_SHORE_BAND) return TG_WC_SHORE;
    s = tg_world_slope(x, z);
    if (s >= TG_WORLD_STEEP_SLOPE) return TG_WC_MOUNTAIN;
    if (s >= TG_WORLD_HILL_SLOPE)  return TG_WC_HILL;
    return TG_WC_FLAT;
}

/* --------------------------------------------------------------- conform -- */

void tg_world_conform(double x, double z, double y, double r_flat, double r_blend)
{
    const double R = r_flat + r_blend;
    int gx0, gx1, gz0, gz1, gx, gz;
    if (!s_w.built || s_w.frozen || R <= 0.0) return;
    gx0 = (int)floor((x - R) / TG_WORLD_CELL); gx1 = (int)floor((x + R) / TG_WORLD_CELL);
    gz0 = (int)floor((z - R) / TG_WORLD_CELL); gz1 = (int)floor((z + R) / TG_WORLD_CELL);
    for (gz = gz0; gz <= gz1; gz++) {
        for (gx = gx0; gx <= gx1; gx++) {
            const double cx = (gx + 0.5) * TG_WORLD_CELL;
            const double cz = (gz + 0.5) * TG_WORLD_CELL;
            const double d  = sqrt((cx - x) * (cx - x) + (cz - z) * (cz - z));
            double w;
            int ci;
            TG_WChunk *c;
            if (d > R) continue;
            w = (d <= r_flat) ? 1.0
              : (r_blend > 0.0 ? 1.0 - tg_w_smoothstep(0.0, 1.0, (d - r_flat) / r_blend) : 0.0);
            if (w <= 0.0) continue;
            c = tg_w_chunk_at_w(cx, cz, &ci);
            if (!c) continue;
            {
                const unsigned char wb = (unsigned char)(w * 255.0 + 0.5);
                if (wb > c->w[ci]) {            /* max-composite */
                    c->w[ci]   = wb;
                    c->tgt[ci] = (float)y;
                } else if (wb == c->w[ci] && wb) {
                    /* equal weight: the lower target wins, so a cut through
                     * a ridge is never undone by a neighbouring fill */
                    if ((float)y < c->tgt[ci]) c->tgt[ci] = (float)y;
                }
            }
        }
    }
}

void tg_world_conform_seg(double x0, double z0, double y0,
                          double x1, double z1, double y1,
                          double r_flat, double r_blend)
{
    const double dx = x1 - x0, dz = z1 - z0;
    const double len = sqrt(dx * dx + dz * dz);
    const int n = (int)ceil(len / (TG_WORLD_CELL * 0.5));
    int i;
    for (i = 0; i <= n; i++) {
        const double t = n ? (double)i / (double)n : 0.0;
        tg_world_conform(x0 + dx * t, z0 + dz * t, y0 + (y1 - y0) * t, r_flat, r_blend);
    }
}

/* ------------------------------------------------------------- occupancy -- */

unsigned tg_world_occ(double x, double z)
{
    int ci;
    const TG_WChunk *c;
    if (!s_w.built) return 0;
    c = tg_w_chunk_at(x, z, &ci);
    return c ? c->occ[ci] : 0u;
}

void tg_world_occ_set(double x, double z, unsigned bits)
{
    int ci;
    TG_WChunk *c;
    if (!s_w.built || s_w.frozen) return;
    c = tg_w_chunk_at_w(x, z, &ci);
    if (c) c->occ[ci] |= (unsigned char)bits;
}

void tg_world_occ_disc(double x, double z, double radius, unsigned bits)
{
    int gx0, gx1, gz0, gz1, gx, gz;
    if (!s_w.built || s_w.frozen) return;
    gx0 = (int)floor((x - radius) / TG_WORLD_CELL); gx1 = (int)floor((x + radius) / TG_WORLD_CELL);
    gz0 = (int)floor((z - radius) / TG_WORLD_CELL); gz1 = (int)floor((z + radius) / TG_WORLD_CELL);
    for (gz = gz0; gz <= gz1; gz++)
        for (gx = gx0; gx <= gx1; gx++) {
            const double cx = (gx + 0.5) * TG_WORLD_CELL, cz = (gz + 0.5) * TG_WORLD_CELL;
            if ((cx - x) * (cx - x) + (cz - z) * (cz - z) <= radius * radius)
                tg_world_occ_set(cx, cz, bits);
        }
}

void tg_world_occ_seg(double x0, double z0, double x1, double z1,
                      double half_w, unsigned bits)
{
    const double dx = x1 - x0, dz = z1 - z0;
    const double len = sqrt(dx * dx + dz * dz);
    const int n = (int)ceil(len / (TG_WORLD_CELL * 0.5));
    int i;
    for (i = 0; i <= n; i++) {
        const double t = n ? (double)i / (double)n : 0.0;
        tg_world_occ_disc(x0 + dx * t, z0 + dz * t, half_w, bits);
    }
}

/* [round I IC item 9] TD5RE_TG_OCC_NEAR_CELLS: 0 = a cell is read when its CENTRE lies within the radius (the old
 * read: blind under ~1061 units; r=150 reads the point's own cell for 3% of points, r=500 for 35%, r=800 for 86%),
 * 1 = that read plus the cell the point itself lies in (changes only radii under ~1061: the blind spot, nothing
 * else), 2 = every cell any part of which lies within the radius (also widens large radii by up to half a cell's
 * diagonal). The knob is read once per process. */
static int tg_occ_near_cells(void)
{
    static int s = -1;
    if (s < 0) {
        const int v = td5_env_int("TD5RE_TG_OCC_NEAR_CELLS", 0, 0, 2);
        TD5_LOG_I(LOG_TAG, "trackgen: [OCC NEAR] TD5RE_TG_OCC_NEAR_CELLS=%d (%s)", v,
                  v == 2 ? "every cell the disc touches" : v == 1 ? "cells whose centre is inside the disc + the "
                  "point's own cell" : "cells whose centre is inside the disc, the old read");
        s = v;
    }
    return s;
}

static int tg_occ_near_scan(double x, double z, double radius, unsigned bits, int cells)
{
    int gx0, gx1, gz0, gz1, gx, gz;
    if (cells == 1 && (tg_world_occ(x, z) & bits)) return 1;   /* the point's own cell */
    gx0 = (int)floor((x - radius) / TG_WORLD_CELL); gx1 = (int)floor((x + radius) / TG_WORLD_CELL);
    gz0 = (int)floor((z - radius) / TG_WORLD_CELL); gz1 = (int)floor((z + radius) / TG_WORLD_CELL);
    for (gz = gz0; gz <= gz1; gz++)
        for (gx = gx0; gx <= gx1; gx++) {
            const double cx = (gx + 0.5) * TG_WORLD_CELL, cz = (gz + 0.5) * TG_WORLD_CELL;
            double qx = cx, qz = cz;
            if (cells == 2) {   /* the cell's nearest point to (x,z) */
                const double x0 = gx * TG_WORLD_CELL, z0 = gz * TG_WORLD_CELL;
                qx = x < x0 ? x0 : (x > x0 + TG_WORLD_CELL ? x0 + TG_WORLD_CELL : x);
                qz = z < z0 ? z0 : (z > z0 + TG_WORLD_CELL ? z0 + TG_WORLD_CELL : z);
            }
            if ((qx - x) * (qx - x) + (qz - z) * (qz - z) <= radius * radius &&
                (tg_world_occ(cx, cz) & bits))
                return 1;
        }
    return 0;
}

#ifndef TD5RE_RELEASE
/* DEV census per call site (TD5RE_TG_OCC_NEAR_STATS=1): calls, old-read hits, touch-read hits, smallest and largest
 * radius. A spin lock guards the table: the side-terrain workers call this too. */
typedef struct { const char *file; int line; long calls, hit_old, hit_own, hit_new; double rmin, rmax; } TG_OccSite;
static TG_OccSite s_occ_sites[48];
static int        s_occ_nsites;
static volatile long s_occ_lock;
static int tg_occ_stats_on(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_int("TD5RE_TG_OCC_NEAR_STATS", 0, 0, 1);
    return s;
}
static void tg_occ_site_add(const char *file, int line, double r, int ho, int hw, int hn)
{
    int i;
    while (__atomic_test_and_set((void *)&s_occ_lock, __ATOMIC_ACQUIRE)) { }
    for (i = 0; i < s_occ_nsites; i++)
        if (s_occ_sites[i].line == line && strcmp(s_occ_sites[i].file, file) == 0) break;
    if (i == s_occ_nsites && s_occ_nsites < (int)(sizeof s_occ_sites / sizeof s_occ_sites[0])) {
        memset(&s_occ_sites[i], 0, sizeof s_occ_sites[i]);
        s_occ_sites[i].file = file; s_occ_sites[i].line = line; s_occ_sites[i].rmin = r; s_occ_sites[i].rmax = r;
        s_occ_nsites++;
    }
    if (i < s_occ_nsites) {
        TG_OccSite *t = &s_occ_sites[i];
        t->calls++; t->hit_old += ho; t->hit_own += hw; t->hit_new += hn;
        if (r < t->rmin) t->rmin = r;
        if (r > t->rmax) t->rmax = r;
    }
    __atomic_clear((void *)&s_occ_lock, __ATOMIC_RELEASE);
}
#endif

void tg_world_occ_near_stats_log(void)
{
#ifndef TD5RE_RELEASE
    int i;
    if (!tg_occ_stats_on()) return;
    for (i = 0; i < s_occ_nsites; i++) {
        const TG_OccSite *t = &s_occ_sites[i];
        const char *b = strrchr(t->file, '/'), *b2 = strrchr(t->file, 0x5C);   /* backslash */
        if (b2 > b) b = b2;
        TD5_LOG_I(LOG_TAG, "trackgen: [OCC NEAR STATS] %s:%d radius %.0f..%.0f calls %ld hits old %ld own %ld (+%ld) "
                  "touch %ld (+%ld)", b ? b + 1 : t->file, t->line, t->rmin, t->rmax, t->calls, t->hit_old,
                  t->hit_own, t->hit_own - t->hit_old, t->hit_new, t->hit_new - t->hit_old);
    }
    s_occ_nsites = 0;
#endif
}

int tg_world_occ_near_site(double x, double z, double radius, unsigned bits, const char *file, int line)
{
    const int cells = tg_occ_near_cells();
    if (!s_w.built || s_w_nchunks == 0) return 0;
#ifndef TD5RE_RELEASE
    if (tg_occ_stats_on()) {
        const int ho = tg_occ_near_scan(x, z, radius, bits, 0), hw = tg_occ_near_scan(x, z, radius, bits, 1);
        const int hn = tg_occ_near_scan(x, z, radius, bits, 2);
        tg_occ_site_add(file, line, radius, ho, hw, hn);
        return cells == 2 ? hn : cells == 1 ? hw : ho;
    }
#endif
    (void)file; (void)line;
    return tg_occ_near_scan(x, z, radius, bits, cells);
}

int tg_world_biome(double x, double z)
{
    int ci;
    const TG_WChunk *c;
    if (!s_w.built) return -1;
    c = tg_w_chunk_at(x, z, &ci);
    return c ? (int)c->bio[ci] : -1;
}

void tg_world_biome_paint(double x, double z, double radius, int biome)
{
    int gx0, gx1, gz0, gz1, gx, gz;
    if (!s_w.built || s_w.frozen) return;
    gx0 = (int)floor((x - radius) / TG_WORLD_CELL); gx1 = (int)floor((x + radius) / TG_WORLD_CELL);
    gz0 = (int)floor((z - radius) / TG_WORLD_CELL); gz1 = (int)floor((z + radius) / TG_WORLD_CELL);
    for (gz = gz0; gz <= gz1; gz++)
        for (gx = gx0; gx <= gx1; gx++) {
            const double cx = (gx + 0.5) * TG_WORLD_CELL, cz = (gz + 0.5) * TG_WORLD_CELL;
            int ci;
            TG_WChunk *c;
            if ((cx - x) * (cx - x) + (cz - z) * (cz - z) > radius * radius) continue;
            c = tg_w_chunk_at_w(cx, cz, &ci);
            if (c && c->bio[ci] < 0) c->bio[ci] = (signed char)biome;   /* first paint wins */
        }
}

/* ------------------------------------------------------------- lifecycle -- */

void tg_world_free(void)
{
    int i;
    for (i = 0; i < TG_W_MAP_CAP; i++) {
        free(s_w_map[i]);
        s_w_map[i] = NULL;
    }
    s_w_nchunks = 0;
    memset(&s_w, 0, sizeof(s_w));
}

int  tg_world_ready(void)  { return s_w.built; }
void tg_world_freeze(void) { s_w.frozen = 1; }
int  tg_world_chunk_count(void) { return s_w_nchunks; }

/* Is the origin a legal start under this sampling offset? Dry with margin,
 * flat, and the lead-in straight (+Z, GRID_SPAN + 16 spans) walkable without
 * any structure. Returns a badness score (0 = perfect). */
static double tg_w_start_badness(double ox, double oz)
{
    const double margin = 2500.0;
    double bad = 0.0;
    int i;
    /* The lead-in runs along +X: TD5_TG_AXIS_HEADING is PI/2 and the walk
     * does x += sin(heading), so the grid straight is the +X axis and the
     * lateral is Z. */
    for (i = 0; i <= TD5_TG_GRID_SPAN + 24; i += 2) {
        const double rx = ox + (double)i * TG_WORLD_CELL;
        const double h  = tg_w_raw(rx, oz);
        const double hl = tg_w_raw(rx, oz - 6000.0), hr = tg_w_raw(rx, oz + 6000.0);
        double s;
        if (h < s_w.sea_abs + margin) bad += (s_w.sea_abs + margin - h) * 4.0;
        if (tg_w_river_t(rx, oz) < 1.0) bad += 5000.0;
        s = fabs(tg_w_raw(rx + 750.0, oz) - tg_w_raw(rx - 750.0, oz)) / 1500.0;
        if (s > 0.06) bad += (s - 0.06) * 40000.0;
        s = fabs(hr - hl) / 12000.0;
        if (s > 0.10) bad += (s - 0.10) * 20000.0;
    }
    /* [round F FD follow-up] THE START GRID STANDS ON LAND. The score above lets a flat start with a little water
     * under it beat a dry one on a slope: 16 of the first 100 seeds of the 200-seed audit ended their 900-offset search
     * with no perfect start, and seed 2094 kept one with the sea under grid spans 16..18 (a grid is never a bridge, so
     * the road ran open over it). Water under the grid straight -- its centre line or either kerb, sea or river -- now
     * outweighs any slope, so the search keeps a dry start whenever one exists in its 900 offsets. A start that scored
     * 0 is dry already, so every seed whose search found a perfect start keeps it (same bytes).
     * TD5RE_TG_GRID_ON_LAND=0 = the old score. */
    if (bad > 0.0 && td5_env_flag_on("TD5RE_TG_GRID_ON_LAND")) {
        const double kerb = 4500.0;   /* half the widest grid road + a verge */
        int wet = 0;
        for (i = 0; i <= TD5_TG_GRID_SPAN + 24; i++) {
            const double rx = ox + (double)i * TG_WORLD_CELL;
            int q;
            for (q = -1; q <= 1; q++) {
                const double rz = oz + (double)q * kerb;
                if (tg_w_raw(rx, rz) < s_w.sea_abs + 200.0 || tg_w_river_t(rx, rz) < 1.0) wet++;
            }
        }
        bad += (double)wet * 1.0e7;
    }
    return bad;
}

int tg_world_build(unsigned int seed, int target_spans)
{
    int relief_pct, sea_pct, mtn_pct, river_pct;
    tg_world_free();

    s_w.seed = seed;
    s_w.salt = tg_roll_hash_at(0x22010001u, 0);
    s_w.target_spans = target_spans;

    /* Knobs. Each is a seed ROLL unless pinned (unset = roll; the
     * TD5RE_ prefix puts them in the GENSTAMP env hash automatically). */
    relief_pct = td5_env_int("TD5RE_TG_WORLD_RELIEF", -1, -1, 400);
    sea_pct    = td5_env_int("TD5RE_TG_WORLD_SEA",    -999, -999, 60);
    mtn_pct    = td5_env_int("TD5RE_TG_WORLD_MOUNTAINS", -1, -1, 100);
    river_pct  = td5_env_int("TD5RE_TG_WORLD_RIVERS",    -1, -1, 100);
    if (relief_pct < 0) relief_pct = 70 + (int)(tg_roll_hash_at(0x22010002u, 0) % 90u);   /* 70..159 */
    if (sea_pct == -999) sea_pct = -35 + (int)(tg_roll_hash_at(0x22010003u, 0) % 70u);   /* -35..34 */
    if (mtn_pct < 0) mtn_pct = (int)(tg_roll_hash_at(0x22010004u, 0) % 101u);
    if (river_pct < 0) river_pct = (int)(tg_roll_hash_at(0x22010005u, 0) % 101u);

    s_w.relief   = 15000.0 * (double)relief_pct / 100.0;
    /* Sea level against the continental term (+-0.8 relief): the roll maps
     * -35% -> sea at -0.81 (almost no water), 0 -> -0.25 (~30% water),
     * +34% -> +0.29 (archipelago). */
    s_w.sea_abs  = s_w.relief * 0.8 * (((double)sea_pct / 100.0) * 1.6 - 0.25);
    s_w.mtn_bias = -0.20 + 0.7 * (double)mtn_pct / 100.0;      /* -0.20..0.50 */
    s_w.river_w  = (river_pct < 15) ? 0.0 : 0.006 + 0.014 * (double)river_pct / 100.0;
    s_w.built    = 1;                       /* tg_w_raw needs the params */

    /* [GEO TRACK] A real place needs NO offset search. The conditioner already
     * rotated the route so its start tangent lands on +X and translated it so
     * node 0 sits at the origin, and geo_fetch built the rasters in that same
     * frame, so the origin IS the start line by construction. Sea level comes
     * from the DEM's own datum rather than the SEA roll.
     *
     * The knob rolls above still run unchanged so a synthetic build with the
     * same seed is byte-identical: they are tg_roll_hash_at hashes, not RNG
     * draws, and s_w.relief is still read below for the detail octave. */
    if (td5_geo_loaded()) {
        double grid_rot = 0.0;
        int gw = 0, gh = 0;
        s_w.sea_abs = td5_geo_sea_y_raw();
        s_w.ox = 0.0;
        s_w.oz = 0.0;
        s_w.h0 = tg_w_raw(0.0, 0.0);
        s_geo_h0 = s_w.h0;
        s_geo_h0_ok = 1;
        td5_geo_grid(&gw, &gh, NULL, NULL, NULL, &grid_rot);
        TD5_LOG_I(LOG_TAG, "trackgen: [WORLD] GEO \"%s\" seed=%u grid=%dx%d "
                  "rot=%.6frad h0=%.0f sea=%.0f relief-knob=%.0f (detail octave "
                  "only)", td5_geo_place_name(), seed, gw, gh, grid_rot,
                  s_w.h0, s_w.sea_abs - s_w.h0, s_w.relief);
        return 1;
    }

    /* Start search: a deterministic spiral of offsets, 30000 units apart. */
    {
        double best = 1e30, bx = 0.0, bz = 0.0;
        int k;
        /* [round F FD follow-up] with TD5RE_TG_GRID_ON_LAND a search whose best start is still WET (1e7 per wet grid
         * cell, see tg_w_start_badness) goes on along the same spiral to 3600 offsets (a 60 x 60 square); a dry start
         * found in the first 900 stops exactly where it always did */
        const int kmax_dry = 900, kmax_wet = td5_env_flag_on("TD5RE_TG_GRID_ON_LAND") ? 3600 : 900;
        for (k = 0; k < kmax_wet && (k < kmax_dry || best >= 1.0e7); k++) {
            /* square spiral index -> (i,j) */
            int r = (int)floor((sqrt((double)k) + 1.0) / 2.0), i, j, side;
            int base = (2 * r - 1) * (2 * r - 1), d = k - base;
            if (r == 0) { i = 0; j = 0; }
            else {
                side = d / (2 * r); d %= (2 * r);
                switch (side) {
                    case 0:  i = r;      j = -r + d + 1; break;
                    case 1:  i = r - d - 1; j = r;       break;
                    case 2:  i = -r;     j = r - d - 1;  break;
                    default: i = -r + d + 1; j = -r;     break;
                }
            }
            {
                const double ox = 100000.0 + i * 30000.0;
                const double oz = 100000.0 + j * 30000.0;
                const double b  = tg_w_start_badness(ox, oz);
                if (b < best) { best = b; bx = ox; bz = oz; }
                if (b <= 0.0) break;
            }
        }
        s_w.ox = bx; s_w.oz = bz;
        s_w.h0 = tg_w_raw(bx, bz);
        s_geo_h0_ok = 0;                 /* a synthetic world: no geo datum */
        TD5_LOG_I(LOG_TAG, "trackgen: [WORLD] seed=%u relief=%.0f sea=%.0f "
                  "(sea%+d%%) mountains=%d%% rivers=%d%% start-offset=(%.0f,%.0f) "
                  "badness=%.0f after %d candidate(s)",
                  seed, s_w.relief, s_w.sea_abs - s_w.h0, sea_pct, mtn_pct,
                  river_pct, bx, bz, best, k + 1);
        /* [round F FD follow-up] last resort, no dry start in 3600 offsets: the ground under the grid straight is made
         * land (a road-bed conform at the start height, which tg_world_is_water reads as dry), so the grid still never
         * stands over water. Logged; counted by the 200-seed audit. */
        if (best >= 1.0e7 && td5_env_flag_on("TD5RE_TG_GRID_ON_LAND")) {
            const double gl = (double)(TD5_TG_GRID_SPAN + 24) * TG_WORLD_CELL;
            tg_world_conform_seg(0.0, 0.0, 0.0, gl, 0.0, 0.0, 4500.0, 3500.0);
            TD5_LOG_W(LOG_TAG, "trackgen: [GRID] no dry start in %d offsets (badness %.0f): the grid straight's ground "
                      "is raised to land (0..%.0f)", k, best, gl);
        } else if (k > 900) {
            TD5_LOG_I(LOG_TAG, "trackgen: [GRID] a dry start found only after widening the search to %d offsets", k + 1);
        }
    }
    return 1;
}

/* ----------------------------------------------------------- diagnostics -- */

void tg_world_log_stats(const char *tag, double x0, double z0, double x1, double z1)
{
    const int N = 96;
    int i, j, n = 0, sea = 0, river = 0, shore = 0, flat = 0, hill = 0, mtn = 0;
    double hmin = 1e30, hmax = -1e30;
    if (!s_w.built) return;
    for (j = 0; j < N; j++)
        for (i = 0; i < N; i++) {
            const double x = x0 + (x1 - x0) * ((double)i + 0.5) / N;
            const double z = z0 + (z1 - z0) * ((double)j + 0.5) / N;
            const double h = tg_world_h(x, z);
            switch (tg_world_class(x, z)) {
                case TG_WC_SEA:      sea++;   break;
                case TG_WC_RIVER:    river++; break;
                case TG_WC_SHORE:    shore++; break;
                case TG_WC_FLAT:     flat++;  break;
                case TG_WC_HILL:     hill++;  break;
                default:             mtn++;   break;
            }
            if (h < hmin) hmin = h;
            if (h > hmax) hmax = h;
            n++;
        }
    TD5_LOG_I(LOG_TAG, "trackgen: [WORLD] %s box (%.0f,%.0f)-(%.0f,%.0f): "
              "sea %d%% river %d%% shore %d%% flat %d%% hill %d%% mountain %d%%, "
              "height %.0f..%.0f (sea level %.0f), chunks=%d (%zu KB)",
              tag, x0, z0, x1, z1,
              sea * 100 / n, river * 100 / n, shore * 100 / n, flat * 100 / n,
              hill * 100 / n, mtn * 100 / n, hmin, hmax, tg_world_sea_y(),
              s_w_nchunks, (size_t)s_w_nchunks * sizeof(TG_WChunk) / 1024u);
}

void tg_world_dump(const char *dir, double x0, double z0, double x1, double z1)
{
    int N = 1024, M = 1024;   /* columns (x), rows (z): long side 1024 */
    char path[320];
    FILE *f;
    unsigned char *row;
    int i, j;
    double hmin = 1e30, hmax = -1e30;
    if (!s_w.built || !td5_env_flag_off("TD5RE_TG_WORLD_DUMP")) return;
    if (x1 - x0 > z1 - z0) M = (int)(1024.0 * (z1 - z0) / (x1 - x0));
    else                   N = (int)(1024.0 * (x1 - x0) / (z1 - z0));
    if (N < 16) N = 16;
    if (M < 16) M = 16;
    snprintf(path, sizeof path, "%s/WORLD.PGM", dir);
    f = fopen(path, "wb");
    if (!f) return;
    row = (unsigned char *)malloc((size_t)N);
    if (!row) { fclose(f); return; }
    for (j = 0; j < M; j += 8)
        for (i = 0; i < N; i += 8) {
            const double h = tg_world_h(x0 + (x1 - x0) * i / N, z0 + (z1 - z0) * j / M);
            if (h < hmin) hmin = h;
            if (h > hmax) hmax = h;
        }
    if (hmax - hmin < 1.0) hmax = hmin + 1.0;
    fprintf(f, "P5\n%d %d\n255\n", N, M);
    /* z grows DOWN the image (row 0 = z1), x grows right. Water is drawn at
     * 0..31 so the coastline reads at a glance; land maps to 64..255. */
    for (j = M - 1; j >= 0; j--) {
        const double z = z0 + (z1 - z0) * ((double)j + 0.5) / M;
        for (i = 0; i < N; i++) {
            const double x = x0 + (x1 - x0) * ((double)i + 0.5) / N;
            const double h = tg_world_h(x, z);
            unsigned occ = tg_world_occ(x, z);
            int v;
            if (occ & (TG_WO_ROAD | TG_WO_DRIVABLE)) v = 255;
            else if (occ & TG_WO_STREET) v = 200;
            else if (h < tg_world_water_y(x, z)) v = 8 + (int)(23.0 * (h - hmin) / (hmax - hmin));
            else v = 64 + (int)(160.0 * (h - hmin) / (hmax - hmin));
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            row[i] = (unsigned char)v;
        }
        fwrite(row, 1, (size_t)N, f);
    }
    free(row);
    fclose(f);
    TD5_LOG_I(LOG_TAG, "trackgen: [WORLD] heightmap dumped to %s (%dx%d, "
              "box (%.0f,%.0f)-(%.0f,%.0f), height %.0f..%.0f)",
              path, N, M, x0, z0, x1, z1, hmin, hmax);
}
