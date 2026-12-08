/* td5_geo_landmarks.h -- GEO TRACK: the landmark APRON hull (PORT-ONLY). See docs/plans/GEO_LANDMARKS.md.
 *
 * Until round I IB this module also grouped footprints into landmark CLUSTERS (td5_geolm_cluster: anchors, adopted
 * building:parts, conflation vetoes, major-landmark forecourts) for the strip geo build's binder. That build was
 * deleted in round S and the clustering lost its only caller, so it was removed (round I IB item 8). Free roam
 * groups its landmarks in td5_roam_scenery.c and calls only td5_geolm_apron below.
 */
#ifndef TD5_GEO_LANDMARKS_H
#define TD5_GEO_LANDMARKS_H

#include "td5_geo_buildings.h"

/* The apron: convex hull of the ring (rx,rz)[n], every hull edge pushed outward
 * by `margin` world units (mitred corners), written to
 * (ox,oz)[*on]. `omax` is the capacity. Convex on purpose: the footprint can be
 * a 46-gon with a notched facade, and an apron that followed the notches would
 * be a second building outline rather than open ground. Returns 0 when the
 * ring has no area (fewer than 3 hull points). */
int  td5_geolm_apron(const double *rx, const double *rz, int n, double margin,
                     double *ox, double *oz, int *on, int omax);

#endif /* TD5_GEO_LANDMARKS_H */
