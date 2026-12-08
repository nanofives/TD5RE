/* td5_geo_landmarks.c -- GEO TRACK: which footprints belong to one LANDMARK (PORT-ONLY)
 *
 * Since round I IB item 8 this file holds only the APRON hull (td5_geolm_apron), which free roam's scenery uses
 * (td5_roam_scenery.c). The landmark CLUSTERING (anchors, building:part adoption, conflation vetoes, major-landmark
 * forecourts: td5_geolm_cluster and its accessors) served the strip geo build's binder; that build was deleted in
 * round S (a7f7fff7) and the clustering had no caller since, so every reader in td5_tg_city.c read an empty table.
 * Free roam groups a landmark's footprints itself (td5_roam_scenery.c, the halo set). Design history:
 * docs/plans/GEO_LANDMARKS.md; the deleted code is in git before round I IB.
 */
#include "td5_geo_landmarks.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- apron --- */

typedef struct { double x, z; } GeolmPt;

static double geolm_cross(const GeolmPt *o, const GeolmPt *a, const GeolmPt *b)
{
    return (a->x - o->x) * (b->z - o->z) - (a->z - o->z) * (b->x - o->x);
}

static int geolm_pt_cmp(const void *pa, const void *pb)
{
    const GeolmPt *a = (const GeolmPt *)pa, *b = (const GeolmPt *)pb;
    if (a->x != b->x) return a->x < b->x ? -1 : 1;
    if (a->z != b->z) return a->z < b->z ? -1 : 1;
    return 0;
}

int td5_geolm_apron(const double *rx, const double *rz, int n, double margin,
                    double *ox, double *oz, int *on, int omax)
{
    GeolmPt pts[TD5_GEOB_RING_MAX], hull[2 * TD5_GEOB_RING_MAX + 2];
    int i, k = 0, t, nh;

    if (on) *on = 0;
    if (n < 3 || n > TD5_GEOB_RING_MAX || !ox || !oz || !on) return 0;
    for (i = 0; i < n; i++) { pts[i].x = rx[i]; pts[i].z = rz[i]; }
    qsort(pts, (size_t)n, sizeof(pts[0]), geolm_pt_cmp);
    /* Andrew's monotone chain. */
    for (i = 0; i < n; i++) {
        while (k >= 2 && geolm_cross(&hull[k - 2], &hull[k - 1], &pts[i]) <= 0.0) k--;
        hull[k++] = pts[i];
    }
    for (i = n - 2, t = k + 1; i >= 0; i--) {
        while (k >= t && geolm_cross(&hull[k - 2], &hull[k - 1], &pts[i]) <= 0.0) k--;
        hull[k++] = pts[i];
    }
    nh = k - 1;
    if (nh < 3 || nh > omax) return 0;
    /* MITRED offset: each vertex moves along the sum of its two edge normals,
     * scaled so BOTH adjacent edges end up `margin` out. A radial push from the
     * centroid (the first cut) gave a 117 x 76 m hull a wider margin along its
     * long axis than across it, which is an oval, not an apron. */
    for (i = 0; i < nh; i++) {
        const GeolmPt *p0 = &hull[(i + nh - 1) % nh], *p1 = &hull[i],
                      *p2 = &hull[(i + 1) % nh];
        double e1x = p1->x - p0->x, e1z = p1->z - p0->z;
        double e2x = p2->x - p1->x, e2z = p2->z - p1->z;
        const double l1 = hypot(e1x, e1z), l2 = hypot(e2x, e2z);
        double n1x, n1z, n2x, n2z, d, mx, mz;
        if (l1 < 1e-9 || l2 < 1e-9) { ox[i] = p1->x; oz[i] = p1->z; continue; }
        /* CCW hull in (x, z): the outward normal of edge (dx, dz) is (dz, -dx). */
        n1x = e1z / l1; n1z = -e1x / l1;
        n2x = e2z / l2; n2z = -e2x / l2;
        d = 1.0 + n1x * n2x + n1z * n2z;
        if (d < 0.2) d = 0.2;          /* a spike would fling the corner out */
        mx = (n1x + n2x) / d; mz = (n1z + n2z) / d;
        ox[i] = p1->x + mx * margin;
        oz[i] = p1->z + mz * margin;
    }
    *on = nh;
    return 1;
}
