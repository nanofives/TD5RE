/**
 * td5_roam_race.h -- GEO FREE ROAM: the SPRINT RACE inside the free-roam world (PORT-ONLY, F6-B).
 * See docs/plans/GEO_FREE_ROAM.md (Decisions: race inside the free-roam world with live walls,
 * sprint A to B first, traffic / cops toggles per race; F6 row).
 *
 * WHAT IT IS. A race on the route planned in F5-A (td5_roam_route.h), run in the SAME roam session:
 * no level reload, no strip. The flow:
 *
 *   OFF --(R in the route map / pause, R on a saved route in the load list, the geo generator's RACE
 *        ROUTE)--> COUNTDOWN with the frontend's race settings (td5_roam_prefs_get; [roam HA] the in-race
 *        setup panel is gone): the car is put on START facing the route, the barriers are built
 *          (td5_roam_barrier.h, F6-A), the pause menu closes and the game's 3-2-1 freezes the field.
 *   COUNTDOWN --(GO)--> RACING: progress is the DISTANCE ALONG the route polyline (no spans):
 *          checkpoints at the route's via points, wrong-way and off-route warnings, distance to the
 *          finish, checkpoint splits against the best run.
 *   RACING --(distance along reaches the FINISH)--> FINISHED: results panel (time, splits, best per
 *          route name in routes/<name>.best), the car brakes to a stop. [roam HA] ENTER leaves the session
 *          back to the geo generator, M opens the route map, F5 races the route again.
 *   Any state --(A in the route map during a race, LEAVE FREE ROAM, restart, session end)--> OFF.
 *
 * BARRIERS ARE RACE-TIME ONLY. td5_roam_race_barriers_live() is 1 in COUNTDOWN and RACING; the roam wall
 * resolver (td5_roam_physics.c) asks td5_roam_race_wall_probe() for every racer body probe, and the
 * deeper of the road push and the barrier push wins, inside the same ONE combined push per actor per
 * tick (pinch / tip rules included). Traffic (slot >= 6) never collides with a barrier. Turn boards
 * (kind 1) never collide.
 *
 * GAME HOOKS (td5_game.c, td5_input.c, td5_roam_route_ui.c, td5_roam_physics.c; each a one-line
 * call, self-gated: a no-op outside a roam session). The game is driven by REQUESTS this module
 * raises and the game takes (td5_roam_race_take_*), so the module needs no td5_game.h mutator.
 *
 * STATE. One file-scope struct per .c (td5_roam_race.c: flow; td5_roam_race_wall.c: barrier
 * collision layer). Main thread only.
 */
#ifndef TD5_ROAM_RACE_H
#define TD5_ROAM_RACE_H

#include <stddef.h>
#include <stdint.h>
#include "td5_roam_mode.h"   /* [round F FB item 4] TD5_ROAM_FIELD_MAX */

struct TD5_Actor;

#define TD5_RRACE_OFF        0
#define TD5_RRACE_COUNTDOWN  2
#define TD5_RRACE_RACING     3
#define TD5_RRACE_FINISHED   4

#define TD5_RRACE_MAX_CP     32      /* checkpoints = via points + the finish ([round F FB item 4] 24 -> 32) */
#define TD5_RRACE_MAX_LAPS   10      /* [F9a] circuit laps 1..10 (= TD5_ROUTE_MAX_LAPS) */
#define TD5_RRACE_TICK_HZ    30      /* sim ticks per second */

typedef struct {
    int laps;        /* 1 for a sprint; a circuit: 1..10 (mirrors the route's laps, td5_roam_route_set_type) */
    int traffic;     /* [F8] 0 off / 1 low / 2 high (td5_roam_traffic.c) */
    int cops;        /* [F10] 0 off (the default) / 1 on: police on the route corridor (td5_roam_cops.c) */
    int opponents;   /* [F7] AI racers 0..td5_roam_ai_max() (9, td5_roam_ai.h); 0 = a solo sprint */
    int time_trial;  /* [round F FB] 1 = TIME TRIAL: solo, traffic and cops off, best + ghost per route */
    int cop_chase;   /* [round F FB item 3] 1 = COP CHASE, single player (the player is the cop); split screen
                      * takes the lobby's COP CHASE mode (td5_roam_lobby_cop_chase) */
} TD5_RoamRaceSetup;

/* The last finished (or abandoned) run, for the results panel and the self-test. */
typedef struct {
    int      finished;               /* 1 = crossed the finish                          */
    char     name[32];               /* route name ("" = unsaved)                       */
    uint32_t hash;                   /* route edge hash                                 */
    double   length_m;
    long     ticks;                  /* race time in sim ticks                          */
    int      ncp;                    /* checkpoints incl. the finish                    */
    long     split_ticks[TD5_RRACE_MAX_CP];
    long     best_ticks;             /* best for this route before this run, 0 = none   */
    int      new_best;
    long     wrong_way_ticks, off_route_ticks;
    double   max_lateral_m;          /* farthest the car got from the route polyline    */
    int      setup_traffic, setup_cops;
    /* [F7] the field: player + opponents in finishing order (rank 1 first), refreshed every tick */
    int      nfield;
    int      field_slot[TD5_ROAM_FIELD_MAX];     /* [round F FB item 4] 6 -> 10 */
    long     field_ticks[TD5_ROAM_FIELD_MAX];    /* finish time, 0 = not finished (yet)           */
    double   field_along_m[TD5_ROAM_FIELD_MAX];
    int      player_rank;             /* 1-based, 0 = solo                             */
    /* [F9a] a CIRCUIT: laps of the route's closed loop (td5_roam_lap.h). ncp / split_ticks stay 0 / unused. */
    int      circuit;                 /* 1 = a circuit race                                              */
    int      laps;                    /* laps to run                                                     */
    int      laps_done;               /* laps the player completed                                       */
    long     lap_ticks[TD5_RRACE_MAX_LAPS];   /* race ticks at the END of each completed lap (cumulative) */
    long     best_lap_ticks;          /* the player's fastest lap this race, 0 = none                    */
    long     best_lap_prev;           /* fastest lap saved for this route before this race, 0 = none     */
    int      new_best_lap;
    long     lap_jumps;               /* ticks the lap count rose by more than 1 (must be 0)             */
    int      field_laps[TD5_ROAM_FIELD_MAX];   /* laps each field entry completed                         */
    double   lap_len_m;               /* the loop length                                                 */
} TD5_RoamRaceResult;

/* ---- state ------------------------------------------------------------------ */
int  td5_roam_race_state(void);
int  td5_roam_race_traffic_level(void);      /* [F8] the running race's TRAFFIC row: 0 off / 1 low / 2 high */
int  td5_roam_race_cops(void);               /* [F10] the running race's COPS row: 1 on / 0 off (default) */
int  td5_roam_race_running(void);            /* COUNTDOWN or RACING */
int  td5_roam_race_go_serial(void);
/* ---- [round F FB item 2] TIME TRIAL (plan docs/plans/ROUND_F_FB_time_trial.md) ----
 * A time trial is a race with time_trial = 1: no opponents, cops off, traffic the player's choice ([round G GE]).
 * Its best lives in routes/tt2/<id>.best (+ <id>.ghost); [round G GE] id = FNV-1a of the START and FINISH junction
 * nodes (+ the driven edge hash for a circuit), the type, the laps, traffic on/off and wet roads. */
#define TD5_TT_NONE      0
#define TD5_TT_FIRST     1   /* no best before: this run set it */
#define TD5_TT_NEW_BEST  2
#define TD5_TT_SLOWER    3   /* not beaten (equal counts as not beaten) */
typedef struct {
    int      active;          /* the running / last race is a time trial */
    uint32_t id;
    long     prev_best;       /* best before this run, 0 = none */
    long     ticks;           /* this run, 0 = not finished */
    int      verdict;         /* TD5_TT_* once finished */
    long     delta;           /* ticks - prev_best (negative = faster) */
    int      ghost_frames;    /* frames of the ghost loaded for this run, 0 = none */
    int      ghost_saved;     /* frames written at this finish, 0 = none */
} TD5_RoamTTInfo;
int  td5_roam_race_time_trial(void);                         /* the running race is a time trial */
/* [round G GE] Mariano 2026-12-06 (plan docs/plans/ROUND_G_GE_roam_tt_replay.md): a time trial starts from the menu only
 * (td5_roam_race_start_prefs returns -1 for one; RACE AGAIN / RESTART of a menu-started one still work), its TRAFFIC is the
 * player's choice (cops stay off), and its best is keyed by START + FINISH (see rr_tt_make_id). */
int  td5_roam_race_tt_menu_only(void);                       /* TD5RE_ROAM_TT_MENU_ONLY (default 1) */
int  td5_roam_race_prefs_tt_refused(void);                   /* R now would be a time trial the menu must start */
int  td5_roam_race_tt_traffic_choice(void);                  /* TD5RE_ROAM_TT_TRAFFIC (default 1 = the setup row) */
/* ---- [round F FB item 3] COP CHASE in the city (plan docs/plans/ROUND_F_FB_copchase_city.md) ---- */
#define TD5_CC_FREE     0
#define TD5_CC_BUSTED   1
#define TD5_CC_FINISH   2    /* escaped: through the FINISH */
#define TD5_CC_LOST     3    /* escaped: far from every cop long enough */
#define TD5_CC_TIMEOUT  4    /* escaped: still free at the time cap */
int  td5_roam_race_cop_chase(void);                          /* the running / last race is a city cop chase */
int  td5_roam_race_cc_free(int slot);                        /* 1 = a suspect still free (cops aim at these) */
int  td5_roam_race_cc_state(int slot);                       /* TD5_CC_* of racer slot `slot` (-1 = not a suspect) */
void td5_roam_race_tt_info(TD5_RoamTTInfo *out);             /* kept after the session ends (results screen) */
int  td5_roam_race_tt_verdict_text(char *buf, size_t cap);   /* 1 = the last finished race was a time trial */
#ifndef TD5RE_RELEASE
void td5_roam_race_dev_tt_reset(int on);   /* DEV: the next time trial deletes its routes/tt files first (rows) */
#endif          /* [round F FB] bumped at every GO (process lifetime; the replay recorder) */
int  td5_roam_race_barriers_live(void);      /* barrier collision on (COUNTDOWN, RACING; FINISHED while opponents still run) */
void td5_roam_race_reset(void);              /* roam session start / end: back to OFF, barriers cleared */
const TD5_RoamRaceResult *td5_roam_race_result(void);
/* Distance along the route (m), its length, lateral offset (m). 0 when not racing. */
void td5_roam_race_progress(double *along_m, double *length_m, double *lateral_m);
/* [F9a] a circuit race is on / its laps; `along_m` above is then the TOTAL distance (laps included)
 * and `length_m` the race distance (laps x lap). Lap this racer is on, 1-based (0 = not a circuit). */
int  td5_roam_race_circuit(void);
int  td5_roam_race_laps(void);
int  td5_roam_race_lap_now(void);

/* ---- entry points ------------------------------------------------------------ */
/* [roam HA] Race the planned route now with the frontend's race settings (td5_roam_prefs_get: opponents,
 * traffic, cops; type and laps from the planner). 1 when started; 0 = not a planned route / a race is on;
 * -1 = [round G GE item 2] the settings say TIME TRIAL, which starts from the menu only. */
int  td5_roam_race_start_prefs(void);
/* Start now with `s` (NULL = defaults): grid, barriers, countdown. 1 on success. */
int  td5_roam_race_start(const TD5_RoamRaceSetup *s);
void td5_roam_race_abandon(void);            /* back to OFF, the car stays where it is */
long td5_roam_race_fin_ticks(void);          /* [HF] dev: ticks since the player's finish, 0 when not finished */
int  td5_roam_race_player_finished(void);    /* [HF] the player crossed the line (run-out / results) */
void td5_roam_race_draw_world(int view);     /* [HF] START / FINISH gantries, world pass, pane 0 ([roam RA] every pane in split screen) */
int  td5_roam_race_wrong_way(void);          /* [HF] 1 while the route-direction check says WRONG WAY (stock HUD draws it) */

/* ---- [roam RA] split screen: one progress / finish / result per local human (racer slot h = human h) ---- */
int  td5_roam_race_humans(void);                         /* humans in the race (0 when no race) */
int  td5_roam_race_human_finished(int slot);             /* that human crossed the line (its pane: FINISH, run-out) */
int  td5_roam_race_human_wrong_way(int slot);            /* that human's WRONG WAY */
void td5_roam_race_progress_slot(int slot, double *along_m, double *length_m, double *lateral_m);
const TD5_RoamRaceResult *td5_roam_race_result_slot(int slot);   /* NULL past the human slots */

/* ---- [round VE] the NORMAL race end (td5_game.c): fade, finishing place / star, results screen ---- */
/* Once every human is through the line td5_game.c ends the race the way a normal race ends: it reads the
 * final field below into its results tables, fades out (the victory star on a single-player win) and the
 * frontend shows the normal results screen + post-race menu. The roam results panel is gone. */
typedef struct {
    int  slot;                       /* racer slot (0..humans-1 = the local humans, then the opponents) */
    int  finished;                   /* 1 = crossed the line; 0 = an opponent still racing (time estimated) */
    long ticks;                      /* race ticks at the line (30 Hz), or the estimate from its pace */
    int  nlap;                       /* a circuit human: completed laps in lap[] */
    long lap[TD5_RRACE_MAX_LAPS];    /* per-lap durations (ticks) */
} TD5_RoamFinalEntry;
int  td5_roam_race_end_ready(void);                                   /* 1 = every human is through: end the race now */
int  td5_roam_race_final_field(TD5_RoamFinalEntry *out, int max);     /* rank order (1st first); count written */
void td5_roam_race_setup_get(TD5_RoamRaceSetup *out);                 /* the running / last race's setup */
#ifndef TD5RE_RELEASE
void td5_roam_race_dev_hold_end(int on);   /* DEV: the sprint tests judge the finished race before the end runs */
#endif

/* ---- game hooks -------------------------------------------------------------- */
void     td5_roam_race_frame(void);          /* once per rendered frame, after td5_roam_route_ui_frame */
void     td5_roam_race_tick(void);           /* once per sim tick, after physics (normal tick path) */
void     td5_roam_race_draw_hud(void);       /* HUD overlay pass */
uint32_t td5_roam_race_filter_bits(int slot, uint32_t bits);   /* a human through the line: run-out then a stop
                                                                * ([roam RA] every human slot; a pad's packed pedal axis
                                                                * is rewritten, never its alias bits) */
int      td5_roam_race_take_pause_close(void);   /* 1 once: the game closes its pause menu now */
int      td5_roam_race_take_countdown(void);     /* ticks per digit to arm the 3-2-1 with, once; 0 = none */
int      td5_roam_race_hide_route_hint(void);    /* 1 = the route planner's HUD hint line stays off */

/* ---- the racer-only barrier collision layer (td5_roam_race_wall.c) ----------- */
/* Called by td5_roam_resolve_walls for body probe `probe` (0..7) of racer `slot` at (x, z, y) (24.8
 * WORLD). When the probe is in a live MOUTH barrier (inside the panel or past it on the closed side,
 * within the segment), writes the push back to the open side (plain world units, the locator's
 * push_* convention) and returns 1. 0 for traffic, turn boards, or no race. */
int  td5_roam_race_wall_probe(int slot, int probe, int32_t x, int32_t z, int32_t y,
                              int32_t *push_x, int32_t *push_z, int32_t *push_dist);
/* [F10] the same test for a COP body probe (cops are racer-like: barriers block them). Plain world units out. */
int  td5_roam_race_wall_probe_cop(int32_t x, int32_t z, int32_t y, int32_t *push_x, int32_t *push_z, int32_t *push_dist);
void td5_roam_race_wall_begin(void);         /* race start: drop the side table (barriers rebuilt) */
void td5_roam_race_wall_end(void);
void td5_roam_race_wall_note_hit(int slot);  /* the resolver applied a barrier push to `slot` this tick */

typedef struct {
    long probes_tested;       /* probe x barrier tests near enough to matter                   */
    long contacts;            /* probe contacts (pushes returned)                              */
    long hits;                /* resolver ticks where a barrier push was applied (any racer)   */
    long hits_slot0;
    long side_patch, side_route, side_fallback;   /* how each barrier's open side was decided  */
    long chassis_past;        /* ticks a racer CHASSIS centre was past a barrier (closed side)  */
    double max_pen_m;         /* deepest probe penetration past the panel face, metres         */
    double max_chassis_past_m;
    int  barriers, mouths;
    long beyond_skips;        /* [HE] probe x panel tests skipped: the car's chassis is more than 3 m past that panel */
} TD5_RoamRaceWallStats;
void td5_roam_race_wall_stats(TD5_RoamRaceWallStats *out);

#ifndef TD5RE_RELEASE
/* ---- DEV: the `roam-sprint` self-test (td5_roam_race_drive.c) ----------------- */
#define TD5_RSPRINT_FULL      1
#define TD5_RSPRINT_SMOKE     2
#define TD5_RSPRINT_FULL_AI   3   /* [F7] 5 AI on a 3 km casco sprint, no scripted wrong turns */
#define TD5_RSPRINT_SMOKE_AI  4   /* [F7] the smoke sprint with 5 AI */
#define TD5_RCIRCUIT_FULL     5   /* [F9a] 3-lap ~1.5 km circuit incl. a plaza ring, 3 AI */
#define TD5_RCIRCUIT_SMOKE    6   /* [F9a] the same loop, 2 laps, 3 AI */
#define TD5_RSPRINT_PARTIDO   7   /* [F9b] Plaza Moreno -> City Bell centre -> Plaza Moreno, ~24 km, solo, the whole-partido proof */
#define TD5_RSPRINT_PARTIDO_SHORT 8 /* [F9b] Plaza Moreno out of the casco to the north-west, solo: tiles built on demand + a rebase */
#define TD5_RSPRINT_BERISSO   9   /* [roam SB] Plaza Moreno -> Berisso centre, solo, the planner's route (Gran La Plata) */
#define TD5_RSPRINT_ENSENADA 10   /* [roam SB] Plaza Moreno -> Ensenada centre, solo, the planner's route (Gran La Plata) */
/* Arm before the roam session launches. The test plans + saves its route once the planner graph is
 * ready, loads it back by name, starts the race and drives it (pure pursuit on the polyline), with
 * scripted wrong turns into closed mouths that must be stopped by a barrier. */
void     td5_roam_sprint_test_arm(int mode);
void     td5_roam_sprint_test_frame(void);   /* once per frame from td5_roam_race_frame: plan, setup, start */
void     td5_roam_sprint_test_disarm(void);
/* [roam RA] the split-screen rows: n humans (slot 0 this test, the others simulated test players); per-human checks */
void     td5_roam_sprint_test_set_humans(int n);
void     td5_roam_sprint_test_set_natural_end(int on);   /* [round VE] the v12 row: no end hold, judged at the line */
void     td5_roam_sprint_test_set_cops(int on);          /* [round F FB] the replay field row: COPS on (after _arm) */
void     td5_roam_sprint_test_set_time_trial(int on);    /* [round F FB item 2] the tt rows (after _arm) */
void     td5_roam_sprint_test_set_tt_traffic(int lvl);   /* [round G GE item 3] the tt rows' TRAFFIC (after _arm) */
void     td5_roam_sprint_test_set_menu_only_check(int on);   /* [round G GE item 2] start via R: TT refused, sprint started */
void     td5_roam_sprint_test_menu_only_result(int *tt, int *sprint);
void     td5_roam_sprint_test_set_route_variant(int v);  /* [round G GE item 4] smoke route: 0 as is, 1 detour, 2 reversed (before _waypoints) */
void     td5_roam_sprint_test_set_cop_chase(int on);     /* [round F FB item 3] the single-player cc rows (after _arm) */
void     td5_roam_sprint_test_set_opponents(int n);      /* [round F FB item 4] an AI row's opponents (after _arm), 0..9 */
void     td5_roam_sprint_test_set_pins(int n);           /* [round F FB item 4] re-plan the route through n pins (after _arm) */
void     td5_roam_race_dev_cc_params(int head_s, int esc_m);   /* [round F FB item 3] DEV: -1 = the knob */
int      td5_roam_sprint_test_mode(void);
uint32_t td5_roam_sprint_test_bits(struct TD5_Actor *a);   /* slot 0 control bits, 0 when idle */
int      td5_roam_sprint_test_done(void);
int      td5_roam_sprint_test_verdict(char *note, size_t n);   /* 0 PASS / 1 WARN / 2 FAIL */
/* Waypoints of the scripted routes (lat/lon, START first, FINISH last), for the census tools. */
int      td5_roam_sprint_route_waypoints(int mode, double (*ll)[2], int max);
void     td5_roam_race_dev_hold_finish(int on);   /* [HE] no checkpoints / finish while on */

/* ---- DEV: the `roam-walls` test (td5_roam_wall_test.c, [HE]) ------------------- */
/* TD5RE_ROAM_WALL_TEST=1 with --Roam=1 --RoamSpawn=<START> (and TD5RE_ROAM_STREAM=0): plans the route
 * (TD5RE_ROAM_WALL_WP="lat,lon;lat,lon;..." or Mariano's geo_map sprint), starts a solo race, then
 *   1. FLOOD: fills the car-passable drivable surface from the route with every mouth barrier as a cut; any
 *      reached road that is not the route's own surface nor a linked arm is a leak (exits listed);
 *   2. ATTACK: puts the car in front of every closed mouth and drives it at the panel (middle at 90 km/h, both
 *      kerb ends at 50 km/h, 30 degrees out): the chassis past the panel or on the closed arm is a leak.
 * Writes <log dir>roam_wall_test.txt + roam_wall_flood.csv + roam_wall_attack.csv, logs a verdict, quits. */
void     td5_roam_wall_test_frame(void);
int      td5_roam_wall_test_bits(struct TD5_Actor *a, uint32_t *bits);   /* 1 = the test drives slot 0 now */
#endif

#endif /* TD5_ROAM_RACE_H */
