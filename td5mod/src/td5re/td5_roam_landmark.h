/**
 * td5_roam_landmark.h -- GEO FREE ROAM: the LANDMARK LIBRARY (Tier B, PORT-ONLY, round F FE).
 * Design: docs/plans/ROUND_F_FE_landmark_library.md (format, match rule, replace modes, pieces, budget).
 *
 * SOURCE. re/assets/library/<id>/LANDMARK.JSON (+ optional MODEL.OBJ), read once per scenery source (one per
 * stream worker: no shared state). The tracked seed is re/tools/landmark_library/, installed by
 * `python re/tools/geo_landmark_library.py install`.
 *
 * MATCH. A footprint record (OSM way, or S3D_RELATIONS.JSON relation outline) matches an entry by, in order:
 * its OSM id ("w<id>" / "r<id>"), its wikidata (Q number), its accent-folded name. First entry wins (entries sorted
 * by id, so the answer does not depend on the directory listing order).
 *
 * WHAT IT DRAWS. Visual only (Decision: roads-only invisible walls), never in the sim. The caller
 * (td5_roam_scenery.c sc_emit_buildings) builds the outline through the S3D core with the entry's BASE override,
 * then hands the built ring here: the parametric PIECES (or the drop-in mesh) are laid in the ring's minimum-area
 * box, its front toward the facing direction the caller measured (nearest plaza, else street).
 */
#ifndef TD5_ROAM_LANDMARK_H
#define TD5_ROAM_LANDMARK_H

#include <stdint.h>

typedef struct TG_TileCtx TG_TileCtx;
typedef struct TD5_RoamLmLib TD5_RoamLmLib;

/* replace modes */
enum { TD5_LMLIB_KEEP = 0,     /* "none": OSM mass + its parts stay, the pieces are added            */
       TD5_LMLIB_PARTS = 1,    /* "parts": what stands inside the outline is hidden, the outline is the base */
       TD5_LMLIB_ALL = 2 };    /* "all": the outline too, pieces / mesh only                          */

/* the census of one tile (summed by the dev CLI) */
typedef struct {
    int matched;          /* records of the owned tile that matched an entry                         */
    int placed;           /* of them, models laid (pieces or mesh)                                   */
    int by_mesh;          /* of them, from a drop-in MODEL.OBJ                                       */
    int pieces;           /* pieces laid                                                             */
    int piece_road;       /* pieces dropped: their plan meets the drivable surface                   */
    int detail_drop;      /* detail pieces dropped (budget or TD5RE_ROAM_LM_LIB_DETAIL=0)            */
    int cap_warn;         /* landmarks over their max_quads                                          */
    int hidden;           /* footprints hidden inside a replaced outline (parts, blobs, duplicates)  */
    int meshes, quads;    /* records + quads written by this module                                  */
    int base_override;    /* outlines whose height / roof / colour the entry set                     */
    int facing_plaza, facing_road, facing_fixed;   /* which rule chose the front                     */
} TD5_RoamLmLibStats;

/* the base override of an entry (has_* = 0: keep what OSM says) */
typedef struct {
    int replace;              /* TD5_LMLIB_*                                         */
    int has_h; double height_m;
    int has_roof; int roof3d; double roof_h_m;
    unsigned int wall_rgb, roof_rgb;   /* 0x01RRGGBB as TD5_GeoBuilding, 0 = keep  */
    int civic;                /* 1 = civic facade                                    */
    int facing_fixed; double facing_deg;   /* compass, clockwise from north         */
    int facing_pref;          /* 0 plaza then street (default), 1 street then plaza  */
    int front_side;           /* 0 any side, 1 a long side, 2 a short side           */
} TD5_RoamLmBase;

int  td5_roam_lmlib_enabled(void);                      /* TD5RE_ROAM_LM_LIB, default 1 */
/* NULL when off or the folder holds no valid entry. `place` filters entries that name one. */
TD5_RoamLmLib *td5_roam_lmlib_open(const char *place);
void td5_roam_lmlib_close(TD5_RoamLmLib *L);
int  td5_roam_lmlib_count(const TD5_RoamLmLib *L);
const char *td5_roam_lmlib_id(const TD5_RoamLmLib *L, int e);
uint32_t td5_roam_lmlib_fnv(const TD5_RoamLmLib *L);                       /* hash of every loaded entry (the census line) */

/* accent-folded lowercase alphanumeric FNV-1a of a UTF-8 name (0 for NULL / empty) */
uint32_t td5_roam_lmlib_name_hash(const char *utf8);
/* "Q1050663" -> 1050663 (0 when not a Q id) */
uint32_t td5_roam_lmlib_qid(const char *s);

/* entry index or -1. osm_id: the OSM id (way or relation), is_rel: 1 for a relation outline */
int  td5_roam_lmlib_match(const TD5_RoamLmLib *L, double osm_id, int is_rel, uint32_t name_hash, uint32_t qid);
void td5_roam_lmlib_base(const TD5_RoamLmLib *L, int e, TD5_RoamLmBase *out);

/* Lay entry e on the built ring (tile-local x/z, n points) at base height by (absolute, units). plaza / street: the
 * direction (dx, dz, any length) toward the nearest plaza outline / the street, NULL when there is none; the entry's
 * facing preference picks one (else a compass bearing it gives). sb: the sub-block every record goes to.
 * 0 on out of memory. */
int  td5_roam_lmlib_emit(TG_TileCtx *c, const TD5_RoamLmLib *L, int e, const double *rx, const double *rz, int n,
                         double by, const double *plaza, const double *street, int sb, TD5_RoamLmLibStats *st);

#endif
