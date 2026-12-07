/**
 * td5_roam_setpiece.h -- GEO FREE ROAM: the shipped SET PIECES in the city's parks (PORT-ONLY, round F FE feature 3).
 * Design: docs/plans/ROUND_F_FE_setpieces_in_city.md.
 *
 * RULE. An owned park (AREAS / PARK_RELATIONS kind PARK, >= SP_MIN_M2) hosts a piece when hash(area id) % 100 <
 * TD5RE_ROAM_SETPIECE_PCT (100 since round G GC). The piece: the city pool (tg_prefab_city_ok: passes the parking audit, the authored
 * fills included) walked from hash % n, the first with a valid spot. The spot: a 3 m grid over the polygon, yaw =
 * the polygon's minimum-area-box axis + k quarter turns; valid = the piece's footprint + a margin inside the outline
 * with no outline vertex in it, off the drivable surface, and not blocked by the caller (footways, plaza items);
 * the valid spot farthest from the outline wins. Visual only, never in the sim; every input is the record's own.
 */
#ifndef TD5_ROAM_SETPIECE_H
#define TD5_ROAM_SETPIECE_H

typedef struct TG_TileCtx TG_TileCtx;

typedef struct {
    int parks;          /* owned parks seen                                  */
    int eligible;       /* of them >= SP_MIN_M2                              */
    int gated;          /* of them passed the hash gate                      */
    int no_fit;         /* of them no pool piece found a valid spot          */
    int placed;         /* pieces stamped                                     */
    int by_piece[48];   /* per k_tg_prefabs row ([round G GC2] 32 -> 48: the built pieces are rows 32..38) */
    int tree_skip;      /* plaza tree lattice points left out under a piece  */
    int square;         /* parks left out: a mapped monument stands in them (a designed square) */
    int faced;          /* [feature 4] pieces the facing rule checked against their nearest street */
    int turned;         /* [feature 4] of them turned round so their front faces that street */
    int plaza_ring;     /* [round G GC2 item 8] spots refused: inside a ring of paths (a plaza's paved centre) */
    int spread_moved;   /* [round G GC2 item 8] parks whose kind the spread rule changed from the hash pick */
    int crown_drop;     /* [round G GC2 item 8] trees left out because their crown would reach a piece         */
    int audit_crown;    /* [round G GC2 item 8] emitted trees whose crown reaches a piece (must be 0)          */
    int audit_road, audit_water, audit_piece, audit_blocked;   /* [round G GC item 4] stamped footprints on a road / on water /
                                                                 * over another piece / blocked by the caller: all must be 0 */
} TD5_RoamSetpieceStats;

/* 1 = a quad (tile-local x/z, 4 corners) is blocked by something the caller knows (footways, plaza furniture) */
typedef int (*TD5_RoamSpBlockFn)(void *u, const double *x, const double *z);

int td5_roam_setpiece_enabled(void);   /* TD5RE_ROAM_SETPIECES, default 1 */

/* One owned park (tile-local ring rx/rz[n], OSM area id, area m2). Stamps at most one piece into the ctx and, when
 * it does, writes its footprint (4 corners x then z, tile-local, + 1.5 m) to rect. 1 placed, 0 none, -1 OOM. */
int td5_roam_setpiece_area(TG_TileCtx *c, double area_id, double area_m2, const double *rx, const double *rz, int n,
                           TD5_RoamSpBlockFn blocked, void *u, TD5_RoamSetpieceStats *st, double rect[8], double bare[8]);
/* [round G GC item 4] bare = the footprint itself (no pad), for the caller's audit. TD5RE_ROAM_SETPIECE_PCT default 100
 * (every park with room; 35 = round F FE). The caller (td5_roam_scenery.c sc_sp_blocked) also refuses drawn water and
 * another piece of the tile (TD5RE_ROAM_SETPIECE_GUARD, 1). */

#endif
