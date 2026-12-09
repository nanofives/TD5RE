/**
 * td5_roam_race.c -- GEO FREE ROAM: the sprint race flow (PORT-ONLY, F6-B).
 * Contract: td5_roam_race.h. Route model: td5_roam_route.h (F5-A). Barriers: td5_roam_barrier.h (F6-A).
 * The racer-only barrier collision layer is td5_roam_race_wall.c, the DEV self-test driver
 * td5_roam_race_drive.c.
 *
 * PROGRESS. The race keeps its OWN copy of the route polyline (place frame) taken at START, so the
 * planner can be edited, saved or cleared mid-race without moving the finish line. The car's
 * distance along it is the projection on the nearest polyline segment inside a window round the
 * last answer (-40 m .. +150 m), so a route that crosses itself never jumps ahead. Checkpoints are
 * the via points' distances along the polyline (projected in order), the last one is the FINISH.
 *
 * TIME. Race time is the number of sim ticks td5_roam_race_tick() ran in RACING (the hook runs once
 * per sim tick that is not frozen: pause menu, the 3-2-1 and the stream hold do not count).
 *
 * ONE file-scope struct (R) holds the state. Main thread only.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "td5_platform.h"
#include "td5_vfx.h"            /* [round F FB item 5] td5_weather_roads_wet / td5_weather_grip_pct */
#include "td5_config.h"
#include "td5_fp.h"
#include "td5_geo.h"
#include "td5re.h"
#include "td5_types.h"
#include "td5_race_state.h"
#include "td5_hud.h"
#include "td5_render.h"         /* g_render_width_f / g_render_height_f */
#include "td5_vectorui.h"
#include "td5_page_map.h"          /* HUD_WHITE_TEX_PAGE */
#include "td5_roam_mode.h"
#include "td5_roam_route.h"
#include "td5_roam_route_ui.h"
#include "td5_roam_barrier.h"
#include "td5_roam_race.h"
#include "td5_roam_world.h"         /* [HF] world origin */
#include "td5_roam_physics.h"       /* [HF] td5_roam_ground */
#include "td5_roam_ai.h"           /* [F7] the opponents: grid, driver, positions */
#include "td5_roam_lap.h"          /* [F9a] circuits: total distance + lap count */
#include "td5_roam_handoff.h"      /* [F11a] the geo selector / Quick Race route, planted once the graph is up */
#include "td5_input.h"              /* [roam RA] TD5_INPUT_JS_AXIS_CENTER: a pad word's packed pedal axis */
#include "td5_roam_stream.h"        /* [roam RA] the split-screen census: tiles round each human */
#include "td5_roam_render.h"        /* [roam RA] ... and each pane's draws */
#include "td5_replay.h"             /* [round F FB] a View Replay saves no best time */
#include "td5_roam_tile.h"          /* [round F FB] td5_roam_mkdirs (routes/tt) */
#include "td5_ai.h"                 /* [round F FB] g_wanted_damage_state (city cop chase) */
#include "../../../re/include/td5_actor_struct.h"

#define LOG_TAG "roam"

#define RR_M            430.0       /* place units per metre */
#define RR_PI           3.14159265358979323846
#define RR_CD_PER_DIGIT 30          /* 3-2-1: one second per digit */
#define RR_WIN_BACK_M   40.0        /* progress search window behind / ahead of the last answer */
#define RR_WIN_AHEAD_M  150.0
#define RR_LOST_M       60.0        /* farther than this from the polyline: progress keeps its value */
#define RR_OFF_ROUTE_M  18.0        /* OFF ROUTE warning past this lateral distance */
#define RR_CP_RADIUS_M  25.0        /* a checkpoint counts only this close to the polyline */
#define RR_FINISH_EPS_M 2.0
#define RR_RUNOUT_TICKS 120         /* [HF] after the line the car rolls on this long before it brakes */

/* DIK scan codes */
#define K_ESC    0x01
#define K_BACK   0x0E
#define K_ENTER  0x1C
#define K_A      0x1E
#define K_R      0x13
#define K_M      0x32
#define K_F5     0x3F
#define K_UP     0xC8
#define K_DOWN   0xD0
#define K_LEFT   0xCB
#define K_RIGHT  0xCD

/* [roam RA] One per local human (racer slot h = human h). A single-player race has one; a split-screen race
 * one per pane's human. Each runs its own progress, checkpoints / laps, finish and result; the race state goes
 * FINISHED (results) once EVERY human is through. */
typedef struct {
    double   along, lateral_m, max_along;
    int      seg;
    int      cp_next;
    long     wrong_t, off_t;
    int      laps_done;
    TD5_LapTrack lt;
    int      finished;             /* crossed the line (its run-out follows) */
    long     fin_t;                /* [HF] ticks since this human crossed the line */
    TD5_RoamRaceResult res;
    uint32_t split_ms;
    char     split_txt[96];
    uint32_t split_col;
} RrHuman;

static struct {
    int      state;
    TD5_RoamRaceSetup setup;
    /* the race's own copy of the route */
    double  *px, *pz, *dist;
    int      npt;
    double   length_m;
    char     name[TD5_ROUTE_NAME_MAX];
    uint32_t hash;
    double   cp_along[TD5_RRACE_MAX_CP];
    int      ncp;
    long     ticks;
    int      start_yaw;
    int32_t  start_px, start_pz;
    /* best run of this route (routes/<name>.best) */
    long     best_ticks;
    long     best_split[TD5_RRACE_MAX_CP];
    int      best_ncp;
    /* [roam RA] the humans of this race (slots 0..nh-1) */
    int      nh;
    RrHuman  hm[TD5_ROAM_MAX_HUMANS];
    /* requests the game takes */
    int      req_pause_close, req_countdown;
    int      cd_armed, rearm;
    /* [F7] the field's clock (runs on past the humans' finish while opponents race) */
    long     clock;
    int      bar_hold;             /* every human finished, barriers stay up for the opponents */
    /* [F9a] a circuit: the loop, laps to run, the race distance */
    int      circuit, laps;
    TD5_RoamLoop loop;
    double   finish_total;          /* the race distance: a sprint = the route length, a circuit = laps x lap */
    long     best_lap;              /* fastest lap saved for this route (circuit), 0 = none */
    long     best_file_laps;        /* laps the saved total best was run over */
    /* messages */
    uint32_t go_ms;
    /* [HE] a pause-menu RESTART re-inits the roam session: the race is run again from the grid */
    int      restart;              /* 1 = start the race again once the new session is up */
    long     restart_frames;
    TD5_RoamRaceSetup restart_setup;
    /* keys (own edge detection, once per frame) */
    uint8_t  cur[256], prev[256];
    /* [round F FB item 3] COP CHASE */
    int      cc, cc_mp, cc_go;
    uint8_t  cc_state[TD5_ROAM_FIELD_MAX];   /* TD5_CC_* per racer slot */
    int      cc_far[TD5_ROAM_FIELD_MAX];     /* ticks a free suspect has been far from every cop */
    long     cc_head, cc_max;                   /* cops' head-start ticks, the time cap (ticks) */
    double   cc_esc_m;                          /* distance escape (m), 0 = the FINISH only */
    /* [round F FB item 2] TIME TRIAL */
    int      tt;
    uint32_t tt_id;
    int      tt_points;             /* [round G GE item 4] the id is START + FINISH (routes/tt2), 0 = the driven streets (routes/tt) */
    int64_t  tt_node[2];            /* [round G GE item 4] START / FINISH junction node keys */
    double   tt_snap_m[2];          /* ... metres from the pin's road point to that node */
    uint32_t tt_verdict_ms;
} R;

#ifndef TD5RE_RELEASE
static int s_dev_cc[2] = { -1, -1 };   /* [round F FB] DEV: head start (s), escape distance (m) for the cc rows */
void td5_roam_race_dev_cc_params(int head_s, int esc_m) { s_dev_cc[0] = head_s; s_dev_cc[1] = esc_m; }
#endif

/* [round F FB item 2] the last time trial's outcome: survives the session (results screen) */
static TD5_RoamTTInfo s_tt;
#ifndef TD5RE_RELEASE
static int s_dev_tt_reset;
void td5_roam_race_dev_tt_reset(int on) { s_dev_tt_reset = on ? 1 : 0; }
#endif

static int ke(int sc) { return R.cur[sc] && !R.prev[sc]; }

#ifndef TD5RE_RELEASE
static int s_dev_hold_finish;    /* [HE] DEV: no checkpoints / finish (the roam-walls test puts the car anywhere on the route) */
void td5_roam_race_dev_hold_finish(int on) { s_dev_hold_finish = on ? 1 : 0; }
static int s_dev_hold_end;       /* [round VE] DEV: the sprint tests judge the finished race before the normal end runs */
void td5_roam_race_dev_hold_end(int on) { s_dev_hold_end = on ? 1 : 0; }
#endif

/* ============================================================ small helpers === */

static void rr_free_route(void)
{
    free(R.px); free(R.pz); free(R.dist);
    R.px = R.pz = R.dist = NULL;
    R.npt = 0;
    td5_roam_loop_free(&R.loop);
}

static int rr_car_place(int slot, double *px, double *pz)
{
    TD5_Actor *a = td5_game_get_actor(slot);
    int32_t ox, oz;
    if (!a) return 0;
    td5_roam_world_origin(&ox, &oz);
    *px = (double)a->world_pos.x / 256.0 + (double)ox;
    *pz = (double)a->world_pos.z / 256.0 + (double)oz;
    return 1;
}

static void rr_fmt_time(char *out, size_t cap, long ticks)
{
    const long cs = (ticks * 100 + TD5_RRACE_TICK_HZ / 2) / TD5_RRACE_TICK_HZ;
    snprintf(out, cap, "%02ld:%02ld.%02ld", cs / 6000, (cs / 100) % 60, cs % 100);
}

/* [roam RA] the human of racer slot `slot`, NULL for an opponent / no race */
static RrHuman *rr_human(int slot) { return (slot >= 0 && slot < R.nh) ? &R.hm[slot] : NULL; }

/* [roam RA] every human through the line */
static int rr_all_finished(void)
{
    int h;
    for (h = 0; h < R.nh; h++) if (!R.hm[h].finished) return 0;
    return R.nh > 0;
}

/* ============================================================ best times ====== */

static int rr_best_path(char *out, size_t cap, const char *name)
{
    char rel[96];
    if (R.tt) {   /* [round F FB] a time trial keeps its best by the streets driven, not by the route's name */
        snprintf(rel, sizeof rel, "%s/%08X.best", R.tt_points ? "routes/tt2" : "routes/tt", (unsigned)R.tt_id);
        return td5_geo_source_path(out, cap, td5_roam_route_place(), rel) != NULL;
    }
    if (!name || !name[0]) return 0;
    /* [round F FB item 5] one best per route AND weather: a wet lap at 85% grip is not compared with a dry one */
    snprintf(rel, sizeof rel, td5_weather_roads_wet() ? "routes/%s.rain.best" : "routes/%s.best", name);
    return td5_geo_source_path(out, cap, td5_roam_route_place(), rel) != NULL;
}

/* [round F FB] routes/tt/<id>.ghost; makes routes/tt when `mk` */
static int rr_tt_path(char *out, size_t cap, const char *ext, int mk)
{
    char rel[96];
    snprintf(rel, sizeof rel, "%s/%08X.%s", R.tt_points ? "routes/tt2" : "routes/tt", (unsigned)R.tt_id, ext);
    if (!td5_geo_source_path(out, cap, td5_roam_route_place(), rel)) return 0;
    if (mk) {
        char dir[512], *sl;
        snprintf(dir, sizeof dir, "%s", out);
        sl = strrchr(dir, '/');
        if (!sl || strrchr(dir, '\\') > sl) sl = strrchr(dir, '\\');
        if (sl) { *sl = '\0'; td5_roam_mkdirs(dir); }
    }
    return 1;
}

/* [round G GE item 4] Mariano 2026-12-06: a time trial's best is keyed by its START and FINISH points, so any route between
 * the same two points counts for the same record. "Same point" = the same street-graph JUNCTION node (3+ arms) nearest
 * the pin's road point (any node when no junction lies within 150 m): a record is shared within about half a block.
 * Direction is kept (A to B is not B to A). A circuit starts and finishes at one point, so its key also takes the driven
 * streets (the loop is the track; TD5RE_ROAM_TT_CIRCUIT_STREETS=0 drops them). Traffic on / off and wet roads each keep
 * their own record. TD5RE_ROAM_TT_KEY=0 = round F FB's key (the driven streets, routes/tt). Old routes/tt records cannot
 * be moved (they hold no start or finish) and are left on disk unread. */
static int64_t rr_tt_node_key(const TD5_RouteWp *w, double *dist_m)
{
    const int n = td5_roam_route_graph_nnode();
    const double px = w->snapped ? w->sx : (double)w->px, pz = w->snapped ? w->sz : (double)w->pz;
    double bj = 1e300, ba = 1e300;
    int64_t kj = 0, ka = 0;
    int i;
    for (i = 0; i < n; i++) {
        TD5_RouteGNode nd;
        double d2;
        if (!td5_roam_route_graph_node_view(i, &nd)) continue;
        d2 = (nd.x - px) * (nd.x - px) + (nd.z - pz) * (nd.z - pz);
        if (nd.ninc >= 3 && d2 < bj) { bj = d2; kj = nd.key; }
        if (d2 < ba) { ba = d2; ka = nd.key; }
    }
    if (kj && bj <= (150.0 * 430.0) * (150.0 * 430.0)) { *dist_m = sqrt(bj) / 430.0; return kj; }
    *dist_m = ba < 1e299 ? sqrt(ba) / 430.0 : -1.0;
    return ka;
}

static uint32_t rr_fnv64(uint32_t h, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) { h ^= (uint32_t)(v & 0xFF); h *= 16777619u; v >>= 8; }
    return h;
}

static uint32_t rr_tt_make_id(uint32_t edge_hash, int circuit, int laps)
{
    uint32_t h = 2166136261u;
    int i;
    R.tt_points = td5_env_int("TD5RE_ROAM_TT_KEY", 1, 0, 1);
    if (R.tt_points) {
        const int nwp = td5_roam_route_wp_count();
        const TD5_RouteWp *w0 = td5_roam_route_wp(0), *wl = td5_roam_route_wp(nwp - 1);
        const int streets = circuit && td5_env_int("TD5RE_ROAM_TT_CIRCUIT_STREETS", 1, 0, 1);
        R.tt_node[0] = w0 ? rr_tt_node_key(w0, &R.tt_snap_m[0]) : 0;
        R.tt_node[1] = wl ? rr_tt_node_key(wl, &R.tt_snap_m[1]) : 0;
        h = rr_fnv64(h, 0x3254u);                 /* key version 2 */
        h = rr_fnv64(h, (uint64_t)R.tt_node[0]);
        h = rr_fnv64(h, (uint64_t)R.tt_node[1]);
        h = rr_fnv64(h, (uint64_t)(circuit ? 2 : 1));
        h = rr_fnv64(h, (uint64_t)(circuit ? laps : 1));
        if (streets) h = rr_fnv64(h, (uint64_t)edge_hash);
        h = rr_fnv64(h, (uint64_t)(R.setup.traffic > 0 ? 1 : 0));
        if (td5_weather_roads_wet()) h = rr_fnv64(h, 0x52u);
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: TIME TRIAL key: START node %lld (%.1f m from the pin), FINISH node %lld (%.1f m), %s%s, "
                  "traffic %s, %s -> %08X (TD5RE_ROAM_TT_KEY / TD5RE_ROAM_TT_CIRCUIT_STREETS)",
                  (long long)R.tt_node[0], R.tt_snap_m[0], (long long)R.tt_node[1], R.tt_snap_m[1],
                  circuit ? "circuit" : "sprint", streets ? " + its streets" : "", R.setup.traffic > 0 ? "ON" : "OFF",
                  td5_weather_roads_wet() ? "wet" : "dry", (unsigned)h);
        {   /* once a session: the round F FB records this key no longer reads */
            static char s_told[96];
            const char *pl = td5_roam_route_place();
            if (pl && strcmp(s_told, pl) != 0) {
                const int old = td5_roam_route_count_files("routes/tt", "*.best");
                snprintf(s_told, sizeof s_told, "%s", pl);
                if (old > 0)
                    TD5_LOG_I(LOG_TAG, "ROAM_RACE: %d old time trial record(s) in %s/routes/tt are keyed by the streets driven "
                              "and are no longer read (left on disk)", old, pl);
            }
        }
        return h;
    }
    for (i = 0; i < 4; i++) { h ^= (edge_hash >> (8 * i)) & 0xFF; h *= 16777619u; }
    h ^= (uint32_t)(circuit ? 2 : 1); h *= 16777619u;
    h ^= (uint32_t)(circuit ? laps : 1); h *= 16777619u;
    if (td5_weather_roads_wet()) { h ^= 0x52u; h *= 16777619u; }   /* [round F FB item 5] a wet best is its own */
    return h;
}

static void rr_best_load(void)
{
    char path[512], line[512];
    FILE *f;
    int file_circuit = 0, have_hash = 0;
    uint32_t file_hash = 0;
    R.best_ticks = 0; R.best_ncp = 0; R.best_lap = 0; R.best_file_laps = 0;
    if (!rr_best_path(path, sizeof path, R.name) || !(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "best_ticks=", 11)) R.best_ticks = atol(line + 11);
        else if (!strncmp(line, "hash=", 5)) { file_hash = (uint32_t)strtoul(line + 5, NULL, 16); have_hash = 1; }
        else if (!strncmp(line, "circuit=", 8)) file_circuit = atoi(line + 8) != 0;
        else if (!strncmp(line, "laps=", 5)) R.best_file_laps = atol(line + 5);
        else if (!strncmp(line, "best_lap=", 9)) R.best_lap = atol(line + 9);
        else if (!strncmp(line, "splits=", 7)) {
            const char *p = line + 7;
            R.best_ncp = 0;
            while (*p && R.best_ncp < TD5_RRACE_MAX_CP) {
                char *e;
                const long v = strtol(p, &e, 10);
                if (e == p) break;
                R.best_split[R.best_ncp++] = v;
                p = (*e == ',') ? e + 1 : e;
            }
        }
    }
    fclose(f);
    /* [round G GE item 4] a time-trial record set over other streets between the same two points: the total compares,
     * the checkpoint splits do not (other checkpoints) */
    if (R.tt && have_hash && file_hash != R.hash) R.best_ncp = 0;
    /* [F9a] a circuit's total only compares with a total over the same laps, a sprint ignores circuit files */
    if (td5_roam_route_type() == TD5_ROUTE_CIRCUIT) {
        if (!file_circuit) { R.best_lap = 0; R.best_ticks = 0; }
        else if (R.best_file_laps != td5_roam_route_laps()) R.best_ticks = 0;
        R.best_ncp = 0;
    } else {
        if (file_circuit) { R.best_ticks = 0; R.best_ncp = 0; }
        R.best_lap = 0;
    }
}

/* total_best: this run's total is the new best; a circuit may also save a new best lap */
static void rr_best_save(const TD5_RoamRaceResult *res, int total_best)
{
    char path[512];
    FILE *f;
    int i;
    if (R.tt) { char gp[512]; rr_tt_path(gp, sizeof gp, "best", 1); }   /* [round F FB] makes routes/tt */
    if (!rr_best_path(path, sizeof path, R.name) || !(f = fopen(path, "w"))) {
        TD5_LOG_W(LOG_TAG, "ROAM_RACE: cannot write the best time of '%s'", R.name);
        return;
    }
    if (R.tt && R.tt_points)   /* [round G GE item 4] what the record is keyed by (read by people, not by the game) */
        fprintf(f, "key=start_finish\nstart_node=%lld\nfinish_node=%lld\ntraffic=%d\n", (long long)R.tt_node[0],
                (long long)R.tt_node[1], R.setup.traffic > 0 ? 1 : 0);
    if (R.circuit) {
        const long keep = total_best ? res->ticks : R.best_ticks;
        const long bl = (R.best_lap > 0 && (res->best_lap_ticks <= 0 || R.best_lap < res->best_lap_ticks)) ? R.best_lap : res->best_lap_ticks;
        fprintf(f, "best_ticks=%ld\nhash=%08X\nlength_m=%.1f\ncircuit=1\nlaps=%d\nbest_lap=%ld\nsplits=\n", keep, (unsigned)R.hash,
                R.length_m, R.laps, bl);
        fclose(f);
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: circuit best for '%s' saved (total %ld ticks over %d laps, best lap %ld ticks) -> %s", R.name,
                  keep, R.laps, bl, path);
        return;
    }
    fprintf(f, "best_ticks=%ld\nhash=%08X\nlength_m=%.1f\nsplits=", res->ticks, (unsigned)R.hash, R.length_m);
    for (i = 0; i < res->ncp; i++) fprintf(f, "%s%ld", i ? "," : "", res->split_ticks[i]);
    fprintf(f, "\n");
    fclose(f);
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: new best for '%s' saved (%ld ticks) -> %s", R.name, res->ticks, path);
}

/* ============================================================ state =========== */

int td5_roam_race_state(void) { return R.state; }
int td5_roam_race_running(void) { return R.state == TD5_RRACE_COUNTDOWN || R.state == TD5_RRACE_RACING; }
int td5_roam_race_barriers_live(void)
{
    return td5_roam_active() && (td5_roam_race_running() || (R.state == TD5_RRACE_FINISHED && R.bar_hold));
}
const TD5_RoamRaceResult *td5_roam_race_result(void) { return &R.hm[0].res; }
const TD5_RoamRaceResult *td5_roam_race_result_slot(int slot)
{
    return (slot >= 0 && slot < TD5_ROAM_MAX_HUMANS) ? &R.hm[slot].res : NULL;
}
int td5_roam_race_humans(void) { return R.state >= TD5_RRACE_COUNTDOWN ? R.nh : 0; }

void td5_roam_race_progress_slot(int slot, double *along_m, double *length_m, double *lateral_m)
{
    const RrHuman *hm = rr_human(slot);
    const int on = R.state >= TD5_RRACE_COUNTDOWN && hm;
    if (along_m) *along_m = on ? hm->along : 0.0;
    if (length_m) *length_m = on ? R.finish_total : 0.0;
    if (lateral_m) *lateral_m = on ? hm->lateral_m : 0.0;
}

void td5_roam_race_progress(double *along_m, double *length_m, double *lateral_m)
{
    td5_roam_race_progress_slot(0, along_m, length_m, lateral_m);
}

int td5_roam_race_circuit(void) { return R.state >= TD5_RRACE_COUNTDOWN && R.circuit; }
int td5_roam_race_laps(void) { return td5_roam_race_circuit() ? R.laps : 0; }

static int rr_lap_now(const RrHuman *hm)
{
    int l;
    if (!td5_roam_race_circuit() || !hm) return 0;
    if (R.state == TD5_RRACE_COUNTDOWN) return 1;
    l = hm->laps_done + 1;
    return l > R.laps ? R.laps : l;
}

int td5_roam_race_lap_now(void) { return rr_lap_now(&R.hm[0]); }

static void rr_to_off(const char *why)
{
    if (R.state != TD5_RRACE_OFF)
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: -> OFF (%s)", why);
    R.state = TD5_RRACE_OFF;
    R.req_pause_close = 0; R.req_countdown = 0; R.cd_armed = 0; R.rearm = 0;
    R.bar_hold = 0;
    td5_roam_race_wall_end();
    td5_roam_barriers_set_visible(0);
    td5_roam_barriers_clear();
    td5_roam_ai_race_end();          /* [F7] the opponents are parked again */
}

void td5_roam_race_reset(void)
{
    /* [HE] td5_roam_session_start runs this on a pause-menu RESTART too (the session stays active, the route
     * survives): a race that was on is started again from the grid once the new session is up, so its barriers
     * come back and the 3-2-1 runs. td5_roam_end clears active first, so leaving roam never restarts anything. */
    int was_live = R.state >= TD5_RRACE_COUNTDOWN;
    int h;
#ifndef TD5RE_RELEASE
    if (!td5_env_int("TD5RE_ROAM_RACE_RESTART", 1, 0, 1)) was_live = 0;   /* DEV A/B: 0 = a restart drops the race (F6-B) */
#endif
    if (was_live && td5_roam_active()) {
        R.restart = 1;
        R.restart_frames = 0;
        R.restart_setup = R.setup;
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: restart: the race runs again once the session is up (opponents=%d traffic=%d cops=%d)",
                  R.setup.opponents, R.setup.traffic, R.setup.cops);
    } else if (!td5_roam_active()) {
        R.restart = 0;
    }
    rr_to_off("session");
    rr_free_route();
    for (h = 0; h < TD5_ROAM_MAX_HUMANS; h++) memset(&R.hm[h].res, 0, sizeof R.hm[h].res);
    R.setup.laps = 1;
    R.setup.opponents = -1;          /* [F7] the default, once the session knows what it loaded */
}

/* [F7] the field (humans + opponents) into each human's result, rank order */
static void rr_field_snapshot(void)
{
    TD5_RoamStanding st[TD5_ROAM_FIELD_MAX];
    const int n = td5_roam_ai_standings(st, TD5_ROAM_FIELD_MAX);
    int i, h;
    if (n <= 0) return;
    for (h = 0; h < R.nh; h++) {
        TD5_RoamRaceResult *res = &R.hm[h].res;
        res->nfield = n;
        res->player_rank = td5_roam_ai_human_rank(h);
        for (i = 0; i < n; i++) {
            res->field_slot[i] = st[i].slot;
            res->field_ticks[i] = st[i].finished ? st[i].finish_ticks : 0;
            res->field_along_m[i] = st[i].along_m;
            res->field_laps[i] = st[i].laps_done;
        }
    }
}

void td5_roam_race_abandon(void)
{
    int h;
    if (R.state == TD5_RRACE_OFF) return;
    if (td5_roam_race_running()) {
        for (h = 0; h < R.nh; h++) {
            if (R.hm[h].finished) continue;   /* [roam RA] a human already through keeps the run */
            R.hm[h].res.finished = 0;
            R.hm[h].res.ticks = R.ticks;
        }
    }
    if (R.cc) { td5_game_roam_cop_chase(0, 0); R.cc = 0; }   /* [round F FB] free roam again */
    rr_to_off("abandoned");
}

/* ============================================================ the normal end [round VE] ===== */

int td5_roam_race_end_ready(void)
{
    if (!td5_roam_active() || R.state != TD5_RRACE_FINISHED) return 0;
#ifndef TD5RE_RELEASE
    if (s_dev_hold_end) return 0;
#endif
    return 1;
}

void td5_roam_race_setup_get(TD5_RoamRaceSetup *out) { if (out) *out = R.setup; }

/* One human's entry: its time, and a circuit's per-lap durations. */
static void rr_final_human(TD5_RoamFinalEntry *e, int h)
{
    const TD5_RoamRaceResult *res = &R.hm[h].res;
    int k;
    e->finished = R.hm[h].finished;
    e->ticks = res->ticks > 0 ? res->ticks : R.ticks;
    e->nlap = 0;
    for (k = 0; R.circuit && k < res->laps_done && k < TD5_RRACE_MAX_LAPS; k++)
        e->lap[e->nlap++] = res->lap_ticks[k] - (k > 0 ? res->lap_ticks[k - 1] : 0);
}

/* The field in finishing order. An opponent still on the road gets the time its pace so far gives for the
 * whole race (never ahead of the entry above it), the way a normal race estimates its unfinished AI. */
int td5_roam_race_final_field(TD5_RoamFinalEntry *out, int max)
{
    TD5_RoamStanding st[TD5_ROAM_FIELD_MAX];
    int n = td5_roam_ai_standings(st, TD5_ROAM_FIELD_MAX), i, k = 0;
    long prev = 0;
    if (!out || max <= 0 || R.state < TD5_RRACE_RACING) return 0;
    if (n <= 0) {
        /* no AI field (a solo race): the humans by time, unfinished last */
        int used[TD5_ROAM_MAX_HUMANS] = { 0 };
        for (k = 0; k < R.nh && k < max; k++) {
            int best = -1, h;
            for (h = 0; h < R.nh; h++) {
                if (used[h]) continue;
                if (best < 0 || (R.hm[h].finished && !R.hm[best].finished) ||
                    (R.hm[h].finished == R.hm[best].finished && R.hm[h].res.ticks < R.hm[best].res.ticks)) best = h;
            }
            used[best] = 1;
            memset(&out[k], 0, sizeof out[k]);
            out[k].slot = best;
            rr_final_human(&out[k], best);
        }
        return k;
    }
    for (i = 0; i < n && k < max; i++) {
        TD5_RoamFinalEntry *e = &out[k++];
        memset(e, 0, sizeof *e);
        e->slot = st[i].slot;
        if (st[i].slot < R.nh) {
            rr_final_human(e, st[i].slot);
        } else if (st[i].finished && st[i].finish_ticks > 0) {
            e->finished = 1;
            e->ticks = st[i].finish_ticks;
        } else {
            const double done = st[i].along_m;
            const long clock = R.clock > 0 ? R.clock : R.ticks;
            e->finished = 0;
            e->ticks = (done > 1.0 && R.finish_total > done) ? (long)((double)clock * R.finish_total / done + 0.5)
                                                              : clock + 30L * 60L;
        }
        if (e->ticks <= prev) e->ticks = prev + 1;   /* finishing order is the standings' order */
        prev = e->ticks;
    }
    return k;
}

long td5_roam_race_fin_ticks(void) { return R.state == TD5_RRACE_FINISHED ? R.hm[0].fin_t : 0; }   /* [HF] dev */

int td5_roam_race_player_finished(void) { return td5_roam_active() && R.state == TD5_RRACE_FINISHED; }

int td5_roam_race_human_finished(int slot)
{
    const RrHuman *hm = rr_human(slot);
    return td5_roam_active() && hm && R.state >= TD5_RRACE_RACING && hm->finished;
}

int td5_roam_race_human_wrong_way(int slot)
{
    const RrHuman *hm = rr_human(slot);
    return td5_roam_active() && hm && R.state == TD5_RRACE_RACING && !hm->finished && hm->wrong_t > 15;
}

int td5_roam_race_wrong_way(void) { return td5_roam_race_human_wrong_way(0); }

int td5_roam_race_hide_route_hint(void) { return R.state >= TD5_RRACE_COUNTDOWN; }

/* ============================================================ entry =========== */

static int rr_route_ready(void)
{
    const TD5_RouteResult *r = td5_roam_route_result();
    const int n = td5_roam_route_wp_count();
    const TD5_RouteWp *w0 = td5_roam_route_wp(0), *wl = td5_roam_route_wp(n - 1);
    return td5_roam_active() && n >= 2 && r->ok && r->npt >= 2 && r->dist_m && w0 && wl &&
           w0->kind == TD5_ROUTE_WP_START && wl->kind == TD5_ROUTE_WP_FINISH &&
           (td5_roam_route_type() == TD5_ROUTE_SPRINT || r->closed);   /* [F9a] a circuit needs its closing leg */
}

/* [round G GE item 3] 1 = a time trial's TRAFFIC is the player's choice (TD5RE_ROAM_TT_TRAFFIC, default 1) */
int td5_roam_race_tt_traffic_choice(void)
{
    static int s_v = -1;
    if (s_v < 0) {
        s_v = td5_env_int("TD5RE_ROAM_TT_TRAFFIC", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "time trial traffic: %s (TD5RE_ROAM_TT_TRAFFIC)", s_v ? "PLAYER'S CHOICE" : "always OFF");
    }
    return s_v;
}

/* [round G GE item 2] 1 = a time trial starts from the menu only (TD5RE_ROAM_TT_MENU_ONLY, default 1) */
int td5_roam_race_tt_menu_only(void)
{
    static int s_v = -1;
    if (s_v < 0) {
        s_v = td5_env_int("TD5RE_ROAM_TT_MENU_ONLY", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "time trial start: %s (TD5RE_ROAM_TT_MENU_ONLY)", s_v ? "MENU ONLY" : "menu + R while roaming");
    }
    return s_v;
}

/* [round G GE item 2] the start R would make now is a time trial that only the menu may start */
int td5_roam_race_prefs_tt_refused(void)
{
    TD5_RoamRacePrefs p;
    td5_roam_prefs_get(&p);
    return p.time_trial && td5_roam_race_tt_menu_only();
}

/* [roam HA] R in the route map / pause menu: race the planned route NOW. There is no in-race setup
 * panel any more: opponents / traffic / cops are the frontend's race settings (td5_roam_prefs_get, the
 * geo generator's RACE IN THE CITY panel), type and laps are the planner's route (T on the map). */
int td5_roam_race_start_prefs(void)
{
    TD5_RoamRacePrefs p;
    TD5_RoamRaceSetup s;
    if (!rr_route_ready()) {
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: start refused (need a planned sprint: START, FINISH, every leg planned)");
        return 0;
    }
    if (R.state != TD5_RRACE_OFF) return 0;
    td5_roam_prefs_get(&p);
    if (p.time_trial && td5_roam_race_tt_menu_only()) {
        /* [round G GE item 2] Mariano 2026-12-06: a TIME TRIAL starts from the menu only (RACE TYPE on the SPRINT /
         * CIRCUIT screen); a sprint, circuit or cop chase still starts from here */
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: start refused: a TIME TRIAL starts from the menu only (TD5RE_ROAM_TT_MENU_ONLY)");
        return -1;
    }
    memset(&s, 0, sizeof s);
    s.laps = td5_roam_route_type() == TD5_ROUTE_CIRCUIT ? td5_roam_route_laps() : 1;
    s.opponents = p.opponents > td5_roam_ai_available() ? td5_roam_ai_available() : p.opponents;
    s.traffic = p.traffic;
    s.cops = p.cops;
    s.time_trial = p.time_trial;   /* [round F FB item 2] */
    s.cop_chase = p.cop_chase;     /* [round F FB item 3] */
    return td5_roam_race_start(&s);
}

/* Copy the planned route, project the checkpoints. */
static int rr_take_route(void)
{
    const TD5_RouteResult *r = td5_roam_route_result();
    const int nwp = td5_roam_route_wp_count();
    int i, k, h, seg = 0;
    rr_free_route();
    R.px = (double *)malloc((size_t)r->npt * sizeof(double));
    R.pz = (double *)malloc((size_t)r->npt * sizeof(double));
    R.dist = (double *)malloc((size_t)r->npt * sizeof(double));
    if (!R.px || !R.pz || !R.dist) { rr_free_route(); return 0; }
    memcpy(R.px, r->px, (size_t)r->npt * sizeof(double));
    memcpy(R.pz, r->pz, (size_t)r->npt * sizeof(double));
    memcpy(R.dist, r->dist_m, (size_t)r->npt * sizeof(double));
    R.npt = r->npt;
    R.length_m = r->length_m;
    R.hash = r->hash;
    snprintf(R.name, sizeof R.name, "%s", td5_roam_route_current_name());
    /* [F9a] a circuit: the polyline is ONE closed lap, progress is the total distance of td5_roam_lap.h */
    R.circuit = td5_roam_route_type() == TD5_ROUTE_CIRCUIT;
    R.laps = R.circuit ? td5_roam_route_laps() : 1;
    for (h = 0; h < TD5_ROAM_MAX_HUMANS; h++) {
        R.hm[h].laps_done = 0;
        td5_roam_lap_reset(&R.hm[h].lt);
    }
    if (R.circuit) {
        if (!r->closed || !td5_roam_loop_init(&R.loop, R.px, R.pz, R.dist, R.npt, RR_M)) { rr_free_route(); return 0; }
        R.length_m = R.loop.L;
    }
    R.finish_total = R.length_m * (double)R.laps;
    /* checkpoints: every via point in order (nearest polyline point at or after the previous one),
     * then the finish at the end of the polyline (a circuit has none: its laps are the splits) */
    R.ncp = 0;
    for (k = 1; !R.circuit && k < nwp - 1 && R.ncp < TD5_RRACE_MAX_CP - 1; k++) {
        const TD5_RouteWp *w = td5_roam_route_wp(k);
        const double wx = w->snapped ? w->sx : (double)w->px, wz = w->snapped ? w->sz : (double)w->pz;
        double best = 1e300, ba = R.dist[seg];
        int bs = seg;
        for (i = seg; i + 1 < R.npt; i++) {
            const double sx = R.px[i + 1] - R.px[i], sz = R.pz[i + 1] - R.pz[i];
            const double l2 = sx * sx + sz * sz;
            double t = l2 > 0.0 ? ((wx - R.px[i]) * sx + (wz - R.pz[i]) * sz) / l2 : 0.0, qx, qz, d;
            if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
            qx = R.px[i] + sx * t; qz = R.pz[i] + sz * t;
            d = (qx - wx) * (qx - wx) + (qz - wz) * (qz - wz);
            if (d < best - 1e-6) { best = d; bs = i; ba = R.dist[i] + t * (R.dist[i + 1] - R.dist[i]); }
        }
        seg = bs;
        R.cp_along[R.ncp++] = ba;
    }
    if (!R.circuit) R.cp_along[R.ncp++] = R.length_m;
    /* the grid: START point, facing the route 8 m on */
    {
        int j = 1;
        double dx, dz;
        while (j + 1 < R.npt && R.dist[j] < 8.0) j++;
        dx = R.px[j] - R.px[0]; dz = R.pz[j] - R.pz[0];
        R.start_yaw = (int)floor(atan2(dx, dz) * (4096.0 / (2.0 * RR_PI)) + 0.5) & 0xFFF;
        R.start_px = (int32_t)floor(R.px[0] + 0.5);
        R.start_pz = (int32_t)floor(R.pz[0] + 0.5);
    }
    return 1;
}

static void rr_place_on_grid(void)
{
    int h;
    for (h = 0; h < R.nh; h++) {
        TD5_Actor *a = td5_game_get_actor(h);
        int32_t px, pz;
        int yaw;
        if (!a) continue;
        /* [F7] with opponents the player stands on its drawn grid spot (START or behind it); [roam RA] every
         * human on its own spot of the same grid (td5_roam_ai_human_grid), queued behind START without one */
        if (td5_roam_ai_human_grid(h, &px, &pz, &yaw)) td5_roam_place_actor(h, a, px, pz, yaw);
        else if (h == 0) td5_roam_place_actor(0, a, R.start_px, R.start_pz, R.start_yaw);
        else {
            const double yr = (double)R.start_yaw * (2.0 * RR_PI / 4096.0), back = 8.0 * RR_M * (double)h;
            td5_roam_place_actor(h, a, (int32_t)floor((double)R.start_px - sin(yr) * back + 0.5),
                                 (int32_t)floor((double)R.start_pz - cos(yr) * back + 0.5), R.start_yaw);
        }
    }
}

/* ============================================================ [round F FB item 3] COP CHASE === */

/* racer slots in this race: the humans, then the AI cars (contiguous) */
static int rr_cc_field(void)
{
    int n = R.nh + td5_roam_ai_count();
    return n > TD5_ROAM_FIELD_MAX ? TD5_ROAM_FIELD_MAX : n;
}

int td5_roam_race_cop_chase(void) { return R.cc; }

int td5_roam_race_cc_state(int slot)
{
    if (!R.cc || slot < 0 || slot >= rr_cc_field() || !td5_game_cop_chase_is_suspect(slot)) return -1;
    return R.cc_state[slot];
}

int td5_roam_race_cc_free(int slot)
{
    return R.cc && R.state >= TD5_RRACE_COUNTDOWN && td5_roam_race_cc_state(slot) == TD5_CC_FREE;
}

static void rr_cc_start(void)
{
    int s, k = 0, ncop = 0;
    const int n = rr_cc_field();
    const double yr = (double)R.start_yaw * (2.0 * RR_PI / 4096.0);
    td5_game_roam_cop_chase(1, R.cc_mp);
    /* cops behind the grid: the grid's depth (8 m a car) + 15 m, then 6 m a cop, alternating sides */
    for (s = 0; s < n; s++) if (td5_game_cop_chase_is_cop(s)) ncop++;
    for (s = 0; s < n; s++) {
        TD5_Actor *a;
        double back, side;
        if (!td5_game_cop_chase_is_cop(s) || !(a = td5_game_get_actor(s))) continue;
        back = (8.0 * (double)(n - ncop) + 15.0 + 6.0 * (double)(k / 2)) * RR_M;
        side = ((k & 1) ? 2.0 : -2.0) * RR_M * (ncop > 1 ? 1.0 : 0.0);
        {
            /* [round I IB3 item 6] ON the street behind START (the AI driver path, where the grid stands), not on the
             * straight line along START's heading: where the street behind START bends or a route barrier closes it,
             * the line put the AI cop off the road and through the barrier (ROAM_RESCUE at tick 30, ROAM_RACE_WALL
             * 7.9 m past a barrier at tick 57 in f-fb-cc-ai). TD5RE_ROAM_CC_COP_ON_PATH=0 = the old straight line. */
            int32_t cx, cz;
            int cyaw;
            TD5_RoamAiStats gs;
            double back_m;
            td5_roam_ai_stats(&gs);
            /* right behind the grid's last row (7.5 m a row), then 6 m a cop pair: the old 8 m a racer + 15 m reached
             * 63 m back, past the barred junction behind START */
            back_m = 7.5 * (double)(gs.grid_rows > 0 ? gs.grid_rows : (n - ncop + 1) / 2) + 7.5 + 6.0 * (double)(k / 2);
            if (td5_env_int("TD5RE_ROAM_CC_COP_ON_PATH", 1, 0, 1) &&
                td5_roam_ai_path_spot(back_m, side / RR_M, &cx, &cz, &cyaw)) {
                back = back_m * RR_M;
                td5_roam_place_actor(s, a, cx, cz, cyaw);
                TD5_LOG_I(LOG_TAG, "ROAM_RACE: COP CHASE cop slot %d on the street %.0f m behind START at (%d,%d) yaw %d",
                          s, back / RR_M, (int)cx, (int)cz, cyaw);
            } else {
                td5_roam_place_actor(s, a, (int32_t)floor((double)R.start_px - sin(yr) * back + cos(yr) * side + 0.5),
                                     (int32_t)floor((double)R.start_pz - cos(yr) * back - sin(yr) * side + 0.5), R.start_yaw);
            }
        }
        if (td5_roam_ai_set_cop(s, 1)) td5_roam_ai_set_held(s, 1);   /* an AI cop (or a test player): COP MODE, held */
        k++;
    }
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: COP CHASE %s: %d racer(s), %d cop(s) behind the grid, head start %ld ticks, "
              "escape %.0f m (6 s), cap %ld ticks", R.cc_mp ? "(split screen)" : "(single player)", n, ncop, R.cc_head,
              R.cc_esc_m, R.cc_max);
}

static const char *rr_cc_name(int st)
{
    return st == TD5_CC_BUSTED ? "BUSTED" : st == TD5_CC_FINISH ? "ESCAPED (finish)" : st == TD5_CC_LOST ? "ESCAPED (lost the cops)"
         : st == TD5_CC_TIMEOUT ? "ESCAPED (time)" : "FREE";
}

static void rr_cc_set(int s, int st)
{
    R.cc_state[s] = (uint8_t)st;
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: COP CHASE slot %d %s at %ld ticks", s, rr_cc_name(st), R.ticks);
    if (st == TD5_CC_BUSTED) {
        td5_roam_ai_set_held(s, 1);             /* an AI suspect stops where it was caught */
        if (s < R.nh && !R.hm[s].finished) {    /* a human suspect: its run is over (it brakes like at the line) */
            R.hm[s].finished = 1;
            R.hm[s].fin_t = 0;
            R.hm[s].res.ticks = R.ticks;
        }
    }
}

static void rr_cc_tick(void)
{
    int s, c, free_n = 0, suspects = 0;
    const int n = rr_cc_field();
    if (!R.cc_go && R.ticks >= R.cc_head) {   /* the head start is over: the cops go (once) */
        R.cc_go = 1;
        for (s = 0; s < n; s++) if (td5_game_cop_chase_is_cop(s)) td5_roam_ai_set_held(s, 0);
    }
    for (s = 0; s < n; s++) {
        const TD5_Actor *a;
        if (!td5_game_cop_chase_is_suspect(s)) continue;
        suspects++;
        if (R.cc_state[s] != TD5_CC_FREE) continue;
        if (g_wanted_damage_state[s] <= 0) { rr_cc_set(s, TD5_CC_BUSTED); continue; }
        if ((s < R.nh && R.hm[s].finished) || (s >= R.nh && td5_roam_ai_slot_finished(s))) { rr_cc_set(s, TD5_CC_FINISH); continue; }
        a = td5_game_get_actor(s);
        if (R.cc_esc_m > 0.0 && a && R.ticks >= R.cc_head) {
            double best = 1e300;
            for (c = 0; c < n; c++) {
                const TD5_Actor *b;
                if (!td5_game_cop_chase_is_cop(c) || !(b = td5_game_get_actor(c))) continue;
                {
                    const double dx = (double)(a->world_pos.x - b->world_pos.x) / 256.0, dz = (double)(a->world_pos.z - b->world_pos.z) / 256.0;
                    const double d = sqrt(dx * dx + dz * dz) / RR_M;
                    if (d < best) best = d;
                }
            }
            R.cc_far[s] = best > R.cc_esc_m ? R.cc_far[s] + 1 : 0;
            if (R.cc_far[s] >= 6 * TD5_RRACE_TICK_HZ) { rr_cc_set(s, TD5_CC_LOST); continue; }
        }
        free_n++;
    }
    if (free_n > 0 && R.ticks >= R.cc_max)
        for (s = 0; s < n; s++) if (td5_roam_race_cc_free(s) && td5_game_cop_chase_is_suspect(s)) { rr_cc_set(s, TD5_CC_TIMEOUT); free_n--; }
    if (free_n == 0) {
        int h;
        /* no suspect left free (busted / escaped / INFECTed into cops): the chase is over; every human is "through" so
         * the normal city race end runs (results with wanted mode still on: CHASE RESULTS) */
        for (h = 0; h < R.nh; h++) if (!R.hm[h].finished) { R.hm[h].finished = 1; R.hm[h].fin_t = 0; R.hm[h].res.ticks = R.ticks; }
        R.state = TD5_RRACE_FINISHED;
        td5_roam_race_wall_end();
        td5_roam_barriers_set_visible(0);
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: COP CHASE over at %ld ticks (%d suspect(s) at the start of the tick)", R.ticks, suspects);
    }
}

int td5_roam_race_start(const TD5_RoamRaceSetup *s)
{
    int nb = 0, h;
    TD5_RoamBarrierStats bs;
    uint32_t t0, t_bar, t_grid;
    if (!rr_route_ready()) {
        TD5_LOG_W(LOG_TAG, "ROAM_RACE: start refused (no planned sprint)");
        return 0;
    }
    if (s) R.setup = *s;
    R.setup.laps = td5_roam_route_type() == TD5_ROUTE_CIRCUIT ? td5_roam_route_laps() : 1;   /* a sprint is one run A -> B */
    if (R.setup.opponents < 0) R.setup.opponents = td5_roam_ai_default_opponents();
    R.cc = 0;
    if ((R.setup.cop_chase || td5_roam_lobby_cop_chase()) && td5_env_int("TD5RE_ROAM_COPCHASE", 1, 0, 1)) {
        /* [round F FB item 3] COP CHASE: single player = the player is the cop and the opponents the suspects (at
         * least one); split screen = the lobby's roles. The chase's cops are the cops: no ambient police. */
        R.cc = 1;
        R.cc_mp = td5_roam_lobby_cop_chase();
        R.setup.cop_chase = 1;
        R.setup.time_trial = 0;
        R.setup.cops = 0;
        if (!R.cc_mp && R.setup.opponents < 1) R.setup.opponents = 1;
        if (R.setup.opponents > td5_roam_ai_available()) R.setup.opponents = td5_roam_ai_available();
        R.cc_head = (long)td5_env_int("TD5RE_ROAM_COPCHASE_HEADSTART_S", 3, 0, 600) * TD5_RRACE_TICK_HZ;
        R.cc_max = (long)td5_env_int("TD5RE_ROAM_COPCHASE_MAX_S", 300, 10, 3600) * TD5_RRACE_TICK_HZ;
        R.cc_esc_m = (double)td5_env_int("TD5RE_ROAM_COPCHASE_ESCAPE_M", 320, 0, 5000);
#ifndef TD5RE_RELEASE
        if (s_dev_cc[0] >= 0) R.cc_head = (long)s_dev_cc[0] * TD5_RRACE_TICK_HZ;   /* DEV: the cc rows */
        if (s_dev_cc[1] >= 0) R.cc_esc_m = (double)s_dev_cc[1];
#endif
        memset(R.cc_state, 0, sizeof R.cc_state);
        R.cc_go = 0;
        memset(R.cc_far, 0, sizeof R.cc_far);
    } else if (td5_game_is_wanted_mode()) {
        td5_game_roam_cop_chase(0, 0);   /* the last race of this session was a chase */
    }
    R.tt = 0;
    if (R.setup.time_trial) {
        /* [round F FB item 2] TIME TRIAL: solo against the clock; traffic and cops off unless the knob keeps them */
        R.setup.time_trial = 1;
        R.setup.opponents = 0;
        if (td5_roam_humans() > 1) {
            TD5_LOG_W(LOG_TAG, "ROAM_RACE: a time trial is one player: %d humans race it as a sprint/circuit", td5_roam_humans());
            R.setup.time_trial = 0;
        } else {
            /* [round G GE item 3] Mariano 2026-12-06: TRAFFIC is the player's choice (the setup row), records kept
             * apart for traffic on and off; cops stay off. TD5RE_ROAM_TT_TRAFFIC=0 = round F FB (traffic forced off). */
            if (!td5_roam_race_tt_traffic_choice()) R.setup.traffic = 0;
            R.setup.cops = 0;
        }
    }
    t0 = td5_plat_time_ms();
    if (!rr_take_route()) return 0;
    if (R.setup.time_trial) {
        char gp[512];
        R.tt = 1;
        R.tt_id = rr_tt_make_id(R.hash, R.circuit, R.laps);
        R.tt_verdict_ms = 0;
        memset(&s_tt, 0, sizeof s_tt);
        s_tt.active = 1;
        s_tt.id = R.tt_id;
#ifndef TD5RE_RELEASE
        if (s_dev_tt_reset) {   /* DEV (rows): start from no best */
            if (rr_tt_path(gp, sizeof gp, "best", 0)) remove(gp);
            if (rr_tt_path(gp, sizeof gp, "ghost", 0)) remove(gp);
            s_dev_tt_reset = 0;
            TD5_LOG_I(LOG_TAG, "ROAM_RACE: TIME TRIAL %08X: DEV reset, its files deleted", (unsigned)R.tt_id);
        }
#endif
        rr_best_load();
        s_tt.prev_best = R.best_ticks;
        /* [round G GE item 5] the ghost only with a record for this start, finish and traffic setting */
        s_tt.ghost_frames = (R.best_ticks > 0 && rr_tt_path(gp, sizeof gp, "ghost", 0)) ? td5_replay_ghost_load(gp) : 0;
        if (!s_tt.ghost_frames) td5_replay_ghost_clear();
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: TIME TRIAL id %08X (edges %08X, %s, %d lap(s)): best %ld ticks, ghost %d frame(s)",
                  (unsigned)R.tt_id, (unsigned)R.hash, R.circuit ? "circuit" : "sprint", R.laps, R.best_ticks, s_tt.ghost_frames);
    } else {
        s_tt.active = 0;
        td5_replay_ghost_clear();
        rr_best_load();
    }

    /* barriers for this route, visible and solid (racers only) from the grid on */
    nb = td5_roam_barriers_build(td5_roam_route_result());
    td5_roam_barriers_set_visible(1);
    td5_roam_race_wall_begin();
    td5_roam_barriers_stats(&bs);
    t_bar = td5_plat_time_ms();

    R.nh = td5_roam_humans();       /* [roam RA] 1, or the split-screen humans */
    for (h = 0; h < TD5_ROAM_MAX_HUMANS; h++) {
        RrHuman *hm = &R.hm[h];
        TD5_RoamRaceResult *res = &hm->res;
        memset(res, 0, sizeof *res);
        snprintf(res->name, sizeof res->name, "%s", R.name);
        res->hash = R.hash;
        res->length_m = R.length_m;
        res->ncp = R.ncp;
        res->circuit = R.circuit; res->laps = R.laps; res->lap_len_m = R.circuit ? R.length_m : 0.0;
        res->best_lap_prev = R.best_lap;
        res->best_ticks = R.best_ticks;
        res->setup_traffic = R.setup.traffic;
        res->setup_cops = R.setup.cops;
        hm->along = 0.0; hm->max_along = 0.0; hm->lateral_m = 0.0; hm->seg = 0; hm->cp_next = 0;
        hm->wrong_t = 0; hm->off_t = 0;
        hm->finished = 0; hm->fin_t = 0;
        hm->split_ms = 0;
    }

    R.ticks = 0;
    R.go_ms = 0;
    R.clock = 0; R.bar_hold = 0;

    td5_roam_ai_race_end();          /* F5 from the results: the last race's field and spots go */
    td5_roam_ai_set_circuit(R.circuit ? R.laps : 0, R.length_m);   /* [F9a] consumed by the next ai race start */
    rr_place_on_grid();
    /* [F7] the opponents on the grid behind START (a short field when the street is tight); [roam RA] the
     * other humans' spots are drawn on the same grid, opponents or not */
    if (td5_roam_ai_race_start(R.px, R.pz, R.dist, R.npt, R.length_m, R.start_px, R.start_pz, R.start_yaw,
                               R.setup.opponents) > 0 || R.nh > 1)
        rr_place_on_grid();          /* the humans' drawn spots */
    rr_field_snapshot();
    if (R.cc) rr_cc_start();   /* [round F FB item 3] roles, police cars, cops behind the grid, held */
    t_grid = td5_plat_time_ms();
    R.state = TD5_RRACE_COUNTDOWN;
    R.req_countdown = 1; R.cd_armed = 0; R.rearm = 0;
    R.req_pause_close = td5_game_is_pause_menu_active();
    if (td5_roam_route_ui_map_open()) td5_roam_route_ui_close_map();
    if (R.circuit)
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: CIRCUIT %d lap(s) of %.1f m = %.1f m, best lap %ld ticks, best total %ld ticks (%ld laps)",
                  R.laps, R.length_m, R.finish_total, R.best_lap, R.best_ticks, R.best_file_laps);
    if (R.nh > 1)
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: SPLIT SCREEN %d humans (slots 0..%d), test players mask 0x%X", R.nh, R.nh - 1,
                  g_td5.mp_ai_player_mask);
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: START route='%s' hash=%08X length=%.1f m points=%d checkpoints=%d grid place=(%d,%d) "
              "yaw=%d barriers=%d (mouth %d, turn %d, clusters %d, open arms %d, across route %d) traffic=%d cops=%d "
              "opponents=%d/%d best=%ld ticks | barrier build %u ms (stats %.0f ms, %d tiles read), grid %u ms",
              R.name[0] ? R.name : "UNSAVED", (unsigned)R.hash, R.length_m, R.npt, R.ncp, (int)R.start_px,
              (int)R.start_pz, R.start_yaw, nb, bs.barriers_mouth, bs.barriers_turn, bs.clusters_passed, bs.arms_open,
              bs.across_route, R.setup.traffic, R.setup.cops, td5_roam_ai_count(), R.setup.opponents, R.best_ticks,
              (unsigned)(t_bar - t0), bs.build_ms,
              bs.tiles_read, (unsigned)(t_grid - t_bar));
    return 1;
}

int td5_roam_race_take_pause_close(void)
{
    const int r = R.req_pause_close;
    R.req_pause_close = 0;
    return r;
}

int td5_roam_race_take_countdown(void)
{
    if (!R.req_countdown) return 0;
    R.req_countdown = 0;
    R.cd_armed = 1;
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: countdown armed (%d ticks per digit)", RR_CD_PER_DIGIT);
    return RR_CD_PER_DIGIT;
}

/* [roam RA] the pedals of an input word, whatever the device. A pad / wheel word carries the PACKED Y AXIS in
 * bits 9..17 (throttle / brake / recover alias that payload: reference_input_word_packed_axis_aliases_action_bits):
 * the axis is rewritten (full up = throttle, full down = brake, centre = neither). A keyboard word: the bits. */
static uint32_t rr_pedals(uint32_t bits, int throttle, int brake)
{
    if (bits & (uint32_t)TD5_INPUT_ANALOG_Y_FLAG) {
        int ay = TD5_INPUT_JS_AXIS_CENTER - (throttle ? TD5_INPUT_JS_AXIS_CENTER : 0) + (brake ? TD5_INPUT_JS_AXIS_CENTER : 0);
        if (ay < 0) ay = 0;
        if (ay > 0x1FF) ay = 0x1FF;
        return (bits & ~(0x1FFu << 9)) | ((uint32_t)ay << 9);
    }
    bits &= ~(uint32_t)(TD5_INPUT_THROTTLE | TD5_INPUT_RECOVER | TD5_INPUT_BRAKE);
    if (throttle) bits |= (uint32_t)TD5_INPUT_THROTTLE;
    if (brake) bits |= (uint32_t)TD5_INPUT_BRAKE;
    return bits;
}

uint32_t td5_roam_race_filter_bits(int slot, uint32_t bits)
{
    RrHuman *hm = rr_human(slot);
    if (!hm || R.state == TD5_RRACE_OFF || !td5_roam_active()) return bits;
    if (R.cc && td5_game_cop_chase_is_cop(slot) && R.state <= TD5_RRACE_RACING &&
        (R.state < TD5_RRACE_RACING || R.ticks < R.cc_head))
        return rr_pedals(bits, 0, 1);   /* [round F FB] the suspects' head start: the cops wait */
#ifndef TD5RE_RELEASE
    if (slot == 0 && R.state == TD5_RRACE_RACING && R.ticks >= 150 && R.ticks < 330 && td5_env_int("TD5RE_ROAM_HF_WRONG", 0, 0, 1))
        return (uint32_t)TD5_INPUT_THROTTLE;
#endif
    if (hm->finished) {
        /* [HF] the run-out after the line: throttle off, brake while the car still rolls, and let go of the
         * brake once it is (almost) stopped. A held brake at standstill is REVERSE: that was "the car goes
         * backwards after finishing". */
        TD5_Actor *a = td5_game_get_actor(slot);
        int thr = 0, brk = 0;
        if (a) {
            const double vx = a->linear_velocity_x / 256.0, vz = a->linear_velocity_z / 256.0;
            const double sp = sqrt(vx * vx + vz * vz);
            if (hm->fin_t < RR_RUNOUT_TICKS) {
                /* roll on past the line at ~40 km/h first: a car stopped AT the line blocks the opponents still
                 * racing (the roam-sprint-ai verdict caught it: an opponent stuck 13 s behind it) */
                if (sp < 11.0 * RR_M / TD5_RRACE_TICK_HZ) thr = 1;
            } else if (sp > 1.5 * RR_M / TD5_RRACE_TICK_HZ) brk = 1;
        }
        return rr_pedals(bits, thr, brk);
    }
    if ((R.state == TD5_RRACE_COUNTDOWN && !R.cd_armed) || R.rearm)
        return rr_pedals(bits, 0, 1);
    return bits;
}

/* ============================================================ progress ======== */

static void rr_progress(int h, TD5_Actor *a)
{
    RrHuman *hm = &R.hm[h];
    double cx, cz, best = 1e300, ba = hm->along;
    int i, bs = -1, lo = hm->seg, hi = hm->seg;
    if (!rr_car_place(h, &cx, &cz) || R.npt < 2) return;
    if (R.circuit) {
        /* [F9a] the TOTAL distance round the closed loop: continuous across the line, windowed along the route
         * so a figure 8 never jumps, wrong way judged on the loop's own direction */
        td5_roam_lap_update(&R.loop, &hm->lt, cx, cz, RR_LOST_M);
        hm->lateral_m = hm->lt.lat_m;
        if (hm->lateral_m > hm->res.max_lateral_m) hm->res.max_lateral_m = hm->lateral_m;
        if (hm->lt.lost) return;
        hm->seg = hm->lt.seg;
        hm->along = hm->lt.total;
        hm->max_along = hm->lt.max_total;
        {
            double ux, uz;
            const double vx = a->linear_velocity_x / 256.0, vz = a->linear_velocity_z / 256.0;
            const double sp = sqrt(vx * vx + vz * vz);
            td5_roam_loop_dir(&R.loop, hm->lt.seg, &ux, &uz);
            if (sp > 4.0 * RR_M / TD5_RRACE_TICK_HZ && (vx * ux + vz * uz) < -0.5 * sp) hm->wrong_t++;
            else if (hm->wrong_t > 0) hm->wrong_t = hm->wrong_t > 3 ? hm->wrong_t - 3 : 0;
        }
        if (hm->lateral_m > RR_OFF_ROUTE_M) hm->off_t++;
        else hm->off_t = 0;
        return;
    }
    while (lo > 0 && R.dist[lo] > hm->along - RR_WIN_BACK_M) lo--;
    while (hi + 2 < R.npt && R.dist[hi + 1] < hm->along + RR_WIN_AHEAD_M) hi++;
    for (i = lo; i <= hi && i + 1 < R.npt; i++) {
        const double sx = R.px[i + 1] - R.px[i], sz = R.pz[i + 1] - R.pz[i];
        const double l2 = sx * sx + sz * sz;
        double t = l2 > 0.0 ? ((cx - R.px[i]) * sx + (cz - R.pz[i]) * sz) / l2 : 0.0, qx, qz, d;
        /* [F7] behind START (a grid spot) the first segment extends back: negative distance along,
         * the same measure as the opponents', so the grid order is right before GO */
        if (t < 0.0 && i > 0) t = 0.0; else if (t > 1.0) t = 1.0;
        qx = R.px[i] + sx * t; qz = R.pz[i] + sz * t;
        d = (qx - cx) * (qx - cx) + (qz - cz) * (qz - cz);
        if (d < best) { best = d; bs = i; ba = R.dist[i] + t * (R.dist[i + 1] - R.dist[i]); }
    }
    if (bs < 0) return;
    hm->lateral_m = sqrt(best) / RR_M;
    if (hm->lateral_m > hm->res.max_lateral_m) hm->res.max_lateral_m = hm->lateral_m;
    if (hm->lateral_m > RR_LOST_M) return;           /* lost: keep the last answer */
    hm->seg = bs;
    hm->along = ba;
    if (hm->along > hm->max_along) hm->max_along = hm->along;

    /* wrong way: moving against the route's direction at more than ~14 km/h */
    {
        const double sx = R.px[bs + 1] - R.px[bs], sz = R.pz[bs + 1] - R.pz[bs];
        const double l = sqrt(sx * sx + sz * sz);
        const double vx = a->linear_velocity_x / 256.0, vz = a->linear_velocity_z / 256.0;
        const double sp = sqrt(vx * vx + vz * vz);
        if (l > 0.0 && sp > 4.0 * RR_M / TD5_RRACE_TICK_HZ && (vx * sx + vz * sz) / l < -0.5 * sp) hm->wrong_t++;
        else if (hm->wrong_t > 0) hm->wrong_t = hm->wrong_t > 3 ? hm->wrong_t - 3 : 0;
    }
    if (hm->lateral_m > RR_OFF_ROUTE_M) hm->off_t++;
    else hm->off_t = 0;
}

static void rr_finish(int h)
{
    RrHuman *hm = &R.hm[h];
    TD5_RoamRaceResult *res = &hm->res;
    char t[32], b[32];
    hm->finished = 1;
    hm->fin_t = 0;
    res->finished = 1;
    res->ticks = R.ticks;
    res->best_ticks = R.best_ticks;
    res->new_best = (R.name[0] || R.tt) && (R.best_ticks <= 0 || R.ticks < R.best_ticks);   /* [round F FB] a TT needs no name */
    res->laps_done = hm->laps_done;
    res->new_best_lap = R.circuit && (R.name[0] || R.tt) && res->best_lap_ticks > 0 && (R.best_lap <= 0 || res->best_lap_ticks < R.best_lap);
    if ((res->new_best || res->new_best_lap) && !td5_replay_roam_playing() && !R.cc)   /* [round F FB] never from a replay or a chase */
        rr_best_save(res, res->new_best);
    if (R.tt && h == 0 && !td5_replay_roam_playing()) {   /* [round F FB item 2] the time trial's verdict + ghost */
        s_tt.ticks = R.ticks;
        s_tt.delta = s_tt.prev_best > 0 ? R.ticks - s_tt.prev_best : 0;
        s_tt.verdict = s_tt.prev_best <= 0 ? TD5_TT_FIRST : (R.ticks < s_tt.prev_best ? TD5_TT_NEW_BEST : TD5_TT_SLOWER);
        R.tt_verdict_ms = td5_plat_time_ms();
        if (s_tt.verdict != TD5_TT_SLOWER) {
            char gp[512];
            if (rr_tt_path(gp, sizeof gp, "ghost", 1)) s_tt.ghost_saved = td5_replay_ghost_save(gp);
        }
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: TIME TRIAL %08X: %s, %ld ticks (best before %ld, delta %+ld), ghost saved %d frame(s)",
                  (unsigned)R.tt_id, s_tt.verdict == TD5_TT_FIRST ? "FIRST TIME SET" : s_tt.verdict == TD5_TT_NEW_BEST ? "NEW BEST"
                  : "NOT BEATEN", R.ticks, s_tt.prev_best, s_tt.delta, s_tt.ghost_saved);
    }
    if (R.nh > 1) {
        /* [roam RA] the next human through compares with the best this race just set */
        if (res->new_best) R.best_ticks = res->ticks;
        if (res->new_best_lap) R.best_lap = res->best_lap_ticks;
    }
    if (rr_all_finished() && !R.cc) {   /* [round F FB] a cop chase ends on its own rule (rr_cc_tick) */
        R.state = TD5_RRACE_FINISHED;
        if (td5_roam_ai_racing()) {
            R.bar_hold = 1;              /* [F7] opponents still run: their barriers stay */
        } else {
            td5_roam_race_wall_end();
            td5_roam_barriers_set_visible(0);
        }
    }
    rr_fmt_time(t, sizeof t, R.ticks);
    rr_fmt_time(b, sizeof b, res->best_ticks);
    TD5_LOG_I(LOG_TAG, "ROAM_RACE: FINISH%s route='%s' time=%s (%ld ticks) best=%s%s wrong_way_ticks=%ld off_route_ticks=%ld "
              "max_lateral=%.1f m length=%.1f m", R.nh > 1 ? (h == 0 ? " human 1" : h == 1 ? " human 2" : h == 2 ? " human 3" :
              h == 3 ? " human 4" : h == 4 ? " human 5" : " human 6") : "", R.name[0] ? R.name : "UNSAVED", t, R.ticks,
              res->best_ticks > 0 ? b : "-", res->new_best ? " NEW BEST" : "", res->wrong_way_ticks,
              res->off_route_ticks, res->max_lateral_m, R.length_m);
    if (R.nh > 1 && R.state == TD5_RRACE_FINISHED) TD5_LOG_I(LOG_TAG, "ROAM_RACE: every human is through (%ld ticks)", R.ticks);
}

/* [roam RA] the opponents' progress + positions with every human's distance / finish */
static void rr_ai_progress(long clock, int racing)
{
    double along[TD5_ROAM_MAX_HUMANS];
    int fin[TD5_ROAM_MAX_HUMANS];
    long fint[TD5_ROAM_MAX_HUMANS];
    int h;
    for (h = 0; h < R.nh; h++) {
        along[h] = R.hm[h].along;
        fin[h] = R.hm[h].finished;
        fint[h] = R.hm[h].res.ticks;
    }
    td5_roam_ai_progress(clock, racing, R.nh, along, fin, fint);
}

/* [roam RA] SPLIT-SCREEN CENSUS, every 10 s of race and at the end of it: per human its distance / lap / finish and
 * the stream round it (resident road + scenery tiles of its rings, the guard's misses / holds), per pane its draws */
static void rr_mp_census(const char *when)
{
    int h, v;
    char line[512];
    size_t l = 0;
    if (R.nh <= 1) return;
    for (h = 0; h < R.nh; h++) {
        const RrHuman *hm = &R.hm[h];
        TD5_RoamStreamSlotCensus sc;
        const int have = td5_roam_stream_slot_census(h, &sc);
        if (l < sizeof line)
            l += (size_t)snprintf(line + l, sizeof line - l, " | P%d along %.0f m lap %d%s tile (%d,%d) road %d/%d scen %d/%d miss %ld hold %ld",
                                  h + 1, hm->along, hm->laps_done, hm->finished ? " FIN" : "", have ? sc.tx : 0, have ? sc.tz : 0,
                                  sc.road_res, sc.road_near, sc.scen_res, sc.scen_near, sc.misses, sc.holds);
    }
    for (v = 0; v < TD5_ROAM_RENDER_VIEWS; v++) {
        TD5_RoamRenderViewStats vs;
        if (!td5_roam_render_view_stats(v, &vs)) continue;
        if (l < sizeof line)
            l += (size_t)snprintf(line + l, sizeof line - l, " | pane %d %d tiles %d meshes (mean %.0f, %.2f ms)", v, vs.tiles,
                                  vs.meshes, vs.avg_meshes, vs.avg_ms);
    }
    TD5_LOG_I(LOG_TAG, "ROAM_MP_CENSUS %s t=%ld%s", when, R.ticks, line);
}

/* one human's tick in RACING: progress, laps, checkpoints, finish */
static void rr_tick_human(int h, TD5_Actor *a)
{
    RrHuman *hm = &R.hm[h];
    TD5_RoamRaceResult *res = &hm->res;
    rr_progress(h, a);
    if (hm->wrong_t > 15) res->wrong_way_ticks++;
    if (hm->off_t > 10) res->off_route_ticks++;
    if (R.circuit && R.state == TD5_RRACE_RACING && hm->lt.init) {
        /* [F9a] lap k is counted once, when the running maximum of the total distance first reaches k x lap */
        int now = td5_roam_lap_count(&R.loop, &hm->lt, 0.0);
        if (hm->lt.max_total >= R.finish_total - RR_FINISH_EPS_M) now = R.laps;
        if (now > R.laps) now = R.laps;
        if (now > hm->laps_done && hm->lateral_m < RR_CP_RADIUS_M) {
            if (now > hm->laps_done + 1) {
                res->lap_jumps++;
                TD5_LOG_W(LOG_TAG, "ROAM_RACE: lap count jumped %d -> %d (total %.1f m)", hm->laps_done, now, hm->lt.total);
            }
            while (hm->laps_done < now) {
                const int k = hm->laps_done;
                const long lt = R.ticks - (k > 0 ? res->lap_ticks[k - 1] : 0);
                char t[32], b[32];
                res->lap_ticks[k] = R.ticks;
                hm->laps_done++;
                res->laps_done = hm->laps_done;
                if (res->best_lap_ticks <= 0 || lt < res->best_lap_ticks) res->best_lap_ticks = lt;
                rr_fmt_time(t, sizeof t, lt);
                rr_fmt_time(b, sizeof b, R.best_lap);
                if (hm->laps_done < R.laps) {
                    if (R.best_lap > 0) {
                        const long d = lt - R.best_lap;
                        snprintf(hm->split_txt, sizeof hm->split_txt, "LAP %d   %s   %c%ld.%02ld", k + 1, t, d <= 0 ? '-' : '+',
                                 labs(d) / TD5_RRACE_TICK_HZ, (labs(d) % TD5_RRACE_TICK_HZ) * 100 / TD5_RRACE_TICK_HZ);
                        hm->split_col = d <= 0 ? 0xFF50E070 : 0xFFFF6A50;
                    } else {
                        snprintf(hm->split_txt, sizeof hm->split_txt, "LAP %d   %s", k + 1, t);
                        hm->split_col = 0xFFFFFFFF;
                    }
                    hm->split_ms = td5_plat_time_ms();
                }
                TD5_LOG_I(LOG_TAG, "ROAM_RACE: %slap %d/%d done in %s (%ld ticks), race %ld ticks, total %.1f m, best saved %s",
                          R.nh > 1 ? (h == 0 ? "human 1 " : h == 1 ? "human 2 " : h == 2 ? "human 3 " : h == 3 ? "human 4 " :
                          h == 4 ? "human 5 " : "human 6 ") : "",
                          k + 1, R.laps, t, lt, R.ticks, hm->lt.total, R.best_lap > 0 ? b : "-");
            }
            if (hm->laps_done >= R.laps) rr_finish(h);
        }
    }
#ifndef TD5RE_RELEASE
    if (s_dev_hold_finish) return;   /* [HE] DEV: the wall test teleports */
#endif
    while (!hm->finished && hm->cp_next < R.ncp &&
           hm->along >= R.cp_along[hm->cp_next] - (hm->cp_next == R.ncp - 1 ? RR_FINISH_EPS_M : 3.0) &&
           hm->lateral_m < RR_CP_RADIUS_M) {
        const int k = hm->cp_next++;
        char t[32];
        res->split_ticks[k] = R.ticks;
        rr_fmt_time(t, sizeof t, R.ticks);
        if (k < R.ncp - 1) {
            if (k < R.best_ncp && R.best_split[k] > 0) {
                const long d = R.ticks - R.best_split[k];
                snprintf(hm->split_txt, sizeof hm->split_txt, "CHECKPOINT %d   %s   %c%ld.%02ld", k + 1, t, d <= 0 ? '-' : '+',
                         labs(d) / TD5_RRACE_TICK_HZ, (labs(d) % TD5_RRACE_TICK_HZ) * 100 / TD5_RRACE_TICK_HZ);
                hm->split_col = d <= 0 ? 0xFF50E070 : 0xFFFF6A50;
            } else {
                snprintf(hm->split_txt, sizeof hm->split_txt, "CHECKPOINT %d   %s", k + 1, t);
                hm->split_col = 0xFFFFFFFF;
            }
            hm->split_ms = td5_plat_time_ms();
            TD5_LOG_I(LOG_TAG, "ROAM_RACE: %scheckpoint %d/%d at %.1f m, %s (%ld ticks)",
                      R.nh > 1 ? (h == 0 ? "human 1 " : h == 1 ? "human 2 " : h == 2 ? "human 3 " : h == 3 ? "human 4 " :
                      h == 4 ? "human 5 " : "human 6 ") : "", k + 1, R.ncp - 1, R.cp_along[k], t, R.ticks);
        } else {
            rr_finish(h);
            break;
        }
    }
}

/* [round F FB] GO counter for the whole process (never reset): a replay recording belongs to one GO */
static int s_go_serial;
int td5_roam_race_go_serial(void) { return s_go_serial; }

int  td5_roam_race_time_trial(void) { return R.tt && R.state != TD5_RRACE_OFF; }
void td5_roam_race_tt_info(TD5_RoamTTInfo *out) { if (out) *out = s_tt; }

int td5_roam_race_tt_verdict_text(char *buf, size_t cap)
{
    const long d = s_tt.delta < 0 ? -s_tt.delta : s_tt.delta;
    if (!buf || cap < 2 || !s_tt.active || !s_tt.verdict) return 0;
    /* no time here: the results table above prints the race time with its own rounding */
    if (s_tt.verdict == TD5_TT_FIRST) snprintf(buf, cap, "TIME TRIAL: FIRST TIME SET");
    else if (s_tt.verdict == TD5_TT_NEW_BEST) snprintf(buf, cap, "TIME TRIAL: NEW BEST -%ld.%02ld", d / 30, (d % 30) * 100 / 30);
    else snprintf(buf, cap, "TIME TRIAL: +%ld.%02ld OFF THE BEST", d / 30, (d % 30) * 100 / 30);
    return 1;
}

void td5_roam_race_tick(void)
{
    TD5_Actor *a;
    int h;
    if (!td5_roam_active()) return;
    if (R.state == TD5_RRACE_FINISHED) {
        for (h = 0; h < R.nh; h++) R.hm[h].fin_t++;
#ifndef TD5RE_RELEASE
        /* [HF] dev: the player's speed every tick from the line until rest (TD5RE_ROAM_HF_FINLOG=1) */
        if (td5_env_int("TD5RE_ROAM_HF_FINLOG", 0, 0, 1)) {
            TD5_Actor *fa = td5_game_get_actor(0);
            if (fa) {
                const double vx = fa->linear_velocity_x / 256.0, vz = fa->linear_velocity_z / 256.0;
                TD5_LOG_I(LOG_TAG, "ROAM_FIN: t=%ld fwd_raw=%d speed_kmh=%.2f", R.hm[0].fin_t, (int)fa->longitudinal_speed,
                          sqrt(vx * vx + vz * vz) * TD5_RRACE_TICK_HZ * 3.6 / RR_M);
            }
        }
#endif
        /* [F7] the humans are through; the field's clock runs on until every opponent is */
        if (td5_roam_ai_racing()) {
            R.clock++;
            rr_ai_progress(R.clock, 1);
            rr_field_snapshot();
            if (!td5_roam_ai_racing()) TD5_LOG_I(LOG_TAG, "ROAM_RACE: every opponent is through (%ld ticks)", R.clock);
        }
        if (R.bar_hold && !td5_roam_ai_racing()) {
            R.bar_hold = 0;
            td5_roam_race_wall_end();
            td5_roam_barriers_set_visible(0);
        }
        return;
    }
    if (R.state < TD5_RRACE_COUNTDOWN) return;
    a = td5_game_get_actor(0);
    if (!a) return;
    if (R.state == TD5_RRACE_COUNTDOWN) {
        /* the first unfrozen tick after the 3-2-1 the game armed is GO */
        if (!R.cd_armed || R.rearm || td5_game_resume_countdown_ticks() > 0) {
            double z[TD5_ROAM_MAX_HUMANS] = { 0 };
            int f[TD5_ROAM_MAX_HUMANS] = { 0 };
            long ft[TD5_ROAM_MAX_HUMANS] = { 0 };
            td5_roam_ai_progress(0, 0, R.nh, z, f, ft);   /* [F7] grid order */
            return;
        }
        R.state = TD5_RRACE_RACING;
        s_go_serial++;   /* [round F FB] the replay recorder starts a new recording at every GO */
        R.go_ms = td5_plat_time_ms();
        R.ticks = 0;
        R.clock = 0;
        TD5_LOG_I(LOG_TAG, "ROAM_RACE: GO (sim tick %u)", (unsigned)g_td5.simulation_tick_counter);
    }
    R.ticks++;
    R.clock = R.ticks;
#ifndef TD5RE_RELEASE
    if (td5_env_int("TD5RE_ROAM_HF_WRONG", 0, 0, 1) && R.ticks == 150) {
        /* [HF] dev: turn the car through 180 degrees on the spot, the filter then drives it straight ahead */
        double cx, cz;
        if (rr_car_place(0, &cx, &cz))
            td5_roam_place_actor(0, a, (int32_t)cx, (int32_t)cz, (int)((a->euler_accum.yaw >> 8) + 2048) & 0xFFF);
    }
#endif
    for (h = 0; h < R.nh; h++) {
        TD5_Actor *ha = td5_game_get_actor(h);
        if (R.hm[h].finished) { R.hm[h].fin_t++; continue; }   /* [roam RA] through: its run-out, the others race on */
        if (R.cc && td5_game_cop_chase_is_cop(h)) continue;     /* [round F FB] a cop has no line to cross */
        if (ha) rr_tick_human(h, ha);
    }
    if (R.cc) rr_cc_tick();   /* [round F FB item 3] arrests, escapes, the end */
    /* [F7] opponents' progress + positions, the humans' finishes (this tick) included */
    rr_ai_progress(R.clock, 1);
    rr_field_snapshot();
    if (R.nh > 1 && (R.ticks % 300 == 0 || R.state == TD5_RRACE_FINISHED))
        rr_mp_census(R.state == TD5_RRACE_FINISHED ? "every human through" : "racing");
}

/* ============================================================ frame =========== */

void td5_roam_race_frame(void)
{
    int i;
    const int paused = td5_game_is_pause_menu_active();
    if (!td5_roam_active()) { if (R.state != TD5_RRACE_OFF) td5_roam_race_reset(); return; }
    memcpy(R.prev, R.cur, sizeof R.prev);
    for (i = 0; i < 256; i++) R.cur[i] = (uint8_t)(td5_plat_input_key_pressed(i) ? 1 : 0);

#ifndef TD5RE_RELEASE
    td5_roam_sprint_test_frame();
#endif
    td5_roam_handoff_frame();    /* [F11a] plant the handed-over route, then the setup panel / the race */

    if (R.restart && R.state == TD5_RRACE_OFF && !paused) {
        /* [HE] after a pause-menu RESTART: the same route, the same setup, from the grid (barriers + 3-2-1) */
        R.restart_frames++;
        if (rr_route_ready() && R.restart_frames >= 5) {
            R.restart = 0;
            if (td5_roam_race_start(&R.restart_setup))
                TD5_LOG_I(LOG_TAG, "ROAM_RACE: restarted after the pause-menu RESTART (%ld frames)", R.restart_frames);
            else
                TD5_LOG_W(LOG_TAG, "ROAM_RACE: restart refused; free roam goes on");
        } else if (R.restart_frames > 30 * 60) {
            R.restart = 0;
            TD5_LOG_W(LOG_TAG, "ROAM_RACE: restart dropped (the route never came back in 60 s)");
        }
    }

    switch (R.state) {
    case TD5_RRACE_OFF:
        /* from the pause menu: R = race the planned route */
        if (paused && !td5_roam_route_ui_map_open() && ke(K_R)) td5_roam_race_start_prefs();
        break;
    case TD5_RRACE_COUNTDOWN:
        /* the pause menu cancels the game's 3-2-1: run it again once the menu closes */
        if (paused && R.cd_armed && !R.req_pause_close) { R.rearm = 1; R.cd_armed = 0; }
        if (!paused && R.rearm) { R.rearm = 0; R.req_countdown = 1; rr_place_on_grid(); td5_roam_ai_regrid(); }
        /* fall through */
    case TD5_RRACE_RACING:
        if (paused && td5_roam_route_ui_map_open() && ke(K_A)) { td5_roam_race_abandon(); break; }
        if (paused && !td5_roam_route_ui_map_open() && ke(K_A)) { td5_roam_race_abandon(); break; }
        break;
    case TD5_RRACE_FINISHED:
        /* [round VE] no keys: every human through ends the race the normal way (td5_game.c reads
         * td5_roam_race_end_ready: fade, finishing place / star, results screen + post-race menu) */
        break;
    default:
        break;
    }
}

/* ============================================================ drawing ========= */

#define QB_QUADS 64
static TD5_D3DVertex qb_v[QB_QUADS * 4];
static uint16_t      qb_i[QB_QUADS * 6];
static int           qb_n;

static void qb_flush(void)
{
    if (qb_n > 0) { td5_hud_prim_tris(qb_v, qb_n * 4, qb_i, qb_n * 6); qb_n = 0; }
}

static void qb_rect(float x, float y, float w, float h, uint32_t col)
{
    TD5_D3DVertex *v;
    uint16_t *ix;
    const uint16_t b = (uint16_t)(qb_n * 4);
    int k;
    if (qb_n >= QB_QUADS) qb_flush();
    v = &qb_v[qb_n * 4];
    ix = &qb_i[qb_n * 6];
    v[0].screen_x = x;     v[0].screen_y = y;
    v[1].screen_x = x + w; v[1].screen_y = y;
    v[2].screen_x = x + w; v[2].screen_y = y + h;
    v[3].screen_x = x;     v[3].screen_y = y + h;
    for (k = 0; k < 4; k++) {
        v[k].depth_z = 0.0f; v[k].rhw = 1.0f; v[k].diffuse = col; v[k].specular = 0;
        v[k].tex_u = 0.5f; v[k].tex_v = 0.5f;
    }
    ix[0] = b; ix[1] = (uint16_t)(b + 1); ix[2] = (uint16_t)(b + 2);
    ix[3] = b; ix[4] = (uint16_t)(b + 2); ix[5] = (uint16_t)(b + 3);
    qb_n++;
}

/* the HUD's scale for a pane `h` pixels tall (the full screen in single player) */
static float rr_scale(float h)
{
    const float s = h / 720.0f;
    return s < 0.6f ? 0.6f : s;
}

static void tx(float x, float y, const char *s, uint32_t col, float px)
{
    qb_flush();
    td5_vui_text(x, y, s, col, px / 26.0f, px / 26.0f);
}
static void tx_c(float cx, float y, const char *s, uint32_t col, float px)
{
    qb_flush();
    td5_vui_text_centered(cx, y, s, col, px / 26.0f, px / 26.0f);
}
static float tx_w(const char *s, float px) { return td5_vui_text_width(s, px / 26.0f); }

/* [F7] "YOU" / "CPU n"; [roam RA] split screen: "P1".."P6" for the humans, the opponents counted after them */
static const char *rr_racer_name(int slot, char *buf, size_t cap)
{
    if (R.nh > 1 && slot < R.nh) { snprintf(buf, cap, "P%d", slot + 1); return buf; }
    if (slot == 0) return "YOU";
    snprintf(buf, cap, "CPU %d", R.nh > 1 ? slot - R.nh + 1 : slot);
    return buf;
}

static uint32_t rr_name_col(int slot, int me, uint32_t other)
{
    if (slot == me) return 0xFFFFE070;
    if (R.nh > 1 && slot < R.nh) return 0xFF8FD3FF;   /* [roam RA] another human */
    return other;
}

/* [F7] position + the field, top right of the pane, while racing */
static void rr_draw_positions(int me, float X0, float Y0, float W, float S)
{
    TD5_RoamStanding st[TD5_ROAM_FIELD_MAX];
    const int n = td5_roam_ai_standings(st, TD5_ROAM_FIELD_MAX);
    const RrHuman *hm = &R.hm[me];
    char line[64], nm[16];
    float x, y;
    int i, rank = 0;
    if (n <= 1) return;
    for (i = 0; i < n; i++) if (st[i].slot == me) rank = i + 1;
    x = X0 + W - 230.0f * S;
    y = Y0 + 6.0f * S;
    /* [roam RA] a pane too narrow for the timer box (360) and this panel (230) side by side: the panel goes
     * under the timer box (never in single player, whose pane is the whole screen) */
    if (x - 8.0f * S < X0 + (W + 360.0f * S) * 0.5f) y = Y0 + 74.0f * S;
    {   /* [round F FB item 4] a field over 6 (up to 10) takes 16 px rows, so the panel stays the same height or less */
        const float rh = n > 6 ? 16.0f : 20.0f;
        qb_rect(x - 8.0f * S, y - 2.0f * S, 222.0f * S, (52.0f + rh * (float)n) * S, 0x90000000);
    }
    snprintf(line, sizeof line, "POS %d/%d", rank, n);
    tx(x, y, line, 0xFFFFFFFF, 26.0f * S);
    y += 38.0f * S;
    for (i = 0; i < n; i++) {
        const double d = st[i].along_m - hm->along;
        const uint32_t col = rr_name_col(st[i].slot, me, 0xFFC8D0DA);
        if (st[i].slot == me) snprintf(line, sizeof line, "%d  %s", i + 1, rr_racer_name(me, nm, sizeof nm));
        else if (st[i].finished) snprintf(line, sizeof line, "%d  %-6s  FINISHED", i + 1, rr_racer_name(st[i].slot, nm, sizeof nm));
        else snprintf(line, sizeof line, "%d  %-6s  %.0f M %s", i + 1, rr_racer_name(st[i].slot, nm, sizeof nm), fabs(d),
                      d >= 0.0 ? "AHEAD" : "BEHIND");   /* the vector font has no '+' glyph */
        tx(x, y, line, col, (n > 6 ? 13.0f : 14.0f) * S);
        y += (n > 6 ? 16.0f : 20.0f) * S;
    }
}

/* the race HUD of human `me` inside the pane (X0, Y0, W, H) */
static void rr_draw_pane(int me, float X0, float Y0, float W, float H, uint32_t now)
{
    const RrHuman *hm = &R.hm[me];
    const float S = rr_scale(H);
    char line[160], t[32];
    if (hm->finished) {
        /* [roam RA] through the line while another human still races. [round VE] the pane shows the normal
         * finishing place (td5_hud.c, the per-viewport finish digit the game captures for it) and the field */
        rr_draw_positions(me, X0, Y0, W, S);
        return;
    }
    {
        const float bw = 360.0f * S, bx = X0 + (W - bw) * 0.5f;
        const double togo = R.finish_total - hm->along;
        qb_rect(bx, Y0 + 4.0f * S, bw, 64.0f * S, 0x90000000);
        rr_fmt_time(t, sizeof t, R.state == TD5_RRACE_RACING ? R.ticks : 0);
        tx_c(X0 + W * 0.5f, Y0 + 6.0f * S, t, 0xFFFFFFFF, 26.0f * S);
        if (R.circuit) {
            /* [F9a] the lap counter (big, top left) and the lap line: last lap, best lap */
            char lp[32], bt[32], ls[32];
            const int lnow = rr_lap_now(hm);
            const long last = hm->laps_done > 0 ? hm->res.lap_ticks[hm->laps_done - 1] - (hm->laps_done > 1 ? hm->res.lap_ticks[hm->laps_done - 2] : 0) : 0;
            const long bestl = (R.best_lap > 0 && (hm->res.best_lap_ticks <= 0 || R.best_lap < hm->res.best_lap_ticks)) ? R.best_lap : hm->res.best_lap_ticks;
            qb_rect(X0 + 10.0f * S, Y0 + 4.0f * S, 150.0f * S, 40.0f * S, 0x90000000);
            snprintf(lp, sizeof lp, "LAP %d/%d", lnow, R.laps);
            tx(X0 + 18.0f * S, Y0 + 8.0f * S, lp, 0xFFFFE070, 30.0f * S);
            rr_fmt_time(bt, sizeof bt, bestl);
            rr_fmt_time(ls, sizeof ls, last);
            snprintf(line, sizeof line, "LAST %s   BEST %s", last > 0 ? ls : "-", bestl > 0 ? bt : "-");
        } else if (hm->cp_next < R.ncp - 1)
            snprintf(line, sizeof line, "CHECKPOINT %d/%d   %.2f KM TO GO", hm->cp_next + 1, R.ncp - 1,
                     (togo > 0.0 ? togo : 0.0) / 1000.0);
        else
            snprintf(line, sizeof line, "FINISH   %.2f KM TO GO", (togo > 0.0 ? togo : 0.0) / 1000.0);
        tx_c(X0 + W * 0.5f, Y0 + 36.0f * S, line, 0xFFC8D0DA, 14.0f * S);
        /* progress bar */
        {
            const double la = R.circuit ? hm->along - (double)hm->laps_done * R.length_m : hm->along;
            const float f = R.length_m > 0.0 ? (float)(la / R.length_m) : 0.0f;
            qb_rect(bx + 10.0f * S, Y0 + 58.0f * S, bw - 20.0f * S, 5.0f * S, 0xFF2A323D);
            qb_rect(bx + 10.0f * S, Y0 + 58.0f * S, (bw - 20.0f * S) * (f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f)), 5.0f * S, 0xFFFFB400);
        }
        if (R.state == TD5_RRACE_RACING && now - R.go_ms < 1000u)
            tx_c(X0 + W * 0.5f, Y0 + H * 0.5f - 40.0f * S, "GO!", 0xFF50E070, 60.0f * S);
        if (hm->split_ms && now - hm->split_ms < 3000u) {
            const float w = tx_w(hm->split_txt, 18.0f * S);
            qb_rect(X0 + (W - w) * 0.5f - 12.0f * S, Y0 + 76.0f * S, w + 24.0f * S, 30.0f * S, 0xB0000000);
            tx(X0 + (W - w) * 0.5f, Y0 + 81.0f * S, hm->split_txt, hm->split_col, 18.0f * S);
        }
        /* [HF] WRONG WAY is the stock HUD's (td5_hud.c, from td5_roam_race_human_wrong_way) */
        if (hm->wrong_t <= 15 && hm->off_t > 10) tx_c(X0 + W * 0.5f, Y0 + H * 0.32f, "OFF ROUTE", 0xFFFFB400, 34.0f * S);
        rr_draw_positions(me, X0, Y0, W, S);   /* [F7] */
    }
}

void td5_roam_race_draw_hud(void)
{
    const float W = g_render_width_f, H = g_render_height_f, S = rr_scale(g_render_height_f);
    const uint32_t now = td5_plat_time_ms();
    if (!td5_roam_active() || W < 2.0f) return;
    if (td5_roam_route_ui_map_open()) return;
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_LINEAR_HUD);
    if (td5_game_is_pause_menu_active()) {
        /* the pause menu's hint line for the race (the route planner draws its own above it) */
        const char *h = NULL;
        if (R.state == TD5_RRACE_OFF && rr_route_ready())   /* [round G GE item 2] */
            h = td5_roam_race_prefs_tt_refused() ? "TIME TRIALS START FROM THE MENU" : "R  RACE THIS ROUTE";
        else if (td5_roam_race_running()) h = "A  ABANDON THE SPRINT";
        if (h) {
            const float w = tx_w(h, 16.0f * S);
            qb_rect((W - w) * 0.5f - 12.0f * S, H - 88.0f * S, w + 24.0f * S, 30.0f * S, 0xB0000000);
            tx((W - w) * 0.5f, H - 82.0f * S, h, 0xFFFFE070, 16.0f * S);
        }
        qb_flush();
        td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
        return;
    }
    if (R.state == TD5_RRACE_COUNTDOWN || R.state == TD5_RRACE_RACING) {
        if (R.nh <= 1) {
            rr_draw_pane(0, 0.0f, 0.0f, W, H, now);
        } else {
            /* [roam RA] each pane: the HUD of the human it shows */
            const int panes = td5_hud_pane_count();
            int v;
            for (v = 0; v < panes; v++) {
                const int slot = td5_game_get_player_slot(v);
                float x0, y0, pw, ph;
                if (slot < 0 || slot >= R.nh || !td5_hud_pane_rect(v, &x0, &y0, &pw, &ph)) continue;
                rr_draw_pane(slot, x0, y0, pw, ph, now);
            }
        }
    }
    /* [round VE] FINISHED draws nothing: the game runs the normal race end (fade, place, results screen) */
    if (R.tt) {   /* [round F FB item 2] TIME TRIAL: the best before the start, the verdict at the line */
        char l1[64], l2[64], t[32];
        const char *a = NULL, *b = NULL;
        uint32_t col = 0xFFFFE070;
        if (R.state == TD5_RRACE_COUNTDOWN) {
            a = "TIME TRIAL";
            if (s_tt.prev_best > 0) { rr_fmt_time(t, sizeof t, s_tt.prev_best); snprintf(l2, sizeof l2, "BEST %s", t); }
            else snprintf(l2, sizeof l2, "NO TIME SET");
            b = l2;
        } else if (s_tt.verdict && R.tt_verdict_ms && now - R.tt_verdict_ms < 6000u) {
            const long d = s_tt.delta < 0 ? -s_tt.delta : s_tt.delta;
            if (s_tt.verdict == TD5_TT_FIRST) { a = "FIRST TIME SET"; }
            else if (s_tt.verdict == TD5_TT_NEW_BEST) {
                snprintf(l1, sizeof l1, "NEW BEST  -%ld.%02ld", d / 30, (d % 30) * 100 / 30); a = l1; col = 0xFF50E070;
            } else {
                snprintf(l1, sizeof l1, "+%ld.%02ld OFF THE BEST", d / 30, (d % 30) * 100 / 30); a = l1; col = 0xFFFF8060;
            }
            rr_fmt_time(t, sizeof t, s_tt.ticks);
            snprintf(l2, sizeof l2, "TIME %s", t);
            b = l2;
        }
        if (a) {
            const float w1 = tx_w(a, 30.0f * S), w2 = b ? tx_w(b, 18.0f * S) : 0.0f;
            const float bw = (w1 > w2 ? w1 : w2) + 40.0f * S, by = H * 0.26f;
            qb_rect((W - bw) * 0.5f, by, bw, (b ? 70.0f : 44.0f) * S, 0xB0000000);
            tx_c(W * 0.5f, by + 6.0f * S, a, col, 30.0f * S);
            if (b) tx_c(W * 0.5f, by + 42.0f * S, b, 0xFFFFFFFF, 18.0f * S);
        }
    }
    qb_flush();
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
}

/* [F10] the COPS row of the race in progress */
int td5_roam_race_cops(void) { return R.hm[0].res.setup_cops ? 1 : 0; }

/* [F8] the TRAFFIC row of the race in progress: 0 off / 1 low / 2 high */
int td5_roam_race_traffic_level(void)
{
    const int t = R.hm[0].res.setup_traffic;
    return t < 0 ? 0 : (t > 2 ? 2 : t);
}

/* ============================================================ gantries (HF) ===== */
/* START / FINISH gantries across the road at the route's two ends: two posts and a banner (green START,
 * chequered FINISH, a circuit's one line is chequered), drawn as depth-tested world quads from the grid until
 * the race is left. Place units == render units (430 per metre). */

#define GT_QUADS 400
static TD5_D3DVertex gt_v[GT_QUADS * 4];
static uint16_t      gt_i[GT_QUADS * 6];
static int           gt_n;

static void gt_flush(void)
{
    if (gt_n <= 0) return;
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT_ZTEST);
    td5_plat_render_bind_texture(HUD_WHITE_TEX_PAGE);
    td5_plat_render_draw_tris(gt_v, gt_n * 4, gt_i, gt_n * 6);
    gt_n = 0;
}

static void gt_quad(const float a[3], const float b[3], const float c[3], const float d[3], uint32_t col)
{
    TD5_D3DVertex *v;
    uint16_t *ix, base;
    if (gt_n >= GT_QUADS) gt_flush();
    v = &gt_v[gt_n * 4];
    if (!td5_render_project_world_vertex(a[0], a[1], a[2], col, &v[0]) ||
        !td5_render_project_world_vertex(b[0], b[1], b[2], col, &v[1]) ||
        !td5_render_project_world_vertex(c[0], c[1], c[2], col, &v[2]) ||
        !td5_render_project_world_vertex(d[0], d[1], d[2], col, &v[3])) return;
    base = (uint16_t)(gt_n * 4);
    ix = &gt_i[gt_n * 6];
    ix[0] = base; ix[1] = (uint16_t)(base + 1); ix[2] = (uint16_t)(base + 2);
    ix[3] = base; ix[4] = (uint16_t)(base + 2); ix[5] = (uint16_t)(base + 3);
    gt_n++;
}

/* a square post round (cx,cz), y0..y1 */
static void gt_post(float cx, float cz, float y0, float y1, float hw, uint32_t col)
{
    const float xs[5] = { cx - hw, cx + hw, cx + hw, cx - hw, cx - hw };
    const float zs[5] = { cz - hw, cz - hw, cz + hw, cz + hw, cz - hw };
    int k;
    for (k = 0; k < 4; k++) {
        const float a[3] = { xs[k], y0, zs[k] }, b[3] = { xs[k + 1], y0, zs[k + 1] };
        const float c[3] = { xs[k + 1], y1, zs[k + 1] }, d[3] = { xs[k], y1, zs[k] };
        gt_quad(a, b, c, d, col);
    }
}

/* one gantry at place point (px,pz) crossing the road perpendicular to heading (tx,tz); kind 0 START, else chequered */
static void gt_gantry(double px, double pz, double tx, double tz, int kind, int32_t ox, int32_t oz)
{
    const double half = 8.0 * RR_M, hgt = 6.2 * RR_M, ban = 1.5 * RR_M;
    const double nx = -tz, nz = tx;
    const double cx = px - (double)ox, cz = pz - (double)oz;
    const float M = (float)RR_M;
    const int cells = 16;
    float gy, y1, y0;
    int k, r;
    gy = (float)td5_roam_ground((int32_t)(cx * 256.0), (int32_t)(cz * 256.0), 0, 0, NULL) / 256.0f;
    y1 = gy + (float)hgt; y0 = y1 - (float)ban;
    gt_post((float)(cx + nx * half), (float)(cz + nz * half), gy, y1, 0.35f * M, 0xFF3C4048);
    gt_post((float)(cx - nx * half), (float)(cz - nz * half), gy, y1, 0.35f * M, 0xFF3C4048);
    for (r = 0; r < 2; r++) {
        for (k = 0; k < cells; k++) {
            const double s0 = -half + 2.0 * half * (double)k / cells, s1 = -half + 2.0 * half * (double)(k + 1) / cells;
            const float ya = y0 + (float)(ban * 0.5 * r), yb = ya + (float)(ban * 0.5);
            const int white = ((k + r) & 1) == 0;
            const uint32_t col = kind == 0 ? (white ? 0xFFF2F2F2 : 0xFF1FA84A) : (white ? 0xFFF2F2F2 : 0xFF181818);
            const float a[3] = { (float)(cx + nx * s0), ya, (float)(cz + nz * s0) };
            const float b[3] = { (float)(cx + nx * s1), ya, (float)(cz + nz * s1) };
            const float c[3] = { (float)(cx + nx * s1), yb, (float)(cz + nz * s1) };
            const float d[3] = { (float)(cx + nx * s0), yb, (float)(cz + nz * s0) };
            gt_quad(a, b, c, d, col);
        }
    }
    {
        const float a[3] = { (float)(cx + nx * half), y1, (float)(cz + nz * half) };
        const float b[3] = { (float)(cx - nx * half), y1, (float)(cz - nz * half) };
        const float c[3] = { (float)(cx - nx * half), y1 + 0.3f * M, (float)(cz - nz * half) };
        const float d[3] = { (float)(cx + nx * half), y1 + 0.3f * M, (float)(cz + nz * half) };
        gt_quad(a, b, c, d, 0xFF3C4048);
    }
}

void td5_roam_race_draw_world(int view)
{
    int32_t ox = 0, oz = 0;
    int j;
    double tx, tz, l;
    if ((view != 0 && R.nh <= 1) || !td5_roam_active() || R.state < TD5_RRACE_COUNTDOWN || R.npt < 2) return;   /* [roam RA] every pane */
    td5_roam_world_origin(&ox, &oz);
    j = 1;
    while (j + 1 < R.npt && R.dist[j] < 8.0) j++;
    tx = R.px[j] - R.px[0]; tz = R.pz[j] - R.pz[0]; l = sqrt(tx * tx + tz * tz);
    if (l > 0.0) gt_gantry(R.px[0], R.pz[0], tx / l, tz / l, R.circuit ? 1 : 0, ox, oz);
    if (!R.circuit) {
        j = R.npt - 2;
        while (j > 0 && R.length_m - R.dist[j] < 8.0) j--;
        tx = R.px[R.npt - 1] - R.px[j]; tz = R.pz[R.npt - 1] - R.pz[j]; l = sqrt(tx * tx + tz * tz);
        if (l > 0.0) gt_gantry(R.px[R.npt - 1], R.pz[R.npt - 1], tx / l, tz / l, 1, ox, oz);
    }
    gt_flush();
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
}
