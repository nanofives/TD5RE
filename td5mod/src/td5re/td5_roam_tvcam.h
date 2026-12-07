/* td5_roam_tvcam.h -- GEO FREE ROAM: the TV-style replay camera of a city race (PORT-ONLY, round G GE item 1).
 *
 * The strip replay switches between authored trackside cameras and the chase camera by itself. The city has
 * no authored camera points, so this module places them from the street graph while the replay plays:
 *   - CORNER shots: an eye at a street corner of a junction the car will pass in 2..5 s (the bisector of two
 *     neighbouring arms, as far out as the drivable surface goes = at the kerb), 5 m up;
 *   - KERB shots: an eye 2 m in from the kerb beside the car's recorded path 2.5..4 s ahead, 3 m up (a kerb
 *     with a median past it scores lower: trees and posts stand there).
 * A candidate is kept only when the eye stands over a street (never inside a building, which never stands on
 * the drivable surface), under no bridge deck, on no tunnel or building-passage edge, and the line from the eye
 * to the car stays over the streets (blocks of buildings break it) for at least 2 s from the cut (the car within 60 m at the cut). The one that
 * sees the car longest wins (a corner is preferred at equal time). A shot ends when the car is 90 m away, is
 * past and 35 m away, or has been out of sight for 0.3 s; after three shots in a row, 4 s on the chase camera.
 *
 * Render only: reads the recorded frames (td5_replay.c) and the resident road tiles, writes nothing the sim
 * reads. Knob TD5RE_ROAM_REPLAY_CAM: 0 = chase only, 1 = round F FB's side shot, 2 = this (default).
 */
#ifndef TD5_ROAM_TVCAM_H
#define TD5_ROAM_TVCAM_H

#include <stdint.h>

/* the camera of `view` for posed frame k of nfr, following `slot`. eye_place = 24.8 PLACE frame; returns 1 for a
 * street shot (eye_place written), 0 = the chase camera this tick. *cut = 1 when the shot changed this tick. */
int  td5_roam_tvcam_solve(int view, int slot, int k, int nfr, int64_t eye_place[3], int *cut);
void td5_roam_tvcam_reset(void);   /* a new playback */
int  td5_roam_tvcam_current(int view);   /* 0 chase, 1 corner shot, 2 kerb shot (the frames name it) */
int  td5_roam_tvcam_close_frame(int view);   /* street shot: the frame of its planned closest approach, -1 none */

typedef struct {
    long   shots_corner, shots_kerb;   /* street shots cut to, by where the eye stands */
    long   chase_spans;                /* chase-camera spells (start + after three shots + no candidate) */
    long   plans, plans_empty;         /* shot searches, the ones that found no candidate */
    long   cand_tested, cand_bad_eye;  /* candidates scored; eyes refused (no street / under a deck / tunnel) */
    long   shot_ticks, shot_seen;      /* ticks on a street shot; of them, with the car in sight */
    long   eye_bad_ticks;              /* ticks on a street shot whose eye is NOT over a street or is under one */
    long   end_far, end_past, end_lost, end_long;   /* why the shots ended */
    double plan_ms_max;
    double dmin_m, dmax_m;             /* closest / farthest eye-car distance seen on a shot */
} TD5_RoamTvcamStats;
void td5_roam_tvcam_stats(TD5_RoamTvcamStats *out);

#endif /* TD5_ROAM_TVCAM_H */
