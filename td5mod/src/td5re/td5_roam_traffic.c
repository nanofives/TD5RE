/**
 * td5_roam_traffic.c -- GEO FREE ROAM: ambient traffic on the street graph (PORT-ONLY, F8).
 * Contract and design: td5_roam_traffic.h.
 *
 * Sections: knobs + helpers / graph geometry (lanes, connectors) / pool + assets / spawn + despawn /
 * the driver (path, signals, yield, gap, steering, speed) / tick / stats.
 *
 * FRAMES. The graph is in the PLACE frame (430 units per metre, doubles); an actor's place position is
 * world / 256 + the world origin. Speeds are m/s inside this file; the actor's linear velocity is 24.8
 * world units per sim tick (30 Hz).
 *
 * DETERMINISM. Each car draws from its own LCG, seeded from (slot, spawn count); the spawner draws from
 * the session LCG. No wall clock, no pointer order: a run with the same input does the same thing.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "td5_platform.h"
#include "td5_vfx.h"            /* [round F FB item 5] td5_weather_roads_wet / td5_weather_grip_pct */
#include "td5_config.h"
#include "td5_fp.h"
#include "td5re.h"
#include "td5_types.h"
#include "td5_race_state.h"
#include "td5_asset.h"
#include "td5_ai.h"             /* broken-down (wreck) flag of traffic slots */
#include "td5_physics.h"
#include "td5_render.h"
#include "td5_camera.h"        /* [roam HG] the view cone the spawner / despawner keep out of */
#include "td5_geo_signals.h"
#include "td5_geo.h"              /* [roam QD] COVER classes, the place raster path */
#include "td5_geo_route.h"        /* [roam QD] GrRaster, gr_raster_read_window_game */
#include "td5_roam_mode.h"
#include "td5_roam_locate.h"
#include "td5_roam_physics.h"
#include "td5_roam_route.h"
#include "td5_roam_race.h"
#include "td5_roam_ai.h"
#include "td5_roam_barrier.h"
#include "td5_roam_traffic.h"
#include "td5_roam_handoff.h"     /* [roam QA] TD5_RoamFreePrefs: the FREE ROAM setup's TRAFFIC row */
#include "td5_roam_rebase.h"     /* [F9b] parked cars are held where they were parked */
#include "td5_replay.h"           /* [round F FB] a roam replay answers alpha / parked from the posed frame */
#include "td5_roam_cops.h"       /* [F10] the cop slots answer td5_roam_traffic_parked / _alpha */
#include "td5_roam_stream.h"     /* [F8b] the soak logs the stream residency beside private bytes */
#include "td5_replay.h"          /* [F8b] the soak's leak rule takes the replay record buffer out */
#include "../../../re/include/td5_actor_struct.h"

#if defined(_WIN32) && !defined(TD5RE_RELEASE)
#include <windows.h>
#include <psapi.h>
#endif

#define LOG_TAG "roam"

#define RT_M           430.0                     /* place units per metre               */
#define RT_HZ          30.0
#define RT_PI          3.14159265358979323846
#define RT_LANE_W      1500.0                    /* one lane, units (TD5_ROAM_LANE_W)   */
#define RT_STEER_CLAMP 0x18000
#define RT_FADE_TICKS  20
#define RT_FADE_SLOW   45                        /* [HG] fade-out of a car that is in view: 1.5 s */
#define RT_DEFER_TICKS 120                       /* [HG] a visible soft despawn waits this long for the car to leave the view */
#define RT_POP_M       300.0                     /* [HG] "in front of me": a pop this close inside the cone is counted */
#define RT_VIEW_COS    0.34                      /* [HG] cos 70 deg: wider than the half horizontal FOV, so the edge is hidden too */
#define RT_STOP_BACK_M 2.8                       /* car centre this far before the stop line */
#define RT_STILL_MS    (1.0 / 3.6)               /* "still" under 1 km/h                */
#define RT_STUCK_TICKS 300                       /* 10 s                                */
#define RT_HOLD_TICKS  1200                      /* 40 s holding with a reason          */
#define RT_OFF_TICKS   30                        /* 1 s off the surface                 */
#define RT_WARMUP      300                       /* live-count stats start after 10 s   */

enum { RT_PARKED = 0, RT_LIVE = 1 };
enum { RT_SEG_EDGE = 0, RT_SEG_CONN = 1 };
enum { RT_WHY_FAR = 1, RT_WHY_DEAD, RT_WHY_STUCK, RT_WHY_HOLD, RT_WHY_OFF, RT_WHY_UNRES, RT_WHY_LEVEL, RT_WHY_LOST, RT_WHY_WRECK };

typedef struct {
    int      slot, state;
    int      alpha, fade;                        /* fade +1 in, -1 out, 0 steady           */
    int      why_out;
    uint32_t rng;
    /* the path */
    int      seg;                                /* RT_SEG_*                               */
    int      e, d, k;                            /* edge, travel dir (0 = node0->node1), lane */
    double   off, off_t;                         /* lane offset now / target, units (+ right) */
    double   s;                                  /* units along the segment, travel order  */
    double   lat_m;                              /* offset from the lane line, metres      */
    int      ne, nd, nk;                         /* the next edge (-1 = dead end)          */
    double   off_n;                              /* [roam QD] lane offset on the next edge, fitted to its surface */
    int      node;                               /* node at the end of the current edge    */
    int      turn;                               /* -1 left, 0 straight, +1 right          */
    double   bz[4][2], clen, v_conn;             /* the connector to the next edge         */
    /* the junction ahead */
    int      sig_n, sig_g;                       /* signalised: group (0/1), -1 = no signal */
    int      node_deg, priority;                 /* arms at the node; 1 = my street outranks the rest */
    int      sig2_g; double sig2_extra;          /* the signal past a short next edge, and how much further */
    int32_t  probe_y;                            /* 24.8: the car's level for height-aware surface checks */
    int      stop_req;                           /* decided to stop for this phase         */
    int      committed;                          /* passed the decision point              */
    int      yield_node; long wait_since; int waiting;
    long     commit_tick; int commit_ph, commit_pa; double commit_tarr, commit_dstop, commit_v;   /* DEV log */
    long     sr_tick; double sr_d, sr_v, sr_vt; int sr_ph;                                   /* DEV log: stop decided */
    /* control */
    double   v_class;                            /* cruise, m/s                            */
    int32_t  steer;
    int      holding;                            /* holding with a reason this tick        */
    int      hold_why;                           /* [roam QD] 1 a red signal, 2 a give-way, 3 a queue behind a car */
    long     still_t, hold_t, off_t_ticks, born, last_contact, lost_t, wreck_t;
    int      lane_chk;
    double   lane_ramp;                          /* [YJ 3b] units / tick the line follows a cut lane (0 = the normal 20) */
    double   dead_s;                             /* [YJ 3b] dead end: travel s where the surface ends on the lane (0 = not found yet) */
    int      bar_k, bar_side;                    /* the barrier the car is beside, and its side */
    int      fstep, defer_t;                     /* [HG] alpha step of the fade-out, ticks a visible despawn was held */
    int      knocked;                            /* [round H HC] pushed > 1 m off its line during a racer contact, not back yet */
} RtCar;

static struct {
    int     on;                                  /* a roam session with a pool             */
    int     pool, base, loaded;
    int     ready;                               /* planner graph seen ready               */
    long    gen;                                 /* [F9b] planner graph generation the cars' indices are in */
    long    remapped, remap_lost;                /* [F9b] cars carried across a graph swap / despawned by it */
    RtCar   car[TD5_ROAM_TRAFFIC_POOL_MAX];
    uint32_t rng;
    long    spawn_count, tick_last;
    int     live_prev;                   /* [F8d] last tick's live count (dip diagnostics) */
    int     force_level, force_density;
    int     dev_slot, dev_mode;                  /* [F8e] DEV ram test: a placed car, 1 held still / 2 free (hands off) */
    /* knobs */
    int     knobs;
    int     dens_free, dens_low, dens_high, max_live;
    double  r_spawn_min, r_spawn_max, r_count, r_despawn;
    double  wb, a_lat, a_brake, speed_pct;
    double  limit_pct, vmax_kmh;                 /* [roam LG] cruise = posted limit x limit_pct (0 = class table), capped */
    int     hide_on; double hide_m, hide_min_m, eye_back_m;   /* [roam QD] a spawn in view hidden by a built-up block */
    int     rb_oneway;                           /* [roam QD] an untagged roundabout is one-way (counter-clockwise) */
    int     lane_fit;                            /* [roam QD] fit the lane offset to the real carriageway on entry */
    int     lane_ahead;                          /* [YJ 3b] lane check a speed-scaled distance ahead + one-step fit */
    int     dead_surface;                        /* [YJ 3b] a dead end ends where the surface ends, not at the node */
    long    hold_q_ticks, yield_relax_ticks;     /* [roam QD] hold limit at a red / in a queue; give-way relax after */
    long    hold_by[5];                          /* [roam QD] hold despawns by hold_why ([round H HC] 4 = standoff) */
    int     lane_end;                            /* [round H HC] no lane probe within 1 m of / past the edge's end node */
    int     edge_gap;                            /* [round H HC] an edge whose surface stops partway is not taken */
    long    standoff_ticks;                      /* [round H HC] a nose-to-nose standoff with a still actor: removed after */
    int     bend_speed;                          /* [round H HC] slow for a bend inside an edge, not only at a junction */
    double  onc_w;                               /* [round H HC] |lateral| (m) under which a crossing / oncoming car is in my way */
    int     off_streak;                          /* [round H HC] a streak begun within 2 s of a racer contact is the contact's */
    int     lane_smooth;                         /* [round H HC] the pursuit target's lane normal from a chord, not a segment */
    long    lane_end_skips, gap_refused, gap_dead, standoffs, bend_ticks, dir_skip_knock, off_free_2s;   /* [round H HC] census */
    double  lead_pct, lead_deg;                  /* [roam QD] share of spawn tries aimed ahead of the player, half angle */
    int     log_every;
    TD5_RoamTrafficStats st;
    /* [HG] popping census: events inside the view cone within RT_POP_M, spawn candidates refused, despawns held */
    int     visgate;
    double  vis_m;
    long    pop_spawn, pop_despawn, pop_spawn_rej, pop_despawn_held, pop_slow_fade;
    long    pop_log_n;
    double  live_sum;
    long    st_t0;                               /* tick of the last stats reset      */
    int     bar_valid;
    int     shots, shot_done[5]; long shot_wait; char shot_name[24];   /* DEV shots */
    long    launch_log_t[6];
    int     ptrace;
    int     trace_slot; FILE *trc;
    int     dbg_edge; long long dbg_key;
    int     diag; long diag_n;                                            /* [round H HC] DEV: TD5RE_ROAM_TRAFFIC_DIAG */                                  /* DEV: TD5RE_ROAM_TRAFFIC_TRACE=<slot> */
    /* DEV soak measures: private bytes after the warm-up / now / max, the tick's own cost */
    double  priv0_mb, priv_mb, priv_max_mb; int priv_n;
    float   priv_s[1024];                       /* one sample a second */
    float   rep_s[1024], strm_s[1024];          /* [F8b] the same seconds: replay record buffer, stream resident MB */
    double  tick_us_sum, tick_us_max; long tick_n;
    /* [roam QD] census: spawn tries refused by reason, cars the player can see, direction vs the road */
    long    rej[16], tries, budget_ticks, short_ticks, hid_spawns, hid_despawns, lane_fits, lane_fit_none, lane_ahead_cuts, dead_short;
    long    vis_n, vis_hist[5]; double vis_sum, near_sum, ahead_sum;
    long    dir_n, dir_against, dir_wrong, dir_rb_n, dir_rb_against, dir_skip_turn, dir_skip_end, dir_skip_par;
    FILE   *dcsv;
} T;

/* [roam QD] why a spawn try was refused (census; the order of the tests in rt_try_spawn) */
enum { RJ_NOCAR = 0, RJ_SNAP, RJ_SHORT, RJ_SERVICE, RJ_DECK, RJ_ENDS, RJ_ANCHOR, RJ_VIEW, RJ_OFFROAD, RJ_STACK, RJ_CORNERS,
       RJ_ACTOR, RJ_BEND, RJ_OK, RJ_N };
static const char *const k_rej_name[RJ_N] = { "no-parked-car", "no-street-60m", "edge<42m", "service-skip", "deck/bore",
    "junction-clearance", "near-anchor", "in-view", "off-surface", "stacked-decks", "body-corners-off", "actor-14m", "bend-fold",
    "OK" };

/* ============================================================ helpers ============ */

static double rt_clamp(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int rt_ang12(int a) { a &= 0xFFF; if (a > 0x800) a -= 0x1000; return a; }
static int rt_angle_of(double dx, double dz)
{
    if (dx == 0.0 && dz == 0.0) return 0;
    return (int)floor(atan2(dx, dz) * (4096.0 / (2.0 * RT_PI)) + 0.5) & 0xFFF;
}
static uint32_t rt_lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
static double rt_unit(uint32_t *s) { return (double)(rt_lcg(s) & 0xFFFFu) / 65536.0; }

static void rt_read_knobs(void)
{
    if (T.knobs) return;
    T.knobs = 1;
    /* [roam QD] 14 -> 18: the pool sat at its target (below it 271 of 17911 ticks in a 10-min casco soak), so the
     * count, not the spawner, held the cars in view to a mean 1.8 */
    T.dens_free   = td5_env_int("TD5RE_ROAM_TRAFFIC", 18, 0, TD5_ROAM_TRAFFIC_POOL_MAX);
    T.dens_low    = td5_env_int("TD5RE_ROAM_TRAFFIC_LOW", 4, 0, TD5_ROAM_TRAFFIC_POOL_MAX);
    T.dens_high   = td5_env_int("TD5RE_ROAM_TRAFFIC_HIGH", 8, 0, TD5_ROAM_TRAFFIC_POOL_MAX);
    T.max_live    = td5_env_int("TD5RE_ROAM_TRAFFIC_MAX", TD5_ROAM_TRAFFIC_POOL_MAX, 0, TD5_ROAM_TRAFFIC_POOL_MAX);
    T.r_spawn_min = td5_env_int("TD5RE_ROAM_TRAFFIC_SPAWN_MIN_M", 110, 20, 400);
    T.r_spawn_max = td5_env_int("TD5RE_ROAM_TRAFFIC_SPAWN_MAX_M", 210, 40, 500);
    T.r_count     = td5_env_int("TD5RE_ROAM_TRAFFIC_COUNT_M", 250, 50, 600);
    T.r_despawn   = td5_env_int("TD5RE_ROAM_TRAFFIC_DESPAWN_M", 280, 60, 700);
    T.wb          = td5_env_int("TD5RE_ROAM_TRAFFIC_WB", 26, 10, 60) / 10.0;          /* m x10   */
    T.a_lat       = td5_env_int("TD5RE_ROAM_TRAFFIC_ALAT", 28, 5, 100) / 10.0;        /* m/s2 x10 */
    T.a_brake     = td5_env_int("TD5RE_ROAM_TRAFFIC_BRAKE", 30, 5, 100) / 10.0;       /* m/s2 x10 */
    if (td5_weather_grip_pct() < 100) {   /* [round F FB item 5] wet roads */
        T.a_lat   *= td5_weather_grip_pct() / 100.0;
        T.a_brake *= td5_weather_grip_pct() / 100.0;
    }
    T.speed_pct   = td5_env_int("TD5RE_ROAM_TRAFFIC_SPEED", 100, 20, 300) / 100.0;
    T.log_every   = td5_env_int("TD5RE_ROAM_TRAFFIC_LOG", 0, 0, 3600);
    /* [roam LG] a street with a posted limit: cruise at TD5RE_ROAM_TRAFFIC_LIMIT_PCT of it (80: a tagged 40 street gives
     * the residential class speed, 32), capped at TD5RE_ROAM_TRAFFIC_VMAX_KMH; 0 = the class table everywhere (A/B) */
    T.limit_pct   = td5_env_int("TD5RE_ROAM_TRAFFIC_LIMIT_PCT", 80, 0, 150) / 100.0;
    T.vmax_kmh    = td5_env_int("TD5RE_ROAM_TRAFFIC_VMAX_KMH", 90, 20, 160);
    if (td5_env_int("TD5RE_ROAM_MAXSPEED", 1, 0, 1) == 0) T.limit_pct = 0.0;
    T.visgate     = td5_env_int("TD5RE_ROAM_TRAFFIC_VISGATE", 1, 0, 1);      /* [HG] 0 = the old spawn / despawn rule (A/B) */
    T.vis_m       = td5_env_int("TD5RE_ROAM_TRAFFIC_VIS_M", 470, 100, 900);   /* [HG] about the far cull (195000 / 430) + margin */
    /* [roam QD] A candidate inside the view cone may still spawn when a built-up block hides it: the sight line from the
     * chase camera (eye_back_m behind the car) to it crosses an unbroken hide_m of ground that is off the drivable surface
     * AND built-up on COVER.R8 (a city block), and it is at least hide_min_m away. 0 = the old rule (every candidate in the
     * cone refused). */
    T.hide_on     = td5_env_int("TD5RE_ROAM_TRAFFIC_HIDE", 1, 0, 1);
    T.hide_m      = td5_env_int("TD5RE_ROAM_TRAFFIC_HIDE_M", 20, 4, 200);
    T.hide_min_m  = td5_env_int("TD5RE_ROAM_TRAFFIC_HIDE_MIN_M", 60, 20, 400);
    T.eye_back_m  = 6.0;
    T.rb_oneway   = td5_env_int("TD5RE_ROAM_TRAFFIC_RB_ONEWAY", 1, 0, 1);
    T.lane_fit    = td5_env_int("TD5RE_ROAM_TRAFFIC_LANE_FIT", 1, 0, 1);
    T.lane_ahead  = td5_env_int("TD5RE_ROAM_TRAFFIC_LANE_AHEAD", 1, 0, 1);
    T.dead_surface = td5_env_int("TD5RE_ROAM_TRAFFIC_DEAD_SURFACE", 1, 0, 1);
    /* [round H HC item 1] Three fixes for the Museo spawn faults (TD5RE_SELFTEST_ROAM_LATLON=-34.9086,-57.9263), each A/B:
     * LANE_END: the lane check's far probe (8 m + 2 s ahead) landed at or past the edge's end node, where rt_edge_pt clamps to
     *   the node, and read the lane as off the road (roam-traffic seed 2, edge 4733, a 6.5 m two-way street: every cut came
     *   from s + 13 m >= 50.0 m); the lane was cut x 0.6 down to 0.16 m and two-way cars met at the centre line.
     * EDGE_GAP: the planner graph holds streets whose drivable surface stops partway (seed 3, edge 2625: surface for
     *   s = 0..13 m of 123.5 m, nothing after); a car entering it drove off the end.
     * STANDOFF_S: a car stopped for a still actor ahead in its lane (the self-test drive or a player going the wrong way up
     *   a one-way, or standing in a junction) held for HOLD_Q_S (120 s): seed 5's drive stood 120 s nose to nose. */
    T.lane_end    = td5_env_int("TD5RE_ROAM_TRAFFIC_LANE_END", 1, 0, 1);
    T.edge_gap    = td5_env_int("TD5RE_ROAM_TRAFFIC_EDGE_GAP", 1, 0, 1);
    T.standoff_ticks = (long)td5_env_int("TD5RE_ROAM_TRAFFIC_STANDOFF_S", 10, 0, 600) * 30L;
    /* BEND_SPEED: the target speed knew the junction connectors' radius but not a bend INSIDE an edge (seed 3, edge 970 at
     *   s = 199..202 m: 88 deg over two 3.5 m segments); cars took it at 33 km/h, ran 3.5 m wide and were removed as LOST. */
    T.bend_speed  = td5_env_int("TD5RE_ROAM_TRAFFIC_BEND_SPEED", 1, 0, 1);
    /* ONCOMING_CM: |lateral offset| under which an oncoming / crossing car is in the way (160 = as before). 190 (bodies
     *   touching) was tried against the self-test drive's rams on edge 4733 and measured WORSE (old 2 s scoring, Museo seeds
     *   1..6: 0 of 6 PASS vs 3 of 6 at 160): a car stopped in the path of the drive's wedge loop is hit instead. A/B only. */
    T.onc_w       = td5_env_int("TD5RE_ROAM_TRAFFIC_ONCOMING_CM", 160, 100, 300) / 100.0;
    /* OFF_STREAK (the self-test's attribution, no play change): a car a racer knocked off the road was excused only for
     *   2 s after the contact, but it is removed only after RT_OFF_TICKS (1 s) off the surface plus its fade (up to 1.5 s in
     *   view), so its tail always counted as "off without contact" (seed 3 at edge 4733: OFF 65 ticks after the hit, at
     *   0.9 km/h). Now a lost / off streak that BEGAN within 2 s of a contact is the contact's until the car is back on its
     *   lane and on the surface, or removed. 0 = the old 2 s window. */
    T.off_streak  = td5_env_int("TD5RE_ROAM_TRAFFIC_OFF_STREAK", 1, 0, 1);
    /* LANE_SMOOTH: the pursuit target is offset by the lane along the normal of ONE polyline segment, so on the inside of a
     *   sharp vertex the lane line folds back (edge 970, d=1: 88 deg, lane 3.48 m inside): the target jumped behind the car
     *   (heading error -126 deg), the car circled at full lock and was removed as LOST even at 11 km/h. */
    T.lane_smooth = td5_env_int("TD5RE_ROAM_TRAFFIC_LANE_SMOOTH", 1, 0, 1);
    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: round H HC: TD5RE_ROAM_TRAFFIC_LANE_END=%d (1=no lane probe past the edge end) EDGE_GAP=%d "
              "(1=an edge whose surface stops partway is not taken) STANDOFF_S=%ld (0=the hold limit) BEND_SPEED=%d (1=slow for a bend "
              "inside an edge) ONCOMING_CM=%.0f OFF_STREAK=%d LANE_SMOOTH=%d", T.lane_end, T.edge_gap, T.standoff_ticks / 30L,
              T.bend_speed, T.onc_w * 100.0, T.off_streak, T.lane_smooth);
    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: dead_surface: TD5RE_ROAM_TRAFFIC_DEAD_SURFACE=%d (1=a car stops and is removed where the surface ends on its lane before a dead end, 0=at the end node)", T.dead_surface);
    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: lane_ahead: TD5RE_ROAM_TRAFFIC_LANE_AHEAD=%d (1=a lane that leaves the road 8 m or 2 s ahead is fitted in one step and followed at 40 units/tick, 0=x 0.6 per check at 8 m)", T.lane_ahead);
    /* [roam QD] A car still for 40 s with a reason was taken away (RT_HOLD_TICKS), and 7 of 8 cars that vanished in
     * view in a 10-min casco soak were cars queued at a red light that did not clear in one green. At a red or in a
     * queue the limit is now TD5RE_ROAM_TRAFFIC_HOLD_Q_S (0 = the old 40 s); a give-way keeps 40 s, and after
     * TD5RE_ROAM_TRAFFIC_YIELD_RELAX_S (0 = never) it yields only to cars inside the junction itself. */
    T.hold_q_ticks      = (long)td5_env_int("TD5RE_ROAM_TRAFFIC_HOLD_Q_S", 120, 0, 600) * 30L;
    T.yield_relax_ticks = (long)td5_env_int("TD5RE_ROAM_TRAFFIC_YIELD_RELAX_S", 20, 0, 600) * 30L;
    /* [roam QD] share (pct) of the spawn tries aimed within +-lead_deg of the player's heading: cars spawned behind a
     * moving player leave the despawn ring within seconds. 0 = the old uniform ring (and the old RNG draws). */
    T.lead_pct    = td5_env_int("TD5RE_ROAM_TRAFFIC_LEAD", 60, 0, 100) / 100.0;
    T.lead_deg    = td5_env_int("TD5RE_ROAM_TRAFFIC_LEAD_DEG", 80, 10, 180);
#ifndef TD5RE_RELEASE
    T.shots       = td5_env_int("TD5RE_ROAM_TRAFFIC_SHOTS", 0, 0, 1);
    T.trace_slot  = td5_env_int("TD5RE_ROAM_TRAFFIC_TRACE", -1, -1, 31);
    T.ptrace      = td5_env_int("TD5RE_ROAM_TRAFFIC_PTRACE", 0, 0, 1);
    T.dbg_edge    = td5_env_int("TD5RE_ROAM_TRAFFIC_DBG_EDGE", -1, -1, 1 << 30);
    T.dbg_key     = -1;
    T.diag        = td5_env_int("TD5RE_ROAM_TRAFFIC_DIAG", 0, 0, 1);   /* [round H HC] log-only OFF / LOST probes */
    {   /* DEV: force the race level (the sprint test harness has no setup panel) */
        const int fl = td5_env_int("TD5RE_ROAM_TRAFFIC_RACE", -1, -1, 2);
        if (fl >= 0 && !T.force_level) T.force_level = fl + 1;
    }
#endif
    if (T.r_spawn_max < T.r_spawn_min + 20.0) T.r_spawn_max = T.r_spawn_min + 20.0;
    if (T.r_despawn < T.r_spawn_max + 30.0) T.r_despawn = T.r_spawn_max + 30.0;
}

static int rt_place_of(const TD5_Actor *a, double *px, double *pz)
{
    int32_t ox, oz;
    if (!a) return 0;
    td5_roam_world_origin(&ox, &oz);
    *px = (double)a->world_pos.x / 256.0 + (double)ox;
    *pz = (double)a->world_pos.z / 256.0 + (double)oz;
    return 1;
}

/* [HG] is the PLACE point (px, pz) inside the player camera cone within range_m? Pure XZ cone about the camera forward
 * (height ignored, the cone is wider than the real frustum), so a car behind the camera or off to the side is "unseen". */
static int s_rt_anchor_slot[TD5_ROAM_FIELD_MAX];     /* [roam RA] the racer slot of each anchor (rt_anchors) */
static int s_rt_spawn_anchor;       /* the anchor rt_try_spawn spawns round */

static int rt_in_view_s(int slot, double px, double pz, double range_m)
{
    /* The cone comes from the PLAYER'S SIM STATE (position + heading of actor 0), not from the render camera: the camera
     * rides on wall-clock frame time, so a cone read from it made the whole traffic field (and every selftest layout built
     * on it) differ from run to run. The chase camera follows the heading within a few degrees, well inside the cone.
     * [roam RA] per human: `slot` is the human whose pane is asked */
    const TD5_Actor *p0 = td5_game_get_actor(slot);
    double cx, cz, dx, dz, d, fx, fz, yaw;
    if (!p0 || !rt_place_of(p0, &cx, &cz)) return 0;
    dx = px - cx; dz = pz - cz;
    d = sqrt(dx * dx + dz * dz);
    if (d > range_m * RT_M) return 0;
    if (d < 20.0 * RT_M) return 1;                       /* beside / under / just behind the camera: seen */
    yaw = (double)(p0->euler_accum.yaw >> 8 & 0xFFF) * (2.0 * RT_PI / 4096.0);
    fx = sin(yaw); fz = cos(yaw);
    return (dx * fx + dz * fz) / d > RT_VIEW_COS;
}

/* locator at a PLACE point: 1 when a resident tile covers it; *inside = on the drivable surface */
static int rt_locate(double px, double pz, int32_t y, int has_y, int *inside, int32_t *gy)
{
    const TD5_RoamResident *rs = td5_roam_resident();
    int32_t ox, oz;
    TD5_RoamHit h;
    if (!rs) return 0;
    td5_roam_world_origin(&ox, &oz);
    if (!td5_roam_locate(rs, (int32_t)floor((px - ox) * 256.0 + 0.5), (int32_t)floor((pz - oz) * 256.0 + 0.5), y, has_y,
                         ROAM_PRIM_NONE, &h) || h.prim == ROAM_PRIM_NONE)
        return 0;
    if (inside) *inside = h.inside;
    if (gy) *gy = h.ground_y;
    return 1;
}

static double rt_speed_ms(const TD5_Actor *a)
{
    return sqrt((double)a->linear_velocity_x * a->linear_velocity_x + (double)a->linear_velocity_z * a->linear_velocity_z) /
           256.0 * RT_HZ / RT_M;
}

/* ============================================================ the signal group ==== */

int td5_roam_signal_group(const int16_t *bear, int n, int a)
{
    int d;
    if (!bear || n <= 0 || a <= 0 || a >= n) return 0;
    d = ((int)bear[a] - (int)bear[0]) & 0x7FF;      /* the axis: modulo half a turn */
    if (d > 0x400) d = 0x800 - d;
    return d > 0x200 ? 1 : 0;                        /* more than 45 deg off arm 0's axis */
}

/* ============================================================ graph geometry ====== */

static int rt_edge(int e, TD5_RouteGEdge *E) { return td5_roam_route_graph_edge_view(e, E) && E->npt >= 2 && E->plen > 1.0; }

/* [roam QD] the one-way the traffic drives by: the tagged one, else (TD5RE_ROAM_TRAFFIC_RB_ONEWAY, default 1) the one a
 * roundabout implies (td5_roam_route.c rr_roundabout_dirs: counter-clockwise, 219 of the place's 288 roundabout ways
 * carry no oneway tag and read two-way) */
static int rt_ow(const TD5_RouteGEdge *E)
{
    if (E->oneway) return E->oneway;
    return T.rb_oneway ? E->oneway_rb : 0;
}

static int rt_allowed(const TD5_RouteGEdge *E, int d)
{
    const int ow = rt_ow(E);
    if (ow > 0) return d == 0;
    if (ow < 0) return d == 1;
    return 1;
}

/* lanes in the travel direction */
static int rt_dir_lanes(const TD5_RouteGEdge *E)
{
    const int L = E->lanes < 1 ? 1 : E->lanes;
    if (rt_ow(E)) return L;
    return L >= 2 ? L / 2 : 1;
}

/* the lateral offset of lane k (0 = innermost / leftmost of the direction), units, + = right of travel */
static double rt_lane_off(const TD5_RouteGEdge *E, int k)
{
    const int L = E->lanes < 1 ? 1 : E->lanes;
    const int n = rt_dir_lanes(E);
    if (k < 0) k = 0;
    if (k >= n) k = n - 1;
    if (rt_ow(E)) return ((double)k + 0.5 - (double)L * 0.5) * RT_LANE_W;
    if (L < 2) return 0.3 * RT_LANE_W;
    return ((L & 1) ? 0.5 * RT_LANE_W : 0.0) + ((double)k + 0.5) * RT_LANE_W;
}

/* polyline point at arc a (node0 order) + the node0->node1 unit tangent of its segment */
static void rt_poly_at(const TD5_RouteGEdge *E, double a, double *x, double *z, double *tx, double *tz, int *seg)
{
    int lo = 0, hi = E->npt - 2;
    double l, t, dx, dz;
    if (a < 0.0) a = 0.0;
    if (a > E->plen) a = E->plen;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (E->cum[mid] <= a) lo = mid; else hi = mid - 1;
    }
    dx = (double)E->pt[2 * lo + 2] - E->pt[2 * lo];
    dz = (double)E->pt[2 * lo + 3] - E->pt[2 * lo + 1];
    l = E->cum[lo + 1] - E->cum[lo];
    t = l > 0.0 ? (a - E->cum[lo]) / l : 0.0;
    t = rt_clamp(t, 0.0, 1.0);
    *x = E->pt[2 * lo] + t * dx;
    *z = E->pt[2 * lo + 1] + t * dz;
    l = sqrt(dx * dx + dz * dz);
    if (l > 0.0) { *tx = dx / l; *tz = dz / l; } else { *tx = 0.0; *tz = 1.0; }
    if (seg) *seg = lo;
}

/* the point s units along TRAVEL on edge E, offset `off` units to the right of travel. [roam M] The place
 * frame is the GAME frame (td5_geo_frame.h: x = -east), where the driver's right of a heading (ux, uz) is
 * (-uz, ux), on screen and on the real map alike, so traffic keeps to the real right (Argentina). */
static void rt_edge_pt(const TD5_RouteGEdge *E, int d, double s, double off, double *x, double *z, double *tx, double *tz)
{
    double px, pz, ux, uz;
    rt_poly_at(E, d == 0 ? s : E->plen - s, &px, &pz, &ux, &uz, NULL);
    if (d) { ux = -ux; uz = -uz; }
    *x = px - uz * off;
    *z = pz + ux * off;
    if (tx) { *tx = ux; *tz = uz; }
}

/* [round H HC item 1, LANE_SMOOTH] rt_edge_pt for a pursuit target: the lane normal comes from the chord between the centre
 * line |off| + 1 m before and after s, so it turns gradually through a sharp vertex and the offset line never folds back on
 * the inside of the bend (a straight street gives the same point). */
static void rt_edge_pt_lane(const TD5_RouteGEdge *E, int d, double s, double off, double *x, double *z, double *tx, double *tz)
{
    const double w = fabs(off) + 1.0 * RT_M;
    double ax, az, bx, bz, cx, cz, ux, uz, l;
    if (!T.lane_smooth || fabs(off) < 1.0) { rt_edge_pt(E, d, s, off, x, z, tx, tz); return; }
    rt_edge_pt(E, d, s - w < 0.0 ? 0.0 : s - w, 0.0, &ax, &az, NULL, NULL);
    rt_edge_pt(E, d, s + w > E->plen ? E->plen : s + w, 0.0, &bx, &bz, NULL, NULL);
    rt_edge_pt(E, d, s, 0.0, &cx, &cz, &ux, &uz);
    l = hypot(bx - ax, bz - az);
    if (l > 0.5 * RT_M) { ux = (bx - ax) / l; uz = (bz - az) / l; }
    *x = cx - uz * off;
    *z = cz + ux * off;
    if (tx) { *tx = ux; *tz = uz; }
}

/* project a PLACE point onto edge E near travel-s `hint`: travel s, signed lateral (units, + right) */
static double rt_edge_proj(const TD5_RouteGEdge *E, int d, double hint, double px, double pz, double *lat)
{
    double hx, hz, ux, uz, best = 1e300, bs = hint, blat = 0.0;
    int seg, j, j0, j1;
    rt_poly_at(E, d == 0 ? hint : E->plen - hint, &hx, &hz, &ux, &uz, &seg);
    j0 = seg - 4 < 0 ? 0 : seg - 4;
    j1 = seg + 4 > E->npt - 2 ? E->npt - 2 : seg + 4;
    for (j = j0; j <= j1; j++) {
        const double ax = E->pt[2 * j], az = E->pt[2 * j + 1];
        const double dx = (double)E->pt[2 * j + 2] - ax, dz = (double)E->pt[2 * j + 3] - az;
        const double l2 = dx * dx + dz * dz;
        double t = l2 > 0.0 ? ((px - ax) * dx + (pz - az) * dz) / l2 : 0.0, qx, qz, dd;
        t = rt_clamp(t, 0.0, 1.0);
        qx = ax + t * dx; qz = az + t * dz;
        dd = (px - qx) * (px - qx) + (pz - qz) * (pz - qz);
        if (dd < best) {
            const double l = sqrt(l2 > 0.0 ? l2 : 1.0);
            const double a = E->cum[j] + t * (E->cum[j + 1] - E->cum[j]);
            double tx = dx / l, tz = dz / l;
            best = dd;
            bs = d == 0 ? a : E->plen - a;
            if (d) { tx = -tx; tz = -tz; }
            blat = (pz - qz) * tx - (px - qx) * tz;      /* right = (-tz, tx), game frame */
        }
    }
    if (lat) *lat = blat;
    return bs;
}

static void rt_bez(const double (*b)[2], double t, double *x, double *z, double *tx, double *tz)
{
    const double u = 1.0 - t;
    const double w0 = u * u * u, w1 = 3.0 * u * u * t, w2 = 3.0 * u * t * t, w3 = t * t * t;
    *x = w0 * b[0][0] + w1 * b[1][0] + w2 * b[2][0] + w3 * b[3][0];
    *z = w0 * b[0][1] + w1 * b[1][1] + w2 * b[2][1] + w3 * b[3][1];
    if (tx) {
        double dx = 3.0 * u * u * (b[1][0] - b[0][0]) + 6.0 * u * t * (b[2][0] - b[1][0]) + 3.0 * t * t * (b[3][0] - b[2][0]);
        double dz = 3.0 * u * u * (b[1][1] - b[0][1]) + 6.0 * u * t * (b[2][1] - b[1][1]) + 3.0 * t * t * (b[3][1] - b[2][1]);
        const double l = sqrt(dx * dx + dz * dz);
        if (l > 1e-9) { dx /= l; dz /= l; } else { dx = 0.0; dz = 1.0; }
        *tx = dx; *tz = dz;
    }
}

static double rt_class_speed(int klass);
static double rt_edge_speed(const TD5_RouteGEdge *E);
static void rt_cover_free(void);

#ifndef TD5RE_RELEASE
static void rt_diag_profile_e(int e, int d, int k, int32_t y);   /* [round H HC] DEV, below */
#else
#define rt_diag_profile_e(e, d, k, y) ((void)0)
#endif

/* [round H HC] 1 inside the drivable surface, 0 resident but off it (or nothing there), -1 no resident tile covers it */
static int rt_locate3(double px, double pz, int32_t y, int has_y)
{
    const TD5_RoamResident *rs = td5_roam_resident();
    int32_t ox, oz;
    TD5_RoamHit h;
    if (!rs) return -1;
    td5_roam_world_origin(&ox, &oz);
    if (!td5_roam_locate(rs, (int32_t)floor((px - ox) * 256.0 + 0.5), (int32_t)floor((pz - oz) * 256.0 + 0.5), y, has_y,
                         ROAM_PRIM_NONE, &h))
        return -1;
    return h.prim != ROAM_PRIM_NONE && h.inside ? 1 : 0;
}

/* [round H HC item 1, EDGE_GAP] Where the drivable surface of edge E (travel d) stops short of its far end: scanned from
 * travel s0 every 2 m to 2 m before the end, a GAP is two samples in a row (>= 2 m) where both the centre line and the lane
 * line (offset off) are resident and off the surface. Returns the travel s of the last good sample before the gap, or -1
 * when the surface runs through (unresident samples are not judged). XZ only: the car's own height, applied 100s of m away
 * on a sloping street, read real surface as missing (edge 970's last 12 m). Measured 2026-12-07: edge 2625 (2-lane
 * one-way, 123.5 m), surface for s = 0..13 m only -> 12.0. */
static double rt_edge_gap(const TD5_RouteGEdge *E, int d, double s0, double off, int32_t y)
{
    const double step = 2.0 * RT_M;
    double ss, last_ok = s0;
    int run = 0;
    for (ss = s0 + step; ss <= E->plen - step; ss += step) {
        double x, z;
        int r;
        rt_edge_pt(E, d, ss, off, &x, &z, NULL, NULL);
        r = rt_locate3(x, z, y, 0);
        if (r == 0) {
            rt_edge_pt(E, d, ss, 0.0, &x, &z, NULL, NULL);
            r = rt_locate3(x, z, y, 0);
        }
        if (r == 0) { if (++run >= 2) return last_ok; }
        else { run = 0; if (r == 1) last_ok = ss; }
    }
    return -1.0;
}

/* [roam QD] The traffic lays its lanes out at the nominal TD5_ROAM_LANE_W, but a narrowed carriageway (a median shift,
 * a kerb taper at the junction) is narrower, and a car on an outer lane rode with its body past the kerb (roam-traffic
 * ROAM_TRAFFIC_OFF at s = 0.2 m, 3.48 m out on a 3-lane one-way). The offset that keeps the body (+-1 m) on the
 * surface at s0 + 0.5 / 4 / 8 m: `off` itself when it fits, else moved toward the centre line in 0.25 m steps. When
 * nothing fits (or the point is not resident) the lane offset stays as it was. */
static double rt_fit_off(const TD5_RouteGEdge *E, int d, double s0, double off, int32_t y)
{
    static const double k_s[3] = { 0.5, 4.0, 8.0 };
    const double step = 0.25 * RT_M, sg = off >= 0.0 ? 1.0 : -1.0;
    double o = off;
    int guard;
    for (guard = 0; guard < 24; guard++) {
        int q, fit = 1;
        for (q = 0; q < 3 && fit; q++) {
            double x, z, tx, tz;
            int in0 = 0, in1 = 0, r0, r1;
            const double ss = s0 + k_s[q] * RT_M > E->plen ? E->plen : s0 + k_s[q] * RT_M;
            if (T.lane_end && q > 0 && ss > E->plen - 1.0 * RT_M) continue;   /* [round H HC] not at / past the end node */
            rt_edge_pt(E, d, ss, o, &x, &z, &tx, &tz);
            r0 = rt_locate(x + tz * 1.0 * RT_M, z - tx * 1.0 * RT_M, y, 1, &in0, NULL);
            r1 = rt_locate(x - tz * 1.0 * RT_M, z + tx * 1.0 * RT_M, y, 1, &in1, NULL);
            if (!r0 || !r1) return off;
            if (!in0 || !in1) fit = 0;
        }
        if (fit) { if (o != off) T.lane_fits++; return o; }
        if (fabs(o) < step) break;
        o -= sg * step;
    }
    T.lane_fit_none++;
    return off;
}

/* ============================================================ the next edge ======= */

/* node at the travel end of (e, d) */
static int rt_end_node(const TD5_RouteGEdge *E, int d) { return E->node[d == 0 ? 1 : 0]; }

/* the lane a car takes on the next edge for a turn */
static int rt_next_lane(const TD5_RouteGEdge *E, const TD5_RouteGEdge *F, int k, int turn)
{
    const int n2 = rt_dir_lanes(F), n1 = rt_dir_lanes(E);
    int nk;
    if (turn > 0) nk = n2 - 1;
    else if (turn < 0) nk = 0;
    else nk = (int)floor((double)k * (double)n2 / (double)(n1 > 0 ? n1 : 1) + 0.5);
    if (nk >= n2) nk = n2 - 1;
    if (nk < 0) nk = 0;
    return nk;
}

/* The signal group an approach along (E, d) obeys at its end node, -1 when that node has no signal. */
static int rt_sig_group(const TD5_RouteGEdge *E, int d)
{
    TD5_RouteGNode N;
    int16_t bear[16];
    uint64_t ek[16];
    double ex, ez, etx, etz;
    int na, a, arm = -1, best = 0x7FFF, ob;
    if (!td5_roam_route_graph_node_view(rt_end_node(E, d), &N) || N.ninc < 2) return -1;
    na = td5_roam_route_graph_signal(N.key, bear, ek, 16);
    if (na <= 0) return -1;
    rt_edge_pt(E, d, E->plen, 0.0, &ex, &ez, &etx, &etz);
    ob = (int)floor(atan2(-etz, -etx) * (4096.0 / (2.0 * RT_PI)) + 0.5) & 0xFFF;   /* outward, atan2(dz,dx) */
    for (a = 0; a < na; a++) if (ek[a] == E->key) { arm = a; break; }
    if (arm < 0)
        for (a = 0; a < na; a++) {
            const int dd = abs(rt_ang12((int)bear[a] - ob));
            if (dd < best) { best = dd; arm = a; }
        }
    return td5_roam_signal_group(bear, na, arm < 0 ? 0 : arm);
}

/* the lane of the CURRENT edge a car moves to before a turn (when the edge is long enough) */
static int rt_turn_lane(const TD5_RouteGEdge *E, int k, int turn)
{
    const int n = rt_dir_lanes(E);
    if (turn > 0) return n - 1;
    if (turn < 0) return 0;
    return k < n ? k : n - 1;
}

/* The connector from the end of lane `off0` of (E, d) to lane `nk` of (F, nd): a cubic, its length and
 * speed. Returns the samples (of 9, body edges +-0.8 m included) found off the drivable surface. */
static int rt_build_conn(RtCar *c, const TD5_RouteGEdge *E, int d, double off0, const TD5_RouteGEdge *F, int nd, double off3,
                         double v_class)
{
    double p0x, p0z, t0x, t0z, p3x, p3z, t3x, t3z, ch, h, th, lx, lz;
    int j, off = 0;
    rt_edge_pt(E, d, E->plen, off0, &p0x, &p0z, &t0x, &t0z);
    rt_edge_pt(F, nd, 0.0, off3, &p3x, &p3z, &t3x, &t3z);
    ch = hypot(p3x - p0x, p3z - p0z);
    h = ch * 0.38;
    c->bz[0][0] = p0x; c->bz[0][1] = p0z;
    c->bz[1][0] = p0x + t0x * h; c->bz[1][1] = p0z + t0z * h;
    c->bz[2][0] = p3x - t3x * h; c->bz[2][1] = p3z - t3z * h;
    c->bz[3][0] = p3x; c->bz[3][1] = p3z;
    c->clen = 0.0;
    lx = p0x; lz = p0z;
    for (j = 1; j <= 12; j++) {
        double x, z;
        rt_bez((const double (*)[2])c->bz, (double)j / 12.0, &x, &z, NULL, NULL);
        c->clen += hypot(x - lx, z - lz);
        lx = x; lz = z;
    }
    th = fabs(atan2(t0x * t3z - t0z * t3x, t0x * t3x + t0z * t3z));
    if (th > 0.17 && ch > 1.0) {
        const double R = (ch / RT_M) / (2.0 * sin(th * 0.5));
        c->v_conn = rt_clamp(sqrt(T.a_lat * R), 3.5, v_class);
    } else c->v_conn = v_class;
    if (c->clen > 1.0 * RT_M)
    {
        /* one sample every 0.5 m (a 1 m median gap with no OSM connector must not be crossed) */
        int ns = (int)(c->clen / (0.5 * RT_M));
        if (ns < 9) ns = 9;
        if (ns > 160) ns = 160;
        for (j = 1; j <= ns; j++) {
            double x, z, tx, tz;
            int in0 = 0, in1 = 0, in2 = 0;
            rt_bez((const double (*)[2])c->bz, (double)j / (double)(ns + 1), &x, &z, &tx, &tz);
            /* height-aware at the car's level: a junction under a bridge is judged on ITS patch, not the deck's */
            const int ok0 = rt_locate(x, z, c->probe_y, 1, &in0, NULL);
            rt_locate(x + tz * 1.15 * RT_M, z - tx * 1.15 * RT_M, c->probe_y, 1, &in1, NULL);
            rt_locate(x - tz * 1.15 * RT_M, z + tx * 1.15 * RT_M, c->probe_y, 1, &in2, NULL);
#ifndef TD5RE_RELEASE
            if (T.dbg_edge >= 0 && E->key == (uint64_t)T.dbg_key)
                TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_CONN dbg edge %llx -> %llx sample %d/%d at (%.0f,%.0f) ok %d in %d/%d/%d probe_y %d",
                          (unsigned long long)E->key, (unsigned long long)F->key, j, ns, x, z, ok0, in0, in1, in2, (int)c->probe_y);
#endif
            if (!ok0 || !in0) { off++; continue; }
            if (!in1 || !in2) off++;
        }
    }
    return off;
}

/* Pick the next edge at the travel end of the car's edge: straight preferred, one-way respected, no
 * U-turn (a dead end returns -1), and only a turn whose connector stays on the paved patch (when none
 * does, the one that leaves it least). Builds the connector and the junction-ahead state. */
static void rt_plan_next(RtCar *c)
{
    TD5_RouteGEdge E, F;
    TD5_RouteGNode N;
    double ex, ez, etx, etz, w[16], wsum = 0.0, r;
    int cand_e[16], cand_d[16], cand_turn[16], cand_off[16], nc = 0, i, pick = -1, min_off = 1 << 30;
    c->ne = -1; c->nd = 0; c->nk = 0; c->turn = 0; c->clen = 0.0; c->v_conn = c->v_class;
    c->sig_n = -1; c->sig_g = -1; c->sig2_g = -1; c->stop_req = 0; c->committed = 0; c->yield_node = -1; c->waiting = 0;
    if (!rt_edge(c->e, &E)) return;
    c->node = rt_end_node(&E, c->d);
    if (T.edge_gap) {
        /* [round H HC item 1] the surface of the car's own edge stops ahead: a dead end where it stops (the YJ dead-end
         * rule then brings the car to rest and removes it there) */
        const double g = rt_edge_gap(&E, c->d, c->s, c->off_t, c->probe_y);
        if (g >= 0.0) {
            c->dead_s = g > c->s ? g : c->s;
            if (++T.gap_dead <= 10)
                TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_EDGE_GAP slot %d edge %d d=%d: the surface stops at s=%.1f m of %.1f m: a dead end there",
                          c->slot, c->e, c->d, g / RT_M, E.plen / RT_M);
            rt_diag_profile_e(c->e, c->d, c->k, c->probe_y);
            return;
        }
    }
    if (!td5_roam_route_graph_node_view(c->node, &N)) return;
    c->node_deg = N.ninc;
    c->priority = 0;
    rt_edge_pt(&E, c->d, E.plen, 0.0, &ex, &ez, &etx, &etz);
    {   /* priority: my street's class above every other street at the node (secondary and up) */
        int mx = 0;
        for (i = 0; i < N.ninc; i++) {
            const int e2 = N.inc[i] >> 1;
            if (e2 != c->e && rt_edge(e2, &F) && F.klass > mx) mx = F.klass;
        }
        c->priority = E.klass >= 6 && E.klass > mx;
    }
    {
    /* [roam LG] a turn the real signs forbid (td5_roam_route_graph_turn_banned) is not taken; when every way on is
     * forbidden (a restriction mapped onto the wrong arm) the second pass takes them anyway */
    const int in_inc = c->e * 2 + (c->d == 0 ? 1 : 0);
    int pass, nbanned = 0;
    for (pass = 0; pass < 2 && nc == 0 && (pass == 0 || nbanned > 0); pass++)
    for (i = 0; i < N.ninc && nc < 16; i++) {
        const int inc = N.inc[i];
        const int e2 = inc >> 1, end = inc & 1;
        const int d2 = end == 0 ? 0 : 1;         /* leaving from node0 = along node0->node1 */
        double sx, sz, tx, tz, cr, dt, ang;
        if (e2 == c->e) continue;                /* no U-turn on the same street piece */
        if (!rt_edge(e2, &F) || !rt_allowed(&F, d2)) continue;
        if (pass == 0 && td5_roam_route_graph_turn_banned(c->node, in_inc, inc)) { nbanned++; T.st.ban_skips++; continue; }
        rt_edge_pt(&F, d2, 0.0, 0.0, &sx, &sz, &tx, &tz);
        cr = etx * tz - etz * tx;
        dt = etx * tx + etz * tz;
        ang = atan2(cr, dt);                     /* > 0 = a right turn (game frame, td5_geo_frame.h) */
        cand_e[nc] = e2; cand_d[nc] = d2;
        cand_turn[nc] = fabs(ang) < 0.55 ? 0 : (ang > 0.0 ? 1 : -1);
        w[nc] = cand_turn[nc] == 0 ? 4.0 : (cand_turn[nc] > 0 ? 2.0 : 1.5);
        if (fabs(ang) > 2.4) w[nc] = 0.25;       /* a hairpin: rare */
        if (F.klass <= 2) w[nc] *= 0.35;         /* service / living streets: rarely */
        {
            const int lc = E.plen - c->s > 30.0 * RT_M;     /* room to change lanes first */
            const int kt = lc ? rt_turn_lane(&E, c->k, cand_turn[nc]) : c->k;
            cand_off[nc] = rt_build_conn(c, &E, c->d, lc ? rt_lane_off(&E, kt) : c->off_t, &F, d2,
                                         rt_lane_off(&F, rt_next_lane(&E, &F, kt, cand_turn[nc])), rt_edge_speed(&F));
            /* [round H HC item 1] a way on whose surface stops partway counts as leaving the paved patch */
            if (T.edge_gap && rt_edge_gap(&F, d2, 0.0, rt_lane_off(&F, rt_next_lane(&E, &F, kt, cand_turn[nc])), c->probe_y) >= 0.0) {
                cand_off[nc] += 1000;
                if (++T.gap_refused <= 10)
                    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_EDGE_GAP slot %d at node %d: way on edge %d d=%d has a surface gap: not taken",
                              c->slot, c->node, e2, d2);
                rt_diag_profile_e(e2, d2, rt_next_lane(&E, &F, kt, cand_turn[nc]), c->probe_y);
            }
        }
        if (cand_off[nc] < min_off) min_off = cand_off[nc];
        nc++;
    }
    if (pass == 2 && nc > 0) T.st.ban_overrides++;
    }
    if (nc == 0) return;                         /* dead end */
    if (min_off > 0) {
        /* every way on leaves the paved patch: a dead end for traffic (the car is removed before it) */
        T.st.conn_off_plans++;
        return;
    }
    for (i = 0; i < nc; i++) { if (cand_off[i] != min_off) w[i] = 0.0; wsum += w[i]; }
    r = rt_unit(&c->rng) * wsum;
    for (i = 0; i < nc; i++) { if (w[i] <= 0.0) continue; r -= w[i]; if (r <= 0.0) { pick = i; break; } }
    if (pick < 0) for (i = nc - 1; i >= 0; i--) if (cand_off[i] == min_off) { pick = i; break; }
    c->ne = cand_e[pick]; c->nd = cand_d[pick]; c->turn = cand_turn[pick];
    rt_edge(c->ne, &F);
    if (E.plen - c->s > 30.0 * RT_M) {                /* move to the turn's lane before the junction */
        const int kt = rt_turn_lane(&E, c->k, c->turn);
        if (kt != c->k) { c->k = kt; c->off_t = rt_lane_off(&E, kt); T.st.lane_changes++; }
    }
    c->nk = rt_next_lane(&E, &F, c->k, c->turn);
    c->off_n = rt_lane_off(&F, c->nk);
    if (T.lane_fit) c->off_n = rt_fit_off(&F, c->nd, 0.0, c->off_n, c->probe_y);
#ifndef TD5RE_RELEASE
    if (T.diag && T.diag_n < 200 && fabs(c->off_n - rt_lane_off(&F, c->nk)) > 1.0) {   /* [round H HC] DEV */
        T.diag_n++;
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG FIT slot %d next edge %d d=%d k=%d lane %.2f -> %.2f m (probe_y %d) from edge %d s=%.1f",
                  c->slot, c->ne, c->nd, c->nk, rt_lane_off(&F, c->nk) / RT_M, c->off_n / RT_M, (int)c->probe_y, c->e, c->s / RT_M);
    }
#endif
    rt_build_conn(c, &E, c->d, c->off_t, &F, c->nd, c->off_n, c->v_class);
    /* the junction ahead: signal group of my arm; and, past a short next edge, the signal at ITS end */
    c->sig_n = rt_sig_group(&E, c->d) >= 0 ? c->node : -1;
    c->sig_g = rt_sig_group(&E, c->d);
    c->sig2_g = -1;
    if (F.plen < 45.0 * RT_M) {
        c->sig2_g = rt_sig_group(&F, c->nd);
        c->sig2_extra = c->clen + F.plen;
    }
}

/* the signal past a short next edge: slow early enough to stop at ITS line, d2 m away (the car reaches it after this
 * junction; its own stop logic takes over on that edge) */
static void rt_sig2_slow(const RtCar *c, double d2, double v, long tick, double *vt, double *a_req)
{
    const double ss = (double)tick / RT_HZ;
    const double t2 = d2 > 0.0 ? (d2 + RT_STOP_BACK_M) / (v > 1.0 ? v : 1.0) : 0.0;
    double tq;
    int red = 0;
    for (tq = 0.0; tq <= t2 + 0.5; tq += 0.25)
        if (td5_geo_signal_phase_at(ss + tq, c->sig2_g) == 0) { red = 1; break; }
    if (red && d2 > v * v / (2.0 * 6.5)) {
        const double vs = sqrt(2.0 * T.a_brake * (d2 > 0.0 ? d2 : 0.0));
        if (vs < *vt) *vt = vs;
        if (v > 0.2 && d2 > 0.15) { const double ar = -v * v / (2.0 * d2); if (ar < *a_req) *a_req = ar; }
    }
}

/* the point L units ahead of the car's path position (connector + next edge included) */
static void rt_ahead(RtCar *c, double L, double *x, double *z, double *tx, double *tz)
{
    TD5_RouteGEdge E, F;
    double rem = L;
    if (c->seg == RT_SEG_EDGE) {
        if (!rt_edge(c->e, &E)) { *x = *z = 0.0; *tx = 0.0; *tz = 1.0; return; }
        if (c->s + rem <= E.plen || c->ne < 0) { rt_edge_pt_lane(&E, c->d, c->s + rem, c->off, x, z, tx, tz); return; }
        rem -= E.plen - c->s;
        if (rem <= c->clen && c->clen > 0.0) { rt_bez((const double (*)[2])c->bz, rem / c->clen, x, z, tx, tz); return; }
        rem -= c->clen;
    } else {
        if (c->s + rem <= c->clen) { rt_bez((const double (*)[2])c->bz, (c->s + rem) / c->clen, x, z, tx, tz); return; }
        rem -= c->clen - c->s;
    }
    if (c->ne < 0 || !rt_edge(c->ne, &F)) { rt_bez((const double (*)[2])c->bz, 1.0, x, z, tx, tz); return; }
    rt_edge_pt_lane(&F, c->nd, rem, c->off_n, x, z, tx, tz);
}

/* ============================================================ pool + assets ======= */

int td5_roam_traffic_pool(void)
{
    if (!td5_roam_active()) return 0;
    return td5_env_int("TD5RE_ROAM_TRAFFIC_POOL", TD5_ROAM_TRAFFIC_POOL_MAX, 0, TD5_ROAM_TRAFFIC_POOL_MAX);
}

void td5_roam_traffic_load_assets(void)
{
    static const int k_models[5] = { 0, 1, 2, 4, 5 };   /* pool slot 3 is the track's police car */
    const int pool = td5_roam_traffic_pool();
    const int host = g_td5.track_index;
    int ti, loaded = 0, from_host = 0;
    td5_render_set_cop_mesh(NULL);
    T.loaded = 0;
    for (ti = 0; ti < pool; ti++) {
        const int slot = g_traffic_slot_base + ti;
        const int ms = k_models[ti % 5];
        int model = td5_asset_resolve_traffic_model_index(host, 0, ms);
        if (model >= 0) from_host++;
        else model = td5_asset_resolve_traffic_model_index(0, 0, ms);   /* the host has no row: track 0's set */
        if (model < 0) continue;
        if (td5_asset_load_traffic_model(model, slot)) {
            td5_physics_seed_traffic_cardef_from_player(slot);
            loaded++;
        } else {
            TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC: slot %d model %d failed to load", slot, model);
        }
    }
    T.loaded = loaded;
    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: assets: %d/%d pool slots loaded (base %d, %d from the host level's row, rest track 0's)",
              loaded, pool, g_traffic_slot_base, from_host);
}

int td5_roam_traffic_field_total(void)
{
    if (!T.on || T.pool <= 0) return 0;
    return T.base + T.pool;
}

static void rt_park(RtCar *c)
{
    TD5_Actor *a = td5_game_get_actor(c->slot);
    c->state = RT_PARKED;
    c->alpha = 0; c->fade = 0;
    if (a) {
        a->linear_velocity_x = a->linear_velocity_z = a->linear_velocity_y = 0;
        a->angular_velocity_yaw = 0;
        a->steering_command = 0;
        a->encounter_steering_cmd = 0;
        a->brake_flag = 1;
    }
}

/* [F9b] World-origin rebase. The graph, the lanes, the connectors and every spawn / despawn decision are in the
 * PLACE frame (converted through the origin when used), and a LIVE car is an actor the rebase core already moved.
 * A PARKED car keeps its last world position until a spawn re-places it: it is held there (the shift undone), so
 * after a long drive it is not carried kilometres away from the origin. */
static void rt_world_shift(int32_t sx, int32_t sz)
{
    int i;
    for (i = 0; i < T.pool; i++) {
        TD5_Actor *a;
        if (T.car[i].state == RT_LIVE) continue;
        if (td5_replay_roam_alpha(T.car[i].slot) > 0) continue;   /* [round F FB] posed by a replay: on the road, moves with the world */
        a = td5_game_get_actor(T.car[i].slot);
        if (!a) continue;
        a->world_pos.x -= FP_SCALE(sx); a->world_pos.z -= FP_SCALE(sz);
        a->render_pos.x -= (float)sx;   a->render_pos.z -= (float)sz;
    }
}

/* [round H HC] the self-test's pinned traffic seed (-1 = TD5RE_ROAM_TRAFFIC_SEED); kept outside T, which session init clears */
static int s_rt_force_seed = -1;
void td5_roam_traffic_force_seed(int seed) { s_rt_force_seed = seed; }

void td5_roam_traffic_session_init(void)
{
    int i;
    const int keep_force_l = T.force_level, keep_force_d = T.force_density, keep_loaded = T.loaded;
    memset(&T, 0, sizeof T);   /* knobs are re-read below (T.knobs cleared) */
    rt_cover_free();           /* [roam QD] */
    T.force_level = keep_force_l; T.force_density = keep_force_d;
    T.loaded = td5_roam_active() ? keep_loaded : 0;   /* td5_roam_traffic_load_assets ran this race init */
    if (!td5_roam_active()) return;
    rt_read_knobs();
    T.base = g_traffic_slot_base;
    T.pool = td5_roam_traffic_pool();
    if (T.pool > TD5_ROAM_TRAFFIC_POOL_MAX) T.pool = TD5_ROAM_TRAFFIC_POOL_MAX;
    if (T.base + T.pool > TD5_ROAM_MAX_SLOTS - TD5_ROAM_COPS_POOL_MAX)   /* [round F FB item 4] 32 -> 40: room for the cops */
        T.pool = TD5_ROAM_MAX_SLOTS - TD5_ROAM_COPS_POOL_MAX - T.base;
    if (T.pool > 0 && T.loaded <= 0) {
        TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC: no traffic car loaded: traffic off");
        T.pool = 0;
    }
    T.on = T.pool > 0;
    td5_roam_rebase_listen(rt_world_shift);
    /* [round Y YG] TD5RE_ROAM_TRAFFIC_SEED (0 = the fixed seed): XORed in, so a test census can vary the
     * traffic between otherwise identical runs. 0 keeps every run as before. */
    T.rng = 0x5EED0F08u ^ (uint32_t)(s_rt_force_seed >= 0 ? s_rt_force_seed : td5_env_int("TD5RE_ROAM_TRAFFIC_SEED", 0, 0, 0x7FFFFFFF));
    if (s_rt_force_seed >= 0) TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: seed %d pinned by the self-test row", s_rt_force_seed);
    for (i = 0; i < T.pool; i++) {
        T.car[i].slot = T.base + i;
        rt_park(&T.car[i]);
    }
    T.st.pool = T.pool;
    T.st.live_min = 1 << 30;
    td5_game_roam_set_racer_field(td5_roam_ai_count());      /* the field now spans the pool */
    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: session: pool %d (slots %d..%d), density free %d / race low %d high %d per anchor, max %d, "
              "ring %.0f..%.0f m, count %.0f m, despawn %.0f m", T.pool, T.base, T.base + T.pool - 1, T.dens_free, T.dens_low,
              T.dens_high, T.max_live, T.r_spawn_min, T.r_spawn_max, T.r_count, T.r_despawn);
}

void td5_roam_traffic_session_end(void)
{
    T.on = 0;
    if (T.trc) { fclose(T.trc); T.trc = NULL; }
    if (T.dcsv) { fclose(T.dcsv); T.dcsv = NULL; }
    rt_cover_free();           /* [roam QD] */
}

static RtCar *rt_car_of(int slot)
{
    if (!T.on || slot < T.base || slot >= T.base + T.pool || !td5_roam_active()) return NULL;
    return &T.car[slot - T.base];
}

int td5_roam_traffic_parked(int slot)
{
    const RtCar *c = rt_car_of(slot);
    if (!c) return td5_roam_cops_parked(slot);    /* [F10] the cop slots after the pool answer for themselves */
    if (td5_replay_roam_playing()) return td5_replay_roam_alpha(slot) <= 0;   /* [round F FB] the posed frame */
    return c->state == RT_PARKED;
}

int td5_roam_traffic_alpha(int slot)
{
    const RtCar *c = rt_car_of(slot);
    if (!c) return td5_roam_cops_alpha(slot);     /* [F10] */
    if (td5_replay_roam_playing()) return td5_replay_roam_alpha(slot);         /* [round F FB] the posed frame */
    return c->state == RT_PARKED ? 0 : c->alpha;
}

void td5_roam_traffic_force_race_level(int level) { T.force_level = level < 0 ? 0 : level + 1; }
void td5_roam_traffic_force_density(int cars) { T.force_density = cars < 0 ? 0 : cars + 1; }

/* ============================================================ anchors + density === */

static int rt_level_now(int *racing)
{
    const int rs = td5_roam_race_state();
    const int in_race = rs == TD5_RRACE_COUNTDOWN || rs == TD5_RRACE_RACING || rs == TD5_RRACE_FINISHED;
    int per;
    if (racing) *racing = in_race;
    if (in_race) {
        int lvl = T.force_level ? T.force_level - 1 : td5_roam_race_traffic_level();
        per = lvl <= 0 ? 0 : (lvl == 1 ? T.dens_low : T.dens_high);
    } else {
        TD5_RoamFreePrefs f;   /* [roam QA] the FREE ROAM setup's TRAFFIC: HIGH = the knob, LOW = half, OFF */
        td5_roam_free_prefs_get(&f);
        per = T.force_density ? T.force_density - 1
            : (f.traffic >= 2 ? T.dens_free : (f.traffic == 1 ? (T.dens_free + 1) / 2 : 0));
    }
    return per;
}

/* the anchors: slot 0, and every racer slot of the field in a race */
static int rt_anchors(int racing, double *ax, double *az, int cap)
{
    const int nh = td5_roam_humans();      /* [roam RA] every local human is an anchor, race or not */
    int n = 0, s;
    for (s = 0; s < TD5_ROAM_FIELD_MAX && n < cap; s++) {   /* [round F FB item 4] the 10-car field */
        const TD5_Actor *a;
        if (s >= nh && (!racing || td5_game_get_slot_state(s) == 3)) continue;
        a = td5_game_get_actor(s);
        if (!a || !rt_place_of(a, &ax[n], &az[n])) continue;
        if (n < TD5_ROAM_FIELD_MAX) s_rt_anchor_slot[n] = s;
        n++;
    }
    return n;
}

/* ============================================================ [roam QD] hidden === */

/* The COVER.R8 window round the player (place / game frame, 1.2 km square), read by a worker thread: the first one at
 * the spawn (until it arrives nothing is hidden: the old rule), then a new one when the player is 300 m from the
 * centre, while the old window (still covering 300 m round the player: the spawn ring and every sight line of a hidden
 * test) stays in use until the new one is swapped in. Read on the sim thread it cost ticks of 118 and 1275 ms (a cold
 * file on a busy disk). */
static struct {
    GrRaster r; int ok, failed; double cx, cz;              /* the window in use */
    GrRaster nx; int nx_ok; double nx_cx, nx_cz;            /* the worker's result */
    char path[512];
    TD5_FpEnv fp;
    void *th; int busy;                                       /* busy: 1 while the worker runs, 2 when it is done */
    uint32_t ms; long reads;                                  /* the last read's wall time, reads done */
    long req_tick; int sync;                                  /* [YJ] sim tick of the request; 1 = swap at req + RT_COVER_SWAP_TICKS */
    long waits; uint32_t wait_ms_max;                         /* [YJ] swaps that had to wait for the worker, the longest wait */
} s_cov;

/* [round Y YJ item 1] The window is swapped in RT_COVER_SWAP_TICKS sim ticks after it was requested, waiting for the worker
 * at that tick when it is late, never "whenever the thread is done": that made the hidden test (and so every traffic and
 * cop spawn behind it) depend on wall-clock thread timing, and two runs of one roam-cops row with one exe and one config
 * diverged at sim tick 4 and ended PASS / FAIL (measured 2026-12-02). The first window is read on the sim thread at the
 * first traffic tick (once per session, 0..1300 ms cold); each later read runs on the worker and takes 50..1300 ms, the window
 * covers 300 m round the player either way, and 45 ticks is 1.5 s of game time. TD5RE_ROAM_TRAFFIC_COVER_SYNC=0 = the old
 * swap-when-done. */
#define RT_COVER_SWAP_TICKS 45L

static void rt_cover_read(GrRaster *out, int *ok, double cx, double cz)
{
    const double half = 600.0 * RT_M;
    const uint32_t t0 = td5_plat_time_ms();
    memset(out, 0, sizeof *out);
    *ok = gr_raster_read_window_game(s_cov.path, cx - half, cz - half, cx + half, cz + half, 2, out) && out->kind == 2 &&
          out->data && out->w > 0 && out->h > 0;
    if (!*ok) { if (out->data) free(out->data); memset(out, 0, sizeof *out); }
    s_cov.ms = td5_plat_time_ms() - t0;
}

static void rt_cover_thread(void *arg)
{
    (void)arg;
    td5_plat_fpenv_apply(&s_cov.fp);
    rt_cover_read(&s_cov.nx, &s_cov.nx_ok, s_cov.nx_cx, s_cov.nx_cz);
    __atomic_store_n(&s_cov.busy, 2, __ATOMIC_RELEASE);
}

static void rt_cover_free(void)
{
    if (s_cov.th) { td5_plat_thread_join(s_cov.th); s_cov.th = NULL; }
    if (s_cov.reads > 0)
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: COVER windows read %ld, swaps that waited for the worker %ld (longest %u ms)", s_cov.reads,
                  s_cov.waits, (unsigned)s_cov.wait_ms_max);
    if (s_cov.r.data) free(s_cov.r.data);
    if (s_cov.nx.data) free(s_cov.nx.data);
    memset(&s_cov, 0, sizeof s_cov);
}

static int rt_cover_at(double px, double pz)
{
    const GrRaster *r = &s_cov.r;
    int i, j;
    if (!s_cov.ok) return TD5_GEO_COVER_NONE;
    i = (int)floor((px - r->origin_x) / r->cell);
    j = (int)floor((pz - r->origin_z) / r->cell);
    if (i < 0 || j < 0 || i >= r->w || j >= r->h) return TD5_GEO_COVER_NONE;
    return ((const unsigned char *)r->data)[(size_t)j * (size_t)r->w + (size_t)i];
}

static void rt_cover_follow(double cx, double cz)
{
    const char *place = td5_roam_route_place();
    const long now = (long)g_td5.simulation_tick_counter;
    int swap;
    if (!T.hide_on || s_cov.failed || !place || !place[0]) return;
    if (!s_cov.th) swap = 0;
    else if (!s_cov.sync) swap = __atomic_load_n(&s_cov.busy, __ATOMIC_ACQUIRE) == 2;
    else swap = now - s_cov.req_tick >= RT_COVER_SWAP_TICKS;
    if (swap) {
        if (s_cov.sync && __atomic_load_n(&s_cov.busy, __ATOMIC_ACQUIRE) != 2) {
            const uint32_t w0 = td5_plat_time_ms();
            uint32_t w;
            td5_plat_thread_join(s_cov.th);
            w = td5_plat_time_ms() - w0;
            s_cov.waits++;
            if (w > s_cov.wait_ms_max) s_cov.wait_ms_max = w;
            if (s_cov.waits <= 3) TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: COVER window late at its swap tick %ld: waited %u ms for the worker", now, (unsigned)w);
        } else td5_plat_thread_join(s_cov.th);
        s_cov.th = NULL; s_cov.busy = 0; s_cov.reads++;
        if (s_cov.nx_ok) {
            if (s_cov.r.data) free(s_cov.r.data);
            s_cov.r = s_cov.nx; s_cov.cx = s_cov.nx_cx; s_cov.cz = s_cov.nx_cz; s_cov.ok = 1;
            memset(&s_cov.nx, 0, sizeof s_cov.nx);
            if (s_cov.reads <= 3) TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: COVER window %d x %d read in %u ms (worker)", s_cov.r.w, s_cov.r.h,
                                           (unsigned)s_cov.ms);
        } else if (!s_cov.ok) {
            s_cov.failed = 1;
            TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC: no COVER.R8 window for '%s': spawns in view stay refused", place);
            return;
        }
    }
    if (s_cov.th || (s_cov.ok && hypot(cx - s_cov.cx, cz - s_cov.cz) < 300.0 * RT_M)) return;
    if (!s_cov.path[0]) td5_geo_source_path(s_cov.path, sizeof s_cov.path, place, "COVER.R8");
    s_cov.nx_cx = cx; s_cov.nx_cz = cz; s_cov.nx_ok = 0;
    td5_plat_fpenv_capture(&s_cov.fp);
    if (s_cov.reads == 0 && !s_cov.ok) {
        s_cov.sync = td5_env_int("TD5RE_ROAM_TRAFFIC_COVER_SYNC", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: cover_sync: TD5RE_ROAM_TRAFFIC_COVER_SYNC=%d (1=the first COVER window read here, every "
                  "later one swapped in %ld sim ticks after its request; 0=when the worker is done)", s_cov.sync, RT_COVER_SWAP_TICKS);
        if (s_cov.sync) {
            /* the first window, on this (the session's first) traffic tick: no tick ever runs without it */
            rt_cover_read(&s_cov.r, &s_cov.ok, cx, cz);
            s_cov.reads++;
            if (!s_cov.ok) {
                s_cov.failed = 1;
                TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC: no COVER.R8 window for '%s': spawns in view stay refused", place);
                return;
            }
            s_cov.cx = cx; s_cov.cz = cz;
            TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: COVER window %d x %d read in %u ms (first, on the sim thread, tick %ld)", s_cov.r.w,
                      s_cov.r.h, (unsigned)s_cov.ms, now);
            return;
        }
    }
    s_cov.req_tick = now;
    s_cov.busy = 1;
    s_cov.th = td5_plat_thread_create(rt_cover_thread, NULL);
    if (!s_cov.th) { s_cov.busy = 0; s_cov.failed = 1; TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC: no COVER worker thread: spawns in view stay refused"); }
}

/* 1 when a built-up block hides the PLACE point (x, z) from the player's chase camera: the straight sight line crosses an
 * unbroken T.hide_m of ground that is off the drivable surface and built-up on COVER.R8. Height is ignored (the eye is
 * a few metres up, the buildings of a block are taller). Not resident or no cover: not hidden. */
static int rt_hidden_s(int slot, double x, double z)
{
    const TD5_Actor *p0 = td5_game_get_actor(slot);
    double ex, ez, d, yaw, run = 0.0;
    int n, i;
    if (!T.hide_on || !s_cov.ok || !p0 || !rt_place_of(p0, &ex, &ez)) return 0;
    yaw = (double)(p0->euler_accum.yaw >> 8 & 0xFFF) * (2.0 * RT_PI / 4096.0);
    ex -= sin(yaw) * T.eye_back_m * RT_M; ez -= cos(yaw) * T.eye_back_m * RT_M;
    d = hypot(x - ex, z - ez) / RT_M;
    if (d < T.hide_min_m) return 0;
    n = (int)(d / 2.0);
    for (i = 1; i < n; i++) {
        const double t = (double)i / (double)n;
        const double px = ex + (x - ex) * t, pz = ez + (z - ez) * t;
        int in = 0;
        if (rt_cover_at(px, pz) == TD5_GEO_COVER_BUILT && rt_locate(px, pz, 0, 0, &in, NULL) && !in) {
            run += d / (double)n;
            if (run >= T.hide_m) return 1;
        } else run = 0.0;
    }
    return 0;
}

/* [roam RA] every local human's pane: in view of ANY human; hidden = hidden from every human that has the point
 * in view (T.vis_m). The callers ask rt_hidden only for a point already in view. One human = slot 0, as before. */
static int rt_in_view(double px, double pz, double range_m)
{
    const int nh = td5_roam_humans();
    int h;
    for (h = 0; h < nh; h++) if (rt_in_view_s(h, px, pz, range_m)) return 1;
    return 0;
}

static int rt_hidden(double x, double z)
{
    const int nh = td5_roam_humans();
    int h;
    if (nh <= 1) return rt_hidden_s(0, x, z);
    for (h = 0; h < nh; h++)
        if (rt_in_view_s(h, x, z, T.vis_m) && !rt_hidden_s(h, x, z)) return 0;
    return 1;
}


/* ============================================================ spawn =============== */

static int rt_clear_of_actors(double px, double pz, double r_m, int self)
{
    int j, total = td5_game_get_total_actor_count();
    for (j = 0; j < total; j++) {
        const TD5_Actor *b;
        double bx, bz;
        if (j == self) continue;
        if (j < T.base && td5_game_get_slot_state(j) == 3) continue;
        if (j >= T.base && td5_roam_traffic_parked(j) == 1) continue;
        b = td5_game_get_actor(j);
        if (!b || !rt_place_of(b, &bx, &bz)) continue;
        if (hypot(bx - px, bz - pz) < r_m * RT_M) return 0;
    }
    return 1;
}

static double rt_class_speed(int klass)
{
    double kmh;
    switch (klass) {
    case 9: kmh = 60.0; break;          /* motorway    */
    case 8: kmh = 52.0; break;          /* trunk       */
    case 7: kmh = 46.0; break;          /* primary     */
    case 6: kmh = 42.0; break;          /* secondary   */
    case 5: kmh = 38.0; break;          /* tertiary    */
    case 4: case 3: kmh = 32.0; break;  /* unclassified / residential */
    default: kmh = 20.0; break;         /* living / service / unknown */
    }
    return kmh / 3.6 * T.speed_pct;
}

/* [roam LG] the cruise speed of a street: from its posted limit where OSM tags one, else the class table */
static double rt_edge_speed(const TD5_RouteGEdge *E)
{
    if (T.limit_pct > 0.0 && E->maxspeed > 0) {
        return rt_clamp((double)E->maxspeed * T.limit_pct, 12.0, T.vmax_kmh) / 3.6 * T.speed_pct;
    }
    return rt_class_speed(E->klass);
}

static void rt_place_actor(RtCar *c, TD5_Actor *a, double px, double pz, int yaw12, double v)
{
    int32_t ox, oz;
    const double y = (double)(yaw12 & 0xFFF) * (2.0 * RT_PI / 4096.0);
    const double vu = v * RT_M / RT_HZ * 256.0;
    td5_roam_world_origin(&ox, &oz);
    a->world_pos.x = FP_SCALE((int32_t)floor(px - ox + 0.5));
    a->world_pos.y = (int32_t)0xC0000000;
    a->world_pos.z = FP_SCALE((int32_t)floor(pz - oz + 0.5));
    a->slot_index = (uint8_t)c->slot;
    memset(&a->tire_track_emitter_FL, 0xFF, 4);
    a->euler_accum.yaw = FP_SCALE(yaw12 & 0xFFF);
    td5_roam_physics_forget_slot(c->slot);
    td5_ai_clear_actor_broken_down(c->slot);   /* a wreck flag left by the slot's last car (hard V2V) */
    a->airborne_frame_counter = 0;
    /* The racer reset (td5_physics_reset_actor_state) runs the RACER pose integrator, whose state leaked
     * into the next racer's tick: a one-tick 1.7 m drop of the player's wheels on the tick a traffic car
     * spawned (F8 soak, ROAM_WHEEL_UNDER). Traffic needs only its dynamics zeroed: the traffic pose
     * (integrate_traffic_pose) sets y, angles and the matrix from the ground on the next physics tick. */
    a->surface_contact_flags = 0;
    a->vehicle_mode = 0;
    a->angular_velocity_roll = a->angular_velocity_yaw = a->angular_velocity_pitch = 0;
    a->linear_velocity_x = a->linear_velocity_y = a->linear_velocity_z = 0;
    a->frame_counter = 0;
    a->wheel_contact_bitmask = 0;
    {
        int q, in = 0;
        int32_t gy = 0;
        for (q = 0; q < 4; q++) { a->wheel_suspension_pos[q] = 0; a->wheel_spring_dv[q] = 0; a->wheel_load_accum[q] = 0; }
        if (rt_locate(px, pz, 0, 0, &in, &gy)) a->world_pos.y = gy;
    }
    a->display_angles.roll = 0; a->euler_accum.roll = 0;
    a->display_angles.pitch = 0; a->euler_accum.pitch = 0;
    a->display_angles.yaw = (int16_t)FP_TRUNC(a->euler_accum.yaw);
    a->render_pos.x = (float)a->world_pos.x * (1.0f / 256.0f);
    a->render_pos.y = (float)a->world_pos.y * (1.0f / 256.0f);
    a->render_pos.z = (float)a->world_pos.z * (1.0f / 256.0f);
    a->track_span_raw = -1;
    a->track_span_normalized = -1;
    a->track_span_accumulated = -1;
    a->track_span_high_water = -1;
    a->track_sub_lane_index = 0;
    a->vehicle_mode = 0;
    td5_roam_set_slot_edge(c->slot, 0);
    a->linear_velocity_x = (int32_t)(sin(y) * vu);
    a->linear_velocity_z = (int32_t)(cos(y) * vu);
    a->steering_command = 0;
    a->encounter_steering_cmd = 0;
    a->brake_flag = 0; a->handbrake_flag = 0;
}

/* Try once to put a parked car on the road round anchor (ax, az). 1 when placed. */
static int rt_try_spawn(double ax, double az, const double *anx, const double *anz, int nanch)
{
    RtCar *c = NULL;
    TD5_Actor *a;
    TD5_RouteGEdge E;
    double th, r, px, pz, along, dm, s, x, z, tx, tz, v;
    int i, e, d, k, inside = 0, ok, hid;
    for (i = 0; i < T.pool; i++) if (T.car[i].state == RT_PARKED) { c = &T.car[i]; break; }
    T.tries++;
    if (!c) { T.rej[RJ_NOCAR]++; return 0; }
    th = rt_unit(&T.rng) * 2.0 * RT_PI;
    r = (T.r_spawn_min + rt_unit(&T.rng) * (T.r_spawn_max - T.r_spawn_min)) * RT_M;
    if (T.lead_pct > 0.0 && rt_unit(&T.rng) < T.lead_pct) {
        /* [roam QD] aimed ahead of the player (slot 0's heading): th is the angle of (cos, sin) = (x, z).
         * [roam RA] a human anchor's own heading (slot 0 for the others, as before) */
        const TD5_Actor *p0 = td5_game_get_actor(s_rt_spawn_anchor < td5_roam_humans() ? s_rt_spawn_anchor : 0);
        if (p0) {
            const double yaw = (double)(p0->euler_accum.yaw >> 8 & 0xFFF) * (2.0 * RT_PI / 4096.0);
            th = atan2(cos(yaw), sin(yaw)) + (th / RT_PI - 1.0) * T.lead_deg * (RT_PI / 180.0);
        }
    }
    px = ax + cos(th) * r; pz = az + sin(th) * r;
    if (!td5_roam_route_graph_snap_edge(px, pz, 60.0, &e, &along, &dm)) { T.rej[RJ_SNAP]++; return 0; }
    if (!rt_edge(e, &E) || E.plen < 42.0 * RT_M) { T.rej[RJ_SHORT]++; return 0; }
    if (E.klass <= 2 && rt_unit(&T.rng) < 0.8) { T.rej[RJ_SERVICE]++; return 0; }      /* service / living: few cars */
    if (E.flags & 0x03) { T.rej[RJ_DECK]++; return 0; }                             /* not on a deck or in a bore */
    if (rt_ow(&E) > 0) d = 0;
    else if (rt_ow(&E) < 0) d = 1;
    else d = (rt_lcg(&T.rng) & 1) ? 1 : 0;
    s = d == 0 ? along : E.plen - along;
    if (s < 6.0 * RT_M || s > E.plen - 35.0 * RT_M) { T.rej[RJ_ENDS]++; return 0; }  /* clear of the junctions (and of a stop line) */
    k = (int)(rt_lcg(&T.rng) % (uint32_t)rt_dir_lanes(&E));
    rt_edge_pt(&E, d, s, rt_lane_off(&E, k), &x, &z, &tx, &tz);
    if (T.bend_speed) {
        /* [round H HC item 1] on the inside of a sharp vertex the segment-normal offset folds back: the spawn point is not on
         * its own lane line (edge 970, d=1, s=237.6: spawned 3.6 m off it and removed as LOST on its first tick) */
        double lat = 0.0;
        rt_edge_proj(&E, d, s, x, z, &lat);
        if (fabs(lat - rt_lane_off(&E, k)) > 0.5 * RT_M) { T.rej[RJ_BEND]++; return 0; }
    }
    /* far enough from EVERY anchor (no car pops up next to a racer) */
    for (i = 0; i < nanch; i++)
        if (hypot(x - anx[i], z - anz[i]) < T.r_spawn_min * 0.8 * RT_M) { T.rej[RJ_ANCHOR]++; return 0; }
    hid = 0;
    if (T.visgate && rt_in_view(x, z, T.vis_m)) {
        /* [HG] never appear in front of the camera, [roam QD] unless a built-up block hides the spot */
        if (!rt_hidden(x, z)) { T.pop_spawn_rej++; T.rej[RJ_VIEW]++; return 0; }
        hid = 1;
    }
    ok = rt_locate(x, z, 0, 0, &inside, NULL);
    if (!ok || !inside) { T.rej[RJ_OFFROAD]++; return 0; }
    {   /* not under (or on) a deck: one road surface at this point, so the spawn height is the right one */
        TD5_RoamCand cand[4];
        int32_t ox, oz;
        const TD5_RoamResident *rs = td5_roam_resident();
        td5_roam_world_origin(&ox, &oz);
        int nc, q;
        if (!rs) return 0;
        nc = td5_roam_collect(rs, (int32_t)floor((x - ox) * 256.0 + 0.5), (int32_t)floor((z - oz) * 256.0 + 0.5), cand, 4);
        for (q = 1; q < nc; q++)
            if (abs(cand[q].h - cand[0].h) > 2 * 430 * 256) { T.rej[RJ_STACK]++; return 0; }
    }
    {   /* the body corners on the road too */
        const double rx = tz, rz = -tx;
        int q;
        for (q = 0; q < 4; q++) {
            const double l = (q & 1) ? 2.2 : -2.2, w = (q & 2) ? 0.95 : -0.95;
            if (!rt_locate(x + (tx * l + rx * w) * RT_M, z + (tz * l + rz * w) * RT_M, 0, 0, &inside, NULL) || !inside) { T.rej[RJ_CORNERS]++; return 0; }
        }
    }
    if (!rt_clear_of_actors(x, z, 14.0, c->slot)) { T.rej[RJ_ACTOR]++; return 0; }
    a = td5_game_get_actor(c->slot);
    if (!a) return 0;
    memset(&c->e, 0, sizeof *c - offsetof(RtCar, e));
    c->rng = 0x9E3779B9u ^ ((uint32_t)c->slot * 2654435761u) ^ (uint32_t)(T.spawn_count * 40503u);
    rt_lcg(&c->rng);
    c->seg = RT_SEG_EDGE;
    c->e = e; c->d = d; c->k = k; c->s = s;
    c->off = c->off_t = rt_lane_off(&E, k);
    c->v_class = rt_edge_speed(&E) * (0.9 + 0.2 * rt_unit(&c->rng));
    if (T.limit_pct > 0.0 && E.maxspeed > 0) T.st.limit_edges++;
    c->born = (long)g_td5.simulation_tick_counter;
    c->last_contact = -100000;
    {
        int in = 0;
        int32_t gy = 0;
        rt_locate(x, z, 0, 0, &in, &gy);
        c->probe_y = gy + 430 * 256 * 9 / 10;      /* about where the traffic pose puts the body */
    }
    rt_plan_next(c);
    v = c->v_class * 0.8;
    rt_place_actor(c, a, x, z, rt_angle_of(tx, tz), v);
    c->state = RT_LIVE;
    c->alpha = 0; c->fade = 1;
    c->fstep = 255 / RT_FADE_TICKS;
    if (hid) T.hid_spawns++;
    else if (rt_in_view(x, z, RT_POP_M)) {
        T.pop_spawn++;
        if (T.pop_log_n++ < 40) TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_POP spawn slot %d in view (gate %d)", c->slot, T.visgate);
    }
    T.spawn_count++;
    T.st.spawns++;
    T.rej[RJ_OK]++;
    return 1;
}

static void rt_despawn(RtCar *c, int why)
{
    int seen = 0;
    if (c->state != RT_LIVE || c->fade < 0) return;
    {   /* [HG] a car in view is not removed for a soft reason: hold it until it leaves the view cone (or RT_DEFER_TICKS) */
        const TD5_Actor *a = td5_game_get_actor(c->slot);
        double x, z;
        if (a && rt_place_of(a, &x, &z)) {
            /* only a car that is merely out of range is held: a stuck / dead-end / wreck / off-road car is the obstacle itself,
             * keeping it blocks the lane (and the scripted drivers) for RT_DEFER_TICKS, so it leaves with the slow fade instead */
            const int soft = why == RT_WHY_FAR;
            const int hidden = rt_in_view(x, z, T.vis_m) && rt_hidden(x, z);   /* [roam QD] behind a block: not seen */
            if (hidden) T.hid_despawns++;
            if (!hidden && rt_in_view(x, z, T.vis_m)) {
                if (T.visgate && soft && c->defer_t < RT_DEFER_TICKS) { c->defer_t++; T.pop_despawn_held++; return; }
                seen = 1;
            }
            if (!hidden && rt_in_view(x, z, RT_POP_M)) {
                T.pop_despawn++;
                if (T.pop_log_n++ < 40) TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_POP despawn slot %d why %d in view (gate %d)", c->slot, why, T.visgate);
            }
        }
    }
    c->fstep = (T.visgate && seen && why == RT_WHY_FAR) ? 255 / RT_FADE_SLOW : 255 / RT_FADE_TICKS;
    if (c->fstep < 255 / RT_FADE_TICKS) T.pop_slow_fade++;
    c->fade = -1;
    c->why_out = why;
    T.st.despawns++;
    switch (why) {
    case RT_WHY_FAR: T.st.despawn_far++; break;
    case RT_WHY_DEAD: T.st.despawn_dead_end++; break;
    case RT_WHY_STUCK: T.st.despawn_stuck++; break;
    case RT_WHY_HOLD: T.st.despawn_hold++; break;
    case RT_WHY_OFF: T.st.despawn_off++; break;
    case RT_WHY_UNRES: T.st.despawn_unres++; break;
    case RT_WHY_LOST: T.st.despawn_lost++; break;
    case RT_WHY_WRECK: T.st.despawn_wreck++; break;
    default: break;
    }
}

/* ============================================================ the driver ========== */

/* move the path position to the car: projection on an edge, distance travelled on a connector */
static void rt_track(RtCar *c, const TD5_Actor *a, double x, double z)
{
    TD5_RouteGEdge E;
    int guard;
    for (guard = 0; guard < 4; guard++) {
        if (c->seg == RT_SEG_EDGE) {
            double lat;
            if (!rt_edge(c->e, &E)) return;
            c->s = rt_edge_proj(&E, c->d, c->s, x, z, &lat);
            c->lat_m = (lat - c->off) / RT_M;
            if (c->s < E.plen - 0.25 * RT_M) return;
            if (c->ne < 0) return;               /* dead end: the caller despawns */
            /* the stop line is crossed: the junction is entered */
            if (c->sig_g >= 0) {
                const double ss = (double)g_td5.simulation_tick_counter / RT_HZ;
                const int ph = td5_geo_signal_phase_at(ss, c->sig_g);
                T.st.sig_cross++;
                if (ph == 0) {
                    T.st.red_violations++;
                    if (T.st.red_violations <= 20)
                        TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_RED slot %d crossed the stop line on red at node %d (group %d, %.1f km/h) "
                                  "committed=%d %ld ticks ago (phase %d, at arrival %d, t_arr %.2f s, d_stop %.2f m, %.1f km/h) stop_req=%d "
                                  "decided %ld ticks ago at d_stop %.2f m %.1f km/h phase %d",
                                  c->slot, c->node, c->sig_g, rt_speed_ms(a) * 3.6, c->committed,
                                  (long)g_td5.simulation_tick_counter - c->commit_tick, c->commit_ph, c->commit_pa, c->commit_tarr,
                                  c->commit_dstop, c->commit_v * 3.6, c->stop_req, (long)g_td5.simulation_tick_counter - c->sr_tick,
                                  c->sr_d, c->sr_v * 3.6, c->sr_ph);
                }
            }
            T.st.turns[c->turn + 1]++;
            c->seg = RT_SEG_CONN;
            c->s = 0.0;
            if (c->clen < 0.3 * RT_M) c->s = c->clen;   /* a JOIN: no connector */
        }
        if (c->seg == RT_SEG_CONN) {
            double bx, bz, tx, tz, f;
            if (c->clen > 0.0 && c->s < c->clen) {
                rt_bez((const double (*)[2])c->bz, c->s / c->clen, &bx, &bz, &tx, &tz);
                f = (x - bx) * tx + (z - bz) * tz;          /* along the connector */
                c->s = rt_clamp(c->s + f, c->s, c->clen);
                c->lat_m = ((x - bx) * tz - (z - bz) * tx) / RT_M;
                if (c->s < c->clen - 0.25 * RT_M) return;
            }
            /* onto the next edge */
            c->seg = RT_SEG_EDGE;
            c->e = c->ne; c->d = c->nd; c->k = c->nk;
            c->dead_s = 0.0;   /* [YJ 3b] a new edge: its dead end (if any) is found again */
            if (!rt_edge(c->e, &E)) return;
            c->off_t = c->off_n;     /* [roam QD] the connector's end: the lane, fitted (rt_lane_off with LANE_FIT=0) */
            c->off = c->off_t;
            c->s = 0.0;
            c->v_class = rt_edge_speed(&E) * (0.9 + 0.2 * rt_unit(&c->rng));
            if (T.limit_pct > 0.0 && E.maxspeed > 0) T.st.limit_edges++;
            c->probe_y = a->world_pos.y;
            rt_plan_next(c);
            c->s = rt_edge_proj(&E, c->d, 0.0, x, z, NULL);
            if (c->s > E.plen - 0.25 * RT_M && c->ne >= 0) continue;   /* a very short piece */
            return;
        }
    }
}

/* cars ahead: the speed this car may drive (m/s); *obstacle = something in the way, close */
static double rt_gap_cap(const RtCar *c, const TD5_Actor *a, double x, double z, double v, int *obstacle, int *still_obst)
{
    const int heading = ((int)a->euler_accum.yaw >> 8) & 0xFFF;
    const double hy = (double)heading * (2.0 * RT_PI / 4096.0);
    const double fx = sin(hy), fz = cos(hy), rx = fz, rz = -fx;
    double cap = 1e9;
    int j, total = td5_game_get_total_actor_count();
    *obstacle = 0;
    *still_obst = 0;
    for (j = 0; j < total; j++) {
        const TD5_Actor *b;
        double bx, bz, f, l, vb;
        int bh, dh;
        if (j == c->slot) continue;
        if (j < T.base && td5_game_get_slot_state(j) == 3) continue;
        if (j >= T.base && td5_roam_traffic_parked(j) == 1) continue;
        b = td5_game_get_actor(j);
        if (!b || !rt_place_of(b, &bx, &bz)) continue;
        f = ((bx - x) * fx + (bz - z) * fz) / RT_M;
        if (f <= 0.3 || f > 10.0 + v * 1.8) continue;
        l = ((bx - x) * rx + (bz - z) * rz) / RT_M;
        if (fabs(l) > 2.0) continue;
        vb = ((double)b->linear_velocity_x * fx + (double)b->linear_velocity_z * fz) / 256.0 * RT_HZ / RT_M;
        bh = ((int)b->euler_accum.yaw >> 8) & 0xFFF;
        dh = abs(rt_ang12(bh - heading));
        if (dh < 0x300 && fabs(l) < 1.7) {
            /* following: hold ~7.5 m centre to centre at rest, more with speed */
            const double gap = f - (7.0 + 0.6 * (vb > 0.0 ? vb : 0.0));
            const double cv = (vb > 0.0 ? vb : 0.0) + (gap > 0.0 ? gap * 0.5 : gap * 1.2);
            if (cv < cap) cap = cv;
        } else if (fabs(l) < T.onc_w && f < 5.5 + v * 1.0) {
            /* crossing / oncoming in my lane, close: stop short of it */
            const double cv = (f - 5.0) * 0.8;
            if (cv < cap) cap = cv;
            *obstacle = 1;
            if (rt_speed_ms(b) < 1.0) *still_obst = 1;   /* [round H HC] it is not moving out of the way either */
        }
    }
    return cap;
}

/* crude yield at an unsignalised junction: wait while another car is inside the junction, or while a
 * car that arrived first waits at another arm. 1 = may go. */
static int rt_may_enter(RtCar *c, double x, double z, double d_stop_m)
{
    TD5_RouteGNode N;
    double rj;
    int j, total = td5_game_get_total_actor_count();
    const long tick = (long)g_td5.simulation_tick_counter;
    if (!td5_roam_route_graph_node_view(c->node, &N) || N.ninc < 3) return 1;
    rj = hypot(N.x - x, N.z - z) / RT_M - d_stop_m;      /* the stop line's distance from the centre */
    if (rj < 8.0) rj = 8.0;
    if (rj > 25.0) rj = 25.0;
    for (j = 0; j < total; j++) {
        const TD5_Actor *b;
        double bx, bz, vb;
        const RtCar *o;
        if (j == c->slot) continue;
        if (j < T.base && td5_game_get_slot_state(j) == 3) continue;
        if (j >= T.base && td5_roam_traffic_parked(j) == 1) continue;
        b = td5_game_get_actor(j);
        if (!b || !rt_place_of(b, &bx, &bz)) continue;
        if (hypot(bx - N.x, bz - N.z) / RT_M > rj + 1.0) continue;
        /* [roam QD] waited long: only a car inside the junction itself holds me */
        if (T.yield_relax_ticks > 0 && tick - c->wait_since > T.yield_relax_ticks && hypot(bx - N.x, bz - N.z) / RT_M > 9.0) continue;
        o = rt_car_of(j);
        vb = rt_speed_ms(b);
        if (o && o->seg == RT_SEG_EDGE && o->node == c->node && o->waiting) {
            /* another arm's car waits at the line: first come first served (ties by slot) */
            if (o->e == c->e) continue;
            if (o->wait_since < c->wait_since || (o->wait_since == c->wait_since && o->slot < c->slot)) {
                if (tick - c->wait_since < 150) return 0;   /* 5 s: then only the lowest slot holds */
                if (o->slot < c->slot) return 0;
            }
            continue;
        }
        if (o && o->seg == RT_SEG_EDGE && o->e == c->e && o->d == c->d) continue;   /* the queue behind / in front of me */
        if (vb > 0.5 || !o) {
            /* something moving inside the junction (or a racer standing in it) */
            if (tick - c->wait_since > 240 && vb <= 0.5) continue;              /* 8 s: a parked racer does not hold forever */
            return 0;
        }
    }
    return 1;
}

/* [round H HC item 1, BEND_SPEED] The speed edge E (travel d) allows NOW for its bends between travel s and the braking
 * horizon: at every 2 m sample the radius through the points 5 m before / at / 5 m after it (R = 5 / (2 sin(phi / 2)),
 * phi the turn between the two chords), less the lane offset (the inside lane is the tighter), floor 3 m; the bend's speed
 * sqrt(a_lat R) (floor 3.5 m/s, the connector floor), reached from here at a_brake. *a_req gets the deceleration it needs. */
static double rt_bend_speed(const TD5_RouteGEdge *E, int d, double s, double off, double v, double *a_req)
{
    const double c5 = 5.0 * RT_M;
    const double horizon = rt_clamp(v * v / (2.0 * T.a_brake) + 10.0, 15.0, 80.0) * RT_M;
    double ss, vmin = 1e9;
    for (ss = s + 2.0 * RT_M; ss <= s + horizon && ss <= E->plen; ss += 2.0 * RT_M) {
        double x0, z0, x1, z1, x2, z2, ax, az, bx, bz, la, lb, cs, phi, R, vb, dist;
        if (ss - c5 < 0.0 || ss + c5 > E->plen) continue;
        rt_edge_pt(E, d, ss - c5, 0.0, &x0, &z0, NULL, NULL);
        rt_edge_pt(E, d, ss, 0.0, &x1, &z1, NULL, NULL);
        rt_edge_pt(E, d, ss + c5, 0.0, &x2, &z2, NULL, NULL);
        ax = x1 - x0; az = z1 - z0; bx = x2 - x1; bz = z2 - z1;
        la = sqrt(ax * ax + az * az); lb = sqrt(bx * bx + bz * bz);
        if (la < 1.0 || lb < 1.0) continue;
        cs = rt_clamp((ax * bx + az * bz) / (la * lb), -1.0, 1.0);
        phi = acos(cs);
        if (phi < 0.12) continue;                             /* under ~7 deg per 5 m: R > 40 m, not a bend that limits */
        R = 0.5 * (la + lb) / RT_M / (2.0 * sin(0.5 * phi)) - fabs(off) / RT_M;
        if (R < 3.0) R = 3.0;
        vb = sqrt(T.a_lat * R);
        if (vb < 3.5) vb = 3.5;
        dist = (ss - c5 - s) / RT_M;                          /* the bend starts at the first chord */
        if (dist < 0.0) dist = 0.0;
        if (sqrt(vb * vb + 2.0 * T.a_brake * dist) < vmin) vmin = sqrt(vb * vb + 2.0 * T.a_brake * dist);
        if (v > vb) {
            const double ar = (vb * vb - v * v) / (2.0 * (dist > 0.5 ? dist : 0.5));
            if (ar < *a_req) *a_req = ar;
        }
    }
    return vmin;
}

#ifndef TD5RE_RELEASE
/* [round H HC] DEV: the surface across a car's edge along its whole length, once per edge (2 m steps, at the car's y) */
static void rt_diag_profile_e(int e, int d, int k, int32_t y)
{
    TD5_RouteGEdge E;
    int q;
    if (!T.diag || !rt_edge(e, &E)) return;
    {   /* the surface across the edge along its whole length, once per edge (2 m steps, at the car's y) */
            static int done_e[24], nd;
            int seen = 0, k2;
            double ss;
            for (k2 = 0; k2 < nd; k2++) if (done_e[k2] == e) seen = 1;
            if (!seen && nd < 24) {
                done_e[nd++] = e;
                for (ss = 0.0; ss <= E.plen; ss += 2.0 * RT_M) {
                    char pr[96];
                    for (q = 0; q <= 80; q++) {
                        const double lat = (-10.0 + 0.25 * q) * RT_M;
                        double px, pz;
                        int in = 0, ok;
                        rt_edge_pt(&E, d, ss, lat, &px, &pz, NULL, NULL);
                        ok = rt_locate(px, pz, y, 0, &in, NULL);
                        pr[q] = !ok ? ' ' : (in ? '#' : '.');
                        if (fabs(lat) < 0.125 * RT_M) pr[q] = in ? '|' : '!';
                        else if (fabs(lat - rt_lane_off(&E, k)) < 0.125 * RT_M) pr[q] = in ? 'L' : 'l';
                    }
                    pr[81] = 0;
                    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG   prof e%d d%d s=%5.1f [%s]", e, d, ss / RT_M, pr);
                }
            }
        }
}
static void rt_diag_profile(const RtCar *c, const TD5_Actor *a)
{
    if (c->seg == RT_SEG_EDGE) rt_diag_profile_e(c->e, c->d, c->k, a->world_pos.y);
}
#endif
#ifndef TD5RE_RELEASE
/* [round H HC] DEV (TD5RE_ROAM_TRAFFIC_DIAG=1, log only, no state): what is around a car that is off the surface or lost --
 * a lateral scan of the surface across its edge at its s (-10 .. +10 m, 0.25 m steps; '#' inside, '.' resident but off,
 * ' ' unresolved; '|' marks the centre line, 'L' the lane line), at the car's y and with no y, and the nearest actors. */
static void rt_diag_probe(const RtCar *c, const TD5_Actor *a, const char *why)
{
    TD5_RouteGEdge E;
    char row[2][96];
    double x, z;
    int r, q, j, total;
    if (!T.diag || T.diag_n >= 60) return;
    T.diag_n++;
    rt_place_of(a, &x, &z);
    if (c->seg == RT_SEG_EDGE && rt_edge(c->e, &E)) {
        for (r = 0; r < 2; r++) {
            for (q = 0; q <= 80; q++) {
                const double lat = (-10.0 + 0.25 * q) * RT_M;
                double px, pz;
                int in = 0, ok;
                rt_edge_pt(&E, c->d, c->s, lat, &px, &pz, NULL, NULL);
                ok = rt_locate(px, pz, a->world_pos.y, r == 0, &in, NULL);
                row[r][q] = !ok ? ' ' : (in ? '#' : '.');
                if (fabs(lat) < 0.125 * RT_M) row[r][q] = in ? '|' : '!';
                else if (fabs(lat - c->off) < 0.125 * RT_M) row[r][q] = in ? 'L' : 'l';
            }
            row[r][81] = 0;
        }
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG %s slot %d edge %d d=%d k=%d s=%.1f/%.1f m lanes %d ow %d lane_off %.2f off %.2f offt %.2f lat %.2f "
                  "y %d klass %d", why, c->slot, c->e, c->d, c->k, c->s / RT_M, E.plen / RT_M, E.lanes, rt_ow(&E), rt_lane_off(&E, c->k) / RT_M,
                  c->off / RT_M, c->off_t / RT_M, c->lat_m, (int)a->world_pos.y, E.klass);
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG   y  [%s]", row[0]);
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG   noy[%s]", row[1]);
        rt_diag_profile(c, a);
        {   /* the polyline vertices within 12 m of the car (node0 order): a short / backward segment flips the lane side */
            const double a0 = c->d == 0 ? c->s : E.plen - c->s;
            int j2;
            for (j2 = 0; j2 + 1 < E.npt; j2++) {
                if (E.cum[j2 + 1] < a0 - 12.0 * RT_M || E.cum[j2] > a0 + 12.0 * RT_M) continue;
                TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG   seg %d cum %.2f m (%.0f,%.0f)->(%.0f,%.0f) len %.2f m dir %.3f,%.3f", j2, E.cum[j2] / RT_M,
                          (double)E.pt[2 * j2], (double)E.pt[2 * j2 + 1], (double)E.pt[2 * j2 + 2], (double)E.pt[2 * j2 + 3],
                          (E.cum[j2 + 1] - E.cum[j2]) / RT_M,
                          ((double)E.pt[2 * j2 + 2] - E.pt[2 * j2]) / (E.cum[j2 + 1] - E.cum[j2] > 0 ? E.cum[j2 + 1] - E.cum[j2] : 1),
                          ((double)E.pt[2 * j2 + 3] - E.pt[2 * j2 + 1]) / (E.cum[j2 + 1] - E.cum[j2] > 0 ? E.cum[j2 + 1] - E.cum[j2] : 1));
            }
        }
    } else {
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG %s slot %d seg=%s edge %d -> %d s=%.1f/%.1f m lat %.2f off_n %.2f", why, c->slot,
                  c->seg == RT_SEG_EDGE ? "edge" : "conn", c->e, c->ne, c->s / RT_M, c->clen / RT_M, c->lat_m, c->off_n / RT_M);
    }
    total = td5_game_get_total_actor_count();
    for (j = 0; j < total; j++) {
        const TD5_Actor *b;
        double bx, bz, dd;
        if (j == c->slot) continue;
        if (j >= T.base && td5_roam_traffic_parked(j) == 1) continue;
        b = td5_game_get_actor(j);
        if (!b || !rt_place_of(b, &bx, &bz)) continue;
        dd = hypot(bx - x, bz - z) / RT_M;
        if (dd < 12.0)
            TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG   near slot %d (%s) %.1f m, %.1f km/h, yaw diff %d", j, j >= T.base ? "traffic" : "racer", dd,
                      rt_speed_ms(b) * 3.6, rt_ang12((((int)b->euler_accum.yaw >> 8) & 0xFFF) - (((int)a->euler_accum.yaw >> 8) & 0xFFF)));
    }
}
#else
#define rt_diag_probe(c, a, why) ((void)0)
#endif

static void rt_drive(RtCar *c, TD5_Actor *a)
{
    TD5_RouteGEdge E;
    const long tick = (long)g_td5.simulation_tick_counter;
    double x, z, v, vt, L, ax, az, atx, atz, dx, dz, dl, alpha, delta, cap;
    double a_req = 1e9;          /* the deceleration a constraint ahead needs NOW (feed-forward), m/s2 */
    double d_end_now = 1e9;
    int32_t steer_t;
    int heading, herr, obstacle = 0, still_obst = 0, brake = 0;
    double thr;

    rt_place_of(a, &x, &z);
    v = rt_speed_ms(a);
    if (v * 3.6 > T.st.max_kmh) T.st.max_kmh = v * 3.6;
    if (td5_ai_actor_is_broken_down(c->slot)) {
        /* a wreck (a hard hit, the normal TD5 traffic rule): it stands, smoking, and is taken away after 8 s */
        a->steering_command = 0;
        a->encounter_steering_cmd = 0;
        a->brake_flag = 1;
        if (++c->wreck_t == 1) T.st.wrecks++;
        if (c->wreck_t > 240 && c->fade >= 0) rt_despawn(c, RT_WHY_WRECK);
        c->still_t = 0; c->off_t_ticks = 0; c->lost_t = 0;
        return;
    }
    rt_track(c, a, x, z);
    if (!rt_edge(c->seg == RT_SEG_EDGE ? c->e : (c->ne >= 0 ? c->ne : c->e), &E)) { rt_despawn(c, RT_WHY_DEAD); return; }
    c->holding = 0;
    c->hold_why = 0;

    /* ---- target speed ---- */
    vt = c->v_class;
    if (c->seg == RT_SEG_EDGE) {
        TD5_RouteGEdge C;
        const int have_c = rt_edge(c->e, &C);
        double d_end = have_c ? (C.plen - c->s) / RT_M : 0.0;
        d_end_now = d_end;
        if (c->ne < 0) {
            /* a dead end: slow down, then the car is removed at the end */
            if (T.dead_surface && have_c) {
                /* [round Y YJ item 3b] The street's surface can stop short of its end node (measured 2026-12-02,
                 * roam-traffic: 3-lane one-ways whose ribbon ends 6 .. 9.6 m before the node of a dead end, every
                 * way on leaving the patch), and a car aiming for the node rolled off the paved end and stood there
                 * past RT_OFF_TICKS (ROAM_TRAFFIC_OFF at s = 115.1 m, the FAIL of the row). The end is the last
                 * point on the car's lane line, scanned back from the node in 0.5 m steps (40 m at most), that is
                 * on the surface; found once its tile is resident, then kept. */
                if (c->dead_s <= 0.0 && d_end < 60.0) {
                    double ss;
                    int any = 0;
                    for (ss = C.plen; ss > C.plen - 40.0 * RT_M && ss > c->s; ss -= 0.5 * RT_M) {
                        double px, pz;
                        int in = 0;
                        rt_edge_pt(&C, c->d, ss, c->off_t, &px, &pz, NULL, NULL);
                        if (!rt_locate(px, pz, c->probe_y, 1, &in, NULL)) continue;
                        any = 1;
                        if (in) { c->dead_s = ss; break; }
                    }
                    if (c->dead_s > 0.0 && C.plen - c->dead_s > 1.0 * RT_M) {
                        T.dead_short++;
                        if (T.dead_short <= 10)
                            TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DEAD_END slot %d edge %d: the surface ends %.1f m before the end node on lane %d",
                                      c->slot, c->e, (C.plen - c->dead_s) / RT_M, c->k);
                    }
                    if (c->dead_s <= 0.0 && any) c->dead_s = c->s;   /* resident, never on the surface: stop here */
                }
                if (c->dead_s > 0.0) d_end = (c->dead_s - c->s) / RT_M;
            }
            vt = rt_clamp(sqrt(2.0 * T.a_brake * (d_end > 0.0 ? d_end : 0.0)), 0.0, vt);
            if (v > 0.2) { const double ar = -v * v / (2.0 * (d_end > 2.3 ? d_end - 2.0 : 0.3)); if (ar < a_req) a_req = ar; }
            if (d_end < 4.0) rt_despawn(c, RT_WHY_DEAD);
        } else {
            const double d_stop = d_end - RT_STOP_BACK_M;
            int must_stop = 0;
            /* the connector's own speed */
            {
                const double vc = sqrt(c->v_conn * c->v_conn + 2.0 * T.a_brake * (d_end > 0.0 ? d_end : 0.0));
                if (vc < vt) vt = vc;
                if (v > c->v_conn) {
                    const double ar = (c->v_conn * c->v_conn - v * v) / (2.0 * (d_end > 0.5 ? d_end : 0.5));
                    if (ar < a_req) a_req = ar;
                }
            }
            if (!c->committed) {
                if (c->sig_g >= 0 && d_end < 70.0) {
                    /* the lamp when the car reaches the line: go only on green, or on the amber that follows
                     * green; stop for red and for the amber before green. A stop it cannot make any more
                     * (past 6 m/s2) is not tried: it goes on. */
                    const double ss = (double)tick / RT_HZ;
                    const double dl = d_stop + RT_STOP_BACK_M;
                    /* the speed it will cross at: it slows for the turn first */
                    const double v_eff = c->v_conn < v ? 0.5 * (v + c->v_conn) : v;
                    const double t_arr = dl > 0.0 ? dl / (v_eff > 1.0 ? v_eff : 1.0) : 0.0;
                    const int ph = td5_geo_signal_phase_at(ss, c->sig_g);
                    /* amber after green (the head was green 1.6 s ago) vs amber after red */
                    const int amber_out = ph == 1 && td5_geo_signal_phase_at(ss - 1.6, c->sig_g) == 2;
                    int pa = 2, go;
                    double tq;
                    /* red anywhere between now and half a second after the car reaches the line: no go
                     * (a far car's "arrival" can fall in the NEXT green, past a whole red) */
                    for (tq = 0.0; tq <= t_arr + 0.5; tq += 0.25)
                        if (td5_geo_signal_phase_at(ss + tq, c->sig_g) == 0) { pa = 0; break; }
                    go = (ph == 2 || amber_out) && pa != 0;
                    if (!go && (c->stop_req || ph == 0 || d_stop > v * v / (2.0 * 6.5) - 0.3)) {
                        if (!c->stop_req) { T.st.sig_stops++; c->sr_tick = tick; c->sr_d = d_stop; c->sr_v = v; c->sr_ph = ph; }
                        c->stop_req = 1;
                    } else c->stop_req = 0;
                    must_stop = c->stop_req;
                    c->commit_ph = ph; c->commit_pa = pa; c->commit_tarr = t_arr; c->commit_dstop = d_stop; c->commit_v = v;
                } else if (c->sig_g < 0 && c->node_deg >= 3 && !c->priority && d_end < 22.0) {
                    if (d_stop < 10.0 && !c->waiting) { c->waiting = 1; c->wait_since = tick; T.st.yield_waits++; }
                    if (c->waiting && !rt_may_enter(c, x, z, d_end)) must_stop = 1;
                    else if (!c->waiting && d_stop < 14.0) {
                        /* rolling up: slow to a crawl before the line, then decide */
                        const double vy = sqrt(16.0 + 2.0 * T.a_brake * (d_stop > 0.0 ? d_stop : 0.0));
                        if (vy < vt) vt = vy;
                    }
                }
                if (must_stop) {
                    const double vs = d_stop > 0.2 ? sqrt(2.0 * T.a_brake * d_stop) : 0.0;
                    if (vs < vt) vt = vs;
                    if (v > 0.2) { const double ar = d_stop > 0.15 ? -v * v / (2.0 * d_stop) : -6.5; if (ar < a_req) a_req = ar; }
                    c->holding = 1;
                    c->hold_why = c->sig_g >= 0 ? 1 : 2;
                } else if (d_stop < 1.5 && (c->sig_g >= 0 || c->waiting)) {
                    c->committed = 1;
                    c->commit_tick = tick;
                }
            }
        }
        /* the signal past a short next edge: slow early enough to stop at ITS line (the car reaches it after
         * this junction; its own stop logic takes over on that edge) */
        if (c->ne >= 0 && c->sig2_g >= 0)
            rt_sig2_slow(c, d_end_now + c->sig2_extra / RT_M - RT_STOP_BACK_M, v, tick, &vt, &a_req);
        if (T.bend_speed) {   /* [round H HC item 1] a bend inside the edge */
            TD5_RouteGEdge B;
            if (rt_edge(c->e, &B)) {
                const double vb = rt_bend_speed(&B, c->d, c->s, c->off, v, &a_req);
                if (vb < vt) { vt = vb; T.bend_ticks++; }
            }
        }
    } else {
        if (c->v_conn < vt) vt = c->v_conn;
        /* [roam M] ON the connector too: a junction whose cut rows moved out (acute wedges paved, ROAM_RULES 6) has a
         * longer connector and a shorter next edge, and a car that only looked again on that edge met its red 1.4 ..
         * 7 m before the line at 35 .. 44 km/h (roam-traffic-smoke "red 1/23"). sig2_extra = connector + next edge. */
        if (c->sig2_g >= 0)
            rt_sig2_slow(c, (c->sig2_extra - c->s) / RT_M - RT_STOP_BACK_M, v, tick, &vt, &a_req);
    }
    cap = rt_gap_cap(c, a, x, z, v, &obstacle, &still_obst);
    if (cap < vt) {
        vt = cap;
        if (vt < 0.5) { c->holding = 1; if (!c->hold_why) c->hold_why = (still_obst && T.standoff_ticks > 0) ? 4 : 3; }
    }
    if (vt < 0.0) vt = 0.0;

    /* ---- lane: keep the target lane on the road (the carriageway may be narrower than the nominal lanes) ---- */
    if (c->seg == RT_SEG_EDGE) {
        if (--c->lane_chk <= 0) {
            double lx, lz, ltx, ltz;
            int in1 = 0, in2 = 0;
            c->lane_chk = 8;
            if (fabs(c->off_t) > 50.0) {
                const double side = c->off_t > 0.0 ? 1.0 : -1.0;
                /* [round Y YJ item 3b] T.lane_ahead: the lane is also checked a speed-scaled distance ahead (8 m + 2 s of
                 * travel, at most 30 m), and a lane that leaves the road is moved in one step to the offset rt_fit_off
                 * finds for the body (x 0.6 only when none fits), and the car's line then follows it twice as fast.
                 * Measured 2026-12-02 (roam-traffic, edge 508): a car in the left lane of a 3-lane one-way at 13 km/h met
                 * the narrowing only 8 m ahead, the x 0.6 steps every 8 ticks and the 20-unit ramp left it 2.0 m left of
                 * its line, and its centre ran off the ribbon (ROAM_TRAFFIC_OFF, the FAIL of the row). */
                const int nchk = T.lane_ahead ? 2 : 1;
                double dist[2];
                int q, bad = 0;
                dist[0] = 8.0 * RT_M;
                dist[1] = rt_clamp(8.0 + v * 2.0, 8.0, 30.0) * RT_M;
                for (q = 0; q < nchk && !bad; q++) {
                    in1 = in2 = 0;
                    if (T.lane_end && c->s + dist[q] > E.plen - 1.0 * RT_M) { T.lane_end_skips++; continue; }   /* [round H HC] */
                    rt_edge_pt(&E, c->d, c->s + dist[q], c->off_t, &lx, &lz, &ltx, &ltz);
                    if (rt_locate(lx, lz, a->world_pos.y, 1, &in1, NULL) &&
                        rt_locate(lx + ltz * side * 1.1 * RT_M, lz - ltx * side * 1.1 * RT_M, a->world_pos.y, 1, &in2, NULL) &&
                        !(in1 && in2))
                        bad = 1;
                }
#ifndef TD5RE_RELEASE
                if (bad && T.diag && T.diag_n < 200) {   /* [round H HC] DEV: which probe found the lane off the road */
                    T.diag_n++;
                    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DIAG CUT slot %d edge %d d=%d k=%d s=%.1f/%.1f m q=%d dist %.1f m in %d/%d offt %.2f y %d v %.1f",
                              c->slot, c->e, c->d, c->k, c->s / RT_M, E.plen / RT_M, q - 1, dist[q - 1] / RT_M, in1, in2, c->off_t / RT_M,
                              (int)a->world_pos.y, v * 3.6);
                }
#endif
                if (bad && T.lane_ahead) {
                    double o = c->off_t;
                    for (q = 0; q < nchk; q++) {
                        const double s0 = c->s + dist[q] - 8.0 * RT_M;
                        const double f = rt_fit_off(&E, c->d, s0 > c->s ? s0 : c->s, o, a->world_pos.y);
                        if (fabs(f) < fabs(o)) o = f;
                    }
                    c->off_t = (o != c->off_t) ? o : c->off_t * 0.6;
                    c->lane_ramp = 40.0;
                    T.lane_ahead_cuts++;
                } else if (bad) c->off_t *= 0.6;
            }
        }
        {
            const double st = c->lane_ramp > 0.0 ? c->lane_ramp : 20.0;
            if (c->off < c->off_t - st) c->off += st;
            else if (c->off > c->off_t + st) c->off -= st;
            else { c->off = c->off_t; c->lane_ramp = 0.0; }
        }
        if (fabs(c->lat_m) > T.st.max_lat_m) T.st.max_lat_m = fabs(c->lat_m);
    }

    /* ---- steering: pure pursuit to a point L ahead on the path ---- */
    heading = ((int)a->euler_accum.yaw >> 8) & 0xFFF;
    /* a short look-ahead through a turn (a long one cuts the corner over the kerb) */
    if (c->seg == RT_SEG_CONN || (c->turn != 0 && d_end_now < 8.0)) L = rt_clamp(2.5 + 0.3 * v, 3.5, 8.0) * RT_M;
    else L = rt_clamp(4.0 + 0.45 * v, 5.0, 15.0) * RT_M;
    rt_ahead(c, L, &ax, &az, &atx, &atz);
    dx = ax - x; dz = az - z; dl = sqrt(dx * dx + dz * dz) / RT_M;
    herr = rt_ang12(rt_angle_of(dx, dz) - heading);
    alpha = (double)herr * (2.0 * RT_PI / 4096.0);
    delta = atan2(2.0 * T.wb * sin(alpha), dl > 1.0 ? dl : 1.0);
    steer_t = (int32_t)(delta * (4096.0 / (2.0 * RT_PI)) * 256.0);
    {
        long dd = (long)steer_t - (long)c->steer;
        if (dd > 0x2400) dd = 0x2400;
        if (dd < -0x2400) dd = -0x2400;
        c->steer = (int32_t)rt_clamp((double)((long)c->steer + dd), -RT_STEER_CLAMP, RT_STEER_CLAMP);
    }

    /* ---- throttle: the traffic integrator adds `throttle` (= cmd * 4) to the 24.8 speed per tick
     * and drags 1/256 of it, so cmd = (speed/256 + accel) / 4 holds a speed exactly ---- */
    {
        const double v24 = (double)a->longitudinal_speed;                  /* 24.8 units / tick, signed */
        const double k122 = RT_M * 256.0 / (RT_HZ * RT_HZ);               /* 24.8 per tick per (m/s^2) */
        const double vs = v24 / 256.0 * RT_HZ / RT_M;                       /* signed forward speed, m/s */
        double acc = 0.9 * (vt - vs);
        if (a_req < acc && vs > 0.0) acc = a_req;
        acc = rt_clamp(acc, -6.5, 2.2);
        if (vt < 0.3 && fabs(vs) < 0.8) {
            thr = -v24 * (255.0 / 256.0);                                   /* stand still */
            brake = 1;
        } else {
            thr = v24 / 256.0 + acc * k122;
            if (acc < -0.4) brake = 1;
        }
        thr = rt_clamp(thr, -1024.0, 1024.0);
        a->encounter_steering_cmd = (int16_t)floor(thr / 4.0 + 0.5);
    }
    a->steering_command = c->steer;
#ifndef TD5RE_RELEASE
    if (T.trace_slot == c->slot) {
        if (!T.trc) {
            char path[512];
            const char *dir = td5_plat_log_dir();
            snprintf(path, sizeof path, "%sroam_traffic_trace.csv", dir ? dir : "");
            T.trc = fopen(path, "w");
            if (T.trc) fprintf(T.trc, "tick,x,z,seg,e,d,k,s_m,lat_m,off_m,offt_m,v_kmh,vt_kmh,steer,herr,cmd,brake,hold,node,turn,clen_m\n");
        }
        if (T.trc)
            fprintf(T.trc, "%ld,%.0f,%.0f,%d,%d,%d,%d,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%d,%d,%d,%d,%d,%d,%d,%.1f\n", tick, x, z, c->seg, c->e,
                    c->d, c->k, c->s / RT_M, c->lat_m, c->off / RT_M, c->off_t / RT_M, v * 3.6, vt * 3.6, (int)c->steer, herr,
                    (int)a->encounter_steering_cmd, brake, c->holding, c->node, c->turn, c->clen / RT_M);
    }
#endif
    a->brake_flag = (uint8_t)brake;
    a->handbrake_flag = 0;
    a->throttle_state = (uint8_t)(brake ? 1 : 0);

    /* [round H HC] a racer contact that pushed the car more than 1 m off its line: its off-road / direction ticks are the
     * contact's until it is back within 0.5 m of its line on the surface (OFF_STREAK) */
    if (tick - c->last_contact < 60 && fabs(c->lat_m) > 1.0) c->knocked = 1;
    /* ---- lost: far off the lane line it follows (a shove, a missed connector) ---- */
    if (fabs(c->lat_m) > 3.5) {
        if (c->lost_t == 0) rt_diag_probe(c, a, "LOST");
        if (c->lost_t == 0 && tick - c->last_contact < 60) c->knocked = 1;   /* [round H HC] */
        if (++c->lost_t == 1 && T.st.despawn_lost < 20)
            TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_LOST slot %d lat %.1f m seg=%s edge=%d d=%d s=%.1f m (conn %.1f m) turn=%d v=%.1f km/h contact %ld "
                      "ticks ago", c->slot, c->lat_m, c->seg == RT_SEG_EDGE ? "edge" : "conn", c->e, c->d, c->s / RT_M, c->clen / RT_M,
                      c->turn, v * 3.6, tick - c->last_contact);
        if (c->lost_t > 20 && c->fade >= 0) rt_despawn(c, RT_WHY_LOST);
    } else c->lost_t = 0;

    /* ---- stuck / holding / off the surface ---- */
    if (v < RT_STILL_MS) {
        c->still_t++;
        if (c->holding) c->hold_t++;
    } else { c->still_t = 0; c->hold_t = 0; }
    if (c->still_t > RT_STUCK_TICKS && !c->holding && c->fade >= 0) rt_despawn(c, RT_WHY_STUCK);
    {
        const long lim = c->hold_why == 4 ? T.standoff_ticks
                       : (c->hold_why == 2 || T.hold_q_ticks <= 0) ? RT_HOLD_TICKS : T.hold_q_ticks;
        if (c->hold_t > lim && c->fade >= 0) {
            T.hold_by[c->hold_why >= 0 && c->hold_why <= 4 ? c->hold_why : 0]++;
            if (c->hold_why == 4 && ++T.standoffs <= 10)
                TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_STANDOFF slot %d edge %d s=%.1f m: nose to nose with a still actor for %ld s: removed",
                          c->slot, c->e, c->s / RT_M, c->hold_t / 30L);
            rt_despawn(c, RT_WHY_HOLD);
        }
    }
    if (c->still_t > RT_STUCK_TICKS + 30 && c->fade >= 0 && c->state == RT_LIVE && !c->holding) T.st.stuck_live++;
    {
        int inside = 0;
        int32_t gy = 0;
        if (!rt_locate(x, z, a->world_pos.y, 1, &inside, &gy)) { rt_despawn(c, RT_WHY_UNRES); c->fade = -1; c->alpha = 0; return; }
        if (!inside) {
            if (c->off_t_ticks == 0) rt_diag_probe(c, a, "OFF");
            if (c->off_t_ticks == 0 && tick - c->last_contact < 60) c->knocked = 1;   /* [round H HC] */
            if (c->off_t_ticks == 0 && T.st.off_ticks < 400)
                TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_OFF slot %d at place (%.0f,%.0f) seg=%s edge=%d d=%d k=%d s=%.1f/%.1f m lat=%.2f m off=%.2f m "
                          "turn=%d v=%.1f km/h contact=%ld ticks ago", c->slot, x, z, c->seg == RT_SEG_EDGE ? "edge" : "conn", c->e, c->d,
                          c->k, c->s / RT_M, c->seg == RT_SEG_EDGE ? 0.0 : c->clen / RT_M, c->lat_m, c->off / RT_M, c->turn, v * 3.6,
                          tick - c->last_contact);
            T.st.off_ticks++;
            if (tick - c->last_contact < 60 || (T.off_streak && c->knocked)) T.st.off_ticks_contact++;
            if (tick - c->last_contact >= 60) T.off_free_2s++;   /* [round H HC] the same tick under the old 2 s rule */
            if (++c->off_t_ticks > RT_OFF_TICKS && c->fade >= 0) { T.st.off_events++; rt_despawn(c, RT_WHY_OFF); }
        } else c->off_t_ticks = 0;
        if (inside && fabs(c->lat_m) < 0.5) c->knocked = 0;   /* [round H HC] back on its line and on the surface */
        if (inside) {
            /* how far the traffic pose (XZ ground: the highest deck) is from the ground under the car */
            const double dy = fabs((double)(a->world_pos.y - gy)) / 256.0 / RT_M;
            if (dy < 5.0 && dy > T.st.max_ground_dy_m) T.st.max_ground_dy_m = dy;
        }
    }
}

/* ============================================================ barriers + DEV shots */

/* A traffic car crossing a race barrier segment (barriers are racer-only): counted for the proof. */
static void rt_barrier_passes(void)
{
    int nb = 0, i, k;
    const TD5_RoamBarrier *b;
    if (!td5_roam_race_barriers_live()) { T.bar_valid = 0; return; }
    b = td5_roam_barriers(&nb);
    if (!b || nb <= 0) return;
    for (i = 0; i < T.pool; i++) {
        RtCar *c = &T.car[i];
        const TD5_Actor *a;
        double x, z;
        if (c->state != RT_LIVE || c->alpha < 255) { c->bar_side = 0; continue; }
        a = td5_game_get_actor(c->slot);
        if (!a) continue;
        x = (double)a->world_pos.x / 256.0; z = (double)a->world_pos.z / 256.0;     /* WORLD frame, units */
        for (k = 0; k < nb; k++) {
            const double x0 = b[k].x0 / 256.0, z0 = b[k].z0 / 256.0, x1 = b[k].x1 / 256.0, z1 = b[k].z1 / 256.0;
            const double dx = x1 - x0, dz = z1 - z0, l2 = dx * dx + dz * dz;
            double t, sd;
            int side;
            if (b[k].kind != TD5_ROAM_BARRIER_MOUTH || l2 <= 1.0) continue;
            t = ((x - x0) * dx + (z - z0) * dz) / l2;
            if (t < -0.05 || t > 1.05) continue;
            sd = ((x - x0) * dz - (z - z0) * dx) / sqrt(l2);
            if (fabs(sd) > 3.0 * RT_M) continue;
            side = sd > 0.0 ? 1 : -1;
            if (c->bar_k == k && c->bar_side != 0 && side != c->bar_side && T.bar_valid) {
                T.st.barrier_passes++;
#ifndef TD5RE_RELEASE
                if (T.shots && !T.shot_done[2]) {
                    const TD5_Actor *p = td5_game_get_actor(0);
                    if (p) {
                        const double px = p->world_pos.x / 256.0, pz = p->world_pos.z / 256.0;
                        const double hy = (double)(((int)p->euler_accum.yaw >> 8) & 0xFFF) * (2.0 * RT_PI / 4096.0);
                        const double rx = x - px, rz = z - pz, d = sqrt(rx * rx + rz * rz);
                        if (d < 30.0 * RT_M && d > 8.0 * RT_M && (rx * sin(hy) + rz * cos(hy)) > 0.6 * d) {
                            char path[512];
                            const char *dir = td5_plat_log_dir();
                            snprintf(path, sizeof path, "%sroam_traffic_barrier.png", dir ? dir : "");
                            td5_plat_request_frame_dump(path);
                            T.shot_done[2] = 1;
                            TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] shot barrier: slot %d crossed barrier %d (cluster %llx) %.0f m ahead "
                                      "of the player -> %s", c->slot, k, (unsigned long long)b[k].cluster_key, d / RT_M, path);
                        }
                    }
                }
#endif
            }
            c->bar_k = k; c->bar_side = side;
            break;
        }
    }
    T.bar_valid = 1;
}

#ifndef TD5RE_RELEASE
/* DEV shots (TD5RE_ROAM_TRAFFIC_SHOTS=1, free roam only): put the player behind a car held at a red
 * stop line, then behind a car on a busy avenue, and dump a frame each time. */
static void rt_shots(void)
{
    const long tick = (long)g_td5.simulation_tick_counter;
    TD5_Actor *p;
    int i;
    if (!T.shots || td5_roam_race_running()) return;
    p = td5_game_get_actor(0);
    if (!p) return;
    if (T.shot_wait > 0) {
        if (tick >= T.shot_wait) {
            char path[512];
            const char *dir = td5_plat_log_dir();
            snprintf(path, sizeof path, "%sroam_traffic_%s.png", dir ? dir : "", T.shot_name);
            td5_plat_request_frame_dump(path);
            TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] shot %s -> %s (live %d)", T.shot_name, path, T.st.live);
            T.shot_wait = 0;
        }
        return;
    }
    if (tick < 450) return;
    for (i = 0; i < T.pool; i++) {
        RtCar *c = &T.car[i];
        TD5_RouteGEdge E;
        double x, z, tx, tz, back;
        int want = -1, j, nnear = 0;
        const TD5_Actor *a;
        if (c->state != RT_LIVE || c->seg != RT_SEG_EDGE || c->alpha < 255 || !rt_edge(c->e, &E)) continue;
        a = td5_game_get_actor(c->slot);
        if (!a) continue;
        if (!T.shot_done[0] && c->sig_g >= 0 && c->stop_req && c->holding && rt_speed_ms(a) < 0.3 &&
            td5_geo_signal_phase_at((double)tick / RT_HZ + 2.0, c->sig_g) == 0) want = 0;     /* red for 2 s more */
        else if (c->s > 40.0 * RT_M &&
                 ((!T.shot_done[1] && E.klass >= 6) ||
                  /* [roam QD] also a one-way calle and a two-way street with cars on them, in any order */
                  (!T.shot_done[3] && E.klass >= 3 && E.klass <= 5 && rt_ow(&E)) ||
                  (!T.shot_done[4] && E.klass >= 3 && !rt_ow(&E)))) {
            double cx, cz;
            rt_place_of(a, &cx, &cz);
            for (j = 0; j < T.pool; j++) {
                const TD5_Actor *b;
                double bx, bz;
                if (j == i || T.car[j].state != RT_LIVE) continue;
                b = td5_game_get_actor(T.car[j].slot);
                if (b && rt_place_of(b, &bx, &bz) && hypot(bx - cx, bz - cz) < 90.0 * RT_M) nnear++;
            }
            if (!T.shot_done[1] && E.klass >= 6) { if (nnear >= 3) want = 1; }
            else if (!T.shot_done[3] && rt_ow(&E)) { if (nnear >= 2) want = 3; }
            else if (!T.shot_done[4] && !rt_ow(&E) && nnear >= 1) want = 4;
        }
        if (want < 0) continue;
        back = want == 0 ? 16.0 : 22.0;
        if (c->s < back * RT_M + 2.0 * RT_M) continue;
        rt_edge_pt(&E, c->d, c->s - back * RT_M, c->off, &x, &z, &tx, &tz);
        if (!rt_clear_of_actors(x, z, 5.0, 0)) continue;
        td5_roam_place_actor(0, p, (int32_t)floor(x + 0.5), (int32_t)floor(z + 0.5), rt_angle_of(tx, tz));
        T.shot_done[want] = 1;
        T.shot_wait = tick + 20;
        snprintf(T.shot_name, sizeof T.shot_name, "%s", want == 0 ? "red_stop" : want == 1 ? "avenue" : want == 3 ? "calle_oneway" : "twoway");
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] shot %s: player put %.0f m behind slot %d (edge %d klass %d lanes %d, node %d group %d, "
                  "%d cars within 90 m)", T.shot_name, back, c->slot, c->e, E.klass, E.lanes, c->node, c->sig_g, nnear);
        return;
    }
}
#endif

/* ============================================================ [roam QD] census ==== */

/* Every sampled tick: how many cars the PLAYER can see (alive, faded in, inside the view cone within 150 m), how many
 * are within 250 m in any direction, and, for every moving car on the middle of a street, its direction against the
 * street's own polyline found by an independent snap (not the follower's state): a one-way driven backwards, or a
 * two-way street driven on its left half. Car-ticks / 30 = car-seconds. DEV: TD5RE_ROAM_TRAFFIC_DIRCSV=1 writes
 * one sample per car per second to log/roam_traffic_dir.csv for the offline OSM check (verify/roam/traffic_dir.py). */
static void rt_census(void)
{
    const TD5_Actor *p0 = td5_game_get_actor(0);
    double cx = 0.0, cz = 0.0;
    int i, nvis = 0;
    const long tick = (long)g_td5.simulation_tick_counter;
    if (!p0 || !rt_place_of(p0, &cx, &cz)) return;
#ifndef TD5RE_RELEASE
    if (!T.dcsv && td5_env_int("TD5RE_ROAM_TRAFFIC_DIRCSV", 0, 0, 1)) {
        char path[512];
        const char *dir = td5_plat_log_dir();
        snprintf(path, sizeof path, "%sroam_traffic_dir.csv", dir ? dir : "");
        T.dcsv = fopen(path, "w");
        if (T.dcsv) fprintf(T.dcsv, "tick,slot,x,z,vx,vz,v_kmh,seg,e,d,k,edge_key,oneway,flags,lat_m,verdict,px,pz\n");
    }
#endif
    T.vis_n++;
    for (i = 0; i < T.pool; i++) {
        const RtCar *c = &T.car[i];
        const TD5_Actor *a;
        TD5_RouteGEdge E;
        double x, z, d, v, vx, vz, along = 0.0, dm = 0.0, qx, qz, tx, tz, dot, lat = 0.0;
        int e = -1, dir, verdict = 0;
        if (c->state != RT_LIVE || c->alpha <= 0) continue;
        a = td5_game_get_actor(c->slot);
        if (!a || !rt_place_of(a, &x, &z)) continue;
        d = hypot(x - cx, z - cz) / RT_M;
        if (d < 250.0) T.near_sum += 1.0;
        if (d < 150.0 && rt_in_view(x, z, 150.0)) { nvis++; }
        if (d < 150.0 && rt_in_view(x, z, 150.0) && d > 20.0) T.ahead_sum += 1.0;
        /* direction */
        if (c->alpha < 255 || td5_ai_actor_is_broken_down(c->slot)) continue;
        if (T.off_streak && c->knocked) { T.dir_skip_knock++; continue; }   /* [round H HC] a racer is pushing it about */
        v = rt_speed_ms(a);
        if (v < 1.5) continue;
        vx = (double)a->linear_velocity_x / (v * 256.0 / RT_HZ * RT_M);
        vz = (double)a->linear_velocity_z / (v * 256.0 / RT_HZ * RT_M);
        if (!td5_roam_route_graph_snap_edge(x, z, 6.0, &e, &along, &dm) || !rt_edge(e, &E)) continue;
        if (along < 12.0 * RT_M || along > E.plen - 12.0 * RT_M) { T.dir_skip_end++; verdict = -2; goto row; }
        /* the nearest street is not the one the car follows: two carriageways side by side (a one-way beside a service
         * road of the same name), the snap cannot tell which the car is on */
        if (c->seg != RT_SEG_EDGE || e != c->e) { T.dir_skip_par++; verdict = -3; goto row; }
        rt_poly_at(&E, along, &qx, &qz, &tx, &tz, NULL);
        dot = vx * tx + vz * tz;
        if (fabs(dot) < 0.8) { T.dir_skip_turn++; verdict = -1; goto row; }
        dir = dot > 0.0 ? 0 : 1;
        {   /* signed lateral, + = right of the car's travel ((-uz, ux), game frame) */
            const double ux = dir ? -tx : tx, uz = dir ? -tz : tz;
            lat = ((x - qx) * -uz + (z - qz) * ux) / RT_M;
        }
        T.dir_n++;
        if (E.oneway) {
            if (!rt_allowed(&E, dir)) { T.dir_against++; verdict = 1; }
        } else if (E.oneway_rb) {
            /* an untagged roundabout piece: its implied (counter-clockwise) one-way */
            T.dir_rb_n++;
            if (dir != (E.oneway_rb > 0 ? 0 : 1)) { T.dir_rb_against++; verdict = 3; }
        } else if (!(E.flags & ROAM_EF_ROUNDABOUT) && lat < -0.3) { T.dir_wrong++; verdict = 2; }
row:
#ifndef TD5RE_RELEASE
        if (T.dcsv && (tick + c->slot) % 30 == 0 && e >= 0 && rt_edge(e, &E))
            fprintf(T.dcsv, "%ld,%d,%.0f,%.0f,%.3f,%.3f,%.1f,%d,%d,%d,%d,%llu,%d,%d,%.2f,%d,%.0f,%.0f\n", tick, c->slot, x, z, vx, vz,
                    v * 3.6, c->seg, c->e, c->d, c->k, (unsigned long long)E.key, E.oneway, E.flags, lat, verdict, cx, cz);
#else
        (void)tick;
#endif
        continue;
    }
    T.vis_sum += nvis;
    T.vis_hist[nvis < 4 ? nvis : 4]++;
}

/* ============================================================ tick ================ */

static void rt_tick_body(void);

void td5_roam_traffic_tick(void)
{
#ifndef TD5RE_RELEASE
    const uint64_t t0 = td5_plat_time_us();
    if (!T.on || !td5_roam_active()) return;
    rt_tick_body();
    {
        const double us = (double)(td5_plat_time_us() - t0);
        const long tick = (long)g_td5.simulation_tick_counter;
        T.tick_us_sum += us; T.tick_n++;
        if (us > T.tick_us_max) T.tick_us_max = us;
#ifdef _WIN32
        if (tick - T.st_t0 > RT_WARMUP && tick % 30 == 0) {
            PROCESS_MEMORY_COUNTERS_EX pmc;
            memset(&pmc, 0, sizeof pmc);
            if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc)) {
                const double mb = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
                if (T.priv_n == 0) T.priv0_mb = mb;
                T.priv_mb = mb;
                if (mb > T.priv_max_mb) T.priv_max_mb = mb;
                if (T.priv_n < (int)(sizeof T.priv_s / sizeof T.priv_s[0])) {
                    TD5_RoamStreamStats ss;
                    memset(&ss, 0, sizeof ss);
                    td5_roam_stream_stats(&ss);
                    T.priv_s[T.priv_n] = (float)mb;
                    T.rep_s[T.priv_n] = (float)((double)td5_replay_buffer_bytes() / (1024.0 * 1024.0));
                    T.strm_s[T.priv_n] = (float)(ss.road_mb + ss.scen_mb);
                }
                T.priv_n++;
            }
        }
#endif
    }
#else
    rt_tick_body();
#endif
}

static void rt_despawn(RtCar *c, int why);

/* [F9b] The planner graph is rebuilt off-thread as the region follows the car and swapped in: edge and node
 * INDICES change, keys do not. Carry every live car's indices into the new generation and re-project its
 * distance along the edge (the edge may have gained or lost runs at the region border). A car whose edge left
 * the graph, or an older generation gap, fades out. */
static void rt_remap(void)
{
    const long gen = td5_roam_route_graph_gen();
    int i;
    if (gen == T.gen) return;
    for (i = 0; i < T.pool; i++) {
        RtCar *c = &T.car[i];
        int e, ne, nd;
        if (c->state != RT_LIVE) continue;
        if (T.dev_mode && c->slot == T.dev_slot) continue;   /* [F8e] */
        e = td5_roam_route_graph_remap_edge(T.gen, c->e);
        ne = c->ne >= 0 ? td5_roam_route_graph_remap_edge(T.gen, c->ne) : -1;
        nd = td5_roam_route_graph_remap_node(T.gen, c->node);
        if (e < 0 || nd < 0 || (c->ne >= 0 && ne < 0)) {
            c->ne = ne >= 0 ? ne : -1;
            if (e >= 0) c->e = e;
            if (nd >= 0) c->node = nd;
            if (e < 0 || nd < 0) { rt_despawn(c, RT_WHY_LOST); T.remap_lost++; continue; }
        }
        c->e = e; c->ne = ne; c->node = nd;
        if (c->yield_node >= 0) c->yield_node = td5_roam_route_graph_remap_node(T.gen, c->yield_node);
        if (c->seg == RT_SEG_EDGE) {
            /* the distance along: the nearest point of the new polyline to the car (travel order) */
            TD5_RouteGEdge E;
            const TD5_Actor *a = td5_game_get_actor(c->slot);
            double px, pz;
            if (a && rt_edge(c->e, &E) && rt_place_of(a, &px, &pz)) {
                double best = 1e300, bs = c->s;
                int j;
                for (j = 0; j + 1 < E.npt; j++) {
                    const double x0 = E.pt[2 * j], z0 = E.pt[2 * j + 1], x1 = E.pt[2 * j + 2], z1 = E.pt[2 * j + 3];
                    const double ex = x1 - x0, ez = z1 - z0, l2 = ex * ex + ez * ez;
                    double t = l2 > 0.0 ? ((px - x0) * ex + (pz - z0) * ez) / l2 : 0.0, qx, qz, dd;
                    if (t < 0.0) t = 0.0;
                    if (t > 1.0) t = 1.0;
                    qx = x0 + ex * t; qz = z0 + ez * t;
                    dd = (qx - px) * (qx - px) + (qz - pz) * (qz - pz);
                    if (dd < best) { best = dd; bs = E.cum[j] + t * (E.cum[j + 1] - E.cum[j]); }
                }
                c->s = c->d == 0 ? bs : E.plen - bs;
            }
        }
        T.remapped++;
    }
    T.gen = gen;
}

static void rt_tick_body(void)
{
    double ax[TD5_ROAM_FIELD_MAX], az[TD5_ROAM_FIELD_MAX];
    int nanch, racing = 0, per, i, live = 0, target;
    const long tick = (long)g_td5.simulation_tick_counter;
    if (!T.on || !td5_roam_active()) return;
    if (tick == T.tick_last) return;
    T.tick_last = tick;
    if (!td5_roam_route_graph_ready()) {
        if (!td5_roam_route_graph_building()) td5_roam_route_graph_begin_async(td5_roam_route_place());
        return;
    }
    rt_remap();                /* [F9b] a planner graph swap renumbered the edges */
    if (!T.ready) {
        T.ready = 1;
        T.gen = td5_roam_route_graph_gen();
#ifndef TD5RE_RELEASE
        if (T.dbg_edge >= 0) { TD5_RouteGEdge DE; if (rt_edge(T.dbg_edge, &DE)) T.dbg_key = (long long)DE.key; }
        {   /* DEV: TD5RE_ROAM_TRAFFIC_DBG_PT=x,z (place) -> a 3 x 3 m grid at 10 cm through the locator */
            const char *e = getenv("TD5RE_ROAM_TRAFFIC_DBG_PT");
            const double dstep = td5_env_int("TD5RE_ROAM_TRAFFIC_DBG_STEP_CM", 10, 1, 500) / 100.0;   /* [roam QD] grid step */
            double qx, qz;
            /* [roam QD] several points: "x,z;x,z;..." */
            for (; e && *e && sscanf(e, "%lf,%lf", &qx, &qz) == 2; e = strchr(e, ';') ? strchr(e, ';') + 1 : NULL) {
                int ix, iz, nout = 0, nres = 0;
                for (iz = 15; iz >= -15; iz--) {
                    char row[40];
                    for (ix = -15; ix <= 15; ix++) {
                        int in = 0;
                        row[ix + 15] = rt_locate(qx + ix * dstep * RT_M, qz + iz * dstep * RT_M, 0, 0, &in, NULL) ? (in ? '#' : '.') : ' ';
                    }
                    row[31] = 0;
                    TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DBG_MAP %+3d %s", iz, row);
                }
                for (iz = -15; iz <= 15; iz++)
                    for (ix = -15; ix <= 15; ix++) {
                        int in = 0;
                        int32_t gy = 0;
                        const double px = qx + ix * dstep * RT_M, pz = qz + iz * dstep * RT_M;
                        if (!rt_locate(px, pz, 0, 0, &in, &gy)) continue;
                        nres++;
                        if (!in) {
                            nout++;
                            if (nout <= 12) TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DBG_PT outside at (%.0f,%.0f) [%d,%d] gy %d", px, pz, ix, iz, (int)gy);
                        }
                    }
                TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_DBG_PT grid round (%.0f,%.0f): %d resident points, %d outside", qx, qz, nres, nout);
            }
        }
#endif
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC: planner graph ready: %d edges, %d nodes, %d signalised clusters",
                  td5_roam_route_graph_nedge(), td5_roam_route_graph_nnode(), td5_roam_route_graph_nsignal());
    }
    per = rt_level_now(&racing);
    nanch = rt_anchors(racing, ax, az, TD5_ROAM_FIELD_MAX);
    if (nanch > 0) rt_cover_follow(ax[0], az[0]);      /* [roam QD] the built-up window round the player */
#ifndef TD5RE_RELEASE
    if (T.visgate && tick % 900 == 0) {   /* [HG] DEV: the camera forward must agree with the player's heading (cone sign check) */
        const TD5_Actor *p0 = td5_game_get_actor(0);
        float r[3], u[3], f[3];
        td5_camera_get_basis(r, u, f);
        if (p0) {
            const double y = (double)(p0->euler_accum.yaw >> 8 & 0xFFF) * (2.0 * RT_PI / 4096.0);
            TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC_VIEW tick %ld cam fwd (%.2f,%.2f) player dir (%.2f,%.2f) dot %.2f", tick, f[0], f[2], sin(y), cos(y),
                      f[0] * sin(y) + f[2] * cos(y));
        }
    }
#endif
    target = per * nanch;
    if (target > T.max_live) target = T.max_live;
    if (target > T.pool) target = T.pool;
    T.st.target = target;
    const long dsp0_far = T.st.despawn_far, dsp0_all = T.st.despawns;

    /* drive every live car; far ones fade out */
    for (i = 0; i < T.pool; i++) {
        RtCar *c = &T.car[i];
        TD5_Actor *a;
        double x, z, dmin = 1e300;
        int k;
        if (c->state != RT_LIVE) continue;
        a = td5_game_get_actor(c->slot);
        if (!a) { rt_park(c); continue; }
        if (T.dev_mode && c->slot == T.dev_slot) {   /* [F8e] DEV ram-test car: held still, or left alone after the hit */
            if (T.dev_mode == 1) {
                a->linear_velocity_x = a->linear_velocity_z = 0;
                a->angular_velocity_yaw = 0;
                a->brake_flag = 1;
            }
            live++;
            continue;
        }
        rt_place_of(a, &x, &z);
        for (k = 0; k < nanch; k++) {
            const double dd = hypot(x - ax[k], z - az[k]);
            if (dd < dmin) dmin = dd;
            if (dd < 4.5 * RT_M) { c->last_contact = tick; T.st.racer_near++; }
        }
        /* [F8d] no anchor resolved this tick (dmin stays 1e300): we cannot judge "far", so do not wipe the pool */
        if (nanch > 0 && dmin > T.r_despawn * RT_M) rt_despawn(c, RT_WHY_FAR);
        if (per == 0 && c->fade >= 0) rt_despawn(c, RT_WHY_LEVEL);
        rt_drive(c, a);
        if (c->fade > 0) { c->alpha += 255 / RT_FADE_TICKS; if (c->alpha >= 255) { c->alpha = 255; c->fade = 0; } }
        else if (c->fade < 0) { c->alpha -= c->fstep > 0 ? c->fstep : 255 / RT_FADE_TICKS; if (c->alpha <= 0) rt_park(c); }
        if (c->state == RT_LIVE) live++;
    }

    /* spawn: the anchor with the fewest cars round it, one try per tick */
    if (nanch > 0 && live < target) {
        int best = -1, bn = 1 << 30, k;
        for (k = 0; k < nanch; k++) {
            int n = 0;
            for (i = 0; i < T.pool; i++) {
                const RtCar *c = &T.car[i];
                const TD5_Actor *a;
                double x, z;
                if (c->state != RT_LIVE || c->fade < 0) continue;
                a = td5_game_get_actor(c->slot);
                if (!a || !rt_place_of(a, &x, &z)) continue;
                if (hypot(x - ax[k], z - az[k]) < T.r_count * RT_M) n++;
            }
            if (n < per && n < bn) { bn = n; best = k; }
        }
        if (best >= 0) s_rt_spawn_anchor = best < TD5_ROAM_FIELD_MAX ? s_rt_anchor_slot[best] : 0;
        if (best >= 0 && rt_try_spawn(ax[best], az[best], ax, az, nanch)) live++;
    }

    rt_barrier_passes();
#ifndef TD5RE_RELEASE
    {   /* DEV: a racer thrown upward (a contact launch?) */
        int k;
        for (k = 0; k < 6; k++) {
            const TD5_Actor *p = (k == 0 || racing) ? td5_game_get_actor(k) : NULL;
            if (!p || (k > 0 && td5_game_get_slot_state(k) == 3)) continue;
            {   /* high above the ground (riding on a car?) */
                double px, pz;
                int inside = 0;
                int32_t gy = 0;
                rt_place_of(p, &px, &pz);
                if (rt_locate(px, pz, p->world_pos.y, 1, &inside, &gy) && p->world_pos.y - gy > 430 * 256 * 3 / 2 &&
                    tick - T.launch_log_t[k] > 30) {
                    double td = 0.0;
                    int32_t ty = 0;
                    const int ts = td5_roam_traffic_nearest(p->world_pos.x, p->world_pos.z, &td, &ty);
                    T.launch_log_t[k] = tick;
                    T.st.racer_launches++;
                    if (T.st.racer_launches <= 30)
                        TD5_LOG_W(LOG_TAG, "ROAM_RACER_HIGH slot %d %.2f m above the ground vy %d tick %ld | nearest traffic slot %d %.1f m, "
                                  "its y - car y %.2f m", k, (double)(p->world_pos.y - gy) / 256.0 / RT_M, (int)p->linear_velocity_y, tick,
                                  ts, td, ts >= 0 ? (double)(ty - p->world_pos.y) / 256.0 / RT_M : 0.0);
                }
            }
            if (k == 0 && T.ptrace) {
                static FILE *pf;
                double px, pz, td = 0.0;
                int inside = 0;
                int32_t gy = 0, ty = 0;
                const int ts = td5_roam_traffic_nearest(p->world_pos.x, p->world_pos.z, &td, &ty);
                if (!pf) {
                    char path[512];
                    const char *dir = td5_plat_log_dir();
                    snprintf(path, sizeof path, "%sroam_player_trace.csv", dir ? dir : "");
                    pf = fopen(path, "w");
                    if (pf) fprintf(pf, "tick,x,y,z,vy,ground,inside,vmode,air,wcm,tslot,tdist,tdy\n");
                }
                rt_place_of(p, &px, &pz);
                rt_locate(px, pz, p->world_pos.y, 1, &inside, &gy);
                if (pf) fprintf(pf, "%ld,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%.1f,%.2f\n", tick, (int)FP_TRUNC(p->world_pos.x),
                                (int)FP_TRUNC(p->world_pos.y), (int)FP_TRUNC(p->world_pos.z), (int)p->linear_velocity_y, (int)FP_TRUNC(gy),
                                inside, (int)p->vehicle_mode, (int)p->airborne_frame_counter, (int)p->wheel_contact_bitmask, ts, td,
                                ts >= 0 ? (double)(ty - p->world_pos.y) / 256.0 / RT_M : 0.0);
            }
            if (p->linear_velocity_y > 40000 && tick - T.launch_log_t[k] > 30) {
                double td = 0.0;
                int32_t ty = 0;
                const int ts = td5_roam_traffic_nearest(p->world_pos.x, p->world_pos.z, &td, &ty);
                T.launch_log_t[k] = tick;
                T.st.racer_launches++;
                if (T.st.racer_launches <= 30)
                    TD5_LOG_W(LOG_TAG, "ROAM_RACER_LAUNCH slot %d vy %d (%.1f m/s up) at world (%d,%d,%d) tick %ld | nearest traffic slot %d "
                              "%.1f m, its y - car y %.2f m", k, (int)p->linear_velocity_y, p->linear_velocity_y / 256.0 * RT_HZ / RT_M,
                              (int)FP_TRUNC(p->world_pos.x), (int)FP_TRUNC(p->world_pos.y), (int)FP_TRUNC(p->world_pos.z), tick, ts, td,
                              ts >= 0 ? (double)(ty - p->world_pos.y) / 256.0 / RT_M : 0.0);
            }
        }
    }
    rt_shots();
#endif
    T.st.live = live;
#ifndef TD5RE_RELEASE
    /* [F8d] DIP DIAGNOSTIC: a drop of 3+ live cars in one tick is logged with its causes */
    if (T.live_prev - live >= 3)
        TD5_LOG_W(LOG_TAG, "ROAM_TRAFFIC_DIP tick %ld: live %d -> %d target %d per %d anchors %d racing %d | despawns this tick %ld (far %ld) "
                  "unres %ld lost %ld off %ld", tick, T.live_prev, live, target, per, nanch, racing, T.st.despawns - dsp0_all,
                  T.st.despawn_far - dsp0_far, T.st.despawn_unres, T.st.despawn_lost, T.st.despawn_off);
#endif
    T.live_prev = live;
    if (tick - T.st_t0 > RT_WARMUP) {
        rt_census();
        if (live < target) T.budget_ticks++;
        T.st.samples++;
        T.live_sum += live;
        if (live < T.st.live_min) T.st.live_min = live;
        if (live > T.st.live_max) T.st.live_max = live;
        T.st.live_mean = T.live_sum / (double)T.st.samples;
    }
    if (T.log_every > 0 && tick % (T.log_every * 30L) == 0)
        TD5_LOG_I(LOG_TAG, "ROAM_TRAFFIC tick %ld: live %d target %d (per anchor %d x %d) spawns %ld despawns %ld (far %ld dead %ld "
                  "stuck %ld hold %ld off %ld unres %ld lost %ld) red %ld/%ld off_ticks %ld yield %ld turns L%ld S%ld R%ld vmax %.0f lat %.2f m",
                  tick, live, target, per, nanch, T.st.spawns, T.st.despawns, T.st.despawn_far, T.st.despawn_dead_end,
                  T.st.despawn_stuck, T.st.despawn_hold, T.st.despawn_off, T.st.despawn_unres, T.st.despawn_lost, T.st.red_violations, T.st.sig_cross,
                  T.st.off_ticks, T.st.yield_waits, T.st.turns[0], T.st.turns[1], T.st.turns[2], T.st.max_kmh, T.st.max_lat_m);
}

/* ============================================================ stats =============== */

void td5_roam_traffic_stats(TD5_RoamTrafficStats *out)
{
    if (!out) return;
    *out = T.st;
    if (out->samples == 0) out->live_min = 0;
}

#ifndef TD5RE_RELEASE
int td5_roam_traffic_verdict(char *note, size_t n, int race_row)
{
    const TD5_RoamTrafficStats *s = &T.st;
    const long off_free = s->off_ticks - s->off_ticks_contact;
    double dpriv = 0.0, early = 0.0, late = 0.0, drep = 0.0, dstrm = 0.0;
    {   /* the self-test's own rule: early-half average vs late-half average.
         * [F8b] Judged on private bytes LESS the replay record buffer: the recorder keeps every actor slot every
         * tick (30 in roam) and doubles its buffer, +32 MB at ~4.5 min and +64 MB at ~9 min of a soak, which is
         * capped (TD5_REPLAY_MAX_TICKS) and freed at the next race, not a leak. Free roam no longer records at all
         * (td5_replay_discard at race init) so that series reads 0 there; the guard stays. The stream residency is logged
         * beside it (its LRU budgets bound it) but stays in the judged series, so a stream leak still WARNs. */
        const int n = T.priv_n < 1024 ? T.priv_n : 1024;
        double re = 0.0, rl = 0.0, se = 0.0, sl = 0.0;
        int i;
        if (n >= 4) {
            for (i = 0; i < n / 2; i++) { early += T.priv_s[i] - T.rep_s[i]; re += T.rep_s[i]; se += T.strm_s[i]; }
            for (i = n / 2; i < n; i++) { late += T.priv_s[i] - T.rep_s[i]; rl += T.rep_s[i]; sl += T.strm_s[i]; }
            early /= (double)(n / 2); late /= (double)(n - n / 2);
            dpriv = late - early;
            drep = rl / (double)(n - n / 2) - re / (double)(n / 2);
            dstrm = sl / (double)(n - n / 2) - se / (double)(n / 2);
        }
    }
    const double tick_ms = T.tick_n ? T.tick_us_sum / (double)T.tick_n / 1000.0 : 0.0;
    char bad[96] = "";
    size_t bl = 0;
    int status = 0;
#define RT_BAD(...) do { if (bl < sizeof bad - 1) bl += (size_t)snprintf(bad + bl, sizeof bad - bl, __VA_ARGS__); } while (0)
    /* [roam QD] T.on is cleared by td5_roam_traffic_session_end, which a race row (roam-sprint-traffic) reaches before its
     * verdict is captured: "traffic off" FAILed that row although its traffic ran. The session pool says whether it had any. */
    if (!T.on && T.st.pool <= 0) RT_BAD("traffic off; ");
    else if (s->samples == 0) RT_BAD("no samples; ");
    else {
        if (!race_row && (s->live_min == 0 || s->live_mean < 0.6 * (double)s->target))
            RT_BAD("density min %d mean %.1f < 0.6 x %d; ", s->live_min, s->live_mean, s->target);
        if (race_row && s->live_max == 0) RT_BAD("no traffic in the race; ");
    }
    if (off_free > 0) RT_BAD("off surface %ld ticks; ", off_free);
    if (s->stuck_live > 0) RT_BAD("stuck>10s live %ld; ", s->stuck_live);
    /* [roam QD] a car against a one-way street (tagged, or a roundabout's implied one) */
    if (T.dir_against + T.dir_rb_against > 0) RT_BAD("against one-way %.1f car-s; ", (T.dir_against + T.dir_rb_against) / RT_HZ);
#undef RT_BAD
    if (bad[0]) status = 2;
    /* WARN: red-light violations; private bytes less the replay buffer up > 32 MB early-half vs late-half (the
     * traffic pool allocates nothing after race init); [roam QD] the left half of a two-way street for more than 1 pct of
     * the judged car-seconds */
    else if (s->red_violations > 0 || dpriv > 32.0 || (T.dir_n > 0 && T.dir_wrong * 100 > T.dir_n)) status = 1;
    {   /* the private-bytes series, one value every 30 s: private / replay buffer / stream resident */
        char ser[700];
        size_t sl = 0;
        int i;
        const int n = T.priv_n < 1024 ? T.priv_n : 1024;
        ser[0] = 0;
        for (i = 0; i < n && sl < sizeof ser - 24; i += 30)
            sl += (size_t)snprintf(ser + sl, sizeof ser - sl, " %.0f/%.0f/%.0f", T.priv_s[i], T.rep_s[i], T.strm_s[i]);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] private/replay/stream MB every 30 s:%s", ser);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] memory early-half -> late-half: private less replay %+.1f MB (judged), replay buffer %+.1f MB, "
                  "stream resident %+.1f MB", dpriv, drep, dstrm);
    }
    /* [roam QD] vis = mean cars in the view cone within 150 m; dir = car-s against a one-way / on the wrong side */
    snprintf(note, n, "%straffic %d/%.1f/%d t%d vis %.1f dir %.0f/%.0f red %ld/%ld off %ld+%ld bar %ld priv %+.0fMB %s%.40s",
             status == 2 ? "FAIL " : "", s->live_min, s->live_mean, s->live_max, s->target,
             T.vis_n > 0 ? T.vis_sum / (double)T.vis_n : 0.0, (T.dir_against + T.dir_rb_against) / RT_HZ, T.dir_wrong / RT_HZ,
             s->red_violations, s->sig_cross, off_free, s->off_ticks_contact, s->barrier_passes, dpriv, bad[0] ? ": " : "", bad);
    TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] POP gate %d: spawns in view (<%.0f m, cone) %ld of %ld, despawns in view %ld of %ld | refused spawn candidates %ld, held despawn ticks %ld, slow fade-outs %ld", T.visgate, RT_POP_M, T.pop_spawn, s->spawns, T.pop_despawn, s->despawns,
              T.pop_spawn_rej, T.pop_despawn_held, T.pop_slow_fade);
    {   /* [roam QD] census: spawn tries by outcome, what the player sees, direction against the road */
        char rj[600];
        size_t rl = 0;
        int q;
        const double ns = T.vis_n > 0 ? (double)T.vis_n : 1.0;
        rj[0] = 0;
        for (q = 0; q < RJ_N && rl < sizeof rj - 40; q++)
            if (T.rej[q]) rl += (size_t)snprintf(rj + rl, sizeof rj - rl, " %s %ld", k_rej_name[q], T.rej[q]);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] QD SPAWN tries %ld:%s | ticks below target %ld of %ld | in the view cone but hidden by a block: "
                  "spawns %ld, despawns %ld (hide %d, %.0f m run, lead %.0f pct +-%.0f deg)", T.tries, rj, T.budget_ticks, s->samples,
                  T.hid_spawns, T.hid_despawns, T.hide_on, T.hide_m, T.lead_pct * 100.0, T.lead_deg);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] QD VISIBLE in the view cone within 150 m: mean %.2f cars (0: %.0f, 1: %.0f, 2: %.0f, 3: %.0f, "
                  "4+: %.0f pct of the time), beyond 20 m %.2f | within 250 m any side: mean %.2f | samples %ld", T.vis_sum / ns,
                  100.0 * T.vis_hist[0] / ns, 100.0 * T.vis_hist[1] / ns, 100.0 * T.vis_hist[2] / ns, 100.0 * T.vis_hist[3] / ns,
                  100.0 * T.vis_hist[4] / ns, T.ahead_sum / ns, T.near_sum / ns, T.vis_n);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] QD DIRECTION judged %.1f car-s: against a one-way %.1f car-s, wrong side of a two-way %.1f car-s, "
                  "untagged roundabout pieces %.1f car-s of which against %.1f car-s | not judged: turning %.1f car-s, within 12 m of a node "
                  "%.1f car-s, nearest street not the car's own (parallel carriageways, connectors) %.1f car-s | hold despawns: red %ld "
                  "give-way %ld queue %ld standoff %ld | lane offsets fitted to a narrower carriageway %ld (nothing fit %ld), lanes cut ahead %ld, dead ends short of the node %ld | roundabout one-way %d | lane-end probes skipped %ld, ways refused for a surface gap %ld, gap dead ends %ld, standoff removals %ld, bend-limited car-s %.1f, knocked car-ticks not judged for direction %ld, off ticks free under the old 2 s rule %ld",
                  T.dir_n / RT_HZ, T.dir_against / RT_HZ, T.dir_wrong / RT_HZ, T.dir_rb_n / RT_HZ, T.dir_rb_against / RT_HZ,
                  T.dir_skip_turn / RT_HZ, T.dir_skip_end / RT_HZ, T.dir_skip_par / RT_HZ, T.hold_by[1], T.hold_by[2], T.hold_by[3], T.hold_by[4],
                  T.lane_fits, T.lane_fit_none, T.lane_ahead_cuts, T.dead_short, T.rb_oneway, T.lane_end_skips, T.gap_refused, T.gap_dead,
                  T.standoffs, T.bend_ticks / RT_HZ, T.dir_skip_knock, T.off_free_2s);
    }
    {   /* [roam LG] road rules seen by the traffic */
        TD5_RouteRestrCensus rc;
        td5_roam_route_graph_restr_census(&rc);
        TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] RULES: edges entered at a posted limit %ld (cruise %.0f pct of it, cap %.0f km/h%s) | "
                  "forbidden turns skipped %ld, junctions where every way on was forbidden %ld | graph: restrictions %d matched %d, "
                  "banned turns %d", s->limit_edges, T.limit_pct * 100.0, T.vmax_kmh, T.limit_pct > 0.0 ? "" : ": OFF, class table",
                  s->ban_skips, s->ban_overrides, rc.loaded, rc.matched, rc.bans);
    }
    TD5_LOG_I(LOG_TAG, "[ROAMTRAFFIC] VERDICT %s:live min %d mean %.2f max %d target %d samples %ld | spawns %ld despawns %ld "
              "(far %ld dead-end %ld stuck %ld hold %ld off %ld unresident %ld lost %ld wreck %ld) | wrecks %ld | off-surface ticks %ld (%ld within 2 s of a racer "
              "contact, events %ld) | red violations %ld of %ld stop-line crossings at signals, red stops %ld | stuck>10s live %ld | "
              "yield waits %ld | turns L%ld S%ld R%ld, lane changes %ld | connector off-patch plans %ld | barrier passes %ld | racer-near ticks %ld | "
              "max lane offset %.2f m, vmax %.0f km/h, pose-vs-ground %.2f m | private %.1f -> %.1f MB (max %.1f, %d samples, early-half avg %.1f late-half avg %.1f) | "
              "traffic tick mean %.3f ms max %.2f ms %s",
              status == 2 ? "FAIL" : (status ? "WARN" : "PASS"), s->live_min, s->live_mean, s->live_max, s->target, s->samples,
              s->spawns, s->despawns, s->despawn_far, s->despawn_dead_end, s->despawn_stuck, s->despawn_hold, s->despawn_off,
              s->despawn_unres, s->despawn_lost, s->despawn_wreck, s->wrecks, s->off_ticks, s->off_ticks_contact, s->off_events, s->red_violations, s->sig_cross, s->sig_stops,
              s->stuck_live, s->yield_waits, s->turns[0], s->turns[1], s->turns[2], s->lane_changes, s->conn_off_plans, s->barrier_passes,
              s->racer_near, s->max_lat_m, s->max_kmh, s->max_ground_dy_m, T.priv0_mb, T.priv_mb, T.priv_max_mb, T.priv_n, early, late,
              tick_ms, T.tick_us_max / 1000.0, bad);
    return status;
}
#endif

/* DEV: the live traffic car nearest a WORLD point (24.8 units): slot, metres, its world y. -1 when none */
int td5_roam_traffic_nearest(int32_t wx, int32_t wz, double *dist_m, int32_t *wy)
{
    int i, best = -1;
    double bd = 1e300;
    for (i = 0; i < T.pool; i++) {
        const TD5_Actor *a;
        double d;
        if (T.car[i].state != RT_LIVE) continue;
        a = td5_game_get_actor(T.car[i].slot);
        if (!a) continue;
        d = hypot((double)(a->world_pos.x - wx), (double)(a->world_pos.z - wz)) / 256.0 / RT_M;
        if (d < bd) { bd = d; best = T.car[i].slot; if (wy) *wy = a->world_pos.y; }
    }
    if (dist_m) *dist_m = bd;
    return best;
}

void td5_roam_traffic_stats_reset(void)
{
    const int pool = T.st.pool;
    memset(&T.st, 0, sizeof T.st);
    T.st.pool = pool;
    T.st.live_min = 1 << 30;
    T.live_sum = 0.0;
    T.pop_spawn = T.pop_despawn = T.pop_spawn_rej = T.pop_despawn_held = T.pop_slow_fade = 0;
    memset(T.rej, 0, sizeof T.rej);       /* [roam QD] census */
    T.tries = T.budget_ticks = T.short_ticks = T.vis_n = T.hid_spawns = T.hid_despawns = T.lane_fits = T.lane_fit_none = T.lane_ahead_cuts = T.dead_short = 0;
    memset(T.vis_hist, 0, sizeof T.vis_hist);
    T.vis_sum = T.near_sum = T.ahead_sum = 0.0;
    T.dir_n = T.dir_against = T.dir_wrong = T.dir_rb_n = T.dir_rb_against = T.dir_skip_turn = T.dir_skip_end = T.dir_skip_par = 0;
    memset(T.hold_by, 0, sizeof T.hold_by);
    T.lane_end_skips = T.gap_refused = T.gap_dead = T.standoffs = T.bend_ticks = T.dir_skip_knock = T.off_free_2s = 0;   /* [round H HC] */
    T.st_t0 = (long)g_td5.simulation_tick_counter;
}

int td5_roam_traffic_find_red_stop(int *slot, double *cx, double *cz)
{
    int i;
    for (i = 0; i < T.pool; i++) {
        const RtCar *c = &T.car[i];
        TD5_RouteGNode N;
        if (c->state != RT_LIVE || c->seg != RT_SEG_EDGE || c->sig_g < 0 || !c->stop_req || !c->holding) continue;
        if (!td5_roam_route_graph_node_view(c->node, &N)) continue;
        if (slot) *slot = c->slot;
        if (cx) *cx = N.x;
        if (cz) *cz = N.z;
        return 1;
    }
    return 0;
}

#ifndef TD5RE_RELEASE
/* [F8e] DEV ram test: put a traffic-pool car at place (px,pz) heading yaw12, standing still, and hold it there until
 * td5_roam_traffic_dev_release(). The slot, or -1 when the pool has no free car. */
int td5_roam_traffic_dev_place(double px, double pz, int yaw12)
{
    RtCar *c = NULL;
    TD5_Actor *a;
    int i;
    if (!T.on || !td5_roam_active()) return -1;
    if (T.dev_mode) { for (i = 0; i < T.pool; i++) if (T.car[i].slot == T.dev_slot) c = &T.car[i]; }
    for (i = 0; i < T.pool && !c; i++) if (T.car[i].state == RT_PARKED) c = &T.car[i];
    if (!c) return -1;
    a = td5_game_get_actor(c->slot);
    if (!a) return -1;
    memset(&c->e, 0, sizeof *c - offsetof(RtCar, e));
    c->last_contact = -100000;
    c->born = (long)g_td5.simulation_tick_counter;
    rt_place_actor(c, a, px, pz, yaw12, 0.0);
    c->state = RT_LIVE;
    c->alpha = 255; c->fade = 0;
    T.dev_slot = c->slot; T.dev_mode = 1;
    return c->slot;
}
void td5_roam_traffic_dev_release(void) { if (T.dev_mode) T.dev_mode = 2; }
void td5_roam_traffic_dev_clear(void)
{
    int i;
    if (!T.dev_mode) return;
    for (i = 0; i < T.pool; i++) if (T.car[i].slot == T.dev_slot) rt_park(&T.car[i]);
    T.dev_mode = 0;
}
/* [round H HC] DEV: one line on a traffic slot's driver state (log only), "" when the slot is not a live traffic car */
void td5_roam_traffic_dev_describe(int slot, char *out, size_t n)
{
    const RtCar *c = rt_car_of(slot);
    if (!out || n == 0) return;
    out[0] = 0;
    if (!c || c->state != RT_LIVE) return;
    snprintf(out, n, "traffic slot %d seg=%s edge=%d d=%d k=%d s=%.1f m lat=%.2f off=%.2f offt=%.2f hold=%d why=%d hold_t=%ld still_t=%ld "
             "sig=%d stop_req=%d waiting=%d node=%d turn=%d ne=%d", c->slot, c->seg == RT_SEG_EDGE ? "edge" : "conn", c->e, c->d, c->k,
             c->s / RT_M, c->lat_m, c->off / RT_M, c->off_t / RT_M, c->holding, c->hold_why, c->hold_t, c->still_t, c->sig_g, c->stop_req,
             c->waiting, c->node, c->turn, c->ne);
    if (c->seg == RT_SEG_EDGE) { const TD5_Actor *a = td5_game_get_actor(slot); if (a) rt_diag_profile(c, a); }
}
#endif
