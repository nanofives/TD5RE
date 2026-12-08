/* ========================================================================
 * td5_selftest.c — in-session automated test suite (PORT-ONLY, DEV-ONLY)
 *
 * A frame-ticked "test director" hooked at the top of td5_game_tick().
 * In ONE process run it:
 *
 *   Phase A (screens): jumps through a curated list of frontend screens
 *     (td5_frontend_set_screen — the StartScreen harness path), waits for
 *     each to settle, and records the nav-reachability selftest result
 *     (frontend_nav_selftest_maybe, enabled via TD5RE_NAV_SELFTEST),
 *     active button count, and WARN/ERROR log deltas. Post-race screens
 *     (23..27) get fabricated results via td5_game_inject_demo_results().
 *
 *   Phase B (races): runs a matrix of scripted races by mutating the same
 *     g_td5.ini fields td5_frontend_auto_race_setup() consumes and
 *     re-arming ini.auto_race — the real MENU-state launch path. Each race
 *     runs N sim ticks under AutoThrottle (+ trace fast-forward), then
 *     exits via td5_game_selftest_end_race() (the pause-menu QUIT TO MENU
 *     sequence). Repeated identical Moscow races early and late in the
 *     matrix form the DEGRADATION reference series: working set, private
 *     bytes, GDI/USER objects, handle count, game-heap alloc balance and
 *     frame times are compared across repeats and drift beyond the
 *     (env-tunable) thresholds fails the suite.
 *
 *   Report: log/selftest_report.csv (one row per step, all metrics) +
 *     log/selftest_report.md (PASS/WARN/FAIL table + degradation
 *     verdicts). WinMain returns td5_selftest_exit_code() — nonzero on
 *     any FAIL — so scripts/CI can gate on the process exit code.
 *
 * Watchdogs at every wait state plus a global suite deadline guarantee
 * the process always terminates (CI can never hang on a wedged race).
 *
 * Enable: [SelfTest] Enabled=1 or --SelfTest=1 (+ --SelfTestSuite=1 for
 * the full matrix). Whole module is compiled out under TD5RE_RELEASE.
 * ======================================================================== */
#ifndef TD5RE_RELEASE

#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 1
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>     /* [round VE] fabs */
#include "td5_sound.h"   /* [round F FB] f-fb-voice-steal: siren state, mid-race bank reloads */

#include "td5re.h"
#include "td5_types.h"
#include "td5_selftest.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_game.h"
#include "td5_frontend.h"
#include "td5_pending.h"   /* force the pending overlay off before each race row */
#include "td5_save.h"
#include "td5_i18n.h"   /* [I18N] catalog robustness check (st_i18n_verdict) */
#include "td5_backend_capture.h"
#include "td5_rt.h"   /* pin the harness to LOW (RT render-only; avoids 8x-FF TDR) */
#include "td5_rt_bench.h"   /* [round F FC item 4] fc4-bench-rules */
#include "td5_light2.h"   /* [round UG] ug-shadow-visible toggles the sun-shadow pass */
#include "td5_chaos.h"   /* [CHAOS CO-OP] read-only rotation-step query + config reset */
#include "td5_input.h"   /* [CHAOS CO-OP] packed-axis constants for the fold check */
#include "td5_camera.h"  /* [CHAOS CO-OP] per-view solved camera pose (pane check) */
#include "td5_damage.h"  /* [round F FD wrecks] knocked-out racer query */
#include "td5_ai.h"      /* [R1026 K] pull-over latch query + dev plant (human-drive rows) */
#include "td5_physics.h" /* [round UB] collisions flag for the u5 rows */
#include "td5_roam_mode.h"   /* [roam F2-D] `roam` rows: arm a free-roam session */
#include "td5_roam_drive.h"  /* [roam F2-D] scripted drive + verdict */
#include "td5_replay.h"     /* [round F FB] the roam replay rows */
#include "td5_roam_tvcam.h" /* [round G GE] the TV camera row */
#include "td5_roam_ai.h"    /* [round F FB] the cc rows: COP MODE */
#include "td5_roam_race.h"   /* [roam F6-B] `roam-sprint` rows: scripted sprint + verdict */
#include "td5_roam_barrier.h"   /* [round VD] v9-barrier-no-shortcut: the barrier shortcut census */
#include "td5_roam_rebase.h" /* [roam F9b] the invariant checker carries its samples across a rebase */
#include "td5_roam_physics.h" /* [roam F9a] the roam provider's wheel / teleport counters for the invariant note */
#include "td5_roam_traffic.h" /* [roam F8] `roam-traffic` rows: ambient traffic verdict */
#include "td5_roam_ram_test.h"  /* [roam F8e] `roam-ram` row: ram parked traffic at 20..90 km/h */
#include "td5_roam_cops.h"    /* [roam F10] `roam-cops` rows: pursuit / escape / bust drive */
#include "td5_roam_handoff.h" /* [integ Q] the FREE ROAM setup's TRAFFIC / COPS prefs */
#include "td5_police.h"       /* [round H HH] `police` rows: the pursuit layer on a stock track */
#include "td5_ib_test.h"      /* [round I IB] i1/i3/i4 rows (td5_ib_test.c) */
#include "td5_render.h"  /* [CHAOS CO-OP] td5_render_actor_was_drawn (pane check)  */
#include "td5_hud.h"     /* [round VC] finishing-place digit draw counter */
#include "td5_asset.h"   /* [round Y YC] yc-montego-pool: the track-pool resolvers */
#include "td5_track.h"   /* [round X item 12] strip surface override report + live byte +0x01 FNV */
#include "td5_vfx.h"     /* [round Y YI] yi2-soft-smoke: smoke puffs on the player car */
#include "td5_race_state.h"                       /* read-only actor roster + progress queries */
#include "td5_ai_line.h"  /* [round Z ZC] zc-smart-line-*: the racing line + its read-only race stats */
#include "td5_mods.h"     /* [round F FF] ff-mods-* rows */
#include "td5_laneassist.h" /* [round I IA item 5] read-back: lane assist on + steering */
#include "td5_inputscript.h" /* [round I IA item 9] the pause rows press ESC and the menu keys */
#include "td5_script.h"   /* [round F FF item 2] ff-script-* rows */
#include "td5_carparam.h" /* [round F FF] TD5CP_OFF_TOP_SPEED */
#include "td5_trackgen.h" /* [round F FD feature 6] td5_trackgen_arch_span (fd6-arch-race) */
#include "../../../re/include/td5_actor_struct.h" /* full TD5_Actor (world_pos, velocity, airborne) */

#define LOG_TAG "selftest"

/* ------------------------------------------------------------------------
 * Step records
 * ---------------------------------------------------------------------- */

enum { ST_PASS = 0, ST_WARN = 1, ST_FAIL = 2 };

typedef struct {
    char     name[48];
    char     kind;            /* 'S' = screen, 'R' = race, 'D' = degradation verdict */
    int      status;          /* ST_PASS / ST_WARN / ST_FAIL */
    char     note[120];
    unsigned load_ms;         /* race: menu->race load; screen: ms to settle */
    unsigned run_ms;          /* total step wall time */
    unsigned frames;          /* frames sampled for the histogram */
    float    avg_ms, p95_ms;
    unsigned max_ms;
    int      sim_ticks;       /* race: sim ticks executed */
    int      buttons;         /* screen: active+enabled buttons */
    int      nav_reached, nav_navigable;   /* screen: nav-selftest result (-1 = n/a) */
    /* resource snapshot at step end + log deltas across the step */
    unsigned long long ws, ws_peak, priv_b;
    unsigned gdi, user_obj, handles, heap_allocs, heap_frees;
    unsigned d_warns, d_errs;
    int      repeat_group;    /* >0: member of a degradation series */
    int      skipped;         /* [round I IA item 7] SKIP: the row's subject cannot run here (status stays PASS for the
                               * exit code, the report says SKIP, never PASS) */
    int      finished;        /* row closed — a later recovery path must not
                               * overwrite a FAIL verdict (exit code already
                               * latched; a PASS rewrite would contradict it) */
} StepRow;

/* [round I IA item 1] the report array (s_rows) is sized from the row tables below, see ST_MAX_ROWS */

/* ------------------------------------------------------------------------
 * Scenario tables
 * ---------------------------------------------------------------------- */

/* [NEW SUITE 2026-08-07] Run depth: how far each scenario is driven before we
 * judge it. Most rows only need to reach green + settle (setup/spawn sanity +
 * option-took-effect); a few must see the cars MOVE; exactly one runs to a real
 * finish. Shorter depth = more deterministic + far cheaper session. */
typedef enum {
    ST_DEPTH_COUNTDOWN   = 0,  /* run to GAMESTATE_RACE + a short settle, then end */
    ST_DEPTH_RUN_5S      = 1,  /* run ~5 sim-seconds of racing */
    ST_DEPTH_RUN_FINISH  = 2,  /* run to the real finish / forced end-checkpoint */
    /* [CHAOS CO-OP 2026-09-30] ~20 sim-seconds. Added for the chaos rows, which
     * need a race long enough to contain a whole rotation cycle: the TIME
     * trigger fires at ST_CHAOS_PERIOD_SECS (10 s = 300 ticks) and then arms a
     * 3 s swap countdown (TD5_CHAOS_SWAP_COUNTDOWN_TICKS = 90), so the rotation
     * step only increments at ~390 RACING ticks — and the race's own 3-2-1 start
     * countdown runs before the chaos clock starts. RUN_5S (300) would end the
     * race before the first swap and the assertion below would be a false FAIL. */
    ST_DEPTH_RUN_20S     = 3,
    /* [roam F2-D] the scripted roam drives end themselves (td5_roam_drive_done); these are
     * only the leash: the junction tour is ~3 min of sim, the corner matrix ~160 runs of <= 20 s */
    ST_DEPTH_ROAM        = 4,
    ST_DEPTH_ROAM_CORNERS = 5,
    ST_DEPTH_ROAM_SPRINT = 6,    /* [roam F6-B] the sprint ends itself at the finish; leash only */
    ST_DEPTH_ROAM_SOAK   = 7,    /* [roam F8] the 10-min traffic soak ends itself; leash only */
    ST_DEPTH_ROAM_PARTIDO = 8,   /* [roam F9b] the partido drive ends itself on arrival; leash only */
    ST_DEPTH_RUN_100S    = 9     /* [round Z ZB] ~100 sim-seconds: a planted wedge / a far split-screen gap */
} StDepth;

/* -1 (or -2 where -1 is meaningful) = keep the boot-time base value. */
typedef struct {
    const char *name;
    int track;            /* frontend track index (TD6 conversions live at 26+) */
    int car;              /* -1 = base */
    int reverse;          /* -1 = base, 0/1 */
    int traffic, cops;    /* -1 = base */
    int laps;             /* -1 = base */
    int opponents;        /* -2 = base (-1 itself means "full grid") */
    int spectate;         /* -1 = base, N = AI spectator panes */
    int player_is_ai;     /* -1 = base */
    int auto_throttle;    /* -1 = base (base forces 1) */
    int natural_finish;   /* 1 = run to the real finish (results screen) */
    int repeat_group;     /* >0 = degradation series id */
    int players;         /* 0 = base/single, N>=2 = N local humans (split
                           * screen). td5_frontend.c:3246 turns humans>=2 into
                           * an N-way split for the harness, so this is the only
                           * knob needed to reach the split-screen paths.
                           *
                           * DELIBERATELY LAST in the struct: the table below
                           * uses positional initializers, so inserting a field
                           * mid-struct would silently shift every scenario's
                           * knobs by one. Appending means omitted rows get 0,
                           * which is exactly "single screen". */

    /* [NEW SUITE 2026-08-07] Per-scenario option overrides + run depth. All the
     * ints below use -1 = keep the boot base value, else an absolute game value
     * (st_apply_scenario applies each only when >= 0). The true CONSTANTS for
     * this suite (police ON, 3D-collisions ON, toughness OFF, deformation HIGH,
     * tutorial OFF, sfx muted) are pinned once at boot, NOT per row. */
    int game_type;         /* -1 base, else TD5_GameType (0 single race, 9 drag) */
    int difficulty;        /* -1 base, 0 easy / 1 hard */
    int checkpoint_timers; /* -1 base, 0 off / 1 on */
    int car_damage;        /* -1 base, 0 off / 1 on */
    int lane_assist;       /* -1 base, 0 off / 1 on */
    int auto_gearbox;      /* -1 base, 1 automatic / 0 manual */
    int span_offset;       /* -1 base(0), else start-span offset */
    int end_checkpoint;    /* 0 = none, N = force-finish at checkpoint N (RUN_FINISH) */
    int paint;             /* -1 base, else TD5 paint-scheme index */
    int td6_color;         /* -1 base(stock), else 0xRRGGBB TD6 body colour */
    int mp_mode;           /* -1 off, else TD5_MpGameMode (MP split-screen launch) */
    int mp_ai_players;     /* 0 off, else # AI-driven player panes (1 human + N AI) */
    int rt;                /* 0 = suite default (LOW), 1 = force RT HIGH for this row */
    int ff;                /* 0 = suite FF, else per-scenario fast-forward multiplier */
    int depth;             /* StDepth */
    /* [CHAOS CO-OP 2026-09-30] 0 = off, else 4/6/8 = launch this race as CHAOS
     * CO-OP with that many fabricated seats (TD5RE_CHAOS_FAKE_SEATS; the knob
     * is what makes a controllers-only mode reachable without N pads). The
     * trigger is pinned to TIME / ST_CHAOS_PERIOD_SECS so the swap does not
     * depend on where the car got to, and the row additionally asserts that a
     * rotation actually happened. Env knobs are set in st_apply_scenario and
     * cleared in st_reset_scenario_fields, so later rows are untouched. */
    int chaos_seats;
    /* [R1026 K 2026-10-12] HUMAN-driven row (Mariano: "after one or two races
     * joystick works but can't accelerate"). Every other row is driven by
     * player_is_ai or by auto_throttle, which writes the throttle AFTER the input
     * decode and so can never see a car whose throttle path is dead. 0 = not a
     * human row; else slot 0 is a HUMAN holding THROTTLE through the full input
     * decode as a PAD-SHAPED word (TD5RE_FAKE_PAD: packed axes + analog flags, the
     * shape a real pad produces), auto_throttle OFF, lane assist steering. The row
     * FAILS if the car does not reach ST_DRIVE_MIN_SPEED.
     *   1 = plain
     *   2 = a STALE pull-over latch is planted BEFORE the race launches (what a race
     *       ended/aborted mid pull-over leaves behind for the next race)
     *   3 = an ORPHAN latch (no cop behind it) is planted MID-race; it must be
     *       cleared within a few ticks and the car must keep accelerating */
    int human_drive;
    /* [roam F2-D 2026-10-16] GEO FREE ROAM rows. 0 = not roam. The race is launched as a free-roam
     * session at Plaza Moreno, La Plata (the click lands on the lawn: the spawn snap puts the car
     * on the road), slot 0 HUMAN with auto_throttle OFF, driven by td5_roam_drive_bits:
     *   1 = junction tour: >= 20 distinct junctions, brake to rest, then judge never-below-surface,
     *       rest height <= 5 cm, never stuck, never off-surface, rescues/pinches/teleports 0
     *   2 = corner matrix: 90 degree turns at up to 20 junctions per kind, held 40, held 80 and a
     *       braking driver from 80 km/h: 0 pinches / rescues on every pass, exit + not stuck on the
     *       braking pass (F2-E; nothing excused, 00064c21000864e3 was KNOWN until F2-E)
     *   3 = [F6-B] SPRINT, full: a saved ~2.3 km route (Diagonal 74, the Plaza Moreno ring, the Plaza
     *       Italia roundabout) planned, saved, reloaded, raced through the setup panel + the 3-2-1, with
     *       2 scripted wrong turns into closed mouths that a barrier must stop; spawn at the route START
     *   4 = [F6-B] SPRINT, smoke: ~0.4 km on Diagonal 74, 1 wrong turn
     *   5 = [F7] SPRINT + 5 AI, full: ~3.1 km (START 580 m further south), no wrong turns; every
     *       opponent finishes, none stuck > 5 s, finish order + gaps in the note
     *   6 = [F7] SPRINT + 5 AI, smoke: the smoke route with 5 opponents
     *   7 = [F8] TRAFFIC SOAK, full: the junction tour driven as a 2.4 km square (F3-B soak) for 600 s with ambient
     *       traffic: density held, 0 traffic off the surface (racer contacts excepted), 0 stuck > 10 s
     *       left on the road, private bytes flat, red-light violations counted (WARN when > 0)
     *   8 = [F8] TRAFFIC SOAK, smoke: the same for 90 s
     *   9 = [F8] SPRINT + 5 AI + traffic HIGH, smoke route: the sprint still finishes, traffic on the road */
    int roam;
    /* [round H HH] POLICE PURSUIT rows on a stock track (td5_police_test.c): 0 = not; slot 0 a HUMAN, lane assist
     * steers, the test's THROTTLE / BRAKE bits drive. 1 = smoke (low traffic), 2 = full (more traffic, 2 AI):
     * pursuit (pass a planted cop at speed), heat 3 -> roadblock ahead, escape (pursuers held back), a second
     * pursuit -> stop -> BUSTED 3 s hold -> released, drives off. */
    int police;
    /* [round TA 2026-11-08] item 3 "selected laps ignored": N > 0 = the race must run N laps. Stock track: the
     * row starts from a different lap count (the previous race's pick) and changes LAPS to N AFTER the game
     * type is configured, the menus' order (TD5RE_AUTORACE_LAPS_AFTER_CONFIG); asserts circuit_lap_count == N
     * and the player finished on lap N. Roam row: the circuit driver races N laps (TD5RE_ROAM_CIRCUIT_LAPS),
     * its own verdict checks player_laps == laps. */
    int laps_menu;
    /* [round UB 2026-11-08] targeted round-U checks (0 = none):
     *   3  u3-kph-default          KPH is the speed unit (no explicit MPH choice in the INI)
     *   4  u4-random-pick          RANDOM car + track rolled at launch: pools, the race ran the roll
     *   51 u5-traffic-timetrial    time trial runs the TRAFFIC / POLICE / COLLISIONS picked
     *   52 u5-options-after-config single race: COLLISIONS + CHECKPOINT TIMERS edited after the race type
     *   53 u5-copchase-traffic     cop chase: the TRAFFIC level edited after the race type
     *   54 u5-drag-difficulty      SP drag: the DIFFICULTY edited after the race type
     * [round UE 2026-11-08] Mariano's decisions on the UB / UC questions:
     *   61 ue-q1-copchase-notraffic cop chase with TRAFFIC OFF (set after the race type): empty road
     *   62 ue-hidden-rows           rows hidden / greyed per mode, no gap when DIRECTION hides
     *   63 ue-shadow-sun*           RT off: the sun-shadow pass casts from the sun the sky draws
     * [round UF 2026-11-08] follow-up:
     *   71 uf-mp-random             split-screen car grid: per-pane RANDOM rolls independently at launch
     * [round VA 2026-11-09]:
     *   83 v3-drag-no-highscore     after a real SP drag race: results QUIT -> main menu, no name entry
     * [round VC 2026-11-09]:
     *   106 v6-copchase-results     SP cop chase to its end: no finishing place drawn (item 5), and the results
     *                               table's BUSTED / ESCAPED per speeder match the race state (item 6) */
    int u_check;
    /* [round UC 2026-11-08] item 7: 1 = at race start the sun disc's direction, and a ring around it as wide as
     * the glare, maps to SKY texels of the panorama (td5_render_sky_sun_check against the td5_sky_sunpos.h
     * skyline). FAIL when any of it is over the painted backdrop, when the track draws no sun, or when the sky
     * has no table entry. */
    int sun_check;
    /* [round UG 2026-11-08] 1 = RT off, sun shadows on: during the countdown (static scene) capture the
     * frame with the screen-space sun-shadow pass, without it, and the pass drawn as an opaque mask
     * (black = shadowed, white = lit). PASS when a sane share of the receivers is shadowed AND those pixels
     * really got darker than the lit ones (the pass used to be dispatched yet multiply by 1.0). */
    int ug_check;
    /* [round VB 2026-11-09] item 4 "triangle shadows": 1 = RT off, sun shadows on, the car spawned under a
     * tunnel roof. During the countdown capture the sun-shadow pass drawn as its opaque mask; PASS when it marks
     * (almost) nothing shadowed in the scene area AND the roof probe saw the roof and faded the pass out. The
     * old pass drew hard-edged wedges there (TD5RE_SHADOW_ENCLOSURE=0 = the control, it must FAIL). */
    int vb_check;
    /* [round VE 2026-11-09] item 12, a free-roam race ends like a normal race (roam sprint rows, natural end:
     * no end hold, the sprint test stops at the line): 12 = after the line the race fades out (frames of the
     * place / star / fade), lands on the RESULTS screen whose table holds the race's own time and place,
     * OK leads to the post-race menu (5 entries, VIEW REPLAY greyed), RACE AGAIN re-runs the SAME route
     * (same hash + length) up to GO. Frontend frames of the table and the menu. Needs TD5RE_D3D12_CAPTURE=1
     * for the frames (the verdict does not). */
    int ve_check;
    /* [round F FB] 1 = a despawned (parked, invisible) traffic car planted in the racer's path: race ticks 30..89
     * 1500 raw units straight ahead of slot 0 (inside the slipstream cone), ticks 100..139 on top of slot 0 (an
     * anti-tunnel overlap). PASS when it never gave slot 0 a draft and was never moved sideways (X/Z) by a depenetration.
     * TD5RE_PHYS_SKIP_PARKED=0 is the control (it must FAIL). */
    int fb_check;   /* [round F FB] 2 = f-fb-voice-steal: a 10-car strip race (+ police), engine voices stolen mid-race;
                     * PASS when steals happened, the live audio buffers never rose past the race start's and the
                     * sirens the row switched on at the start stayed on through every steal */
    /* [round F FB item 5] free-roam WEATHER rows: 1 = RAIN (TD5RE_RAIN_GRIP's share), 2 = RAIN with the grip forced to
     * 100 (wet looks only: the tick hash must equal the dry twin's). PASS adds: the roads wet every tick, the session
     * weather RAIN, rain particles live in pane 0 (and pane 1 with 2+ humans), the grip share as asked */
    int wx_check;
    /* [round F FB item 3] city cop chase rows (ve_check 18): 1 = single player, the player cop, suspect 1 arrested
     * through the ram path at race tick 200, the rest escape; 2 = single player, 5 s head start and a 40 m escape:
     * every suspect LOST the cops; 3 = split screen on the 3 km casco sprint, the test player (slot 1) is an AI cop in COP MODE, no head start, no distance escape:
     * it arrests by ramming; 4 = split screen with INFECT: suspect 2 arrested at tick 200 turns into an AI cop. */
    int cc_check;
    /* [round X item 12] strip surface overrides (ApplyTrackStripAttributeOverrides 0x0042FB40):
     *   1 = a list applies: the load's report names list `strip_list` and the FNV-1a of byte +0x01 over
     *       the strip's own span count is `strip_fnv_on` (scratchpad x12_check_a.py, from the exe + the
     *       original zips); with TD5RE_STRIP_OVERRIDES=0 no list and `strip_fnv_raw`. The LIVE spans at
     *       the first race tick must give the same FNV. Drag (game_type 9) runs lengthened
     *       (TD5RE_DRAG_EXTRA): every live span, inserted ones included, must hold the list's one value.
     *   2 = no list (TD6, auto track): list 0, 0 spans changed, live FNV == raw FNV.
     *   3 = [round Z ZD item 1] port-only reverse circuit: forward list `strip_list` MIRRORED onto
     *       STRIPB (TD5RE_STRIP_OVERRIDES_REV_MIRROR). Same FNV test as 1 plus the FNV of byte +0x02
     *       (lane masks, mirrored too): `strip_fnv_lane_on` / `_raw`, load and live. Expected values
     *       from verify/zd1_rev_overrides.py. With either knob at 0: no list, raw FNVs. */
    int strip_check;
    int strip_list;
    unsigned strip_fnv_on, strip_fnv_raw;
    unsigned strip_fnv_lane_on, strip_fnv_lane_raw;
    /* [round Y YI 2026-12-01] lighting / render rows (0 = none):
     *   1 yi1-mt-pane-lights : 4 panes, ThreadedPanes ON, scene forced dark. PASS = the threaded path
     *                          ran, the per-pane deferred-pass hook ran once per pane per threaded
     *                          frame, and it had dynamic lights (headlights) to apply.
     *                          TD5RE_MT_PANE_LIGHTS=0 = the control (no hook runs: FAIL).
     *   2 yi2-soft-smoke     : tyre smoke spawned at the player car's rear wheels every other tick. PASS = smoke drew
     *                          and every smoke draw got the scene depth (the D3D12 read-only bind).
     *                          TD5RE_SOFT_PARTICLES=0 = the control (0 binds: FAIL).
     *   3 yi3-rt-warmup      : RT HIGH. PASS = the loading screen ran the TLAS + trace warmup (2 frames);
     *                          the note lists the first 10 race frame times (ms).
     *                          TD5RE_RT_WARMUP_TRACE=0 = the control (FAIL). */
    int y_check;
    /* [round F FC 2026-12-03] ray tracing features (0 = none):
     *   1 fc1-roam-rt : free roam at LIGHTING HIGH (RT forced on), the 2.4 km traffic tour for 45 s real time
     *                   (TD5RE_SELFTEST_FC1_SECS), world-origin rebase every tile. PASS = RT stayed active in roam,
     *                   >= 4 city tiles were fed to the ray tracer, the TLAS held tiles (instances > actors), no BLAS
     *                   allocation failed, no fallback to LOW, the worst frame's tile feed stayed under the budget
     *                   (TD5RE_RT_ROAM_FEED_MS_MAX), at least one rebase happened with tiles fed (instance
     *                   transforms moved), VRAM grew less than 768 MB over the drive.
     *                   TD5RE_RT_ROAM=0 = the control (roam runs LOW: FAIL).
     *   3 fc3-pool-1..5 : five RT races in a row on five tracks (5 s each, real time). PASS = RT ran the whole race
     *                   and, with the BLAS / staging pool on, every BLAS and every mesh upload of the race (load
     *                   included) came from the pool: 0 committed creations. The note: load ms is the report
     *                   column; pool hits, committed creations and their CPU ms, pool chunks / MB, peak local VRAM.
     *                   TD5RE_RT_BLAS_POOL=0 = the control (one committed resource per BLAS / upload: FAIL).
     *   5 fc5-warm-psos : Moscow at LIGHTING MEDIUM (half-res: the upsample PSOs), 5 s real time. PASS = no pipeline
     *                   (draw PSO, DXR composite / compute PSO) was built from the first race tick to the end:
     *                   the loading screen built them all. TD5RE_PSO_PREWARM=0 + TD5RE_RT_COLD_PREWARM=0 = the
     *                   control (the first frames build them: FAIL). */
    int fc_check;
    /* [round G GD] free-roam ray tracing + car shadows (0 = none):
     *   4 gd4-shadow-blob : Edinburgh (OVERCAST sky), RT off, CAR SHADOWS conforming blob. PASS = at least 2 cars
     *                     measured and every car's 50%-dark shadow is at most 1.10 x the car mesh's length and
     *                     1.25 x its width (the original's sprite: 1.00 x 1.24), on an overcast sky.
     *                     TD5RE_SHADOW_CONTACT_SPREAD=175 = the control (1.43 x 1.57: FAIL).
     *   5 gd4-shadow-quad : the same with CAR SHADOWS = the legacy quad (control 175: 1.74 x 2.16, FAIL).
     *   3 gd3-roam-rt-shadow  : free roam at LIGHTING HIGH, SUN SHADOWS on, the traffic tour for 15 s
     *                     (TD5RE_SELFTEST_GD3_SECS). PASS = RT ran, every TLAS frame fed the cars as sun-shadow
     *                     casters, and not one car blob / quad was drawn while RT was on (some were skipped).
     *                     TD5RE_ROAM_RT_CAR_SHADOW=0 = the control (blobs drawn under RT, cars not casting: FAIL).
     *   2 gd3-roam-low-shadow : the same at LIGHTING LOW. PASS = blobs drawn, none under RT, no car cast.
     *   1 gd1-roam-radius : free roam at LIGHTING HIGH, 30 s tour, frame target pinned at 30 Hz (33 ms: room to
     *                     spare), start radius 300 m. PASS = the controller judged >= 10 windows, grew the radius at
     *                     least twice and never shrank it, it stayed inside [min, max], no tier drop, RT on the
     *                     whole drive (growth stops once every streamed tile is fed: the note's full= count).
     *                     TD5RE_RT_ROAM_RADIUS_M=700 = the control (fixed radius: no growth, FAIL).
     *   6 gd2-roam-fallback : the same with the target pinned at 100000 Hz (0.01 ms: never met), 500 ms windows and
     *                     the STRICT budget (TD5RE_RT_ROAM_BUDGET_STRICT=1: refresh only, the CPU ignored).
     *                     PASS = the radius went down to the minimum FIRST, then one drop to MEDIUM, then one to LOW
     *                     (RT off for the session), and the session end put the player's LIGHTING tier back.
     *                     TD5RE_RT_ROAM_AUTO_TIER=0 = the control (radius at the minimum, no tier drop: FAIL).
     *   7 gd2-roam-cpu-bound : the 1000 Hz target with the DEFAULT budget (max of refresh, frame cap, CPU frame
     *                     p90, and only when the GPU paces the presented frames) and the CPU made the limit
     *                     (TD5RE_RT_ROAM_TEST_CPU_MS=25: a 25 ms spin a frame). PASS = no shrink, no tier drop, the
     *                     budget followed the CPU (> 20 ms). TD5RE_RT_ROAM_BUDGET_STRICT=1 = the control (FAIL). */
    int gd_check;
    /* [round Z ZF 2026-12-02] (0 = none):
     *   601 zf1-td6-timer-off         : Rome, RACE OPTIONS CHECKPOINT TIMERS OFF, full AI field, 20 s. PASS = the
     *                                   TD6 checkpoint timer is not armed (no countdown digit: g_special_encounter 0),
     *                                   no slot times out, every slot's timer is the disabled 0x7FFF.
     *                                   TD5RE_TD6_CP_OBEY_OPTION=0 = the control (timer armed: FAIL).
     *   602 zf1-td6-timer-budget-rome : Rome, timers ON, full AI field, Hard, run until EVERY car finished or timed
     *                                   out (TD5RE_RACE_WAIT_ALL_AI). PASS = the timer was armed, every slot finished
     *                                   on the line, none timed out, and every slot's least VIRTUAL time left (budget
     *                                   so far - race time, at each banner and the line) is >= 0: the original runs the
     *                                   timer for the player only (0x0040A2DC), so this says whether the AI field would
     *                                   have made it. Note: " sN fin vS" per slot. TD5RE_TD6_CP_SIZED=0 = the control
     *                                   (the flat 90 s + 30 s per banner: slot 0 times out).
     *                                   DEV measurement: TD5RE_SELFTEST_ZF1_TRACK=32..36 (Paris, New York, Rome, Hong
     *                                   Kong, London), TD5RE_SELFTEST_ZF1_DIFF=0..2 run the same row elsewhere.
     *   A full TD6 race trips the 450-frame airborne invariant (the port's airborne_frame_counter adds up over
     *   the race's jumps, see yh2r), so 602 lifts that one limit. */
    int z_check;
    /* [round Z ZC 2026-12-02] SMART racing line rows (td5_ai_line.c), SMART AI, line stats forced on:
     *   STALL (integ round Z): the progress watch's rule, < 2 spans in 90 ticks (td5_ai_line.c); it was
     *   < 24 u/t for 45 ticks (TD5RE_AI_LINE_STALL_SPEED=1). Planted control: TD5RE_SELFTEST_ZC_PLANT_STOP.
     *   1 zc-smart-newcastle-shipped : Newcastle forward, full field, 2 laps, the SHIPPED config. PASS = slot 0
     *                               finished, NO car stalled or spun. [round F FF item 3] The line is now ON
     *                               there by k_line_tracks_default (RREF 80000 + PAD_SPEED 1): 0 stalls 0 spins,
     *                               and the old forced-line control (TD5RE_SELFTEST_ZC1_FORCE_LINE=1), which used
     *                               to FAIL on the span ~276 wall hit, PASSES. Line-off control:
     *                               TD5RE_AI_SMART_LINE=0.
     *   2 zc-line-forced-tokyo    : FORCED config (Tokyo is off the list, the row forces the line on): slot 0
     *                               alone, natural finish. PASS = the line was built and slot 0 finished under
     *                               ZC_TOKYO_MAX_TICKS (TD5RE_AI_SMART_LINE=0 is the control, it must FAIL).
     *   3 zc-smart-line-bern-rev  : Bern REVERSE (config 12r, line ON by the list; was Washington 14r before
     *                               round F FF), full field,
     *                               natural finish, default knobs. PASS = the line is on, slot 0 finished under
     *                               ZC_WASH_MAX_TICKS, NO car stalled or spun. Controls: TD5RE_AI_SMART_LINE=0
     *                               (line off: misses the tick limit) and the planted stop must FAIL.
     *   4 g2-rain-*                : [round G GC item 2] a stock RAIN track (LEVELINF weather 0), full field, natural
     *                               finish, the rain scope forced to "every rain race" for the row: PASS = the race's
     *                               weather is RAIN, the wet grip is on (td5_weather_grip_pct < 100 on a strip race),
     *                               slot 0 finished. The note has every car's finish tick, stalls and spins (the dry
     *                               race stalls too: 6 on Moscow, 3 on Keswick, so stalls are reported, not judged).
     *                               Control: TD5RE_SELFTEST_G2_CITY_ONLY=1 (grip 100 on a strip race) must FAIL.
     *   5 g5-smart-line-honolulu   : [round G GC item 5] Honolulu forward (config 8, off the round F FF list), full
     *                               field, natural finish, default knobs: PASS = the line is on by default and slot 0
     *                               finished. Control: TD5RE_SELFTEST_G5_SHIPLIST=1 (the old list: line off) must FAIL. */
    int zc_check;
    /* [round F FF] MODS folder rows, 1..5 (see st_ff_arm): ff-mods-order, -override, -broken,
     * -escape, -disabled. The fixture is judged before the race; the race runs with it live. */
    int mods_check;
    /* [round G GE] free-roam replay camera + time trial rows (docs/plans/ROUND_G_GE_roam_tt_replay.md):
     *   1 g-ge-roam-tvcam      : the replay field row (ve_check 15) judged on the TV camera too: 3+ street shots, both
     *                            corners and kerbs allowed, 0 ticks with the eye off the streets / under a deck, the car in
     *                            sight 90%+ of the street-shot ticks, the chase camera between; frames of 5 shots;
     *   2 g-ge-tt-menu-only    : the smoke sprint started through R (td5_roam_race_start_prefs): TIME TRIAL refused (-1),
     *                            SPRINT started (1), then driven to the finish;
     *   3 g-ge-tt-traffic      : TIME TRIAL with TRAFFIC LOW from no best (after f-fb-tt-first): FIRST, its id is not the
     *                            traffic-off id (records apart), traffic was on the road;
     *   4 g-ge-tt-traffic-again: the same again: NOT BEATEN +0.00, the ghost posed every tick on the player with traffic;
     *   5 g-ge-tt-via          : the same START and FINISH through a detour: the traffic-off record (same id) is the
     *                            best shown, other streets, the ghost drawn (frames);
     *   6 g-ge-tt-reverse      : FINISH to START: another record (another id), FIRST.
     * Run 2..6 after f-fb-tt-first and f-fb-tt-again (they read its record). */
    int ge_check;
    /* [round G GA] 1 = the row runs only when TD5RE_SELFTEST_ROWS names it (never in the smoke or full suite):
     * a measuring row for an OPEN problem, which would fail the suite until that problem is fixed. */
    int named_only;
    /* [round H HC] the free-roam traffic soak (roam 10/11) pinned: spawn at the Museo (ST_ROAM_MUSEO_*), traffic seed
     * hc_seed - 1 (0 = the drive's usual spawn and the knob seed). Row hc1-museo-traffic. */
    int hc_seed;
    /* [round I IB] TD5_IB_TEST_* (td5_ib_test.c): 1 i1-stop-span, 3 i3-split-voices, 4 i4-fe-renderscale; 0 = none */
    int ib_check;
} RaceScenario;

/* [round H HC] the Museo de La Plata spawn (Paseo del Bosque), where round G GA found the traffic faults */
#define ST_ROAM_MUSEO_LAT (-34.9086)
#define ST_ROAM_MUSEO_LON (-57.9263)

/* Plaza Moreno, La Plata (the lawn between the cathedral and the town hall) */
#define ST_ROAM_LAT  (-34.9214)
#define ST_ROAM_LON  (-57.9545)

/* Peak |longitudinal speed| (FP_TRUNC units; a held-throttle human car measures 84
 * at 0.8 s and 270+ at 1.8 s after GO) a human row must reach. */
#define ST_DRIVE_MIN_SPEED  120

/* [CHAOS CO-OP 2026-09-30] Pinned chaos-row knobs. TIME (3) is the only trigger
 * whose firing is independent of track class and of how far the cars drove, so
 * it is the deterministic one to gate on; 10 s is the shortest legal period. */
#define ST_CHAOS_TRIGGER_TIME  "3"
#define ST_CHAOS_PERIOD_SECS   "10"

/* [NEW SUITE 2026-08-07] Deterministic breakage-detector matrix (replaces the
 * old golden/degradation matrix). Every row runs with the fixed CRT seed pinned
 * (selftest_deterministic) so traffic/AI RNG is reproducible, and is judged by
 * the invariant damage-checker (st_invariants_*) rather than golden hashes —
 * robust to intentional physics/AI tuning. Combos are a curated covering array:
 * every race-option VALUE appears >=1 (most value-pairs too), tracks/cars/game
 * modes distributed across the rows. `depth` keeps the session short: most rows
 * only reach the countdown, a few run ~5s, exactly one runs to a real finish.
 *
 * Suite CONSTANTS (pinned at boot, NOT per-row): police ON, 3D-collisions ON,
 * car toughness OFF, deformation HIGH, tutorial OFF, SFX muted.
 *
 * Fields omitted from a row default to 0; st_apply_scenario only APPLIES the
 * option ints when >= 0 (so -1 = keep base). Smoke tier = first ST_SMOKE_RACES.
 *
 * DEFERRED to increment 2 (need new engine plumbing, not yet wired): MP-mode
 * split-screen rows (mp_mode_config bypass), TD5 no-paint / TD6 non-default
 * colour, and the frontend enter-via-button + MP-lobby-workflow scenarios. */
static const RaceScenario k_races[] = {
    /* ---- Block 1: SP race-option covering array (game_type single race) ---- */
    { .name="race-r1-baseline-min", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="race-r2-stress-max", .mp_mode=-1,    .track=5,  .car=-1, .game_type=0, .player_is_ai=1,
      .reverse=1, .traffic=4, .opponents=9, .difficulty=1,
      .checkpoint_timers=1, .car_damage=1, .lane_assist=0,
      .auto_gearbox=0, .depth=ST_DEPTH_RUN_5S },
    { .name="race-r3-td6-recolour", .mp_mode=-1,  .track=32, .car=-1, .game_type=0, .player_is_ai=1,
      .reverse=1, .traffic=0, .opponents=5, .difficulty=1,
      .checkpoint_timers=1, .car_damage=1, .lane_assist=0,
      .auto_gearbox=1, .td6_color=0xE01010, .depth=ST_DEPTH_COUNTDOWN },
    { .name="race-r4-td6-circuit", .mp_mode=-1,   .track=26, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=5, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="race-r5-paint-variant", .mp_mode=-1, .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=9, .difficulty=1, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .paint=1, .depth=ST_DEPTH_COUNTDOWN },
    /* [roam F2-D] in the smoke tier (ST_SMOKE_RACES = 7 with roam-sprint-smoke): free roam in the casco, scripted junction tour */
    { .name="roam", .mp_mode=-1,                  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=1, .depth=ST_DEPTH_ROAM },
    /* [roam F6-B] in the smoke tier too: a short sprint with one blocked wrong turn */
    { .name="roam-sprint-smoke", .mp_mode=-1,     .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=4, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F7] smoke tier: the short sprint with 5 AI opponents (grid behind START, all must finish) */
    { .name="roam-sprint-ai-smoke", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=6, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F9a] smoke tier: a 2-lap 0.6 km block loop with 3 AI (the lap counter, the closing leg, save/load of type + laps) */
    { .name="roam-circuit-smoke", .mp_mode=-1,    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=8, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam RA] smoke tier: the short sprint in SPLIT SCREEN, 2 humans + 4 AI: slot 0 driven by the sprint test, P2 a
     * simulated test player (mp_ai_player_mask) driven by the roam route driver; every human finishes, a pane each */
    { .name="roam-sprint-mp2",       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=1, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam RA] smoke tier: the 2-lap block loop in split screen, 2 humans + 3 AI: every human runs both laps */
    { .name="roam-circuit-mp2",      .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=1, .roam=19, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F8] smoke tier: 90 s of free roam with ambient traffic (the tour as a square round the spawn) */
    { .name="roam-traffic-smoke", .mp_mode=-1,    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=11, .depth=ST_DEPTH_ROAM_SOAK },
    /* [roam F10] smoke tier: speed past a parked patrol -> pursuit -> escape by distance; pass a second one, stop ->
     * bust, fine, back on the street (no ambient traffic) */
    { .name="roam-cops-smoke", .mp_mode=-1,       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=14, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [round H HH] smoke tier: free roam's police in a normal race (Moscow, POLICE on, low traffic, solo):
     * pursuit, heat 3 + roadblock, escape, bust + release. FF 4: a human car at 265 km/h moves ~20 m per frame at
     * the suite's 8x, so one 12-tick frame trips the invariant's 8000-unit jump WARN with no teleport at all
     * (td5_police_test.c logs any single-tick move over 6 m: none) */
    { .name="police-smoke", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=1, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .police=1, .depth=ST_DEPTH_ROAM_SPRINT },   /* [round I IA item 6] suite FF again: the jump check is per sim tick */
    /* [round I IA item 9] smoke had neither a split-screen race nor the auto track: one countdown row each */
    { .name="ia9-smoke-split", .mp_mode=0, .mp_ai_players=1, .track=0, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN },
    { .name="ia9-smoke-autotrack", .mp_mode=-1, .track=60, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0,
      .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN },
    { .name="race-r6-circuit-mix", .mp_mode=-1,   .track=5,  .car=-1, .game_type=0, .player_is_ai=1,
      .reverse=1, .traffic=4, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=1, .lane_assist=0,
      .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN },
    /* Lane assist is a HUMAN steering aid — meaningless on an AI car and it
     * fights a reversed line. So this row is the ONLY human-driven one
     * (player_is_ai=0): AutoThrottle drives the gas, lane assist does the
     * steering, forwards, long enough to actually steer (RUN_5S). Still fully
     * deterministic under the pinned seed. */
    { .name="race-r7-lane-assist", .mp_mode=-1,   .track=1,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=1, .auto_gearbox=0,
      .depth=ST_DEPTH_RUN_5S },
    { .name="race-r8-drag",          .track=19, .car=-1, .game_type=9, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=0,
      .mp_mode=-1,   /* [round UB] an omitted mp_mode is 0: the AutoRace MP override locked RACE and cleared drag */
      .depth=ST_DEPTH_RUN_5S },

    /* ---- Block 2: MP-mode split-screen (1 human + N AI panes, N=1/4/8 -> 2/5/9
     * total). mp_mode drives the MP game mode; mp_ai_players makes AI-driven
     * panes. Mostly COUNTDOWN (confirm N-pane split + roster + mode setup spawn
     * sane, no crash); the mode-mechanic rows run RUN_5S. TD5_MpGameMode:
     * RACE=0 CUP=1 TRAFFIC_BATTLE=2 COP_CHASE=3 DRAG_RACE=4. ---- */
    { .name="mp-race-2p",   .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=0, .mp_ai_players=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-race-5p",   .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=0, .mp_ai_players=4, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-race-9p",   .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=0, .mp_ai_players=8, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-cup-2p",    .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=1, .mp_ai_players=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-cup-5p",    .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=1, .mp_ai_players=4, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-cup-9p",    .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=1, .mp_ai_players=8, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-battle-2p", .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=2, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=2, .mp_ai_players=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-battle-5p", .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=2, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=2, .mp_ai_players=4, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-battle-9p", .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=2, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=2, .mp_ai_players=8, .depth=ST_DEPTH_RUN_5S },
    { .name="mp-cop-2p",    .track=0,  .car=-1, .game_type=8, .player_is_ai=1, .traffic=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=3, .mp_ai_players=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-cop-5p",    .track=0,  .car=-1, .game_type=8, .player_is_ai=1, .traffic=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=3, .mp_ai_players=4, .depth=ST_DEPTH_RUN_5S },
    { .name="mp-cop-9p",    .track=0,  .car=-1, .game_type=8, .player_is_ai=1, .traffic=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=3, .mp_ai_players=8, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-drag-2p",   .track=19, .car=-1, .game_type=9, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=4, .mp_ai_players=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-drag-5p",   .track=19, .car=-1, .game_type=9, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=4, .mp_ai_players=4, .depth=ST_DEPTH_COUNTDOWN },
    { .name="mp-drag-9p",   .track=19, .car=-1, .game_type=9, .player_is_ai=1, .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=4, .mp_ai_players=8, .depth=ST_DEPTH_COUNTDOWN },

    /* ---- Block 2b: CHAOS CO-OP (2026-09-30) ------------------------------------
     * One car per TEAM, many seats per car (docs/plans/CHAOS_COOP_MODE_PLAN.md).
     * chaos_seats fabricates the seat table via TD5RE_CHAOS_FAKE_SEATS, which
     * also collapses the race to 2 cars / 2 panes and 0 AI opponents at race
     * init — so mp_mode / mp_ai_players / players are deliberately NOT set here;
     * setting them would fight that block. 4 seats = 2 teams of 2 (STEER +
     * PEDALS), 8 seats = 2 teams of 4 (LEFT/RIGHT/THROTTLE/BRAKE), i.e. the two
     * ends of the role table. Moscow, no traffic, no opponents.
     *
     * player_is_ai=1 (as in every other MP row) puts BOTH car slots on AI
     * autopilot, so the cars actually drive and the invariant checker's
     * "no progress" signal stays clean. That means these rows exercise the
     * rotation / seat-table / HUD / lifecycle path, NOT human input through the
     * fold: all fake seats are bound to device 0 and nothing presses anything.
     * Per-seat input is a MANUAL check with real pads (pending_to_test.csv).
     * Judged by the shared invariant checker plus the chaos rotation assertion
     * in SS_RACE_POST_MENU. */
    { .name="chaos-coop-4seat", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .chaos_seats=4, .depth=ST_DEPTH_RUN_20S },
    { .name="chaos-coop-8seat", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .chaos_seats=8, .depth=ST_DEPTH_RUN_20S },

    /* ---- Block 3: game overrides ---- */
    { .name="ovr-span-offset-500", .mp_mode=-1,   .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .span_offset=500, .depth=ST_DEPTH_COUNTDOWN },
    { .name="ovr-span-offset-1000", .mp_mode=-1,  .track=32, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .span_offset=1000, .depth=ST_DEPTH_COUNTDOWN },
    /* Speed sweep — physics is fixed-timestep, so 1x/2x/4x must all pass the
     * same invariants; a difference means fast-forward perturbs the sim. */
    { .name="ovr-speed-1x", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .ff=1, .depth=ST_DEPTH_RUN_5S },
    { .name="ovr-speed-2x", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .ff=2, .depth=ST_DEPTH_RUN_5S },
    { .name="ovr-speed-4x", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .ff=4, .depth=ST_DEPTH_RUN_5S },
    /* [round I IA item 4] DEGRADATION SERIES (st_degradation_verdicts): the same race repeated in one process; the
     * private-bytes, frame-time, GDI / handle and game-heap checks only exist for a series (no row set .repeat_group
     * before round I, so none of them ran). Group 1: one strip race x4 (Moscow, 5 s). Group 2: the smoke roam sprint
     * x3. Prove the checks fire: TD5RE_SELFTEST_INJECT_LEAK_MB / _HANDLES / _HEAP / _FRAME_MS (DEV, st_deg_inject). */
    { .name="ia4-deg-strip-1", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .repeat_group=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="ia4-deg-strip-2", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .repeat_group=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="ia4-deg-strip-3", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .repeat_group=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="ia4-deg-strip-4", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .repeat_group=1,
      .depth=ST_DEPTH_RUN_5S },
    { .name="ia4-deg-roam-sprint-1", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=0, .traffic=0,
      .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=4, .repeat_group=2, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="ia4-deg-roam-sprint-2", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=0, .traffic=0,
      .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=4, .repeat_group=2, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="ia4-deg-roam-sprint-3", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=0, .traffic=0,
      .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=4, .repeat_group=2, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [round I IA item 9] coverage rows (st_ia_*): VIEW REPLAY after a stock race, the ERA cup to its end with the
     * cup save read back, the pause menu's CONTINUE / RESTART RACE / QUIT TO MENU */
    { .name="ia9-replay-stock", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .end_checkpoint=1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    /* [round I IB2 item 2] a full-suite row again: races run == the cup's schedule length (Era 5) and race i on the
     * schedule's track i (1,2,3,15,8). Round I measured 6 races, all on track 1, before the game fix
     * (TD5RE_CUP_NEXT_PEEK=0 / TD5RE_CUP_SCHEDULE_TRACK=0 are the controls, each must FAIL). */
    { .name="ia9-cup-era", .mp_mode=-1, .track=1, .car=-1, .game_type=2, .player_is_ai=1, .traffic=0, .opponents=-2,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .end_checkpoint=1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    { .name="ia9-pause-resume", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .depth=ST_DEPTH_RUN_5S },
    { .name="ia9-pause-restart", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .depth=ST_DEPTH_RUN_5S },
    { .name="ia9-pause-quit", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .depth=ST_DEPTH_RUN_5S },
    /* [R1026 K] Four CONSECUTIVE human-driven races, throttle held through the real
     * input decode as a pad-shaped word. Row 2 starts with a stale pull-over latch
     * (carried from a race that ended mid pull-over); row 3 gets an orphan latch
     * mid-race; row 4 proves the session is still healthy afterwards. */
    { .name="pad-throttle-chain-1", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .human_drive=1, .depth=ST_DEPTH_RUN_5S },
    { .name="pad-throttle-chain-2", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .human_drive=2, .depth=ST_DEPTH_RUN_5S },
    { .name="pad-throttle-chain-3", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .human_drive=3, .depth=ST_DEPTH_RUN_5S },
    { .name="pad-throttle-chain-4", .mp_mode=-1,  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .human_drive=1, .depth=ST_DEPTH_RUN_5S },
    /* [roam F2-D] the corner matrix in the free-roam casco (full suite only): up to 20 junctions per
     * kind at 40 and 80 km/h. Own session, so a wedge cannot bleed into the junction tour. */
    { .name="roam-corners", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=2, .depth=ST_DEPTH_ROAM_CORNERS },
    /* [roam F6-B] the full sprint (full suite only): >= 8 junctions incl. a diagonal and two plazas,
     * 2 wrong turns blocked by barriers, 0 pinches / stuck */
    { .name="roam-sprint", .mp_mode=-1,           .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=3, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F7] 5 AI opponents on a 3.1 km casco sprint (>= 10 junctions, Diagonal 74, the Plaza Moreno and
     * Plaza Italia rings): every opponent finishes, none stuck > 5 s, no chassis past a barrier */
    { .name="roam-sprint-ai", .mp_mode=-1,        .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=5, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F9a] 3 laps of a ~1.5 km loop round Plaza Italia with 3 AI: every racer finishes 3 laps, lap counts never
     * jump, none stuck; also the figure-8 census (both crossing directions open) and the lap tracker simulation */
    { .name="roam-circuit", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=7, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam RA] full suite: the short sprint in a 4-pane split screen, 4 humans + 2 AI (P2..P4 simulated test players):
     * every human finishes, a pane each, the 4-pane frame time in the report */
    { .name="roam-sprint-mp4",       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=3, .roam=20, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam RA] full suite: the 2-lap block loop in a 4-pane split screen, 4 humans + 2 AI: every human runs both laps */
    { .name="roam-circuit-mp4",      .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=3, .roam=21, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F8] the 10-minute free-roam traffic soak (full suite only) */
    { .name="roam-traffic", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=10, .depth=ST_DEPTH_ROAM_SOAK },
    /* [round H HC item 1] the same 10-minute soak pinned at the Museo spawn with traffic seed 5 (full suite only): before
     * round H HC the drive stood nose to nose with traffic cars on a one-way and in a junction for 120 s at a time (the
     * hold limit) and FAILed "timeout before the junction count", and cars were lost in edge 970's 88 deg bend */
    { .name="hc1-museo-traffic", .mp_mode=-1,     .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=10, .depth=ST_DEPTH_ROAM_SOAK, .hc_seed=6 },
    /* [roam F8] the smoke sprint with 5 AI and traffic HIGH (full suite only): it still finishes */
    { .name="roam-sprint-traffic", .mp_mode=-1,   .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=12, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F10] the cops pursuit / escape / bust drive with ambient traffic on (full suite only) */
    { .name="roam-cops", .mp_mode=-1,             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=13, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam G1b] police roadblocks (full suite only): heat 3 puts a block across the street ahead; through its gap,
     * stop 7 m short of it -> bust at the block, turn away from one -> detour; each block is removed afterwards */
    { .name="roam-cops-roadblock", .mp_mode=-1,   .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=17, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [round H HH] full suite: the police drive with more traffic and 2 AI racers on Moscow */
    { .name="police", .mp_mode=-1,                .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=3, .opponents=2, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .police=2, .depth=ST_DEPTH_ROAM_SPRINT },   /* [round I IA item 6] suite FF */
    /* [round TB, 2026-11-08] one targeted row per police item (full suite only; run alone with TD5RE_SELFTEST_ROWS).
     * t4 / t5 / t6 share one short drive on Moscow (td5_police_test.c TB modes): pass a planted cop at speed, plant 2
     * idle cops 20 / 32 spans behind at heat 1, hold 6 s (FF 2: at 4 the 265 km/h car trips the 8000-unit
     * jump WARN, see police-smoke). No rebase check for t6-cops-join-roam (a 3 s window). t4: the race minimap drew chasing cops in both blink colours.
     * t5: the race pursuit panel drawn, its HEAT / COPS line never. t6: 3 pursuers within 4 s at heat 1, the 2 behind
     * by the behind-join rule. t6-cops-join-roam: free roam, 3 pursuers within 3 s of the pursuit start. */
    { .name="t4-minimap-cops", .mp_mode=-1,       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=1, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .police=3, .depth=ST_DEPTH_ROAM_SPRINT },   /* [round I IA item 6] suite FF */
    { .name="t5-race-panel", .mp_mode=-1,         .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=1, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .police=4, .depth=ST_DEPTH_ROAM_SPRINT },   /* [round I IA item 6] suite FF */
    { .name="t6-cops-join", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=1, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=1, .auto_gearbox=1,
      .police=5, .depth=ST_DEPTH_ROAM_SPRINT },   /* [round I IA item 6] suite FF */
    { .name="t6-cops-join-roam", .mp_mode=-1,     .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=24, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [round Y YK item 2] full suite: free roam, no traffic, the player still at the spawn; a cop placed out of sight 30..75 m
     * along the player's leg, facing away, starts a solo pursuit and turns round: the unseen clock must stand still while
     * it turns (TD5RE_ROAM_COP_TURN_SIGHT=0 fails it) */
    { .name="yk2-cop-turn-sight",    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .roam=26, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [roam F9b] out of the casco: Plaza Moreno -> Diagonal 74 -> Camino Parque Centenario at Gonnet (~8 km, solo, free
     * roam): the region planner maps the route (tiles built on the stream worker when missing), the drive crosses
     * world-origin rebases; 0 stream misses / holds, >= 1 rebase, no actor past 4.19 M units, 0 pinches / rescues /
     * teleports / stuck */
    /* [roam F8e] ram a stand-still traffic car at 20/35/50/70/90 km/h, rear + side: response kind / lift / spin / speed loss */
    { .name="roam-ram", .mp_mode=-1,              .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=16, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="roam-partido", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=15, .depth=ST_DEPTH_ROAM_PARTIDO },
    /* [roam SB] full suite: Plaza Moreno into the partidos joined in round S, the planner's route, solo: the same
     * checks as roam-partido (0 stream misses / holds, >= 1 rebase, no actor past 4.19 M units, 0 pinches / stuck) */
    { .name="roam-berisso", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=22, .depth=ST_DEPTH_ROAM_PARTIDO },
    { .name="roam-ensenada", .mp_mode=-1,         .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=23, .depth=ST_DEPTH_ROAM_PARTIDO },
    /* Edinburgh ("Scotland"): no opponents/traffic, run to the first checkpoint
     * and confirm the race actually ENDS + the results screen renders. Forced
     * finish at checkpoint 1 (end_checkpoint) so we don't depend on a full-lap
     * natural finish firing under AutoRace. Runs LAST. */
    { .name="ovr-edinburgh-finish", .mp_mode=-1,  .track=1,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .natural_finish=1, .end_checkpoint=1, .depth=ST_DEPTH_RUN_FINISH },

    /* [CHUNK 8] RT coverage: force RT HIGH (only if the GPU supports DXR) on the
     * Sydney reference track. Runs at FF=1 (real-time) so the RT SSR/shadow
     * dispatches don't slam the TDR watchdog like 8x cold frames would -- the
     * exact reason the rest of the suite is pinned LOW. Runs LAST so any RT
     * device instability can't bleed into the other rows. */
    { .name="rt-sydney", .mp_mode=-1,             .track=2,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .rt=1, .ff=1, .depth=ST_DEPTH_RUN_5S },
    /* [round Y YI 2026-12-01] see RaceScenario.y_check. yi1 = 1 human + 3 AI panes (MP race). */
    { .name="yi1-mt-pane-lights",    .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=3, .ff=1, .depth=ST_DEPTH_RUN_5S, .y_check=1 },
    { .name="yi2-soft-smoke",        .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0,
      .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .ff=1, .depth=ST_DEPTH_RUN_5S, .y_check=2 },
    { .name="yi3-rt-warmup",         .track=2,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0,
      .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .depth=ST_DEPTH_RUN_5S, .y_check=3 },
    /* [round F FC] see RaceScenario.fc_check. Real time (.ff=1): RT rows never run fast-forwarded. */
    { .name="fc1-roam-rt",           .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .fc_check=1 },
    { .name="fc5-warm-psos", .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=5 },
    /* [round G GD item 4] car shadow size on an overcast sky, RT off (see RaceScenario.gd_check) */
    { .name="gd4-shadow-blob", .track=1,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=1, .opponents=3,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_RUN_5S, .gd_check=4 },
    { .name="gd4-shadow-quad", .track=1,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=1, .opponents=3,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_RUN_5S, .gd_check=5 },
    /* [round G GD item 3] free-roam car ground shadows: ray traced with RT on, the blob only with RT off */
    { .name="gd3-roam-rt-shadow",    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .gd_check=3 },
    { .name="gd3-roam-low-shadow",   .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .gd_check=2 },
    /* [round G GD items 1 + 2] the free-roam RT radius controller and its fallback */
    { .name="gd1-roam-radius",       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .gd_check=1 },
    { .name="gd2-roam-fallback",     .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .gd_check=6 },
    { .name="gd2-roam-cpu-bound",    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .rt=1, .ff=1, .roam=11, .depth=ST_DEPTH_ROAM_SOAK, .gd_check=7 },
    { .name="fc3-pool-1", .track=0,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=3 },
    { .name="fc3-pool-2", .track=2,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=3 },
    { .name="fc3-pool-3", .track=6,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=3 },
    { .name="fc3-pool-4", .track=8,  .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=3 },
    { .name="fc3-pool-5", .track=26, .car=-1, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1, .difficulty=0,
      .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .rt=1, .ff=1,
      .depth=ST_DEPTH_RUN_5S, .fc_check=3 },

    /* [round TA 2026-11-08] item 3: LAPS edited after the race type was picked (the menus' order) is the lap
     * count the race runs. Maui (circuit), previous pick 1 lap, LAPS -> 3, natural finish. Not Newcastle: there the
     * AI car's airborne counter passes the 450-frame invariant on lap 2 near span 465 while it keeps lapping. */
    { .name="t3-laps-shipped", .mp_mode=-1,       .track=6,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .laps_menu=3 },
    /* [round TA 2026-11-08] item 3, roam: the city CIRCUIT ends after the laps asked for (1 lap of the block loop). */
    { .name="t3-laps-roam", .mp_mode=-1,          .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .roam=8, .depth=ST_DEPTH_ROAM_SPRINT, .laps_menu=1 },

    /* [round UB 2026-11-08] one targeted row per item (full suite only; run alone with TD5RE_SELFTEST_ROWS). */
    { .name="u3-kph-default", .mp_mode=-1,        .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=3 },
    { .name="u4-random-pick", .mp_mode=-1,        .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=4 },
    /* Mariano's report: time trial, TRAFFIC VERY HIGH, no traffic. Moscow (point to point, LEVELINF traffic on). */
    { .name="u5-traffic-timetrial", .mp_mode=-1,  .track=0,  .car=-1, .game_type=7, .player_is_ai=1,
      .traffic=4, .opponents=-2, .difficulty=-1, .checkpoint_timers=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_RUN_20S, .u_check=51 },
    { .name="u5-options-after-config", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=52 },
    { .name="u5-copchase-traffic", .mp_mode=-1,   .track=0,  .car=-1, .game_type=8, .player_is_ai=1,
      .traffic=4, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=53 },
    { .name="u5-drag-difficulty",    .track=19, .car=-1, .game_type=9, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=0,
      .mp_mode=-1, .depth=ST_DEPTH_COUNTDOWN, .u_check=54 },
    /* [round UE 2026-11-08] Q1: cop chase, TRAFFIC VERY HIGH at the race-type pick then OFF on RACE OPTIONS:
     * no traffic car on the road for 20 s, the chase (wanted mode) still armed. Moscow. */
    { .name="ue-q1-copchase-notraffic", .mp_mode=-1, .track=0, .car=-1, .game_type=8, .player_is_ai=1,
      .traffic=4, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_RUN_20S, .u_check=61 },
    /* Q2..Q6 + the QUICK RACE gap: a menu-model check (td5_fe_race.c frontend_ue_rows_selftest) run after a
     * countdown so it sits in the race-row machinery like the other u rows. */
    { .name="ue-hidden-rows", .mp_mode=-1,        .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=62 },
    /* [round UF] the split-screen car grid's RANDOM: a menu-model check (td5_fe_race.c
     * frontend_uf_mp_random_selftest) through the real launch roll, after a countdown. */
    { .name="uf-mp-random",          .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=-1, .depth=ST_DEPTH_COUNTDOWN, .u_check=71 },
    /* UC decision b: with RT off the sun shadows cast from the sun the sky draws. Blue Ridge and Switzerland had
     * the disc moved by td5_sky_sunpos.h; Maui is the control (disc not moved). */
    { .name="ue-shadow-sun", .mp_mode=-1,         .track=3,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .u_check=63 },
    { .name="ue-shadow-sun-switzerland", .mp_mode=-1, .track=30, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .u_check=63 },
    { .name="ue-shadow-sun-maui", .mp_mode=-1,    .track=6,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .u_check=63 },
    /* [round UC 2026-11-08] item 7: the sun sits in the sky, never over the mountains / skyline / lake painted into
     * the panorama. Blue Ridge, Courmayeur, San Francisco, Lake Tahoe and Switzerland had it over backdrop (moved by
     * td5_sky_sunpos.h); Maui is the control (probed sun already in the sky, not moved). Countdown only. */
    { .name="u7-sun-in-sky", .mp_mode=-1,               .track=3,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    { .name="u7-sun-in-sky-courmayeur", .mp_mode=-1,    .track=7,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    { .name="u7-sun-in-sky-sanfrancisco", .mp_mode=-1, .track=11, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    { .name="u7-sun-in-sky-tahoe", .mp_mode=-1,         .track=28, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    { .name="u7-sun-in-sky-switzerland", .mp_mode=-1,   .track=30, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    { .name="u7-sun-in-sky-maui", .mp_mode=-1,          .track=6,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .sun_check=1 },
    /* [round UG 2026-11-08] RT-off sun shadows draw (Blue Ridge start: the car and the houses cast). FF 1 so the
     * countdown lasts long enough for the three captures; the second row is a 2-pane split screen. */
    { .name="ug-shadow-visible",           .track=3,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_5S, .ff=1, .ug_check=1 },
    { .name="ug-shadow-visible-2p",        .track=3,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=0, .mp_ai_players=1, .depth=ST_DEPTH_RUN_5S, .ff=1, .ug_check=1 },
    /* [round VA 2026-11-09] item 2: TIME TRIAL on a circuit (Maui) runs the LAPS picked on SELECT TRACK. Previous
     * pick 1 lap, LAPS -> 2 after the race type (the menus' order), natural finish: circuit_lap_count == 2 and the
     * player finished lap 2 (the t3-laps-shipped verdict). */
    { .name="v2-tt-laps",                  .track=6,  .car=-1, .game_type=7, .player_is_ai=1,
      .traffic=0, .opponents=-2, .difficulty=-1, .checkpoint_timers=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .laps_menu=2 },
    /* [round VA 2026-11-09] item 3: no high scores for the drag strip. A real SP drag race run to its finish, then the
     * results QUIT target and the post-race name entry are asked (frontend_v3_drag_hs_selftest): main menu, entry
     * refused; a single race still goes to the name entry (control). */
    { .name="v3-drag-no-highscore",        .track=19, .car=-1, .game_type=9, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=83 },
    /* [round VB 2026-11-09] item 4: no sun-shadow wedges under a tunnel roof. Honolulu (track 8) starts at span
     * ~103, +990 puts the grid at ~1093, inside the brick tunnel with ceiling lamps (light zone 1066-1121). */
    { .name="v4-tunnel-no-shadow",         .track=8,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1, .span_offset=990,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_5S, .ff=1, .vb_check=1 },
    /* [round VB2] the same in COP CHASE with RAY TRACING on (Mariano's frame: RT MEDIUM on a 3070, the RT sun
     * visibility leaked through the walls into hard lit / dark triangles). The verdict is the strength the RT
     * sun-shadow pass ran with: skipped (<= 0.01) under the roof. TD5RE_SHADOW_ENCL_RT=0 = the control. */
    { .name="v4-tunnel-no-shadow-rt",      .track=8,  .car=-1, .game_type=8, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1, .span_offset=990,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .rt=1, .depth=ST_DEPTH_RUN_5S, .ff=1, .vb_check=1 },
    /* [round VC 2026-11-09] items 5 + 6: single-player cop chase on Edinburgh, 2 speeders, run to the end
     * (forced at checkpoint 1) and the results screen. Mid-race the row rams through the real arrest path
     * (td5_ai_wanted_cop_hit, what the V2V contact calls): speeder slot 1 until BUSTED, speeder slot 2 once
     * (rammed, gets away). PASS = the race faded out with the finishing-place digit drawn on 0 frames, and
     * for every speeder the outcome the results table drew = the frozen outcome = the race state
     * (arrest time stamped -> BUSTED, else ESCAPED); slot 1 BUSTED, slot 2 ESCAPED with its rams counted. */
    { .name="v6-copchase-results",         .track=1,  .car=-1, .game_type=8, .player_is_ai=1,
      .traffic=0, .opponents=2, .difficulty=0, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .end_checkpoint=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=106 },
    /* [round Z ZC] SMART racing line rows (see RaceScenario.zc_check). SMART is the boot default AI model. */
    /* [integ round Z] TEST WHAT SHIPS (Mariano 2026-12-03): Newcastle runs the SHIPPED config (line off by
     * the list); Washington is a configuration the line ships ON; Tokyo forces a non-shipped config. */
    { .name="zc-smart-newcastle-shipped",  .track=5,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .laps_menu=2, .zc_check=1 },
    { .name="zc-smart-line-bern-rev", .track=12, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=3 },
    /* [round G GC item 2] the wet grip on the stock rain tracks (Moscow level023, Keswick level001: LEVELINF weather 0) */
    /* [round I IA item 8] each rain row's DRY TWIN (grip 100, same race) runs first: the rain row's stalls are judged
     * against it */
    { .name="g2-dry-moscow",               .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=4 },
    { .name="g2-rain-moscow",              .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=4 },
    { .name="g2-dry-keswick",              .track=10, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=4 },
    { .name="g2-rain-keswick",             .track=10, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=4 },
    /* [round G GC item 5] the line on a configuration it was not on before (Honolulu: -11% with the line, sweep) */
    { .name="g5-smart-line-honolulu",      .track=8,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=5 },
    { .name="zc-line-forced-tokyo",        .track=9,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=1, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .zc_check=2 },
    /* [round F FF] MODS folder rows (see RaceScenario.mods_check): single player, Viper (car 0, the
     * car ff-mods-override patches), a short countdown race with the fixture's mods live. */
    { .name="ff-mods-order", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=1 },
    { .name="ff-mods-override", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=2 },
    { .name="ff-mods-broken", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=3 },
    { .name="ff-mods-escape", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=4 },
    { .name="ff-mods-disabled", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=5 },
    /* [round F FF item 2] MOD SCRIPTING rows (see the st_ff_sandbox block). ff-script-determinism is
     * race-r1-baseline-min's exact config (no .mp_mode, as that row) so its TD5RE_SCRIPTS=0 hash is
     * comparable with master's race-r1-baseline-min. */
    { .name="ff-script-sandbox", .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .mods_check=6 },
    { .name="ff-script-events",  .track=1, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=3,
      .difficulty=0, .checkpoint_timers=1, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .end_checkpoint=1, .depth=ST_DEPTH_RUN_FINISH, .mods_check=7 },
    { .name="ff-script-budget",  .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_RUN_5S, .mods_check=8 },
    { .name="ff-script-error",   .track=0, .car=0, .game_type=0, .player_is_ai=1, .traffic=0, .opponents=1,
      .difficulty=0, .checkpoint_timers=0, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_RUN_5S, .mods_check=9 },
    { .name="ff-script-determinism", .mp_mode=-1, .track=0, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .depth=ST_DEPTH_RUN_5S, .mods_check=10 },
    /* [round Y YC item 1] Montego Bay (track 17 -> pool row 18): every lookup keyed by the original's
     * gTrackPoolSpanCountTable 0x00466D50[18] = 39. PASS = forward pool index 39, the replay camera finds the
     * 13 trackside profiles of 0x004735C0 (= 0x00473780[38]), the checkpoint resolver agrees with the live
     * record 38 (5 checkpoints, first span 35, 0x0046CBB0 + 38*24), traffic resolves to "none" through the
     * pool >= 25 gate (LoadRaceVehicleAssets `< 0x19`), and reverse has no pool (0x00466E3C[18] = -1). */
    { .name="yc-montego-pool",             .track=17, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=1, .difficulty=0, .checkpoint_timers=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .depth=ST_DEPTH_COUNTDOWN, .u_check=120 },
    /* [round Y YE item 3] cop chase + INFECT: an AI cop pane (slot 1, TD5RE_AUTORACE_COP_MASK=2) chases; once it
     * has a target the row INFECTS that target (td5_game_infect_request, the arrest path's call). PASS = the
     * target became a cop and the AI cop stopped chasing it within 3 ticks. TD5RE_COP_KEEP_SUSPECT_ONLY=0 is the
     * control (the old keep test): it must FAIL when no other suspect is clearly closer. */
    /* [round Y YE item 1] Moscow, slot 0 AI-driven, no opponents, traffic LOW: at race tick 45 (car still slow) a
     * broken-down traffic WRECK is planted 5 spans ahead in slot 0's own lane. PASS = slot 0 is 2+ spans past the
     * wreck within 240 ticks. TD5RE_RACER_PASS_STOPPED=0 is the control (the steer-around releases while still
     * behind the wreck and the racing line drives back into it). */
    /* [round Z ZB item 1] AI WEDGE: reverse out first. zb1-wedge-reverse: AUTO TRACK (seed 99991 under the pinned seed),
     * slot 0 AI-driven, ONE AI opponent, no traffic. At race tick 60 slot 1 is planted nose into the LEFT road edge on the
     * first straight multi-lane span >= 30 spans ahead of it (td5_physics_ai_wedge_dev_plant: the selection rule) and
     * held there at full throttle until the wedge logic acts (12 s without progress). PASS = at least one reverse attempt,
     * at least one FREED, NO reset, and slot 1 ends >= 10 spans past the plant. TD5RE_AI_WEDGE_REVERSE=0 is the control:
     * the reset runs, so the row FAILS. zb1-wedge-census: the measurement (full field, real finish), always PASS, the
     * note carries the attempt / freed / reset counts; run it with several TD5RE_AUTOTRACK_SEED values. */
    { .name="zb1-wedge-reverse",           .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_100S, .u_check=401 },
    { .name="zb1-wedge-census",            .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=402 },
    /* [round Z ZB item 2] TRAFFIC WRECKS RETIRE. zb2-wreck-retire: Moscow SPLIT SCREEN (mp_mode 0, 1 human + 1 AI
     * player pane), slot 0 the HUMAN parked on the grid, slot 1 the AI player driving, no AI opponents, traffic VERY
     * HIGH, CAR DAMAGE on. Once slot 1 is 360+ spans ahead of slot 0 a wreck is planted 100 spans BEHIND slot 1: out
     * of slot 1's forward view (> 65 behind) and of slot 0's (> 229 ahead), yet only 100 spans from a player, so no
     * old despawn arm reaches it. PASS = it retired through the wreck arm (0x100) at an age >= 300 ticks.
     * TD5RE_TRAFFIC_WRECK_RETIRE=0 is the control: the wreck stays, the row FAILS. zb2-wreck-census: the measurement
     * (single player, AI-driven slot 0, full field, real finish), always PASS; `traffic_wrecks:` census lines. */
    { .name="zb2-wreck-retire",            .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=4, .difficulty=0, .checkpoint_timers=0, .car_damage=1,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=0, .mp_ai_players=1, .depth=ST_DEPTH_RUN_100S, .u_check=403 },
    { .name="zb2-wreck-census",            .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=1,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=404 },
    /* [round F FD wrecks] PUSHABLE WRECKS (TD5RE_WRECK_PUSHABLE, Mariano 2026-12-06). fdw1-wreck-push: Moscow, slot 0
     * the human parked on the grid, traffic VERY HIGH; a wreck is planted 4 spans ahead of a moving down-track traffic
     * car, in its lane. PASS = that car crept into it after 2 s (traffic_wreck_creep), the wreck slid >= 1.5 m, and it
     * was never retired. fdw2-racer-wreck-push: Moscow, AI slot 0 + one AI opponent, CAR DAMAGE on, no traffic; slot 1
     * is knocked out 8 spans ahead of slot 0 in slot 0's lane. PASS = slot 1 slid >= 1.5 m (a car hit or pushed it),
     * it is still knocked out, and slot 0 got past it. fdw3-traffic-pushes-racer: fdw1 with the AI opponent (slot 1)
     * knocked out 10 spans ahead of the traffic car instead of a traffic wreck; PASS = traffic shoved it >= 1.5 m
     * (a ram or a creep) and it is still knocked out. TD5RE_WRECK_PUSHABLE=0 is the control:
     * the rows FAIL. */
    { .name="fdw1-wreck-push",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=4, .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_100S, .u_check=601 },
    { .name="fdw2-racer-wreck-push",       .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=1,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_20S, .u_check=602 },
    { .name="fdw3-traffic-pushes-racer",   .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=4, .opponents=1, .difficulty=0, .checkpoint_timers=0, .car_damage=1,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_100S, .u_check=603 },
    /* fdw4-racer-wreck-circuit: fdw2 on a CIRCUIT (Maui) run to the real finish with two AI opponents. Slot 1 is
     * knocked out 10 m ahead of slot 0 on lap 1 and stays a wreck on the loop for lap 2 (2 laps, LAPS menu). PASS = slot
     * 0 finishes at the line, the wreck stays knocked out, never crosses the line and stays on the road; the note says
     * how each car's race ended (the race closes when slot 0 finishes, so the others are classed then). */
    { .name="fdw4-racer-wreck-circuit",    .track=6,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=2, .difficulty=0, .checkpoint_timers=0, .car_damage=1,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .laps_menu=2, .u_check=604 },
    { .name="ye1-pass-wreck",              .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_20S, .u_check=202 },
    { .name="ye3-infect-retarget",         .track=0,  .car=-1, .game_type=8, .player_is_ai=1,
      .traffic=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=3, .mp_ai_players=3, .depth=ST_DEPTH_RUN_20S, .u_check=201 },
    /* [round VD 2026-11-09] item 9: the free-roam race barriers leave no shortcut. In a free-roam session (La Plata
     * casco) plans 8 routes (Mariano's geo_map sprint among them), builds their barriers and runs the surface shortcut
     * census on each: PASS when every route plans, no arm is left open and no shortcut site is found. No drive. */
    { .name="v9-barrier-no-shortcut",      .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=25, .depth=ST_DEPTH_ROAM_SPRINT },
    /* [round VE 2026-11-09] item 12: free-roam races finish like normal races. Solo smoke sprint (1st: the star),
     * then the smoke sprint with 5 AI (a place among the field, the AI still on the road get estimated times).
     * FF 1 so the fade and the star run at their real speed. Full suite only; run alone with TD5RE_SELFTEST_ROWS. */
    { .name="v12-roam-finish-menu",        .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=12 },
    { .name="v12-roam-finish-field",       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=12 },
    /* split screen, 2 humans (P2 a simulated test player) + 4 AI: the per-pane place, the MP post-race menu */
    { .name="v12-roam-finish-mp2",         .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1,
      .mp_mode=0, .mp_ai_players=1, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=12 },
    /* a 2-lap circuit with 3 AI: laps into the results, RACE AGAIN the same loop */
    { .name="v12-roam-finish-circuit",     .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=8, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=12 },
    /* SELECT NEW CAR: car select, the next car, OK: the same route with that car */
    { .name="v12-roam-newcar",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=13 },
    /* VIEW RACE DATA (the table again), then QUIT: back to the map the race came from */
    { .name="v12-roam-quit",               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=14 },
    /* [round F FB item 1] VIEW REPLAY of a city race: the smoke sprint solo, then the smoke sprint with 5 AI,
     * traffic HIGH and COPS on. Race, results, VIEW REPLAY to its end, the results again (the real ones),
     * RACE AGAIN to GO. PASS: every recorded frame posed, the posed actors' place-frame hash = the recording,
     * no posed tick over a missing tile, the results unchanged, VIEW REPLAY live. Full suite only. */
    { .name="f-fb-roam-replay",            .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15 },
    { .name="f-fb-roam-replay-field",      .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=12, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15 },
    /* [round F FB item 2] TIME TRIAL on a planned route. Run the three together, in this order: -first deletes the
     * route's routes/tt files and sets the first time (+ ghost), -again races the same route against it (the same
     * scripted drive: NOT BEATEN +0.00, the ghost on the player every tick), -circuit is a 2-lap circuit from no best. */
    { .name="f-fb-tt-first",               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=16 },
    { .name="f-fb-tt-again",               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=17 },
    { .name="f-fb-tt-circuit",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=8, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=16 },
    /* [round G GE] the time trial rules (ge_check above); run after f-fb-tt-first + f-fb-tt-again, in this order */
    { .name="g-ge-tt-menu-only",           .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ge_check=2 },
    { .name="g-ge-tt-traffic",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=16, .ge_check=3 },
    { .name="g-ge-tt-traffic-again",       .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=17, .ge_check=4 },
    { .name="g-ge-tt-via",                 .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=17, .ge_check=5 },
    { .name="g-ge-tt-reverse",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=4, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=16, .ge_check=6 },
    /* [round G GE item 1] the replay field row judged on the TV-style street cameras too */
    { .name="g-ge-roam-tvcam",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=12, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15, .ge_check=1 },
    /* [round F FB item 3] COP CHASE in the city (cc_check above); full suite only */
    { .name="f-fb-cc-solo",                .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=18, .cc_check=1 },
    /* the same single-player chase on the 2-lap circuit route (3 AI suspects): a suspect escapes after its laps */
    { .name="f-fb-cc-circuit",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=8, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=18, .cc_check=1 },
    { .name="f-fb-cc-escape",              .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=18, .cc_check=2 },
    { .name="f-fb-cc-ai",                  .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1,
      .mp_mode=TD5_MP_MODE_COP_CHASE, .mp_ai_players=1, .roam=27, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=18, .cc_check=3 },
    { .name="f-fb-cc-infect",              .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1,
      .mp_mode=TD5_MP_MODE_COP_CHASE, .mp_ai_players=1, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=18, .cc_check=4 },
    /* [round F FB] a hidden parked traffic car in the racer's path neither pushes it nor gives it a slipstream
     * (Moscow, AI-driven player, traffic on, dynamic spawner). Full suite only. */
    { .name="f-fb-parked-hidden",          .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_5S, .fb_check=1 },
    /* a 2-lap circuit with 3 AI, the world origin rebased at every tile (as the cops rows): frames in many origins */
    { .name="f-fb-roam-replay-circuit",    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=8, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15 },
    /* split screen: 2 humans (P2 a simulated test player) + 4 AI, the MP post-race menu's VIEW REPLAY, two panes */
    { .name="f-fb-roam-replay-mp2",        .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1,
      .mp_mode=0, .mp_ai_players=1, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15 },
    /* [round F FB item 4] 32 PINS and 9 OPPONENTS in the city (plan docs/plans/ROUND_F_FB_32pins_9ai.md). Full suite only.
     * -9ai: the 3 km casco AI sprint with 9 opponents (a 10-car field: traffic base 16): all finish, none stuck.
     * -9ai-load: the same with traffic HIGH and COPS on: the frame times (report columns) against the control
     *   TD5RE_SELFTEST_FB_OPP=5 (+ TD5RE_ROAM_AI_MAX=5 for the old 6-slot layout); PASS = the race verdict (no stall).
     * -32pins: the same route re-planned through 32 pins: 31 checkpoints, each passed in order, the finish.
     * -9ai-replay: VIEW REPLAY of the smoke sprint with 9 opponents (ve_check 15: every frame posed). */
    { .name="f-fb-9ai",                    .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=28, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="f-fb-9ai-load",               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=29, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="f-fb-32pins",                 .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=30, .depth=ST_DEPTH_ROAM_SPRINT },
    { .name="f-fb-9ai-replay",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .roam=31, .depth=ST_DEPTH_ROAM_SPRINT, .ve_check=15 },
    /* [round F FB] the engine-voice steal fix on a STRIP race: Moscow, 1 + 9 AI, POLICE on (the suite constant), traffic, 100 s. Full suite only. */
    { .name="f-fb-voice-steal",            .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=9, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_100S, .fb_check=2 },
    /* [round F FB] the WET ROADS term reaches the screen-space reflection pass with the real G-buffer bound (it was
     * a black texture from the D3D12 port to 2026-12-04: no raster reflection ever drew). Stock Moscow (rain in its
     * LEVELINF) and the city in RAIN. Control: TD5RE_SSR_GBUFFER=0 must FAIL. Full suite only. */
    { .name="f-fb-wet-moscow",             .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_5S, .fb_check=3 },
    { .name="f-fb-wet-city", .mp_mode=-1,               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .wx_check=1, .fb_check=3 },
    /* [round F FB item 5] WEATHER in the city (plan docs/plans/ROUND_F_FB_weather.md). Full suite only.
     * -free: the free-roam drive in RAIN. -race: the smoke AI sprint in RAIN (the AI drive for 85% grip).
     * -off: the same sprint in RAIN with the grip forced to 100: its tick hash must equal roam-sprint-ai-smoke's
     *  (rain is looks only there; the race result's best file is the rain one). -split: 2 panes in RAIN. */
    { .name="f-fb-rain-free", .mp_mode=-1,              .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=1, .depth=ST_DEPTH_ROAM, .wx_check=1 },
    { .name="f-fb-rain-race", .mp_mode=-1,              .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .wx_check=1 },
    { .name="f-fb-rain-off", .mp_mode=-1,               .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .roam=6, .depth=ST_DEPTH_ROAM_SPRINT, .wx_check=2 },
    { .name="f-fb-rain-split",             .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=1, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT, .wx_check=1 },
    /* 3 panes (the original drew rain in 2): drops in every pane */
    { .name="f-fb-rain-split3",            .track=0,  .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1,
      .mp_mode=0, .mp_ai_players=2, .roam=18, .depth=ST_DEPTH_ROAM_SPRINT, .wx_check=1 },
    /* [round X item 12] strip surface overrides. Expected FNVs from x12_check_a.py (exe lists applied to the
     * strips inside original/levelNNN.zip). Full suite only; run alone with TD5RE_SELFTEST_ROWS. */
    { .name="x12-overrides-fwd",           .track=0,  .car=-1, .game_type=0, .player_is_ai=1,   /* Moscow, list 23 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=1, .strip_list=23, .strip_fnv_on=0x55A22DDFu, .strip_fnv_raw=0x19B8CF92u },
    { .name="x12-overrides-rev",           .track=10, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Keswick reverse, list 7 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=1, .strip_list=7, .strip_fnv_on=0x671D3C33u, .strip_fnv_raw=0xAC2C4C9Bu },
    /* [round Y YD item 3] one row per reverse kind. Check race.log:
     * p2p     -> "Reverse checkpoint record: track=2 fwd_record=13 -> rev_record=18"
     * circuit -> "Reverse circuit checkpoints: track=16 fwd_record=24 mirrored 1 of 5" (ring=683, 106 -> 577) */
    { .name="yd-rev-p2p",                  .track=2,  .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Sydney reverse: original reverse record */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN },
    { .name="yd-rev-circuit",              .track=16, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Cheddar reverse: port-mirrored record */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN },
    /* [round Z ZD item 1] reverse on a port-only reverse circuit: the forward list mirrored onto
     * STRIPB. FNVs from verify/zd1_rev_overrides.py. Bez: all 727 spans change; Cheddar 265; Maui 84
     * + 218 lane masks (branches). */
    { .name="zd1-overrides-rev-bez",       .track=18, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Bez reverse, fwd list 37 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=3, .strip_list=37, .strip_fnv_on=0xD3EBF21Eu, .strip_fnv_raw=0x57D9CD97u,
      .strip_fnv_lane_on=0x175A88E7u, .strip_fnv_lane_raw=0x175A88E7u },
    { .name="zd1-overrides-rev-cheddar",   .track=16, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Cheddar reverse, fwd list 25 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=3, .strip_list=25, .strip_fnv_on=0xCA81622Fu, .strip_fnv_raw=0xDB26B147u,
      .strip_fnv_lane_on=0x3268A089u, .strip_fnv_lane_raw=0x3268A089u },
    { .name="zd1-overrides-rev-maui",      .track=6,  .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,   /* Maui reverse, fwd list 28 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=3, .strip_list=28, .strip_fnv_on=0x5BF4E436u, .strip_fnv_raw=0x44E96AA6u,
      .strip_fnv_lane_on=0x25E73255u, .strip_fnv_lane_raw=0x1C7CFFB7u },
    { .name="x12-overrides-drag",          .track=19, .car=-1, .game_type=9, .player_is_ai=1,   /* drag strip, list 30 */
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN,
      .strip_check=1, .strip_list=30, .strip_fnv_on=0x64D109DFu, .strip_fnv_raw=0x074A290Cu },
    { .name="x12-overrides-td6",           .track=26, .car=-1, .game_type=0, .player_is_ai=1,   /* Pelton, TD6 level 7 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .strip_check=2 },
    { .name="x12-overrides-auto",          .track=60, .car=-1, .game_type=0, .player_is_ai=1,   /* AUTO TRACK, level 90 */
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .strip_check=2 },
    /* [round Y YA item 2] gActorTrackSubProgress at the finish: full AI fields run to the real finish; race.log
     * carries one "finish_subtick:" line per car (sub-progress, denominator, sub-tick). Circuit (Maui, 1 lap) and
     * point-to-point (Moscow; not Edinburgh: there slot 0 stays airborne 451+ frames near span 130 with or without
 * the round Y knobs). Run alone with TD5RE_SELFTEST_ROWS. */
    { .name="ya2-finish-circuit",          .track=6,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .laps_menu=1 },
    { .name="ya2-finish-p2p",              .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    /* [integ round Y] one targeted row per round Y YH fix (YH shipped none). Every row FAILS with its knob at 0
     * (run each control alone: TD5RE_SELFTEST_ROWS=<row> plus the knob).
     * yh1  Edinburgh REVERSE, grid +540 spans, no opponents, FF 1 (the hook runs once per rendered frame, so it must
     *      see every sim tick): the steep climb on spans 604-618. PASS = slot 0's
     *      physical roll (display_angles.pitch) reverses direction (both steps >= 4 units) on fewer than
     *      YH1_MAX_FLIPS_PER_100 of every 100 ticks spent on those spans. Control TD5RE_ROLL_DAMP_AXES=0.
     * yh2c Rome (TD6), checkpoint timers on, slot 0 AI-driven: the first banner's bonus takes the packed timer past
     *      127 s. PASS = no time-out (slot state never 2) within 600 ticks and slot 0 well past the banner.
     *      Control TD5RE_CP_TIMER_UNSIGNED=0.
     * yh2r Rome, TD6 timer off (TD5RE_TD6_CP_TIMER=0, set by the row), full AI field, grid moved +1750 spans
     *      (~490 spans before the finish) and run to the natural finish. PASS = every car that finished stays on
     *      the strip: its span never reaches the last 4 spans of the ring and never wraps back below the finish.
     *      Control TD5RE_ROME_FINISH_FIX=0 (finish 8 spans before the strip end).
     * yh7  Edinburgh forward, full AI field, grid moved +2200 spans (~370 spans before the finish), natural
     *      finish. PASS = every car (AI-driven, slot 0 included) that finished at least YH7_JUDGE_TICKS before the
     *      race ended is slower YH7_JUDGE_TICKS after the line than at it (ratio < 0.9) and never got within 3
     *      spans of the strip end. Control TD5RE_AI_FINISH_SYNC=0 (finished AI kept full throttle).
     * yh2r / yh7 start near the finish because a full race there trips the airborne invariant: the port's
     * airborne_frame_counter never resets, and Rome / Edinburgh jumps add up past 450 frames before the line
     * (pre-existing; YA's ya2 rows avoid Edinburgh for the same reason). */
    { .name="yh1-roll-damp-axes",          .track=1,  .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1, .span_offset=540,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .depth=ST_DEPTH_RUN_20S, .u_check=301 },
    { .name="yh2-cp-timer-unsigned",       .track=34, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_20S, .u_check=302 },
    { .name="yh2-rome-finish",             .track=34, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .span_offset=1750, .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH,
      .u_check=303 },
    { .name="yh7-ai-finish-brake",         .track=1,  .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=1, .mp_mode=-1, .span_offset=2200,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=304 },
    /* [round Z ZF item 1] the TD6 checkpoint timer obeys the option and is sized from the track (see z_check). */
    { .name="zf1-td6-timer-off",           .track=34, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_20S, .z_check=601 },
    { .name="zf1-td6-timer-budget-rome",   .track=34, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=2, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .z_check=602 },
    /* [round F FD] the AUTO TRACK checkpoint timer (init_race_checkpoints, TD5RE_AUTOTRACK_CP_SIZED): the same two
     * checks as the TD6 rows. Seed 99991 unless TD5RE_AUTOTRACK_SEED is set; TD5RE_SELFTEST_ZF1_DIFF moves the
     * budget row's difficulty. TD5RE_AUTOTRACK_CP_SIZED=0 = the control (budget row: every car times out at 132 s,
     * FAIL). */
    { .name="fd3-auto-timer-off",          .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_20S, .z_check=601 },
    { .name="fd3-auto-timer-budget",       .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=2, .checkpoint_timers=1, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .z_check=602 },
    /* [round Z ZA] AI racers on TD6 branches. Slot 0 AI-driven + 5 AI, no traffic, run to the natural finish.
     * Per racer slot a STALL is 90+ sim ticks with no new track_span_accumulated while track_span_raw is past the
     * ring (on a branch). PASS = branch stalls within 3% of the corridor entries (round I ID: under 34 entries one
     * stall still fails; st_za_verdict) and at least one car entered a branch and came back to the main
     * road. Counting stops when the race is over (the end latch). Main-road stalls are counted in the note only. Control (all three at 0 = master): TD5RE_AI_BRANCH_FRAME
     * (SMART bias in the main span's width), TD5RE_TD6_BRANCH_ROUTE (the main road's route bytes and heading on the
     * branch), TD5RE_TD6_BRANCH_SIGHT (+4 aim through the inside of a bend, SMART fork pull with no aim). */
    /* London reverse: the grid 700 spans on (~65 before fork 785 -> branch 2442-2454), 600 ticks: a full London
     * race trips the airborne invariant (the port's airborne_frame_counter never resets, see yh2r / yh7) */
    { .name="za-td6-branch-london-rev",    .track=36, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1, .span_offset=700,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_20S, .u_check=411 },
    /* [round F FD item 1] LEFT corridors on the auto track (seed 1036 unless TD5RE_AUTOTRACK_SEED is set, since the
     * round F FD stall fixes took 99991's left fork, see the seed pin in the row setup; builds with
     * TD5RE_TG_NET_LEFT=1 unless the caller set it): full AI field + traffic to the real finish, see st_fd1_tick. */
    { .name="fd1-left-race",               .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=501 },
    /* [round F FD item 1] the PLAYER (human slot, LANE ASSIST, auto throttle) on seed 1036 (since the round F FD stall fixes:
     * left fork F=797 R=858; on 99991 it was F=779 R=840 before them, F=639 before the long branch; the spawn, ~770, is past the
     * approach's lane additions, where lane assist keeps its lane index and drifts right) spawns ~24 spans before the fork in grid lane 1 (TD5RE_GRID_MAIN_LANE=0 for
     * this row, so the grid does not move it into the main band): lane assist holds the low band = the left corridor.
     * PASS = it entered and left the left corridor, 0 rejoin ticks off its lane, no stall, 60+ spans. Seed-bound.
     * (A start ON the corridor via the span offset is judged finished at once: corridor raw spans are past the ring.) */
    /* [round F FD item 2] Moscow (shipped forks), full AI field to the real finish: the fork-choice census
     * (TD5RE_AI_BRANCH_RNG_MIX A/B; vary TD5RE_RACE_SEED). The fd1 census for stalls / finishes; PASS = every
     * racer finished (u_check 503). */
    /* [round F FD feature 4] ROUNDABOUTS on the auto track (seed 12 unless TD5RE_AUTOTRACK_SEED is set; builds with
     * TD5RE_TG_ROUNDABOUTS=2 unless the caller set it): full AI field + traffic to the real finish. PASS = every racer
     * finished, every roundabout had racers on BOTH halves, and, with arms on a track with traffic, at least one car
     * came out of an arm with no racer within TD5RE_TRAFFIC_RA_ARM_CLEAR spans (st_fd4_verdict). */
    { .name="fd4-roundabout-race",         .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=504 },
    /* [round F FD feature 5] DIVIDED stretches on the auto track (seed 99991 unless TD5RE_AUTOTRACK_SEED is set; builds
     * with TD5RE_TG_DIVIDED=2 unless the caller set it): full AI field + traffic to the real finish. PASS = every racer
     * finished, at least one racer drove an oncoming carriageway and at least one stayed on a race carriageway of the
     * same stretch, and every traffic car seen on an oncoming carriageway ran oncoming (and every one on a race
     * carriageway down-track), see st_fd5_verdict. */
    { .name="fd5-divided-race",            .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=505 },
    /* [round F FD feature 6] the ROAD-THROUGH ARCH (seed 2004 unless TD5RE_AUTOTRACK_SEED is set; builds fresh with
     * TD5RE_TG_SETPIECES=-1 TD5RE_TG_ARCH=1 unless the caller set them): full AI field + traffic to the real finish.
     * PASS = an arch was built, every racer finished and every racer was seen on the arch's span (st_fd6_tick). */
    { .name="fd6-arch-race",               .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=506 },
    /* [round F FD feature 3] SHORTCUTS on the auto track (seed 99991 unless TD5RE_AUTOTRACK_SEED is set; builds fresh,
     * the shipped defaults: deliberate detours, AI by the fork roll): full AI field + traffic to the real finish. PASS =
     * a shortcut was built, every racer finished, at least one racer drove a shortcut, and where racers took both ways
     * the shortcut ones reached the rejoin in fewer ticks on average (st_fd3_tick / st_fd3_verdict). */
    { .name="fd3-shortcut-race",           .track=60, .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=4, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=507 },
    { .name="fd2-forks-moscow",            .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .car_damage=0,
      .lane_assist=0, .auto_gearbox=1, .mp_mode=-1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=503 },
    { .name="fd1-left-assist",             .track=60, .car=-1, .game_type=0, .player_is_ai=0,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .car_damage=0, .span_offset=773,
      .lane_assist=1, .auto_gearbox=1, .mp_mode=-1, .depth=ST_DEPTH_RUN_20S, .u_check=502 },
    { .name="za-td6-branch-pelton",        .track=26, .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    /* [round G GA item 1] full AI field to the natural finish on the TD6 tracks with branch stalls: London forward,
     * Switzerland and Cape Hatteras both ways. Same branch-stall checker as the za rows (u_check 412).
     * [round I ID] In the suites since 2026-12-08 (they were named-only): with the crest speed limit, the fork reach rule
     * and the sideways recovery guard all five pass the 3% rate on race seeds 0 / 11 / 22 (verify/ha_ab.py). */
    { .name="g1-branch-london-fwd",        .track=36, .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    { .name="g1-branch-swiss-fwd",         .track=30, .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    { .name="g1-branch-swiss-rev",         .track=30, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    { .name="g1-branch-cape-fwd",          .track=29, .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    /* [round G GA item 2] Edinburgh, full AI field run to the natural finish (forward and reverse), judged by the
     * invariant checker's one-launch airborne rule. */
    { .name="g2-edinburgh-finish",         .track=1,  .car=-1, .reverse=0, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    { .name="g2-edinburgh-finish-rev",     .track=1,  .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    { .name="g1-branch-cape-rev",         .track=29, .car=-1, .reverse=1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=5, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH, .u_check=412 },
    /* [round Z ZE item 1] per-car update order (TD5RE_ACTOR_ORDER_FAITHFUL): a full AI field WITH traffic run
     * to the natural finish, so every AI reads peers and traffic that already moved this tick. Judged by the
     * invariant checker; the A/B (knob 0 vs 1, --SmartAI=0 vs 1, 3 seeds) reads tick hashes, finish order
     * ("Actor finish:" lines) and TD5RE_PROGRESS_WATCH stalls from race.log (verify/round_z_ze.py). */
    { .name="ze1-order-moscow",            .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    /* [round Z ZE item 2] a 2-car SP drag run to the results screen: both cars finish (the exe waits for slots
     * 0 and 1, 0x0040A1AB), race.log carries "finish_time_1000:" (ticks, sub-tick, value) per car and
     * frontend.log "results_time_1000:" (the TIME text drawn). verify/round_z_ze.py check recomputes
     * ticks*1000 - trunc(sub*1000/256) and the mm:ss.mmm text from the logged ticks + sub-tick. */
    { .name="ze2-drag-finish",             .track=19, .car=-1, .game_type=9, .player_is_ai=1,
      .traffic=0, .opponents=1, .difficulty=0, .checkpoint_timers=0,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .mp_mode=-1,
      .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    { .name="ze1-order-newcastle",         .track=5,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=1, .opponents=-1, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .natural_finish=1, .depth=ST_DEPTH_RUN_FINISH },
    /* [round I IB item 1] the AutoThrottle stop-span brake (td5_ib_test.c): a human car on AutoThrottle, solo, no
     * traffic; 20 spans past the start it must brake to rest within 3 s and stay at rest to the end (20 s race) */
    { .name="i1-stop-span",                .track=0,  .car=-1, .game_type=0, .player_is_ai=0, .auto_throttle=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_RUN_20S, .ib_check=1 },
    /* [round I IB item 3] split-screen engine voices (td5_ib_test.c): 2 panes (1 human + 1 AI player) + 4 AI = 6 cars,
     * 5 s of racing; no base / duplicate (second-viewport) sound slot pair may share one voice */
    { .name="i3-split-voices",             .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=4, .difficulty=0, .checkpoint_timers=0, .mp_mode=0, .mp_ai_players=1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .ff=1, .depth=ST_DEPTH_RUN_5S, .ib_check=3 },
    /* [round I IB item 4] the frontend lays out at the RENDER size (td5_ib_test.c), judged at row entry on the menu
     * frames drawn before it; it can only fail at RENDER SCALE < 100 (run with --RenderScale=50) */
    { .name="i4-fe-renderscale",           .track=0,  .car=-1, .game_type=0, .player_is_ai=1,
      .traffic=0, .opponents=0, .difficulty=0, .checkpoint_timers=0, .mp_mode=-1,
      .car_damage=0, .lane_assist=0, .auto_gearbox=1, .depth=ST_DEPTH_COUNTDOWN, .ib_check=4 },
};
#define ST_RACE_COUNT  ((int)(sizeof(k_races) / sizeof(k_races[0])))
static int s_t3_max_lap;   /* [round TA] t3-laps-shipped: highest lap the player completed */
/* [round X item 12] x12-overrides-* live capture at the first race tick */
static int      s_x12_cap, s_x12_live_n, s_x12_live_b0, s_x12_live_odd;
static unsigned s_x12_live_fnv, s_x12_live_lane_fnv;
static int      s_x12_drag_extra_set;   /* TD5RE_DRAG_EXTRA was set by a row: clear it at the row's end */

/* First race tick: byte +0x01 of the live spans after every load-time step ran. */
static void st_x12_capture(void)
{
    const TD5_StripAttrOverrideReport *r = td5_track_attribute_override_report();
    const TD5_StripSpan *s0 = td5_track_get_span(0);
    int i;
    s_x12_cap = 1;
    s_x12_live_n = td5_track_get_span_count();
    s_x12_live_fnv = td5_track_surface_attr_fnv(0, r->spans);
    s_x12_live_b0 = s0 ? (int)s0->surface_attribute : -1;
    s_x12_live_odd = 0;
    s_x12_live_lane_fnv = 0x811C9DC5u;
    for (i = 0; i < s_x12_live_n; i++) {
        const TD5_StripSpan *sp = td5_track_get_span(i);
        if (sp && (int)sp->surface_attribute != s_x12_live_b0) s_x12_live_odd++;
        if (sp && i < r->spans) { s_x12_live_lane_fnv ^= sp->pad_02[0]; s_x12_live_lane_fnv *= 16777619u; }
    }
}

/* Verdict: 0 = pass. */
static int st_x12_verdict(const RaceScenario *sc, char *un, size_t cap)
{
    const TD5_StripAttrOverrideReport *r = td5_track_attribute_override_report();
    const int on = td5_env_flag_on("TD5RE_STRIP_OVERRIDES");
    int fail;
    if (!s_x12_cap) { snprintf(un, cap, "race never ran a tick"); return 1; }
    if (sc->strip_check == 3) {   /* [round Z ZD item 1] forward list mirrored onto STRIPB */
        const int mon = on && td5_env_flag_on("TD5RE_STRIP_OVERRIDES_REV_MIRROR");
        const unsigned want = mon ? sc->strip_fnv_on : sc->strip_fnv_raw;
        const unsigned want_lane = mon ? sc->strip_fnv_lane_on : sc->strip_fnv_lane_raw;
        const int want_list = mon ? sc->strip_list : 0;
        fail = !(r->list == want_list && r->mirrored == mon && r->fnv_after == want &&
                 s_x12_live_fnv == want && r->fnv_lane_after == want_lane &&
                 s_x12_live_lane_fnv == want_lane);
        snprintf(un, cap, "mirror %s: list %d (want %d) mirrored=%d, %d/%d spans changed, fnv %08X want %08X "
                 "live %08X; %d lane masks changed, lane fnv %08X want %08X live %08X%s%s",
                 mon ? "on" : "OFF", r->list, want_list, r->mirrored, r->changed, r->spans,
                 (unsigned)r->fnv_after, want, s_x12_live_fnv, r->lane_changed, (unsigned)r->fnv_lane_after,
                 want_lane, s_x12_live_lane_fnv, r->why ? ", " : "", r->why ? r->why : "");
        return fail;
    }
    if (sc->strip_check == 2) {
        fail = !(r->list == 0 && r->changed == 0 && r->fnv_after == r->fnv_raw && s_x12_live_fnv == r->fnv_raw);
        snprintf(un, cap, "no list (%s), %d spans, %d changed, fnv %08X live %08X",
                 r->why ? r->why : "?", r->spans, r->changed, (unsigned)r->fnv_after, s_x12_live_fnv);
        return fail;
    }
    {
        const unsigned want = on ? sc->strip_fnv_on : sc->strip_fnv_raw;
        const int want_list = on ? sc->strip_list : 0;
        fail = !(r->list == want_list && r->fnv_after == want);
        if (sc->game_type == 9 && on)   /* lengthened drag strip: inserted spans hold the list's one value too */
            fail |= !(s_x12_live_n > r->spans && s_x12_live_odd == 0 && s_x12_live_fnv == want);
        else if (sc->game_type != 9)
            fail |= (s_x12_live_fnv != want);
        snprintf(un, cap, "knob %s: list %d (want %d) %d/%d spans changed, fnv %08X want %08X live %08X, "
                 "live spans %d, %d unlike span 0 (0x%02X)", on ? "on" : "OFF", r->list, want_list, r->changed,
                 r->spans, (unsigned)r->fnv_after, want, s_x12_live_fnv, s_x12_live_n, s_x12_live_odd,
                 s_x12_live_b0 & 0xFF);
    }
    return fail;
}
/* [round UB] u-row captures, taken on the first live race tick (after InitRace's per-mode overrides) */
static int s_u_cap, s_u_traffic, s_u_vol, s_u_police, s_u_coll, s_u_cp, s_u_tier, s_u_track, s_u_car;
static int s_u_max_traffic;   /* most traffic actors live on any tick */
static int s_u_want_coll, s_u_want_cp;   /* u5-options-after-config: the values set after the race type */
static int s_u_wanted;                   /* [round UE] wanted (cop chase) mode at the first tick */
/* [round VC] v6-copchase-results captures */
static int      s_v6_injected, s_v6_bust_ok, s_v6_ram_calls, s_v6_faded, s_v6_place_seen;
static unsigned s_v6_draws0;
static void st_v6_tick(int rel)
{
    if (rel <= 1) s_v6_draws0 = td5_hud_finish_position_draws();
    /* Ram through the real arrest path once the cars are moving. Slot 1: a first hit, then heavy re-hits
     * (-0x400 each) until td5_ai_wanted_cop_hit reports the arrest. Slot 2: a first hit + one light re-hit. */
    if (!s_v6_injected && rel >= 90) {
        int i;
        s_v6_injected = 1;
        for (i = 0; i < 8 && !s_v6_bust_ok; i++) {
            s_v6_ram_calls++;
            if (td5_ai_wanted_cop_hit(0, 1, 30000)) s_v6_bust_ok = 1;
        }
        td5_ai_wanted_cop_hit(0, 2, 15000);
        td5_ai_wanted_cop_hit(0, 2, 15000);
        TD5_LOG_I(LOG_TAG, "v6: rammed slot 1 x%d (busted=%d), slot 2 x2; damage left s1=%d s2=%d",
                  s_v6_ram_calls, s_v6_bust_ok, (int)g_wanted_damage_state[1], (int)g_wanted_damage_state[2]);
    }
    if (g_td5.race_end_fade_state > 0) {
        s_v6_faded = 1;
        if (td5_game_get_victory_position() > 0 || td5_game_slot_finish_place(0) > 0) s_v6_place_seen = 1;
    }
}
/* Verdict: 0 = pass. */
/* [round Y YE item 1] ye1-pass-wreck: plant a wreck in slot 0's lane, time slot 0 getting past it */
static int s_ye1_wreck, s_ye1_plant_rel, s_ye1_pass_rel, s_ye1_wspan;
static void st_ye1_tick(int rel)
{
    TD5_Actor *a0 = td5_game_get_actor(0), *w;
    if (!a0) return;
    if (s_ye1_wreck < 0) {
        if (rel >= 45 && s_ye1_plant_rel < 0) {
            s_ye1_plant_rel = rel;
            s_ye1_wreck = td5_ai_traffic_dev_plant_wreck(5);
        }
        return;
    }
    if (s_ye1_pass_rel >= 0) return;
    w = td5_game_get_actor(s_ye1_wreck);
    if (!w) return;
    s_ye1_wspan = (int)(int16_t)w->track_span_normalized;
    if ((int)(int16_t)a0->track_span_normalized >= s_ye1_wspan + 2) {
        s_ye1_pass_rel = rel;
        TD5_LOG_I(LOG_TAG, "ye1: slot 0 past the wreck (span %d) at rel=%d, %d ticks after the plant",
                  s_ye1_wspan, rel, rel - s_ye1_plant_rel);
    }
}
static int st_ye1_verdict(char *un, size_t cap)
{
    const int took = s_ye1_pass_rel >= 0 ? s_ye1_pass_rel - s_ye1_plant_rel : -1;
    snprintf(un, cap, "wreck slot %d planted rel=%d at span %d; slot 0 past it after %d ticks (max 240, -1 = never)",
             s_ye1_wreck, s_ye1_plant_rel, s_ye1_wspan, took);
    return s_ye1_wreck < 0 || took < 0 || took > 240;
}

/* [round F FD wrecks] fdw1-wreck-push (601) / fdw2-racer-wreck-push (602), see the rows */
static void st_inv_forget_slot(int slot);   /* a placement, not a jump */
static int s_fdw_wreck, s_fdw_pusher, s_fdw_plant_rel, s_fdw_wspan, s_fdw_pass_rel, s_fdw_retired0, s_fdw_end_span, s_fdw_creep_rel, s_fdw_mx_creep, s_fdw_pass_after_creep;
static long s_fdw_creeps0;
static int s_fdw_fin_rel[3], s_fdw_fin_line[3], s_fdw_fin_place[3], s_fdw_fin_lap[3];
/* per tick after the plant: the wreck's distance inside each wall (min, final) and its height over the road surface
   (min, max, final), with the pusher's height as the reference of a car on its wheels */
static int s_fdw_dlmin, s_fdw_drmin, s_fdw_dlend, s_fdw_drend, s_fdw_gmin, s_fdw_gmax, s_fdw_gend, s_fdw_pgmin, s_fdw_pgmax, s_fdw_nsamp, s_fdw_rails_ok;
static void st_fdw_reset(void)
{
    s_fdw_wreck = -1; s_fdw_pusher = -1; s_fdw_plant_rel = -1; s_fdw_wspan = -1; s_fdw_pass_rel = -1;
    s_fdw_retired0 = 0; s_fdw_creeps0 = 0; s_fdw_end_span = -1; s_fdw_creep_rel = -1; s_fdw_mx_creep = 0;
    s_fdw_pass_after_creep = 0;
    s_fdw_dlmin = s_fdw_drmin = 1 << 30; s_fdw_dlend = s_fdw_drend = 0; s_fdw_gmin = 1 << 30; s_fdw_gmax = -(1 << 30);
    s_fdw_gend = 0; s_fdw_pgmin = 1 << 30; s_fdw_pgmax = -(1 << 30); s_fdw_nsamp = 0; s_fdw_rails_ok = 0;
    for (int i = 0; i < 3; i++) { s_fdw_fin_rel[i] = -1; s_fdw_fin_line[i] = 0; s_fdw_fin_place[i] = 0; s_fdw_fin_lap[i] = 0; }
}
static void st_fdw_tick(int u, int rel)
{
    const int racer_row = u == 602 || u == 604;   /* a knocked-out racer ahead of AI slot 0, no traffic */
    if (u == 604)   /* every racer's end of race: tick, at the line or not, place, lap */
        for (int sl = 0; sl < 3; sl++)
            if (s_fdw_fin_rel[sl] < 0 && td5_game_slot_is_finished(sl)) {
                s_fdw_fin_rel[sl] = rel; s_fdw_fin_line[sl] = td5_game_slot_finished_at_line(sl);
                s_fdw_fin_place[sl] = td5_game_slot_finish_place(sl); s_fdw_fin_lap[sl] = td5_game_get_player_lap(sl);
                TD5_LOG_I(LOG_TAG, "fdw4: slot %d finished rel=%d at_line=%d place %d lap %d", sl, rel,
                          s_fdw_fin_line[sl], s_fdw_fin_place[sl], s_fdw_fin_lap[sl]);
            }
    if (s_fdw_wreck < 0) {
        if (rel < (u == 601 ? 60 : 90) || s_fdw_plant_rel >= 0) return;
        if (u == 601 || u == 603) {
            int n = 0, l = -1, a = 0, nr = 0;
            const int m = td5_ai_traffic_dev_pick_mover(3, 120);
            if (m < 0) return;
            td5_ai_traffic_wreck_retire_stats(&n, &l, &a, &nr);
            s_fdw_retired0 = n;
            s_fdw_creeps0 = td5_ai_traffic_wreck_creeps();
            s_fdw_pusher = m;
            if (u == 601) s_fdw_wreck = td5_ai_traffic_dev_plant_wreck_at(m, 10);
            else {
                s_fdw_wreck = td5_physics_wreck_dev_plant_racer(1, m, 10) >= 0 ? 1 : -1;
                if (s_fdw_wreck >= 0) st_inv_forget_slot(1);
            }
        } else {
            s_fdw_pusher = 0;
            s_fdw_wspan = td5_physics_wreck_dev_plant_racer(1, 0, -10);   /* 10 m ahead on slot 0's own line */
            s_fdw_wreck = s_fdw_wspan >= 0 ? 1 : -1;
            if (s_fdw_wreck >= 0) st_inv_forget_slot(1);
        }
        s_fdw_plant_rel = rel;
        if (s_fdw_wreck >= 0) {
            TD5_Actor *w = td5_game_get_actor(s_fdw_wreck);
            if (w) s_fdw_wspan = (int)(int16_t)w->track_span_normalized;
            TD5_LOG_I(LOG_TAG, "fdw: wreck slot %d planted rel=%d on span %d ahead of slot %d", s_fdw_wreck, rel,
                      s_fdw_wspan, s_fdw_pusher);
        }
        return;
    }
    {
        TD5_Actor *w = td5_game_get_actor(s_fdw_wreck), *p = td5_game_get_actor(s_fdw_pusher);
        int pd = 0, mx = 0;
        if (!w || !p) return;
        td5_physics_wreck_push_stats(s_fdw_wreck, &pd, &mx);
        s_fdw_end_span = (int)(int16_t)w->track_span_normalized;
        {   /* the wreck on the road: walls (signed, + = inside) and height over the surface, world units */
            const int raw = (int)w->track_span_raw;
            int dl = 0, dr = 0;
            const int g = (int)((w->world_pos.y - td5_track_compute_contact_height_bestlane(raw, w->world_pos.x, w->world_pos.z, NULL)) / 256);
            const int pg = (int)((p->world_pos.y - td5_track_compute_contact_height_bestlane((int)p->track_span_raw, p->world_pos.x, p->world_pos.z, NULL)) / 256);
            if (td5_track_rail_dists(raw, w->world_pos.x, w->world_pos.z, &dl, &dr)) {
                s_fdw_rails_ok++;
                if (dl < s_fdw_dlmin) s_fdw_dlmin = dl;
                if (dr < s_fdw_drmin) s_fdw_drmin = dr;
                s_fdw_dlend = dl; s_fdw_drend = dr;
            }
            if (g < s_fdw_gmin) s_fdw_gmin = g;
            if (g > s_fdw_gmax) s_fdw_gmax = g;
            s_fdw_gend = g;
            if (pg < s_fdw_pgmin) s_fdw_pgmin = pg;
            if (pg > s_fdw_pgmax) s_fdw_pgmax = pg;
            s_fdw_nsamp++;
            if ((rel % 30) == 0)
                TD5_LOG_I(LOG_TAG, "fdw: rel=%d wreck raw span %d walls L %d R %d, height over road %d (pusher %d)",
                          rel, raw, dl, dr, g, pg);
        }
        if (!racer_row && s_fdw_creep_rel < 0) {
            /* the PUSHER is the first traffic car that creeps into this wreck (held behind it 60 ticks) */
            int i;
            for (i = 6; i < TD5_MAX_TOTAL_ACTORS && s_fdw_creep_rel < 0; i++) {
                TD5_Actor *c = td5_game_get_actor(i);
                if (!c || i == s_fdw_wreck || td5_ai_traffic_wreck_held(i) < 60) continue;
                if (abs((int)(int16_t)c->track_span_normalized - s_fdw_end_span) > 4) continue;
                s_fdw_pusher = i; p = c;
                s_fdw_creep_rel = rel; s_fdw_mx_creep = mx;
                TD5_LOG_I(LOG_TAG, "fdw: slot %d starts to creep into the wreck at rel=%d (wreck slid %d u so far)", i, rel, mx);
            }
        }
        if (!racer_row && s_fdw_creep_rel >= 0 && s_fdw_pass_rel < 0 && !td5_ai_traffic_dynamic_parked(s_fdw_pusher) &&
            (int)(int16_t)p->track_span_normalized > s_fdw_end_span + 12) {
            s_fdw_pass_rel = -2;   /* recycled / teleported, not a pass */
        }
        if (s_fdw_pass_rel == -1 && (racer_row || s_fdw_creep_rel >= 0) &&
            (int)(int16_t)p->track_span_normalized >= s_fdw_end_span + 2) {
            s_fdw_pass_rel = rel;
            s_fdw_pass_after_creep = s_fdw_creep_rel >= 0;
            TD5_LOG_I(LOG_TAG, "fdw: slot %d past the wreck (span %d) at rel=%d, %d ticks after the plant; wreck slid %d u",
                      s_fdw_pusher, s_fdw_end_span, rel, rel - s_fdw_plant_rel, mx);
        }
        if (getenv("TD5RE_FDW_TRACE") && (rel % 5) == 0 && rel - s_fdw_plant_rel <= 600) {
            /* DEV trace: every car within 3 spans of the wreck, in the wreck's frame (fwd, side), world units */
            const int yw = (int)((w->euler_accum.yaw >> 8) & 0xFFF);
            const double hs = sin((double)yw * 6.283185307 / 4096.0), hc = cos((double)yw * 6.283185307 / 4096.0);
            int i;
            for (i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
                TD5_Actor *c = td5_game_get_actor(i);
                double dx, dz;
                if (!c || i == s_fdw_wreck) continue;
                if (abs((int)(int16_t)c->track_span_normalized - s_fdw_end_span) > 3) continue;
                dx = (double)(c->world_pos.x - w->world_pos.x) / 256.0; dz = (double)(c->world_pos.z - w->world_pos.z) / 256.0;
                if (i >= 6 && td5_ai_traffic_dynamic_parked(i)) continue;   /* a parked (hidden) slot is not on the road */
                TD5_LOG_I(LOG_TAG, "fdwt: rel=%d car %d fwd=%.0f side=%.0f v=%d held=%d brk=%d | wreck v=(%d,%d) yaw=%d",
                          rel, i, dx * hs + dz * hc, dx * hc - dz * hs, (int)c->longitudinal_speed,
                          td5_ai_traffic_wreck_held(i), (int)c->brake_flag, (int)w->linear_velocity_x, (int)w->linear_velocity_z, yw);
            }
        }
        if ((rel % 30) == 0)
            TD5_LOG_I(LOG_TAG, "fdw: rel=%d wreck span %d slide ticks %d max %d u; pusher %d span %d v=%d",
                      rel, s_fdw_end_span, pd, mx, s_fdw_pusher, (int)(int16_t)p->track_span_normalized,
                      (int)p->longitudinal_speed);
    }
}
static int st_fdw_verdict(int u, char *un, size_t cap)
{
    int pd = 0, mx = 0, n = 0, l = -1, a = 0, nr = 0;
    const long creeps = td5_ai_traffic_wreck_creeps() - s_fdw_creeps0;
    int n0 = 0, ret;
    td5_physics_wreck_push_stats(s_fdw_wreck, &pd, &mx);
    if (u == 601 || u == 603) {
        const int ko_ok = u == 601 || td5_damage_slot_knocked_out(1);
        td5_ai_traffic_wreck_retire_stats(&n, &l, &a, &nr);
        n0 = snprintf(un, cap, "wreck slot %d%s planted rel=%d span %d ahead of traffic %d; creeps %ld, wreck slid %d u (%d ticks), "
                 "ends span %d; pusher creeps at rel %d (wreck slid %d u after), past at rel %d; wreck-arm retires %d",
                 s_fdw_wreck, u == 603 ? (ko_ok ? " (racer, ko)" : " (racer, NOT ko)") : "", s_fdw_plant_rel,
                 s_fdw_wspan, s_fdw_pusher, creeps, mx, pd, s_fdw_end_span, s_fdw_creep_rel, mx - s_fdw_mx_creep, s_fdw_pass_rel, n - s_fdw_retired0);
        if (u == 603)   /* traffic shoved the knocked-out racer (a ram or a creep) and it is still a wreck */
            ret = s_fdw_wreck < 0 || !ko_ok || mx < 600;
        else
            ret = s_fdw_wreck < 0 || creeps < 1 || s_fdw_creep_rel < 0 || n != s_fdw_retired0 || !ko_ok ||
                  (mx - s_fdw_mx_creep < 600 && !s_fdw_pass_after_creep);
    } else if (u == 604) {
        static const char *const nm[3] = { "slot 0", "slot 1 (wreck)", "slot 2" };
        int k;
        n0 = snprintf(un, cap, "circuit (type %d, %d laps): slot 1 knocked out rel=%d span %d (ko=%d), slid %d u (%d ticks), "
                      "ends span %d", (int)g_td5.track_type, (int)g_td5.circuit_lap_count, s_fdw_plant_rel, s_fdw_wspan,
                      td5_damage_slot_knocked_out(1), mx, pd, s_fdw_end_span);
        for (k = 0; k < 3 && n0 > 0 && (size_t)n0 < cap; k++)
            n0 += snprintf(un + n0, cap - (size_t)n0, "; %s %s rel %d place %d pos %d lap %d", nm[k],
                           s_fdw_fin_rel[k] < 0 ? "never finished" : (s_fdw_fin_line[k] ? "finished at the line" : "classed at the race end, not at the line"),
                           s_fdw_fin_rel[k], s_fdw_fin_place[k], td5_game_get_finish_position(k) + 1, s_fdw_fin_rel[k] < 0 ? td5_game_get_player_lap(k) : s_fdw_fin_lap[k]);
        ret = s_fdw_wreck < 0 || !td5_damage_slot_knocked_out(1) || !s_fdw_fin_line[0] || s_fdw_fin_line[1];
    } else {
        n0 = snprintf(un, cap, "racer slot 1 knocked out rel=%d span %d (ko=%d); slid %d u (%d ticks), ends span %d; slot 0 past "
                 "it at rel %d (%d ticks after)", s_fdw_plant_rel, s_fdw_wspan, td5_damage_slot_knocked_out(1), mx, pd,
                 s_fdw_end_span, s_fdw_pass_rel, s_fdw_pass_rel >= 0 ? s_fdw_pass_rel - s_fdw_plant_rel : -1);
        ret = s_fdw_wreck < 0 || mx < 600 || !td5_damage_slot_knocked_out(1) || s_fdw_pass_rel < 0;
    }
    /* ON THE ROAD: inside both walls the whole time and its height over the surface within the pusher's own range
       (+-150 u), i.e. on its wheels on the road, never sunk into it or lifted off it */
    if (n0 > 0 && (size_t)n0 < cap)
        snprintf(un + n0, cap - (size_t)n0, "; after the pushes (%d samples): walls min L %d R %d, final L %d R %d; "
                 "height over road min %d max %d final %d (pusher %d..%d)", s_fdw_nsamp, s_fdw_dlmin, s_fdw_drmin,
                 s_fdw_dlend, s_fdw_drend, s_fdw_gmin, s_fdw_gmax, s_fdw_gend, s_fdw_pgmin, s_fdw_pgmax);
    if (s_fdw_nsamp < 1 || s_fdw_rails_ok < 1 || s_fdw_dlmin < 0 || s_fdw_drmin < 0 ||
        s_fdw_gmin < s_fdw_pgmin - 150 || s_fdw_gmax > s_fdw_pgmax + 150) ret = 1;
    return ret;
}

/* [round Z ZB item 1] zb1-wedge-reverse: plant a wedge, see whether the car reverses out without the reset */
#define ZB1_SLOT 1
static void st_inv_forget_slot(int slot);   /* a placement, not a jump (defined with the invariant checker) */
static int s_zb1_plant_span, s_zb1_plant_rel, s_zb1_end_span;
static void st_zb1_tick(int rel)
{
    if (s_zb1_plant_rel < 0 && rel >= 60) {
        s_zb1_plant_rel = rel;
        s_zb1_plant_span = td5_physics_ai_wedge_dev_plant(ZB1_SLOT, 30);
        st_inv_forget_slot(ZB1_SLOT);
    }
    if (s_zb1_plant_rel >= 0) s_zb1_end_span = td5_game_get_slot_span(ZB1_SLOT);
}
static int st_zb1_verdict(int u, char *un, size_t cap)
{
    int att = 0, freed = 0, resets = 0, ft = 0;
    td5_physics_ai_wedge_stats(&att, &freed, &resets, &ft);
    if (u == 402) {
        snprintf(un, cap, "wedges on seed %s: attempts %d, freed %d (avg %d ticks), resets %d",
                 getenv("TD5RE_AUTOTRACK_SEED") ? getenv("TD5RE_AUTOTRACK_SEED") : "?", att, freed,
                 freed > 0 ? ft / freed : -1, resets);
        return 0;
    }
    snprintf(un, cap, "slot %d planted rel=%d on span %d, ends on span %d; attempts %d, freed %d (avg %d ticks), resets %d",
             ZB1_SLOT, s_zb1_plant_rel, s_zb1_plant_span, s_zb1_end_span, att, freed, freed > 0 ? ft / freed : -1, resets);
    return s_zb1_plant_span < 0 || att < 1 || freed < 1 || resets != 0 || s_zb1_end_span < s_zb1_plant_span + 10;
}

/* [round Z ZB item 2] zb2-wreck-retire: a wreck between two split-screen players, out of both views */
static int s_zb2_wreck, s_zb2_plant_rel, s_zb2_gone_rel, s_zb2_anchor, s_zb2_d0, s_zb2_d1;
static void st_zb2_tick(int rel)
{
    const int sp0 = td5_game_get_slot_span(0), sp1 = td5_game_get_slot_span(1);
    if (s_zb2_wreck >= 0) {
        if (s_zb2_gone_rel < 0) {
            TD5_Actor *w = td5_game_get_actor(s_zb2_wreck);
            if (w) { s_zb2_d0 = (int)(int16_t)w->track_span_normalized - sp0; s_zb2_d1 = (int)(int16_t)w->track_span_normalized - sp1; }
            if (td5_ai_traffic_dynamic_parked(s_zb2_wreck)) s_zb2_gone_rel = rel;
        }
        return;
    }
    if (s_zb2_plant_rel >= 0 || rel < 60 || sp1 - sp0 < 360) return;
    s_zb2_plant_rel = rel;
    s_zb2_anchor = 1;
    s_zb2_wreck = td5_ai_traffic_dev_plant_wreck_at(1, -100);
}
static int st_zb2_verdict(int u, char *un, size_t cap)
{
    int n = 0, last = -1, age = 0, nearest = 0;
    td5_ai_traffic_wreck_retire_stats(&n, &last, &age, &nearest);
    if (u == 404) {
        snprintf(un, cap, "wrecks retired by the wreck arm: %d (last slot %d age %d nearest camera car %d spans)", n, last, age, nearest);
        return 0;
    }
    snprintf(un, cap, "wreck %d planted rel=%d (to slot0 %+d, slot1 %+d spans), gone rel=%d; arm 0x100 retired %d (last %d age %d)",
             s_zb2_wreck, s_zb2_plant_rel, s_zb2_d0, s_zb2_d1, s_zb2_gone_rel, n, last, age);
    /* [round F FD wrecks] PUSHABLE wrecks (default) never retire through the wreck arm: PASS = it did not */
    if (td5_physics_wreck_pushable() && !td5_env_flag_off("TD5RE_TRAFFIC_WRECK_RETIRE"))
        return s_zb2_wreck < 0 || n != 0;
    return s_zb2_wreck < 0 || n < 1 || last != s_zb2_wreck || age < 300 || s_zb2_gone_rel < 0;
}

/* [round Y YE item 3] ye3-infect-retarget: script one infection of the AI cop's target */
#define YE3_COP 1
static int s_ye3_victim, s_ye3_infect_rel, s_ye3_conv_rel, s_ye3_kept, s_ye3_after;
static void st_ye3_tick(int rel)
{
    const int t = td5_ai_cop_target(YE3_COP);
    if (s_ye3_victim < 0) {
        if (rel >= 150 && t >= 0 && !td5_game_cop_chase_is_cop(t)) {
            s_ye3_victim = t;
            s_ye3_infect_rel = rel;
            td5_game_infect_request(t);
            TD5_LOG_I(LOG_TAG, "ye3: rel=%d cop %d chases %d -> INFECT %d", rel, YE3_COP, t, t);
        }
        return;
    }
    if (s_ye3_conv_rel < 0) {
        if (!td5_game_cop_chase_is_cop(s_ye3_victim)) return;
        s_ye3_conv_rel = rel;
    }
    s_ye3_after++;
    if (t == s_ye3_victim) s_ye3_kept++;
}
static int st_ye3_verdict(char *un, size_t cap)
{
    const int fail = s_ye3_victim < 0 || s_ye3_conv_rel < 0 || s_ye3_after < 30 || s_ye3_kept > 3;
    snprintf(un, cap, "infect at rel=%d victim=%d converted rel=%d; cop %d kept the new cop as target %d of %d "
             "ticks after (max 3), target now %d, suspect=%d", s_ye3_infect_rel, s_ye3_victim, s_ye3_conv_rel,
             YE3_COP, s_ye3_kept, s_ye3_after, td5_ai_cop_target(YE3_COP),
             s_ye3_victim >= 0 ? td5_game_cop_chase_is_suspect(s_ye3_victim) : -1);
    return fail;
}

/* [round Z ZF] z rows 601/602 (see z_check). Per sim tick while the race runs. */
static int s_zf_ticks, s_zf_armed_seen, s_zf_bad_timer, s_zf_special;
static void st_zf_reset(void)
{
    s_zf_ticks = 0; s_zf_armed_seen = 0; s_zf_bad_timer = 0; s_zf_special = 0;
}
static void st_zf_tick(void)
{
    int s, n = td5_game_get_racer_count();
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    s_zf_ticks++;
    if (td5_game_td6_cp_timer_active()) s_zf_armed_seen = 1;
    if (g_special_encounter) s_zf_special = 1;
    for (s = 0; s < n; s++) {
        TD5_Actor *a = td5_game_get_actor(s);
        if (a && td5_game_get_slot_state(s) != 2 && (uint16_t)a->pending_finish_timer != 0x7FFF) s_zf_bad_timer++;
    }
}
static int st_zf_verdict(int code, char *un, size_t cap)
{
    int s, n = td5_game_get_racer_count(), fail = 0, outs = 0, fins = 0, unfin = 0, short_ai = 0;
    size_t l;
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    if (code == 601) {
        for (s = 0; s < n; s++) { int to = 0; td5_game_td6_cp_slot_report(s, &to, NULL, NULL, NULL); outs += to; }
        fail = s_zf_ticks < 100 || s_zf_armed_seen || s_zf_special || outs > 0 || s_zf_bad_timer > 0;
        snprintf(un, cap, "%d ticks: timer armed %d, countdown digit gate %d, time-outs %d, slot-ticks with a live "
                 "timer %d (want 0 0 0 0)", s_zf_ticks, s_zf_armed_seen, s_zf_special, outs, s_zf_bad_timer);
        return fail;
    }
    l = (size_t)snprintf(un, cap, "track %d tier %d ai_model %d armed %d:", g_td5.track_index,
                         g_td5.difficulty_tier, g_td5.ini.ai_model, s_zf_armed_seen);
    for (s = 0; s < n; s++) {
        int to = 0, left = -1, cps = 0, vmin = 0x7FFF, st = td5_game_get_slot_state(s);
        td5_game_td6_cp_slot_report(s, &to, &left, &cps, &vmin);
        if (to) outs++; else if (st == 2) fins++; else unfin++;
        if (vmin < 0) short_ai++;
        if (l < cap) l += (size_t)snprintf(un + l, cap - l, " s%d %s v%d", s, to ? "OUT" : st == 2 ? "fin" : "run",
                                            vmin);
    }
    fail = !s_zf_armed_seen || outs > 0 || unfin > 0 || fins == 0 || short_ai > 0;
    return fail;
}

/* [integ round Y] yh rows (u_check 301..304), see the row table. Per sim tick while the race runs. */
#define YH1_SPAN_LO            604
#define YH1_SPAN_HI            618
#define YH1_MAX_FLIPS_PER_100  40   /* measured 2026-12-01 over 100 ticks: 0.0 with the fix, 98.0 with TD5RE_ROLL_DAMP_AXES=0 */
#define YH7_JUDGE_TICKS        24
static int s_yh_prev_roll, s_yh_prev_d, s_yh_have;
static int s_yh1_ticks, s_yh1_flips, s_yh1_maxstep, s_yh1_gaps;
static int s_yh2_timeout_rel, s_yh2_max_span, s_yh2_timer;
static int s_yh_fin_rel[TD5_MAX_RACER_SLOTS], s_yh_fin_span[TD5_MAX_RACER_SLOTS];
static int s_yh_fin_spd[TD5_MAX_RACER_SLOTS], s_yh_judge_spd[TD5_MAX_RACER_SLOTS];
static int s_yh_after_max[TD5_MAX_RACER_SLOTS], s_yh_after_min[TD5_MAX_RACER_SLOTS];
static int s_yh_last_rel;

static void st_yh_reset(void)
{
    int i;
    s_yh_prev_roll = 0; s_yh_prev_d = 0; s_yh_have = 0;
    s_yh1_ticks = 0; s_yh1_flips = 0; s_yh1_maxstep = 0; s_yh1_gaps = 0;
    s_yh2_timeout_rel = -1; s_yh2_max_span = -1; s_yh2_timer = -1;
    s_yh_last_rel = -1;
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_yh_fin_rel[i] = -1; s_yh_fin_span[i] = -1; s_yh_fin_spd[i] = 0; s_yh_judge_spd[i] = -1;
        s_yh_after_max[i] = -1; s_yh_after_min[i] = 0x7FFFFFFF;
    }
}

static int s_fd1_left_by_us;   /* [round F FD] fd1-left-race set TD5RE_TG_NET_LEFT itself */
static int s_fd4_ra_by_us;     /* [round F FD feature 4] fd4-roundabout-race set TD5RE_TG_ROUNDABOUTS itself */
static int s_fd5_dv_by_us;     /* [round F FD feature 5] fd5-divided-race set TD5RE_TG_DIVIDED itself */
static unsigned s_fd6_by_us;   /* [round F FD feature 6] fd6-arch-race knobs it set itself (bits) */
static unsigned s_fd6_under;   /* racers seen on the arch's span (bit s) */
static void st_fd6_tick(void)
{
    const int arch = td5_trackgen_arch_span();
    int s, nr = td5_game_get_racer_count();
    if (arch < 0) return;
    if (nr > TD5_MAX_RACER_SLOTS) nr = TD5_MAX_RACER_SLOTS;
    for (s = 0; s < nr; s++) {
        const TD5_Actor *a = td5_game_get_actor(s);
        if (a && (int)a->track_span_raw >= arch - 1 && (int)a->track_span_raw <= arch + 1) s_fd6_under |= 1u << s;
    }
}
/* [round F FD feature 5] racers seen on an oncoming carriageway (bit s) / on a divided race carriageway; traffic
 * samples on each, and those running the wrong way for their carriageway */
static unsigned s_fd5_onc, s_fd5_race;
static long s_fd5_trf_onc, s_fd5_trf_onc_bad, s_fd5_trf_race, s_fd5_trf_race_bad;
static void st_fd5_tick(void)
{
    int s, nr = td5_game_get_racer_count(), total = td5_game_get_total_actor_count();
    if (nr > TD5_MAX_RACER_SLOTS) nr = TD5_MAX_RACER_SLOTS;
    if (total > TD5_MAX_TOTAL_ACTORS) total = TD5_MAX_TOTAL_ACTORS;
    for (s = 0; s < total; s++) {
        const TD5_Actor *a = td5_game_get_actor(s);
        int ld, pol;
        if (!a) continue;
        ld = td5_track_span_lane_dir((int)a->track_span_raw);
        if (s < nr) {
            if (ld < 0) continue;
            if (ld == 1) s_fd5_onc |= 1u << s; else s_fd5_race |= 1u << s;
            continue;
        }
        pol = td5_ai_traffic_slot_polarity(s);
        if (pol < 0 || td5_ai_traffic_dynamic_parked(s)) continue;
#ifndef TD5RE_RELEASE
        {   /* DEV TD5RE_FD5_TRACE="lo,hi": per-tick trace of every traffic car on raw spans lo..hi */
            static int t_lo = -2, t_hi = -1;
            const int raw = (int)a->track_span_raw;
            if (t_lo == -2) { const char *e = getenv("TD5RE_FD5_TRACE"); t_lo = -1;
                if (e && sscanf(e, "%d,%d", &t_lo, &t_hi) != 2) t_lo = -1; }
            if (t_lo >= 0 && raw >= t_lo && raw <= t_hi) {
                int dl = 0, dr = 0;
                td5_track_rail_dists(raw, a->world_pos.x, a->world_pos.z, &dl, &dr);
                TD5_LOG_I(LOG_TAG, "fd5trace: slot=%d pol=%d span=%d sub=%d dl=%d dr=%d v=%d x=%d z=%d steer=%d yaw=%d",
                          s, pol, raw, (int)a->track_sub_lane_index, dl, dr, (int)(a->longitudinal_speed >> 8),
                          (int)(a->world_pos.x >> 8), (int)(a->world_pos.z >> 8), (int)a->steering_command, (int)(((a->euler_accum.yaw) >> 8) & 0xFFF));
            }
        }
#endif
        if (ld < 0) continue;
        if (ld == 1) {
            s_fd5_trf_onc++;
            if (pol != 1) {
                if (s_fd5_trf_onc_bad < 3)
                    TD5_LOG_I(LOG_TAG, "fd5: traffic slot %d down-track on an oncoming carriageway: raw %d acc %d sub %d",
                              s, (int)a->track_span_raw, (int)a->track_span_accumulated, (int)a->track_sub_lane_index);
                s_fd5_trf_onc_bad++;
            }
        }
        else {
            s_fd5_trf_race++;
            if (pol != 0) {
                if (s_fd5_trf_race_bad < 3 || (s_fd5_trf_race_bad % 60) == 0)
                    TD5_LOG_I(LOG_TAG, "fd5: traffic slot %d oncoming on a race carriageway: raw %d acc %d sub %d",
                              s, (int)a->track_span_raw, (int)a->track_span_accumulated, (int)a->track_sub_lane_index);
                s_fd5_trf_race_bad++;
            }
        }
    }
}
/* [round F FD feature 3] per shortcut and racer: the tick it passed the fork span, whether it drove the shortcut,
 * the tick it reached the rejoin */
#define FD3_MAX 8
static int s_fd3_tf[FD3_MAX][TD5_MAX_RACER_SLOTS], s_fd3_tr[FD3_MAX][TD5_MAX_RACER_SLOTS];
static unsigned char s_fd3_took[FD3_MAX][TD5_MAX_RACER_SLOTS];
static unsigned s_fd3_by_us;   /* knobs fd3-shortcut-race set itself (bits) */
static void st_fd3_reset(void)
{
    int i, s;
    for (i = 0; i < FD3_MAX; i++)
        for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) { s_fd3_tf[i][s] = -1; s_fd3_tr[i][s] = -1; s_fd3_took[i][s] = 0; }
}
static void st_fd3_tick(int rel)
{
    int s, i, nr = td5_game_get_racer_count();
    const int n = td5_track_shortcut_count();
    if (nr > TD5_MAX_RACER_SLOTS) nr = TD5_MAX_RACER_SLOTS;
    for (s = 0; s < nr; s++) {
        const TD5_Actor *a = td5_game_get_actor(s);
        int raw;
        if (!a) continue;
        raw = (int)a->track_span_raw;
        for (i = 0; i < n && i < FD3_MAX; i++) {
            int F, R, c0, c1;
            if (!td5_track_shortcut_get(i, &F, &R, &c0, &c1)) continue;
            if (s_fd3_tf[i][s] < 0 && raw >= F - 1 && raw <= F + 3) s_fd3_tf[i][s] = rel;
            if (s_fd3_tf[i][s] >= 0 && raw >= c0 && raw <= c1) s_fd3_took[i][s] = 1;
#ifndef TD5RE_RELEASE
            if (raw >= c0 && raw <= c1 && (rel % 15) == 0 && td5_env_flag_off("TD5RE_FD3_TRACE"))
                TD5_LOG_I(LOG_TAG, "fd3trace: rel=%d slot=%d span=%d sub=%d v=%d x=%d z=%d y=%d steer=%d yaw=%d",
                          rel, s, raw, (int)a->track_sub_lane_index, (int)(a->longitudinal_speed >> 8),
                          (int)(a->world_pos.x >> 8), (int)(a->world_pos.z >> 8), (int)(a->world_pos.y >> 8),
                          (int)a->steering_command, (int)(((a->euler_accum.yaw) >> 8) & 0xFFF));
#endif
            if (s_fd3_tf[i][s] >= 0 && s_fd3_tr[i][s] < 0 && raw >= R && raw <= R + 6) s_fd3_tr[i][s] = rel;
        }
    }
}
/* [round F FD feature 4] per roundabout: which racers drove the main half (bit s) and the corridor half */
static unsigned s_fd4_main[32], s_fd4_corr[32];
static void st_fd4_tick(void)
{
    int s, i, nr = td5_game_get_racer_count();
    const int n = td5_track_ra_ring_count();
    if (nr > TD5_MAX_RACER_SLOTS) nr = TD5_MAX_RACER_SLOTS;
    for (s = 0; s < nr; s++) {
        const TD5_Actor *a = td5_game_get_actor(s);
        int raw;
        if (!a) continue;
        raw = (int)a->track_span_raw;
        for (i = 0; i < n && i < 32; i++) {
            int F, R, c0, c1;
            if (!td5_track_ra_ring(i, &F, &R, &c0, &c1)) continue;
            if (raw > F + 2 && raw < R - 2) s_fd4_main[i] |= 1u << s;
            if (raw >= c0 + 2 && raw <= c1 - 2) s_fd4_corr[i] |= 1u << s;
        }
    }
}
static int s_zc_mix_by_us;     /* [round F FD] a zc row pinned TD5RE_AI_BRANCH_RNG_MIX=0 itself */
static int s_fd1_grid_by_us;   /* [round F FD] fd1-left-assist set TD5RE_GRID_MAIN_LANE=0 itself */
/* [round Z ZA] za-td6-branch-*: branch stalls per racer slot */
#define ZA_STALL_TICKS 90
static int s_za_best[TD5_MAX_RACER_SLOTS], s_za_best_rel[TD5_MAX_RACER_SLOTS], s_za_in_stall[TD5_MAX_RACER_SLOTS];
static int s_za_was_branch[TD5_MAX_RACER_SLOTS], s_za_done[TD5_MAX_RACER_SLOTS];
static int s_za_branch_stalls, s_za_main_stalls, s_za_traversals, s_za_entries, s_za_first_raw, s_za_first_slot, s_za_over;
static void st_za_reset(void)
{
    int i;
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_za_best[i] = -0x8000; s_za_best_rel[i] = 0; s_za_in_stall[i] = 0;
        s_za_was_branch[i] = 0; s_za_done[i] = 0;
    }
    s_za_branch_stalls = 0; s_za_main_stalls = 0; s_za_traversals = 0; s_za_entries = 0;
    s_za_first_raw = -1; s_za_first_slot = -1; s_za_over = 0;
}
static void st_za_tick(int rel)
{
    const int ring = td5_track_get_ring_length();
    int s, n = td5_game_get_racer_count();
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    if (rel < 60 || ring <= 0) return;   /* the start: cars leave the grid */
    /* [round I ID item 3] The race is over (the end latch is set: slot 0 finished): stop counting. On the TD6 tracks
     * the game runs as one-lap circuits (Switzerland, Cape Hatteras) ai_finish_stop then brakes every AI car that
     * is still driving to a halt, and a car standing on a corridor was counted as a branch stall 90 ticks later:
     * Switzerland reverse 509 (seed 11: slot 0 finished at tick 1737, "stall" at 1841) and 516 (seed 22: 1882,
     * 1987), the two stalls round H listed as "not analysed", and Cape Hatteras forward 674. */
    if (g_td5.race_end_fade_state > 0) {
        if (!s_za_over) { s_za_over = 1; TD5_LOG_I(LOG_TAG, "za: race over at rel=%d, stall counting stops", rel); }
        return;
    }
    for (s = 0; s < n; s++) {
        TD5_Actor *a = td5_game_get_actor(s);
        int raw, acc, onb;
        if (!a || s_za_done[s]) continue;
        if (td5_game_get_slot_state(s) == 2) { s_za_done[s] = 1; continue; }   /* finished: stops counting */
        raw = (int)a->track_span_raw;
        acc = (int)a->track_span_accumulated;
        onb = raw > ring;
#ifndef TD5RE_RELEASE
        {   /* [round F FD item D] DEV TD5RE_ZA_TRACE="slot,lo,hi": per-tick trace of one car on raw spans lo..hi, with
             * every other racer within 2 spans of it (span, sub, speed, lateral distance) */
            static int tr_slot = -2, tr_lo = 0, tr_hi = -1;
            if (tr_slot == -2) {
                const char *e = getenv("TD5RE_ZA_TRACE");
                tr_slot = -1;
                if (e && sscanf(e, "%d,%d,%d", &tr_slot, &tr_lo, &tr_hi) != 3) tr_slot = -1;
            }
            if (s == tr_slot && raw >= tr_lo && raw <= tr_hi) {
                char nb[256]; size_t o = 0; int q, dl = 0, dr = 0;
                td5_track_rail_dists(raw, a->world_pos.x, a->world_pos.z, &dl, &dr);
                nb[0] = 0;
                for (q = 0; q < n && o < sizeof nb; q++) {
                    TD5_Actor *b = td5_game_get_actor(q);
                    int br;
                    if (q == s || !b) continue;
                    br = (int)b->track_span_raw;
                    if (br < raw - 2 || br > raw + 2) continue;
                    o += (size_t)snprintf(nb + o, sizeof nb - o, " s%d@%d/%d v=%d d=%d", q, br, (int)b->track_sub_lane_index,
                                          (int)(b->longitudinal_speed >> 8),
                                          (int)(sqrt(((double)b->world_pos.x - a->world_pos.x) * ((double)b->world_pos.x - a->world_pos.x) +
                                                     ((double)b->world_pos.z - a->world_pos.z) * ((double)b->world_pos.z - a->world_pos.z)) / 256.0));
                }
                TD5_LOG_I(LOG_TAG, "zatrace: rel=%d slot=%d span=%d sub=%d dl=%d dr=%d v=%d steer=%d yaw=%d |%s",
                          rel, s, raw, (int)a->track_sub_lane_index, dl, dr, (int)(a->longitudinal_speed >> 8),
                          (int)a->steering_command, (int)(((a->euler_accum.yaw) >> 8) & 0xFFF), nb);
            }
        }
#endif
        if (onb && !s_za_was_branch[s]) s_za_entries++;
        if (!onb && s_za_was_branch[s]) s_za_traversals++;
        s_za_was_branch[s] = onb;
        if (acc > s_za_best[s]) { s_za_best[s] = acc; s_za_best_rel[s] = rel; s_za_in_stall[s] = 0; continue; }
        if (!s_za_in_stall[s] && rel - s_za_best_rel[s] >= ZA_STALL_TICKS) {
            s_za_in_stall[s] = 1;
            if (onb) {
                s_za_branch_stalls++;
                if (s_za_first_raw < 0) { s_za_first_raw = raw; s_za_first_slot = s; }
            } else {
                s_za_main_stalls++;
            }
            TD5_LOG_I(LOG_TAG, "za: slot %d stalled %d ticks at raw span %d (%s) rel=%d", s, ZA_STALL_TICKS, raw,
                      onb ? "BRANCH" : "main road", rel);
        }
    }
}
/* [round F FD item 1] fd1-left-race: a full AI field (+ traffic) races the auto track with LEFT corridors.
 * Per car and tick: which corridor side its span is on (td5_track_corridor_side), so left-corridor ENTRIES and
 * EXITS are counted; for FD1_REJOIN_TICKS ticks after an exit the walker's sub-lane is compared with the lane
 * quad the chassis point is really in (td5_track_lane_at_world): a difference of 2+ lanes is the corridor-end
 * lane shift this item fixes (counted for right corridors too, as the control). Racer stalls (no progress in
 * FD1_STALL_TICKS) are split by where they happen. At the first tick td5_track_fork_lane_audit checks, for every
 * lane of every fork / corridor-end span, that the lane the lane-assist look-ahead and the traffic target step to
 * starts where the lane left ends (the walker itself re-walks the quads inside its tick, so its stored lane hides
 * a wrong remap; these predictive steps do not). PASS = the track has a left fork, 0 lane jumps at left forks, at
 * least one racer drove a left corridor end to end, no rejoin tick with a 2+ lane mismatch, no stall on a left
 * corridor, every racer finished. TD5RE_TRACK_LEFT_CORR_END=0 is the control (the old shift): it must FAIL on the
 * lane-jump count. */
#define FD1_STALL_TICKS  90
#define FD1_REJOIN_TICKS 30
static int s_fd1_best[TD5_MAX_TOTAL_ACTORS], s_fd1_best_rel[TD5_MAX_TOTAL_ACTORS], s_fd1_in_stall[TD5_MAX_TOTAL_ACTORS];
static int s_fd1_cls[TD5_MAX_TOTAL_ACTORS], s_fd1_after[TD5_MAX_TOTAL_ACTORS], s_fd1_after_cls[TD5_MAX_TOTAL_ACTORS];
static int s_fd1_done[TD5_MAX_TOTAL_ACTORS];
static int s_fd1_left_forks, s_fd1_entries, s_fd1_exits, s_fd1_trf_entries, s_fd1_trf_exits, s_fd1_rexits;
static int s_fd1_stall_left, s_fd1_stall_other, s_fd1_bad[3], s_fd1_out[3], s_fd1_rj_ticks[3];
static int s_fd1_first_slot, s_fd1_first_span, s_fd1_first_sub, s_fd1_first_lane, s_fd1_finished, s_fd1_racers;
static unsigned s_fd1_fla[4];   /* td5_track_fork_lane_audit: left steps / jumps, right steps / jumps */
static int s_fd1_start_cls, s_fd1_p0_acc0, s_fd1_p0_acc;   /* fd1-left-assist: slot 0's start class, progress */
static int s_fd1_p0_rj_lo, s_fd1_p0_rj_hi;   /* slot 0's lane (geometric) over the rejoin window after a left corridor */
static void st_fd1_reset(void)
{
    int i;
    for (i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
        s_fd1_best[i] = -0x8000; s_fd1_best_rel[i] = 0; s_fd1_in_stall[i] = 0;
        s_fd1_cls[i] = -1; s_fd1_after[i] = 0; s_fd1_after_cls[i] = 0; s_fd1_done[i] = 0;
    }
    s_fd1_left_forks = -1; s_fd1_entries = s_fd1_exits = s_fd1_trf_entries = s_fd1_trf_exits = s_fd1_rexits = 0;
    s_fd1_stall_left = s_fd1_stall_other = 0;
    for (i = 0; i < 3; i++) { s_fd1_bad[i] = 0; s_fd1_out[i] = 0; s_fd1_rj_ticks[i] = 0; }
    s_fd1_first_slot = s_fd1_first_span = s_fd1_first_sub = s_fd1_first_lane = -1;
    s_fd1_finished = 0; s_fd1_racers = 0;
    s_fd1_fla[0] = s_fd1_fla[1] = s_fd1_fla[2] = s_fd1_fla[3] = 0;
    s_fd1_start_cls = -1; s_fd1_p0_acc0 = s_fd1_p0_acc = 0;
    s_fd1_p0_rj_lo = 99; s_fd1_p0_rj_hi = -1;
}
static int st_fd3_verdict(char *un, size_t cap)
{
    const int n = td5_track_shortcut_count();
    int i, s, took = 0, stayed = 0, gain_ok = 1, compared = 0;
    char per[200];
    size_t o = 0;
    per[0] = 0;
    for (i = 0; i < n && i < FD3_MAX; i++) {
        long tc = 0, tm = 0; int nc = 0, nm = 0;
        for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
            if (s_fd3_tf[i][s] < 0 || s_fd3_tr[i][s] < 0) continue;
            if (s_fd3_took[i][s]) { tc += s_fd3_tr[i][s] - s_fd3_tf[i][s]; nc++; }
            else                  { tm += s_fd3_tr[i][s] - s_fd3_tf[i][s]; nm++; }
        }
        took += nc; stayed += nm;
        if (nc > 0 && nm > 0) { compared++; if (tc * nm >= tm * nc) gain_ok = 0; }
        if (o < sizeof per - 48)
            o += (size_t)snprintf(per + o, sizeof per - o, "%s#%d %d took %ld t, %d stayed %ld t", i ? "; " : "", i,
                                  nc, nc ? tc / nc : -1L, nm, nm ? tm / nm : -1L);
    }
    snprintf(un, cap, "shortcuts %d; finished %d/%d stalls %d; racers on a shortcut %d, on the main road %d (%s); "
             "compared %d", n, s_fd1_finished, s_fd1_racers, s_fd1_stall_left + s_fd1_stall_other, took, stayed, per, compared);
    return n <= 0 || s_fd1_racers <= 0 || s_fd1_finished < s_fd1_racers || took <= 0 || !gain_ok;
}
static int st_fd4_verdict(char *un, size_t cap)
{
    const int n = td5_track_ra_ring_count();
    int i, both = 0, untouched = 0, spawns = 0, gap = 0, pd = 0, fail;
    char rings[160];
    size_t o = 0;
    rings[0] = 0;
    for (i = 0; i < n && i < 32; i++) {
        int bm = 0, bc = 0, b;
        for (b = 0; b < 32; b++) { bm += (s_fd4_main[i] >> b) & 1u; bc += (s_fd4_corr[i] >> b) & 1u; }
        if (bm + bc == 0) { untouched++; continue; }   /* past the finish: nobody drives it */
        if (bm > 0 && bc > 0) both++;
        if (o < sizeof rings - 12) o += (size_t)snprintf(rings + o, sizeof rings - o, "%s%d/%d", i ? " " : "", bm, bc);
    }
    td5_ai_traffic_ra_arm_stats(&spawns, &gap, &pd);
    fail = s_fd1_racers <= 0 || s_fd1_finished < s_fd1_racers || n <= 0 || both < n - untouched || both <= 0 ||
           (td5_track_ra_arm_count() > 0 && g_td5.traffic_enabled && spawns <= 0);
    snprintf(un, cap, "finished %d/%d stalls %d; roundabouts %d (%d past the finish) both halves used on %d (main/corridor racers %s); "
             "arms %d; cars out of an arm %d (nearest racer %d spans; nearest player %d)",
             s_fd1_finished, s_fd1_racers, s_fd1_stall_left + s_fd1_stall_other, n, untouched, both, rings,
             td5_track_ra_arm_count(), spawns, spawns ? gap : -1, spawns ? pd : -1);
    return fail;
}
static void st_fd1_tick(int rel)
{
    int s, nr = td5_game_get_racer_count(), total = td5_game_get_total_actor_count();
    if (nr > TD5_MAX_RACER_SLOTS) nr = TD5_MAX_RACER_SLOTS;
    if (total > TD5_MAX_TOTAL_ACTORS) total = TD5_MAX_TOTAL_ACTORS;
    if (s_fd1_left_forks < 0) { s_fd1_left_forks = td5_track_left_fork_count(); td5_track_fork_lane_audit(s_fd1_fla); }
    s_fd1_racers = nr;
    if (nr > 0 && td5_game_get_actor(0)) {   /* fd1-left-assist: where slot 0 starts, how far it gets */
        const TD5_Actor *p0 = td5_game_get_actor(0);
        if (s_fd1_start_cls < 0) { s_fd1_start_cls = td5_track_corridor_side((int)p0->track_span_raw);
                                   s_fd1_p0_acc0 = (int)p0->track_span_accumulated; }
        s_fd1_p0_acc = (int)p0->track_span_accumulated;
    }
    if (rel < 30) return;   /* the grid: cars settle */
    for (s = 0; s < total; s++) {
        TD5_Actor *a = td5_game_get_actor(s);
        const int racer = s < nr;
        int raw, cls;
        if (!a) continue;
        if (!racer && s < g_traffic_slot_base) continue;
        if (racer && !s_fd1_done[s] && td5_game_slot_is_finished(s)) { s_fd1_done[s] = 1; s_fd1_finished++; }
        raw = (int)a->track_span_raw;
        cls = td5_track_corridor_side(raw);
        if (s_fd1_cls[s] >= 0 && cls != s_fd1_cls[s]) {
            if (cls != 0 && s_fd1_cls[s] == 0 && racer)   /* [round F FD item 2] every racer corridor entry, for the commit census */
                TD5_LOG_I(LOG_TAG, "fd1: slot %d entered %s corridor at raw %d rel=%d", s, cls == 1 ? "LEFT" : "right", raw, rel);
            if (cls == 1 && racer) s_fd1_entries++;
            if (cls == 1 && !racer) s_fd1_trf_entries++;
            if (s_fd1_cls[s] != 0 && cls == 0) {     /* left a corridor (onto the wide rejoin / fork span) */
                if (s_fd1_cls[s] == 1) { if (racer) s_fd1_exits++; else s_fd1_trf_exits++; }
                else s_fd1_rexits++;
                s_fd1_after[s] = FD1_REJOIN_TICKS;
                s_fd1_after_cls[s] = s_fd1_cls[s];
            }
        }
        s_fd1_cls[s] = cls;
        if (s_fd1_after[s] > 0 && cls == 0) {
            const int sub = (int)a->track_sub_lane_index;
            const int ln = td5_track_lane_at_world(raw, a->world_pos.x, a->world_pos.z);
            const int c = s_fd1_after_cls[s];
            s_fd1_after[s]--;
            s_fd1_rj_ticks[c]++;
            if (s == 0 && c == 1 && ln >= 0) {
                if (ln < s_fd1_p0_rj_lo) s_fd1_p0_rj_lo = ln;
                if (ln > s_fd1_p0_rj_hi) s_fd1_p0_rj_hi = ln;
            }
            if (ln < 0) s_fd1_out[c]++;
            else if (ln - sub >= 2 || sub - ln >= 2) {
                s_fd1_bad[c]++;
                if (c == 1 && s_fd1_first_slot < 0) {
                    s_fd1_first_slot = s; s_fd1_first_span = raw; s_fd1_first_sub = sub; s_fd1_first_lane = ln;
                    TD5_LOG_I(LOG_TAG, "fd1: slot %d after a LEFT corridor: span %d walker sub %d, chassis in lane %d (rel %d)",
                              s, raw, sub, ln, rel);
                }
            }
        }
#ifndef TD5RE_RELEASE
        {   /* [round F FD] DEV TD5RE_FD1_TRACE="slot,lo,hi": per-tick trace of one car on raw spans lo..hi */
            static int tr_slot = -2, tr_lo = 0, tr_hi = -1;
            if (tr_slot == -2) {
                const char *e = getenv("TD5RE_FD1_TRACE");
                tr_slot = -1;
                if (e && sscanf(e, "%d,%d,%d", &tr_slot, &tr_lo, &tr_hi) != 3) tr_slot = -1;
            }
            if (s == tr_slot && raw >= tr_lo && raw <= tr_hi) {
                int dl = 0, dr = 0, w;
                char wb[160]; size_t o = 0;
                td5_track_rail_dists(raw, a->world_pos.x, a->world_pos.z, &dl, &dr);
                for (w = 0; w < 4 && o < sizeof wb; w++)
                    o += (size_t)snprintf(wb + o, sizeof wb - o, " w%d=%d/%d", w, (int)a->wheel_probes[w].span_index,
                                          (int)a->wheel_probes[w].sub_lane_index);
                TD5_LOG_I(LOG_TAG, "fd1trace: rel=%d slot=%d span=%d sub=%d dl=%d dr=%d v=%d steer=%d yaw=%d%s",
                          rel, s, raw, (int)a->track_sub_lane_index, dl, dr, (int)(a->longitudinal_speed >> 8),
                          (int)a->steering_command, (int)(((a->euler_accum.yaw) >> 8) & 0xFFF), wb);
            }
        }
#endif
        if (!racer || s_fd1_done[s] || rel < 60) continue;
        {   /* the round Z progress rule: under 2 spans gained in FD1_STALL_TICKS ticks; one count per episode */
            const int acc = (int)a->track_span_accumulated;
            if (s_fd1_best[s] == -0x8000) { s_fd1_best[s] = acc; s_fd1_best_rel[s] = rel; continue; }
            if (rel - s_fd1_best_rel[s] < FD1_STALL_TICKS) continue;
            if (acc - s_fd1_best[s] < 2) {
                if (!s_fd1_in_stall[s]) {
                    s_fd1_in_stall[s] = 1;
                    if (cls == 1) s_fd1_stall_left++; else s_fd1_stall_other++;
                    TD5_LOG_I(LOG_TAG, "fd1: slot %d under 2 spans in %d ticks at raw span %d (%s) rel=%d", s,
                              FD1_STALL_TICKS, raw, cls == 1 ? "LEFT corridor" : cls == 2 ? "right corridor" : "main road", rel);
                }
            } else s_fd1_in_stall[s] = 0;
            s_fd1_best[s] = acc; s_fd1_best_rel[s] = rel;
        }
    }
}
static int st_fd1_verdict(char *un, size_t cap)
{
    snprintf(un, cap, "Lforks %d lane jumps L %u/%u R %u/%u; finished %d/%d; stalls L %d other %d; L-corr in %d out %d, "
             "traffic %d/%d; rejoin lane off L %d/%d R %d/%d (slot %d span %d sub %d lane %d)",
             s_fd1_left_forks, s_fd1_fla[1], s_fd1_fla[0], s_fd1_fla[3], s_fd1_fla[2],
             s_fd1_finished, s_fd1_racers, s_fd1_stall_left, s_fd1_stall_other,
             s_fd1_entries, s_fd1_exits, s_fd1_trf_entries, s_fd1_trf_exits,
             s_fd1_bad[1], s_fd1_rj_ticks[1], s_fd1_bad[2], s_fd1_rj_ticks[2],
             s_fd1_first_slot, s_fd1_first_span, s_fd1_first_sub, s_fd1_first_lane);
    return s_fd1_left_forks <= 0 || s_fd1_fla[1] > 0 || s_fd1_exits < 1 || s_fd1_bad[1] > 0 ||
           s_fd1_stall_left > 0 || s_fd1_finished < s_fd1_racers;
}

/* fd1-left-assist: the lane-assisted HUMAN car, spawned on the left corridor, drives out through the rejoin */
static int st_fd1_assist_verdict(char *un, size_t cap)
{
    const int gained = s_fd1_p0_acc - s_fd1_p0_acc0;
    snprintf(un, cap, "lane jumps L %u/%u; L-corr in %d out %d; rejoin lane off L %d/%d; stalls L %d other %d; "
             "%d spans driven; its lanes on the rejoin %d..%d", s_fd1_fla[1], s_fd1_fla[0], s_fd1_entries, s_fd1_exits,
             s_fd1_bad[1], s_fd1_rj_ticks[1], s_fd1_stall_left, s_fd1_stall_other, gained, s_fd1_p0_rj_lo, s_fd1_p0_rj_hi);
    /* stalls past the rejoin are not this row's subject: an auto-throttle car (full throttle) can stall in a later
     * bend (seed 99991 after the long branch: span 863, 23 spans after the rejoin); they stay in the note */
    return s_fd1_fla[1] > 0 || s_fd1_entries < 1 || s_fd1_exits < 1 || s_fd1_bad[1] > 0 ||
           s_fd1_stall_left > 0 || gained < 60;
}

/* [round I ID] The verdict is a RATE (Mariano 2026-12-08): branch stalls over ZA_STALL_PCT % of the corridor entries
 * fail the row. London forward has about 100 entries a race, so the old "one stall fails" was a 1% rule there and a
 * 14% rule on Cape Hatteras (7 entries); with the rate a row of fewer than 34 entries still fails on one stall, and
 * London may have 3 in 100..133 entries. "No car entered a corridor and came back" stays a FAIL. Every row that uses
 * the check takes the rule (za-td6-branch-*, g1-branch-*). */
#define ZA_STALL_PCT 3
static int st_za_verdict(char *un, size_t cap)
{
    const int limit = (s_za_entries * ZA_STALL_PCT) / 100;
    snprintf(un, cap, "branch stalls %d (limit %d = %d%% of entries; first slot %d raw %d), branch entries %d, exits %d, main-road stalls %d",
             s_za_branch_stalls, limit, ZA_STALL_PCT, s_za_first_slot, s_za_first_raw, s_za_entries, s_za_traversals, s_za_main_stalls);
    return s_za_branch_stalls > limit || s_za_traversals < 1;
}

static int st_yh_angle12(int v)   /* 12-bit angle -> signed [-2048, 2047] */
{
    v &= 0xFFF;
    return v >= 0x800 ? v - 0x1000 : v;
}

static void st_yh_tick(int code, int rel)
{
    TD5_Actor *a0 = td5_game_get_actor(0);
    int s, n;
    if (code == 301) {
        int roll, d, span;
        if (!a0) return;
        roll = st_yh_angle12(a0->display_angles.pitch);   /* physical roll (round Y YH item 1) */
        span = (int)(int16_t)a0->track_span_normalized;
        if (s_yh_have && rel != s_yh_last_rel + 1) {
            s_yh1_gaps++;            /* a frame advanced more than one tick: restart the step chain */
            s_yh_have = 0;
        }
        s_yh_last_rel = rel;
        if (s_yh_have) {
            d = st_yh_angle12(roll - s_yh_prev_roll);
            if (span >= YH1_SPAN_LO && span <= YH1_SPAN_HI) {
                int ad = d < 0 ? -d : d, ap = s_yh_prev_d < 0 ? -s_yh_prev_d : s_yh_prev_d;
                s_yh1_ticks++;
                if (ad > s_yh1_maxstep) s_yh1_maxstep = ad;
                if (s_yh_have >= 2 && d * s_yh_prev_d < 0 && ad >= 4 && ap >= 4) s_yh1_flips++;
            }
            s_yh_prev_d = d;
            if (s_yh_have < 2) s_yh_have++;
        } else {
            s_yh_have = 1;
        }
        s_yh_prev_roll = roll;
        return;
    }
    if (code == 302) {
        if (!a0) return;
        if ((int)(int16_t)a0->track_span_normalized > s_yh2_max_span)
            s_yh2_max_span = (int)(int16_t)a0->track_span_normalized;
        s_yh2_timer = (int)(uint16_t)a0->pending_finish_timer;
        if (s_yh2_timeout_rel < 0 && td5_game_get_slot_state(0) == 2) {
            s_yh2_timeout_rel = rel;
            TD5_LOG_I(LOG_TAG, "yh2c: slot 0 finished / timed out at rel=%d span %d", rel,
                      (int)(int16_t)a0->track_span_normalized);
        }
        return;
    }
    /* 303 / 304: every racer slot, from its finish on */
    n = td5_game_get_racer_count();
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    for (s = 0; s < n; s++) {
        TD5_Actor *a = td5_game_get_actor(s);
        int span, spd;
        if (!a) continue;
        span = (int)(int16_t)a->track_span_normalized;
        spd  = a->longitudinal_speed;
        if (spd < 0) spd = -spd;
        if (s_yh_fin_rel[s] < 0) {
            if (td5_game_get_slot_state(s) == 2) {
                s_yh_fin_rel[s] = rel; s_yh_fin_span[s] = span; s_yh_fin_spd[s] = spd;
                TD5_LOG_I(LOG_TAG, "yh%d: slot %d finished at rel=%d span %d speed %d", code == 303 ? 2 : 7,
                          s, rel, span, spd);
            }
            continue;
        }
        if (span > s_yh_after_max[s]) s_yh_after_max[s] = span;
        if (span < s_yh_after_min[s]) s_yh_after_min[s] = span;
        if (rel - s_yh_fin_rel[s] >= YH7_JUDGE_TICKS && s_yh_judge_spd[s] < 0) s_yh_judge_spd[s] = spd;
    }
}

static int st_yh_verdict(int code, char *un, size_t cap)
{
    int fail = 0, s, n, judged = 0, bad = 0;
    size_t l;
    un[0] = 0;
    switch (code) {
    case 301:
        fail = s_yh1_ticks < 20 || s_yh1_flips * 100 >= YH1_MAX_FLIPS_PER_100 * s_yh1_ticks;
        snprintf(un, cap, "spans %d-%d: %d ticks, %d roll reversals (%.1f per 100, max %d), largest roll step %d, "
                 "tick gaps %d", YH1_SPAN_LO, YH1_SPAN_HI, s_yh1_ticks, s_yh1_flips,
                 s_yh1_ticks ? 100.0 * s_yh1_flips / s_yh1_ticks : 0.0, YH1_MAX_FLIPS_PER_100, s_yh1_maxstep,
                 s_yh1_gaps);
        break;
    case 302:
        fail = s_yh2_timeout_rel >= 0 || s_yh2_max_span < 150;
        snprintf(un, cap, "slot 0 timed out at rel %d (-1 = never), furthest span %d (want >= 150), timer now 0x%04X",
                 s_yh2_timeout_rel, s_yh2_max_span, (unsigned)(s_yh2_timer & 0xFFFF));
        break;
    case 303: {
        const int ring = td5_track_get_ring_length();
        n = td5_game_get_racer_count();
        if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
        l = (size_t)snprintf(un, cap, "ring %d:", ring);
        for (s = 0; s < n; s++) {
            int off;
            if (s_yh_fin_rel[s] < 0) continue;
            judged++;
            off = s_yh_after_max[s] >= ring - 4 || s_yh_after_min[s] < s_yh_fin_span[s] - 50;
            if (off) bad++;
            if (l < cap) l += (size_t)snprintf(un + l, cap - l, " s%d fin %d max %d min %d%s", s, s_yh_fin_span[s],
                                                s_yh_after_max[s], s_yh_after_min[s], off ? " OFF" : "");
        }
        fail = judged == 0 || bad > 0;
        if (judged == 0 && l < cap) snprintf(un + l, cap - l, " no car finished");
        break;
    }
    case 304: {
        const int cnt = td5_track_get_ring_length();
        n = td5_game_get_racer_count();
        if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
        l = (size_t)snprintf(un, cap, "ring %d:", cnt);
        for (s = 0; s < n; s++) {
            int off;
            if (s_yh_fin_rel[s] < 0 || s_yh_judge_spd[s] < 0) continue;
            judged++;
            off = s_yh_judge_spd[s] * 10 >= s_yh_fin_spd[s] * 9 || s_yh_after_max[s] >= cnt - 3;
            if (off) bad++;
            if (l < cap) l += (size_t)snprintf(un + l, cap - l, " s%d spd %d->%d max %d%s", s, s_yh_fin_spd[s],
                                                s_yh_judge_spd[s], s_yh_after_max[s], off ? " BAD" : "");
        }
        fail = judged == 0 || bad > 0;
        if (judged == 0 && l < cap) snprintf(un + l, cap - l, " no car finished %d ticks before the end", YH7_JUDGE_TICKS);
        break;
    }
    default: break;
    }
    return fail;
}

static int st_v6_verdict(char *un, size_t cap)
{
    int s, fail = 0, n_sus = 0;
    const unsigned draws = td5_hud_finish_position_draws() - s_v6_draws0;
    size_t len;
    if (!s_v6_faded || draws != 0 || s_v6_place_seen) fail = 1;
    if (!s_v6_bust_ok) fail = 1;
    len = (size_t)snprintf(un, cap, "fade=%d place_draws=%u place=%d bust=%d |", s_v6_faded, draws,
                           s_v6_place_seen, s_v6_bust_ok);
    for (s = 0; s < TD5_LEGACY_RACE_SLOTS; s++) {
        const int oc = td5_game_cop_chase_outcome(s);
        int want, drawn;
        if (oc == TD5_CHASE_COP) {
            if (td5_game_get_wanted_kills(s) < 1) fail = 1;
            if (len < cap) len += (size_t)snprintf(un + len, cap - len, " cop%d arrests=%d pts=%d", s,
                                                   td5_game_get_wanted_kills(s), td5_game_get_wanted_score(s));
            continue;
        }
        if (oc != TD5_CHASE_BUSTED && oc != TD5_CHASE_ESCAPED) continue;
        n_sus++;
        want  = td5_game_get_arrest_time(s) > 0 ? TD5_CHASE_BUSTED : TD5_CHASE_ESCAPED;
        drawn = frontend_vc_drawn_outcome(s);
        if (oc != want || drawn != oc) fail = 1;
        if (s == 1 && oc != TD5_CHASE_BUSTED) fail = 1;
        if (s == 2 && (oc != TD5_CHASE_ESCAPED || td5_game_get_wanted_rams(2) < 2)) fail = 1;
        if (len < cap) len += (size_t)snprintf(un + len, cap - len, " s%d %s rams=%d drawn=%s", s,
                                               td5_game_cop_chase_outcome_name(oc), td5_game_get_wanted_rams(s),
                                               td5_game_cop_chase_outcome_name(drawn));
    }
    if (n_sus != 2) fail = 1;
    return fail;
}
static int s_ue_shadow_cls = -99, s_ue_sky_cls;   /* [round UE] ue-shadow-sun capture */
static float s_ue_shadow[3], s_ue_sky[3];

/* [round UG] ug-shadow-visible: per-frame capture machine + verdict */
static int   s_ug_frame, s_ug_done, s_ug_sun_saved;
static int   s_ug_seq;   /* [round UG2] n-th ug capture this session (dump file names) */
static int   s_ug_w, s_ug_h;
static unsigned char *s_ug_on, *s_ug_off;   /* luminance, w*h */
static char  s_ug_note[200];
static int   s_ug_fail = -1;                 /* -1 = never judged */
static void  st_ug_frame(void);

/* [round VB] v4-tunnel-no-shadow: capture machine + verdict */
static int   s_vb_frame, s_vb_done, s_vb_sun_saved;
static int   s_vb_fail = -1;                 /* -1 = never judged */
static char  s_vb_note[200];
static void  st_vb_frame(void);

static int  s_u7_res = -99;      /* [round UC] u7-sun-in-sky: td5_render_sky_sun_check result, -99 = not sampled */
static char s_u7_note[96];
#define ST_SMOKE_RACES 16  /* [round I IA item 9] + ia9-smoke-split + ia9-smoke-autotrack. Was 14: r1..r5 + roam + roam-sprint-smoke + roam-sprint-ai-smoke + roam-circuit-smoke + roam-sprint-mp2 + roam-circuit-mp2 + roam-traffic-smoke + roam-cops-smoke + police-smoke */

typedef struct {
    const char *name;
    int screen;
    int inject_results;   /* 1 = fabricate finished-race data first (23..27) */
    int allow_redirect;   /* 1 = bouncing to another screen is expected
                           * (screens whose case-0 requires context the
                           * injection can't fabricate, e.g. a live cup) */
} ScreenStep;

static const ScreenStep k_screens_full[] = {
    { "scr-main-menu",       TD5_SCREEN_MAIN_MENU,          0, 0 },
    /* scr-language / scr-legal removed 2026-07-03 — screens retired (table
     * slots NULL, set_screen redirects to MAIN_MENU). */
    { "scr-race-type",       TD5_SCREEN_RACE_TYPE_MENU,     0, 0 },
    /* [SELECT CUP PROMOTION 2026-07-27] cup-tier chooser, its own screen now
     * (shares Screen_RaceTypeCategory, enters the cup sub-menu directly). */
    { "scr-select-cup",      TD5_SCREEN_SELECT_CUP,         0, 0 },
    { "scr-quick-race",      TD5_SCREEN_QUICK_RACE,         0, 0 },
    { "scr-options-hub",     TD5_SCREEN_OPTIONS_HUB,        0, 0 },
    /* [CONSOLIDATION 2026-07-21] scr-game-options retired (screen removed);
     * RACE OPTIONS (44) is the single game-behaviour surface. It builds its row
     * set from the live mode ctx, so it tolerates context-free entry. */
    { "scr-race-options",    TD5_SCREEN_RACE_OPTIONS,       0, 0 },
    { "scr-control-options", TD5_SCREEN_CONTROL_OPTIONS,    0, 0 },
    { "scr-sound-options",   TD5_SCREEN_SOUND_OPTIONS,      0, 0 },
    { "scr-display-options", TD5_SCREEN_DISPLAY_OPTIONS,    0, 0 },
    { "scr-performance",     TD5_SCREEN_PERFORMANCE_OPTIONS, 0, 0 },  /* [LOW-END PERF] */
    { "scr-lighting-options", TD5_SCREEN_LIGHTING_OPTIONS,   0, 0 },  /* [round UA] under PERFORMANCE */
    { "scr-performance-cust", TD5_SCREEN_PERFORMANCE_CUSTOM, 0, 0 },  /* [PERF PRESETS] */
    { "scr-two-player-opts", TD5_SCREEN_TWO_PLAYER_OPTIONS, 0, 0 },
    { "scr-ctrl-binding",    TD5_SCREEN_CONTROLLER_BINDING, 0, 0 },
    { "scr-car-select",      TD5_SCREEN_CAR_SELECTION,      0, 0 },
    { "scr-track-select",    TD5_SCREEN_TRACK_SELECTION,    0, 0 },
    { "scr-extras-gallery",  TD5_SCREEN_EXTRAS_GALLERY,     0, 0 },
    { "scr-high-score",      TD5_SCREEN_HIGH_SCORE,         1, 0 },
    { "scr-race-results",    TD5_SCREEN_RACE_RESULTS,       1, 0 },
    { "scr-name-entry",      TD5_SCREEN_NAME_ENTRY,         1, 0 },
    { "scr-cup-failed",      TD5_SCREEN_CUP_FAILED,         1, 1 },
    { "scr-cup-won",         TD5_SCREEN_CUP_WON,            1, 1 },
    { "scr-mp-lobby",        TD5_SCREEN_MP_LOBBY,           0, 0 },
    /* [CHAOS CO-OP 2026-09-30] The seat/role board. This phase jumps screens
     * directly (td5_frontend_set_screen), so there is no lobby behind it and
     * s_mp_flow is 0 — chaos_screen_init then seeds its dev FAKE ROSTER of 4 and
     * the board renders a legal 2x2 layout. That WARN line is expected and does
     * not fail the row (only ERR lines do). allow_redirect stays 0: the board
     * must NOT bounce, whatever the roster is. What this row covers is the
     * screen's init/render/nav-reachability, not seat claiming — claiming needs
     * real per-device input and is a manual check. */
    { "scr-chaos-teams",     TD5_SCREEN_CHAOS_TEAMS,        0, 0 },
    { "scr-changelog",       TD5_SCREEN_CHANGELOG,          0, 0 },
    { "scr-pending-test",    TD5_SCREEN_PENDING_TEST,       0, 0 },
    { "scr-ui-guide",        TD5_SCREEN_UI_GUIDE,           0, 0 },
    { "scr-mp-guide",        TD5_SCREEN_MP_GUIDE,           0, 0 },
    /* [round I IA item 9] screens the walk never visited */
    { "scr-mods",            TD5_SCREEN_MODS,               0, 0 },
    { "scr-roam-setup",      TD5_SCREEN_ROAM_SETUP,         0, 0 },
    { "scr-geo-generator",   TD5_SCREEN_GEO_GENERATOR,      0, 0 },
    { "scr-autotrack-opts",  TD5_SCREEN_AUTOTRACK_OPTIONS,  0, 0 },
    { "scr-language-opts",   TD5_SCREEN_LANGUAGE_OPTIONS,   0, 0 },
    { "scr-cup-track-select", TD5_SCREEN_CUP_TRACK_SELECT,  0, 0 },
};
#define ST_SCREEN_COUNT_FULL ((int)(sizeof(k_screens_full) / sizeof(k_screens_full[0])))
#define ST_SMOKE_SCREENS 3   /* main menu, language, legal — plus races cover results */

/* [round I IA item 1] The report holds every row a run can make, sized from the tables at compile time. It was a fixed
 * 256 (96 before round Y YK) with ~254 used by the full suite: st_new_row returned NULL past it and st_finish_row(NULL)
 * returned without latching the exit code, so a FAILING row past the cap passed the suite in silence.
 *   ST_REPORT_ROWS: the report-phase rows ('D', st_write_report's verdicts + the degradation series rows + the
 *   suite-no-rows / suite-global-timeout rows). ST_ISO_ROWS: the auto-isolation queue (ST_MAX_ISO, defined later).
 *   +1: the overflow row itself (the last slot is kept for it). Headroom 16.
 * A row past the cap still makes the suite FAIL: the overflow row says how many rows went unreported. */
#define ST_REPORT_ROWS  48
#define ST_ISO_ROWS     32
#define ST_MAX_ROWS     (ST_SCREEN_COUNT_FULL + ST_RACE_COUNT + ST_ISO_ROWS + ST_REPORT_ROWS + 16 + 1)
_Static_assert(ST_MAX_ROWS >= ST_SCREEN_COUNT_FULL + ST_RACE_COUNT + ST_ISO_ROWS + ST_REPORT_ROWS + 1,
               "selftest report too small for the row tables");
static StepRow  s_rows[ST_MAX_ROWS];
static int      s_row_count;
static int      s_row_cap = ST_MAX_ROWS - 1;   /* usable rows; the last slot is the overflow row's */
static int      s_row_overflow;                /* rows that did not fit (each one FAILS the suite) */
static StepRow  s_row_sink;                    /* what st_new_row hands out past the cap */

/* ------------------------------------------------------------------------
 * Director state
 * ---------------------------------------------------------------------- */

typedef enum {
    PH_OFF = 0,
    PH_WAIT_FIRST_MENU,
    PH_SCREENS,
    PH_RACES,
    PH_REPORT,
    PH_DONE
} Phase;

typedef enum {              /* sub-state within one step */
    SS_ENTER = 0,           /* apply the step's setup on the next eligible frame */
    SS_SCREEN_SETTLE,       /* wait for the jumped-to screen to settle */
    SS_SCREEN_DWELL,        /* fixed dwell so the nav selftest fires + renders */
    SS_RACE_WAIT_START,     /* auto_race armed; wait for GAMESTATE_RACE */
    SS_RACE_RUNNING,        /* sample frames until the tick budget is spent */
    SS_RACE_WAIT_MENU,      /* fade-out in flight; wait for GAMESTATE_MENU */
    SS_RACE_POST_MENU,      /* teardown settle frames, then record the row */
    SS_VE_FLOW,             /* [round VE] v12 rows: results screen -> menu -> RACE AGAIN -> GO -> exit */
    SS_IA_FLOW              /* [round I IA item 9] ia9-replay-stock / ia9-cup-era: results -> menu -> replay / next race */
} SubState;

static int       s_active;
static int       s_exit_code;
static Phase     s_phase;
static SubState  s_sub;
static int       s_step;             /* index within the current phase's table */
static int       s_n_screens, s_n_races;

static uint32_t  s_suite_start_ms, s_suite_deadline_ms;
static uint32_t  s_step_start_ms, s_step_deadline_ms;
static uint32_t  s_race_launch_ms, s_race_start_ms;
static int       s_race_start_tick, s_last_sim_tick;
static int       s_settle_frames, s_dwell_frames;
static unsigned  s_base_warns, s_base_errs;   /* log counters at step start */

/* frame-time histogram (ms, clamped to 255) for the RUNNING window */
static unsigned  s_histo[256];
static unsigned  s_histo_n, s_histo_max;
static unsigned long long s_histo_sum;
static uint32_t  s_last_frame_ms;

/* base (boot-time) copies of every INI field a scenario may touch */
static struct {
    int car, game_type, traffic, cops, laps;
    int opponents, players, spectate, player_is_ai, auto_throttle;
    float fast_forward;
} s_base;

/* env-tunable knobs (read once at boot) */
#define ST_INV_JUMP_FAIL  1750   /* [round I IA item 6] display units per sim tick: 2x p99 861 (max 1225, g2-edinburgh-finish-rev) */
#define ST_INV_SPEED_FAIL 1750   /* display units, longitudinal_speed >> 8: 2x p99 826 (max 865) */
#define ST_INV_AIR_FAIL   90     /* frames of one launch: 2x p99 44 (max 74) */
static int   s_base_paint_active;   /* [round I IA item 5] the boot PaintActive, put back after every row */
static float s_ff;                 /* race fast-forward multiplier */
static int   s_ws_mb_per_rep;      /* allowed WS growth per repeat, MB */
static int   s_frame_drift_pct;    /* allowed avg-frame-ms drift, % */
static int   s_gdi_growth;         /* allowed net GDI-object growth over a series */
static int   s_handle_growth;      /* allowed net handle growth over a series */
static int   s_allow_errors;       /* 1 = ERR log lines don't fail a step */
static int   s_race_ticks;         /* sim ticks per scripted race (COUNTDOWN/base fallback) */
static int   s_race_budget;        /* [NEW SUITE] tick budget for the CURRENT scenario (by depth) */
static int   s_start_delay_ms;     /* [NEW SUITE] dwell on the first menu before phases (recording) */
static uint32_t s_first_menu_ms;   /* when the main menu first went live */
static int   s_first_menu_seen;
static int   s_race_warmup_ms;     /* ms at FF=1 at each race start (GPU TDR guard) */
static float s_scenario_ff;        /* [NEW SUITE] fast-forward for the CURRENT scenario
                                    * (per-row .ff override, else the suite s_ff) */

/* ------------------------------------------------------------------------
 * Helpers
 * ---------------------------------------------------------------------- */

/* [round I IA] "a ; b" into dst, cut to fit (no snprintf truncation warnings: the lint counts them) */
static void st_note_join(char *dst, size_t dn, const char *a, const char *b)
{
    char tmp[256];
    size_t i = 0;
    const char *sep = " ; ";
    if (dn == 0) return;
    while (a && *a && i + 1 < sizeof tmp) tmp[i++] = *a++;
    if (b && b[0]) {
        while (*sep && i + 1 < sizeof tmp) tmp[i++] = *sep++;
        while (*b && i + 1 < sizeof tmp) tmp[i++] = *b++;
    }
    tmp[i] = 0;
    if (i >= dn) i = dn - 1;
    memcpy(dst, tmp, i);
    dst[i] = 0;
}

/* [round I IA item 2] what the race RUNS, read at its first sim tick (the values the RACE OPTIONS USED line prints,
 * td5_game.c), against what the row asks for. A row that omitted .mp_mode used to be an MP RACE launch (0 is a mode):
 * 68 single-player rows ran the AutoRace MP override. Every row now states .mp_mode (-1 = single player); a 0 with no
 * MP panes is a table error at boot, and this check fails a row whose race type / MP mode / human count is not the
 * row's. */
static struct { int cap, gt, mp, humans, spect, net, drag, tt, roam_cc; } s_mode;
static int st_row_mp(const RaceScenario *sc)
{
    /* the safety net behind the boot table check: 0 with no MP panes = not set */
    if (sc->mp_mode == 0 && sc->mp_ai_players <= 0 && sc->players < 2) return -1;
    return sc->mp_mode;
}
static void st_mode_capture(void)
{
    if (s_mode.cap) return;
    s_mode.cap    = 1;
    s_mode.gt     = (int)g_td5.game_type;
    s_mode.mp     = (int)g_td5.mp_mode_config.mode;
    s_mode.humans = g_td5.num_human_players;
    s_mode.spect  = g_td5.num_spectate_screens;
    s_mode.net    = g_td5.network_active;
    s_mode.drag   = g_td5.drag_race_enabled;
    s_mode.tt     = g_td5.solo_mode_synth;

}
/* 0 = the race is the row's, 1 = not (note says what differs) */
static int st_roam_is_census(int row);   /* defined with the roam helpers */
static int st_mode_verdict(const RaceScenario *sc, char *out, size_t osz)
{
    const int mp = st_row_mp(sc);
    int want_gt = sc->game_type >= 0 ? sc->game_type : s_base.game_type;
    int want_mp = mp < 0 ? TD5_MP_MODE_RACE : mp;
    int want_h  = 1, bad = 0;
    if (sc->chaos_seats > 0) {   /* CHAOS CO-OP: N seats fold onto 2 cars, the race runs as its own MP mode */
        want_mp = TD5_MP_MODE_CHAOS_COOP;
        want_h = 2;
    } else if (mp >= 0 && sc->mp_ai_players > 0) {
        want_h = 1 + sc->mp_ai_players;
        if (want_h > TD5_MAX_HUMAN_PLAYERS) want_h = TD5_MAX_HUMAN_PLAYERS;
        if (want_h > TD5_MAX_VIEWPORTS) want_h = TD5_MAX_VIEWPORTS;
        if (mp == TD5_MP_MODE_DRAG_RACE && want_h > 8) want_h = 8;
    } else if (sc->players >= 2) {
        want_h = sc->players;
    }
    if (!s_mode.cap && sc->roam > 0 && st_roam_is_census(sc->roam)) {   /* a census row runs no race tick */
        snprintf(out, osz, "mode: census row, no race");
        return 0;
    }
    if (!s_mode.cap) { snprintf(out, osz, "mode: never sampled"); return 1; }
    /* a free-roam race runs its own modes: a roam cop chase is td5_roam_race_cop_chase(), mp_mode_config stays RACE */
    if (sc->roam > 0 && mp >= 0) want_mp = (mp == TD5_MP_MODE_COP_CHASE && s_mode.roam_cc) ? s_mode.mp : want_mp;
    /* a time trial (7) races as a single race with the solo mode synthesized (RACE OPTIONS USED gt=0 tt_synth=1) */
    if (want_gt == TD5_GAMETYPE_TIME_TRIAL ? !(s_mode.gt == want_gt || (s_mode.gt == 0 && s_mode.tt))
                                           : (s_mode.gt != want_gt || s_mode.tt)) bad |= 1;
    if (s_mode.mp != want_mp) bad |= 2;
    if (s_mode.humans != want_h) bad |= 4;
    if (s_mode.net) bad |= 8;
    snprintf(out, osz, "mode%s: gt %d%s/%d mp %d/%d humans %d/%d", bad ? " WRONG" : "", s_mode.gt, s_mode.tt ? "tt" : "",
             want_gt, s_mode.mp, want_mp, s_mode.humans, want_h);
    TD5_LOG_I(LOG_TAG, "mode-check %s: %s (got/want; spect %d net %d drag %d bad 0x%x)", sc->name, out, s_mode.spect,
              s_mode.net, s_mode.drag, bad);
    return bad != 0;
}

/* [round I IA item 5] READ-BACK: the rows below applied an option and only proved "no crash". Each one now reads the
 * option back from the race's own state. One table: a row-name prefix, what is read, the check. DEV control
 * TD5RE_SELFTEST_SKIP_APPLY=<what> (span, paint, td6, lane, mp, ff, gt) leaves that option unapplied: the row must FAIL. */
static struct {
    int cap, span0, variant0, lane_en, lane_active, vp, split;
    int tick0; uint32_t ms0; int tick1; uint32_t ms1;   /* the race past its FF=1 warmup: ticks / wall ms */
} s_rb;
/* [round I IA item 7] ray tracing as the selftest sees it. DEV TD5RE_SELFTEST_FAKE_NO_RT=1: as on a GPU without it */
static int st_rt_avail(void)
{
    return td5_rt_available() && !td5_env_int("TD5RE_SELFTEST_FAKE_NO_RT", 0, 0, 1);
}
static int s_rt_row_ticks, s_rt_row_active;   /* an .rt row: race ticks, ticks with RT active */
static int st_skip_apply(const char *what)
{
    const char *e = getenv("TD5RE_SELFTEST_SKIP_APPLY");
    return e && e[0] && strstr(e, what) != NULL;
}
static int st_rb_span(const RaceScenario *sc, char *o, size_t n)
{
    /* the offset moves the whole grid down the track: slot 0 starts at (its no-offset grid span) + offset. The grid
     * span without an offset is 111 on Moscow and 67 on Rome (measured, round I): under 200 on every track */
    const int d = s_rb.span0 - sc->span_offset;
    snprintf(o, n, "start span %d for offset %d (grid +%d)", s_rb.span0, sc->span_offset, d);
    return !(d >= 0 && d <= 200);
}
static int st_rb_speed(const RaceScenario *sc, char *o, size_t n)
{
    const double secs = (double)(s_rb.ms1 - s_rb.ms0) / 1000.0;
    const double rate = secs > 0.5 ? (double)(s_rb.tick1 - s_rb.tick0) / secs / 30.0 : 0.0;
    snprintf(o, n, "sim ran %.2fx real time for FF %d (%d ticks in %.1f s)", rate, sc->ff, s_rb.tick1 - s_rb.tick0, secs);
    return !(rate >= 0.7 * sc->ff && rate <= 1.3 * sc->ff);
}
static int st_rb_paint(const RaceScenario *sc, char *o, size_t n)
{
    snprintf(o, n, "slot 0 paint scheme %d, want %d", s_rb.variant0, sc->paint);
    return s_rb.variant0 != sc->paint;
}
static int st_rb_td6(const RaceScenario *sc, char *o, size_t n)
{
    const int got = td5_asset_dev_slot_paint_rgb(0);
    snprintf(o, n, "slot 0 body 0x%06X, want 0x%06X", got < 0 ? 0 : got, sc->td6_color);
    return got != sc->td6_color;
}
static int st_rb_lane(const RaceScenario *sc, char *o, size_t n)
{
    (void)sc;
    snprintf(o, n, "lane assist on %d, steered %d ticks", s_rb.lane_en, s_rb.lane_active);
    return !(s_rb.lane_en && s_rb.lane_active > 0);
}
static int st_rb_panes(const RaceScenario *sc, char *o, size_t n)
{
    /* mode + human count: st_mode_verdict; here the panes those humans got */
    const int want = s_mode.humans + s_mode.spect;
    (void)sc;
    snprintf(o, n, "%d viewports split %d for %d humans + %d spectators", s_rb.vp, s_rb.split, s_mode.humans, s_mode.spect);
    return s_rb.vp != want || (want >= 2 && s_rb.split == 0);
}
static const struct { const char *prefix; int (*check)(const RaceScenario *, char *, size_t); } k_readback[] = {
    { "ovr-span-offset-", st_rb_span  },
    { "ovr-speed-",       st_rb_speed },
    { "race-r5-paint",    st_rb_paint },
    { "race-r3-td6",      st_rb_td6   },
    { "race-r7-lane",     st_rb_lane  },
    { "mp-",              st_rb_panes },
};
/* 0 = every read-back of the row holds (or none applies), 1 = one failed; out = the last read-back's note */
static int st_readback_verdict(const RaceScenario *sc, char *out, size_t osz)
{
    size_t i;
    int bad = 0;
    out[0] = 0;
    for (i = 0; i < sizeof k_readback / sizeof k_readback[0]; i++) {
        char nb[96];
        if (strncmp(sc->name, k_readback[i].prefix, strlen(k_readback[i].prefix)) != 0) continue;
        if (!s_rb.cap) { snprintf(out, osz, "read-back: never sampled"); return 1; }
        if (k_readback[i].check(sc, nb, sizeof nb)) bad = 1;
        snprintf(out, osz, "read-back%s: %s", bad ? " WRONG" : "", nb);
        TD5_LOG_I(LOG_TAG, "read-back %s: %s", sc->name, out);
    }
    return bad;
}

/* ------------------------------------------------------------------------
 * [round I IA item 8] LOG PROBES: rows that said "check race.log" (yd-rev-*, ya2-finish-*, ze2-drag-finish) judge
 * the lines themselves. The platform logger hands every line to st_probe_tap (td5_plat_log_set_tap) while a row
 * with probes runs; each probe keeps up to ST_PROBE_LINES matching lines.
 * ---------------------------------------------------------------------- */
#define ST_PROBE_MAX   4
#define ST_PROBE_LINES 24
static CRITICAL_SECTION s_probe_cs;
static int  s_probe_cs_init;
static int  s_probe_n;
static struct { char pat[96]; int hits; char line[ST_PROBE_LINES][200]; } s_probe[ST_PROBE_MAX];
static void st_probe_tap(const char *line)
{
    int i;
    EnterCriticalSection(&s_probe_cs);
    for (i = 0; i < s_probe_n; i++) {
        if (!strstr(line, s_probe[i].pat)) continue;
        if (s_probe[i].hits < ST_PROBE_LINES) snprintf(s_probe[i].line[s_probe[i].hits], sizeof s_probe[i].line[0], "%s", line);
        s_probe[i].hits++;
    }
    LeaveCriticalSection(&s_probe_cs);
}
static void st_probe_arm(const char *const *pats, int n)
{
    int i;
    if (!s_probe_cs_init) { InitializeCriticalSection(&s_probe_cs); s_probe_cs_init = 1; }
    EnterCriticalSection(&s_probe_cs);
    memset(s_probe, 0, sizeof s_probe);
    for (i = 0; i < n && i < ST_PROBE_MAX; i++) snprintf(s_probe[i].pat, sizeof s_probe[i].pat, "%s", pats[i]);
    s_probe_n = n < ST_PROBE_MAX ? n : ST_PROBE_MAX;
    LeaveCriticalSection(&s_probe_cs);
    td5_plat_log_set_tap(st_probe_tap);
}
static void st_probe_disarm(void)
{
    td5_plat_log_set_tap(NULL);
    if (s_probe_cs_init) { EnterCriticalSection(&s_probe_cs); s_probe_n = 0; LeaveCriticalSection(&s_probe_cs); }
}

/* The hand rows, by name. Each arms its probes before the race and judges after it (0 = PASS, 1 = FAIL). */
#define ST_HR_YD_P2P_LINE  "Reverse checkpoint record: track=2 fwd_record=13 -> rev_record=18"
#define ST_HR_YD_CIRC_LINE "Reverse circuit checkpoints: track=16 fwd_record=24 mirrored 1 of 5"
#define ST_ZE1_MAX_STALLS  4    /* [round I IA item 8] measured with the faithful order (see the report) */
static int st_hand_row(const RaceScenario *sc)
{
    if (!strncmp(sc->name, "yd-rev-p2p", 10)) return 1;
    if (!strncmp(sc->name, "yd-rev-circuit", 14)) return 2;
    if (!strncmp(sc->name, "ya2-finish-", 11)) return 3;
    if (!strncmp(sc->name, "ze1-order-", 10)) return 4;
    if (!strcmp(sc->name, "ze2-drag-finish")) return 5;
    return 0;
}
static void st_hand_arm(const RaceScenario *sc)
{
    static const char *const p1[] = { ST_HR_YD_P2P_LINE }, *const p2[] = { ST_HR_YD_CIRC_LINE },
                             *const p3[] = { "finish_subtick: slot=" },
                             *const p5[] = { "finish_time_1000: slot=", "results_time_1000: slot=" };
    switch (st_hand_row(sc)) {
    case 1: st_probe_arm(p1, 1); break;
    case 2: st_probe_arm(p2, 1); break;
    case 3: st_probe_arm(p3, 1); break;
    case 4: td5_ai_line_stats_force(1); break;   /* per-slot stall counts (the progress watch's rule) */
    case 5: st_probe_arm(p5, 2); frontend_dev_results_time_log_reset(); break;   /* the draw log dedupes per value */
    default: break;
    }
}
static int st_hand_verdict(const RaceScenario *sc, char *o, size_t n)
{
    const int k = st_hand_row(sc);
    int i, bad = 0;
    if (k == 1 || k == 2) {
        snprintf(o, n, "%s line %s (%d)", k == 1 ? "reverse record" : "reverse mirror", s_probe[0].hits ? "seen" : "MISSING",
                 s_probe[0].hits);
        return s_probe[0].hits < 1;
    }
    if (k == 3) {   /* every finished racer has one finish_subtick line, its sub-tick = sub*1500/denom (int16) */
        int fin = 0, lines = 0, nonzero = 0, wrong = 0, proj = 0, seen[TD5_MAX_RACER_SLOTS] = {0};
        for (i = 0; i < s_probe[0].hits && i < ST_PROBE_LINES; i++) {
            int sl, sub, den, st;
            const char *q = strstr(s_probe[0].line[i], "finish_subtick: slot=");
            if (!q || sscanf(q, "finish_subtick: slot=%d sub_progress=%d denom=%d subtick=%d", &sl, &sub, &den, &st) != 4) { wrong++; continue; }
            lines++;
            if (strstr(s_probe[0].line[i], "projection")) proj++;
            if (sl >= 0 && sl < TD5_MAX_RACER_SLOTS) seen[sl]++;
            if (sub > 0) nonzero++;
            if (den < 1 || sub < 0 || sub > 255 || st != (int)(int16_t)((int32_t)((uint32_t)sub * 0x5DCu) / den)) wrong++;
        }
        /* a car that crossed the line logs one line; the race ends when slot 0 crosses, the rest are placed by the
         * race end without one (measured: circuit 1 line for 6 finished). So: slot 0 exactly one, nobody two */
        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            if (td5_game_get_slot_state(i) == 3) continue;
            if (td5_game_slot_is_finished(i)) fin++;
            if (seen[i] > 1) wrong++;
        }
        if (seen[0] != 1) wrong++;
        bad = (fin == 0 || lines == 0 || wrong > 0 || proj > 0 || nonzero == 0);
        snprintf(o, n, "finish sub-ticks: %d finished, %d lines, %d wrong, %d projected, %d with sub>0", fin, lines, wrong, proj,
                 nonzero);
        return bad;
    }
    if (k == 4) {   /* the faithful per-car order ran, slot 0 finished, the field did not stall past the measured count */
        int stalls = 0, fin0 = 0, ft = 0, st, sp;
        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            int f;
            st = sp = 0;
            if (td5_game_get_slot_state(i) == 3) continue;
            f = td5_ai_line_stats_get(i, &ft, &st, &sp);
            if (i == 0) fin0 = f;
            stalls += st;
        }
        snprintf(o, n, "order faithful %d, slot0 finished %d, stalls %d (max %d)", td5_game_actor_order_faithful(), fin0, stalls,
                 ST_ZE1_MAX_STALLS);
        return !(td5_game_actor_order_faithful() && fin0 && stalls <= ST_ZE1_MAX_STALLS);
    }
    if (k == 5) {   /* the drag value = ticks*1000 - trunc(sub*1000/256) and the results draw it as mm:ss.mmm */
        int checked = 0;
        for (i = 0; i < s_probe[0].hits && i < ST_PROBE_LINES; i++) {
            int sl, tk, sb, val, j, shown = 0;
            long long x, exp;
            unsigned v, mn, r, sc2, r2;
            char want[24];
            const char *q = strstr(s_probe[0].line[i], "finish_time_1000: slot=");
            if (!q || sscanf(q, "finish_time_1000: slot=%d ticks=%d subtick=%d value=%d", &sl, &tk, &sb, &val) != 4) { bad = 1; continue; }
            x = (long long)sb * 1000;
            exp = (long long)tk * 1000 - (x / 256);          /* C truncation toward zero */
            v = (unsigned)exp;
            mn = v / 1800000u; r = v % 1800000u; sc2 = r / 30000u; r2 = r % 30000u;
            snprintf(want, sizeof want, "%02u:%02u.%03u", mn, sc2, r2 / 30u);
            if ((long long)val != exp) { bad = 1; TD5_LOG_W(LOG_TAG, "ze2: slot %d value %d, recomputed %lld", sl, val, exp); }
            if (td5_game_get_finish_time_1000(sl) != val) {
                bad = 1;
                TD5_LOG_W(LOG_TAG, "ze2: slot %d value %d, getter %d", sl, val, (int)td5_game_get_finish_time_1000(sl));
            }
            for (j = 0; j < s_probe[1].hits && j < ST_PROBE_LINES; j++) {
                int s2; unsigned v2; char txt[32];
                const char *q2 = strstr(s_probe[1].line[j], "results_time_1000: slot=");
                if (q2 && sscanf(q2, "results_time_1000: slot=%d value=%u text=%31s", &s2, &v2, txt) == 3 && s2 == sl) {
                    shown = 1;
                    if (v2 != v || strcmp(txt, want) != 0) {
                        bad = 1;
                        TD5_LOG_W(LOG_TAG, "ze2: slot %d results %u '%s', want %u '%s'", sl, v2, txt, v, want);
                    }
                }
            }
            if (!shown) { bad = 1; TD5_LOG_W(LOG_TAG, "ze2: slot %d never drawn on the results", sl); }
            checked++;
        }
        if (checked < 2) bad = 1;   /* both cars of the 2-car drag */
        snprintf(o, n, "drag finish times: %d cars checked against ticks/sub-tick + the results text (%s)", checked,
                 bad ? "MISMATCH" : "match");
        return bad;
    }
    o[0] = 0;
    return 0;
}

/* ------------------------------------------------------------------------
 * [round I IA item 9] COVERAGE FLOWS, by row name:
 *   ia9-replay-stock   a stock-track race to its finish, then VIEW REPLAY from the results menu: the replay must start,
 *                      run as many sim ticks as the race (90%+) and land back on the results
 *   ia9-cup-era        the ERA cup (game type 2, 5 races) driven to the end, every race force-finished at checkpoint 1:
 *                      after race 1 SAVE RACE STATUS writes td5re_cup.ini, which is read back (GameType 2, RaceIndex 0 =
 *                      the race just run, NEXT CUP RACE advances it) and
 *                      reloaded + rewritten to the same bytes; then NEXT CUP RACE until OK leads to CUP WON / CUP FAILED.
 *                      The player's own td5re_cup.ini is kept aside and put back.
 *   ia9-pause-resume / -restart / -quit   ESC opens the pause menu mid-race (scripted keys, td5_inputscript), then
 *                      CONTINUE / RESTART RACE / QUIT TO MENU. DEV control TD5RE_SELFTEST_PAUSE_NOKEYS=1: no keys.
 * ---------------------------------------------------------------------- */
static void st_inv_reset(void);   /* the invariant checker, defined below */
enum { IA_NONE = 0, IA_REPLAY, IA_CUP, IA_P_RESUME, IA_P_RESTART, IA_P_QUIT };
static int st_ia_kind(const RaceScenario *sc)
{
    if (!strcmp(sc->name, "ia9-replay-stock")) return IA_REPLAY;
    if (!strcmp(sc->name, "ia9-cup-era")) return IA_CUP;
    if (!strcmp(sc->name, "ia9-pause-resume")) return IA_P_RESUME;
    if (!strcmp(sc->name, "ia9-pause-restart")) return IA_P_RESTART;
    if (!strcmp(sc->name, "ia9-pause-quit")) return IA_P_QUIT;
    return IA_NONE;
}
static struct {
    int kind, phase, settle, key_rel, done, fail;
    uint32_t phase_ms;
    int race_ticks, rep_seen, rep_t0, rep_ticks, rep_back;
    int races, saved, save_gt, save_ri, save_round, cup_end;
    int trk[16];   /* [round I IB2 item 2] the track each cup race ran on (g_td5.track_index at its results) */
    int pz_open, pz_closed, pz_close_tick, pz_restart, pz_quit_tick, pz_last_tick;
    char why[120];
    char cup_path[600], cup_bak[620];
    int cup_had;
} s_ia;
static void st_ia_press(int btn)
{
    td5_frontend_harness_select(btn);
    td5_plat_input_inject_key(0x1C, 1);
    s_ia.key_rel = 3;
}
static void st_ia_fail(const char *why)
{
    if (!s_ia.fail) st_note_join(s_ia.why, sizeof s_ia.why, why, NULL);
    s_ia.fail = 1;
    s_ia.done = 1;
}
static int st_ia_file_same(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = 0, ca, cb;
    if (fa && fb) {
        same = 1;
        do { ca = fgetc(fa); cb = fgetc(fb); if (ca != cb) { same = 0; break; } } while (ca != EOF);
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}
static int st_ia_ini_uint(const char *path, const char *key)
{
    FILE *f = fopen(path, "rb");
    char ln[256];
    int v = -1;
    const size_t kl = strlen(key);
    if (!f) return -1;
    while (fgets(ln, sizeof ln, f))
        if (!strncmp(ln, key, kl) && (ln[kl] == ' ' || ln[kl] == '=')) { const char *e = strchr(ln, '='); if (e) v = atoi(e + 1); break; }
    fclose(f);
    return v;
}
static void st_ia_arm(const RaceScenario *sc)
{
    memset(&s_ia, 0, sizeof s_ia);
    s_ia.kind = st_ia_kind(sc);
    if (s_ia.kind == IA_CUP) {   /* the player's cup save is put aside for the row */
        char exe[600], *sl;
        GetModuleFileNameA(NULL, exe, sizeof exe);
        sl = strrchr(exe, '\\');
        if (sl) sl[1] = 0; else exe[0] = 0;
        snprintf(s_ia.cup_path, sizeof s_ia.cup_path, "%std5re_cup.ini", exe);
        snprintf(s_ia.cup_bak, sizeof s_ia.cup_bak, "%s.selftest_bak", s_ia.cup_path);
        DeleteFileA(s_ia.cup_bak);
        s_ia.cup_had = MoveFileA(s_ia.cup_path, s_ia.cup_bak) ? 1 : 0;
    }
    if (s_ia.kind >= IA_P_RESUME && !td5_env_int("TD5RE_SELFTEST_PAUSE_NOKEYS", 0, 0, 1)) {
        /* wall-clock script (1 tick = 1/60 s): ESC 2 s into the race, then the pause menu's row (cursor starts on
         * CONTINUE, row 3; dev build: FREE CAMERA 4, RESTART RACE 5, END RACE NOW 6, QUIT TO MENU 7) */
        const char *path = "log/ia9_pause_script.txt";
        FILE *f = fopen(path, "w");
        if (f) {
            fprintf(f, "sync race\n120 key esc press\n");
            if (s_ia.kind == IA_P_RESTART) fprintf(f, "+40 key down press\n+20 key down press\n");
            if (s_ia.kind == IA_P_QUIT) fprintf(f, "+40 key down press\n+20 key down press\n+20 key down press\n+20 key down press\n");
            fprintf(f, "+40 key enter press\n");
            fclose(f);
            snprintf(g_td5.ini.input_script, sizeof g_td5.ini.input_script, "%s", path);
            td5_inputscript_init();
        }
    }
}
static void st_ia_disarm(void)
{
    if (s_ia.kind >= IA_P_RESUME) {
        td5_inputscript_shutdown();
        g_td5.ini.input_script[0] = 0;
    }
    if (s_ia.kind == IA_CUP && s_ia.cup_path[0]) {   /* the player's cup save back (or none, as before) */
        DeleteFileA(s_ia.cup_path);
        if (s_ia.cup_had) MoveFileA(s_ia.cup_bak, s_ia.cup_path);
        s_ia.cup_path[0] = 0;
    }
    if (s_ia.key_rel > 0) { td5_plat_input_inject_key(0x1C, 0); s_ia.key_rel = 0; }
    if (s_ia.kind == IA_REPLAY || s_ia.kind == IA_CUP) td5_frontend_harness_force_input(0);
    s_ia.kind = IA_NONE;
}
/* per rendered frame while a pause row's race runs */
static void st_ia_pause_frame(int tick)
{
    const int open = td5_game_is_pause_menu_active();
    if (open && !s_ia.pz_open) { s_ia.pz_open = 1; TD5_LOG_I(LOG_TAG, "ia9: pause menu OPEN at tick %d", tick - s_race_start_tick); }
    if (!open && s_ia.pz_open && !s_ia.pz_closed) { s_ia.pz_closed = 1; s_ia.pz_close_tick = tick; TD5_LOG_I(LOG_TAG, "ia9: pause menu closed"); }
    if (s_ia.kind == IA_P_RESTART && s_ia.pz_open && !s_ia.pz_restart && tick < s_ia.pz_last_tick) {
        /* the race was re-initialised: the tick counter starts again. The row's budget, invariants and samples run
         * from the new start */
        s_ia.pz_restart = 1;
        TD5_LOG_I(LOG_TAG, "ia9: RESTART seen (tick %d -> %d)", s_ia.pz_last_tick, tick);
        s_race_start_tick = tick;
        s_last_sim_tick = tick;
        st_inv_reset();
    }
    s_ia.pz_last_tick = tick;
}
/* 1 when button `idx` of a results-probe label list ("A / B* / C(grey)") is `want` (the save dialog's stale OK at
 * index 6 must not count) */
static int st_ia_label_at(const char *labels, int idx, const char *want)
{
    const char *p = labels;
    int i;
    for (i = 0; i < idx && p; i++) { p = strstr(p, " / "); if (p) p += 3; }
    return p && !strncmp(p, want, strlen(want)) && (p[strlen(want)] == 0 || p[strlen(want)] == ' ' || p[strlen(want)] == '*');
}

/* 1 when the post-race flow is over */
static int st_ia_flow_tick(uint32_t now)
{
    int inner = -1;
    char lb[200];
    if (s_ia.key_rel > 0 && --s_ia.key_rel == 0) td5_plat_input_inject_key(0x1C, 0);
    if (s_ia.done) return 1;
    frontend_ve_results_probe(&inner, NULL, NULL, 0);
    if (s_ia.phase_ms == 0) s_ia.phase_ms = now;
    switch (s_ia.phase) {
    case 0:   /* results */
        if (g_td5.game_state == TD5_GAMESTATE_MENU && td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS) {
            if (s_ia.kind == IA_CUP && s_ia.races < 16) s_ia.trk[s_ia.races] = g_td5.track_index;   /* [round I IB2] */
            s_ia.phase = 1; s_ia.phase_ms = now; s_ia.settle = 0;
        } else if (s_ia.kind == IA_CUP && g_td5.game_state == TD5_GAMESTATE_MENU &&
                   (td5_frontend_get_screen() == TD5_SCREEN_CUP_WON || td5_frontend_get_screen() == TD5_SCREEN_CUP_FAILED)) {
            s_ia.cup_end = (int)td5_frontend_get_screen();
            s_ia.done = 1;
        } else if (now - s_ia.phase_ms > 30000u) {
            snprintf(lb, sizeof lb, "no RESULTS after race %d (screen %d state %d)", s_ia.races + 1, (int)td5_frontend_get_screen(),
                     (int)g_td5.game_state);
            st_ia_fail(lb);
        }
        break;
    case 1:   /* the results table: OK */
        if (inner == 6 && td5_frontend_harness_ready()) {
            if (++s_ia.settle == 20) { st_ia_press(1); s_ia.phase = 2; s_ia.phase_ms = now; s_ia.settle = 0; }
        } else if (now - s_ia.phase_ms > 20000u) {
            snprintf(lb, sizeof lb, "results table never interactive (inner %d)", inner);
            st_ia_fail(lb);
        }
        break;
    case 2:   /* the post-results menu */
        if (td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS && inner == 0x0F && td5_frontend_harness_ready()) {
            if (++s_ia.settle < 20) break;
            s_ia.settle = 0; s_ia.phase_ms = now;
            frontend_ve_results_probe(NULL, NULL, lb, sizeof lb);
            TD5_LOG_I(LOG_TAG, "ia9: post-race menu: %s", lb);
            if (s_ia.kind == IA_REPLAY) {
                if (td5_frontend_harness_select_label("VIEW REPLAY") < 0) { st_ia_fail("no live VIEW REPLAY button"); break; }
                td5_plat_input_inject_key(0x1C, 1); s_ia.key_rel = 3;
                s_ia.phase = 3;
            } else if (!s_ia.saved) {   /* cup, after race 1: SAVE RACE STATUS */
                s_ia.saved = 1;
                st_ia_press(3);
                s_ia.phase = 5;
            } else if (st_ia_label_at(lb, 4, "OK")) {   /* cup complete: button 4 QUIT became OK -> CUP WON / FAILED */
                st_ia_press(4);
                s_ia.phase = 6;
            } else {                    /* NEXT CUP RACE */
                st_ia_press(0);
                s_ia.phase = 4;
            }
        } else if (now - s_ia.phase_ms > 20000u) {
            snprintf(lb, sizeof lb, "post-race menu never up (inner %d)", inner);
            st_ia_fail(lb);
        }
        break;
    case 3:   /* VIEW REPLAY: the replay race, then back to the results */
        if (g_td5.game_state == TD5_GAMESTATE_RACE) {
            if (!s_ia.rep_seen && td5_game_is_replay_active()) {
                s_ia.rep_seen = 1; s_ia.rep_t0 = g_td5.simulation_tick_counter;
                TD5_LOG_I(LOG_TAG, "ia9: replay started");
            }
            if (s_ia.rep_seen) s_ia.rep_ticks = g_td5.simulation_tick_counter - s_ia.rep_t0;
            g_td5.ini.trace_fast_forward = s_scenario_ff;
        } else if (s_ia.rep_seen && g_td5.game_state == TD5_GAMESTATE_MENU) {
            s_ia.rep_back = (td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS);
            s_ia.done = 1;
        }
        if (!s_ia.done && now - s_ia.phase_ms > 240000u) st_ia_fail(s_ia.rep_seen ? "replay never ended" : "VIEW REPLAY started no replay");
        break;
    case 4:   /* NEXT CUP RACE: the next race runs to its forced finish */
        if (g_td5.game_state == TD5_GAMESTATE_RACE && !s_ia.settle) {
            s_ia.settle = 1; s_ia.races++;
            TD5_LOG_I(LOG_TAG, "ia9: cup race %d started (game type %d)", s_ia.races + 1, (int)g_td5.game_type);
        }
        if (g_td5.game_state == TD5_GAMESTATE_RACE) g_td5.ini.trace_fast_forward = s_scenario_ff;
        if (s_ia.settle && g_td5.game_state == TD5_GAMESTATE_MENU) { s_ia.phase = 0; s_ia.phase_ms = now; s_ia.settle = 0; }
        else if (now - s_ia.phase_ms > 240000u) st_ia_fail("cup race never finished");
        break;
    case 5:   /* SAVE RACE STATUS: the save message + OK; read the file back */
        /* [round I IB2 item 2] press OK only in the save message's wait state (0x13): pressed during its slide-in (0x12)
         * the key was swallowed and 0x13 waited forever ("post-race menu never up (inner 19)", d5147df7 too) */
        if (inner == 0x13 && td5_frontend_harness_ready() && td5_frontend_harness_select_label("OK") >= 0) {
            if (++s_ia.settle == 20) {
                const char *b = "log/ia9_cup_reload.ini";
                s_ia.save_gt = st_ia_ini_uint(s_ia.cup_path, "GameType");
                s_ia.save_ri = st_ia_ini_uint(s_ia.cup_path, "RaceIndex");
                s_ia.save_round = td5_save_is_cup_valid(s_ia.cup_path) && td5_save_load_cup_data(s_ia.cup_path) &&
                                  td5_save_write_cup_data(b) && st_ia_file_same(s_ia.cup_path, b);
                TD5_LOG_I(LOG_TAG, "ia9: cup save read back: GameType %d RaceIndex %d, reload + rewrite %s", s_ia.save_gt,
                          s_ia.save_ri, s_ia.save_round ? "identical" : "DIFFERS");
                td5_frontend_harness_select_label("OK");
                td5_plat_input_inject_key(0x1C, 1); s_ia.key_rel = 3;
                s_ia.phase = 2; s_ia.phase_ms = now; s_ia.settle = 0;
            }
        } else if (now - s_ia.phase_ms > 20000u) {
            snprintf(lb, sizeof lb, "SAVE RACE STATUS showed no OK (inner %d)", inner);
            st_ia_fail(lb);
        }
        break;
    case 6:   /* the cup's end screen (the results slide out first) */
        if (g_td5.game_state == TD5_GAMESTATE_MENU &&
            (td5_frontend_get_screen() == TD5_SCREEN_CUP_WON || td5_frontend_get_screen() == TD5_SCREEN_CUP_FAILED)) {
            s_ia.cup_end = (int)td5_frontend_get_screen();
            s_ia.done = 1;
        } else if (now - s_ia.phase_ms > 20000u) {
            snprintf(lb, sizeof lb, "OK after the last race led to no CUP WON / FAILED (screen %d)", (int)td5_frontend_get_screen());
            st_ia_fail(lb);
        }
        break;
    default:
        break;
    }
    return s_ia.done;
}
/* 0 = PASS; the note says what was seen */
static int st_ia_verdict(const RaceScenario *sc, char *o, size_t n)
{
    int bad = s_ia.fail;
    switch (s_ia.kind) {
    case IA_REPLAY:
        if (!bad) bad = !(s_ia.rep_seen && s_ia.rep_back && s_ia.race_ticks > 0 && s_ia.rep_ticks * 10 >= s_ia.race_ticks * 9);
        snprintf(o, n, "replay %s: %d of the race's %d ticks, back on results %d%s%.40s", s_ia.rep_seen ? "ran" : "NOT run",
                 s_ia.rep_ticks, s_ia.race_ticks, s_ia.rep_back, s_ia.fail ? ": " : "", s_ia.fail ? s_ia.why : "");
        break;
    case IA_CUP: {
        /* [round I IB2 item 2] races run == the cup's schedule length, and race i on schedule[i] */
        const int want = td5_frontend_cup_race_count(sc->game_type);
        int k, offsched = -1;
        char tl[48] = "";
        for (k = 0; k <= s_ia.races && k < 16; k++) {
            char t[8];
            snprintf(t, sizeof t, "%s%d", k ? "," : "", s_ia.trk[k]);
            strncat(tl, t, sizeof tl - strlen(tl) - 1);
            if (offsched < 0 && s_ia.trk[k] != td5_frontend_cup_track_at(sc->game_type, k)) offsched = k;
        }
        if (!bad) bad = !(s_ia.cup_end && s_ia.races + 1 == want && offsched < 0 && s_ia.save_gt == sc->game_type &&
                          s_ia.save_ri == 0 && s_ia.save_round);
        snprintf(o, n, "cup %d races of %d, tracks %s%s, end %d, save gt %d ri %d %s%s%.30s", s_ia.races + 1, want, tl,
                 offsched >= 0 ? " OFF-SCHEDULE" : "", s_ia.cup_end, s_ia.save_gt, s_ia.save_ri,
                 s_ia.save_round ? "same" : "DIFF", s_ia.fail ? ": " : "", s_ia.fail ? s_ia.why : "");
        break;
    }
    case IA_P_RESUME:
        bad = !(s_ia.pz_open && s_ia.pz_closed && s_last_sim_tick - s_ia.pz_close_tick >= 30 &&
                s_last_sim_tick - s_race_start_tick >= s_race_budget);
        snprintf(o, n, "pause open %d, closed %d, %d ticks raced after CONTINUE", s_ia.pz_open, s_ia.pz_closed,
                 s_ia.pz_closed ? s_last_sim_tick - s_ia.pz_close_tick : 0);
        break;
    case IA_P_RESTART:
        bad = !(s_ia.pz_open && s_ia.pz_restart && s_last_sim_tick - s_race_start_tick >= s_race_budget);
        snprintf(o, n, "pause open %d, restart %d, %d ticks raced after it", s_ia.pz_open, s_ia.pz_restart,
                 s_last_sim_tick - s_race_start_tick);
        break;
    case IA_P_QUIT:
        bad = !(s_ia.pz_open && s_last_sim_tick - s_race_start_tick < s_race_budget &&
                td5_frontend_get_screen() != TD5_SCREEN_RACE_RESULTS);
        snprintf(o, n, "pause open %d, left the race after %d of %d ticks (screen %d)", s_ia.pz_open,
                 s_last_sim_tick - s_race_start_tick, s_race_budget, (int)td5_frontend_get_screen());
        break;
    default:
        o[0] = 0;
        return 0;
    }
    return bad;
}

static void st_sample_resources(StepRow *r)
{
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        r->ws      = (unsigned long long)pmc.WorkingSetSize;
        r->ws_peak = (unsigned long long)pmc.PeakWorkingSetSize;
        r->priv_b  = (unsigned long long)pmc.PrivateUsage;
    }
    r->gdi      = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    r->user_obj = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    {
        DWORD hc = 0;
        GetProcessHandleCount(GetCurrentProcess(), &hc);
        r->handles = (unsigned)hc;
    }
    td5_plat_heap_stats(&r->heap_allocs, &r->heap_frees);
}

static void st_histo_reset(void)
{
    memset(s_histo, 0, sizeof(s_histo));
    s_histo_n = 0;
    s_histo_max = 0;
    s_histo_sum = 0;
    s_last_frame_ms = 0;
}

static void st_histo_add(uint32_t now)
{
    if (s_last_frame_ms) {
        uint32_t dt = now - s_last_frame_ms;
        unsigned bucket = (dt > 255) ? 255 : (unsigned)dt;
        s_histo[bucket]++;
        s_histo_n++;
        s_histo_sum += dt;
        if (dt > s_histo_max) s_histo_max = dt;
    }
    s_last_frame_ms = now;
}

static void st_histo_stats(float *avg, float *p95, unsigned *mx)
{
    *avg = s_histo_n ? (float)((double)s_histo_sum / (double)s_histo_n) : 0.0f;
    *mx  = s_histo_max;
    *p95 = 0.0f;
    if (s_histo_n) {
        unsigned target = (unsigned)((double)s_histo_n * 0.95);
        unsigned cum = 0;
        int i;
        for (i = 0; i < 256; i++) {
            cum += s_histo[i];
            if (cum >= target) { *p95 = (float)i; break; }
        }
    }
}

static StepRow *st_new_row(const char *name, char kind)
{
    StepRow *r;
    if (s_row_count >= s_row_cap) {
        /* [round I IA item 1] never silent: the row runs into a sink, the suite FAILS and the report's last row names
         * how many rows did not fit (st_write_report) */
        if (!s_row_overflow++)
            TD5_LOG_E(LOG_TAG, "report full (%d rows): '%s' and every later row are UNREPORTED -> suite FAIL", s_row_cap, name);
        s_exit_code = 1;
        memset(&s_row_sink, 0, sizeof s_row_sink);
        snprintf(s_row_sink.name, sizeof(s_row_sink.name), "%s", name);
        s_row_sink.kind = kind;
        s_row_sink.nav_reached = s_row_sink.nav_navigable = -1;
        return &s_row_sink;
    }
    r = &s_rows[s_row_count++];
    memset(r, 0, sizeof(*r));
    snprintf(r->name, sizeof(r->name), "%s", name);
    r->kind = kind;
    /* [diag] breadcrumb: if a GPU TDR/device-lost happens mid-step, the
     * device-lost log names this step (see td5_plat_set_diag_context). */
    {
        char ctx[64];
        snprintf(ctx, sizeof(ctx), "selftest step %d:%s", s_row_count - 1, name);
        td5_plat_set_diag_context(ctx);
    }
    r->nav_reached = r->nav_navigable = -1;
    return r;
}

static void st_finish_row(StepRow *r, int status, const char *note)
{
    unsigned w = 0, e = 0;
    uint32_t now = td5_plat_time_ms();
    if (!r) { if (status == ST_FAIL) s_exit_code = 1; return; }   /* [round I IA item 1] a lost row still fails */
    if (r->finished) return;
    r->finished = 1;
    td5_plat_log_counts(&w, &e);
    r->d_warns = w - s_base_warns;
    r->d_errs  = e - s_base_errs;
    r->run_ms  = now - s_step_start_ms;
    /* New ERR lines during the step upgrade the verdict unless allowed.
     * WARN lines are recorded (d_warns column) but do NOT drive status —
     * several port subsystems have chatty per-frame warns (e.g. the minimap
     * span tracker) that would otherwise mark every race WARN. */
    if (r->d_errs > 0 && !s_allow_errors && status < ST_FAIL) {
        status = ST_FAIL;
        if (!note || !note[0]) note = "log errors during step";
    }
    /* GPU device loss (TDR / removal) is a hard failure: once latched, every
     * later frame is rendered blind (guards no-op all submission), so the SIM
     * keeps producing green rows while nothing is on screen. Without
     * this check a device-lost run reports a false 48-PASS. See
     * log/gpu_device_lost.log for the offending frame/scene. */
    if (td5_plat_device_lost() && status < ST_FAIL) {
        status = ST_FAIL;
        note = "GPU DEVICE LOST (TDR) -- see log/gpu_device_lost.log";
    }
    r->status = status;
    if (note) snprintf(r->note, sizeof(r->note), "%s", note);
    st_sample_resources(r);
    if (status == ST_FAIL) s_exit_code = 1;
    TD5_LOG_I(LOG_TAG, "step %-24s %s  (%ums, dWARN=%u dERR=%u)",
              r->name, status == ST_PASS ? (r->skipped ? "SKIP" : "PASS") : status == ST_WARN ? "WARN" : "FAIL",
              r->run_ms, r->d_warns, r->d_errs);
}

static void st_begin_step(const char *label, uint32_t timeout_ms)
{
    unsigned w = 0, e = 0;
    char title[192];
    uint32_t now = td5_plat_time_ms();
    s_step_start_ms = now;
    s_step_deadline_ms = now + timeout_ms;
    td5_plat_log_counts(&w, &e);
    s_base_warns = w;
    s_base_errs  = e;
    snprintf(title, sizeof(title), "TD5RE SELFTEST %d/%d: %s",
             s_row_count + 1, s_n_screens + s_n_races, label);
    td5_plat_set_window_title(title);
    TD5_LOG_I(LOG_TAG, "=== step %d/%d: %s ===",
              s_row_count + 1, s_n_screens + s_n_races, label);
}

static void st_drive_disarm(void);   /* [R1026 K] defined with the human-drive helpers below */
static void st_roam_disarm(void);    /* [roam F2-D] defined with the roam helpers below */

/* Restore every scenario-touched INI field to its boot-time base value. */
/* [round Y YI 2026-12-01] y-rows (RaceScenario.y_check). The INI knobs a row
 * changes are restored from the values captured when it was armed. */
static int    s_yi_armed, s_yi_base_tp, s_yi_base_dark;
static int    s_yi3_runs0, s_yi3_n;
static float  s_yi3_ft[10];
static LARGE_INTEGER s_yi3_prev;

static void st_yi_arm(const RaceScenario *sc)
{
    s_yi_base_tp   = g_td5.ini.threaded_panes;
    s_yi_base_dark = g_td5.ini.light_dark_mode;
    s_yi_armed = 1;
    if (sc->y_check == 1) {
        g_td5.ini.threaded_panes  = 1;   /* >2 panes + workers -> threaded path */
        g_td5.ini.light_dark_mode = 1;   /* dark scene: headlights on for every car */
        td5_game_mt_pane_stats(NULL, NULL, NULL, 1);
    }
    if (sc->y_check == 2) td5_plat_fx_soft_stats(NULL, NULL, 1);
    s_yi3_runs0 = td5_rt_warmup_trace_runs();
    s_yi3_n = 0; s_yi3_prev.QuadPart = 0;
}

static void st_yi_disarm(void)
{
    if (!s_yi_armed) return;
    g_td5.ini.threaded_panes  = s_yi_base_tp;
    g_td5.ini.light_dark_mode = s_yi_base_dark;
    s_yi_armed = 0;
}

/* Per rendered race frame: yi3 keeps the first 10 frame intervals. */
static void st_yi_frame(const RaceScenario *sc)
{
    LARGE_INTEGER now, f;
    if (sc->y_check != 3 || s_yi3_n >= 10) return;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    if (s_yi3_prev.QuadPart)
        s_yi3_ft[s_yi3_n++] = (float)((double)(now.QuadPart - s_yi3_prev.QuadPart) * 1000.0 / (double)f.QuadPart);
    s_yi3_prev = now;
}

/* [round Z ZC] zc-smart-line-* verdict: 0 = pass, 1 = fail; `out` gets the evidence. */
/* [integ round Z] zc-smart-line-washington-rev (now zc-smart-line-bern-rev, see below), measured 2026-12-03 (final hash repeats): line on 6101 ticks,
 * 0 stalls 0 spins; line off (TD5RE_AI_SMART_LINE=0) 7316, 1 stall 1 spin. Washington FORWARD (config 14) was
 * the first choice but has a pile-up spot at span 2349-2350 near its end: line on 1 spin + 1 stall (slot 0),
 * line off 6 spins + 5 stalls, so it cannot carry a 0-spin row. */
/* [round F FF item 3] With RREF 80000 + PAD_SPEED 1 Washington reverse fails the ship rule with traffic
 * (stalls 0>3 over 3 seeds) and is off the list, so the "shipped ON" row moved to Bern REVERSE (config 12r:
 * -7.4% / -9.1%, stalls 6>0 / 6>0). Measured on this row: line on 8245 ticks 0 stalls 0 spins, line off
 * (TD5RE_AI_SMART_LINE=0) 9015, 2 stalls 2 spins. */
#define ZC_WASH_MAX_TICKS 8600
#define ZC_TOKYO_MAX_TICKS 8200   /* measured 2026-12-02: line on 8019, line off (TD5RE_AI_SMART_LINE=0) 8423 */
/* [round I IA item 8] the g2 dry twins' stall counts, by track (-1 = the twin did not run in this process) */
#define ST_G2_STALL_EXTRA 3
static int s_g2_dry_stalls[64] = { [0 ... 63] = -1 };
static int st_zc_verdict(const RaceScenario *sc, char *out, size_t cap)
{
    int s, fin0 = 0, t0 = 0, stalls = 0, spins = 0, line = td5_ai_line_active();
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        int ft = 0, st = 0, sp = 0, f;
        if (td5_game_get_slot_state(s) == 3) continue;
        f = td5_ai_line_stats_get(s, &ft, &st, &sp);
        if (s == 0) { fin0 = f; t0 = ft; }
        stalls += st; spins += sp;
    }
    if (sc->zc_check == 5) {   /* [round G GC item 5] the line on by default on a config off the old list */
        snprintf(out, cap, "line=%d slot0_fin=%d finish_tick=%d stalls=%d spins=%d (all cars)", line, fin0, t0, stalls, spins);
        TD5_LOG_I(LOG_TAG, "g5 verdict %s: %s", sc->name, out);
        return !(line && fin0);
    }
    if (sc->zc_check == 4) {   /* [round G GC item 2] rain grip on a stock rain track */
        const int grip = td5_weather_grip_pct(), wet = (g_td5.weather == TD5_WEATHER_RAIN);
        const int dry_twin = !strncmp(sc->name, "g2-dry-", 7);   /* [round I IA item 8] */
        const int tk = g_td5.ini.default_track & 63;
        int o;
        o = snprintf(out, cap, "rain=%d grip=%d%% line=%d slot0_fin=%d tick=%d stalls=%d spins=%d |", wet, grip, line, fin0, t0,
                     stalls, spins);
        for (s = 0; s < TD5_MAX_RACER_SLOTS && o > 0 && (size_t)o < cap; s++) {
            int ft = 0, st = 0, sp = 0, f;
            if (td5_game_get_slot_state(s) == 3) continue;
            f = td5_ai_line_stats_get(s, &ft, &st, &sp);
            o += snprintf(out + o, cap - (size_t)o, " %d:%d/%d/%d", s, f ? ft : -1, st, sp);
        }
        TD5_LOG_I(LOG_TAG, "g2-rain verdict %s: %s", sc->name, out);
        /* [round I IA item 8] the stalls are judged against the DRY TWIN (the same race at grip 100, run just before):
         * the rain may add at most ST_G2_STALL_EXTRA stalls. The twin's own verdict: grip 100, slot 0 finished. */
        if (dry_twin) {
            s_g2_dry_stalls[tk] = stalls;
            return !(grip == 100 && fin0);
        }
        {
            const int dry = s_g2_dry_stalls[tk];
            char add[64];
            snprintf(add, sizeof add, " dry twin %d stalls (rain +%d max)", dry, ST_G2_STALL_EXTRA);
            if (strlen(out) + strlen(add) < cap) strcat(out, add);
            return !(wet && grip < 100 && fin0 && dry >= 0 && stalls <= dry + ST_G2_STALL_EXTRA);
        }
    }
    if (sc->zc_check == 1) {   /* shipped config: no line requirement (off by the list), no stall, no spin */
        snprintf(out, cap, "line=%d laps=%d slot0_fin=%d tick=%d stalls=%d spins=%d (all cars)",
                 line, g_td5.circuit_lap_count, fin0, t0, stalls, spins);
        return !(fin0 && stalls == 0 && spins == 0);
    }
    if (sc->zc_check == 3) {   /* shipped ON: the line must be on, clean, and win time */
        snprintf(out, cap, "line=%d slot0_fin=%d finish_tick=%d (max %d) stalls=%d spins=%d (all cars)",
                 line, fin0, t0, ZC_WASH_MAX_TICKS, stalls, spins);
        return !(line && fin0 && t0 > 0 && t0 < ZC_WASH_MAX_TICKS && stalls == 0 && spins == 0);
    }
    snprintf(out, cap, "line=%d slot0_fin=%d finish_tick=%d (max %d) stalls=%d spins=%d",
             line, fin0, t0, ZC_TOKYO_MAX_TICKS, stalls, spins);
    return !(line && fin0 && t0 > 0 && t0 < ZC_TOKYO_MAX_TICKS);
}

/* [round F FC] fc rows (RaceScenario.fc_check) */
static int s_fc_rt_ticks, s_fc_ticks;   /* fc1: race ticks with RT active / all race ticks */
static int s_gd_env;                     /* [round G GD] see st_gd_restore (tentative definition) */
static unsigned long long s_fc_vram_peak;   /* fc3: peak local VRAM (MB) sampled every 30 race ticks */
static int s_fc3_pool_set;                   /* fc3: this row set TD5RE_RT_BLAS_POOL=1 (cleared at reset) */
static int      s_fc5_armed, s_fc5_saved[4];   /* fc5: LIGHTING MEDIUM for the row, put back after */
static void st_fc5_restore(void)
{
    if (!s_fc5_armed) return;
    g_td5.ini.rt_shadow_res = s_fc5_saved[0]; g_td5.ini.rt_reflection_q = s_fc5_saved[1];
    g_td5.ini.rt_gi_quality = s_fc5_saved[2]; g_td5.ini.rt_shadow_rays = s_fc5_saved[3];
    s_fc5_armed = 0;
}
static void st_fc_arm(const RaceScenario *sc)
{
    s_fc_rt_ticks = s_fc_ticks = 0;
    s_fc_vram_peak = 0;
    /* [round F FC] the fc3-pool rows turn the BLAS pool on for themselves and put the knob back at the next row's
     * reset; a value the caller set is left alone. [round G GC item 1] the pool is on by default now (the row still
     * pins it, so its control TD5RE_RT_BLAS_POOL=0 still FAILS) */
    if (sc->fc_check == 3 && !getenv("TD5RE_RT_BLAS_POOL")) { _putenv("TD5RE_RT_BLAS_POOL=1"); s_fc3_pool_set = 1; }
    td5_plat_rt_alloc_stats_reset();   /* fc3: this race's load + race only */
    if (sc->fc_check == 5) {   /* MEDIUM = half-res shadow + reflection: the upsample PSOs are needed */
        s_fc5_saved[0] = g_td5.ini.rt_shadow_res;  s_fc5_saved[1] = g_td5.ini.rt_reflection_q;
        s_fc5_saved[2] = g_td5.ini.rt_gi_quality;  s_fc5_saved[3] = g_td5.ini.rt_shadow_rays;
        g_td5.ini.rt_shadow_res = 0; g_td5.ini.rt_reflection_q = 1; g_td5.ini.rt_gi_quality = 0;
        g_td5.ini.rt_shadow_rays = 1;
        s_fc5_armed = 1;
    }
    if (sc->fc_check == 1) {
        /* [round G GD] the RT radius controller would drop the tier on a fast monitor (165 Hz = 6 ms): this row tests
         * the tile feed, so the frame target is pinned at 30 Hz (st_gd_restore clears it at the next reset) */
        if (!getenv("TD5RE_RT_ROAM_TARGET_HZ")) { _putenv("TD5RE_RT_ROAM_TARGET_HZ=30"); s_gd_env = 1; }
        td5_rt_roam_stats_reset();
        td5_roam_rebase_force_tiles(1);    /* a rebase every tile: the instance transforms must follow */
        td5_roam_drive_set_tour(2400.0, td5_env_int("TD5RE_SELFTEST_FC1_SECS", 45, 10, 3600));
    }
}

/* [round G GD] gd rows (RaceScenario.gd_check) */
static int s_gd_armed, s_gd_saved[3];   /* car_shadows, legacy_shadows, sun_shadows of the suite, put back at reset */
static int s_gd_env;                     /* gd1 / gd2 set TD5RE_RT_ROAM_TARGET_HZ (+ _WIN_MS): cleared at reset */
static int s_gd_tier0, s_gd_lq0;         /* gd2: the LIGHTING tier + quality the row started with */
static void st_gd_restore(void)
{
    if (s_gd_env) {
        _putenv("TD5RE_RT_ROAM_TARGET_HZ="); _putenv("TD5RE_RT_ROAM_RADIUS_WIN_MS=");
        if (s_gd_env & 2) _putenv("TD5RE_RT_ROAM_BUDGET_STRICT=");
        if (s_gd_env & 4) _putenv("TD5RE_RT_ROAM_RADIUS_START_M=");
        if (s_gd_env & 8) _putenv("TD5RE_RT_ROAM_TEST_CPU_MS=");
        s_gd_env = 0;
    }
    if (!s_gd_armed) return;
    g_td5.ini.car_shadows = s_gd_saved[0]; g_td5.ini.legacy_shadows = s_gd_saved[1];
    g_td5.ini.sun_shadows = s_gd_saved[2]; td5_light2_set_sun_shadows(s_gd_saved[2]);
    s_gd_armed = 0;
}
/* [round G GD] save ALL the fields st_gd_restore puts back (the full suite caught a gd4 row "restoring" SUN SHADOWS
 * from a slot it never saved: 0, so the light2 sun-shadow pass and the G-buffer stayed off for every later row) */
static void st_gd_save(void)
{
    if (s_gd_armed) return;
    s_gd_saved[0] = g_td5.ini.car_shadows; s_gd_saved[1] = g_td5.ini.legacy_shadows;
    s_gd_saved[2] = g_td5.ini.sun_shadows;
    s_gd_armed = 1;
}
static void st_gd_arm(const RaceScenario *sc)
{
    if (sc->gd_check == 4 || sc->gd_check == 5) {   /* pin the shadow path: never the ini's */
        st_gd_save();
        g_td5.ini.car_shadows    = (sc->gd_check == 4) ? 2 : 1;
        g_td5.ini.legacy_shadows = (sc->gd_check == 4) ? 0 : 1;
        td5_render_shadow_size_stats(1, NULL, NULL, NULL, NULL, NULL);
    }
    if (sc->gd_check == 1 || sc->gd_check == 6 || sc->gd_check == 7) {   /* target pinned: not the monitor's */
        if (!getenv("TD5RE_RT_ROAM_TARGET_HZ")) {
            /* gd2: 100000 Hz = 0.01 ms, met by no GPU (a 640x480 window does a frame in 0.5 ms: 1000 Hz was met) */
            _putenv(sc->gd_check == 1 ? "TD5RE_RT_ROAM_TARGET_HZ=30" :
                    sc->gd_check == 6 ? "TD5RE_RT_ROAM_TARGET_HZ=100000" : "TD5RE_RT_ROAM_TARGET_HZ=1000");
            if (sc->gd_check != 1) _putenv("TD5RE_RT_ROAM_RADIUS_WIN_MS=500");
            s_gd_env = 1;
        }
        if (sc->gd_check == 7 && !getenv("TD5RE_RT_ROAM_TEST_CPU_MS")) {
            _putenv("TD5RE_RT_ROAM_TEST_CPU_MS=25");   /* the CPU holds the frame */
            s_gd_env |= 8;
        }
        if (sc->gd_check == 1 && !getenv("TD5RE_RT_ROAM_RADIUS_START_M")) {
            _putenv("TD5RE_RT_ROAM_RADIUS_START_M=300");   /* below the streamed set: room to grow */
            s_gd_env |= 4;
        }
        if (sc->gd_check == 6 && !getenv("TD5RE_RT_ROAM_BUDGET_STRICT")) {
            _putenv("TD5RE_RT_ROAM_BUDGET_STRICT=1");
            s_gd_env |= 2;
        }
        s_fc_rt_ticks = s_fc_ticks = 0;
        s_gd_tier0 = td5_perf_lighting_tier(); s_gd_lq0 = g_td5.ini.lighting_quality;
        td5_roam_drive_set_tour(2400.0, td5_env_int("TD5RE_SELFTEST_GD1_SECS", 30, 5, 3600));
    }
    if (sc->gd_check == 2 || sc->gd_check == 3) {   /* pin the blob path + SUN SHADOWS on: never the ini's */
        st_gd_save();
        g_td5.ini.car_shadows = 2; g_td5.ini.legacy_shadows = 0;
        g_td5.ini.sun_shadows = 1; td5_light2_set_sun_shadows(1);
        td5_render_car_blob_stats(1, NULL, NULL, NULL);
        td5_rt_car_shadow_stats(1, NULL, NULL);
        s_fc_rt_ticks = s_fc_ticks = 0;
        td5_roam_drive_set_tour(2400.0, td5_env_int("TD5RE_SELFTEST_GD3_SECS", 15, 5, 3600));
    }
}
static int st_gd_verdict(const RaceScenario *sc, char *out, size_t cap)
{
    int fail = 0;
    out[0] = 0;
    if (sc->gd_check == 4 || sc->gd_check == 5) {
        int n = 0, rc = -1, sky = 0;
        float ml = 0.0f, mw = 0.0f;
        td5_render_shadow_size_stats(0, &n, &ml, &mw, &rc, &sky);
        fail = !(n >= 2 && ml <= 1.10f && mw <= 1.25f && sky != TD5_SKY_SUNNY && rc == (sc->gd_check == 4));
        snprintf(out, cap, "cars=%d path=%s sky=%d largest shadow %.2f x %.2f of the car (max 1.10 x 1.25)",
                 n, rc == 1 ? "blob" : rc == 0 ? "quad" : "none", sky, ml, mw);
        TD5_LOG_I(LOG_TAG, "gd verdict %s: %s", sc->name, out);
    }
    if (sc->gd_check == 2 || sc->gd_check == 3) {
        unsigned skipped = 0, drawn_rt = 0, drawn_low = 0, cast = 0, roamf = 0;
        td5_render_car_blob_stats(0, &skipped, &drawn_rt, &drawn_low);
        td5_rt_car_shadow_stats(0, &cast, &roamf);
        if (sc->gd_check == 3)
            fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && roamf > 0 && cast == roamf &&
                     skipped > 0 && drawn_rt == 0);
        else
            fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == 0 && drawn_low > 0 && drawn_rt == 0 && skipped == 0 &&
                     cast == 0);
        snprintf(out, cap, "rt=%d/%d tlas frames %u cars cast %u | blobs skipped %u, drawn under RT %u, drawn LOW %u",
                 s_fc_rt_ticks, s_fc_ticks, roamf, cast, skipped, drawn_rt, drawn_low);
        TD5_LOG_I(LOG_TAG, "gd verdict %s: %s", sc->name, out);
    }
    if (sc->gd_check == 7) {
        TD5_RTRoamRadiusStats r;
        td5_rt_roam_radius_stats(&r);
        fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && r.windows >= 10 && r.shrinks == 0 &&
                 r.to_medium == 0 && r.to_low == 0 && r.budget_ms > 20.0f);
        snprintf(out, cap, "rt=%d/%d windows %d shrinks %d grows %d drops %d/%d gpu p90 %.1f cpu p90 %.1f budget %.1f ms "
                 "frame %.1f", s_fc_rt_ticks, s_fc_ticks, r.windows, r.shrinks, r.grows, r.to_medium, r.to_low,
                 (double)r.last_gpu_p90, (double)r.last_cpu_p90, (double)r.budget_ms, (double)r.last_wall_p90);
        TD5_LOG_I(LOG_TAG, "gd verdict %s: %s", sc->name, out);
    }
    if (sc->gd_check == 1 || sc->gd_check == 6) {
        TD5_RTRoamRadiusStats r;
        td5_rt_roam_radius_stats(&r);
        if (sc->gd_check == 1) {
            fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && r.windows >= 10 && r.grows >= 2 &&
                     r.shrinks == 0 && r.radius_hi > r.radius_lo && r.radius_lo >= r.min_m && r.radius_hi <= r.max_m &&
                     r.to_medium == 0 && r.to_low == 0);
            snprintf(out, cap, "rt=%d/%d windows %d grows %d shrinks %d radius %d..%d m full=%d gpu p90 %.1f/%.1f ms "
                     "target %.1f ms drops %d/%d", s_fc_rt_ticks, s_fc_ticks, r.windows, r.grows, r.shrinks, r.radius_lo,
                     r.radius_hi, r.full_held, (double)r.last_gpu_p90, (double)r.gpu_p90_max, (double)r.target_ms,
                     r.to_medium, r.to_low);
        } else {
            int back;
            TD5_RTRoamStats rs;
            td5_rt_roam_stats(&rs);
            td5_rt_roam_session_end();     /* what td5_roam_end does at the session end: the tier must come back */
            back = (td5_perf_lighting_tier() == s_gd_tier0 && g_td5.ini.lighting_quality == s_gd_lq0 && s_gd_lq0 == 1);
            fail = !(r.radius_lo == r.min_m && r.shrinks >= 1 && r.to_medium == 1 && r.to_low == 1 && rs.fallback &&
                     back);
            snprintf(out, cap, "radius %d..%d m (min %d) shrinks %d -> MEDIUM %d -> LOW %d (fb %d) tier back %d "
                     "gpu p90 max %.1f ms target %.1f ms", r.radius_lo, r.radius_hi, r.min_m, r.shrinks, r.to_medium,
                     r.to_low, rs.fallback, back, (double)r.gpu_p90_max, (double)r.target_ms);
        }
        TD5_LOG_I(LOG_TAG, "gd verdict %s: %s", sc->name, out);
    }
    st_gd_restore();
    return fail;
}

static int st_fc_verdict(const RaceScenario *sc, char *out, size_t cap)
{
    TD5_RTRoamStats r;
    TD5_RoamRebaseStats rb;
    int fail = 0, actors = td5_game_get_total_actor_count();
    long long vgrow;
    out[0] = 0;
    if (sc->fc_check == 5) {
        unsigned pso = 0, mid = 0;
        td5_plat_pso_since_mark(&pso, &mid);   /* since the end of the loading screen */
        fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && pso == 0 && mid == 0);
        snprintf(out, cap, "rt=%d/%d pipelines built after the loading screen %u (mid-frame %u); total %u",
                 s_fc_rt_ticks, s_fc_ticks, pso, mid, td5_plat_pso_create_count());
        st_fc5_restore();
        TD5_LOG_I(LOG_TAG, "fc5 verdict %s: %s", sc->name, out);
        return fail;
    }
    if (sc->fc_check == 3) {
        TD5_RTAllocStats a;
        td5_plat_rt_alloc_stats(&a);
        fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && a.blas_pool > 0 &&
                 a.blas_commit == 0 && a.stage_commit == 0);
        TD5_LOG_I(LOG_TAG, "fc3 %s: early-reuse-prevented %u (cumulative)", sc->name, a.early_prevented);
        snprintf(out, cap, "rt=%d/%d blas pool %u commit %u (%.1f ms) up pool %u commit %u (%.1f ms) chunks %u/%u "
                 "%u+%u MB live %u MB pool_ms %.1f vram %llu MB",
                 s_fc_rt_ticks, s_fc_ticks, a.blas_pool, a.blas_commit, a.blas_commit_ms, a.stage_pool, a.stage_commit,
                 a.stage_commit_ms, a.blas_chunks, a.stage_chunks, a.blas_pool_mb, a.stage_pool_mb, a.blas_live_mb,
                 a.pool_ms + a.chunk_ms, s_fc_vram_peak);
        TD5_LOG_I(LOG_TAG, "fc3 verdict %s: %s", sc->name, out);
        return fail;
    }
    if (sc->fc_check != 1) return 0;
    td5_rt_roam_stats(&r);
    td5_roam_rebase_stats(&rb);
    vgrow = (long long)r.vram_peak_mb - (long long)r.vram_first_mb;
    fail = !(s_fc_ticks > 0 && s_fc_rt_ticks == s_fc_ticks && r.tiles_fed_total >= 4 && r.max_instances > actors && r.fail == 0 && !r.fallback
             && r.feed_ms_max < 16.0 && rb.count > 0 && vgrow < 768);
    snprintf(out, cap, "rt=%d/%d fed=%d now=%d/%dch evict=%d inst=%d>%d fail=%d fb=%d feed_ms max %.1f mean %.2f "
             "rebases=%ld vram %llu->%llu MB pool %u/%u MB skip %d/%d/%d",
             s_fc_rt_ticks, s_fc_ticks, r.tiles_fed_total, r.tiles_fed_now, r.chunks_now, r.tiles_evicted, r.max_instances,
             actors, r.fail, r.fallback, r.feed_ms_max, r.feed_frames ? r.feed_ms_sum / r.feed_frames : 0.0,
             rb.count, r.vram_first_mb, r.vram_peak_mb, r.vb_peak_mb, r.ib_peak_mb,
             r.skip_ptr, r.skip_bb4, r.skip_blend);
    {   /* [round F FC item 3] BLAS / upload allocations over the drive (tiles coming and going) */
        TD5_RTAllocStats a;
        td5_plat_rt_alloc_stats(&a);
        TD5_LOG_I(LOG_TAG, "fc1 allocations: blas pool %u commit %u (%.1f ms) up pool %u commit %u (%.1f ms) "
                  "chunks %u/%u live %u MB pool_ms %.1f early-reuse-prevented %u", a.blas_pool, a.blas_commit,
                  a.blas_commit_ms, a.stage_pool, a.stage_commit, a.stage_commit_ms, a.blas_chunks, a.stage_chunks,
                  a.blas_live_mb, a.pool_ms + a.chunk_ms, a.early_prevented);
    }
    TD5_LOG_I(LOG_TAG, "fc1 verdict: %s verts=%u tris=%u fallback_why='%s'", out, r.verts_fed, r.tris_fed, r.fallback_why);
    return fail;
}

/* Verdict: 0 = pass, 1 = fail; `out` gets the evidence either way. */
static int st_yi_verdict(const RaceScenario *sc, char *out, size_t cap)
{
    int fail = 0;
    out[0] = 0;
    switch (sc->y_check) {
    case 1: {
        int fr = 0, calls = 0, lit = 0, n = g_td5.viewport_count;
        td5_game_mt_pane_stats(&fr, &calls, &lit, 0);
        fail = !(fr > 0 && n > 2 && calls == fr * n && lit > 0);
        snprintf(out, cap, "panes=%d threaded_frames=%d hook_runs=%d (want %d) with_lights=%d",
                 n, fr, calls, fr * n, lit);
        break;
    }
    case 2: {
        int calls = 0, ok = 0;
        td5_plat_fx_soft_stats(&calls, &ok, 0);
        fail = !(calls > 0 && ok == calls);
        snprintf(out, cap, "smoke draws=%d got scene depth=%d", calls, ok);
        break;
    }
    case 3: {
        int runs = td5_rt_warmup_trace_runs() - s_yi3_runs0, i, w;
        size_t l;
        fail = !(td5_rt_active() && runs == 2);
        w = snprintf(out, cap, "rt=%d warmup_trace_runs=%d first%d_ms:", td5_rt_active(), runs, s_yi3_n);
        (void)w;
        for (i = 0; i < s_yi3_n; i++) {
            l = strlen(out);
            if (l + 8 >= cap) break;
            snprintf(out + l, cap - l, " %.1f", (double)s_yi3_ft[i]);
        }
        break;
    }
    default: break;
    }
    return fail;
}

/* ------------------------------------------------------------------------
 * [round F FF] MODS folder rows (RaceScenario.mods_check). Each row writes a fixture
 * mods tree under log/selftest_mods/<n>/, points TD5RE_MODS_DIR at it, re-scans
 * (td5_mods_reload) and judges the load BEFORE the race; the race then runs with the
 * fixture's mods live (a short countdown race: the layer must not break a load).
 * st_reset_scenario_fields drops the fixture and re-scans the real mods/ folder.
 *   1 ff-mods-order    : modlist Order= first, then (priority, id), then load_after;
 *                        the last mod wins the shared file, every loser counts 1 conflict
 *   2 ff-mods-override : a mod file replaces a BASE file (es_AR.txt) through
 *                        td5_plat_file_open; a mod-only file exists; a balance entry
 *                        patches carparam.dat of car vip through td5_asset_open_and_read;
 *                        a custom car folder is listed; the sim hash is non-zero
 *   3 ff-mods-broken   : no mod.json, bad JSON, no id, bad id, duplicate id, format 2,
 *                        a 70 KB manifest: each ERROR with a message, the good mod loads
 *   4 ff-mods-escape   : "assets" = ../.., absolute, leading slash, and a junction inside
 *                        assets: each ERROR; re/assets/../x never maps; the good mod loads
 *   5 ff-mods-disabled : Disabled= keeps a mod's file and balance out (hash 0 with only
 *                        cosmetic mods on); enabling it through the MODS-screen save path
 *                        and re-scanning brings both in
 * ---------------------------------------------------------------------- */
static int  s_ff_armed;
static int  s_ff_fail;          /* -1 never judged, 0 pass, 1 fail */
static char s_ff_note[200];

static void st_ff_mkdirs(const char *path)
{
    char tmp[MAX_PATH];
    char *p;
    snprintf(tmp, sizeof tmp, "%s", path);
    for (p = tmp; *p; p++) if (*p == '\\') *p = '/';
    for (p = tmp + 1; *p; p++)
        if (*p == '/') { *p = '\0'; CreateDirectoryA(tmp, NULL); *p = '/'; }
    CreateDirectoryA(tmp, NULL);
}

/* Delete a fixture tree. A junction / symlink is removed as a LINK, never followed
 * (the escape row plants one that points outside the fixture). */
static void st_ff_rmtree(const char *dir)
{
    char pat[MAX_PATH + 4], sub_path[MAX_PATH * 2];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    DWORD a = GetFileAttributesA(dir);
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) { RemoveDirectoryA(dir); return; }
    if (snprintf(pat, sizeof pat, "%s/*", dir) >= (int)sizeof pat) return;
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            if (snprintf(sub_path, sizeof sub_path, "%s/%s", dir, fd.cFileName) >= (int)sizeof sub_path) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryA(sub_path);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) st_ff_rmtree(sub_path);
            else DeleteFileA(sub_path);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

static void st_ff_write(const char *root, const char *rel, const char *text)
{
    char path[MAX_PATH], dir[MAX_PATH];
    char *slash;
    FILE *f;
    snprintf(path, sizeof path, "%s/%s", root, rel);
    snprintf(dir, sizeof dir, "%s", path);
    slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; st_ff_mkdirs(dir); }
    f = fopen(path, "wb");
    if (f) { fwrite(text, 1, strlen(text), f); fclose(f); }
}

static int st_ff_read(const char *game_path, char *out, size_t cap)
{
    TD5_File *f = td5_plat_file_open(game_path, "rb");
    size_t n;
    if (!f) { out[0] = '\0'; return 0; }
    n = td5_plat_file_read(f, out, cap - 1);
    td5_plat_file_close(f);
    out[n] = '\0';
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    return 1;
}

static int st_ff_find(const char *id_or_folder)
{
    int i;
    for (i = 0; i < td5_mods_count(); i++) {
        const TD5_ModInfo *m = td5_mods_get(i);
        if (strcmp(m->id, id_or_folder) == 0 || strcmp(m->folder, id_or_folder) == 0) return i;
    }
    return -1;
}

#define FF_FAIL(...) do { snprintf(s_ff_note, sizeof s_ff_note, __VA_ARGS__); s_ff_fail = 1; return; } while (0)

static void st_ff_order(const char *root)
{
    char got[64], seq[160] = "";
    size_t u = 0;
    int i;
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=delta\r\nDisabled=\r\n");
    st_ff_write(root, "a_alpha/mod.json", "{\"format\":1,\"id\":\"alpha\",\"name\":\"ALPHA\",\"version\":\"1\"}");
    st_ff_write(root, "a_alpha/assets/frontend/ff_probe.txt", "alpha");
    st_ff_write(root, "b_beta/mod.json", "{\"id\":\"beta\",\"priority\":5}");
    st_ff_write(root, "b_beta/assets/frontend/ff_probe.txt", "beta");
    st_ff_write(root, "c_gamma/mod.json", "{\"id\":\"gamma\",\"load_after\":[\"beta\"]}");
    st_ff_write(root, "c_gamma/assets/frontend/ff_probe.txt", "gamma");
    st_ff_write(root, "d_delta/mod.json", "{\"id\":\"delta\",\"priority\":9}");
    st_ff_write(root, "d_delta/assets/frontend/ff_probe.txt", "delta");
    /* a load_after CYCLE: must not hang the scan, both still load */
    st_ff_write(root, "e_cyc1/mod.json", "{\"id\":\"cyc1\",\"load_after\":[\"cyc2\"]}");
    st_ff_write(root, "e_cyc2/mod.json", "{\"id\":\"cyc2\",\"load_after\":[\"cyc1\"]}");
    td5_mods_reload();
    for (i = 0; i < td5_mods_count(); i++) {
        const char *id = td5_mods_get(i)->id;
        if (strncmp(id, "cyc", 3) == 0) continue;
        u += (size_t)snprintf(seq + u, sizeof seq - u, "%s%s", u ? ">" : "", id);
    }
    if (strcmp(seq, "delta>alpha>beta>gamma") != 0) FF_FAIL("order %s, want delta>alpha>beta>gamma", seq);
    if (st_ff_find("cyc1") < 0 || td5_mods_get(st_ff_find("cyc1"))->state != TD5_MOD_ENABLED ||
        st_ff_find("cyc2") < 0 || td5_mods_get(st_ff_find("cyc2"))->state != TD5_MOD_ENABLED)
        FF_FAIL("load_after cycle: cyc1/cyc2 not both enabled");
    st_ff_read("re/assets/frontend/ff_probe.txt", got, sizeof got);
    if (strcmp(got, "gamma") != 0) FF_FAIL("probe read '%s', want gamma (last wins)", got);
    {
        static const char *const losers[] = { "delta", "alpha", "beta" };
        for (i = 0; i < 3; i++) {
            const TD5_ModInfo *m = td5_mods_get(st_ff_find(losers[i]));
            if (!m || m->files_lost != 1) FF_FAIL("%s lost %d, want 1", losers[i], m ? m->files_lost : -1);
        }
    }
    if (td5_mods_get(st_ff_find("gamma"))->files_won != 1) FF_FAIL("gamma won != 1");
    {   /* [round F FF] the MODS screen names the load_after rule when the player's order fights it */
        char dep[64] = "";
        int g = st_ff_find("gamma"), pos, gp = -1;
        for (pos = 0; pos < td5_mods_count(); pos++) if (td5_mods_ui_at(pos) == g) gp = pos;
        if (td5_mods_ui_load_after_conflict(g, dep, sizeof dep)) FF_FAIL("hint shown before any move");
        while (gp > 0 && td5_mods_get(td5_mods_ui_at(gp - 1))->id[0] && strcmp(td5_mods_get(td5_mods_ui_at(gp - 1))->id, "beta") != 0)
            gp = td5_mods_ui_move(gp, -1);
        gp = td5_mods_ui_move(gp, -1);                /* now above beta */
        if (!td5_mods_ui_load_after_conflict(g, dep, sizeof dep) || strcmp(dep, "beta") != 0)
            FF_FAIL("no load_after hint after moving gamma above beta ('%s')", dep);
    }
    snprintf(s_ff_note, sizeof s_ff_note, "order %s (+cycle pair loaded), probe=%s, conflicts 1/1/1, load_after hint", seq, got);
    s_ff_fail = 0;
}

static void st_ff_override(const char *root)
{
    char got[128], names[4][64];
    int sz = 0, top_off = 0, top_on = 0, nd, oi;
    void *cp;
    uint64_t h;
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=\r\nDisabled=\r\n");
    st_ff_write(root, "ovr/mod.json",
        "{\"id\":\"ovr\",\"name\":\"OVERRIDE TEST\",\"version\":\"2.1\",\"provides\":[\"strings\",\"balance\",\"cars\"],"
        "\"balance\":[{\"car\":\"vip\",\"field\":\"top_speed\",\"value\":777}]}");
    st_ff_write(root, "ovr/assets/frontend/lang/es_AR.txt", "# ff override");
    st_ff_write(root, "ovr/assets/frontend/ff_only.txt", "only-in-mod");
    st_ff_write(root, "ovr/assets/frontend/lang/en.txt", "# ff English rewording\nOPTIONS=SETTINGS\n");
    st_ff_write(root, "ovr/assets/cars/custom_ffcar/himodel.bin", "not a real mesh");
    /* control: the base value with the layer OFF */
    _putenv("TD5RE_MODS=0");
    td5_mods_reload();
    cp = td5_asset_open_and_read("carparam.dat", "cars/vip.zip", &sz);
    if (cp && sz >= 0x102) top_off = *(int16_t *)((uint8_t *)cp + TD5CP_OFF_TOP_SPEED);
    free(cp);
    _putenv("TD5RE_MODS=");
    td5_mods_reload();
    oi = st_ff_find("ovr");
    if (oi < 0 || td5_mods_get(oi)->state != TD5_MOD_ENABLED) FF_FAIL("ovr not enabled");
    st_ff_read("re/assets/frontend/lang/es_AR.txt", got, sizeof got);
    if (strcmp(got, "# ff override") != 0) FF_FAIL("base file not overridden: '%.40s'", got);
    if (!td5_plat_file_exists("re/assets/frontend/ff_only.txt")) FF_FAIL("mod-only file not visible");
    sz = 0;
    cp = td5_asset_open_and_read("carparam.dat", "cars/vip.zip", &sz);
    if (cp && sz >= 0x102) top_on = *(int16_t *)((uint8_t *)cp + TD5CP_OFF_TOP_SPEED);
    free(cp);
    if (top_on != 777 || top_off == 777) FF_FAIL("vip top_speed off=%d on=%d, want on=777", top_off, top_on);
    nd = td5_mods_list_dirs("cars", "custom_", names, 4);
    if (nd != 1 || strcmp(names[0], "custom_ffcar") != 0) FF_FAIL("custom car dirs %d", nd);
    h = td5_mods_sim_hash();
    if (!h) FF_FAIL("sim hash 0 with a balance + a .bin mod");
    {   /* [round F FF] a mod's en.txt rewords English (the base game ships none) */
        int saved = td5_i18n_language();
        const char *t;
        td5_i18n_set_language(TD5_LANG_ENGLISH);
        t = td5_tr("OPTIONS");
        if (strcmp(t, "SETTINGS") != 0) { td5_i18n_set_language(saved); FF_FAIL("en.txt: OPTIONS -> '%s'", t); }
        if (strcmp(td5_tr("RACE MENU"), "RACE MENU") != 0) { td5_i18n_set_language(saved); FF_FAIL("en.txt miss not identity"); }
        td5_i18n_set_language(saved);
    }
    snprintf(s_ff_note, sizeof s_ff_note, "es_AR overridden, en.txt OPTIONS->SETTINGS, vip top %d->%d, custom_ffcar, hash %016llx",
             top_off, top_on, (unsigned long long)h);
    s_ff_fail = 0;
}

static void st_ff_broken(const char *root)
{
    static const char *const bad[] = { "b_nojson", "b_badjson", "b_noid", "b_badid", "b_dup2", "b_format", "b_big" };
    static char big[71 * 1024];
    char got[64], dir[MAX_PATH];
    size_t k;
    int i, errs = 0;
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=\r\nDisabled=\r\n");
    snprintf(dir, sizeof dir, "%s/b_nojson/assets", root);
    st_ff_mkdirs(dir);
    st_ff_write(root, "b_badjson/mod.json", "{ \"id\": \"x\", ");
    st_ff_write(root, "b_noid/mod.json", "{\"name\":\"NO ID\"}");
    st_ff_write(root, "b_badid/mod.json", "{\"id\":\"Bad Id!\"}");
    st_ff_write(root, "b_dup1/mod.json", "{\"id\":\"dup\"}");
    st_ff_write(root, "b_dup2/mod.json", "{\"id\":\"dup\"}");
    st_ff_write(root, "b_format/mod.json", "{\"format\":2,\"id\":\"fmt\"}");
    memset(big, ' ', sizeof big - 1);
    memcpy(big, "{\"id\":\"big\",\"description\":\"", 27);   /* 27 chars, no NUL */
    big[sizeof big - 3] = '"'; big[sizeof big - 2] = '}'; big[sizeof big - 1] = '\0';
    st_ff_write(root, "b_big/mod.json", big);
    st_ff_write(root, "good/mod.json", "{\"id\":\"good\"}");
    st_ff_write(root, "good/assets/frontend/ff_probe.txt", "good");
    td5_mods_reload();
    for (k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        i = st_ff_find(bad[k]);
        if (i < 0) FF_FAIL("%s not listed", bad[k]);
        if (td5_mods_get(i)->state != TD5_MOD_ERROR || !td5_mods_get(i)->error[0])
            FF_FAIL("%s state %d, want ERROR with a message", bad[k], td5_mods_get(i)->state);
        errs++;
    }
    i = st_ff_find("b_big");
    if (!strstr(td5_mods_get(i)->error, "64 KB")) FF_FAIL("b_big: '%.60s', want the 64 KB cap", td5_mods_get(i)->error);
    i = st_ff_find("b_dup1");
    if (i < 0 || td5_mods_get(i)->state != TD5_MOD_ENABLED) FF_FAIL("first 'dup' not enabled");
    i = st_ff_find("good");
    if (i < 0 || td5_mods_get(i)->state != TD5_MOD_ENABLED) FF_FAIL("good mod not enabled");
    st_ff_read("re/assets/frontend/ff_probe.txt", got, sizeof got);
    if (strcmp(got, "good") != 0) FF_FAIL("probe '%s', want good", got);
    snprintf(s_ff_note, sizeof s_ff_note, "%d broken mods disabled with a message, good + dup#1 load", errs);
    s_ff_fail = 0;
}

static void st_ff_escape(const char *root)
{
    static const char *const bad[] = { "e_up", "e_abs", "e_slash", "e_junction" };
    char out[MAX_PATH], got[64], target[MAX_PATH], link[MAX_PATH], dir[MAX_PATH], cmd[MAX_PATH * 2 + 64];
    DWORD la;
    size_t k;
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=\r\nDisabled=\r\n");
    st_ff_write(root, "e_up/mod.json", "{\"id\":\"e_up\",\"assets\":\"../../re\"}");
    st_ff_write(root, "e_abs/mod.json", "{\"id\":\"e_abs\",\"assets\":\"C:/Windows\"}");
    st_ff_write(root, "e_slash/mod.json", "{\"id\":\"e_slash\",\"assets\":\"/assets\"}");
    st_ff_write(root, "e_junction/mod.json", "{\"id\":\"e_junction\"}");
    snprintf(dir, sizeof dir, "%s/e_junction/assets/frontend", root);
    st_ff_mkdirs(dir);
    snprintf(dir, sizeof dir, "%s_target", root);
    st_ff_write(dir, "ff_probe.txt", "escaped");
    GetFullPathNameA(dir, sizeof target, target, NULL);
    snprintf(dir, sizeof dir, "%s/e_junction/assets/frontend/linked", root);
    GetFullPathNameA(dir, sizeof link, link, NULL);
    {
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        snprintf(cmd, sizeof cmd, "cmd.exe /c mklink /J \"%s\" \"%s\"", link, target);
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 10000);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }
    la = GetFileAttributesA(link);
    if (la == INVALID_FILE_ATTRIBUTES || !(la & FILE_ATTRIBUTE_REPARSE_POINT))
        FF_FAIL("could not create the test junction %.120s", link);
    st_ff_write(root, "good/mod.json", "{\"id\":\"good\"}");
    st_ff_write(root, "good/assets/frontend/ff_probe.txt", "good");
    td5_mods_reload();
    for (k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        int i = st_ff_find(bad[k]);
        if (i < 0 || td5_mods_get(i)->state != TD5_MOD_ERROR) FF_FAIL("%s not refused", bad[k]);
    }
    if (td5_mods_resolve("re/assets/../td5re.ini", out, sizeof out)) FF_FAIL("re/assets/../ mapped");
    if (td5_mods_path_is_safe("a/../b") || td5_mods_path_is_safe("C:x") || td5_mods_path_is_safe("\\\\srv\\x") ||
        !td5_mods_path_is_safe("cars/custom_x/himodel.bin"))
        FF_FAIL("path_is_safe table wrong");
    st_ff_read("re/assets/frontend/ff_probe.txt", got, sizeof got);
    if (strcmp(got, "good") != 0) FF_FAIL("probe '%s', want good", got);
    snprintf(s_ff_note, sizeof s_ff_note, "4 escapes refused (.., abs, slash, junction), good loads");
    s_ff_fail = 0;
}

static void st_ff_disabled(const char *root)
{
    char got[64];
    int i;
    uint64_t h0, h1;
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=on1,off1\r\nDisabled=off1\r\n");
    st_ff_write(root, "on1/mod.json", "{\"id\":\"on1\"}");
    st_ff_write(root, "on1/assets/frontend/ff_probe.png", "on1");
    st_ff_write(root, "on1/assets/frontend/ff_skin.png", "cosmetic");
    st_ff_write(root, "off1/mod.json",
                "{\"id\":\"off1\",\"balance\":[{\"car\":\"vip\",\"field\":\"brake_force\",\"value\":123}]}");
    st_ff_write(root, "off1/assets/frontend/ff_probe.png", "off1");
    td5_mods_reload();
    i = st_ff_find("off1");
    if (i < 0 || td5_mods_get(i)->state != TD5_MOD_DISABLED || td5_mods_get(i)->file_count != 0)
        FF_FAIL("off1 not disabled");
    st_ff_read("re/assets/frontend/ff_probe.png", got, sizeof got);
    if (strcmp(got, "on1") != 0) FF_FAIL("probe '%s' with off1 disabled, want on1", got);
    h0 = td5_mods_sim_hash();
    if (h0) FF_FAIL("hash %016llx with only cosmetic mods on", (unsigned long long)h0);
    td5_mods_ui_set_enabled(i, 1);                    /* the MODS screen path */
    if (!td5_mods_ui_dirty() || !td5_mods_ui_save()) FF_FAIL("ui save");
    td5_mods_reload();
    i = st_ff_find("off1");
    if (i < 0 || td5_mods_get(i)->state != TD5_MOD_ENABLED) FF_FAIL("off1 not enabled after save");
    st_ff_read("re/assets/frontend/ff_probe.png", got, sizeof got);
    h1 = td5_mods_sim_hash();
    if (strcmp(got, "off1") != 0 || !h1)
        FF_FAIL("after enable probe '%s' hash %016llx", got, (unsigned long long)h1);
    /* back to disabled so the race runs with the row's documented state */
    td5_mods_ui_set_enabled(i, 0);
    td5_mods_ui_save();
    td5_mods_reload();
    snprintf(s_ff_note, sizeof s_ff_note, "off: probe on1 hash 0; on via save: probe off1 hash %016llx",
             (unsigned long long)h1);
    s_ff_fail = 0;
}

/* ------------------------------------------------------------------------
 * [round F FF item 2] MOD SCRIPTING rows (RaceScenario.mods_check 6..10, see st_ff_arm).
 *   6 ff-script-sandbox     : escape battery through td5_script_dev_run (no race state needed):
 *                             absent libraries, string.dump, locked string metatable, bytecode,
 *                             huge allocation, endless loop, pcall / xpcall swallowing the budget
 *                             error, deep recursion, coroutine, catastrophic patterns, __index
 *                             trap, __gc finalizer loop, deterministic math.random
 *   7 ff-script-events      : a scripted mod logs every event; Edinburgh to checkpoint 1 with 3 AI:
 *                             race_start, timer, checkpoint, finish fire with the right args, the
 *                             script stays live, boost / grip / add_time calls accepted
 *   8 ff-script-budget      : endless on_tick + pcall-wrapped endless loop: both switched off with
 *                             the budget message, the race still runs its 5 s
 *   9 ff-script-error       : runtime error in on_race_start + a syntax error: both off with their
 *                             message (MODS screen text), a third clean script stays live
 *  10 ff-script-determinism : race-r1-baseline-min's exact config + a script that drives boost /
 *                             grip / ai_aggression from math.random and pairs() over table keys.
 *                             Verdict = the script ran clean; the tick hash must repeat (3 runs)
 *                             and, with TD5RE_SCRIPTS=0, equal race-r1-baseline-min's (master).
 * ---------------------------------------------------------------------- */
typedef struct { const char *name; const char *src; int want_stop; const char *want; } FfSandboxCase;

static const FfSandboxCase k_ff_sandbox[] = {
    { "io",        "return io",                 0, "nil" },
    { "os",        "return os",                 0, "nil" },
    { "package",   "return package",            0, "nil" },
    { "debug",     "return debug",              0, "nil" },
    { "require",   "return require",            0, "nil" },
    { "load",      "return load",               0, "nil" },
    { "loadfile",  "return loadfile",           0, "nil" },
    { "dofile",    "return dofile",             0, "nil" },
    { "gc",        "return collectgarbage",     0, "nil" },
    { "coroutine", "return coroutine",          0, "nil" },
    { "dump",      "return string.dump",        0, "nil" },
    { "seed",      "return math.randomseed",    0, "nil" },
    { "strmeta",   "return getmetatable('')",   0, "locked" },
    { "strmeta2",  "local m = getmetatable('') ; m.__index = nil ; return 1", 1, "index" },
    { "bytecode",  "\x1bLua\x54\x00",           1, "binary" },
    { "bigalloc",  "local s = string.rep('x', 64*1024*1024) return #s", 1, "memory" },
    { "tablefill", "local t = {} for i = 1, 1e8 do t[i] = i end return #t", 1, "" },
    { "loop",      "while true do end",         1, "budget" },
    { "pcall",     "while true do pcall(function() while true do end end) end", 1, "budget" },
    { "xpcall",    "xpcall(function() while true do end end, function() while true do end end) return 1", 1, "" },
    { "recursion", "local function f(n) return f(n + 1) + 1 end return f(1)", 1, "" },
    { "coro",      "return coroutine.create(print)", 1, "coroutine" },
    { "pattern3",  "return string.find(string.rep('a', 300), '.-.-.-b')", 1, "repetitions" },
    { "pattern2",  "return string.find(string.rep('a', 4000), '.-.-b')", 1, "budget" },
    { "subject",   "return string.find(string.rep('a', 5000), 'b', 1, true)", 1, "subject" },
    { "plainok",   "return string.find(string.rep('a', 4000) .. 'b', 'b', 1, true)", 0, "4001" },
    { "index",     "setmetatable(_G, { __index = function() while true do end end }) return undefined_var", 1, "budget" },
    { "gc_final",  "setmetatable({}, { __gc = function() while true do end end }) return 7", 1, "__gc" },
    { "gc_late",   "local mt = {} local t = setmetatable({}, mt) mt.__gc = function() while true do end end return 8", 0, "8" },
    { "format",    "return string.format('%099999d', 1)", 1, "" },
    { "random",    "local a = math.random(1, 1000000) local b = math.random(1, 1000000) return a .. ',' .. b", 0, "" },
    { "ptrstr",    "local t = {} return tostring(t)", 0, "table: 0x1" },
};

/* HARD WALL-CLOCK WATCHDOG for the sandbox battery (orchestrator, round F FF). A sandbox
 * regression is a script the budget hook cannot stop (it happened twice while building this:
 * __gc finalizers and xpcall message handlers run with Lua hooks off) and it would hang the
 * whole launch on the main thread, where nothing can interrupt a running Lua state. This thread
 * watches each case: past FF_WD_MS of wall clock it names the case in log/selftest_watchdog.txt
 * and engine.log and ends the process with exit code 3, so the launch FAILS fast (the row and
 * every later row are missing from the report, which the runners count as not passed) instead
 * of hanging. Wall clock never touches the sim: it only acts on a hang. */
#define FF_WD_MS 5000
static volatile LONG     s_ff_wd_case = -1;      /* index into k_ff_sandbox, -1 = idle */
static volatile LONG     s_ff_wd_stop;
static volatile ULONGLONG s_ff_wd_t0;

static DWORD WINAPI st_ff_watchdog(LPVOID arg)
{
    (void)arg;
    while (!s_ff_wd_stop) {
        LONG c = s_ff_wd_case;
        Sleep(100);
        if (c >= 0 && c == s_ff_wd_case && GetTickCount64() - s_ff_wd_t0 > FF_WD_MS) {
            FILE *f = fopen("log/selftest_watchdog.txt", "w");
            const char *name = k_ff_sandbox[c].name;
            if (f) {
                fprintf(f, "ff-script-sandbox FAIL: case '%s' ran longer than %d ms (not stopped by the budget)\n",
                        name, FF_WD_MS);
                fclose(f);
            }
            TD5_LOG_E(LOG_TAG, "ff sandbox WATCHDOG: case '%s' hung > %d ms -> exit 3 (sandbox regression)",
                      name, FF_WD_MS);
            td5_plat_log_flush();
            TerminateProcess(GetCurrentProcess(), 3);
        }
    }
    return 0;
}

static void st_ff_sandbox(void)
{
    char out[200], fails[160] = "";
    size_t fu = 0;
    int i, n = (int)(sizeof k_ff_sandbox / sizeof k_ff_sandbox[0]), bad = 0;
    char rnd1[64] = "", rnd2[64] = "";
    HANDLE wd;
    s_ff_wd_stop = 0;
    s_ff_wd_case = -1;
    wd = CreateThread(NULL, 64 * 1024, st_ff_watchdog, NULL, 0, NULL);
    for (i = 0; i < n; i++) {
        const FfSandboxCase *c = &k_ff_sandbox[i];
        int stopped;
        s_ff_wd_t0 = GetTickCount64();
        InterlockedExchange(&s_ff_wd_case, i);
        stopped = td5_script_dev_run(c->name, c->src, out, (int)sizeof out);
        InterlockedExchange(&s_ff_wd_case, -1);
        int ok = (stopped == c->want_stop) && (!c->want[0] || strstr(out, c->want) != NULL);
        if (strcmp(c->name, "random") == 0) snprintf(rnd1, sizeof rnd1, "%.60s", out);
        TD5_LOG_I(LOG_TAG, "ff sandbox %-10s %s (%s): %.120s", c->name, ok ? "PASS" : "FAIL",
                  stopped ? "stopped" : "ran", out);
        if (!ok) {
            bad++;
            if (fu < sizeof fails - 20) fu += (size_t)snprintf(fails + fu, sizeof fails - fu, "%s ", c->name);
        }
    }
    s_ff_wd_stop = 1;
    if (wd) { WaitForSingleObject(wd, 1000); CloseHandle(wd); }
    /* math.random is the same from the same seed (the dev runner seeds a constant) */
    td5_script_dev_run("random2", k_ff_sandbox[n - 2].src, rnd2, (int)sizeof rnd2);
    if (strcmp(rnd1, rnd2) != 0) {
        bad++;
        if (fu < sizeof fails - 20) fu += (size_t)snprintf(fails + fu, sizeof fails - fu, "random-repeat ");
    }
    if (bad) FF_FAIL("%d/%d escapes not contained: %s", bad, n + 1, fails);
    snprintf(s_ff_note, sizeof s_ff_note, "%d sandbox cases contained (libs, dump, meta, bytecode, alloc, loops, "
             "pcall, recursion, coroutine, patterns, gc), random repeats", n + 1);
    s_ff_fail = 0;
}

static const char *const k_ff_events_lua =
    "local seen = {}\n"
    "function on_race_start() seen.start = tick() timer(1, 30) add_time(0, 1000) log('start', racers(), laps()) end\n"
    "function on_timer(id) seen.timer = id boost(0, 120, 60) grip(0, 110, 60) ai_aggression(1, 1) hud_text('TIMER ' .. id, 30) end\n"
    "function on_checkpoint(slot, n) if slot == 0 then seen.cp = n end end\n"
    "function on_position(slot, old, new) seen.pos = (seen.pos or 0) + 1 end\n"
    "function on_collision(a, b, impact) seen.coll = (seen.coll or 0) + 1 end\n"
    "function on_finish(slot, place, t) if slot == 0 then log('finish', place, t) end end\n"
    "function on_tick(t) seen.ticks = t end\n";

static const char *const k_ff_det_lua =
    "local keys = {}\n"
    "for i = 1, 8 do keys[{}] = i end\n"
    "function on_tick(t)\n"
    "  local order = 0\n"
    "  for k, v in pairs(keys) do order = order * 7 + v end\n"
    "  local s = (order + math.random(0, 3)) % racers()\n"
    "  if t % 30 == 0 then boost(s, 80 + math.random(0, 60), 20) grip(s, 90 + math.random(0, 30), 20) ai_aggression(s, math.random(-2, 2)) end\n"
    "end\n";

static void st_ff_scripts_fixture(const char *root, int check)
{
    st_ff_write(root, "modlist.ini", "[Mods]\r\nOrder=\r\nDisabled=\r\n");
    switch (check) {
    case 7:
        st_ff_write(root, "ev/mod.json", "{\"id\":\"ev\",\"script\":\"race.lua\"}");
        st_ff_write(root, "ev/race.lua", k_ff_events_lua);
        break;
    case 8:
        st_ff_write(root, "b1/mod.json", "{\"id\":\"spin\",\"script\":\"race.lua\"}");
        st_ff_write(root, "b1/race.lua", "function on_tick(t) if t > 30 then while true do end end end\n");
        st_ff_write(root, "b2/mod.json", "{\"id\":\"swallow\",\"script\":\"race.lua\"}");
        st_ff_write(root, "b2/race.lua",
                    "function on_race_start() while true do pcall(function() while true do end end) end end\n");
        break;
    case 9:
        st_ff_write(root, "e1/mod.json", "{\"id\":\"boom\",\"script\":\"race.lua\"}");
        st_ff_write(root, "e1/race.lua", "function on_race_start() error('boom') end\n");
        st_ff_write(root, "e2/mod.json", "{\"id\":\"syntax\",\"script\":\"race.lua\"}");
        st_ff_write(root, "e2/race.lua", "function on_race_start( print('x') end\n");
        st_ff_write(root, "e3/mod.json", "{\"id\":\"fine\",\"script\":\"race.lua\",\"script_scope\":\"cosmetic\"}");
        st_ff_write(root, "e3/race.lua", "function on_race_start() hud_text('HELLO', 60) end\n"
                                         "function on_tick(t) if t == 60 then local ok = pcall(boost, 0, 120, 10) "
                                         "if ok then error('cosmetic boost allowed') end end end\n");
        break;
    case 10:
        st_ff_write(root, "det/mod.json", "{\"id\":\"det\",\"script\":\"race.lua\"}");
        st_ff_write(root, "det/race.lua", k_ff_det_lua);
        break;
    default: break;
    }
    td5_mods_reload();
    s_ff_fail = -1;                                   /* judged after the race (st_ff_verdict) */
}

static const TD5_ModInfo *st_ff_mod(const char *id)
{
    int i = st_ff_find(id);
    return i >= 0 ? td5_mods_get(i) : NULL;
}

/* After-race verdict of rows 7..10 (fills s_ff_fail / s_ff_note). */
static void st_ff_verdict(int check)
{
    const TD5_ModInfo *m;
    const char *ev = td5_script_dev_event_log();
    switch (check) {
    case 7:
        m = st_ff_mod("ev");
        if (!m || m->script_error[0]) FF_FAIL("events script off: %.80s", m ? m->script_error : "missing");
        if (!strstr(ev, "race_start;")) FF_FAIL("no race_start");
        if (!strstr(ev, "timer:1;")) FF_FAIL("no timer:1");
        if (!strstr(ev, "checkpoint:0,1;")) FF_FAIL("no checkpoint:0,1 (%.60s)", ev);
        if (!strstr(ev, "finish:0,")) FF_FAIL("no finish for slot 0");
        snprintf(s_ff_note, sizeof s_ff_note, "start+timer+cp+finish; position %s collision %s",
                 strstr(ev, "position:") ? "yes" : "none", strstr(ev, "collision:") ? "yes" : "none");
        s_ff_fail = 0;
        break;
    case 8:
        m = st_ff_mod("spin");
        if (!m || !strstr(m->script_error, "budget")) FF_FAIL("endless on_tick not stopped: %.60s", m ? m->script_error : "?");
        m = st_ff_mod("swallow");
        if (!m || !strstr(m->script_error, "budget")) FF_FAIL("pcall-swallow not stopped: %.60s", m ? m->script_error : "?");
        snprintf(s_ff_note, sizeof s_ff_note, "both stopped by the budget, race ran on");
        s_ff_fail = 0;
        break;
    case 9:
        m = st_ff_mod("boom");
        if (!m || !strstr(m->script_error, "boom")) FF_FAIL("runtime error not reported: %.60s", m ? m->script_error : "?");
        m = st_ff_mod("syntax");
        if (!m || !m->script_error[0]) FF_FAIL("syntax error not reported");
        m = st_ff_mod("fine");
        if (!m || m->script_error[0]) FF_FAIL("clean cosmetic script off: %.80s", m ? m->script_error : "missing");
        snprintf(s_ff_note, sizeof s_ff_note, "boom + syntax off with messages, cosmetic script live, boost refused");
        s_ff_fail = 0;
        break;
    case 10:
        m = st_ff_mod("det");
        if (!m) FF_FAIL("det mod missing");
        if (m->script_error[0]) FF_FAIL("det script off: %.80s", m->script_error);
        snprintf(s_ff_note, sizeof s_ff_note, "script ran clean (compare the tick hash: 3 runs + TD5RE_SCRIPTS=0 = master r1)");
        s_ff_fail = 0;
        break;
    default: break;
    }
}

static void st_ff_arm(int check)
{
    char root[64], env[128];
    snprintf(root, sizeof root, "log/selftest_mods/%d", check);
    st_ff_rmtree(root);                               /* every run starts from the same fixture */
    st_ff_mkdirs(root);
    snprintf(env, sizeof env, "TD5RE_MODS_DIR=%s", root);
    _putenv(env);
    s_ff_armed = 1;
    s_ff_fail = -1;
    s_ff_note[0] = '\0';
    switch (check) {
    case 1: st_ff_order(root); break;
    case 2: st_ff_override(root); break;
    case 3: st_ff_broken(root); break;
    case 4: st_ff_escape(root); break;
    case 5: st_ff_disabled(root); break;
    case 6: st_ff_sandbox(); break;                                   /* [round F FF item 2] */
    case 7: case 8: case 9: case 10: st_ff_scripts_fixture(root, check); break;
    default: break;
    }
    TD5_LOG_I(LOG_TAG, "ff mods row %d: %s %s", check, s_ff_fail == 0 ? "PASS" : "FAIL", s_ff_note);
}

static void st_ff_disarm(void)
{
    if (!s_ff_armed) return;
    s_ff_armed = 0;
    _putenv("TD5RE_MODS_DIR=");
    _putenv("TD5RE_MODS=");
    td5_mods_reload();                                /* back to the real mods/ folder */
    td5_i18n_set_language(td5_i18n_language());       /* drop a fixture's en.txt / catalog lines */
}

/* [round I IA2] The process environment's TD5RE_* set, as it was when the suite armed (the launch knobs + the suite's
 * own boot settings). Restored at every row and screen step: a game-side _putenv (the AUTO TRACK options screen's
 * preview pins TD5RE_AUTOTRACK_SEED for the next race, by design) leaked into every later row before round I
 * (integ I: 12 auto-track rows raced seed 1523230718). */
static unsigned s_tg_want_seed;   /* [round I IA2] 0 = not an auto-track row with a pinned seed */
#define ST_ENV_MAX 128
static char *s_env_snap[ST_ENV_MAX];
static int   s_env_n = -1;
static void st_env_snapshot(void)
{
    int i;
    s_env_n = 0;
    for (i = 0; _environ && _environ[i] && s_env_n < ST_ENV_MAX; i++)
        if (!strncmp(_environ[i], "TD5RE_", 6)) s_env_snap[s_env_n++] = _strdup(_environ[i]);
    TD5_LOG_I(LOG_TAG, "env: %d TD5RE_* variable(s) kept as the suite's environment", s_env_n);
}
static const char *st_env_launch(const char *name)   /* the suite-start value of a TD5RE_* variable, NULL = unset */
{
    const size_t n = strlen(name);
    int i;
    for (i = 0; i < s_env_n; i++)
        if (!strncmp(s_env_snap[i], name, n) && s_env_snap[i][n] == '=') return s_env_snap[i] + n + 1;
    return NULL;
}
static void st_env_restore(void)
{
    char *cur[512];
    int i, j, nc = 0, dropped = 0;
    if (s_env_n < 0) return;
    if (!td5_env_int("TD5RE_SELFTEST_ENV_RESTORE", 1, 0, 1)) return;   /* DEV control: 0 = the old leak */
    for (i = 0; _environ && _environ[i] && nc < 512; i++)
        if (!strncmp(_environ[i], "TD5RE_", 6)) cur[nc++] = _strdup(_environ[i]);
    for (i = 0; i < nc; i++) {   /* set now but not at the start, or set to another value: back to the start state */
        const char *eq = strchr(cur[i], '=');
        char name[128];
        const char *want;
        size_t ln = eq ? (size_t)(eq - cur[i]) : strlen(cur[i]);
        if (ln >= sizeof name) ln = sizeof name - 1;
        memcpy(name, cur[i], ln); name[ln] = 0;
        want = st_env_launch(name);
        if (!want) {
            char kv[140];
            snprintf(kv, sizeof kv, "%s=", name);
            _putenv(kv);
            if (dropped++ < 4) TD5_LOG_I(LOG_TAG, "env: dropped %s (set during the suite)", cur[i]);
        } else if (!eq || strcmp(eq + 1, want) != 0) {
            for (j = 0; j < s_env_n; j++)
                if (!strncmp(s_env_snap[j], name, ln) && s_env_snap[j][ln] == '=') { _putenv(s_env_snap[j]); break; }
        }
        free(cur[i]);
    }
    for (j = 0; j < s_env_n; j++) {   /* unset since the start: put back */
        const char *eq = strchr(s_env_snap[j], '=');
        char name[128];
        size_t ln = eq ? (size_t)(eq - s_env_snap[j]) : 0;
        if (!ln || ln >= sizeof name) continue;
        memcpy(name, s_env_snap[j], ln); name[ln] = 0;
        if (!getenv(name)) _putenv(s_env_snap[j]);
    }
}

static void st_reset_scenario_fields(void)
{
    st_env_restore();                                   /* [round I IA2] no game-side putenv survives a row */
    st_probe_disarm();                                  /* [round I IA item 8] */
    st_ia_disarm();                                     /* [round I IA item 9] */
    st_ff_disarm();                                     /* [round F FF] mods fixture -> real mods/ */
    st_yi_disarm();                                     /* [round Y YI] */
    st_fc5_restore();                                   /* [round F FC item 5] */
    st_gd_restore();                                    /* [round G GD] */
    if (s_fc3_pool_set) { _putenv("TD5RE_RT_BLAS_POOL="); s_fc3_pool_set = 0; }   /* [round F FC] */
    td5_weather_dev_force_scope(-1);   /* [round G GC item 2] the g2 rows force the rain scope for themselves */
    g_td5.ini.default_car       = s_base.car;
    g_td5.ini.default_game_type = s_base.game_type;
    g_td5.ini.default_reverse   = 0;
    g_td5.ini.traffic           = s_base.traffic;
    g_td5.ini.cops              = s_base.cops;
    g_td5.ini.laps              = s_base.laps;
    g_td5.ini.default_opponents = s_base.opponents;
    g_td5.ini.default_players   = s_base.players;
    g_td5.ini.spectate_screens  = s_base.spectate;
    g_td5.ini.player_is_ai      = s_base.player_is_ai;
    g_td5.ini.auto_throttle     = s_base.auto_throttle;
    g_td5.ini.car_damage_toughness = 3;                 /* [round F FD wrecks] fdw2-4 lift it to 1: back to the suite's OFF */
    g_td5.ini.car_damage_bar       = 1;
    st_drive_disarm();                                  /* [R1026 K] human-drive row knobs */
    st_roam_disarm();                                   /* [roam F2-D] drop an armed / running roam session */
    td5_police_test_disarm();                           /* [round H HH] */
    td5_ib_test_disarm();                               /* [round I IB] */
    g_td5.ini.trace_fast_forward = s_base.fast_forward;
    /* [NEW SUITE] Only-sometimes-set overrides must not leak into the next row. */
    g_td5.ini.start_span_offset  = 0;
    g_td5.ini.dbg_end_checkpoint = 0;
    g_td5.ini.default_paint      = -1;
    g_td5.ini.td6_paint_color    = -1;
    g_td5.ini.td6_paint_color2   = -1;
    g_td5.ini.td6_paint_pattern  = 0;
    g_td5.ini.paint_active       = s_base_paint_active;   /* [round I IA item 5] */
    g_td5.ini.mp_mode            = -1;
    g_td5.ini.mp_ai_players      = 0;
    g_td5.ini.lighting_quality   = 0;   /* [CHUNK 8] back to the suite's LOW default */
    td5_rt_set_quality(0);
    /* [CHAOS CO-OP 2026-09-30] Disarm the mode completely between rows. Three
     * things have to go, or a chaos row would leak into every row after it:
     *   1. the env knobs — the fake-seats block re-reads them at EVERY race init
     *      (_putenv with an empty value, not SetEnvironmentVariableA: the knobs
     *      are read through getenv, which sees the CRT's copy of the
     *      environment, and only _putenv updates that one);
     *   2. the committed seat table — td5_chaos_active() keys off a LEGAL
     *      seat_count, so clearing the config alone already makes the mode inert;
     *   3. mp_mode_config.mode — nothing else resets it: the AutoRace MP
     *      override only writes it when ini.mp_mode >= 0, which is -1 here. */
    _putenv("TD5RE_CHAOS_FAKE_SEATS=");
    {   /* [round Z ZC] zc-line-forced-tokyo + the Newcastle control set it per row. [round G GA] Put back the value the
         * suite was LAUNCHED with instead of clearing it, so TD5RE_AI_SMART_LINE_TRACKS=all on the command line reaches
         * every row (it was silently wiped before the first race). */
        static int s_lt_saved = 0;
        static char s_lt_launch[256];
        char buf[300];
        if (!s_lt_saved) {
            const char *e = getenv("TD5RE_AI_SMART_LINE_TRACKS");
            snprintf(s_lt_launch, sizeof s_lt_launch, "%s", e ? e : "");
            s_lt_saved = 1;
        }
        snprintf(buf, sizeof buf, "TD5RE_AI_SMART_LINE_TRACKS=%s", s_lt_launch);
        _putenv(buf);
    }
    _putenv("TD5RE_CHAOS_TRIGGER=");
    _putenv("TD5RE_CHAOS_PERIOD=");
    if (s_x12_drag_extra_set) { _putenv("TD5RE_DRAG_EXTRA="); s_x12_drag_extra_set = 0; }   /* [round X item 12] */
    _putenv("TD5RE_AUTORACE_LAPS_AFTER_CONFIG=");   /* [round TA] t3-laps-* */
    _putenv("TD5RE_AUTORACE_OPTS_AFTER_CONFIG=");   /* [round UB] u5-* */
    _putenv("TD5RE_AUTORACE_RANDOM=");              /* [round UB] u4-random-pick */
    _putenv("TD5RE_AUTORACE_COP_MASK=");            /* [round Y YE] ye3-infect-retarget */
    _putenv("TD5RE_AUTORACE_COP_INFECT=");
    _putenv("TD5RE_TD6_CP_TIMER=");                 /* [integ round Y] yh2-rome-finish */
    _putenv("TD5RE_RACE_WAIT_ALL_AI=");             /* [round Z ZF] zf1-td6-timer-budget-* */
    _putenv("TD5RE_ROAM_CIRCUIT_LAPS=");
    if (s_fd1_left_by_us) { _putenv("TD5RE_TG_NET_LEFT="); s_fd1_left_by_us = 0; }   /* [round F FD] */
    if (s_fd4_ra_by_us) { _putenv("TD5RE_TG_ROUNDABOUTS="); s_fd4_ra_by_us = 0; }    /* [round F FD feature 4] */
    if (s_fd5_dv_by_us) { _putenv("TD5RE_TG_DIVIDED="); s_fd5_dv_by_us = 0; }        /* [round F FD feature 5] */
    if (s_fd6_by_us & 1u) _putenv("TD5RE_AUTOTRACK_SEED=");                           /* [round F FD feature 6] */
    if (s_fd6_by_us & 2u) _putenv("TD5RE_TG_SETPIECES=");
    if (s_fd6_by_us & 4u) _putenv("TD5RE_TG_ARCH=");
    if (s_fd6_by_us & 8u) _putenv("TD5RE_AUTOTRACK_REUSE=");
    s_fd6_by_us = 0;
    if (s_fd3_by_us & 1u) _putenv("TD5RE_AUTOTRACK_SEED=");                           /* [round F FD feature 3] */
    if (s_fd3_by_us & 2u) _putenv("TD5RE_AUTOTRACK_REUSE=");
    s_fd3_by_us = 0;
    if (s_zc_mix_by_us) { _putenv("TD5RE_AI_BRANCH_RNG_MIX="); s_zc_mix_by_us = 0; }
    if (s_fd1_grid_by_us) { _putenv("TD5RE_GRID_MAIN_LANE="); s_fd1_grid_by_us = 0; }
    td5_chaos_commit_config(NULL);
    /* [MP DRAG LEAK FIX 2026-10-01] This used to reset mp_mode_config.mode for
     * CHAOS only, so EVERY other mode leaked into the following rows the same way
     * — most visibly DRAG: mp-drag-9p is the last mp_mode row in the matrix, so
     * every row after it (the chaos block) was still running with mode ==
     * TD5_MP_MODE_DRAG_RACE and therefore on the drag code path. Reset the mode
     * unconditionally: a row that wants one sets .mp_mode and re-arms it at
     * :1501, and the rows that deliberately leave .mp_mode unset (chaos) want
     * plain RACE. This is what makes the matrix cover "drag race, then a normal
     * race in the same session" at all. */
    g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;
}

/* ------------------------------------------------------------------------
 * [NEW SUITE 2026-08-07] Invariant damage checker
 *
 * The pass/fail gate for the deterministic matrix. Instead of hashing traces
 * (which every intentional physics/AI tuning change would break), we assert
 * per sim-tick that no actor entered an "irreparably damaged" state:
 *   - position teleported outside a sane world box (fall-through / garbage),
 *   - linear velocity or body speed blew up,
 *   - a car is stuck permanently airborne (launched off the map),
 *   - (moving depths only) the driven car made zero track progress.
 * A crash / GPU device-loss is already a hard FAIL via st_finish_row. Thresholds
 * are deliberately generous — catch catastrophic states, not marginal ones — and
 * env-tunable (TD5RE_SELFTEST_INV_*). World pos + velocities are 24.8 fixed
 * point, longitudinal_speed is 8.8; the caps are in those raw units. */
#define ST_INV_MAX_SLOTS 16
static struct {
    int  active, samples, worst;              /* worst = ST_PASS/WARN/FAIL */
    char desc[100];
    int  prog0[ST_INV_MAX_SLOTS];             /* first-sample progress per slot */
    int  progN[ST_INV_MAX_SLOTS];             /* latest progress per slot */
    int  seen[ST_INV_MAX_SLOTS];
    int  px[ST_INV_MAX_SLOTS], py[ST_INV_MAX_SLOTS], pz[ST_INV_MAX_SLOTS];
    int  haspos[ST_INV_MAX_SLOTS];            /* prev world_pos captured yet? */
    int  moving[ST_INV_MAX_SLOTS];            /* slot has started moving off the grid (arms the jump check) */
    unsigned tick[ST_INV_MAX_SLOTS];          /* [round I IA item 6] sim tick of the slot's last sample */
    /* [CHUNK 1 telemetry] per-scenario peaks — recorded even on PASS so we can
     * SEE severity of "cars fly / jump / don't stay on the road" that the
     * generous FAIL thresholds don't trip, and per-slot progress to spot an
     * AI that never accelerates / a car spawned off-track. */
    int       peak_air;                       /* max airborne RUN (any slot), see st_inv air below */
    int       air_base[ST_INV_MAX_SLOTS];    /* [integ round Z] counter when the slot was last seen grounded */
    int       air_last[ST_INV_MAX_SLOTS];    /* [integ round Z] counter at the previous sample */
    long long peak_speed;                     /* max |longitudinal_speed| raw (8.8) */
    long long peak_jump;                      /* max per-sample |pos delta| raw (24.8) */
    int       peak_jump_slot;                 /* [roam F8] which slot made it */
    int       peak_span;                      /* max driven-slot folded track span (drag-trim check) */
} s_inv;

/* [roam F2-D] state of the `roam` row being run. The drive's verdict is CAPTURED while the race
 * is still live (td5_roam_end at the race exit frees the provider's counters), then folded into
 * the row at teardown. */
static int  s_roam_row;           /* RaceScenario.roam of the running row, 0 = none */
static int  s_roam_captured;
static int  s_roam_status;
static char s_roam_note[120];

/* [roam F8] rows the sprint test drives (the rest are td5_roam_drive scripts) */
static int st_roam_is_sprint(int row) { return (row >= 3 && row <= 8) || row == 12 || row == 15 || (row >= 18 && row <= 23) || (row >= 27 && row <= 31); }   /* [round F FB item 4] 28..31 */   /* [round F FB] 27 = split-screen 3 km AI sprint */   /* [roam SB] 22/23 Berisso / Ensenada */   /* [roam RA] 18..21 split screen */  /* 7/8 = F9a circuits, 12 = F8 sprint+traffic, 15 = F9b partido (13/14 = F10 cops) */
static int st_roam_has_traffic(int row) { return row >= 10 && row <= 12; }  /* F8 rows renumbered 7/8/9 -> 10/11/12 at integ (F9a took 7/8) */
static int st_roam_is_cops(int row) { return row == 13 || row == 14 || row == 17 || row == 24 || row == 26; }   /* [round Y YK] 26 yk2-cop-turn-sight */   /* [round TB] 24 t6-cops-join-roam */   /* [roam F10] 13 full (traffic on), 14 smoke; [G1b] 17 roadblocks */
static int st_roam_is_ram(int row) { return row == 16; }   /* [roam F8e] */
static int st_roam_is_census(int row) { return row == 25; }   /* [round VD] v9-barrier-no-shortcut: no drive, a census */
static int  s_v9_ran, s_v9_status;
static char s_v9_note[120];

static void st_roam_arm(const RaceScenario *sc)
{
    g_td5.ini.auto_throttle = 0;                 /* slot 0 is a human: the scripted bits are the only input */
    g_td5.ini.player_is_ai  = 0;
    s_roam_row = sc->roam;
    s_roam_captured = 0;
    s_roam_status = ST_PASS;
    s_roam_note[0] = 0;
    /* [roam F8] traffic: the knob density in free roam, HIGH in the traffic sprint row, the setup's otherwise */
    td5_roam_traffic_force_density(-1);
    td5_roam_traffic_force_race_level(sc->roam == 12 || sc->roam == 29 ? 2 : -1);   /* [round F FB item 4] 29 = 9ai-load */
    /* [roam F10] free-roam patrols only in the cops rows: the other roam rows keep the drive they were written for */
    td5_roam_cops_dev_force(st_roam_is_cops(sc->roam) ? -1 : 0, -1);
    /* [roam F9b] the cops rows rebase the world every tile: their pursuits run across world-origin rebases */
    td5_roam_rebase_force_tiles(st_roam_is_cops(sc->roam) ? 1 : -1);
    {   /* [integ Q] DEV: the FREE ROAM setup's TRAFFIC (0 OFF / 1 LOW / 2 HIGH) and COPS rows for a roam row,
         * the prefs td5_fe_geo.c writes; unset = HIGH + ON, the setup's defaults. The forces above still win. */
        TD5_RoamFreePrefs fp;
        fp.traffic = td5_env_int("TD5RE_SELFTEST_ROAM_FREE_TRAFFIC", 2, 0, 2);
        fp.cops    = td5_env_int("TD5RE_SELFTEST_ROAM_FREE_COPS", 1, 0, 1);
        fp.weather = sc->wx_check ? 1 : 0;   /* [round F FB item 5] the rain rows */
        td5_weather_dev_force_grip(sc->wx_check == 2 ? 100 : -1);
        td5_roam_free_prefs_set(&fp);
    }
    if (st_roam_is_ram(sc->roam)) {
        /* [roam F8e] the ram test: no ambient traffic, no patrols; the placed traffic car is the only other actor */
        td5_roam_traffic_force_density(0);
        td5_roam_ram_test_arm();
        if (!td5_roam_selftest_arm(ST_ROAM_LAT, ST_ROAM_LON)) {
            s_roam_captured = 1;
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "roam: no roam tiles for la_plata_partido (RoamBuildTiles=casco)");
        }
        return;
    }
    if (st_roam_is_cops(sc->roam)) {
        /* [roam F10] the cops drive: the smoke row without ambient traffic, the full row with the knob density */
        if (sc->roam == 14 || sc->roam == 24 || sc->roam == 26) td5_roam_traffic_force_density(0);
        td5_roam_cops_test_arm(sc->roam == 13 ? TD5_RCOPS_FULL : sc->roam == 17 ? TD5_RCOPS_ROADBLOCK :
                               sc->roam == 24 ? TD5_RCOPS_JOIN : sc->roam == 26 ? TD5_RCOPS_TURN : TD5_RCOPS_SMOKE);
        if (!td5_roam_selftest_arm(ST_ROAM_LAT, ST_ROAM_LON)) {
            s_roam_captured = 1;
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "roam: no roam tiles for la_plata_partido (RoamBuildTiles=casco)");
        }
        return;
    }
    if (st_roam_is_sprint(sc->roam)) {
        /* [roam F6-B] sprint rows: spawn at the scripted route's START, the sprint test drives */
        double ll[8][2];
        const int mode = sc->roam == 4 ? TD5_RSPRINT_SMOKE : (sc->roam == 5 || (sc->roam >= 27 && sc->roam <= 30)) ? TD5_RSPRINT_FULL_AI
                       : (sc->roam == 6 || sc->roam == 12 || sc->roam == 18 || sc->roam == 20 || sc->roam == 31) ? TD5_RSPRINT_SMOKE_AI : sc->roam == 7 ? TD5_RCIRCUIT_FULL
                       : (sc->roam == 8 || sc->roam == 19 || sc->roam == 21) ? TD5_RCIRCUIT_SMOKE : sc->roam == 15 ? TD5_RSPRINT_PARTIDO_SHORT
                       : sc->roam == 22 ? TD5_RSPRINT_BERISSO : sc->roam == 23 ? TD5_RSPRINT_ENSENADA : TD5_RSPRINT_FULL;
        td5_roam_sprint_test_set_route_variant(sc->ge_check == 5 ? 1 : sc->ge_check == 6 ? 2 : 0);   /* [round G GE] */
        td5_roam_sprint_route_waypoints(mode, ll, 8);
        td5_roam_sprint_test_arm(mode);
        if (sc->ge_check == 2) td5_roam_sprint_test_set_menu_only_check(1);   /* [round G GE item 2] */
        if ((sc->roam >= 18 && sc->roam <= 21) || sc->roam == 27) td5_roam_sprint_test_set_humans(1 + sc->mp_ai_players);   /* [roam RA] [round F FB] 27 */
        if (sc->ve_check) td5_roam_sprint_test_set_natural_end(1);   /* [round VE] the normal race end at once */
        if (sc->ve_check == 15 && sc->roam == 12) td5_roam_sprint_test_set_cops(1);   /* [round F FB] the replay field row */
        if (sc->roam >= 28 && sc->roam <= 31) {   /* [round F FB item 4] 9 opponents (DEV TD5RE_SELFTEST_FB_OPP: the control) */
            td5_roam_sprint_test_set_opponents(sc->roam == 30 ? 0 : td5_env_int("TD5RE_SELFTEST_FB_OPP", 9, 0, TD5_ROAM_AI_MAX));
            if (sc->roam == 29) td5_roam_sprint_test_set_cops(1);
            if (sc->roam == 30) td5_roam_sprint_test_set_pins(32);   /* TD5_ROUTE_MAX_WP */
        }
        if (sc->cc_check) {   /* [round F FB item 3] city cop chase rows */
            if (sc->cc_check <= 2) td5_roam_sprint_test_set_cop_chase(1);
            td5_roam_race_dev_cc_params(sc->cc_check == 2 ? 5 : sc->cc_check == 3 ? 0 : -1, sc->cc_check == 2 ? 40 : sc->cc_check == 3 ? 0 : -1);
        } else {
            td5_roam_race_dev_cc_params(-1, -1);
        }
        if (sc->ve_check == 16 || sc->ve_check == 17) {   /* [round F FB item 2] time trial rows */
            td5_roam_sprint_test_set_time_trial(1);
            if (sc->ve_check == 16) td5_roam_race_dev_tt_reset(1);
            td5_roam_sprint_test_set_tt_traffic(sc->ge_check == 3 || sc->ge_check == 4 ? 1 : 0);   /* [round G GE item 3] */
        }
        if (!td5_roam_selftest_arm(ll[0][0], ll[0][1])) {
            s_roam_captured = 1;
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "roam: no roam tiles for la_plata_partido (RoamBuildTiles=casco)");
        }
        return;
    }
    if (st_roam_is_census(sc->roam)) {
        /* [round VD] the census needs a free-roam session (place, tiles, planner) but no drive */
        s_v9_ran = 0; s_v9_status = ST_FAIL; s_v9_note[0] = 0;
        if (!td5_roam_selftest_arm(ST_ROAM_LAT, ST_ROAM_LON)) {
            s_roam_captured = 1;
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "roam: no roam tiles for la_plata_partido (RoamBuildTiles=casco)");
        }
        return;
    }
    td5_roam_drive_arm(sc->roam == 2 ? TD5_RDRV_CORNERS : TD5_RDRV_ROUTE);
    if (sc->roam == 10 || sc->roam == 11)   /* [roam F8] the soak: a 2.4 km square round the spawn (F3-B soak) */
    {
        td5_roam_drive_set_tour(2400.0, td5_env_int("TD5RE_SELFTEST_ROAM_TRAFFIC_SECS", sc->roam == 10 ? 600 : 90, 30, 7200));
        td5_roam_drive_set_traffic(1);
    }
    td5_roam_traffic_force_seed(sc->hc_seed > 0 ? sc->hc_seed - 1 : -1);   /* [round H HC] */
    {   /* [roam QD] DEV: TD5RE_SELFTEST_ROAM_LATLON="lat,lon" moves the drive rows' spawn (a two-way outskirts soak) */
        double lat = ST_ROAM_LAT, lon = ST_ROAM_LON;
        const char *ll = getenv("TD5RE_SELFTEST_ROAM_LATLON");
        if (ll && sscanf(ll, "%lf,%lf", &lat, &lon) != 2) { lat = ST_ROAM_LAT; lon = ST_ROAM_LON; }
        if (sc->hc_seed > 0) { lat = ST_ROAM_MUSEO_LAT; lon = ST_ROAM_MUSEO_LON; }   /* [round H HC] the row pins its spawn */
        if (!td5_roam_selftest_arm(lat, lon)) {
            s_roam_captured = 1;
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "roam: no roam tiles for la_plata_partido (RoamBuildTiles=casco)");
        }
    }
}

static void st_roam_disarm(void)
{
    td5_roam_drive_disarm();
    td5_roam_sprint_test_disarm();    /* [roam F6-B] */
    td5_roam_cops_test_disarm();      /* [roam F10] */
    td5_roam_ram_test_disarm();       /* [roam F8e] */
    td5_roam_cops_dev_force(-1, -1);
    td5_roam_traffic_force_density(-1);       /* [roam F8] */
    td5_roam_traffic_force_race_level(-1);
    td5_roam_traffic_force_seed(-1);          /* [round H HC] */
    td5_roam_cancel();
    s_roam_row = 0;
}

static void st_roam_capture(void)
{
    if (s_roam_captured) return;
    s_roam_captured = 1;
    if (st_roam_is_census(s_roam_row)) {
        s_roam_status = s_v9_ran ? s_v9_status : ST_FAIL;
        snprintf(s_roam_note, sizeof s_roam_note, "%s", s_v9_ran ? s_v9_note : "census never ran (no live roam session)");
        return;
    }
    s_roam_status = st_roam_is_ram(s_roam_row) ? td5_roam_ram_test_verdict(s_roam_note, sizeof s_roam_note)
                  : st_roam_is_cops(s_roam_row) ? td5_roam_cops_test_verdict(s_roam_note, sizeof s_roam_note)
                  : st_roam_is_sprint(s_roam_row) ? td5_roam_sprint_test_verdict(s_roam_note, sizeof s_roam_note)
                                                  : td5_roam_drive_verdict(s_roam_note, sizeof s_roam_note);
    if (st_roam_has_traffic(s_roam_row)) {
        /* [roam F8] the traffic verdict first, the drive's / sprint's after it */
        char tn[120], dn[120];
        const int ts = td5_roam_traffic_verdict(tn, sizeof tn, s_roam_row == 12);
        size_t q;
        snprintf(dn, sizeof dn, "%s", s_roam_note);
        for (q = 0; dn[q]; q++) if (dn[q] == '|') dn[q] = '/';   /* the report is a markdown table */
        snprintf(s_roam_note, sizeof s_roam_note, "%.80s; %.37s", tn, dn);   /* [roam QD] the traffic note grew: vis + dir */
        if (ts > s_roam_status) s_roam_status = ts;
    }
    if (st_roam_is_cops(s_roam_row)) {
        /* [roam F9b] the cops rows run across world-origin rebases (threshold 1 tile): say how many, and none is a FAIL */
        TD5_RoamRebaseStats rb;
        char base[120];
        td5_roam_rebase_stats(&rb);
        snprintf(base, sizeof base, "%s", s_roam_note);
        snprintf(s_roam_note, sizeof s_roam_note, "%.100s rb %ld", base, rb.count);
        if (rb.count < 1 && s_roam_status < ST_FAIL && s_roam_row != 17 && s_roam_row != 24 && s_roam_row != 26) {   /* [round Y YK] 26: the player stands still */
            s_roam_status = ST_FAIL;
            snprintf(s_roam_note, sizeof s_roam_note, "%.100s NO REBASE", base);
        }
    }
    if (td5_env_int("TD5RE_SELFTEST_PLANT_ROAM_FAIL", 0, 0, 1)) {   /* [round I IA item 3] DEV control */
        s_roam_status = ST_FAIL;
        snprintf(s_roam_note, sizeof s_roam_note, "PLANTED roam FAIL (TD5RE_SELFTEST_PLANT_ROAM_FAIL)");
    }
}

/* [roam F6-B] the running roam row's script has ended itself */
static int st_roam_done(void)
{
    if (st_roam_is_census(s_roam_row)) {
        if (!s_v9_ran && td5_roam_active()) {
            s_v9_status = td5_roam_barriers_shortcut_selftest(s_v9_note, sizeof s_v9_note);
            s_v9_ran = 1;
        }
        return s_v9_ran;
    }
    if (st_roam_is_ram(s_roam_row)) return td5_roam_ram_test_done();
    if (st_roam_is_cops(s_roam_row)) return td5_roam_cops_test_done();
    return st_roam_is_sprint(s_roam_row) ? td5_roam_sprint_test_done() : td5_roam_drive_done();
}
/* s_inv_max_world = coarse overflow guard (only catches int32-range garbage);
 * s_inv_max_jump = the real teleport detector (per-sample position delta cap —
 * tracks legitimately sit far from origin, but a car never MOVES that far in the
 * few sim ticks between samples). */
static int s_inv_max_world, s_inv_max_jump, s_inv_max_vel, s_inv_max_speed, s_inv_max_air;
static int s_inv_air_row;   /* [round Z ZF] > 0 = this row's airborne limit (zf1 budget: a full TD6 race) */
/* WARN tier (display units): well below the FAIL caps, above normal peaks, so the
 * suite FLAGS misbehaving-but-not-catastrophic runs (cop-chase launches, the
 * FF=2x sim perturbation) instead of silently passing. */
static int s_inv_warn_speed, s_inv_warn_jump;

static void st_inv_flag(int level, const char *fmt, ...)
{
    va_list ap;
    if (level <= s_inv.worst) return;         /* keep the first/worst description */
    s_inv.worst = level;
    va_start(ap, fmt);
    vsnprintf(s_inv.desc, sizeof(s_inv.desc), fmt, ap);
    va_end(ap);
    TD5_LOG_W(LOG_TAG, "invariant: %s", s_inv.desc);
}

static long s_inv_roam_placed;        /* [roam F9a] see st_inv_sample */
static double s_inv_roam_step_max_m;
static int32_t s_inv_rb_x, s_inv_rb_z;    /* [roam F9b] the rebase totals the stored samples are in */
static unsigned s_inv_roam_tick;      /* sim tick of the previous sample: a frame can run several (8x rows) */
static long s_inv_roam_nohit, s_inv_roam_outside, s_inv_roam_tele;   /* the roam provider's own wheel / teleport counters */

static void st_inv_reset(void)
{
    s_inv_roam_step_max_m = 0.0;
    s_inv_roam_placed = td5_roam_placements();
    s_inv_roam_tick = (unsigned)g_td5.simulation_tick_counter;
    {   /* [roam F9b] the samples start in the current world frame */
        TD5_RoamRebaseStats rb;
        td5_roam_rebase_stats(&rb);
        s_inv_rb_x = rb.total_x; s_inv_rb_z = rb.total_z;
    }
    s_inv_roam_nohit = s_inv_roam_outside = s_inv_roam_tele = 0;
    memset(&s_inv, 0, sizeof(s_inv));
    s_inv.active = 1;
    s_inv.worst  = ST_PASS;
}

/* ------------------------------------------------------------------------
 * [CHAOS CO-OP 2026-10-01] PER-PANE "is my team car actually on screen?" check
 *
 * Why it exists: the chaos rows used to judge the mode purely on the invariant
 * checker plus the rotation counter. Both are blind to the thing a player sees
 * first — Mariano's report was "two panes, NO cars, each looking at empty
 * track". Every physics invariant can be green while a pane points its camera
 * at nothing, so assert the pane binding itself:
 *   1. pane v's camera target is actor slot v (team t drives racer slot t, the
 *      identity binding td5_chaos.h documents) and that slot is a live racer;
 *   2. the camera eye is within a sane chase distance of that car (a camera
 *      left at the origin / stuck on an unplaced actor blows this out by
 *      orders of magnitude, which is why the bound can be loose and still bite);
 *   3. the car's BODY was actually submitted in that pane
 *      (td5_render_actor_was_drawn) — the one signal that separates "the car is
 *      there but invisible" from "the camera is wrong".
 *
 * Sampled ONCE per race, ST_CHAOS_PANE_TICK racing ticks in, so the start
 * countdown's camera fly-in is over and the cars are still on the grid (no
 * legitimate reason for either pane to have lost its car yet).
 * ---------------------------------------------------------------------- */
#define ST_CHAOS_PANE_TICK 60        /* ~2 s of racing at 30 Hz */
/* Chase-distance ceiling in 24.8 world units.
 *
 * MEASURED, not guessed: on the chaos rows (Moscow, default chase preset,
 * tick 60) the solved eye sits cam_dist2 = 3.123e11 from the car, i.e. ~5.6e5
 * FP units (~2.2e3 in the float world units the debug overlay prints). The
 * ceiling below is ~5.4x that, so camera tuning cannot trip it; what it DOES
 * catch is a pane left on an unplaced actor or at the origin, which on a track
 * sitting ~1e7 from origin is off by ~two orders of magnitude in d2.
 *
 * It deliberately does NOT try to tell team car 0 from team car 1 — the two
 * sit closer together on the grid than the chase radius, so distance cannot
 * separate them. The `slot != v` test above is what covers mis-binding.
 * Override: TD5RE_SELFTEST_CHAOS_CAM_MAX. */
#define ST_CHAOS_CAM_MAX_DEFAULT 3000000

static int  s_chaos_pane_sampled;        /* 1 once this race has been judged */
static int  s_chaos_pane_status;         /* ST_PASS / ST_FAIL */
static char s_chaos_pane_note[96];

static void st_chaos_pane_reset(void)
{
    s_chaos_pane_sampled = 0;
    s_chaos_pane_status  = ST_PASS;
    s_chaos_pane_note[0] = '\0';
}

static void st_chaos_pane_sample(int racing_ticks)
{
    int views, v;
    long long cam_max;
    if (s_chaos_pane_sampled || racing_ticks < ST_CHAOS_PANE_TICK) return;
    s_chaos_pane_sampled = 1;

    cam_max = (long long)td5_env_int("TD5RE_SELFTEST_CHAOS_CAM_MAX",
                                     ST_CHAOS_CAM_MAX_DEFAULT, 1000, 100000000);
    views = g_td5.viewport_count;
    if (views < 1) views = 1;
    if (views > TD5_MAX_VIEWPORTS) views = TD5_MAX_VIEWPORTS;

    if (views != TD5_CHAOS_TEAMS) {
        s_chaos_pane_status = ST_FAIL;
        snprintf(s_chaos_pane_note, sizeof s_chaos_pane_note,
                 "chaos panes: %d viewports, expected %d", views, TD5_CHAOS_TEAMS);
        return;
    }

    for (v = 0; v < views; v++) {
        int slot = td5_game_get_player_slot(v);
        TD5_Actor *a;
        int eye[3] = { 0, 0, 0 }, mode = 0, locked = 0;
        long long dx, dy, dz, d2, lim2;
        int drawn;

        if (slot != v) {
            s_chaos_pane_status = ST_FAIL;
            snprintf(s_chaos_pane_note, sizeof s_chaos_pane_note,
                     "chaos pane %d targets actor %d, not its team car", v, slot);
            return;
        }
        a = td5_game_get_actor(slot);
        if (!a || td5_game_get_slot_state(slot) == 3) {
            s_chaos_pane_status = ST_FAIL;
            snprintf(s_chaos_pane_note, sizeof s_chaos_pane_note,
                     "chaos pane %d: team car slot %d is not a live racer", v, slot);
            return;
        }
        drawn = td5_render_actor_was_drawn(v, slot);
        td5_camera_get_tick_pose(v, eye, &mode, &locked);
        dx = (long long)eye[0] - a->world_pos.x;
        dy = (long long)eye[1] - a->world_pos.y;
        dz = (long long)eye[2] - a->world_pos.z;
        d2 = dx * dx + dy * dy + dz * dz;
        lim2 = cam_max * cam_max;
        TD5_LOG_I(LOG_TAG,
                  "chaos pane %d: slot=%d drawn=%d cam_dist2=%lld (limit %lld) "
                  "preset_mode=%d", v, slot, drawn, d2, lim2, mode);
        if (!drawn) {
            s_chaos_pane_status = ST_FAIL;
            snprintf(s_chaos_pane_note, sizeof s_chaos_pane_note,
                     "chaos pane %d drew NO car for team slot %d", v, slot);
            return;
        }
        if (d2 > lim2) {
            s_chaos_pane_status = ST_FAIL;
            snprintf(s_chaos_pane_note, sizeof s_chaos_pane_note,
                     "chaos pane %d cam_dist2=%lld > %lld from team car %d",
                     v, d2, lim2, slot);
            return;
        }
    }
}

/* ------------------------------------------------------------------------
 * [R1026 K] Human-drive rows: state + sampling + verdict
 * ---------------------------------------------------------------------- */
static int s_drive_peak;          /* peak slot-0 speed seen this race             */
static int s_drive_mode;          /* RaceScenario.human_drive of the running row  */
static int s_drive_plant_rel;     /* rel tick the mid-race orphan was planted, -1 */
static int s_drive_orphan_fail;   /* orphan still latched after the sweep window  */

static void st_drive_arm(const RaceScenario *sc)
{
    g_td5.ini.auto_throttle = 0;                 /* the decode must run for real */
    _putenv("TD5RE_FAKE_PAD=1");                 /* re-encode as a pad-shaped word */
    td5_input_selftest_set_drive_bits((uint32_t)TD5_INPUT_THROTTLE);
    s_drive_peak = 0;
    s_drive_mode = sc->human_drive;
    s_drive_plant_rel = -1;
    s_drive_orphan_fail = 0;
    if (sc->human_drive == 2)
        td5_ai_dev_plant_encounter(0);           /* stale latch from "the previous race" */
}

static void st_drive_disarm(void)
{
    td5_input_selftest_set_drive_bits(0);
    _putenv("TD5RE_FAKE_PAD=");
    s_drive_mode = 0;
}

static void st_drive_sample(int rel)
{
    TD5_Actor *a = td5_game_get_actor(0);
    int spd;
    if (!a) return;
    spd = (int)(a->longitudinal_speed >> 8);
    if (spd < 0) spd = -spd;
    if (spd > s_drive_peak) s_drive_peak = spd;
    if (s_drive_mode == 3) {
        if (s_drive_plant_rel < 0 && rel >= 150 && s_drive_peak >= ST_DRIVE_MIN_SPEED) {
            td5_ai_dev_plant_encounter(0);
            s_drive_plant_rel = rel;
        } else if (s_drive_plant_rel >= 0 && rel >= s_drive_plant_rel + 4 &&
                   td5_ai_is_encounter_active(0)) {
            s_drive_orphan_fail = 1;
        }
    }
}

/* Returns ST_PASS/ST_FAIL; `note` receives the verdict text. */
static int st_drive_result(char *note, size_t n)
{
    if (s_drive_peak < ST_DRIVE_MIN_SPEED) {
        snprintf(note, n, "human drive: car never accelerated (peak %d < %d) "
                 "-- throttle dead", s_drive_peak, ST_DRIVE_MIN_SPEED);
        return ST_FAIL;
    }
    if (s_drive_mode == 3 && s_drive_plant_rel < 0) {
        snprintf(note, n, "human drive: orphan latch never planted (peak %d)", s_drive_peak);
        return ST_FAIL;
    }
    if (s_drive_orphan_fail) {
        snprintf(note, n, "human drive: orphan pull-over latch survived 4 ticks");
        return ST_FAIL;
    }
    snprintf(note, n, "human drive peak=%d mode=%d", s_drive_peak, s_drive_mode);
    return ST_PASS;
}

/* [roam F9a] the generic checker's jump metric is span/strip shaped: a roam row's cars are put on a grid (and the
 * opponents parked / unparked) with td5_roam_place_actor, which read as 24 m "jumps" (peak jump 10514 / 14490 WARNs on
 * the AI rows). In a roam row the step metric restarts after every placement and is reported in metres. */
/* [round Z ZB] a slot the row parks on purpose (zb2-wreck-retire: the human on the grid): not a "no progress" car */
static int s_inv_parked_slot = -1;

static void st_inv_forget_slot(int slot)
{
    if (slot < 0 || slot >= ST_INV_MAX_SLOTS) return;
    s_inv.haspos[slot] = 0;
    s_inv.moving[slot] = 0;
}

static void st_inv_sample(void)
{
    int n, slot;
    if (!s_inv.active) return;
    if (s_roam_row && td5_roam_placements() != s_inv_roam_placed) {
        int q;
        s_inv_roam_placed = td5_roam_placements();
        for (q = 0; q < ST_INV_MAX_SLOTS; q++) { s_inv.haspos[q] = 0; s_inv.moving[q] = 0; }
    }
    if (s_roam_row) {
        /* [roam F9b] a world-origin rebase moved every world position by a whole number of tiles: carry the previous
         * samples into the new frame, so the step / teleport check stays exact across it */
        TD5_RoamRebaseStats rb;
        td5_roam_rebase_stats(&rb);
        if (rb.total_x != s_inv_rb_x || rb.total_z != s_inv_rb_z) {
            const long long fx = (long long)(rb.total_x - s_inv_rb_x) * 256, fz = (long long)(rb.total_z - s_inv_rb_z) * 256;
            int q;
            for (q = 0; q < ST_INV_MAX_SLOTS; q++) {
                if (!s_inv.haspos[q]) continue;
                s_inv.px[q] = (int)((long long)s_inv.px[q] - fx);
                s_inv.pz[q] = (int)((long long)s_inv.pz[q] - fz);
            }
            s_inv_rb_x = rb.total_x; s_inv_rb_z = rb.total_z;
        }
    }
    n = td5_game_get_total_actor_count();
    if (n > ST_INV_MAX_SLOTS) n = ST_INV_MAX_SLOTS;
    {   /* [roam F8] a roam sprint start / end places the field (grid, run-out): a placement, not a jump */
        static int s_last_rrs = -1, s_last_moves = -1;
        const int rrs = s_roam_row ? td5_roam_race_state() : -1;
        const int mv = s_roam_row ? td5_roam_drive_soak_moves() : -1;     /* and the soak's own moves */
        if (rrs != s_last_rrs || mv != s_last_moves) {
            int q;
            for (q = 0; q < ST_INV_MAX_SLOTS; q++) { s_inv.haspos[q] = 0; s_inv.moving[q] = 0; }
            s_last_rrs = rrs;
            s_last_moves = mv;
        }
    }
    for (slot = 0; slot < n; slot++) {
        TD5_Actor *a;
        long long px, py, pz, vx, vy, vz;
        int prog;
        if (td5_game_get_slot_state(slot) == 3) continue;   /* empty grid slot */
        if (td5_roam_traffic_parked(slot) == 1) {           /* [roam F8] a parked traffic car: its next spawn is a placement */
            s_inv.haspos[slot] = 0;
            s_inv.moving[slot] = 0;
            continue;
        }
        a = td5_game_get_actor(slot);
        if (!a) continue;
        px = a->world_pos.x; py = a->world_pos.y; pz = a->world_pos.z;
        /* Coarse overflow guard (int32-range garbage only — tracks legitimately
         * sit far from origin, so this is intentionally huge). */
        if (llabs(px) > s_inv_max_world || llabs(py) > s_inv_max_world ||
            llabs(pz) > s_inv_max_world)
            st_inv_flag(ST_FAIL, "slot%d pos overflow (%lld,%lld,%lld)",
                        slot, px, py, pz);
        /* Arm the position-jump check only once the car is actually MOVING. The
         * opening frames sit stationary on the grid while the actor is placed
         * onto the track surface; that one-off spawn-placement transition is a
         * large |pos delta| whose magnitude is just the track's spawn elevation
         * (Newcastle ~21846, Moscow ~3174 render units) -- NOT a launch: the car
         * is at longitudinal_speed ~0. A genuine crest launch always happens at
         * speed, so gate peak_jump (and the teleport FAIL) on motion. This kills
         * the spurious "peak jump > 8000" WARN while still catching real launches
         * and mid-race teleports (once moving, it stays armed). prev world_pos is
         * still updated every frame, so the first post-arm delta is small. */
        if (!s_inv.moving[slot] &&
            llabs((long long)a->longitudinal_speed) > 0x800)   /* ~8 body units */
            s_inv.moving[slot] = 1;
        /* Teleport / fall-through: a car never MOVES more than s_inv_max_jump
         * between samples. First sample (and the pre-launch grid) just seeds prev. */
        if (s_inv.haspos[slot] && s_inv.moving[slot]) {
            long long dx = px - s_inv.px[slot];
            long long dy = py - s_inv.py[slot];
            long long dz = pz - s_inv.pz[slot];
            long long mj = llabs(dx);
            /* [round I IA item 6] per SIM TICK: a sample taken once per rendered frame (TD5RE_SELFTEST_TICK_SAMPLE=0)
             * saw a frame's worth of ticks as one jump, so rows lowered their fast-forward to dodge the WARN */
            const long long dtk = (long long)((unsigned)g_td5.simulation_tick_counter - s_inv.tick[slot]);
            if (llabs(dy) > mj) mj = llabs(dy);
            if (llabs(dz) > mj) mj = llabs(dz);
            if (dtk > 1) { mj /= dtk; dx /= dtk; dy /= dtk; dz /= dtk; }
            if (mj > s_inv.peak_jump) { s_inv.peak_jump = mj; s_inv.peak_jump_slot = slot; }
            if (s_roam_row) {
                /* metres per SIM tick: the sampler runs once per frame and the 8x rows run several ticks in one */
                unsigned dt = (unsigned)g_td5.simulation_tick_counter - s_inv_roam_tick;
                const double step = (double)mj / 256.0 / 430.0 / (double)(dt ? dt : 1u);
                if (step > s_inv_roam_step_max_m) s_inv_roam_step_max_m = step;
                if (step > 4.0)
                    TD5_LOG_W(LOG_TAG, "roam step %.1f m/tick slot %d tick %u (%u ticks since the last sample) race state %d speed %d",
                              step, slot, (unsigned)g_td5.simulation_tick_counter, dt, td5_roam_race_state(),
                              (int)(a->longitudinal_speed >> 8));
            }
            if (llabs(dx) > s_inv_max_jump || llabs(dy) > s_inv_max_jump ||
                llabs(dz) > s_inv_max_jump)
                st_inv_flag(ST_FAIL, "slot%d teleport dx=%lld dy=%lld dz=%lld",
                            slot, dx, dy, dz);
        }
        s_inv.px[slot] = (int)px; s_inv.py[slot] = (int)py; s_inv.pz[slot] = (int)pz;
        s_inv.tick[slot] = (unsigned)g_td5.simulation_tick_counter;   /* [round I IA item 6] */
        s_inv.haspos[slot] = 1;
        vx = a->linear_velocity_x; vy = a->linear_velocity_y; vz = a->linear_velocity_z;
        if (llabs(vx) > s_inv_max_vel || llabs(vy) > s_inv_max_vel ||
            llabs(vz) > s_inv_max_vel)
            st_inv_flag(ST_FAIL, "slot%d velocity blowup (%lld,%lld,%lld)",
                        slot, vx, vy, vz);
        { long long sp = llabs((long long)a->longitudinal_speed);
          if (sp > s_inv.peak_speed) s_inv.peak_speed = sp; }
        if (llabs((long long)a->longitudinal_speed) > s_inv_max_speed)
            st_inv_flag(ST_FAIL, "slot%d speed insane %d", slot, a->longitudinal_speed);
        {   /* [integ round Z] airborne_frame_counter (+0x360) only ever counts up (the engine never
             * resets it, td5_physics_suspension.c), so it is the race's TOTAL airborne time: a long race
             * with ordinary jumps passed 450 and failed as "launched" (auto track seeds 11/22/33/99991
             * once they reach the finish, full TD6 races). The check is about ONE launch: the counter's
             * growth since the slot was last seen with it standing still (= wheels down between two
             * samples). TD5RE_SELFTEST_AIR_TOTAL=1 = the old total. */
            static int s_air_total = -1;
            int c = (int)a->airborne_frame_counter, run;
            if (s_air_total < 0) s_air_total = td5_env_flag_off("TD5RE_SELFTEST_AIR_TOTAL");
            if (!s_inv.seen[slot] || c < s_inv.air_last[slot]) s_inv.air_base[slot] = c;
            else if (c == s_inv.air_last[slot]) s_inv.air_base[slot] = c;
            s_inv.air_last[slot] = c;
            run = s_air_total ? c : c - s_inv.air_base[slot];
            if (run > s_inv.peak_air) s_inv.peak_air = run;
            if (run > (s_inv_air_row > 0 ? s_inv_air_row : s_inv_max_air))
                st_inv_flag(ST_FAIL, "slot%d airborne %d frames (launched)", slot, run);
        }
        prog = td5_game_get_slot_progress(slot);
        if (!s_inv.seen[slot]) { s_inv.seen[slot] = 1; s_inv.prog0[slot] = prog; }
        s_inv.progN[slot] = prog;
    }
    if (s_roam_row) {
        TD5_RoamPhysStats rps;
        s_inv_roam_tick = (unsigned)g_td5.simulation_tick_counter;
        td5_roam_physics_stats(&rps);
        s_inv_roam_nohit = rps.nohit_wheels; s_inv_roam_outside = rps.outside_wheels; s_inv_roam_tele = rps.teleports;
    }
    { int s0 = td5_game_get_slot_span(0);   /* driven-slot span (drag-trim check) */
      if (s0 > s_inv.peak_span) s_inv.peak_span = s0; }
    s_inv.samples++;
}

/* Fold the invariant verdict into (status,note) at race teardown. For moving
 * depths, add a conservative "driven car never progressed" stuck WARN. */
static int st_inv_result(char *note, size_t nsz)
{
    int status = s_inv.active ? s_inv.worst : ST_PASS;
    int i, moved = 0, active = 0, stuck = 0;
    char tele[84];
    for (i = 0; i < ST_INV_MAX_SLOTS; i++) {
        if (!s_inv.seen[i]) continue;
        active++;
        if (s_inv.progN[i] != s_inv.prog0[i]) moved++;
        else if (!td5_game_slot_is_finished(i) && i != s_inv_parked_slot) stuck++;
    }
    /* Moving depths: a racing car that never advanced is a stuck / no-accel /
     * spawned-off-track signal (catches AI-not-accelerating + off-track spawn).
     * WARN not FAIL — a legitimately-last car can crawl — so it never masks a
     * real DAMAGE verdict. */
    /* [round I IA item 6] FAIL, not WARN: every row that reaches here at a moving depth needs its cars to move, and a
     * crawling last car still gains progress; on master (247 rows) the WARN never fired, so nothing relies on it */
    if (s_inv.active && status < ST_FAIL && s_inv.samples >= 30 && stuck > 0 && !s_roam_row) {
        status = ST_FAIL;
        snprintf(s_inv.desc, sizeof(s_inv.desc), "%d/%d slots no progress", stuck, active);
    }
    /* Above-normal (but not catastrophic) speed / position-jump -> WARN. Catches
     * cars launching in cop chase + the FF=2x sim perturbation. */
    if (s_inv.active && status < ST_WARN && (s_inv.peak_speed >> 8) > s_inv_warn_speed) {
        status = ST_WARN;
        snprintf(s_inv.desc, sizeof(s_inv.desc), "peak speed %lld > %d",
                 (long long)(s_inv.peak_speed >> 8), s_inv_warn_speed);
    }
    /* [roam F9a] a roam row is judged on metres per tick (a car at 200 km/h moves 1.9 m): WARN past 6 m */
    if (s_inv.active && s_roam_row && status < ST_WARN && s_inv_roam_step_max_m > 6.0) {
        status = ST_WARN;
        snprintf(s_inv.desc, sizeof(s_inv.desc), "roam step %.1f m/tick", s_inv_roam_step_max_m);
    } else if (s_inv.active && !s_roam_row && status < ST_WARN && (s_inv.peak_jump >> 8) > s_inv_warn_jump) {
        status = ST_WARN;
        snprintf(s_inv.desc, sizeof(s_inv.desc), "peak jump %lld > %d (slot %d)",
                 (long long)(s_inv.peak_jump >> 8), s_inv_warn_jump, s_inv.peak_jump_slot);
    }
    /* Telemetry, recorded even on PASS: peak airborne frames, peak body speed
     * and peak per-tick position jump (both truncated 24.8/8.8 -> display), and
     * how many active cars actually moved. This quantifies "cars fly/jump" the
     * generous FAIL thresholds don't trip. */
    if (s_roam_row)
        snprintf(tele, sizeof(tele), "roam step=%ucm/t spd=%hu nohit=%hu out=%hu tele=%hu",
                 (unsigned)(s_inv_roam_step_max_m * 100.0) & 0xFFFFu, (unsigned short)(s_inv.peak_speed >> 8),
                 (unsigned short)s_inv_roam_nohit, (unsigned short)s_inv_roam_outside, (unsigned short)s_inv_roam_tele);
    else
        snprintf(tele, sizeof(tele), "air=%d spd=%lld jmp=%lld prog=%d/%d span=%d",
                 s_inv.peak_air, (long long)(s_inv.peak_speed >> 8),
                 (long long)(s_inv.peak_jump >> 8), moved, active, s_inv.peak_span);
    TD5_LOG_I(LOG_TAG, "inv peaks: air %d spd %lld jmp %lld (fail limits %d / %d / %d) roam %d", s_inv.peak_air,
              (long long)(s_inv.peak_speed >> 8), (long long)(s_inv.peak_jump >> 8), s_inv_max_air, s_inv_max_speed >> 8,
              s_inv_max_jump >> 8, s_roam_row);   /* [round I IA item 6] the measure behind the limits */
    if (status == ST_PASS)
        snprintf(note, nsz, "ok (%d samp) %s", s_inv.samples, tele);
    else
        /* desc is capped so desc + " [" + tele + "]" provably fits note[120] —
         * every desc we emit above is well under 30 chars. */
        snprintf(note, nsz, "%.30s [%s]", s_inv.desc, tele);
    s_inv.active = 0;
    return status;
}

/* Depth -> sim-tick budget for a non-natural-finish scenario. */
static int st_depth_ticks(int depth)
{
    switch (depth) {
    case ST_DEPTH_COUNTDOWN:
        return td5_env_int("TD5RE_SELFTEST_COUNTDOWN_TICKS", 120, 30, 4000);
    case ST_DEPTH_RUN_5S:
        return td5_env_int("TD5RE_SELFTEST_RUN5S_TICKS", 300, 60, 8000);
    case ST_DEPTH_RUN_100S:
        return td5_env_int("TD5RE_SELFTEST_RUN100S_TICKS", 3000, 600, 20000);
    case ST_DEPTH_RUN_20S:   /* [CHAOS CO-OP] see the enum comment for the 600 */
        return td5_env_int("TD5RE_SELFTEST_RUN20S_TICKS", 600, 300, 8000);
    case ST_DEPTH_ROAM:           /* [roam F2-D] a leash above the drive's own 300 s cap */
        return td5_env_int("TD5RE_SELFTEST_ROAM_TICKS", 14000, 3000, 100000);
    case ST_DEPTH_ROAM_CORNERS:
        return td5_env_int("TD5RE_SELFTEST_ROAM_CORNER_TICKS", 150000, 10000, 1000000);
    case ST_DEPTH_ROAM_SOAK:      /* [roam F8] above the soak's own 600 s + rest */
        return td5_env_int("TD5RE_SELFTEST_ROAM_SOAK_TICKS", 24000, 3000, 300000);
    case ST_DEPTH_ROAM_SPRINT:    /* [roam F6-B] above the sprint's own 480 s (smoke 150 s) cap */
        return td5_env_int("TD5RE_SELFTEST_ROAM_SPRINT_TICKS", 16000, 3000, 100000);
    case ST_DEPTH_ROAM_PARTIDO:   /* [roam F9b] above the drive's own length / 6.9 m/s + 120 s cap (~8 km) */
        return td5_env_int("TD5RE_SELFTEST_ROAM_PARTIDO_TICKS", 45000, 3000, 200000);
    default:
        return s_race_ticks;   /* RUN_FINISH uses natural_finish + long leash */
    }
}

/* The running leash of one race row (SS_RACE_WAIT_START arms it): tick budget at 30 Hz / ff plus countdown and
 * fade margins, natural finishes a long fixed one. */
static uint32_t st_row_run_leash_ms(const RaceScenario *sc, float ff)
{
    return (sc->natural_finish ? 300000u
                               : (uint32_t)((float)st_depth_ticks(sc->depth) / 30.0f / ff) * 1000u + 90000u)
           * (uint32_t)td5_env_int("TD5RE_SELFTEST_LEASH_X", 1, 1, 20);   /* [F8c] slow-frame runs (vsync, monitors off) */
}

/* [integ roamS] the most one row may take before its own watchdogs fail it: launch 8 s + start 60 s + the running
 * leash + exit 30 s + post-menu 30 s. The suite deadline is the sum of these over the rows it runs, so it is only
 * the backstop for a broken step watchdog and never cuts a row that is still inside its own leash (at 900 s fixed
 * it cut roam-partido, ovr-edinburgh-finish and rt-sydney once the roam rows grew). */
static uint32_t st_row_max_ms(const RaceScenario *sc)
{
    return 8000u + 60000u + st_row_run_leash_ms(sc, sc->ff > 0 ? (float)sc->ff : s_ff) + 30000u + 30000u;
}

/* ------------------------------------------------------------------------
 * [NEW SUITE 2026-08-07] Auto-isolate on damage
 *
 * A packed combo row varies many options at once, so a DAMAGE verdict doesn't
 * say WHICH option broke it. When a MAIN row trips a damage invariant, we
 * enqueue single-axis isolation variants — the baseline (k_races[0]) with just
 * one of the failed row's differing knobs applied — plus one "geometry" variant
 * (baseline options on the failed track/car). These run AFTER the main pass; the
 * one(s) that also FAIL name the culprit. Isolation rows never spawn more
 * isolation (no recursion). Bounded by ST_MAX_ISO. */
#define ST_MAX_ISO ST_ISO_ROWS   /* [round I IA item 1] the report counts this queue */
static RaceScenario s_iso[ST_MAX_ISO];
static char         s_iso_name[ST_MAX_ISO][48];
static int          s_iso_count;

/* [roam F8] DEV: TD5RE_SELFTEST_ROWS="name,name" runs only those race rows (no screens) */
static int s_row_map[ST_RACE_COUNT];
static int s_row_map_on;
/* [round X item 3] non-empty when a row filter matched nothing: the suite
 * then writes a single FAIL row and exits 1 instead of indexing an empty
 * row list (st_race_at(0) fell through to an unset s_iso[0], name NULL). */
static char s_no_rows_why[160];
static char s_table_err[400];   /* [round I IA item 2] boot row-table errors */

static const RaceScenario *st_race_at(int step)
{
    if (step < s_n_races) return &k_races[s_row_map_on ? s_row_map[step] : step];
    return &s_iso[step - s_n_races];
}

static void st_iso_push(const RaceScenario *v, const char *bad, const char *axis)
{
    if (s_iso_count >= ST_MAX_ISO) return;
    snprintf(s_iso_name[s_iso_count], sizeof(s_iso_name[0]), "iso-%.18s-%s", bad, axis);
    s_iso[s_iso_count] = *v;
    s_iso[s_iso_count].name  = s_iso_name[s_iso_count];
    s_iso[s_iso_count].depth = ST_DEPTH_RUN_5S;   /* need motion to reproduce damage */
    if (!getenv("TD5RE_SELFTEST_TIMEOUT_S")) s_suite_deadline_ms += st_row_max_ms(&s_iso[s_iso_count]);   /* [integ roamS] */
    s_iso_count++;
}

/* Enqueue single-axis isolation variants for a failed MAIN row. */
static void st_enqueue_isolation(const RaceScenario *bad)
{
    const RaceScenario base = k_races[0];   /* R1 baseline-min (all-min) */
    RaceScenario v;
    /* geometry: baseline options on the failed track/car/mode/direction */
    v = base;
    v.track = bad->track; v.car = bad->car; v.game_type = bad->game_type;
    v.reverse = bad->reverse;
    st_iso_push(&v, bad->name, "geometry");
    /* one variant per differing toggle */
    #define ISO_AXIS(field, label) do { \
        if (bad->field != base.field) { v = base; v.field = bad->field; \
            st_iso_push(&v, bad->name, label); } } while (0)
    ISO_AXIS(traffic,           "traffic");
    ISO_AXIS(difficulty,        "diff");
    ISO_AXIS(checkpoint_timers, "timers");
    ISO_AXIS(car_damage,        "dmg");
    ISO_AXIS(lane_assist,       "lane");
    ISO_AXIS(auto_gearbox,      "gbx");
    ISO_AXIS(opponents,         "opp");
    ISO_AXIS(reverse,           "rev");
    #undef ISO_AXIS
    TD5_LOG_I(LOG_TAG, "auto-isolate: %s DAMAGE -> queued %d isolation variants",
              bad->name, s_iso_count);
}

static void st_apply_scenario(const RaceScenario *sc)
{
    st_reset_scenario_fields();
    g_td5.ini.default_track   = sc->track;
    g_td5.ini.default_reverse = (sc->reverse > 0 && !st_skip_apply("rev")) ? 1 : 0;
    if (sc->car        >= 0) g_td5.ini.default_car       = sc->car;
    if (sc->traffic    >= 0) g_td5.ini.traffic           = sc->traffic;
    /* [round F FD] DEV: the fd1 rows' traffic level for an A/B (TD5RE_SELFTEST_FD1_TRAFFIC=0..4) */
    if ((sc->u_check == 501 || sc->u_check == 502) && getenv("TD5RE_SELFTEST_FD1_TRAFFIC"))
        g_td5.ini.traffic = td5_env_int("TD5RE_SELFTEST_FD1_TRAFFIC", sc->traffic, 0, 4);
    /* [NEW SUITE] cops + laps are NOT applied per row: rows omit them (=0),
     * which would otherwise force police OFF / 0 laps. Police is a suite
     * constant pinned ON at boot; laps stays at the track's base value. */
    if (sc->opponents  >= -1) g_td5.ini.default_opponents = sc->opponents;
    if (sc->spectate   >= 0) g_td5.ini.spectate_screens  = sc->spectate;
    /* Local-human count, and the pane state it implies. split_screen_mode is
     * RUNTIME state the frontend normally owns, so it survives a race and would
     * otherwise leak into whatever scenario ran next -- the same hazard that
     * forced race-spectate3 to be pinned last. Forcing it here makes every
     * scenario start from a known pane layout, so table ORDER stops mattering
     * for this knob. */
    if (sc->players >= 2) {
        g_td5.ini.default_players = sc->players;
    } else {
        g_td5.ini.default_players = s_base.players;
        g_td5.split_screen_mode   = 0;
    }
    if (sc->player_is_ai >= 0) g_td5.ini.player_is_ai    = sc->player_is_ai;
    /* auto_throttle stays ON (boot pin, the synthetic slot-0 driver); rows omit
     * it so applying per-row would zero it. */
    s_inv_parked_slot = -1;
    if (sc->u_check >= 602 && sc->u_check <= 604) g_td5.ini.car_damage_toughness = 1;   /* [round F FD wrecks] the suite pins it OFF (= no damage) */
    if (sc->u_check == 403 || sc->u_check == 601 || sc->u_check == 603) {   /* 601: [round F FD wrecks] */   /* [round Z ZB] zb2-wreck-retire: slot 0 parked on the grid */
        g_td5.ini.auto_throttle = 0;
        s_inv_parked_slot = 0;
    }
    /* [NEW SUITE] per-scenario option overrides (>=0 = apply, else keep base). */
    if (sc->game_type         >= 0 && !st_skip_apply("gt")) g_td5.ini.default_game_type = sc->game_type;
    if (sc->difficulty        >= 0) g_td5.ini.difficulty        = sc->difficulty;
    /* [round F FD] DEV: the fd1 rows' difficulty for an A/B (TD5RE_SELFTEST_FD1_DIFF=0..2) */
    if ((sc->u_check == 501 || sc->u_check == 502) && getenv("TD5RE_SELFTEST_FD1_DIFF"))
        g_td5.ini.difficulty = td5_env_int("TD5RE_SELFTEST_FD1_DIFF", sc->difficulty, 0, 2);
    if (sc->checkpoint_timers >= 0) g_td5.ini.checkpoint_timers = sc->checkpoint_timers;
    if (sc->car_damage        >= 0) g_td5.ini.car_damage        = sc->car_damage;
    if (sc->lane_assist       >= 0 && !st_skip_apply("lane")) g_td5.ini.lane_assist       = sc->lane_assist;
    if (sc->auto_gearbox      >= 0) td5_frontend_set_default_manual(sc->auto_gearbox ? 0 : 1);
    memset(&s_rb, 0, sizeof s_rb);                     /* [round I IA item 5] */
    s_rt_row_ticks = s_rt_row_active = 0;               /* [round I IA item 7] */
    td5_asset_dev_slot_paint_reset();
    if (sc->span_offset       >= 0 && !st_skip_apply("span")) g_td5.ini.start_span_offset = sc->span_offset;
    if (sc->end_checkpoint    >  0) g_td5.ini.dbg_end_checkpoint = sc->end_checkpoint;
    if (sc->paint             >= 0 && !st_skip_apply("paint")) g_td5.ini.default_paint      = sc->paint;
    /* [round I IA2] > 0, not >= 0: a row that omits .td6_color has 0 there, so every row wrote colour 0x000000 and,
     * with PaintActive pinned for the colour rows (item 5), every TD5 car was baked BLACK (v4-tunnel-no-shadow counted
     * the black car as 8.4% shadow). A colour row names its colour; black is not one any row uses. */
    if (sc->td6_color         >  0 && !st_skip_apply("td6")) { g_td5.ini.td6_paint_color   = sc->td6_color;
                                      g_td5.ini.td6_paint_color2  = sc->td6_color;
                                      g_td5.ini.td6_paint_pattern = 0;
                                      /* [round I IA item 5] a TD5 car with a bake repaints only once PaintActive is set
                                       * (td5_asset.c): without it race-r3 raced the factory skin (read back 0xFFFFFF) */
                                      g_td5.ini.paint_active = 1; }
    if (st_row_mp(sc)         >= 0 && !st_skip_apply("mp")) g_td5.ini.mp_mode            = st_row_mp(sc);   /* [round I IA item 2] */
    s_mode.cap = 0; s_mode.roam_cc = 0;
    /* [round F FB item 3] the split-screen cc rows: slot 1 (the test player) is the cop; INFECT for row 4 (the AutoRace
     * DEV overrides in td5_frontend.c read these at launch; cleared for every other row) */
    _putenv(sc->cc_check >= 3 ? "TD5RE_AUTORACE_COP_MASK=2" : "TD5RE_AUTORACE_COP_MASK=");
    _putenv(sc->cc_check == 4 ? "TD5RE_AUTORACE_COP_INFECT=1" : "TD5RE_AUTORACE_COP_INFECT=");
    if (sc->mp_ai_players     >  0) g_td5.ini.mp_ai_players      = sc->mp_ai_players;
    /* [CHAOS CO-OP 2026-09-30] Arm the fake-seat table for a chaos row. The
     * knobs are read with getenv at race init, so they must go through _putenv
     * (the CRT environment), not SetEnvironmentVariableA (the Win32 block) —
     * the two are not kept in sync. st_reset_scenario_fields ran just above and
     * already cleared all three, so a non-chaos row needs nothing here. */
    if (sc->chaos_seats > 0) {
        char buf[48];
        snprintf(buf, sizeof buf, "TD5RE_CHAOS_FAKE_SEATS=%d", sc->chaos_seats);
        _putenv(buf);
        _putenv("TD5RE_CHAOS_TRIGGER=" ST_CHAOS_TRIGGER_TIME);
        _putenv("TD5RE_CHAOS_PERIOD="  ST_CHAOS_PERIOD_SECS);
    }
    if (sc->y_check) st_yi_arm(sc);   /* [round Y YI] */
    if (sc->mods_check) st_ff_arm(sc->mods_check);   /* [round F FF] fixture + judge before the race */
    if (sc->zc_check) {   /* [round Z ZC] stats on; Newcastle is off the line's default track list, the row tests it anyway */
        td5_ai_line_stats_force(1);
        /* [round F FD item 2] the zc rows time ONE car (slot 0) against a limit measured with the old fork draw; with
         * the per-car mix (TD5RE_AI_BRANCH_RNG_MIX, default 1) that car's branch picks change its route length, which
         * outweighs the line (Tokyo: line on 8480, line off 8051). Measure the line, not the fork draw: old draw here. */
        if (sc->zc_check < 4 && !getenv("TD5RE_AI_BRANCH_RNG_MIX")) { _putenv("TD5RE_AI_BRANCH_RNG_MIX=0"); s_zc_mix_by_us = 1; }
        /* [integ round Z] both rows force the line: Tokyo came off the default list in the check 3
         * re-measure, and the row tests the line itself (its control is TD5RE_AI_SMART_LINE=0) */
        if (sc->zc_check == 2) _putenv("TD5RE_AI_SMART_LINE_TRACKS=all");   /* forced: Tokyo is off the list */
        /* [round G GC item 2] the g2 rain rows test the wet grip on a strip race: scope "every rain race" for the row
         * (the default is free roam only until decided); TD5RE_SELFTEST_G2_CITY_ONLY=1 is the control (it must FAIL) */
        if (sc->zc_check == 4) td5_weather_dev_force_scope((td5_env_int("TD5RE_SELFTEST_G2_CITY_ONLY", 0, 0, 1) ||
                                                            !strncmp(sc->name, "g2-dry-", 7)) ? 0 : 1);   /* [round I IA item 8] dry twin */
        /* [round G GC item 5] control of g5-smart-line-honolulu: the per-row reset clears TD5RE_AI_SMART_LINE_TRACKS, so
         * the old list is asked for here (TD5RE_SELFTEST_G5_SHIPLIST=1): the line is off at Honolulu, the row must FAIL */
        if (sc->zc_check == 5 && td5_env_int("TD5RE_SELFTEST_G5_SHIPLIST", 0, 0, 1)) {
            _putenv("TD5RE_AI_SMART_LINE_TRACKS=shiplist");
            TD5_LOG_I(LOG_TAG, "%s: CONTROL, the round F FF list (TD5RE_SELFTEST_G5_SHIPLIST)", sc->name);
        }
        /* [integ round Z] control of zc-smart-newcastle-shipped: TD5RE_SELFTEST_ZC1_FORCE_LINE=1 forces the
         * line on at Newcastle (the per-row reset clears TD5RE_AI_SMART_LINE_TRACKS, so it is set here) */
        if (sc->zc_check == 1 && td5_env_flag_off("TD5RE_SELFTEST_ZC1_FORCE_LINE")) {
            _putenv("TD5RE_AI_SMART_LINE_TRACKS=all");
            TD5_LOG_I(LOG_TAG, "%s: CONTROL, line forced on (TD5RE_SELFTEST_ZC1_FORCE_LINE)", sc->name);
        }
    }
    /* [round UB] u-rows: the RACE OPTIONS edit made after the race type was configured */
    s_u_cap = 0; s_u_max_traffic = 0;
    s_v6_injected = 0; s_v6_bust_ok = 0; s_v6_ram_calls = 0; s_v6_faded = 0; s_v6_place_seen = 0;   /* [round VC] */
    s_ye3_victim = -1; s_ye3_infect_rel = -1; s_ye3_conv_rel = -1; s_ye3_kept = 0; s_ye3_after = 0;  /* [round Y YE] */
    s_ye1_wreck = -1; s_ye1_plant_rel = -1; s_ye1_pass_rel = -1; s_ye1_wspan = -1;
    s_zb1_plant_span = -1; s_zb1_plant_rel = -1; s_zb1_end_span = -1;   /* [round Z ZB] */
    s_zb2_wreck = -1; s_zb2_plant_rel = -1; s_zb2_gone_rel = -1; s_zb2_anchor = -1; s_zb2_d0 = s_zb2_d1 = 0;
    st_fdw_reset();                                  /* [round F FD wrecks] */
    st_yh_reset();                                   /* [integ round Y] yh rows */
    st_za_reset();                                   /* [round Z ZA] */
    st_fd1_reset();                                  /* [round F FD] */
    /* [round F FD] fd1-left-race builds the auto track WITH left corridors unless the caller set the knob */
    if ((sc->u_check == 501 || sc->u_check == 502) && !getenv("TD5RE_TG_NET_LEFT")) { _putenv("TD5RE_TG_NET_LEFT=1"); s_fd1_left_by_us = 1; }
    if (sc->u_check == 506) {   /* [round F FD feature 6] */
        s_fd6_under = 0;
        if (!st_env_launch("TD5RE_AUTOTRACK_SEED")) { _putenv("TD5RE_AUTOTRACK_SEED=2004"); s_fd6_by_us |= 1u; }   /* [round I IA2] */
        if (!getenv("TD5RE_TG_SETPIECES")) { _putenv("TD5RE_TG_SETPIECES=-1"); s_fd6_by_us |= 2u; }
        if (!getenv("TD5RE_TG_ARCH")) { _putenv("TD5RE_TG_ARCH=1"); s_fd6_by_us |= 4u; }
        if (!getenv("TD5RE_AUTOTRACK_REUSE")) { _putenv("TD5RE_AUTOTRACK_REUSE=0"); s_fd6_by_us |= 8u; }   /* the arch span is the build's */
        _putenv("TD5RE_RACE_WAIT_ALL_AI=1");
    }
    if (sc->u_check == 507) {   /* [round F FD feature 3] */
        st_fd3_reset();
        if (!st_env_launch("TD5RE_AUTOTRACK_SEED")) { _putenv("TD5RE_AUTOTRACK_SEED=99991"); s_fd3_by_us |= 1u; }   /* [round I IA2] */
        if (!getenv("TD5RE_AUTOTRACK_REUSE")) { _putenv("TD5RE_AUTOTRACK_REUSE=0"); s_fd3_by_us |= 2u; }
        _putenv("TD5RE_RACE_WAIT_ALL_AI=1");
    }
    if (sc->u_check == 505) {   /* [round F FD feature 5] */
        s_fd5_onc = s_fd5_race = 0; s_fd5_trf_onc = s_fd5_trf_onc_bad = s_fd5_trf_race = s_fd5_trf_race_bad = 0;
        if (!getenv("TD5RE_TG_DIVIDED")) { _putenv("TD5RE_TG_DIVIDED=2"); s_fd5_dv_by_us = 1; }
        _putenv("TD5RE_RACE_WAIT_ALL_AI=1");
    }
    if (sc->u_check == 504) {   /* [round F FD feature 4] */
        memset(s_fd4_main, 0, sizeof s_fd4_main); memset(s_fd4_corr, 0, sizeof s_fd4_corr);
        if (!getenv("TD5RE_TG_ROUNDABOUTS")) { _putenv("TD5RE_TG_ROUNDABOUTS=2"); s_fd4_ra_by_us = 1; }
        _putenv("TD5RE_RACE_WAIT_ALL_AI=1");   /* every car drives every ring before the finish (cleared at row end) */
    }
    if (sc->u_check == 502 && !getenv("TD5RE_GRID_MAIN_LANE")) { _putenv("TD5RE_GRID_MAIN_LANE=0"); s_fd1_grid_by_us = 1; }
    if (sc->u_check == 303) _putenv("TD5RE_TD6_CP_TIMER=0");   /* yh2-rome-finish: TD6 timer off */
    st_zf_reset();                                   /* [round Z ZF] */
    s_inv_air_row = 0;
    if (sc->zc_check == 3) {   /* [integ round Z] DEV: measure the shipped-line row on another configuration */
        const int t = td5_env_int("TD5RE_SELFTEST_ZC3_TRACK", -1, -1, 99);
        const int r = td5_env_int("TD5RE_SELFTEST_ZC3_REV", -1, -1, 1);
        if (t >= 0) g_td5.ini.default_track = t;
        if (r >= 0) g_td5.ini.default_reverse = r;
        if (t >= 0 || r >= 0) TD5_LOG_I(LOG_TAG, "zc3 row: track %d reverse %d (DEV override)", t, r);
    }
    if (sc->z_check == 602) {
        int t = td5_env_int("TD5RE_SELFTEST_ZF1_TRACK", sc->track, 0, 60);   /* [round F FD] 60 = auto track */
        int d = td5_env_int("TD5RE_SELFTEST_ZF1_DIFF", sc->difficulty, 0, 2);
        g_td5.ini.default_track = t;
        g_td5.ini.difficulty    = d;
        _putenv("TD5RE_RACE_WAIT_ALL_AI=1");
        s_inv_air_row = 100000;
        TD5_LOG_I(LOG_TAG, "zf1 budget row: track %d difficulty %d, run until every car is done", t, d);
    }
    if (sc->u_check == 201) {
        _putenv("TD5RE_AUTORACE_COP_MASK=2");
        _putenv("TD5RE_AUTORACE_COP_INFECT=1");
    }
    s_v6_draws0 = td5_hud_finish_position_draws();
    if (sc->u_check == 106) frontend_vc_reset_drawn_outcomes();
    if (sc->u_check == 4) _putenv("TD5RE_AUTORACE_RANDOM=1");
    if (sc->u_check == 52) {
        char buf[96];
        s_u_want_coll = g_td5.ini.collisions ? 0 : 1;           /* flip both against the INI value */
        s_u_want_cp   = g_td5.ini.checkpoint_timers ? 0 : 1;
        snprintf(buf, sizeof buf, "TD5RE_AUTORACE_OPTS_AFTER_CONFIG=-1,-1,%d,%d,-1", s_u_want_coll, s_u_want_cp);
        _putenv(buf);
    }
    if (sc->u_check == 53) _putenv("TD5RE_AUTORACE_OPTS_AFTER_CONFIG=1,-1,-1,-1,-1");   /* VERY HIGH -> LOW */
    if (sc->u_check == 54) _putenv("TD5RE_AUTORACE_OPTS_AFTER_CONFIG=-1,-1,-1,-1,2");   /* EASY -> HARD */
    if (sc->u_check == 61) _putenv("TD5RE_AUTORACE_OPTS_AFTER_CONFIG=0,-1,-1,-1,-1");   /* [round UE] VERY HIGH -> OFF */
    s_ue_shadow_cls = -99;
    /* [round X item 12] x12-overrides-*: the drag row runs lengthened so the inserted spans are checked too */
    s_x12_cap = 0; s_x12_live_n = 0; s_x12_live_b0 = -1; s_x12_live_odd = 0; s_x12_live_fnv = 0;
    if (sc->strip_check && sc->game_type == 9) { _putenv("TD5RE_DRAG_EXTRA=100"); s_x12_drag_extra_set = 1; }
    /* [round TA] t3-laps-* rows (st_reset_scenario_fields clears both knobs and restores ini.laps). */
    s_t3_max_lap = 0;
    s_u7_res = -99; s_u7_note[0] = 0;   /* [round UC] */
    s_ug_frame = 0; s_ug_done = 0; s_ug_fail = -1; s_ug_note[0] = 0;   /* [round UG] */
    s_vb_frame = 0; s_vb_done = 0; s_vb_fail = -1; s_vb_note[0] = 0;   /* [round VB] */
    if (sc->laps_menu > 0) {
        char buf[64];
        if (sc->roam) {
            snprintf(buf, sizeof buf, "TD5RE_ROAM_CIRCUIT_LAPS=%d", sc->laps_menu);
        } else {
            g_td5.ini.laps = (sc->laps_menu == 1) ? 2 : 0;   /* the previous race's pick: a different count */
            snprintf(buf, sizeof buf, "TD5RE_AUTORACE_LAPS_AFTER_CONFIG=%d", sc->laps_menu);
        }
        _putenv(buf);
    }
    /* [CHUNK 8] RT coverage: the suite pins LOW at boot (8x-FF cold RT frames
     * TDR). An rt row forces RT HIGH -- only when the GPU actually supports it
     * -- and MUST run at a safe FF (see the rt row's .ff=1) so it doesn't trip
     * the watchdog. st_reset_scenario_fields restores LOW after. */
    /* [round UA] TD5RE_SELFTEST_RT=1 forces RT HIGH on EVERY row (dev RT
     * benchmarking of scripted drives, e.g. the roam rows; verify/rt_bench.py --row). */
    if ((sc->rt || td5_env_int("TD5RE_SELFTEST_RT", 0, 0, 1)) && st_rt_avail()) {
        g_td5.ini.lighting_quality = 1;
        td5_rt_set_quality(1);
    } else {
        g_td5.ini.lighting_quality = 0;
        td5_rt_set_quality(0);
    }
    s_scenario_ff = (sc->ff > 0 && !st_skip_apply("ff")) ? (float)sc->ff : s_ff;
    g_td5.ini.trace_fast_forward = s_scenario_ff;
    /* [round Y YK] an AUTO TRACK row (track 60) rolls a new track seed from the clock at every launch, so two runs of one
     * row raced two different tracks (x12-overrides-auto split at its first countdown tick). Under the pinned race seed
     * the auto track is pinned too: seed 99991 (the synthetic reference) unless TD5RE_AUTOTRACK_SEED is set. */
    {
        /* [round I IA2] no clearing here any more: st_reset_scenario_fields restores the suite's environment at the start
         * of every row, and this clear ran AFTER the fd3 / fd6 rows set their own seed, so fd6-arch-race raced 99991
         * instead of 2004 whenever an auto-track row ran before it (seen by the GENSTAMP seed check) */

        if (sc->track == 60 && g_td5.ini.selftest_deterministic) {
            /* [round I IA2] st_reset_scenario_fields restored the suite's environment first, so a seed set here is a
             * LAUNCH value or the fd3 / fd6 row's own pin (just above), never one a screen or an earlier row left */
            const char *e = getenv("TD5RE_AUTOTRACK_SEED");
            /* [round F FD stall list] the LEFT-corridor rows need a seed with a left bypass: since the ACUTE radius
             * floor and the water deck rules, 99991's left fork at 779 has a stream deck inside it and is skipped;
             * seed 1036 has two left bypasses (F=618 L=32, F=797 L=60 R=858: the shape 99991 had) before its finish
             * at 1750 (1035's left fork lies past its finish, 762) */
            /* [round F FD feature 4] fd4-roundabout-race: seed 12 (rings of 38 and 77 m, four arms; on 99991 every arm
             * placement met a racer within the clearance and was refused, as the rule says) */
            const char *pin = (sc->u_check == 501 || sc->u_check == 502) ? "1036" : (sc->u_check == 504) ? "12" : "99991";
            if (!e || !e[0]) {
                char kv[48];
                snprintf(kv, sizeof kv, "TD5RE_AUTOTRACK_SEED=%s", pin);
                _putenv(kv);
                TD5_LOG_I(LOG_TAG, "%s: auto track seed pinned to %s (TD5RE_SELFTEST_DETERMINISTIC)", sc->name, pin);
            }
        }
    }
    /* [RGOLD DETERMINISM 2026-07-22] The screen-walk phase's nav walker can
     * activate the PENDING TEST screen's overlay-toggle row, leaving the
     * pending overlay ON for every subsequent race — which draws the
     * pending_to_test.csv rows into the frame, where the frame-reading rows
     * (ug / vb / ve captures) would see them. Force it off before every race
     * scenario. (The render goldens this was first added for are gone.) */
    td5_pending_set_overlay(0);
    /* [round I IA2] the auto-track seed this row must race (asserted against GENSTAMP.TXT after the race) */
    /* the row's OWN seed: a launch value, else the row's pin (never whatever the environment holds now: a value a
     * screen or an earlier row left there is exactly what this must catch) */
    s_tg_want_seed = 0;
    if (g_td5.ini.default_track == 60 && g_td5.ini.selftest_deterministic) {
        const char *lv = st_env_launch("TD5RE_AUTOTRACK_SEED");
        s_tg_want_seed = (lv && lv[0]) ? (unsigned)strtoul(lv, NULL, 10)
                       : sc->u_check == 506 ? 2004u : (sc->u_check == 501 || sc->u_check == 502) ? 1036u
                       : sc->u_check == 504 ? 12u : 99991u;
    }
}

/* ------------------------------------------------------------------------
 * Report
 * ---------------------------------------------------------------------- */

static const char *st_status_str(int s)
{
    return s == ST_PASS ? "PASS" : s == ST_WARN ? "WARN" : "FAIL";
}
static const char *st_row_status_str(const StepRow *r)   /* [round I IA item 7] */
{
    return (r->skipped && r->status == ST_PASS) ? "SKIP" : st_status_str(r->status);
}

/* Compare the repeat-group race rows and append 'D' verdict rows. */
static void st_degradation_verdicts(void)
{
    int gi;
    for (gi = 1; gi <= 4; gi++) {
        StepRow *series[ST_MAX_ROWS];
        int n = 0, i;
        for (i = 0; i < s_row_count; i++)
            if (s_rows[i].kind == 'R' && s_rows[i].repeat_group == gi &&
                s_rows[i].status != ST_FAIL)
                series[n++] = &s_rows[i];
        if (n < 2) continue;

        /* Memory: private (committed) bytes, early-half vs late-half group
         * averages. Identical races legitimately swing ±20 MB run-to-run
         * (traffic RNG, texture cache churn, OS trim), so single-repeat
         * deltas are noise — a real leak shows as the LATE average sitting
         * above the EARLY average beyond the allowance. WorkingSet is
         * reported in the CSV but deliberately not judged (paging noise). */
        {
            char dn[48]; StepRow *r;
            snprintf(dn, sizeof dn, "degrade-g%d-private-bytes", gi);   /* [round I IA item 4] one set per series */
            r = st_new_row(dn, 'D');
            int half = n / 2;
            double early = 0.0, late = 0.0;
            long long delta;
            for (i = 0; i < half; i++)      early += (double)series[i]->priv_b;
            for (i = n - half; i < n; i++)  late  += (double)series[i]->priv_b;
            early /= half;
            late  /= half;
            delta = (long long)((late - early) / 1024.0);   /* KB */
            if (r) {
                snprintf(r->note, sizeof(r->note),
                         "private bytes early-avg %.1f MB -> late-avg %.1f MB "
                         "(%+lld KB, limit %d MB)",
                         early / (1024.0 * 1024.0), late / (1024.0 * 1024.0),
                         delta, s_ws_mb_per_rep);
                r->status = (delta > (long long)s_ws_mb_per_rep * 1024)
                            ? ST_FAIL : ST_PASS;
                if (r->status == ST_FAIL) s_exit_code = 1;
            }
        }

        /* Frame time: last repeat's average vs the first. */
        {
            char dn[48]; StepRow *r;
            snprintf(dn, sizeof dn, "degrade-g%d-frame-time", gi);   /* [round I IA item 4] one set per series */
            r = st_new_row(dn, 'D');
            float first = series[0]->avg_ms, last = series[n - 1]->avg_ms;
            float drift = (first > 0.01f) ? (last - first) * 100.0f / first : 0.0f;
            if (r) {
                snprintf(r->note, sizeof(r->note),
                         "avg frame ms %.2f -> %.2f (%+.1f%%, limit %d%%)",
                         first, last, drift, s_frame_drift_pct);
                r->status = (drift > (float)s_frame_drift_pct) ? ST_FAIL : ST_PASS;
                if (r->status == ST_FAIL) s_exit_code = 1;
            }
        }

        /* GDI / handles: monotonic growth across every repeat AND net growth
         * beyond the allowance = leak. */
        {
            char dn[48]; StepRow *r;
            snprintf(dn, sizeof dn, "degrade-g%d-gdi-handles", gi);   /* [round I IA item 4] one set per series */
            r = st_new_row(dn, 'D');
            int gdi_mono = 1, hnd_mono = 1;
            long long gdi_net, hnd_net;
            for (i = 1; i < n; i++) {
                if (series[i]->gdi     <= series[i - 1]->gdi)     gdi_mono = 0;
                if (series[i]->handles <= series[i - 1]->handles) hnd_mono = 0;
            }
            gdi_net = (long long)series[n - 1]->gdi     - (long long)series[0]->gdi;
            hnd_net = (long long)series[n - 1]->handles - (long long)series[0]->handles;
            if (r) {
                snprintf(r->note, sizeof(r->note),
                         "GDI %+lld (mono=%d, limit %d), handles %+lld (mono=%d, limit %d)",
                         gdi_net, gdi_mono, s_gdi_growth,
                         hnd_net, hnd_mono, s_handle_growth);
                r->status = ((gdi_mono && gdi_net > s_gdi_growth) ||
                             (hnd_mono && hnd_net > s_handle_growth))
                            ? ST_FAIL : ST_PASS;
                if (r->status == ST_FAIL) s_exit_code = 1;
            }
        }

        /* Heap alloc/free balance: net outstanding allocations added per
         * repeat. Caches legitimately retain, so this is a WARN signal. */
        {
            char dn[48]; StepRow *r;
            snprintf(dn, sizeof dn, "degrade-g%d-heap-balance", gi);   /* [round I IA item 4] one set per series */
            r = st_new_row(dn, 'D');
            long long first_out = (long long)series[0]->heap_allocs - series[0]->heap_frees;
            long long last_out  = (long long)series[n - 1]->heap_allocs - series[n - 1]->heap_frees;
            long long per_rep   = (last_out - first_out) / (n - 1);
            if (r) {
                snprintf(r->note, sizeof(r->note),
                         "net outstanding game-heap allocs %+lld per repeat", per_rep);
                /* [round I IA item 6] FAIL, not WARN: the series repeats one race, so a cache that keeps growing past
                 * 200 blocks a race is a leak (the row exists to catch it) */
                r->status = (per_rep > 200) ? ST_FAIL : ST_PASS;
                if (r->status == ST_FAIL) s_exit_code = 1;
            }
        }
    }
}

/* Save/load round-trip check (C1 coverage build-out): td5_save_write_cup_data
 * / td5_save_load_cup_data already accept an explicit path "used by the
 * dev-only roundtrip self-test" per their own doc comments -- this wires
 * that up. A menu-phase g_td5.game_type is 0 (no race in progress), and
 * cfgini_write_cup/read_cup treat GameType<=0 as "no continuable cup" by
 * design (not a bug) -- so the round trip needs a momentarily-nonzero
 * game_type to actually exercise the serializer/parser instead of hitting
 * that early-out both times. Temporarily sets game_type to CHAMPIONSHIP,
 * syncs the cup statics from it, writes to a throwaway temp path (never the
 * real td5re_cup.ini), reads straight back, and confirms td5_save_is_cup_valid()
 * agrees the round-tripped file is still valid -- then restores game_type. */
/* [I18N 2026-07-22] Catalog robustness check: the es-AR catalog loads, the
 * UTF-8 -> Latin-1 sanity entry round-trips through td5_tr, an unknown key
 * falls back to the input pointer verbatim, and switching back to English
 * restores identity behavior. The sanity key below is the Latin-1 byte form
 * of "I18N SELFTEST <inverted-?,accented vowels,N-tilde>?" — exactly what
 * the loader produces from the catalog's UTF-8 line (do not remove that
 * line from es_AR.txt). */
/* [NEW SUITE 2026-08-07] MP lobby -> roster workflow verdict. Seeds the lobby
 * the way the real MP flow does (1 human + N AI players, each its own pane) via
 * the canonical simul-preview helper, verifies the roster counts, then resets.
 * Runs in the report phase so the s_mp_flow/two-player state it sets can't leak
 * into a race. Covers "MP workflow from lobby to the roster"; per-screen button
 * navigation itself is exercised by the nav-reachability selftest each screen. */
/* frontend_mp_* declared in td5_frontend.h (dev-only section). */
static void st_mp_lobby_verdict(void)
{
    StepRow *r = st_new_row("mp-lobby-roster-seed", 'D');   /* [round I IA item 8] was mp-lobby-workflow: it seeds a roster, it walks no lobby */
    const int want_ai = 4;                 /* 1 human + 4 AI = a 5-pane lobby */
    int humans, ai;
    if (!r) return;
    frontend_mp_ai_players_reset();
    frontend_mp_simul_preview_setup(1 + want_ai);
    humans = frontend_mp_human_count();
    ai     = frontend_mp_ai_player_count();
    frontend_mp_ai_players_reset();
    snprintf(r->note, sizeof(r->note),
             "seeded 1 human + %d AI -> humans=%d ai=%d", want_ai, humans, ai);
    r->status = (humans >= 1 && ai == want_ai) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [MP DRAG LEAK FIX 2026-10-01] Regression net for "a drag race forced every
 * following race into drag, with MANUAL gearbox and LANE ASSIST on".
 *
 * The race matrix cannot cover this: every harness race goes through the
 * AutoRace frontend path, which calls ConfigureGameTypeFlags and so clears
 * drag_race_enabled before init ever runs. The REAL local-MP lobby flow never
 * calls it — that asymmetry IS the bug — so the leak is only reachable by
 * driving the menus. This step exercises the authoritative reset directly
 * instead, over the four state combinations that matter:
 *
 *   1. local split-screen, mode RACE, drag flags stale  -> MUST clear
 *   2. local split-screen, mode DRAG                    -> MUST keep (real drag)
 *   3. single player (no split), drag armed             -> MUST keep (SP drag)
 *   4. network session, mode RACE, drag flags stale     -> MUST keep (net owns it)
 *
 * MANUAL gearbox and forced LANE ASSIST are both pure per-tick functions of
 * g_td5.drag_race_enabled (td5_input.c / td5_laneassist.c), so case 1 clearing
 * the flag is exactly what gives the player their gearbox and lane-assist choice
 * back. Every global touched here is saved and restored. */
static void st_mp_drag_leak_verdict(void)
{
    StepRow *r = st_new_row("mp-drag-leak", 'D');
    int sv_split, sv_net, sv_drag, sv_mode;
    TD5_GameType sv_type;
    int c1, c2, c3, c4;

    if (!r) return;

    sv_split = g_td5.split_screen_mode;
    sv_net   = g_td5.network_active;
    sv_drag  = g_td5.drag_race_enabled;
    sv_mode  = g_td5.mp_mode_config.mode;
    sv_type  = g_td5.game_type;

    /* 1. The reported bug: drag race, then the lobby picks RACE. */
    g_td5.split_screen_mode   = 1;
    g_td5.network_active      = 0;
    g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;
    g_td5.drag_race_enabled   = 1;                       /* left over from the drag race */
    g_td5.game_type           = TD5_GAMETYPE_DRAG_RACE;  /* ditto */
    td5_game_clear_stale_local_mp_drag();
    c1 = (g_td5.drag_race_enabled == 0 && g_td5.game_type != TD5_GAMETYPE_DRAG_RACE);

    /* 2. A real local-MP drag race must stay drag. */
    g_td5.mp_mode_config.mode = TD5_MP_MODE_DRAG_RACE;
    g_td5.drag_race_enabled   = 1;
    g_td5.game_type           = TD5_GAMETYPE_DRAG_RACE;
    td5_game_clear_stale_local_mp_drag();
    c2 = (g_td5.drag_race_enabled == 1 && g_td5.game_type == TD5_GAMETYPE_DRAG_RACE);

    /* 3. Single-player drag must be untouched (ConfigureGameTypeFlags owns SP). */
    g_td5.split_screen_mode   = 0;
    g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;
    g_td5.drag_race_enabled   = 1;
    g_td5.game_type           = TD5_GAMETYPE_DRAG_RACE;
    td5_game_clear_stale_local_mp_drag();
    c3 = (g_td5.drag_race_enabled == 1 && g_td5.game_type == TD5_GAMETYPE_DRAG_RACE);

    /* 4. Net sessions clear drag on their own path; don't double-handle them. */
    g_td5.split_screen_mode   = 1;
    g_td5.network_active      = 1;
    g_td5.drag_race_enabled   = 1;
    g_td5.game_type           = TD5_GAMETYPE_DRAG_RACE;
    td5_game_clear_stale_local_mp_drag();
    c4 = (g_td5.drag_race_enabled == 1);

    g_td5.split_screen_mode   = sv_split;
    g_td5.network_active      = sv_net;
    g_td5.drag_race_enabled   = sv_drag;
    g_td5.mp_mode_config.mode = sv_mode;
    g_td5.game_type           = sv_type;

    snprintf(r->note, sizeof(r->note),
             "stale-cleared=%d mp-drag-kept=%d sp-drag-kept=%d net-kept=%d",
             c1, c2, c3, c4);
    r->status = (c1 && c2 && c3 && c4) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

static void st_i18n_verdict(void)
{
    static const char k_sanity[] = "I18N SELFTEST \xBF\xC1\xC9\xCD\xD3\xDA\xD1?";
    static const char k_unknown[] = "I18N-UNKNOWN-KEY-XYZ";
    StepRow *r = st_new_row("i18n-catalog", 'D');
    int saved, load_ok, roundtrip, miss_identity, en_identity;
    const char *tr;

    if (!r) return;
    saved = td5_i18n_language();

    load_ok = td5_i18n_set_language(TD5_LANG_ES_AR);
    tr = td5_tr(k_sanity);
    roundtrip = (tr != NULL && strcmp(tr, k_sanity) == 0);
    miss_identity = (td5_tr(k_unknown) == k_unknown);

    td5_i18n_set_language(TD5_LANG_ENGLISH);
    en_identity = (td5_tr(k_sanity) == k_sanity);

    td5_i18n_set_language(saved);

    snprintf(r->note, sizeof(r->note),
             "es load=%d sanity-roundtrip=%d miss-fallback=%d en-identity=%d",
             load_ok, roundtrip, miss_identity, en_identity);
    r->status = (load_ok && roundtrip && miss_identity && en_identity)
                ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [CHAOS CO-OP 2026-10-01] PAD-SEAT FOLD check — the regression net for the
 * bug behind "CHAOS race is broken, two empty panes".
 *
 * The in-race chaos rows cannot cover this: every fabricated seat is bound to
 * the KEYBOARD (TD5RE_CHAOS_FAKE_SEATS, by design — the harness has no pads),
 * and the keyboard word carries digital action bits and no analog flag. The
 * fold's analog branch, where the bug lived, is therefore never entered by any
 * automated race. So check the pure function directly with a word shaped
 * exactly like the one td5_platform_win32.c builds for a pad
 * (packed X in bits 0..8, packed Y in bits 9..17, both ANALOG flags).
 *
 * At rest that word has bit 1 (STEER_RIGHT) and bit 10 (BRAKE) SET as axis
 * payload (centre 0xFA = 0b0_1111_1010). The old fold read them as buttons and
 * gave every resting pad team full right lock + full brake. Positive control
 * included so the row cannot pass by the fold simply doing nothing. */
static void st_chaos_pad_fold_verdict(void)
{
    StepRow *r = st_new_row("chaos-pad-fold", 'D');
    TD5_ChaosConfig cfg;
    TD5_MpGameMode saved_mode;
    uint32_t seat_bits[TD5_CHAOS_MAX_SEATS];
    int16_t  seat_ax[TD5_CHAOS_MAX_SEATS], seat_ay[TD5_CHAOS_MAX_SEATS];
    uint32_t car_bits[TD5_CHAOS_TEAMS];
    int16_t  car_ax[TD5_CHAOS_TEAMS], car_ay[TD5_CHAOS_TEAMS];
    const int C = TD5_INPUT_JS_AXIS_CENTER;
    /* A pad at rest, packed the way the platform packs it. */
    const uint32_t rest = ((uint32_t)C & 0x1FFu) | (uint32_t)TD5_INPUT_ANALOG_X_FLAG |
                          ((((uint32_t)C & 0x1FFu)) << 9) | (uint32_t)TD5_INPUT_ANALOG_Y_FLAG;
    int s, ok_rest = 0, ok_live = 0, folded_rest = 0, folded_live = 0;

    if (!r) return;

    saved_mode = g_td5.mp_mode_config.mode;
    memset(&cfg, 0, sizeof cfg);
    cfg.seat_count = 4;
    cfg.trigger    = TD5_CHAOS_TRIGGER_OFF;
    for (s = 0; s < 4; s++) {
        cfg.team_of_seat[s]   = s & 1;      /* alternating RED/BLUE          */
        cfg.row_of_seat[s]    = s / 2;      /* row 0 = STEER, row 1 = PEDALS */
        cfg.device_of_seat[s] = s + 1;      /* pads                          */
    }
    td5_chaos_commit_config(&cfg);
    g_td5.mp_mode_config.mode = TD5_MP_MODE_CHAOS_COOP;

    /* --- 1. every seat at rest: both cars must be NEUTRAL --- */
    for (s = 0; s < 4; s++) { seat_bits[s] = rest; seat_ax[s] = 0; seat_ay[s] = 0; }
    folded_rest = td5_chaos_fold_inputs(seat_bits, seat_ax, seat_ay, 4,
                                        car_bits, car_ax, car_ay);
    if (folded_rest) {
        ok_rest = 1;
        for (s = 0; s < TD5_CHAOS_TEAMS; s++) {
            int packed_x = (int)(car_bits[s] & 0x1FFu);
            int packed_y = (int)((car_bits[s] >> 9) & 0x1FFu);
            if (car_ax[s] != 0 || car_ay[s] != 0) ok_rest = 0;
            if (packed_x != C || packed_y != C)   ok_rest = 0;
            if (car_bits[s] & (uint32_t)TD5_INPUT_RECOVER) ok_rest = 0;
        }
    }

    /* --- 2. positive control: seat 0 (RED STEER) full LEFT, seat 2 (RED
     * PEDALS) full THROTTLE. The platform packs left as X above centre and
     * throttle as Y below centre. RED must move, BLUE must stay neutral. --- */
    seat_bits[0] = (0x1FFu) | (uint32_t)TD5_INPUT_ANALOG_X_FLAG |
                   (((uint32_t)C & 0x1FFu) << 9) | (uint32_t)TD5_INPUT_ANALOG_Y_FLAG;
    seat_ax[0]   = (int16_t)(0x1FF - C);
    seat_bits[2] = ((uint32_t)C & 0x1FFu) | (uint32_t)TD5_INPUT_ANALOG_X_FLAG |
                   (0u << 9) | (uint32_t)TD5_INPUT_ANALOG_Y_FLAG;
    seat_ay[2]   = (int16_t)(0 - C);
    folded_live = td5_chaos_fold_inputs(seat_bits, seat_ax, seat_ay, 4,
                                        car_bits, car_ax, car_ay);
    if (folded_live)
        ok_live = (car_ax[0] > 0 && car_ay[0] < 0 &&
                   car_ax[1] == 0 && car_ay[1] == 0);

    td5_chaos_commit_config(NULL);
    g_td5.mp_mode_config.mode = saved_mode;

    snprintf(r->note, sizeof(r->note),
             "pad-at-rest neutral=%d (folded=%d) steer+throttle=%d (folded=%d)",
             ok_rest, folded_rest, ok_live, folded_live);
    r->status = (ok_rest && ok_live) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [integ round Z item 3] cli-override-not-saved: a session-only value (the harness mute, pinned like
 * a --Key=N override) must never reach td5re.ini. Runs the real td5_ini_persist_options() and reads
 * [Audio] MusicVolume back from the live INI: it must hold the value recorded before the pin, while
 * the live field keeps the session value. Control: TD5RE_CLI_PERSIST=1 (the file then gets the pin). */
static void st_cli_not_saved_verdict(void)
{
    StepRow *r = st_new_row("cli-override-not-saved", 'D');
    int rec = -1, found, pinned, live_before, live_after, file_v;
    int w_given, w_ini = 0, w_before = 0, w_after = 0, w_ok = 1;   /* [round F FC] --Width */
    char live_ini[MAX_PATH], tmp_ini[MAX_PATH + 32];
    if (!r) return;
    found  = td5_ini_cli_recorded(&g_td5.ini.music_volume, &rec);
    pinned = td5_ini_cli_pinned(&g_td5.ini.music_volume);
    live_before = g_td5.ini.music_volume;
    /* persist into a scratch COPY: the race rows changed g_td5.ini fields, which must not reach the
     * live td5re.ini (the next suite in the same folder would start from them) */
    snprintf(live_ini, sizeof live_ini, "%s", td5_ini_path());
    snprintf(tmp_ini, sizeof tmp_ini, "%s.selftest_cli.tmp", live_ini);
    CopyFileA(live_ini, tmp_ini, FALSE);
    w_given  = td5_ini_cli_width(&w_ini);
    w_before = (int)GetPrivateProfileIntA("Display", "Width", 0, tmp_ini);
    td5_ini_redirect(tmp_ini);
    td5_ini_persist_options();
    td5_ini_redirect(NULL);
    live_after = g_td5.ini.music_volume;
    file_v = (int)GetPrivateProfileIntA("Audio", "MusicVolume", -12345, tmp_ini);
    w_after = (int)GetPrivateProfileIntA("Display", "Width", 0, tmp_ini);
    DeleteFileA(tmp_ini);
    /* [round F FC] with --Width given, the persist leaves the INI's Width as it was */
    if (w_given) w_ok = (w_after == w_before && (w_ini <= 0 || w_after == w_ini));
    snprintf(r->note, sizeof(r->note),
             "MusicVolume: INI %d, session %d (pinned %d), file %d live %d; Width %s %d->%d",
             rec, live_before, pinned, file_v, live_after, w_given ? "cli" : "no-cli", w_before, w_after);
    r->status = (found && pinned && file_v == rec && live_after == live_before && w_ok) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [round I IA item 9] options-persist: three RACE OPTIONS (LAPS, TRAFFIC, DIFFICULTY) changed to values the file does
 * not hold, saved by td5_ini_persist_options into a scratch copy of td5re.ini, read back the way the loader reads them
 * (GetPrivateProfileInt, main.c td5_ini_int): each must come back as set, and no other [GameOptions] key may move.
 * The live td5re.ini and the session values are untouched. DEV control TD5RE_SELFTEST_PLANT_PERSIST_SKIP=1: no save. */
static void st_options_persist_verdict(void)
{
    static const char *const k_keys[] = { "Laps", "CheckpointTimers", "Traffic", "Cops", "Difficulty", "AIModel",
                                          "Collisions", "DragLength" };
    StepRow *r = st_new_row("options-persist", 'D');
    char live_ini[MAX_PATH], tmp_ini[MAX_PATH + 32];
    const int o_laps = g_td5.ini.laps, o_traf = g_td5.ini.traffic, o_diff = g_td5.ini.difficulty;
    int f_laps, f_traf, f_diff, w_laps, w_traf, w_diff, before[8], after[8], i, moved = 0;
    if (!r) return;
    snprintf(live_ini, sizeof live_ini, "%s", td5_ini_path());
    snprintf(tmp_ini, sizeof tmp_ini, "%s.selftest_opts.tmp", live_ini);
    CopyFileA(live_ini, tmp_ini, FALSE);
    /* the values to write: different from the file's, inside each option's range */
    f_laps = (int)GetPrivateProfileIntA("GameOptions", "Laps", 1, tmp_ini);
    f_traf = (int)GetPrivateProfileIntA("GameOptions", "Traffic", 3, tmp_ini);
    f_diff = (int)GetPrivateProfileIntA("GameOptions", "Difficulty", 1, tmp_ini);
    /* a value neither the file nor the session holds, inside the option's range */
    for (w_laps = 0; w_laps < 2 && (w_laps == f_laps || w_laps == o_laps); w_laps++) {}
    for (w_traf = 0; w_traf < 4 && (w_traf == f_traf || w_traf == o_traf); w_traf++) {}
    for (w_diff = 0; w_diff < 2 && (w_diff == f_diff || w_diff == o_diff); w_diff++) {}
    g_td5.ini.laps = w_laps; g_td5.ini.traffic = w_traf; g_td5.ini.difficulty = w_diff;
    td5_ini_redirect(tmp_ini);
    /* the other keys must keep what the session holds: write once with the session's own values first, so only the
     * three changed keys can differ between the two writes */
    g_td5.ini.laps = o_laps; g_td5.ini.traffic = o_traf; g_td5.ini.difficulty = o_diff;
    td5_ini_persist_options();
    for (i = 0; i < 8; i++) before[i] = (int)GetPrivateProfileIntA("GameOptions", k_keys[i], -12345, tmp_ini);
    g_td5.ini.laps = w_laps; g_td5.ini.traffic = w_traf; g_td5.ini.difficulty = w_diff;
    if (!td5_env_int("TD5RE_SELFTEST_PLANT_PERSIST_SKIP", 0, 0, 1)) td5_ini_persist_options();
    td5_ini_redirect(NULL);
    for (i = 0; i < 8; i++) after[i] = (int)GetPrivateProfileIntA("GameOptions", k_keys[i], -12345, tmp_ini);
    for (i = 0; i < 8; i++)
        if (strcmp(k_keys[i], "Laps") && strcmp(k_keys[i], "Traffic") && strcmp(k_keys[i], "Difficulty") && before[i] != after[i])
            moved++;
    DeleteFileA(tmp_ini);
    g_td5.ini.laps = o_laps; g_td5.ini.traffic = o_traf; g_td5.ini.difficulty = o_diff;
    snprintf(r->note, sizeof(r->note), "LAPS %d->%d (set %d), TRAFFIC %d->%d (set %d), DIFFICULTY %d->%d (set %d), others moved %d",
             before[0], after[0], w_laps, before[2], after[2], w_traf, before[4], after[4], w_diff, moved);
    r->status = (after[0] == w_laps && after[2] == w_traf && after[4] == w_diff && before[0] != w_laps &&
                 before[2] != w_traf && before[4] != w_diff && moved == 0)
                ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [round F FA] fresh-ini-load: a fresh td5re.ini must come out of the load path exactly
 * as td5re.ini.default went in. Seed log/ini_fresh_check/td5re.ini from the default
 * file, run a COPY of this exe there with TD5RE_INI_LOAD_CHECK=1 (the INI and the logs
 * are exe-relative, so nothing of this session is touched; it exits right after the
 * load: no window, no device, no socket), then compare every key of the default file
 * with the result. The RT options migration used to save halfway through the load and
 * zero every later key (Traffic, Cops, Difficulty, damage, car colours ...). */
static int st_ini_value(const char *line, char *key, size_t kn, char *val, size_t vn)
{
    const char *eq = strchr(line, '=');
    size_t i, n;
    if (!eq || line[0] == ';' || line[0] == '[') return 0;
    n = (size_t)(eq - line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
    if (!n || n >= kn) return 0;
    memcpy(key, line, n); key[n] = 0;
    eq++;
    while (*eq == ' ' || *eq == '\t') eq++;
    for (i = 0; eq[i] && eq[i] != ';' && eq[i] != '\r' && eq[i] != '\n' && i + 1 < vn; i++) val[i] = eq[i];
    while (i && (val[i - 1] == ' ' || val[i - 1] == '\t')) i--;
    val[i] = 0;
    return 1;
}

static void st_fresh_ini_verdict(void)
{
    StepRow *r = st_new_row("fresh-ini-load", 'D');
    char exe[MAX_PATH], dir[MAX_PATH], def_ini[MAX_PATH + 32], dst_exe[MAX_PATH + 32],
         dst_ini[MAX_PATH + 32], cmd[MAX_PATH * 2], sect[64] = "", line[512], key[96], val[256],
         got[256], first_bad[160] = "";
    char *slash;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    FILE *f;
    int keys = 0, bad = 0, started;
    if (!r) return;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    snprintf(def_ini, sizeof def_ini, "%s", td5_ini_path());
    slash = strrchr(def_ini, '\\');
    if (!slash) slash = strrchr(def_ini, '/');
    if (slash) snprintf(slash + 1, sizeof def_ini - (size_t)(slash + 1 - def_ini), "td5re.ini.default");
    CreateDirectoryA("log", NULL);
    CreateDirectoryA("log/ini_fresh_check", NULL);
    GetFullPathNameA("log/ini_fresh_check", MAX_PATH, dir, NULL);
    snprintf(dst_exe, sizeof dst_exe, "%s\\td5re.exe", dir);
    snprintf(dst_ini, sizeof dst_ini, "%s\\td5re.ini", dir);
    DeleteFileA(dst_ini);
    if (!CopyFileA(exe, dst_exe, FALSE) || !CopyFileA(def_ini, dst_ini, FALSE)) {
        snprintf(r->note, sizeof r->note, "could not seed %.40s from %.40s", dir, def_ini);
        r->status = ST_FAIL; s_exit_code = 1;
        return;
    }
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    snprintf(cmd, sizeof cmd, "\"%s\"", dst_exe);
    SetEnvironmentVariableA("TD5RE_INI_LOAD_CHECK", "1");
    started = CreateProcessA(dst_exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, dir, &si, &pi);
    SetEnvironmentVariableA("TD5RE_INI_LOAD_CHECK", NULL);
    if (!started) {
        snprintf(r->note, sizeof r->note, "could not start the load check (%lu)", GetLastError());
        r->status = ST_FAIL; s_exit_code = 1;
        return;
    }
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 2);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    f = fopen(def_ini, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            char *e = strchr(p, ']');
            if (e) { *e = 0; snprintf(sect, sizeof sect, "%s", p + 1); }
            continue;
        }
        if (!sect[0] || !st_ini_value(p, key, sizeof key, val, sizeof val)) continue;
        keys++;
        GetPrivateProfileStringA(sect, key, "<missing>", got, sizeof got, dst_ini);
        {   /* GetPrivateProfileString keeps an inline "; comment": cut it like the default value */
            size_t i;
            for (i = 0; got[i]; i++) if (got[i] == ';') { got[i] = 0; break; }
            while (i && (got[i - 1] == ' ' || got[i - 1] == '\t' || got[i - 1] == 0)) { if (got[i - 1]) got[i - 1] = 0; i--; }
        }
        if (strcmp(got, val) != 0) {
            if (!bad) snprintf(first_bad, sizeof first_bad, "[%.24s] %.32s %.32s -> %.32s", sect, key, val, got);
            bad++;
        }
    }
    if (f) fclose(f);
    snprintf(r->note, sizeof r->note, "exit %lu, %d keys of td5re.ini.default, %d changed%s%.30s",
             code, keys, bad, bad ? ", first: " : "", first_bad);
    r->status = (code == 0 && keys > 20 && bad == 0) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

static void st_saveload_roundtrip_verdict(void)
{
    /* [round I IA item 8] it only checked "write ok, valid, read ok, valid": a loader that read nothing passed. Now the
     * cup header is planted with non-default values, written (A), the statics are cleared, A is loaded and synced back to
     * the game, every field must come back, and writing the loaded state again (B) must give A's bytes.
     * DEV control TD5RE_SELFTEST_PLANT_SAVE_SKIP_LOAD=1: the load is skipped (the row must FAIL). */
    static const char *k_path_a = "log/selftest_cup_roundtrip.ini", *k_path_b = "log/selftest_cup_roundtrip_b.ini";
    StepRow *r = st_new_row("save-load-roundtrip", 'D');
    const TD5_GameType o_gt = g_td5.game_type;
    const TD5_Difficulty o_diff = g_td5.difficulty;
    const int o_laps = g_td5.circuit_lap_count, o_traf = g_td5.traffic_enabled, o_cp = g_td5.checkpoint_timers_enabled;
    const int o_car = g_td5.car_index;
    int o_ai[6], i, write_ok, read_ok, valid, rws = -1, same = 0, field_bad = 0;
    TD5_Actor *o_act = NULL;   /* sync_cup_to_game unpacks the actor table (pointer block zeroed): keep the live actors */
    const int o_nact = td5_game_get_total_actor_count() < 14 ? td5_game_get_total_actor_count() : 14;
    for (i = 0; i < 6; i++) o_ai[i] = g_td5.ai_car_indices[i];
    if (!r) return;
    if (o_nact > 0 && (o_act = (TD5_Actor *)malloc(sizeof(TD5_Actor) * (size_t)o_nact)) != NULL)
        for (i = 0; i < o_nact; i++) { TD5_Actor *a = td5_game_get_actor(i); if (a) o_act[i] = *a; }

    g_td5.game_type = TD5_GAMETYPE_CHAMPIONSHIP;   /* planted: none of these is the menu default */
    g_td5.difficulty = (TD5_Difficulty)2;
    g_td5.circuit_lap_count = 4;
    g_td5.traffic_enabled = 1;
    g_td5.checkpoint_timers_enabled = 1;
    td5_save_sync_cup_from_game(3);
    write_ok = td5_save_write_cup_data(k_path_a);
    valid = td5_save_is_cup_valid(k_path_a);

    g_td5.game_type = TD5_GAMETYPE_SINGLE_RACE;    /* clear the game AND the save statics */
    g_td5.difficulty = (TD5_Difficulty)0;
    g_td5.circuit_lap_count = 0;
    g_td5.traffic_enabled = 0;
    g_td5.checkpoint_timers_enabled = 0;
    td5_save_sync_cup_from_game(0);

    read_ok = td5_env_int("TD5RE_SELFTEST_PLANT_SAVE_SKIP_LOAD", 0, 0, 1) ? 0 : td5_save_load_cup_data(k_path_a);
    td5_save_sync_cup_to_game(&rws);
    if (g_td5.game_type != TD5_GAMETYPE_CHAMPIONSHIP) field_bad |= 1;
    if ((int)g_td5.difficulty != 2) field_bad |= 2;
    if (g_td5.circuit_lap_count != 4) field_bad |= 4;
    if (g_td5.traffic_enabled != 1) field_bad |= 8;
    if (g_td5.checkpoint_timers_enabled != 1) field_bad |= 16;
    if (rws != 3) field_bad |= 32;
    td5_save_sync_cup_from_game(rws < 0 ? 0 : rws);
    if (td5_save_write_cup_data(k_path_b)) {
        FILE *fa = fopen(k_path_a, "rb"), *fb = fopen(k_path_b, "rb");
        if (fa && fb) {
            int ca, cb;
            same = 1;
            do { ca = fgetc(fa); cb = fgetc(fb); if (ca != cb) { same = 0; break; } } while (ca != EOF);
        }
        if (fa) fclose(fa);
        if (fb) fclose(fb);
    }

    g_td5.game_type = o_gt; g_td5.difficulty = o_diff; g_td5.circuit_lap_count = o_laps;
    g_td5.traffic_enabled = o_traf; g_td5.checkpoint_timers_enabled = o_cp; g_td5.car_index = o_car;
    for (i = 0; i < 6; i++) g_td5.ai_car_indices[i] = o_ai[i];
    if (o_act) {
        for (i = 0; i < o_nact; i++) { TD5_Actor *a = td5_game_get_actor(i); if (a) *a = o_act[i]; }
        free(o_act);
    }

    snprintf(r->note, sizeof(r->note), "write=%d valid=%d read=%d fields %s (mask 0x%x, race %d) rewrite %s", write_ok, valid,
             read_ok, field_bad ? "WRONG" : "back", field_bad, rws, same ? "identical" : "DIFFERS");
    r->status = (write_ok && valid && read_ok && !field_bad && same) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [round UA 2026-11-08] u1-rt-options: item 1 of round U.
 *  (a) GPU class -> LIGHTING tier (td5_perf_rt_class_tier, a pure function): a
 *      3070 at Mariano's 2560x1351 must land on MEDIUM, a 4070 at 1440p on
 *      HIGH but MEDIUM at 4K, 4090 HIGH at 4K, Radeon/unknown MEDIUM.
 *  (b) LIGHTING OPTIONS are LIVE: changing g_td5.ini.rt_* changes what the
 *      RT passes read on the very next call (they used to latch at first use,
 *      so a menu change needed a restart).
 *  (c) PERFORMANCE > LIGHTING MEDIUM really selects the half-res trace.
 * Env overrides (TD5RE_RT_RAYS ...) win by design, so (b)/(c) are skipped
 * (reported) when one is set. Restores every field it touches. */
static void st_rt_options_verdict(void)
{
    static const struct { const char *name; unsigned vram; int w, h, want; } k[] = {
        { "NVIDIA GeForce RTX 3070",     8192, 2560, 1351, TD5_QTIER_MEDIUM },
        { "NVIDIA GeForce RTX 3070",     8192, 1920, 1080, TD5_QTIER_MEDIUM },
        { "NVIDIA GeForce RTX 3090",    24576, 1920, 1080, TD5_QTIER_MEDIUM },
        { "NVIDIA GeForce RTX 4060",     8188, 1920, 1080, TD5_QTIER_MEDIUM },
        { "NVIDIA GeForce RTX 4070",    12282, 2560, 1440, TD5_QTIER_HIGH   },
        { "NVIDIA GeForce RTX 4070",    12282, 3840, 2160, TD5_QTIER_MEDIUM },
        { "NVIDIA GeForce RTX 4090",    24564, 3840, 2160, TD5_QTIER_HIGH   },
        { "NVIDIA GeForce RTX 5070 Ti", 16303, 2560, 1351, TD5_QTIER_HIGH   },
        { "AMD Radeon RX 7900 XTX",     24560, 1920, 1080, TD5_QTIER_MEDIUM },
        { "NVIDIA RTX A6000",           49140, 1920, 1080, TD5_QTIER_HIGH   },
        { "Some Future GPU",             8192, 1920, 1080, TD5_QTIER_MEDIUM },
    };
    StepRow *r = st_new_row("u1-rt-options", 'D');
    int i, n = (int)(sizeof(k) / sizeof(k[0])), tier_ok = 0, first_bad = -1;
    int live = -1, med = -1, env_set;
    char fail[96] = "";
    if (!r) return;
    for (i = 0; i < n; i++) {
        int got = td5_perf_rt_class_tier(k[i].name, k[i].vram, k[i].w, k[i].h);
        if (got == k[i].want) tier_ok++;
        else if (first_bad < 0) {
            first_bad = i;
            snprintf(fail, sizeof(fail), " BAD '%s' %dx%d -> %d want %d",
                     k[i].name, k[i].w, k[i].h, got, k[i].want);
        }
    }
    env_set = (getenv("TD5RE_RT_RAYS") || getenv("TD5RE_RT_SHADOW_HALF") ||
               getenv("TD5RE_RT_REFL_HALF") || getenv("TD5RE_RT_GI"));
    if (!env_set) {
        int s_rays = g_td5.ini.rt_shadow_rays, s_res = g_td5.ini.rt_shadow_res;
        int s_rq = g_td5.ini.rt_reflection_q, s_rr = g_td5.ini.rt_reflection_rng;
        int s_gi = g_td5.ini.rt_gi_quality, s_sp = g_td5.ini.rt_sun_probe;
        int s_lq = g_td5.ini.rt_light_quality, s_q = g_td5.ini.lighting_quality;
        live = 1;
        g_td5.ini.rt_shadow_rays = 8;  live &= (td5_rt_opt_shadow_rays() == 8);
        g_td5.ini.rt_shadow_rays = 1;  live &= (td5_rt_opt_shadow_rays() == 1);
        g_td5.ini.rt_shadow_res = 0;   live &= (td5_rt_opt_shadow_half() == 1);
        g_td5.ini.rt_shadow_res = 1;   live &= (td5_rt_opt_shadow_half() == 0);
        g_td5.ini.rt_reflection_q = 1; live &= (td5_rt_opt_refl_half() == 1 && td5_rt_opt_reflections() == 1);
        g_td5.ini.rt_reflection_q = 0; live &= (td5_rt_opt_reflections() == 0);
        g_td5.ini.rt_gi_quality = 0;   live &= (td5_rt_opt_gi_on() == 0);
        g_td5.ini.rt_gi_quality = 2;   live &= (td5_rt_opt_gi_on() == 1 && td5_rt_opt_gi_rays() == 4);
        g_td5.ini.rt_reflection_rng = 0; live &= (td5_rt_opt_refl_dist() < 5000.0f);
        g_td5.ini.rt_reflection_rng = 1; live &= (td5_rt_opt_refl_dist() > 40000.0f && td5_rt_opt_refl_dist() < 60000.0f);
        td5_perf_apply_lighting_tier(TD5_QTIER_MEDIUM, 0);
        med = (td5_rt_opt_shadow_half() == 1 && td5_rt_opt_refl_half() == 1 &&
               td5_rt_opt_gi_on() == 0 && td5_rt_opt_shadow_rays() == 1);
        g_td5.ini.rt_shadow_rays = s_rays; g_td5.ini.rt_shadow_res = s_res;
        g_td5.ini.rt_reflection_q = s_rq;  g_td5.ini.rt_reflection_rng = s_rr;
        g_td5.ini.rt_gi_quality = s_gi;    g_td5.ini.rt_sun_probe = s_sp;
        g_td5.ini.rt_light_quality = s_lq; g_td5.ini.lighting_quality = s_q;
    }
    snprintf(r->note, sizeof(r->note), "gpu-class %d/%d live-options=%s medium-halfres=%s%s",
             tier_ok, n, live < 0 ? "skip(env)" : (live ? "1" : "0"),
             med < 0 ? "skip(env)" : (med ? "1" : "0"), fail);
    r->status = (tier_ok == n && live != 0 && med != 0) ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [round F FC item 4] fc4-bench-rules: the lighting benchmark's tier pick and its first-boot gate
 * (td5_rt_bench.c), as pure functions: the pick per measured RT p95 against the budget, and that the boot run
 * fires only on an install never benchmarked, still on the auto tier, on a DXR GPU, outside tests and scripted
 * boots (a new GPU or resolution is not an input, so it never re-runs by surprise). */
static void st_rt_bench_rules_verdict(void)
{
    static const struct { float m, h; int want; } kp[] = {
        { 1.8f, 7.4f, TD5_QTIER_HIGH }, { 2.1f, 10.9f, TD5_QTIER_MEDIUM }, { 9.0f, 25.0f, TD5_QTIER_LOW },
        { -1.0f, -1.0f, -1 }, { 2.0f, -1.0f, TD5_QTIER_MEDIUM }, { -1.0f, 12.0f, -1 }, { 8.5f, 8.5f, TD5_QTIER_HIGH },
    };
    /* knob new-install dxr done now auto cli selftest scripted -> want */
    static const int kb[][10] = {
        { 1, 1, 1, 0, 2, 2, 0, 0, 0, 1 }, { 0, 1, 1, 0, 2, 2, 0, 0, 0, 0 }, { 1, 0, 1, 0, 2, 2, 0, 0, 0, 0 },
        { 1, 1, 0, 0, 2, 2, 0, 0, 0, 0 }, { 1, 1, 1, 1, 2, 2, 0, 0, 0, 0 }, { 1, 1, 1, 2, 2, 2, 0, 0, 0, 0 },
        { 1, 1, 1, 0, 3, 2, 0, 0, 0, 0 }, { 1, 1, 1, 0, 2, 2, 1, 0, 0, 0 }, { 1, 1, 1, 0, 2, 2, 0, 1, 0, 0 },
        { 1, 1, 1, 0, 2, 2, 0, 0, 1, 0 },
    };
    StepRow *r = st_new_row("fc4-bench-rules", 'D');
    int i, np = (int)(sizeof kp / sizeof kp[0]), nb = (int)(sizeof kb / sizeof kb[0]), okp = 0, okb = 0;
    char bad[80] = "";
    if (!r) return;
    for (i = 0; i < np; i++) {
        int got = td5_rt_bench_pick(kp[i].m, kp[i].h, 8.5f);
        if (got == kp[i].want) okp++;
        else if (!bad[0]) snprintf(bad, sizeof bad, " BAD pick %.1f/%.1f -> %d want %d", (double)kp[i].m, (double)kp[i].h, got, kp[i].want);
    }
    for (i = 0; i < nb; i++) {
        const int *b = kb[i];
        int got = td5_rt_bench_boot_wanted(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8]);
        if (got == b[9]) okb++;
        else if (!bad[0]) snprintf(bad, sizeof bad, " BAD boot case %d -> %d", i, got);
    }
    {   /* the first-boot run is OFF unless TD5RE_RT_BENCH_BOOT=1 (conservative default) */
        const char *e = getenv("TD5RE_RT_BENCH_BOOT");
        int def_off = (e && e[0]) ? 1 : (td5_rt_bench_boot_knob() == 0);
        snprintf(r->note, sizeof r->note, "pick %d/%d boot-gate %d/%d boot-default %s%s", okp, np, okb, nb,
                 (e && e[0]) ? "skip(env)" : (def_off ? "off" : "ON"), bad);
        r->status = (okp == np && okb == nb && def_off) ? ST_PASS : ST_FAIL;
    }
    if (r->status == ST_FAIL) s_exit_code = 1;
}

/* [round G GC item 6] g6-bench-target: the lighting benchmark aims for the monitor's refresh rate. The budget is
 * 8.5 ms at 60 Hz scaled by 60 / hz (144 Hz -> 3.54 ms), and with TD5RE_RT_BENCH_TARGET_FPS unset the target is the
 * refresh td5_plat_display_refresh_hz reads (60 when it reads 0). */
static void st_rt_bench_target_verdict(void)
{
    StepRow *r = st_new_row("g6-bench-target", 'D');
    const char *e = getenv("TD5RE_RT_BENCH_TARGET_FPS");
    float b60, b144, b0;
    int hz, tgt, ok;
    if (!r) return;
    b60 = td5_rt_bench_budget_for_hz(60); b144 = td5_rt_bench_budget_for_hz(144); b0 = td5_rt_bench_budget_for_hz(0);
    hz = td5_plat_display_refresh_hz();
    tgt = td5_rt_bench_target_hz();
    ok = b60 > 8.49f && b60 < 8.51f && b144 > 3.53f && b144 < 3.55f && b0 > 8.49f && b0 < 8.51f;
    if (!(e && e[0])) ok = ok && tgt == (hz > 0 ? hz : 60);
    snprintf(r->note, sizeof r->note, "budget 60Hz %.2f 144Hz %.2f unknown %.2f ms; monitor %d Hz -> target %d fps%s",
             (double)b60, (double)b144, (double)b0, hz, tgt, (e && e[0]) ? " (TD5RE_RT_BENCH_TARGET_FPS set)" : "");
    r->status = ok ? ST_PASS : ST_FAIL;
    if (r->status == ST_FAIL) s_exit_code = 1;
}

static void st_write_report(void)
{
    FILE *f;
    char rpath[600];
    int i, n_pass = 0, n_warn = 0, n_fail = 0, n_skip = 0;

    CreateDirectoryA("log", NULL);

    st_degradation_verdicts();
    st_rt_options_verdict();   /* [round UA] u1-rt-options */
    st_rt_bench_rules_verdict();   /* [round F FC item 4] fc4-bench-rules */
    st_rt_bench_target_verdict();   /* [round G GC item 6] g6-bench-target */
    st_i18n_verdict();
    st_chaos_pad_fold_verdict();   /* [CHAOS CO-OP] pad-seat input fold (no pads needed) */
    st_saveload_roundtrip_verdict();
    st_cli_not_saved_verdict();
    st_fresh_ini_verdict();   /* [round F FA] */
    st_options_persist_verdict();   /* [round I IA item 9] */
    /* net-loopback REMOVED 2026-09-29 on purpose: its INADDR_ANY bind raised the
     * Windows firewall prompt every run. Network is out of selftest scope --
     * do not reintroduce socket-opening checks here. */
    st_mp_lobby_verdict();
    st_mp_drag_leak_verdict();   /* [MP DRAG LEAK FIX 2026-10-01] */
    if (s_row_overflow > 0) {   /* [round I IA item 1] the kept last slot: never a silent drop */
        StepRow *r = &s_rows[s_row_count++];
        memset(r, 0, sizeof(*r));
        snprintf(r->name, sizeof(r->name), "suite-report-overflow");
        r->kind = 'D';
        r->status = ST_FAIL;
        r->nav_reached = r->nav_navigable = -1;
        snprintf(r->note, sizeof(r->note), "%d row(s) past the report's %d were not recorded (verdicts lost)",
                 s_row_overflow, s_row_cap);
        s_exit_code = 1;
    }

    for (i = 0; i < s_row_count; i++) {
        if (s_rows[i].status == ST_PASS && s_rows[i].skipped) n_skip++;
        else if (s_rows[i].status == ST_PASS) n_pass++;
        else if (s_rows[i].status == ST_WARN) n_warn++;
        else n_fail++;
    }

    /* [round G GA] the report goes to the log folder next to the exe (td5_plat_log_dir), like every other log:
     * a copy of the exe run with the worktree as its cwd (parallel launches) wrote into the worktree's log/ */
    {
        const char *ld = td5_plat_log_dir();
        snprintf(rpath, sizeof rpath, "%sselftest_report.csv", ld && ld[0] ? ld : "log/");
    }
    f = fopen(rpath, "w");
    if (f) {
        fprintf(f, "idx,kind,name,status,note,load_ms,run_ms,frames,avg_ms,"
                   "p95_ms,max_ms,sim_ticks,buttons,nav_reached,nav_navigable,"
                   "ws_kb,ws_peak_kb,priv_kb,gdi,user,handles,heap_allocs,"
                   "heap_frees,d_warns,d_errs\n");
        for (i = 0; i < s_row_count; i++) {
            StepRow *r = &s_rows[i];
            fprintf(f, "%d,%c,%s,%s,\"%s\",%u,%u,%u,%.2f,%.1f,%u,%d,%d,%d,%d,"
                       "%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u\n",
                    i, r->kind, r->name, st_row_status_str(r), r->note,
                    r->load_ms, r->run_ms, r->frames, r->avg_ms, r->p95_ms,
                    r->max_ms, r->sim_ticks, r->buttons, r->nav_reached,
                    r->nav_navigable, r->ws / 1024, r->ws_peak / 1024,
                    r->priv_b / 1024, r->gdi, r->user_obj, r->handles,
                    r->heap_allocs, r->heap_frees, r->d_warns, r->d_errs);
        }
        fclose(f);
    }

    {
        const char *ld = td5_plat_log_dir();
        snprintf(rpath, sizeof rpath, "%sselftest_report.md", ld && ld[0] ? ld : "log/");
    }
    f = fopen(rpath, "w");
    if (f) {
        fprintf(f, "# TD5RE self-test report\n\n");
        fprintf(f, "Suite: **%s** — %d steps: **%d PASS / %d WARN / %d FAIL / %d SKIP** "
                   "— exit code %d — total %u s\n\n",
                g_td5.ini.selftest_suite ? "full" : "smoke",
                s_row_count, n_pass, n_warn, n_fail, n_skip, s_exit_code,
                (td5_plat_time_ms() - s_suite_start_ms) / 1000);
        fprintf(f, "| # | step | status | note | load ms | avg/p95/max frame ms "
                   "| WS MB | GDI | handles | dWARN/dERR |\n");
        fprintf(f, "|---|------|--------|------|---------|----------------------"
                   "|-------|-----|---------|------------|\n");
        for (i = 0; i < s_row_count; i++) {
            StepRow *r = &s_rows[i];
            fprintf(f, "| %d | %s | %s | %s | %u | %.1f / %.0f / %u | %.1f | %u | %u | %u/%u |\n",
                    i, r->name, st_row_status_str(r), r->note, r->load_ms,
                    r->avg_ms, r->p95_ms, r->max_ms,
                    (double)r->ws / (1024.0 * 1024.0), r->gdi, r->handles,
                    r->d_warns, r->d_errs);
        }
        fprintf(f, "\nThresholds: private bytes +%d MB early-vs-late, frame "
                   "drift %d%%, GDI +%d, handles +%d (env TD5RE_SELFTEST_*).\n",
                s_ws_mb_per_rep, s_frame_drift_pct, s_gdi_growth, s_handle_growth);
        fclose(f);
    }

    TD5_LOG_I(LOG_TAG, "REPORT: %d steps, %d PASS / %d WARN / %d FAIL / %d SKIP -> exit %d "
              "(log/selftest_report.csv|.md)",
              s_row_count, n_pass, n_warn, n_fail, n_skip, s_exit_code);
}

/* ------------------------------------------------------------------------
 * Boot
 * ---------------------------------------------------------------------- */

void td5_selftest_boot(void)
{
    if (!g_td5.ini.selftest_enabled) return;

    /* Harness baseline — a bare --SelfTest=1 must be a complete invocation. */
    g_td5.ini.skip_intro     = 1;
    g_td5.ini.log_enabled    = 1;
    /* Pin to INFO exactly: the suite needs its own INF lines, and DEBUG
     * (MinLevel=0) floods gigabytes per run — the render page_blend spam
     * alone wrote 2.3 GB in one full-suite session. */
    g_td5.ini.log_min_level  = 1;
    g_td5.ini.log_frontend   = 1;
    g_td5.ini.log_race       = 1;
    g_td5.ini.log_engine     = 1;
    /* Parallel-session audio hygiene: SFX, music and the internet radio all muted (Mariano 2026-12-02:
     * the radio and the music played under every suite). The INI values are kept for
     * td5_ini_persist_options, so a suite run never saves the mute. */
    td5_ini_session_override(&g_td5.ini.sfx_volume, 0);
    td5_ini_session_override(&g_td5.ini.music_volume, 0);
    td5_ini_session_override(&g_td5.ini.radio_volume, 0);
    /* [round F FA] No outbound connection either (standing "no network in tests"):
     * the radio is not even initialised (a muted radio no longer connects anyway),
     * and the free-roam / geo map tile client starts no worker (cache only). Session
     * values: nothing is written to td5re.ini. */
    td5_ini_session_override(&g_td5.ini.radio_enabled, 0);
    _putenv("TD5RE_GEO_TILES_OFFLINE=1");
    g_td5.ini.debug_overlay  = 1;
    g_td5.ini.auto_throttle  = 1;      /* slot-0 synthetic driver */
    g_td5.ini.tutorial_overlay = 0;    /* would block on "press to start" w/ a pad */
    /* [NEW SUITE 2026-08-07] Suite CONSTANTS — pinned once here, never per row:
     * police ON, 3D-collisions ON, car toughness OFF (3), deformation HIGH (2).
     * Captured into s_base below so st_reset_scenario_fields keeps them. Damage
     * on/off, lane assist, difficulty, timers, gearbox vary per row. */
    g_td5.ini.cops                 = 1;
    g_td5.ini.collisions           = 1;
    g_td5.ini.car_damage_toughness = 3;
    g_td5.ini.car_damage_deform    = 2;
    /* [round F FD wrecks] the HUD bar + knockout sub-toggle. It was read from td5re.ini, so the
     * fdw2-4 rows (which lift toughness to 1) only knocked out a planted wreck where the ini had
     * CarDamageBar=1: a fresh worktree's ini with 0 failed all three. Inert while toughness = 3. */
    g_td5.ini.car_damage_bar       = 1;
    g_td5.ini.auto_race      = 0;      /* the director owns race launches */
    g_td5.ini.player_is_ai   = 0;
    g_td5.ini.race_trace_enabled = 0;  /* no CSV trace; the suite has its own report */
    /* [SELFTEST DETERMINISM] Pin the CRT race seed (0x1A2B3C4D) for every race
     * init so traffic/AI RNG reproduces run-to-run — the invariant damage
     * checker + auto-isolate depend on "same config -> same run". Independent
     * of race_trace_enabled (no CSV overhead). Disable to A/B against RNG:
     * TD5RE_SELFTEST_DETERMINISTIC=0. */
    g_td5.ini.selftest_deterministic =
        td5_env_int("TD5RE_SELFTEST_DETERMINISTIC", 1, 0, 1);
    g_td5.ini.start_screen   = TD5_SCREEN_MAIN_MENU;  /* boot straight to the menu */
    _putenv("TD5RE_NAV_SELFTEST=1");   /* per-screen nav reachability check */

    /* Base snapshot for scenario resets. */
    s_base_paint_active  = g_td5.ini.paint_active;   /* [round I IA item 5] */
    s_base.car           = g_td5.ini.default_car;
    s_base.game_type     = g_td5.ini.default_game_type;
    s_base.traffic       = g_td5.ini.traffic;
    s_base.cops          = g_td5.ini.cops;
    s_base.laps          = g_td5.ini.laps;
    s_base.opponents     = g_td5.ini.default_opponents;
    s_base.players       = g_td5.ini.default_players;
    s_base.spectate      = 0;
    s_base.player_is_ai  = 0;
    s_base.auto_throttle = 1;
    s_base.fast_forward  = 1.0f;

    /* Knobs. */
    /* Races run at 8x by default: physics is fixed-timestep, so higher FF
     * just drains more sim ticks per render frame (the trace fast-forward
     * path bypasses the 4-tick spiral-of-death cap); the ticks themselves
     * are identical. Frame-time metrics stay comparable because every
     * scenario in a session runs at the same FF. Override: TD5RE_SELFTEST_FF. */
    s_ff              = td5_env_float("TD5RE_SELFTEST_FF", 8.0f, 1.0f, 16.0f);
    s_scenario_ff     = s_ff;   /* per-scenario .ff override refines this in apply */
    /* [GPU TDR guard] The first heavy race frames create the SSR/shadow render
     * targets and upload race textures for the (large) window RT. At the 8x
     * suite FF those cold frames can flush >2s of GPU work into a single
     * Present and trip the Windows TDR watchdog -> DXGI_ERROR_DEVICE_HUNG
     * (observed: first race, present-time, rt=2560x1351). Running the first
     * ~1.5s of every race at FF=1 lets those uploads settle at a safe pace,
     * then we ramp to the suite FF. Set to 0 to disable (reproduce the hang). */
    s_race_warmup_ms  = td5_env_int("TD5RE_SELFTEST_RACE_WARMUP_MS", 1500, 0, 10000);
    /* [GPU TDR guard, cont.] Pin the harness to LOWLIGHTING (Quality=0). The suite
     * validates the SIM (RT is render-only), frontend nav, and degradation -- none of which need RT. But
     * ray-traced HIGH adds the SSR/shadow/reflection dispatches (and, with the
     * bindless textured reflections, per-pixel texture sampling) on top of the
     * already-heavy 8x-FF cold frames the warmup above guards -- enough extra GPU
     * work per Present to trip the TDR watchdog (DEVICE_HUNG) even with the warmup.
     * Running the behavioral gate in LOW keeps it render-stable; RT HIGH is
     * verified separately via framedumps. TD5RE_RT=1 still forces HIGH for anyone
     * deliberately stress-testing RT under the suite. */
    g_td5.ini.lighting_quality = 0;
    td5_rt_set_quality(0);
    s_ws_mb_per_rep   = td5_env_int("TD5RE_SELFTEST_LEAK_MB", 24, 1, 1024);
    s_frame_drift_pct = td5_env_int("TD5RE_SELFTEST_FRAME_DRIFT_PCT", 15, 1, 500);
    s_gdi_growth      = td5_env_int("TD5RE_SELFTEST_GDI_GROWTH", 100, 1, 100000);
    s_handle_growth   = td5_env_int("TD5RE_SELFTEST_HANDLE_GROWTH", 200, 1, 100000);
    s_allow_errors    = td5_env_flag_off("TD5RE_SELFTEST_ALLOW_ERRORS");
    /* [NEW SUITE] invariant damage thresholds (raw fixed-point units; generous
     * so only catastrophic states trip them). world/vel are 24.8, speed 8.8. */
    s_inv_max_world = td5_env_int("TD5RE_SELFTEST_INV_WORLD", 0x40000000, 0x100000, 2000000000);
    /* [round I IA item 6] FAIL limits at about 2x the p99 of the master full suite (2026-12-08, 247 rows, 103 with the
     * invariant note: speed p99 826 / max 865, jump p99 861 / max 1225 display units per tick, airborne p99 44 / max 74). Were 65536 / 16384 / 450: nothing short of
     * an overflow could trip them. The env knobs still set the old values for an A/B. */
    s_inv_max_jump  = td5_env_int("TD5RE_SELFTEST_INV_JUMP",  ST_INV_JUMP_FAIL << 8, 0x10000 >> 4, 2000000000);
    s_inv_max_vel   = td5_env_int("TD5RE_SELFTEST_INV_VEL",   0x00800000, 0x1000,  2000000000);
    s_inv_max_speed = td5_env_int("TD5RE_SELFTEST_INV_SPEED", ST_INV_SPEED_FAIL << 8, 0x1000,  2000000000);
    s_inv_max_air   = td5_env_int("TD5RE_SELFTEST_INV_AIR",   ST_INV_AIR_FAIL, 10, 100000);
    s_inv_warn_speed = td5_env_int("TD5RE_SELFTEST_WARN_SPEED", 1200, 0, 2000000000);
    s_inv_warn_jump  = td5_env_int("TD5RE_SELFTEST_WARN_JUMP",  1500, 0, 2000000000);   /* was 8000, above the FAIL limit now */
    /* [NEW SUITE] optional dwell on the first menu before phases start, so a
     * screen recorder can be armed. Default 0 = start immediately. */
    s_start_delay_ms = td5_env_int("TD5RE_SELFTEST_START_DELAY_MS", 0, 0, 60000);
    s_race_ticks     = (g_td5.ini.selftest_race_ticks > 0)
                        ? g_td5.ini.selftest_race_ticks : 450;

    /* [round I IA item 1] DEV: TD5RE_SELFTEST_MAX_ROWS=N lowers the report cap (proves an overflow FAILS) */
    s_row_cap = td5_env_int("TD5RE_SELFTEST_MAX_ROWS", ST_MAX_ROWS - 1, 1, ST_MAX_ROWS - 1);
    s_row_overflow = 0;
    {   /* [round I IA item 2] table check: .mp_mode 0 is an MP RACE launch, so a row that says 0 with no MP panes is
         * a row that forgot it (68 did): FAIL the suite with their names */
        int i, n = 0;
        size_t used;
        used = (size_t)snprintf(s_table_err, sizeof s_table_err, "row table: .mp_mode 0 without MP panes:");
        for (i = 0; i < ST_RACE_COUNT; i++) {
            const RaceScenario *t = &k_races[i];
            if (t->mp_mode == 0 && t->mp_ai_players <= 0 && t->players < 2) {
                n++;
                TD5_LOG_E(LOG_TAG, "row table: '%s' has .mp_mode 0 (MP RACE) and no MP panes: set .mp_mode=-1", t->name);
                if (used < sizeof s_table_err - 1)
                    used += (size_t)snprintf(s_table_err + used, sizeof s_table_err - used, " %s", t->name);
            }
        }
        if (n == 0) s_table_err[0] = 0;
    }
    s_n_races   = g_td5.ini.selftest_suite ? ST_RACE_COUNT : ST_SMOKE_RACES;
    s_n_screens = g_td5.ini.selftest_suite ? ST_SCREEN_COUNT_FULL : ST_SMOKE_SCREENS;
    {   /* [roam F8] DEV row filter */
        const char *only = getenv("TD5RE_SELFTEST_ROWS");
        s_row_map_on = 0;
        s_no_rows_why[0] = 0;
        if (only && only[0]) {
            int i, n = 0;
            for (i = 0; i < ST_RACE_COUNT; i++) {
                const char *q = strstr(only, k_races[i].name);
                const size_t ln = strlen(k_races[i].name);
                while (q && !((q == only || q[-1] == ',') && (q[ln] == ',' || q[ln] == 0))) q = strstr(q + 1, k_races[i].name);
                if (q) s_row_map[n++] = i;
            }
            {   /* [round G GC item 1] DEV soak: TD5RE_SELFTEST_ROWS_REPEAT=N runs the filtered rows N times in this one
                 * process (free roam RT, then the races, again and again: the order the BLAS pool hang needed) */
                const int rep = td5_env_int("TD5RE_SELFTEST_ROWS_REPEAT", 1, 1, 64);
                int r, k, n0 = n;
                for (r = 1; r < rep; r++)
                    for (k = 0; k < n0 && n < ST_RACE_COUNT; k++) s_row_map[n++] = s_row_map[k];
            }
            s_row_map_on = 1;
            s_n_races = n;
            /* [round I IA2] DEV TD5RE_SELFTEST_ROWS_SCREENS=1: the full screen walk runs first, as in the full suite
             * (the screen steps' side effects reach the named rows) */
            s_n_screens = td5_env_int("TD5RE_SELFTEST_ROWS_SCREENS", 0, 0, 1) ? ST_SCREEN_COUNT_FULL : 0;
            TD5_LOG_W(LOG_TAG, "TD5RE_SELFTEST_ROWS=%s: %d race row(s), no screens", only, n);
            {   /* [round X item 3] name every filter token that matches no row */
                const char *t = only;
                while (*t) {
                    const char *e = strchr(t, ',');
                    size_t tl = e ? (size_t)(e - t) : strlen(t);
                    int hit = 0;
                    for (i = 0; i < ST_RACE_COUNT && tl > 0; i++)
                        if (strlen(k_races[i].name) == tl && strncmp(k_races[i].name, t, tl) == 0) { hit = 1; break; }
                    if (!hit && tl > 0) {
                        TD5_LOG_E(LOG_TAG, "TD5RE_SELFTEST_ROWS: '%.*s' matches no race row", (int)tl, t);
                        /* [round I IA item 7] a typo ran the other rows and passed: now the run FAILS before any row */
                        if (!s_no_rows_why[0])
                            snprintf(s_no_rows_why, sizeof s_no_rows_why,
                                     "TD5RE_SELFTEST_ROWS: '%.*s' matches no race row", (int)(tl > 100 ? 100 : tl), t);
                    }
                    if (!e) break;
                    t = e + 1;
                }
            }
            if (n == 0)
                snprintf(s_no_rows_why, sizeof s_no_rows_why,
                         "TD5RE_SELFTEST_ROWS=%.100s matches no race row", only);
        } else {   /* [round G GA] the suites skip named_only rows */
            int i, n = 0, skipped = 0;
            for (i = 0; i < s_n_races; i++) {
                if (k_races[i].named_only) { skipped++; continue; }
                s_row_map[n++] = i;
            }
            if (skipped > 0) {
                s_row_map_on = 1;
                s_n_races = n;
                TD5_LOG_I(LOG_TAG, "suite: %d named-only row(s) skipped (run them with TD5RE_SELFTEST_ROWS)", skipped);
            }
        }
    }
    if (td5_env_int("TD5RE_SELFTEST_SCREENS_ONLY", 0, 0, 1)) {   /* [round I IA item 6/9] DEV: the full screen walk alone */
        s_n_screens = ST_SCREEN_COUNT_FULL;
        s_n_races = 0;
        s_row_map_on = 0;
        TD5_LOG_W(LOG_TAG, "TD5RE_SELFTEST_SCREENS_ONLY: %d screens, no races", s_n_screens);
    }
    {   /* [round X item 3] TD5RE_SELFTEST_ONLY that matches no row: same clean fail */
        const char *only = getenv("TD5RE_SELFTEST_ONLY");
        if (only && only[0] && !s_no_rows_why[0]) {
            int i, n = 0;
            for (i = 0; i < s_n_races; i++)
                if (strstr(k_races[s_row_map_on ? s_row_map[i] : i].name, only)) n++;
            if (n == 0) {
                TD5_LOG_E(LOG_TAG, "TD5RE_SELFTEST_ONLY: '%s' matches no race row", only);
                snprintf(s_no_rows_why, sizeof s_no_rows_why,
                         "TD5RE_SELFTEST_ONLY=%.100s matches no race row", only);
            }
        }
    }

    st_env_snapshot();                                  /* [round I IA2] */
    s_active = 1;
    s_phase  = PH_WAIT_FIRST_MENU;
    s_sub    = SS_ENTER;
    s_step   = 0;
    s_suite_start_ms    = td5_plat_time_ms();
    {   /* [integ roamS] scaled with the row list (st_row_max_ms), never below the old 900 s; the env knob wins */
        const char *ov = getenv("TD5RE_SELFTEST_TIMEOUT_S");
        uint32_t ms = 120000u + (uint32_t)s_n_screens * 15000u;
        int i;
        for (i = 0; i < s_n_races; i++) ms += st_row_max_ms(&k_races[s_row_map_on ? s_row_map[i] : i]);
        if (ms < 900000u) ms = 900000u;
        if (ov && ov[0]) ms = (uint32_t)td5_env_int("TD5RE_SELFTEST_TIMEOUT_S", 900, 60, 7200) * 1000u;
        s_suite_deadline_ms = s_suite_start_ms + ms;
        TD5_LOG_I(LOG_TAG, "suite deadline %u s (%s)", ms / 1000u, ov && ov[0] ? "TD5RE_SELFTEST_TIMEOUT_S" : "row list");
    }

    TD5_LOG_I(LOG_TAG, "suite armed: %s (%d screens + %d races), race_ticks=%d "
              "ff=%.1f leak_limit=%dMB drift=%d%%",
              g_td5.ini.selftest_suite ? "full" : "smoke",
              s_n_screens, s_n_races, s_race_ticks, s_ff, s_ws_mb_per_rep,
              s_frame_drift_pct);
}

int td5_selftest_active(void)   { return s_active; }
int td5_selftest_exit_code(void) { return s_active ? s_exit_code : 0; }

/* ------------------------------------------------------------------------
 * Per-frame director
 * ---------------------------------------------------------------------- */

static void st_suite_finish(void)
{
    st_write_report();
    td5_plat_set_window_title(s_exit_code ? "TD5RE SELFTEST: FAIL"
                                          : "TD5RE SELFTEST: PASS");
    s_phase = PH_DONE;
    g_td5.quit_requested = 1;
}

/* Advance to the next step of the current phase (or the next phase). */
static void st_next_step(void)
{
    s_step++;
    s_sub = SS_ENTER;
    if (s_phase == PH_SCREENS && s_step >= s_n_screens) {
        s_phase = PH_RACES;
        s_step = 0;
    }
    if (s_phase == PH_RACES && s_step >= s_n_races + s_iso_count) {
        s_phase = PH_REPORT;
    }
}

static void st_tick_screens(uint32_t now)
{
    const ScreenStep *sc = &k_screens_full[s_step];
    StepRow *row = (s_row_count > 0 &&
                    s_rows[s_row_count - 1].kind == 'S' &&
                    strcmp(s_rows[s_row_count - 1].name, sc->name) == 0)
                   ? &s_rows[s_row_count - 1] : NULL;

    /* A screen step must never leave the MENU state; if something (attract
     * timer, stray input) launched a race, fail the step and recover. */
    if (g_td5.game_state == TD5_GAMESTATE_RACE) {
        td5_game_selftest_end_race();
        if (row) st_finish_row(row, ST_FAIL, "unexpected race launch");
        st_next_step();
        return;
    }
    if (g_td5.game_state != TD5_GAMESTATE_MENU) return;  /* intro etc. */

    switch (s_sub) {
    case SS_ENTER:
        st_env_restore();                            /* [round I IA2] a screen's putenv must not reach the next step */
        st_begin_step(sc->name, 8000);
        row = st_new_row(sc->name, 'S');
        if (row) row->repeat_group = 0;
        if (sc->inject_results)
            td5_game_inject_demo_results();
        td5_frontend_set_screen((TD5_ScreenIndex)sc->screen);
        s_settle_frames = 0;
        s_sub = SS_SCREEN_SETTLE;
        break;

    case SS_SCREEN_SETTLE:
        s_settle_frames++;
        /* Settled: we are on the target screen and its slide-in finished —
         * or the 90-frame fallback for screens that never set the flag
         * (same rule frontend_nav_selftest_maybe uses, with margin). */
        if ((td5_frontend_get_screen() == (TD5_ScreenIndex)sc->screen &&
             td5_frontend_selftest_settled()) ||
            s_settle_frames >= 90 ||
            (int32_t)(now - s_step_deadline_ms) >= 0) {
            if (row) row->load_ms = now - s_step_start_ms;
            s_dwell_frames = 0;
            s_sub = SS_SCREEN_DWELL;
        }
        break;

    case SS_SCREEN_DWELL:
        s_dwell_frames++;
        if (s_dwell_frames >= 45 || (int32_t)(now - s_step_deadline_ms) >= 0) {
            int cur = (int)td5_frontend_get_screen();
            int nscr = -1, nreach = -1, nnav = -1;
            int status = ST_PASS;
            char note[120] = "";
            if (row) {
                row->buttons = td5_frontend_selftest_button_count();
                td5_frontend_selftest_nav_result(&nscr, &nreach, &nnav);
                /* [round I IA item 6] DEV control of the verdict: TD5RE_SELFTEST_PLANT_NAV_MISS=1 counts one button fewer
                 * reached (what a real unreachable button reports): the row must FAIL */
                if (nnav > 0 && td5_env_int("TD5RE_SELFTEST_PLANT_NAV_MISS", 0, 0, 1)) nreach = nnav - 1;
                if (nscr == sc->screen) {
                    row->nav_reached   = nreach;
                    row->nav_navigable = nnav;
                    if (nnav > 0 && nreach < nnav) {
                        /* [round I IA item 6] a button the pad cannot reach is the bug this row exists for: FAIL */
                        status = ST_FAIL;
                        snprintf(note, sizeof(note),
                                 "nav reached %d/%d buttons", nreach, nnav);
                    }
                } else if (cur == sc->screen && !sc->allow_redirect && row->buttons > 0) {   /* 0 buttons: nothing to walk
                                                                                                   * (EXTRAS GALLERY, NAME ENTRY) */
                    /* [round I IA item 6] on the screen but the nav check never judged it (its last result is for
                     * screen nscr): the settle fell back on its frame count and the row checked nothing. FAIL. */
                    status = ST_FAIL;
                    snprintf(note, sizeof(note), "nav check never ran on this screen (last result: screen %d)", nscr);
                }
                if (cur != sc->screen) {
                    /* Screens like LEGAL auto-advance; table-flagged entries
                     * (cup screens without a live cup) bounce by design. */
                    if (!sc->allow_redirect && status < ST_WARN) status = ST_WARN;
                    snprintf(note, sizeof(note), "redirected to screen %d%s",
                             cur, sc->allow_redirect ? " (expected)" : "");
                }
                st_finish_row(row, status, note);
            }
            st_next_step();
        }
        break;

    default:
        s_sub = SS_ENTER;
        break;
    }
}

/* ============================================================ [round VE] v12 rows ===== */
static struct {
    int      done, status, phase;
    char     note[120];
    uint32_t fin_ms, t0, phase_ms;
    long     ticks;            /* the race's time at the line (30 Hz ticks) */
    uint32_t hash;
    double   len;
    int      rank;             /* 1-based, 0 = solo */
    int      shots;            /* bit per in-race frame taken */
    int      settle, key_rel;
    int32_t  prim; int fpos;   /* what the results screen holds for slot 0 */
    char     labels[160];
    int      nbtn, dmask;
    int      mp;               /* the split-screen post-race menu */
    int      check;            /* 12 RACE AGAIN, 13 SELECT NEW CAR, 14 VIEW RACE DATA then QUIT */
    int      viewed;           /* 14: VIEW RACE DATA done */
    int      car0;             /* the first race's car */
    char     tag[12];
    /* [round F FB] 15: VIEW REPLAY to its end, the results again, then RACE AGAIN */
    int      replayed;         /* the replay ran to the results */
    int32_t  prim2;            /* the results' slot 0 time after the replay */
    uint32_t rep_t0;
    int      rep_shots;
    int      need_rebase;      /* the circuit row: the recording must span origin moves */
    /* [round F FB item 2] 16 / 17: time trial */
    TD5_RoamTTInfo tti;
    TD5_ReplayGhostStats gst;
    int      tt_line;          /* the results screen carried the verdict line */
    uint32_t rec_hash;         /* the race's place-frame hash (the sim never sees the ghost) */
    /* [round F FB item 3] 18: city cop chase */
    int      cc_chk;
    int      cc_st[6];         /* TD5_CC_* per slot, last seen in the race */
    int      cc_oc[6];         /* the results' COP / BUSTED / ESCAPED per slot */
    int      cc_kills[6];      /* arrests per cop */
    int      cc_wanted;        /* the results screen ran with wanted mode on (CHASE RESULTS) */
    int      cc_infect_cop;    /* slot 2 became a cop AND drove in COP MODE */
    int      cc_rams;          /* rams by cops (any suspect), last seen */
    TD5_ReplayRoamStats rs;
    /* [round G GE] */
    int      ge;               /* RaceScenario.ge_check */
    int      traf_max;         /* most traffic + cops on the road during the race (the recorder's count) */
    int      ge_shots, ge_shot_at, ge_seen_shots;   /* tv camera frames taken, the play index of the next, shots seen */
    int      ge_chase_at;      /* the play index of the chase-camera frame */
    int      ge_street;        /* street-shot frames taken (4 at most) */
    TD5_RoamTvcamStats tv;
} s_ve;

/* [round I IA item 3] the flow's status. DEV control TD5RE_SELFTEST_PLANT_ROAM_FAIL=1: the roam drive's verdict is
 * forced to FAIL in st_roam_capture, and the row must FAIL even though the flow passes. */
static int st_ve_status_planted(void) { return s_ve.status; }

static void st_ve_shot(const char *what)
{
    char path[512];
    const char *dir = td5_plat_log_dir();
    snprintf(path, sizeof path, "%sv12_%s_%s.png", dir ? dir : "", s_ve.tag, what);
    td5_plat_request_frame_dump(path);
    TD5_LOG_I(LOG_TAG, "v12: frame dump %s", path);
}

static void st_ve_reset(const RaceScenario *sc)
{
    memset(&s_ve, 0, sizeof s_ve);
    s_ve.check = sc ? sc->ve_check : 12;
    s_ve.need_rebase = sc && sc->ve_check == 15 && sc->roam == 8;
    s_ve.cc_chk = sc ? sc->cc_check : 0;
    s_ve.ge = sc ? sc->ge_check : 0;   /* [round G GE] */
    snprintf(s_ve.tag, sizeof s_ve.tag, "%s", s_ve.check == 18 ? (s_ve.cc_chk == 1 ? (sc && sc->roam == 8 ? "cc_circ" : "cc_solo") : s_ve.cc_chk == 2 ? "cc_escape"
             : s_ve.cc_chk == 3 ? "cc_ai" : "cc_infect") : s_ve.check == 16 ? (sc && sc->roam == 8 ? "tt_circ" : "tt_first")
             : s_ve.check == 17 ? "tt_again" : s_ve.check == 15 ? (sc && sc->roam == 12 ? "rep_field" : sc && sc->roam == 18 ? "rep_mp2" : sc && sc->roam == 8 ? "rep_circ"
             : sc && sc->roam == 31 ? "rep_9ai" : "rep_solo")
             : sc && sc->roam == 18 ? "mp2" : sc && sc->roam == 6 ? "field"
             : sc && sc->roam == 8 ? "circuit" : s_ve.check == 13 ? "newcar" : s_ve.check == 14 ? "quit" : "solo");
    if (s_ve.ge >= 1 && s_ve.ge <= 6) {   /* [round G GE] */
        static const char *const k_ge[7] = { "", "ge_tvcam", "ge_menu", "ge_traf1", "ge_traf2", "ge_via", "ge_rev" };
        snprintf(s_ve.tag, sizeof s_ve.tag, "%s", k_ge[s_ve.ge]);
    }
}

/* in race: the finish data, then frames of the place / star / fade */
static void st_ve_race_frame(const RaceScenario *sc, uint32_t now)
{
    static const uint32_t k_at[5] = { 150, 400, 900, 1600, 2900 };
    static const char *const k_nm[5] = { "1_finish_150ms", "2_place_400ms", "3_900ms", "4_1600ms", "5_2900ms" };
    int i;
    if (!s_ve.tag[0]) st_ve_reset(sc);
    if (s_ve.done || g_td5.game_state != TD5_GAMESTATE_RACE || !td5_roam_active()) return;
    if (!s_ve.fin_ms && td5_roam_race_state() == TD5_RRACE_FINISHED) {
        const TD5_RoamRaceResult *r = td5_roam_race_result();
        s_ve.fin_ms = now;
        s_ve.ticks = r->ticks; s_ve.hash = r->hash; s_ve.len = r->length_m; s_ve.rank = r->player_rank;
        s_ve.car0 = g_td5.car_index;
        TD5_LOG_I(LOG_TAG, "v12: race finished, %ld ticks, route %08X %.1f m, place %d", s_ve.ticks,
                  (unsigned)s_ve.hash, s_ve.len, s_ve.rank);
    }
    if (s_ve.check == 18 && td5_roam_race_cop_chase()) {   /* [round F FB item 3] the chase as it runs */
        int k, r = 0;
        for (k = 0; k < 6; k++) {
            const int st = td5_roam_race_cc_state(k);
            if (st >= 0) s_ve.cc_st[k] = st;
            r += td5_game_get_wanted_rams(k);
        }
        s_ve.cc_rams = r;
        if (td5_game_cop_chase_is_cop(2) && td5_roam_ai_is_cop(2)) s_ve.cc_infect_cop = 1;
    }
    if (s_ve.check == 16 || s_ve.check == 17) {   /* [round F FB] the ghost's stats go with the session: keep the last */
        TD5_ReplayRoamStats rs;
        td5_replay_ghost_stats(&s_ve.gst);
        td5_replay_roam_stats(&rs);
        s_ve.rec_hash = rs.rec_hash;
        if (rs.traffic_max > s_ve.traf_max) s_ve.traf_max = rs.traffic_max;   /* [round G GE item 3] */
        /* [round G GE item 5] frames of the ghost while it is drawn (the via row: it races other streets) */
        if (s_ve.ge >= 4 && !(s_ve.ge_shots & 1) && s_ve.gst.posed >= 120) { s_ve.ge_shots |= 1; st_ve_shot("ge_ghost_4s"); }
        if (s_ve.ge >= 4 && !(s_ve.ge_shots & 2) && s_ve.gst.posed >= 300) { s_ve.ge_shots |= 2; st_ve_shot("ge_ghost_10s"); }
    }
    if (!s_ve.fin_ms) return;
    for (i = 0; i < 5; i++)
        if (!(s_ve.shots & (1 << i)) && now - s_ve.fin_ms >= k_at[i]) { s_ve.shots |= 1 << i; st_ve_shot(k_nm[i]); }
}

static void st_ve_fail(const char *why)
{
    s_ve.status = ST_FAIL;
    snprintf(s_ve.note, sizeof s_ve.note, "v12: %s", why);
    TD5_LOG_W(LOG_TAG, "v12: FAIL %s", why);
    if (g_td5.game_state == TD5_GAMESTATE_RACE) td5_game_selftest_end_race();
    s_ve.phase = 5;
    s_ve.phase_ms = td5_plat_time_ms();
}

static void st_ve_begin(uint32_t now)
{
    if (!s_ve.tag[0]) st_ve_reset(NULL);
    s_ve.t0 = now;
    s_ve.phase = 0;
    s_ve.phase_ms = now;
    td5_frontend_harness_force_input(1);
    if (!s_ve.fin_ms) st_ve_fail("the race never reached FINISHED");
}

/* Press the focused-to-be button `btn` of the current screen (the StartScreen walker's way: focus, ENTER). */
static void st_ve_press(int btn)
{
    td5_frontend_harness_select(btn);
    td5_plat_input_inject_key(0x1C, 1);
    s_ve.key_rel = 3;
}

/* 1 when the flow is over (the row then records) */
static int st_ve_tick(uint32_t now)
{
    int inner = -1;
    char why[120];
    if (s_ve.key_rel > 0 && --s_ve.key_rel == 0) td5_plat_input_inject_key(0x1C, 0);
    frontend_ve_results_probe(&inner, NULL, NULL, 0);
    switch (s_ve.phase) {
    case 0:   /* the race's fade landed on the results screen */
        if (td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS) {
            if (!strcmp(s_ve.tag, "mp2") || !strcmp(s_ve.tag, "rep_mp2")) frontend_ve_mark_lobby_flow();   /* the lobby's state (AutoRace skips it) */
            s_ve.prim = td5_game_get_result_primary(0);
            if (s_ve.check == 18) {   /* [round F FB item 3] the CHASE RESULTS */
                int k;
                s_ve.cc_wanted = td5_game_is_wanted_mode();
                for (k = 0; k < 6; k++) { s_ve.cc_oc[k] = td5_game_cop_chase_outcome(k); s_ve.cc_kills[k] = td5_game_get_wanted_kills(k); }
                TD5_LOG_I(LOG_TAG, "v12: cop chase results (wanted %d): outcomes %d %d %d %d %d %d, chase states %d %d %d %d %d %d, "
                          "arrests %d %d %d %d %d %d, rams %d, infected cop %d", s_ve.cc_wanted, s_ve.cc_oc[0], s_ve.cc_oc[1],
                          s_ve.cc_oc[2], s_ve.cc_oc[3], s_ve.cc_oc[4], s_ve.cc_oc[5], s_ve.cc_st[0], s_ve.cc_st[1], s_ve.cc_st[2],
                          s_ve.cc_st[3], s_ve.cc_st[4], s_ve.cc_st[5], s_ve.cc_kills[0], s_ve.cc_kills[1], s_ve.cc_kills[2],
                          s_ve.cc_kills[3], s_ve.cc_kills[4], s_ve.cc_kills[5], s_ve.cc_rams, s_ve.cc_infect_cop);
            }
            if (s_ve.check == 16 || s_ve.check == 17) {   /* [round F FB] */
                char ttl[96];
                td5_roam_race_tt_info(&s_ve.tti);
                s_ve.tt_line = td5_roam_race_tt_verdict_text(ttl, sizeof ttl);
                TD5_LOG_I(LOG_TAG, "v12: time trial %08X verdict %d ticks %ld best before %ld delta %ld ghost loaded %d saved %d, "
                          "results line '%s'", (unsigned)s_ve.tti.id, s_ve.tti.verdict, s_ve.tti.ticks, s_ve.tti.prev_best,
                          s_ve.tti.delta, s_ve.tti.ghost_frames, s_ve.tti.ghost_saved, s_ve.tt_line ? ttl : "-");
            }
            s_ve.fpos = td5_game_get_finish_position(0);
            TD5_LOG_I(LOG_TAG, "v12: RESULTS screen %u ms after the race: slot 0 time %d (race %ld), place %d (race %d)",
                      (unsigned)(now - s_ve.t0), (int)s_ve.prim, s_ve.ticks, s_ve.fpos + 1, s_ve.rank);
            s_ve.phase = 1; s_ve.phase_ms = now; s_ve.settle = 0;
        } else if (now - s_ve.phase_ms > 15000u) {
            snprintf(why, sizeof why, "no RESULTS screen after the race (screen %d)", (int)td5_frontend_get_screen());
            st_ve_fail(why);
        }
        break;
    case 1:   /* the table, interactive: frame, then OK */
        if (inner == 6 && td5_frontend_harness_ready()) {
            if (s_ve.settle == 0 && s_ve.replayed) s_ve.prim2 = td5_game_get_result_primary(0);   /* [round F FB] */
            if (++s_ve.settle == 30) st_ve_shot(s_ve.viewed ? "6b_stats_again" : "6_stats");
            if (s_ve.settle == 45) { st_ve_press(1); s_ve.phase = 2; s_ve.phase_ms = now; s_ve.settle = 0; }
        } else if (now - s_ve.phase_ms > 15000u) {
            snprintf(why, sizeof why, "results table never interactive (inner state %d)", inner);
            st_ve_fail(why);
        }
        break;
    case 2:   /* the post-race menu (split screen: the MP post-race menu): frame, its buttons, then RACE AGAIN */
        if (((td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS && inner == 0x0F) ||
             (td5_frontend_get_screen() == TD5_SCREEN_MP_POST_RACE && inner == 3)) && td5_frontend_harness_ready()) {
            s_ve.mp = td5_frontend_get_screen() == TD5_SCREEN_MP_POST_RACE;
            if (++s_ve.settle == 30) {
                st_ve_shot("7_menu");
                s_ve.nbtn = frontend_ve_results_probe(NULL, &s_ve.dmask, s_ve.labels, sizeof s_ve.labels);
                TD5_LOG_I(LOG_TAG, "v12: post-race menu %d button(s): %s (disabled mask 0x%X)", s_ve.nbtn, s_ve.labels,
                          (unsigned)s_ve.dmask);
            }
            if (s_ve.settle == 45) {
                if (s_ve.check == 15 && !s_ve.viewed) { st_ve_press(1); s_ve.viewed = 1; s_ve.phase = 8; }   /* [round F FB] VIEW REPLAY */
                else if (s_ve.check == 13) { st_ve_press(3); s_ve.phase = 7; }            /* SELECT NEW CAR */
                else if (s_ve.check == 14 && !s_ve.viewed) { st_ve_press(2); s_ve.viewed = 1; s_ve.phase = 1; }   /* VIEW RACE DATA */
                else if (s_ve.check == 14) { st_ve_press(4); s_ve.phase = 6; }            /* QUIT */
                else { st_ve_press(0); s_ve.phase = 3; }                                  /* RACE AGAIN */
                s_ve.phase_ms = now; s_ve.settle = 0;
            }
        } else if (now - s_ve.phase_ms > 15000u) {
            snprintf(why, sizeof why, "post-race menu never up (inner state %d)", inner);
            st_ve_fail(why);
        }
        break;
    case 3:   /* RACE AGAIN: a new roam session on the same route reaches its grid */
        if (g_td5.game_state == TD5_GAMESTATE_RACE && td5_roam_active() && td5_roam_race_state() >= TD5_RRACE_COUNTDOWN) {
            const TD5_RoamRaceResult *r = td5_roam_race_result();
            TD5_LOG_I(LOG_TAG, "v12: RACE AGAIN -> race on route %08X %.1f m (first race %08X %.1f m) %u ms after the press",
                      (unsigned)r->hash, r->length_m, (unsigned)s_ve.hash, s_ve.len, (unsigned)(now - s_ve.phase_ms));
            if (r->hash != s_ve.hash || fabs(r->length_m - s_ve.len) > 0.5) {
                snprintf(why, sizeof why, "RACE AGAIN raced another route (%08X %.1f m, was %08X %.1f m)",
                         (unsigned)r->hash, r->length_m, (unsigned)s_ve.hash, s_ve.len);
                st_ve_fail(why);
                break;
            }
            s_ve.phase = 4; s_ve.phase_ms = now;
        } else if (now - s_ve.phase_ms > 120000u) {
            snprintf(why, sizeof why, "RACE AGAIN never reached the grid (state %d, roam %d, race %d)",
                     (int)g_td5.game_state, td5_roam_active(), td5_roam_race_state());
            st_ve_fail(why);
        }
        break;
    case 4:   /* ... and its GO */
        if (td5_roam_race_state() == TD5_RRACE_RACING) {
            const int okt = s_ve.prim == (int32_t)s_ve.ticks;
            const int okp = s_ve.fpos == (s_ve.rank > 0 ? s_ve.rank - 1 : 0);
            /* [round F FB] VIEW REPLAY is live when the roam recorder holds the finished race (TD5RE_ROAM_REPLAY) */
            const int want_grey = !td5_replay_roam_enabled();
            const int okm = s_ve.nbtn == (s_ve.mp ? 6 : 5) && s_ve.dmask == (want_grey ? 2 : 0);
            const int okc = s_ve.check != 13 || g_td5.car_index != s_ve.car0;
            const TD5_ReplayRoamStats *rs = &s_ve.rs;
            const int okr = s_ve.check != 15 ||
                            (s_ve.replayed && rs->frames > 0 && rs->played == rs->frames && rs->play_mismatch == 0 &&
                             rs->audited >= rs->frames - 1 && rs->play_hash == rs->audit_rec_hash &&
                             rs->tile_missing == 0 && s_ve.prim2 == s_ve.prim &&
                             (!s_ve.need_rebase || (rs->rec_rebases > 0 && rs->play_rebases > 0)));
            /* [round G GE item 1] the TV camera: street shots cut to, eye never off the streets / under a deck, the car in
             * sight on 90% of the street-shot ticks, the chase camera between, frames of 5 shots */
            const TD5_RoamTvcamStats *tv = &s_ve.tv;
            const int okg = s_ve.ge != 1 ||
                            (tv->shots_corner + tv->shots_kerb >= 3 && tv->eye_bad_ticks == 0 && tv->chase_spans >= 2 &&
                             tv->shot_ticks > 0 && tv->shot_seen * 10 >= tv->shot_ticks * 9 && s_ve.ge_shots >= 5);
            st_ve_shot("8_again_go");
            s_ve.status = (okt && okp && okm && okc && okr && okg) ? ST_PASS : ST_FAIL;
            if (s_ve.check == 18) {   /* [round F FB item 3] */
                char nb[400];
                int k, busted = 0, escaped = 0, lost = 0, cops = 0, okv = s_ve.cc_wanted;
                for (k = 0; k < 6; k++) {
                    busted += s_ve.cc_oc[k] == TD5_CHASE_BUSTED;
                    escaped += s_ve.cc_oc[k] == TD5_CHASE_ESCAPED;
                    cops += s_ve.cc_oc[k] == TD5_CHASE_COP;
                    lost += s_ve.cc_st[k] == TD5_CC_LOST;
                }
                if (s_ve.cc_chk == 1) okv = okv && s_ve.cc_oc[0] == TD5_CHASE_COP && s_ve.cc_oc[1] == TD5_CHASE_BUSTED &&
                                         busted == 1 && escaped >= 1 && s_ve.cc_kills[0] == 1;
                else if (s_ve.cc_chk == 2) okv = okv && busted == 0 && escaped >= 1 && lost == escaped;
                else if (s_ve.cc_chk == 3) okv = okv && s_ve.cc_oc[1] == TD5_CHASE_COP && busted >= 1 && s_ve.cc_kills[1] >= 1;
                else okv = okv && s_ve.cc_infect_cop && s_ve.cc_oc[2] == TD5_CHASE_COP;
                s_ve.status = (okt && okv) ? ST_PASS : ST_FAIL;
                snprintf(nb, sizeof nb, "%s: wanted %d, cops %d busted %d escaped %d (lost %d), arrests %d/%d, rams %d, infect %d%s",
                         s_ve.tag, s_ve.cc_wanted, cops, busted, escaped, lost, s_ve.cc_kills[0], s_ve.cc_kills[1], s_ve.cc_rams,
                         s_ve.cc_infect_cop, okt ? "" : " BAD TIME");
                snprintf(s_ve.note, sizeof s_ve.note, "%.119s", nb);
            } else if (s_ve.check == 16 || s_ve.check == 17) {   /* [round F FB item 2] */
                static long s_first_ticks; static uint32_t s_first_id, s_first_hash;
                static long s_ge_traf_ticks; static uint32_t s_ge_traf_id, s_ge_traf_hash, s_first_route;   /* [round G GE] */
                const TD5_RoamTTInfo *ti = &s_ve.tti;
                const TD5_ReplayGhostStats *gs = &s_ve.gst;
                char nb[400];
                int okv;
                if (s_ve.check == 16) {
                    okv = ti->active && ti->verdict == TD5_TT_FIRST && ti->prev_best == 0 && ti->ghost_saved > 0 &&
                          ti->ticks == s_ve.ticks && s_ve.tt_line;
                    if (s_ve.tag[3] == 'f') { s_first_ticks = ti->ticks; s_first_id = ti->id; s_first_hash = s_ve.rec_hash;
                                              s_first_route = s_ve.hash; }
                } else {
                    okv = ti->active && ti->id == s_first_id && ti->prev_best == s_first_ticks && ti->ghost_frames > 0 &&
                          ti->verdict == TD5_TT_SLOWER && ti->delta == 0 && s_ve.tt_line &&
                          gs->posed > 0 && gs->same == gs->posed && gs->max_gap_m == 0.0 && gs->skipped == 0 &&
                          s_ve.rec_hash == s_first_hash;
                }
                /* [round G GE] items 3 + 4 (traffic, records apart; start + finish key; direction kept) */
                if (s_ve.ge == 3) {
                    okv = okv && ti->id != s_first_id && s_ve.traf_max > 0;
                    s_ge_traf_ticks = ti->ticks; s_ge_traf_id = ti->id; s_ge_traf_hash = s_ve.rec_hash;
                } else if (s_ve.ge == 4) {
                    okv = ti->active && ti->id == s_ge_traf_id && ti->prev_best == s_ge_traf_ticks && ti->ghost_frames > 0 &&
                          ti->verdict == TD5_TT_SLOWER && ti->delta == 0 && s_ve.tt_line && gs->posed > 0 && gs->same == gs->posed &&
                          gs->skipped == 0 && s_ve.rec_hash == s_ge_traf_hash && s_ve.traf_max > 0;
                } else if (s_ve.ge == 5) {
                    okv = ti->active && ti->id == s_first_id && ti->prev_best > 0 && ti->ghost_frames > 0 && gs->posed > 0 &&
                          (ti->verdict == TD5_TT_SLOWER || ti->verdict == TD5_TT_NEW_BEST) && s_ve.tt_line &&
                          s_ve.hash != s_first_route;
                } else if (s_ve.ge == 6) {
                    okv = okv && ti->id != s_first_id;
                }
                s_ve.status = (okt && okm && okv) ? ST_PASS : ST_FAIL;
                snprintf(nb, sizeof nb, "%s: t %d/%ld%s %08X v%d best %ld d%+ld gh %d/%d same %ld gap %.2f skip %ld, %s%s, hash %08X",
                         s_ve.tag, (int)s_ve.prim, s_ve.ticks, okt ? "" : " BAD", (unsigned)ti->id, ti->verdict, ti->prev_best,
                         ti->delta, gs->posed, ti->ghost_frames ? ti->ghost_frames : ti->ghost_saved, gs->same, gs->max_gap_m,
                         gs->skipped, s_ve.tt_line ? "line" : "NO LINE", okm ? "" : " BAD MENU", (unsigned)s_ve.rec_hash);
                snprintf(s_ve.note, sizeof s_ve.note, "%.119s", nb);
            } else if (s_ve.check == 15) {
                char nb[400];
                snprintf(nb, sizeof nb, "%s: t %d/%ld%s, %d btn%s, replay %d/%d fr%s hash %s miss %ld tile %ld, "
                         "t after %d%s, %.2f MB/min, cam %ld, rebase %d/%d, AGAIN GO",
                         s_ve.tag, (int)s_ve.prim, s_ve.ticks, okt ? "" : " BAD", s_ve.nbtn, okm ? " replay live" : " BAD MENU",
                         rs->played, rs->frames, rs->played == rs->frames ? "" : " BAD",
                         rs->play_hash == rs->audit_rec_hash && rs->audited >= rs->frames - 1 ? "same" : "DIFF",
                         rs->play_mismatch, rs->tile_missing,
                         (int)s_ve.prim2, s_ve.prim2 == s_ve.prim ? "" : " BAD",
                         rs->frames > 0 ? rs->bytes / 1048576.0 * 1800.0 / rs->frames : 0.0, rs->cam_shots,
                         rs->rec_rebases, rs->play_rebases);
                snprintf(s_ve.note, sizeof s_ve.note, "%.119s", nb);
                if (s_ve.ge == 1) {   /* [round G GE item 1] */
                    snprintf(nb, sizeof nb, "%s: replay %d/%d %s, tv corner %ld kerb %ld chase %ld, seen %ld/%ld, eye bad %ld, "
                             "plan %.1f ms, d %.0f..%.0f m, %d fr",
                             s_ve.tag, rs->played, rs->frames, okr ? "ok" : "BAD", tv->shots_corner, tv->shots_kerb, tv->chase_spans,
                             tv->shot_seen, tv->shot_ticks, tv->eye_bad_ticks, tv->plan_ms_max, tv->dmin_m, tv->dmax_m, s_ve.ge_shots);
                    snprintf(s_ve.note, sizeof s_ve.note, "%.119s", nb);
                    TD5_LOG_I(LOG_TAG, "v12: tv camera: corner %ld kerb %ld chase %ld plans %ld (empty %ld) cands %ld (bad eyes %ld) "
                              "ticks %ld seen %ld eye bad %ld ends far %ld past %ld lost %ld long %ld plan max %.2f ms d %.1f..%.1f m",
                              tv->shots_corner, tv->shots_kerb, tv->chase_spans, tv->plans, tv->plans_empty, tv->cand_tested,
                              tv->cand_bad_eye, tv->shot_ticks, tv->shot_seen, tv->eye_bad_ticks, tv->end_far, tv->end_past,
                              tv->end_lost, tv->end_long, tv->plan_ms_max, tv->dmin_m, tv->dmax_m);
                }
            } else
            snprintf(s_ve.note, sizeof s_ve.note, "%s: t %d/%ld%s p%d/%d%s, %s%d btn%s, %s same route GO",
                     s_ve.tag, (int)s_ve.prim, s_ve.ticks, okt ? "" : " BAD", s_ve.fpos + 1, s_ve.rank > 0 ? s_ve.rank : 1,
                     okp ? "" : " BAD", s_ve.mp ? "MP menu " : "", s_ve.nbtn,
                     okm ? (want_grey ? " replay grey" : " replay live") : " BAD MENU",
                     s_ve.check != 13 ? "AGAIN" : okc ? "NEW CAR" : "SAME CAR (BAD)");
            TD5_LOG_I(LOG_TAG, "v12: second race car %d (first race %d)", g_td5.car_index, s_ve.car0);
            TD5_LOG_I(LOG_TAG, "v12: verdict %s: %s | menu: %s", s_ve.status == ST_PASS ? "PASS" : "FAIL", s_ve.note,
                      s_ve.labels);
            td5_game_selftest_end_race();
            s_ve.phase = 5; s_ve.phase_ms = now;
        } else if (now - s_ve.phase_ms > 30000u) {
            st_ve_fail("RACE AGAIN never reached GO");
        }
        break;
    case 6:   /* QUIT: back on the map the race was started from, roam session gone */
        if (td5_frontend_get_screen() != TD5_SCREEN_RACE_RESULTS && g_td5.game_state == TD5_GAMESTATE_MENU) {
            const int scr = (int)td5_frontend_get_screen(), want = (int)td5_frontend_roam_origin_screen();
            if (++s_ve.settle < 20) break;
            st_ve_shot("8_quit");
            {
                const int okt = s_ve.prim == (int32_t)s_ve.ticks;
                const int okm = s_ve.nbtn == 5 && s_ve.dmask == (td5_replay_roam_enabled() ? 0 : 2);   /* [round F FB] */
                const int okq = scr == want && !td5_roam_armed() && !td5_roam_active();
                s_ve.status = (okt && okm && okq) ? ST_PASS : ST_FAIL;
                snprintf(s_ve.note, sizeof s_ve.note, "%s: t %d/%ld%s, %d btn%s, RACE DATA again, QUIT -> screen %d (map %d)%s",
                         s_ve.tag, (int)s_ve.prim, s_ve.ticks, okt ? "" : " BAD", s_ve.nbtn,
                         okm ? (td5_replay_roam_enabled() ? " replay live" : " replay grey") : " BAD MENU",
                         scr, want, okq ? "" : " BAD");
            }
            TD5_LOG_I(LOG_TAG, "v12: verdict %s: %s", s_ve.status == ST_PASS ? "PASS" : "FAIL", s_ve.note);
            s_ve.phase = 5; s_ve.phase_ms = now;
        } else if (now - s_ve.phase_ms > 15000u) {
            st_ve_fail("QUIT never left the results screen");
        }
        break;
    case 7:   /* SELECT NEW CAR: the car select, one car to the right, OK */
        if (td5_frontend_get_screen() == TD5_SCREEN_CAR_SELECTION && td5_frontend_harness_ready()) {
            ++s_ve.settle;
            /* RIGHT on CAR until a car that is not locked (the car select walks the locked ones too) */
            if (s_ve.settle == 30) { td5_frontend_harness_select(0); td5_plat_input_inject_key(0xCD, 1); }
            if (s_ve.settle == 34) td5_plat_input_inject_key(0xCD, 0);
            /* the car-change slide runs ~0.45 s plus its settle states: judge / press well after it (frames run at
             * 60..150 a second here, so 300 frames is 2..5 s) */
            if (s_ve.settle == 300 && frontend_ve_car_locked() && s_ve.viewed++ < 40) s_ve.settle = 29;
            if (s_ve.settle == 320) st_ve_shot("8_car_select");
            if (s_ve.settle == 340) { st_ve_press(4); s_ve.phase = 3; s_ve.phase_ms = now; s_ve.settle = 0; }   /* OK */
        } else if (now - s_ve.phase_ms > 15000u) {
            char why[96];
            snprintf(why, sizeof why, "SELECT NEW CAR never reached the car select (screen %d)", (int)td5_frontend_get_screen());
            st_ve_fail(why);
        }
        break;
    case 8:   /* [round F FB] VIEW REPLAY: the replay session of the same route comes up */
        if (g_td5.game_state == TD5_GAMESTATE_RACE && td5_roam_active() && td5_replay_roam_playing()) {
            TD5_LOG_I(LOG_TAG, "v12: VIEW REPLAY -> replay session up %u ms after the press (%d frame(s) to play)",
                      (unsigned)(now - s_ve.phase_ms), td5_replay_roam_frames());
            s_ve.phase = 9; s_ve.phase_ms = now; s_ve.rep_t0 = now;
        } else if (now - s_ve.phase_ms > 60000u) {
            snprintf(why, sizeof why, "VIEW REPLAY never started a replay (state %d, roam %d)",
                     (int)g_td5.game_state, td5_roam_active());
            st_ve_fail(why);
        }
        break;
    case 9:   /* [round F FB] the replay plays to its end and lands on the results again */
        if (g_td5.game_state == TD5_GAMESTATE_RACE) {
            TD5_ReplayRoamStats st;
            td5_replay_roam_stats(&st);
            if (!(s_ve.rep_shots & 1) && st.played >= 45)            { s_ve.rep_shots |= 1; st_ve_shot("9_replay_go"); }
            if (!(s_ve.rep_shots & 2) && st.played >= st.frames / 2) { s_ve.rep_shots |= 2; st_ve_shot("9_replay_mid"); }
            if (!(s_ve.rep_shots & 4) && st.cam_shots > 0 && td5_replay_roam_posing() && st.played > 60) {
                s_ve.rep_shots |= 4; st_ve_shot("9_replay_street_cam");
            }
            if (st.played > 0) s_ve.rs = st;
            if (s_ve.ge == 1 && st.played > 0) {   /* [round G GE item 1] frames at 5 moments: the closest approach of the
                                                     * first 4 street shots + the first chase spell after a street shot */
                TD5_RoamTvcamStats tv;
                const int cur = td5_roam_tvcam_current(0);
                td5_roam_tvcam_stats(&tv);
                s_ve.tv = tv;
                if (tv.shots_corner + tv.shots_kerb > s_ve.ge_seen_shots) {
                    const int kc = td5_roam_tvcam_close_frame(0);
                    s_ve.ge_seen_shots = (int)(tv.shots_corner + tv.shots_kerb);
                    s_ve.ge_shot_at = kc > st.played ? (kc < st.played + 45 ? kc : st.played + 45) : st.played + 20;   /* the closest point, at most 1.5 s in */
                }
                if (s_ve.ge_shot_at && st.played >= s_ve.ge_shot_at && s_ve.ge_street < 4 && cur) {
                    char nm[32];
                    snprintf(nm, sizeof nm, "ge_tv_%d_%s", ++s_ve.ge_street, cur == 1 ? "corner" : "kerb");
                    st_ve_shot(nm);
                    s_ve.ge_shots++;
                    s_ve.ge_shot_at = 0;
                }
                if (!cur && s_ve.ge_seen_shots > 0 && !(s_ve.rep_shots & 8)) { s_ve.rep_shots |= 8; s_ve.ge_chase_at = st.played + 45; }
                if (s_ve.ge_chase_at && st.played >= s_ve.ge_chase_at) {
                    if (!cur) { st_ve_shot("ge_tv_chase"); s_ve.ge_shots++; }
                    s_ve.ge_chase_at = 0;
                    if (cur) s_ve.rep_shots &= ~8;   /* the spell was short: the next one */
                }
            }
        }
        if (td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS && g_td5.game_state == TD5_GAMESTATE_MENU) {
            td5_replay_roam_stats(&s_ve.rs);
            s_ve.replayed = 1;
            TD5_LOG_I(LOG_TAG, "v12: replay over after %u ms: %d/%d frame(s) posed, %ld audited, hash %08X/%08X, mismatching %ld, "
                      "missing-tile ticks %ld, camera shots %ld, %.2f MB, sirens %ld frame(s), traffic+cops max %d, rebases %d/%d, "
                      "light bar / siren answers %ld / %ld",
                      (unsigned)(now - s_ve.rep_t0), s_ve.rs.played, s_ve.rs.frames, s_ve.rs.audited,
                      (unsigned)s_ve.rs.play_hash, (unsigned)s_ve.rs.audit_rec_hash, s_ve.rs.play_mismatch, s_ve.rs.tile_missing, s_ve.rs.cam_shots,
                      s_ve.rs.bytes / 1048576.0, s_ve.rs.siren_frames, s_ve.rs.traffic_max,
                      s_ve.rs.rec_rebases, s_ve.rs.play_rebases, s_ve.rs.glow_answers, s_ve.rs.siren_answers);
            s_ve.phase = 1; s_ve.phase_ms = now; s_ve.settle = 0;
        } else if (now - s_ve.phase_ms > (uint32_t)(td5_replay_roam_frames() * 34 + 120000)) {
            st_ve_fail("the replay never came back to the results");
        }
        break;
    default:  /* back in the menus */
        if (g_td5.game_state == TD5_GAMESTATE_MENU || now - s_ve.phase_ms > 30000u) {
            if (s_ve.key_rel > 0) td5_plat_input_inject_key(0x1C, 0);
            td5_frontend_harness_force_input(0);
            s_ve.done = 1;
            return 1;
        }
        break;
    }
    return 0;
}

/* [round Y YK] the race row being run, for the tick-hash header (td5_game.c TICK HASH) */
const char *td5_selftest_row_name(void)
{
    if (!td5_selftest_active() || s_row_count <= 0 || s_rows[s_row_count - 1].kind != 'R') return "-";
    return s_rows[s_row_count - 1].name;
}

/* [round Y YK] The race samples of the scripted rows (damage invariants, the human-drive plant, the per-row tick
 * probes) and the end of a race that stops on a tick budget / a finished scripted drive, PER SIM TICK
 * (TD5RE_SELFTEST_TICK_SAMPLE, default 1). They ran once per rendered frame on whichever tick the frame ended at, so
 * a sample, the human-drive encounter plant (a sim write) and the tick the race was ended on followed the frame
 * rate: two runs of one `police` row ended 1734 and 1735 ticks in. td5_game.c calls td5_selftest_sim_tick at the end
 * of every race tick. */
static int s_tick_sample = -1;
static int st_tick_sample_on(void)
{
    if (s_tick_sample < 0) {
        s_tick_sample = td5_env_int("TD5RE_SELFTEST_TICK_SAMPLE", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "race samples: TD5RE_SELFTEST_TICK_SAMPLE=%d (1 = every sim tick, 0 = once per frame)",
                  s_tick_sample);
    }
    return s_tick_sample;
}

#ifndef TD5RE_RELEASE
/* [round F FD stall list] DEV TD5RE_SELFTEST_STALL_LOG=1: for every racer of any race row, an episode of under 2
 * spans gained in 90 sim ticks is logged when it ends (or at the row's end): slot, span range, ticks, and what the
 * car did: share of ticks reversing, nearly stopped, within 400 units of a rail, and the nearest car ahead within 2
 * spans (queued). One line per episode: "stall: slot S spans A..B T ticks rev% stop% rail% ahead=slot@gap". */
static struct { int on, best, best_rel, in, lo, hi, t0, rev, stop, rail, q_slot, q_ticks; } s_stl[TD5_MAX_RACER_SLOTS];
static int s_stl_on = -1, s_stl_start = -1;
static void st_stall_log_end(int sl, int rel)
{
    const int t = rel - s_stl[sl].t0;
    if (!s_stl[sl].in || t <= 0) return;
    TD5_LOG_I(LOG_TAG, "stall: slot %d spans %d..%d %d ticks rev %d%% stop %d%% rail %d%% ahead=%d (%d%%) row=%s", sl,
              s_stl[sl].lo, s_stl[sl].hi, t, s_stl[sl].rev * 100 / t, s_stl[sl].stop * 100 / t, s_stl[sl].rail * 100 / t,
              s_stl[sl].q_slot, s_stl[sl].q_ticks * 100 / t, st_race_at(s_step) ? st_race_at(s_step)->name : "?");
    s_stl[sl].in = 0;
}
static void st_stall_log_tick(int tick)
{
    int sl, n = td5_game_get_racer_count(), rel;
    if (s_stl_on < 0) s_stl_on = td5_env_flag_on("TD5RE_SELFTEST_STALL_LOG") && getenv("TD5RE_SELFTEST_STALL_LOG") != NULL;
    if (!s_stl_on) return;
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    if (s_stl_start != s_race_start_tick) { s_stl_start = s_race_start_tick; memset(s_stl, 0, sizeof s_stl); }
    rel = tick - s_race_start_tick;
    if (rel < 60) return;
    for (sl = 0; sl < n; sl++) {
        TD5_Actor *a = td5_game_get_actor(sl);
        const int acc = a ? (int)a->track_span_accumulated : 0, raw = a ? (int)a->track_span_raw : 0;
        if (!a) continue;
        if (td5_game_get_slot_state(sl) == 2) { st_stall_log_end(sl, rel); continue; }
        if (!s_stl[sl].on) { s_stl[sl].on = 1; s_stl[sl].best = acc; s_stl[sl].best_rel = rel; continue; }
        if (s_stl[sl].in) {   /* inside an episode: the per-tick picture */
            int dl = 0, dr = 0, q, qa = -1, qgap = 99;
            const int v = (int)(a->longitudinal_speed >> 8);
            if (raw < s_stl[sl].lo) s_stl[sl].lo = raw;
            if (raw > s_stl[sl].hi) s_stl[sl].hi = raw;
            if (v < -5) s_stl[sl].rev++;
            if (v >= -5 && v <= 5) s_stl[sl].stop++;
            if (td5_track_rail_dists(raw, a->world_pos.x, a->world_pos.z, &dl, &dr) && (dl < 400 || dr < 400)) s_stl[sl].rail++;
            for (q = 0; q < n; q++) {
                TD5_Actor *b2 = td5_game_get_actor(q);
                int g;
                if (q == sl || !b2) continue;
                g = (int)b2->track_span_accumulated - acc;
                if (g >= 0 && g <= 2 && g < qgap) { qgap = g; qa = q; }
            }
            if (qa >= 0) { s_stl[sl].q_ticks++; s_stl[sl].q_slot = qa; }
        }
        if (acc - s_stl[sl].best >= 2) {
            st_stall_log_end(sl, rel);
            s_stl[sl].best = acc; s_stl[sl].best_rel = rel;
        } else if (!s_stl[sl].in && rel - s_stl[sl].best_rel >= 90) {
            s_stl[sl].in = 1; s_stl[sl].t0 = s_stl[sl].best_rel; s_stl[sl].lo = s_stl[sl].hi = raw;
            s_stl[sl].rev = s_stl[sl].stop = s_stl[sl].rail = s_stl[sl].q_ticks = 0; s_stl[sl].q_slot = -1;
        }
    }
}
#endif

static void st_sim_sample(const RaceScenario *sc, int tick)
{
    st_mode_capture();                  /* [round I IA item 2] once per race */
    /* [round I IA2] a roam cop chase is armed after the session's first ticks (the setup panel): any tick counts */
    if (td5_roam_active() && td5_roam_race_cop_chase()) s_mode.roam_cc = 1;
    if (sc->rt) { s_rt_row_ticks++; s_rt_row_active += td5_rt_active() ? 1 : 0; }   /* [round I IA item 7] */
    if (!s_rb.cap) {                    /* [round I IA item 5] read-back, at the race's first tick */
        s_rb.cap = 1;
        s_rb.span0 = td5_game_get_slot_span(0);
        s_rb.variant0 = g_td5.ai_car_variants[0];
        s_rb.lane_en = td5_laneassist_enabled(0);
        s_rb.vp = g_td5.viewport_count; s_rb.split = g_td5.split_screen_mode;
    }
    if (td5_laneassist_hud_active(0)) s_rb.lane_active++;
    st_inv_sample();                    /* [NEW SUITE] per-tick damage check */
#ifndef TD5RE_RELEASE
    st_stall_log_tick(tick);            /* [round F FD] DEV stall list */
#endif
    if (sc->z_check == 601 || sc->z_check == 602) st_zf_tick();   /* [round Z ZF] */
    /* [round F FC] fc1: one forced world-origin rebase at a fixed race tick (deterministic), on top of the
     * every-tile threshold, so the tiles already fed to the ray tracer must follow the shift */
    if (sc->fc_check == 1 && tick - s_race_start_tick == 300) td5_roam_rebase_force();
    if (sc->fc_check || (sc->gd_check >= 1 && sc->gd_check <= 3) || sc->gd_check >= 6) {   /* render-only query */
        s_fc_ticks++; s_fc_rt_ticks += td5_rt_active() ? 1 : 0;
    }
    if (sc->fc_check == 3 && (tick % 30) == 0) {   /* render-side query only, no sim state */
        unsigned long long use = 0, bud = 0;
        if (td5_plat_vram_info(&use, &bud) && (use >> 20) > s_fc_vram_peak) s_fc_vram_peak = use >> 20;
    }
    /* [round Y YI] yi2: tyre smoke at the rear wheels every other tick. [round Z ZF] Moved here from the
     * per-frame block: the spawn calls rand() (smoke lifetime, 0x0042a290), so once per rendered frame made
     * the row's sim state depend on the frame rate; per sim tick it is deterministic. */
    if (sc->y_check == 2 && (tick & 1) == 0)
        td5_vfx_selftest_spawn_tyre_smoke(td5_game_get_actor(0), 0);
    if (sc->u_check) {                      /* [round UB] what the race runs */
        int s, live = 0;
        const int total = td5_game_get_total_actor_count();
        if (!s_u_cap) {
            s_u_cap = 1;
            s_u_traffic = g_td5.traffic_enabled; s_u_vol = g_td5.traffic_volume;
            s_u_police = g_td5.special_encounter_enabled;
            s_u_coll = td5_physics_get_collisions_flag() == 0 ? 1 : 0;
            s_u_cp = g_td5.checkpoint_timers_enabled; s_u_tier = g_td5.difficulty_tier;
            s_u_track = g_td5.track_index; s_u_car = td5_game_get_slot_car_index(0);
            s_u_wanted = g_td5.wanted_mode_enabled;
        }
        /* [round UE] ue-shadow-sun: sample a few ticks in (the sky + zone lights are live by then) */
        if (sc->u_check == 106) st_v6_tick(tick - s_race_start_tick);   /* [round VC] */
        if (sc->u_check == 201) st_ye3_tick(tick - s_race_start_tick);  /* [round Y YE] */
        if (sc->u_check == 202) st_ye1_tick(tick - s_race_start_tick);  /* [round Y YE] */
        if (sc->u_check == 401) st_zb1_tick(tick - s_race_start_tick);  /* [round Z ZB] */
        if (sc->u_check == 403) st_zb2_tick(tick - s_race_start_tick);  /* [round Z ZB] */
        if (sc->u_check >= 601 && sc->u_check <= 604) st_fdw_tick(sc->u_check, tick - s_race_start_tick);   /* [round F FD wrecks] */
        if (sc->u_check >= 301 && sc->u_check <= 304)                   /* [integ round Y] yh rows */
            st_yh_tick(sc->u_check, tick - s_race_start_tick);
        if (sc->u_check == 411 || sc->u_check == 412)                   /* [round Z ZA] */
            st_za_tick(tick - s_race_start_tick);
        if (sc->u_check == 501 || sc->u_check == 502 || sc->u_check == 503 || sc->u_check == 504 ||
            sc->u_check == 505 || sc->u_check == 506 || sc->u_check == 507)   /* [round F FD] */
            st_fd1_tick(tick - s_race_start_tick);
        if (sc->u_check == 507) st_fd3_tick(tick - s_race_start_tick);   /* [round F FD feature 3] */
        if (sc->u_check == 506) st_fd6_tick();   /* [round F FD feature 6] */
        if (sc->u_check == 504) st_fd4_tick();   /* [round F FD feature 4] */
        if (sc->u_check == 505) st_fd5_tick();   /* [round F FD feature 5] */
        if (sc->u_check == 63 && s_ue_shadow_cls == -99 && tick - s_race_start_tick >= 5)
            s_ue_shadow_cls = td5_render_shadow_sun_query(s_ue_shadow, s_ue_sky, &s_ue_sky_cls);
        for (s = g_traffic_slot_base; s < total; s++)
            if (!td5_ai_traffic_dynamic_parked(s)) live++;
        if (live > s_u_max_traffic) s_u_max_traffic = live;
    }
    if (sc->strip_check && !s_x12_cap) st_x12_capture();   /* [round X item 12] */
    if (sc->laps_menu > 0 && !sc->roam) {   /* [round TA] t3-laps-shipped: laps the player completed */
        const int l = td5_game_get_player_lap(0);
        TD5_Actor *a0 = td5_game_get_actor(0);
        static int s_t3_air_logged;
        if (l > s_t3_max_lap) s_t3_max_lap = l;
        if (tick - s_race_start_tick < 30) s_t3_air_logged = 0;
        if (a0 && (int)a0->airborne_frame_counter >= 300 && !s_t3_air_logged) {
            s_t3_air_logged = 1;
            TD5_LOG_W(LOG_TAG, "t3: slot0 airborne %d frames at lap %d (of %d) tick %d span %d speed %d",
                      (int)a0->airborne_frame_counter, l, g_td5.circuit_lap_count,
                      tick - s_race_start_tick, td5_game_get_slot_span(0),
                      (int)(a0->longitudinal_speed >> 8));
        }
    }
    /* [CHAOS CO-OP 2026-10-01] One-shot per-pane binding check. Must run
     * HERE, while the race is live: the drawn-mask it reads is per-frame
     * state, so SS_RACE_POST_MENU would see it cleared. No-op on every
     * non-chaos row and after the first sample. */
    if (sc->chaos_seats > 0)
        st_chaos_pane_sample(tick - s_race_start_tick);
    if (sc->human_drive > 0)
        st_drive_sample(tick - s_race_start_tick);   /* [R1026 K] */
    if (sc->sun_check && s_u7_res == -99) {         /* [round UC] once, at race start */
        s_u7_res = td5_render_sky_sun_check(s_u7_note, (int)sizeof s_u7_note);
        TD5_LOG_I(LOG_TAG, "u7: sun check %d: %s", s_u7_res, s_u7_note);
    }
}

/* [round F FB] the replay circuit row (f-fb-roam-replay-circuit): the world origin is moved by force every 400
 * frames of the race while it is recorded (frame 399, 799, ...) and every 400 frames, 200 later, while the replay
 * plays (frame 199, 599, ...), so the same frame is recorded in one origin and posed in another. At the end of a
 * sim tick; the rebase runs at the top of the next one. */
static void st_fb_forced_rebase(void)
{
    const RaceScenario *sc;
    TD5_ReplayRoamStats rs;
    if (!s_active || s_phase != PH_RACES || g_td5.game_state != TD5_GAMESTATE_RACE || !td5_roam_active()) return;
    sc = st_race_at(s_step);
    if (!sc || sc->ve_check != 15 || (sc->roam != 8 && !td5_env_int("TD5RE_SELFTEST_FB_REBASE", 0, 0, 1))) return;   /* DEV: any replay row */
    td5_replay_roam_stats(&rs);
    if (td5_replay_roam_playing() ? (rs.played > 0 && rs.played % 400 == 199)
                                  : (rs.frames > 0 && rs.frames % 400 == 399 && td5_roam_race_state() == TD5_RRACE_RACING)) {
        static int s_last = -1;
        const int key = td5_replay_roam_playing() ? -rs.played : rs.frames;
        if (key == s_last) return;   /* once per frame index */
        s_last = key;
        td5_roam_rebase_force();
        TD5_LOG_I(LOG_TAG, "f-fb: forced origin move after %s frame %d", td5_replay_roam_playing() ? "posed" : "recorded",
                  td5_replay_roam_playing() ? rs.played - 1 : rs.frames - 1);
    }
}

/* [round F FB] f-fb-voice-steal + [round F FB item 5] the rain rows: per-tick samples (td5_selftest_sim_tick) */
static struct {
    int  live0, live_max, ticks;
    long reloads0, reloads;
    int  siren_lost, siren_ticks;          /* ticks after the first steal the row's sirens read off / were checked */
    int  wx_ticks, wx_wet, wx_weather_bad, wx_grip, wx_grip_bad;
    int  wx_act[TD5_MAX_VIEWPORTS];        /* rain particles live, most seen, per pane */
    /* [round F FB] f-fb-wet-*: raster SSR stats at the first tick (baseline) and the saved light2 options */
    unsigned ssr0, gb0, wet0, ssr1, gb1, wet1; float wet_last;
    int  l2_mode, l2_refl, l2_wet, l2_saved;
} s_fbv;

static void st_fbv_tick(const RaceScenario *sc, int rel)
{
    static int s_start = -1, s_last_rel = 0;
    static const RaceScenario *s_sc;
    if (!sc || (sc->fb_check != 2 && sc->fb_check != 3 && !sc->wx_check)) return;
    if (s_start != s_race_start_tick || s_sc != sc || rel < s_last_rel) {   /* a new row or race: roam rows reuse the start tick */
        s_start = s_race_start_tick;
        s_sc = sc;
        memset(&s_fbv, 0, sizeof s_fbv);
        s_fbv.wx_grip = -1;
    }
    s_last_rel = rel;
    if (rel <= 0) return;
    if (sc->fb_check == 3) {   /* [round F FB] the wet term must reach the reflection pass (raster, LIGHTING LOW) */
        if (!s_fbv.l2_saved) {
            s_fbv.l2_saved = 1;
            s_fbv.l2_mode = td5_light2_mode(); s_fbv.l2_refl = td5_light2_reflections(); s_fbv.l2_wet = td5_light2_wet_roads();
            if (s_fbv.l2_mode < 1) td5_light2_set_mode(1);
            td5_light2_set_reflections(1);
            td5_light2_set_wet_roads(1);
            td5_plat_render_ssr_stats(&s_fbv.ssr0, &s_fbv.gb0, &s_fbv.wet0, NULL);
        }
        td5_plat_render_ssr_stats(&s_fbv.ssr1, &s_fbv.gb1, &s_fbv.wet1, &s_fbv.wet_last);
    }
    if (sc->fb_check == 2) {
        const int live = td5_plat_audio_live_buffers();
        if (s_fbv.ticks == 0) {
            /* every bank loaded at race init: the baseline. Sirens on for two racer slots: a steal must not reset them */
            s_fbv.live0 = s_fbv.live_max = live;
            s_fbv.reloads0 = td5_sound_bank_reloads();
            td5_sound_cop_siren_set(1, 1);
            td5_sound_cop_siren_set(2, 1);
            TD5_LOG_I(LOG_TAG, "f-fb-voice-steal: start: %d live audio buffers, sirens on for slots 1 and 2", live);
        }
        s_fbv.ticks++;
        if (live > s_fbv.live_max) s_fbv.live_max = live;
        s_fbv.reloads = td5_sound_bank_reloads() - s_fbv.reloads0;
        if (s_fbv.reloads > 0) {
            s_fbv.siren_ticks++;
            if (!td5_sound_cop_siren_is_on(1) || !td5_sound_cop_siren_is_on(2) || !td5_sound_siren_is_enabled()) {
                if (s_fbv.siren_lost++ == 0)
                    TD5_LOG_W(LOG_TAG, "f-fb-voice-steal: a siren went off after %ld steal(s) at rel tick %d", s_fbv.reloads, rel);
            }
        }
    }
    if (sc->wx_check) {
        int v;
        s_fbv.wx_ticks++;
        if (td5_weather_roads_wet()) s_fbv.wx_wet++;
        if (g_td5.weather != TD5_WEATHER_RAIN || td5_roam_session_weather() != TD5_WEATHER_RAIN) s_fbv.wx_weather_bad++;
        if (s_fbv.wx_grip < 0) s_fbv.wx_grip = td5_weather_grip_pct();
        if (td5_weather_grip_pct() != (sc->wx_check == 2 ? 100 : s_fbv.wx_grip) || (sc->wx_check == 1 && s_fbv.wx_grip >= 100))
            s_fbv.wx_grip_bad++;
        for (v = 0; v < TD5_MAX_VIEWPORTS; v++) {
            const int a = td5_vfx_get_weather_active_count(v);
            if (a > s_fbv.wx_act[v]) s_fbv.wx_act[v] = a;
        }
    }
}

/* [round F FB] f-fb-parked-hidden: the planted car and what it did (td5_selftest_sim_tick, end of every race tick) */
static struct {
    int     slot;                 /* the traffic slot planted, -1 = none found */
    int     a_valid, b_valid;     /* window ticks where the slot stayed parked through the tick */
    int     draft_hits;           /* ticks slot 0's slipstream came from the planted car */
    int     push_hits;            /* ticks the planted car was moved by a pass (a depenetration) */
    int     unparked;             /* ticks the spawner had taken the slot back */
    int32_t px, py, pz;           /* where it was put at the end of the last tick */
    int     planted;
} s_fbp;

static void st_fb_park_tick(const RaceScenario *sc, int rel)
{
    TD5_Actor *pl, *pk;
    static int s_start = -1;
    if (!sc || sc->fb_check != 1) return;
    if (s_start != s_race_start_tick) { s_start = s_race_start_tick; memset(&s_fbp, 0, sizeof s_fbp); s_fbp.slot = -1; }
    if (rel <= 0) return;
    pl = td5_game_get_actor(0);
    if (s_fbp.slot < 0) {   /* the last traffic slot of the field */
        int s = td5_game_get_total_actor_count() - 1;
        if (s >= TD5_MAX_TOTAL_ACTORS) s = TD5_MAX_TOTAL_ACTORS - 1;
        for (; s >= g_traffic_slot_base; s--) {
            TD5_Actor *a = td5_game_get_actor(s);
            if (a && a->car_definition_ptr) { s_fbp.slot = s; break; }
        }
        if (s_fbp.slot < 0) return;
        TD5_LOG_I(LOG_TAG, "f-fb-parked: planting traffic slot %d", s_fbp.slot);
    }
    pk = td5_game_get_actor(s_fbp.slot);
    if (!pl || !pk) return;
    /* 1. judge the tick that just ran with last tick's plant */
    if (s_fbp.planted) {
        const int still = td5_ai_traffic_dynamic_parked(s_fbp.slot);
        if (!still) s_fbp.unparked++;
        else if (rel <= 90) {
            s_fbp.a_valid++;
            if (td5_physics_draft_source(0) == s_fbp.slot) s_fbp.draft_hits++;
        } else {
            s_fbp.b_valid++;
            /* a push is horizontal: Y is the ground settle the parked car gets anyway */
            if (pk->world_pos.x != s_fbp.px || pk->world_pos.z != s_fbp.pz) {
                if (s_fbp.push_hits++ < 3)
                    TD5_LOG_I(LOG_TAG, "f-fb-parked: planted car moved by (%d, %d, %d) (24.8) at rel %d",
                              (int)(pk->world_pos.x - s_fbp.px), (int)(pk->world_pos.y - s_fbp.py),
                              (int)(pk->world_pos.z - s_fbp.pz), rel);
            }
        }
        s_fbp.planted = 0;
    }
    /* 2. plant for the next tick: parked + invisible (as the spawner leaves a despawned car), in the path */
    if ((rel >= 30 && rel < 90) || (rel >= 100 && rel < 140)) {
        const int h = (pl->euler_accum.yaw >> 8) & 0xFFF;
        const int32_t ahead = rel < 90 ? 1500 : 0;   /* raw units: inside the draft cone / right on top */
        td5_ai_traffic_replay_force(s_fbp.slot, 0);
        pk->world_pos.x = pl->world_pos.x + (int32_t)lround(sin(h * (6.283185307179586 / 4096.0)) * ahead) * 256;
        pk->world_pos.z = pl->world_pos.z + (int32_t)lround(cos(h * (6.283185307179586 / 4096.0)) * ahead) * 256;
        pk->world_pos.y = pl->world_pos.y;
        pk->euler_accum = pl->euler_accum;
        pk->rotation_matrix = pl->rotation_matrix;
        pk->linear_velocity_x = pk->linear_velocity_y = pk->linear_velocity_z = 0;
        pk->vehicle_mode = 0;              /* not a scripted car: the anti-tunnel pass would skip it anyway */
        pk->wheel_contact_bitmask = 0;
        s_fbp.px = pk->world_pos.x; s_fbp.py = pk->world_pos.y; s_fbp.pz = pk->world_pos.z;
        s_fbp.planted = 1;
    }
}

/* [round H HD] DEV hand-test knobs (hand_test.py / docs/HAND_TESTS.md), live outside the suite too.
 * TD5RE_DEV_WRECK_AHEAD=M: once per race, at sim tick TD5RE_DEV_WRECK_TICK (default 150, just after the
 * countdown), racer slot 1 is knocked out and parked M metres ahead of the player's nose on its line
 * (td5_physics_wreck_dev_plant_racer, the fdw2 row's planter): a wreck to push. Needs 1+ opponents. */
static void st_handtest_sim_tick(void)
{
    static int s_m = -2, s_at = 150, s_done;
    static unsigned s_last_tick;
    unsigned t;
    if (s_m == -2) {
        s_m = td5_env_int("TD5RE_DEV_WRECK_AHEAD", 0, 0, 200);
        s_at = td5_env_int("TD5RE_DEV_WRECK_TICK", 150, 1, 100000);
    }
    if (s_m <= 0 || g_td5.game_state != TD5_GAMESTATE_RACE) return;
    t = (unsigned)g_td5.simulation_tick_counter;
    if (t < s_last_tick) s_done = 0;   /* a new race (restart): plant again */
    s_last_tick = t;
    if (s_done || (int)t < s_at) return;
    s_done = 1;
    {
        const int sp = td5_physics_wreck_dev_plant_racer(1, 0, -s_m);
        TD5_LOG_I(LOG_TAG, "hand test: TD5RE_DEV_WRECK_AHEAD=%d -> racer 1 wrecked %d m ahead (span %d) at tick %u",
                  s_m, s_m, sp, t);
    }
}

/* [round H HD] DEV: TD5RE_DEV_AUTO_REPLAY=1 walks the RACE RESULTS screen to VIEW REPLAY (the f-fb-roam-replay
 * row's presses, without the suite): OK on the results table, then VIEW REPLAY on the post-race menu, each once
 * the screen has settled ~0.75 s. Per frame, outside the suite only. */
static void st_handtest_frame(void)
{
    static int s_on = -1, s_ff_race = -1, s_settle, s_rel, s_pressed;
    if (s_on < 0) s_on = td5_env_int("TD5RE_DEV_AUTO_REPLAY", 0, 0, 1);
    /* TD5RE_DEV_FF_RACE_ONLY=1: --TraceFastForward speeds the race only; back to 1x on the results screen,
     * so the replay after it plays at normal speed */
    if (s_ff_race < 0) s_ff_race = td5_env_int("TD5RE_DEV_FF_RACE_ONLY", 0, 0, 1);
    if (s_ff_race && !s_active && g_td5.ini.trace_fast_forward > 1.0f &&
        td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS && g_td5.game_state != TD5_GAMESTATE_RACE) {
        g_td5.ini.trace_fast_forward = 1.0f;
        TD5_LOG_I(LOG_TAG, "hand test: TD5RE_DEV_FF_RACE_ONLY -> fast forward back to 1x at the results");
    }
    if (!s_on || s_active) return;
    if (s_rel > 0 && --s_rel == 0) td5_plat_input_inject_key(0x1C, 0);
    if (td5_frontend_get_screen() != TD5_SCREEN_RACE_RESULTS || g_td5.game_state == TD5_GAMESTATE_RACE) {
        s_settle = 0;
        if (g_td5.game_state == TD5_GAMESTATE_RACE) s_pressed = 0;
        return;
    }
    if (s_pressed || s_rel > 0 || !td5_frontend_harness_ready() || ++s_settle < 45) return;
    td5_frontend_harness_force_input(1);
    if (td5_frontend_harness_select_label("VIEW REPLAY") >= 0) {
        td5_plat_input_inject_key(0x1C, 1);
        s_rel = 3;
        s_pressed = 1;
        TD5_LOG_I(LOG_TAG, "hand test: TD5RE_DEV_AUTO_REPLAY pressed VIEW REPLAY");
    } else if (td5_frontend_harness_select_label("OK") >= 0) {
        td5_plat_input_inject_key(0x1C, 1);   /* the results table: OK -> the post-race menu */
        s_rel = 3;
        s_settle = 0;
        TD5_LOG_I(LOG_TAG, "hand test: TD5RE_DEV_AUTO_REPLAY pressed OK on the results");
    }
}

void td5_selftest_sim_tick(void)
{
    const RaceScenario *sc;
    int tick;
    st_handtest_sim_tick();
    st_fb_forced_rebase();
    if (!s_active || s_phase != PH_RACES || s_sub != SS_RACE_RUNNING || !st_tick_sample_on()) return;
    if (g_td5.game_state != TD5_GAMESTATE_RACE) return;
    sc = st_race_at(s_step);
    if (!sc) return;
    tick = g_td5.simulation_tick_counter;
    st_sim_sample(sc, tick);
    st_fb_park_tick(sc, tick - s_race_start_tick);   /* [round F FB] */
    st_fbv_tick(sc, tick - s_race_start_tick);       /* [round F FB] voice steal + [item 5] rain rows */
    if (sc->ib_check) td5_ib_test_tick((long)(tick - s_race_start_tick));   /* [round I IB] */
    if (sc->cc_check == 1 || sc->cc_check == 4) {   /* [round F FB item 3] a scripted arrest through the ram path */
        static int s_done_start = -1;
        static const RaceScenario *s_done_sc;   /* the row + race the arrest was made in (rows can share a start tick) */
        const int victim = sc->cc_check == 1 ? 1 : 2, cop = td5_game_cop_chase_cop_slot();
        if (td5_roam_race_cop_chase() && td5_roam_race_state() == TD5_RRACE_RACING && cop >= 0 &&
            td5_roam_race_cc_free(victim) && (s_done_start != s_race_start_tick || s_done_sc != sc)) {
            static long s_go;
            const long rt = (long)tick - (long)s_race_start_tick;
            if (rt >= 200) {
                int k;
                for (k = 0; k < 12 && td5_roam_race_cc_free(victim) && g_wanted_damage_state[victim] > 0; k++)
                    td5_ai_wanted_cop_hit(cop, victim, 30000);
                TD5_LOG_I(LOG_TAG, "cc: scripted arrest of slot %d by cop %d at race tick %ld (%d hits), damage left %d",
                          victim, cop, rt, k, (int)g_wanted_damage_state[victim]);
                s_done_start = s_race_start_tick;
                s_done_sc = sc;
                (void)s_go;
            }
        }
    }
    /* [integ round Z] DEV control of the zc rows' stall measure: TD5RE_SELFTEST_ZC_PLANT_STOP=<slot>
     * holds that car still (speed and velocity zeroed at the end of every sim tick) for 150 ticks
     * from race tick 600, a planted real stop: the row must FAIL with a stall. */
    {   /* [round I IA item 6] DEV control of the stuck check: TD5RE_SELFTEST_PLANT_STOP=<slot> holds that car still for the
         * whole race (speed and velocity zeroed at the end of every sim tick): the row must FAIL "slots no progress" */
        const int ps = td5_env_int("TD5RE_SELFTEST_PLANT_STOP", -1, -1, TD5_MAX_RACER_SLOTS - 1);
        TD5_Actor *pa = ps >= 0 ? td5_game_get_actor(ps) : NULL;
        if (pa) { pa->longitudinal_speed = 0; pa->linear_velocity_x = 0; pa->linear_velocity_y = 0; pa->linear_velocity_z = 0; }
    }
    if (sc->zc_check) {
        const int ps = td5_env_int("TD5RE_SELFTEST_ZC_PLANT_STOP", -1, -1, TD5_MAX_RACER_SLOTS - 1);
        const int rel = tick - s_race_start_tick;
        if (ps >= 0 && rel >= 600 && rel < 750) {
            TD5_Actor *pa = td5_game_get_actor(ps);
            if (pa) {
                pa->longitudinal_speed = 0;
                pa->linear_velocity_x = 0; pa->linear_velocity_y = 0; pa->linear_velocity_z = 0;
                if (rel == 600) TD5_LOG_I(LOG_TAG, "zc plant: slot %d held still for 150 ticks from rel 600", ps);
            }
        }
    }
    if (sc->roam > 0 && !s_roam_captured && (st_roam_done() || tick - s_race_start_tick >= s_race_budget))
        st_roam_capture();
    if (!sc->natural_finish &&
        (tick - s_race_start_tick >= s_race_budget || (sc->roam > 0 && !sc->ve_check && st_roam_done()) ||
         (sc->police > 0 && td5_police_test_done())))
        td5_game_selftest_end_race();   /* the frame code sees the same condition and waits for the menu */
}

/* [round I IA item 4] DEV leak injection for the degradation series rows (repeat_group > 0), to prove each check FAILS:
 *   TD5RE_SELFTEST_INJECT_LEAK_MB=N   N MB committed and touched at each series race, never freed (private bytes)
 *   TD5RE_SELFTEST_INJECT_HANDLES=N   N event handles opened at each series race, never closed (handles)
 *   TD5RE_SELFTEST_INJECT_HEAP=N      N game-heap blocks allocated at each series race, never freed (heap balance)
 *   TD5RE_SELFTEST_INJECT_FRAME_MS=N  every rendered frame of the k-th race of a series sleeps k*N ms (frame time) */
static int s_deg_index[8];   /* races of each group run so far */
static int s_deg_frame_ms;   /* this race's injected sleep per frame */
static void st_deg_inject(const RaceScenario *sc)
{
    int mb, nh, nb, fm, k, g = sc->repeat_group;
    s_deg_frame_ms = 0;
    if (g <= 0 || g >= 8) return;
    k = s_deg_index[g]++;
    mb = td5_env_int("TD5RE_SELFTEST_INJECT_LEAK_MB", 0, 0, 1024);
    nh = td5_env_int("TD5RE_SELFTEST_INJECT_HANDLES", 0, 0, 100000);
    nb = td5_env_int("TD5RE_SELFTEST_INJECT_HEAP", 0, 0, 1000000);
    fm = td5_env_int("TD5RE_SELFTEST_INJECT_FRAME_MS", 0, 0, 100);
    if (mb > 0) {
        char *p = (char *)malloc((size_t)mb << 20);
        if (p) memset(p, 0x5A, (size_t)mb << 20);   /* leaked on purpose */
    }
    for (; nh > 0; nh--) (void)CreateEventA(NULL, FALSE, FALSE, NULL);   /* leaked on purpose */
    for (; nb > 0; nb--) (void)td5_plat_heap_alloc(16);                    /* leaked on purpose */
    s_deg_frame_ms = k * fm;
    if (mb || fm || td5_env_int("TD5RE_SELFTEST_INJECT_HANDLES", 0, 0, 100000) || td5_env_int("TD5RE_SELFTEST_INJECT_HEAP", 0, 0, 1000000))
        TD5_LOG_W(LOG_TAG, "%s: DEV leak injection (series %d race %d): %d MB, handles, heap, %d ms/frame", sc->name, g, k + 1,
                  mb, s_deg_frame_ms);
}

static void st_tick_races(uint32_t now)
{
    const RaceScenario *sc = st_race_at(s_step);
    StepRow *row = (s_row_count > 0 &&
                    s_rows[s_row_count - 1].kind == 'R' &&
                    strcmp(s_rows[s_row_count - 1].name, sc->name) == 0)
                   ? &s_rows[s_row_count - 1] : NULL;

    switch (s_sub) {
    case SS_ENTER:
        if (g_td5.game_state != TD5_GAMESTATE_MENU) return;
        {   /* DEV: TD5RE_SELFTEST_ONLY=<name substring> runs only the matching race rows (iteration speed) */
            const char *only = getenv("TD5RE_SELFTEST_ONLY");
            if (only && only[0] && !strstr(sc->name, only)) { st_next_step(); return; }
        }
        /* [round Z ZB] the two MEASUREMENT rows (zb1-wedge-census, zb2-wreck-census: minutes of real-finish racing,
         * always PASS) run only when named in TD5RE_SELFTEST_ROWS, never in the smoke / full suite */
        if (!s_row_map_on && (sc->u_check == 402 || sc->u_check == 404)) { st_next_step(); return; }
        /* One race can take a while on first asset load; generous budget. */
        st_begin_step(sc->name, 60000);
        row = st_new_row(sc->name, 'R');
        if (row) row->repeat_group = sc->repeat_group;
        st_apply_scenario(sc);
        st_deg_inject(sc);                           /* [round I IA item 4] DEV, no-op without the knobs */
        st_hand_arm(sc);                             /* [round I IA item 8] log probes of the hand-judged rows */
        st_ia_arm(sc);                               /* [round I IA item 9] coverage flows (no-op on other rows) */
        if (sc->ve_check) st_ve_reset(sc);           /* [round VE] */
        if (sc->human_drive > 0) st_drive_arm(sc);   /* [R1026 K] after apply: it forces auto_throttle OFF */
        if (sc->roam > 0) st_roam_arm(sc);           /* [roam F2-D] after apply: auto_throttle OFF + roam session */
        if (sc->fc_check) st_fc_arm(sc);             /* [round F FC] after the roam arm (tour + rebase knobs) */
        if (sc->gd_check) st_gd_arm(sc);             /* [round G GD] */
        if (sc->laps_menu > 0 && !sc->roam)          /* [round TA] t3-laps-shipped laps a circuit: the AI drives it */
            g_td5.ini.auto_throttle = 0;
        if (sc->police > 0) {                        /* [round H HH] slot 0 a human; the police test drives */
            g_td5.ini.auto_throttle = 0;
            g_td5.ini.player_is_ai  = 0;
            td5_police_test_arm(sc->police >= 3 ? sc->police   /* [round TB] TD5_POLICE_TEST_TB_* (3..5) */
                                : sc->police == 2 ? TD5_POLICE_TEST_FULL : TD5_POLICE_TEST_SMOKE);
        }
        if (sc->ib_check) td5_ib_test_arm(sc->ib_check);   /* [round I IB] after apply */
        g_td5.ini.auto_race = 1;      /* the MENU state consumes this next frame */
        s_race_launch_ms = now;
        s_sub = SS_RACE_WAIT_START;
        break;

    case SS_RACE_WAIT_START:
        if (g_td5.game_state == TD5_GAMESTATE_RACE) {
            if (row) row->load_ms = now - s_race_launch_ms;
            s_race_start_ms   = now;
            s_race_start_tick = g_td5.simulation_tick_counter;
            s_last_sim_tick   = s_race_start_tick;
            st_histo_reset();
            st_inv_reset();                          /* [NEW SUITE] arm damage checker */
            if (sc->roam == 2) s_inv.active = 0;     /* [roam F2-D] the corner matrix teleports the car between runs */
            st_chaos_pane_reset();                   /* [CHAOS CO-OP] arm pane check  */
            s_race_budget = st_depth_ticks(sc->depth);
            /* Running budget: tick target at 30 Hz / ff, plus countdown and
             * fade margins. Natural finishes get a much longer leash. */
            s_step_deadline_ms = now + st_row_run_leash_ms(sc, s_scenario_ff);
        } else if ((int32_t)(now - s_step_deadline_ms) >= 0) {
            st_finish_row(row, ST_FAIL, "race never started (timeout)");
            g_td5.ini.auto_race = 0;
            st_reset_scenario_fields();
            st_next_step();
        }
        break;

    case SS_RACE_RUNNING:   /* fallthrough guard — reached via WAIT_START below */
        break;

    case SS_RACE_WAIT_MENU:
        if (g_td5.game_state == TD5_GAMESTATE_MENU) {
            s_settle_frames = 0;
            s_sub = SS_RACE_POST_MENU;
            if (sc->ve_check && !s_ve.done) { st_ve_begin(now); s_sub = SS_VE_FLOW; }   /* [round VE] */
            if (s_ia.kind == IA_REPLAY || s_ia.kind == IA_CUP) {   /* [round I IA item 9] */
                s_ia.race_ticks = s_last_sim_tick - s_race_start_tick;
                s_ia.phase_ms = now;
                td5_frontend_harness_force_input(1);   /* injected keys reach a window in the background */
                s_sub = SS_IA_FLOW;
            }
        } else if ((int32_t)(now - s_step_deadline_ms) >= 0) {
            st_finish_row(row, ST_FAIL, "race exit never completed (timeout)");
            st_reset_scenario_fields();
            st_next_step();
        }
        break;

    case SS_VE_FLOW:   /* [round VE] */
        if (st_ve_tick(now)) { s_settle_frames = 0; s_sub = SS_RACE_POST_MENU; }
        break;

    case SS_IA_FLOW:   /* [round I IA item 9] */
        if (st_ia_flow_tick(now)) { s_settle_frames = 0; s_sub = SS_RACE_POST_MENU; }
        break;

    case SS_RACE_POST_MENU:
        s_settle_frames++;
        if (s_settle_frames >= 30) {
            char note[120] = "";
            int status = ST_PASS;
            if (row) {
                float avg, p95; unsigned mx;
                int invstatus;
                st_histo_stats(&avg, &p95, &mx);
                row->frames    = s_histo_n;
                row->avg_ms    = avg;
                row->p95_ms    = p95;
                row->max_ms    = mx;
                row->sim_ticks = s_last_sim_tick - s_race_start_tick;
                /* [NEW SUITE] the invariant checker is the primary verdict. */
                invstatus = st_inv_result(note, sizeof(note));
                if (invstatus > status) status = invstatus;
                /* [R1026 K] human-drive rows: the car MUST have accelerated. */
                if (sc->human_drive > 0) {
                    char dn[120];
                    int ds = st_drive_result(dn, sizeof dn);
                    if (ds == ST_FAIL) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note), "%s", dn);
                    } else {
                        /* bounded append (snprintf here trips -Wformat-truncation) */
                        strncat(note, " ", sizeof(note) - strlen(note) - 1);
                        strncat(note, dn, sizeof(note) - strlen(note) - 1);
                    }
                }
                /* [round H HH] the police drive's verdict (the counters live until the next race init) */
                if (sc->police > 0) {
                    char pn[120];
                    const int ps = td5_police_test_verdict(pn, sizeof pn);
                    if (ps > status || status == ST_PASS) {
                        if (ps > status) status = ps;
                        snprintf(note, sizeof(note), "%s", pn);
                    }
                }
                /* [round I IB] the i-row's own verdict (td5_ib_test.c), merged like the police one */
                if (sc->ib_check) {
                    char ibn[120];   /* = note: no truncation warning */
                    const int ibs = td5_ib_test_verdict(ibn, sizeof ibn);
                    if (ibs > status || status == ST_PASS) {
                        if (ibs > status) status = ibs;
                        snprintf(note, sizeof(note), "%s", ibn);
                    }
                }
                /* [roam F2-D] the roam drive's verdict (captured while the race was live) */
                if (sc->roam > 0) {
                    st_roam_capture();               /* no-op when already captured */
                    if (s_roam_status > status || status == ST_PASS) {
                        if (s_roam_status > status) status = s_roam_status;
                        snprintf(note, sizeof(note), "%s", s_roam_note);
                    }
                    td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);   /* the roam exit left us on the geo selector */
                }
                /* RUN_FINISH rows must actually reach the results screen. */
                if (sc->natural_finish && (s_ia.kind == IA_REPLAY || s_ia.kind == IA_CUP)) {
                    td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);   /* [round I IA item 9] the flow judged the screens */
                } else if (sc->natural_finish) {
                    if (td5_frontend_get_screen() == TD5_SCREEN_RACE_RESULTS) {
                        td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                    } else if (status < ST_FAIL) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note),
                                 "natural finish did not reach results screen");
                    }
                }
                /* [round VE] v12 rows: the flow's verdict replaces the sprint script's (which only drove to the line) */
                /* [round I IA item 3] the WORST of the flow, the invariants and every verdict above (the roam drive, the
                 * natural finish): the flow's status replaced them, so a roam-drive FAIL or a finish that never reached
                 * the results passed on 28 rows. Both notes are kept: the flow's, then the other one when it is worse. */
                if (sc->ve_check) {
                    const int vs = st_ve_status_planted();
                    char keep[120];
                    snprintf(keep, sizeof keep, "%s", note);
                    if (status > vs && status > ST_PASS)
                        snprintf(note, sizeof(note), "%.58s ; %.58s", keep, s_ve.note);
                    else if (status > ST_PASS && keep[0])
                        snprintf(note, sizeof(note), "%.58s ; %.58s", s_ve.note, keep);
                    else
                        snprintf(note, sizeof(note), "%s", s_ve.note);
                    if (vs > status) status = vs;
                }
                /* [round UB] u-row verdicts */
                if (sc->fb_check == 1) {   /* [round F FB] f-fb-parked-hidden */
                    const int ok = s_fbp.slot >= 0 && s_fbp.a_valid >= 30 && s_fbp.b_valid >= 20 &&
                                   s_fbp.draft_hits == 0 && s_fbp.push_hits == 0;
                    char fn[120];
                    snprintf(fn, sizeof fn, "slot %d draft %d/%d push %d/%d unparked %d (%s)", s_fbp.slot, s_fbp.draft_hits,
                             s_fbp.a_valid, s_fbp.push_hits, s_fbp.b_valid, s_fbp.unparked, ok ? "hidden car inert" : "BAD");
                    TD5_LOG_I(LOG_TAG, "f-fb-parked: %s", fn);
                    if (!ok && status < ST_FAIL) status = ST_FAIL;
                    snprintf(note, sizeof note, "%s", fn);
                }
                if (sc->fb_check == 2) {   /* [round F FB] f-fb-voice-steal */
                    const int ok = s_fbv.reloads > 0 && s_fbv.live_max <= s_fbv.live0 && s_fbv.siren_lost == 0 &&
                                   s_fbv.siren_ticks > 0;
                    char fn[160];
                    snprintf(fn, sizeof fn, "steals %ld, audio buffers %d at start, %d at most, sirens off %d/%d ticks (%s)",
                             s_fbv.reloads, s_fbv.live0, s_fbv.live_max, s_fbv.siren_lost, s_fbv.siren_ticks,
                             ok ? "no leak, sirens kept" : "BAD");
                    TD5_LOG_I(LOG_TAG, "f-fb-voice-steal: %s", fn);
                    if (!ok && status < ST_FAIL) status = ST_FAIL;
                    snprintf(note, sizeof note, "%.119s", fn);
                }
                if (sc->fb_check == 3) {   /* [round F FB] f-fb-wet-*: the wet-road term reached the reflection pass */
                    const unsigned np = s_fbv.ssr1 - s_fbv.ssr0, ng = s_fbv.gb1 - s_fbv.gb0, nw = s_fbv.wet1 - s_fbv.wet0;
                    const int ok = np > 0 && ng == np && nw > 0 && s_fbv.wet_last > 0.0f;
                    char fn[160];
                    snprintf(fn, sizeof fn, "ssr passes %u, read the G-buffer %u, wet boost %u (last %.2f) (%s)", np, ng, nw,
                             (double)s_fbv.wet_last, ok ? "wet roads reach the pass" : "BAD: no sheen can show");
                    TD5_LOG_I(LOG_TAG, "f-fb-wet: %s", fn);
                    if (s_fbv.l2_saved) {   /* the options as they were */
                        td5_light2_set_mode(s_fbv.l2_mode); td5_light2_set_reflections(s_fbv.l2_refl);
                        td5_light2_set_wet_roads(s_fbv.l2_wet);
                    }
                    if (!ok && status < ST_FAIL) status = ST_FAIL;
                    if (!sc->wx_check) snprintf(note, sizeof note, "%.119s", fn);
                }
                if (sc->wx_check) {   /* [round F FB item 5] the rain rows: the race's own verdict, then the weather's */
                    const int panes = 1 + (sc->mp_ai_players > 0 ? sc->mp_ai_players : 0);
                    int ok = s_fbv.wx_ticks > 0 && s_fbv.wx_wet == s_fbv.wx_ticks && s_fbv.wx_weather_bad == 0 &&
                             s_fbv.wx_grip_bad == 0, pv;
                    for (pv = 0; pv < panes && pv < TD5_MAX_VIEWPORTS; pv++) if (s_fbv.wx_act[pv] <= 0) ok = 0;
                    char base[120], wn[200];
                    snprintf(base, sizeof base, "%s", note);
                    snprintf(wn, sizeof wn, "rain %s: wet %d/%d, grip %d%%, drops %d/%d/%d; %.90s", ok ? "ok" : "BAD",
                             s_fbv.wx_wet, s_fbv.wx_ticks, s_fbv.wx_grip, s_fbv.wx_act[0], s_fbv.wx_act[1], s_fbv.wx_act[2],
                             base);
                    TD5_LOG_I(LOG_TAG, "f-fb-rain: %s (weather bad %d, grip bad %d)", wn, s_fbv.wx_weather_bad, s_fbv.wx_grip_bad);
                    if (!ok && status < ST_FAIL) status = ST_FAIL;
                    snprintf(note, sizeof note, "%.119s", wn);
                }
                if (sc->u_check && status < ST_FAIL) {
                    char un[512];
                    int fail = 0;
                    un[0] = 0;
                    if (!s_u_cap) { fail = 1; snprintf(un, sizeof un, "race never ran a tick"); }
                    else switch (sc->u_check) {
                    case 3:
                        fail = !(g_td5.ini.speed_units == 1 && td5_save_get_speed_units() == 1);
                        snprintf(un, sizeof un, "speed units hud=%s results=%s (SpeedUnitsChosen=%d)",
                                 g_td5.ini.speed_units ? "KPH" : "MPH", td5_save_get_speed_units() ? "KPH" : "MPH",
                                 g_td5.ini.speed_units_chosen);
                        break;
                    case 4:
                        fail = frontend_random_selftest(s_u_track, s_u_car, un, sizeof un);
                        break;
                    case 51:
                        fail = !(s_u_traffic == 1 && s_u_vol == 4 && s_u_max_traffic > 0);
                        snprintf(un, sizeof un, "time trial: traffic=%d vol=%d (asked 4) police=%d collisions=%d, "
                                 "%d traffic cars live at most", s_u_traffic, s_u_vol, s_u_police, s_u_coll,
                                 s_u_max_traffic);
                        break;
                    case 52:
                        fail = !(s_u_coll == s_u_want_coll && s_u_cp == s_u_want_cp);
                        snprintf(un, sizeof un, "single race: collisions %d (asked %d), checkpoint timers %d (asked %d)",
                                 s_u_coll, s_u_want_coll, s_u_cp, s_u_want_cp);
                        break;
                    case 53:
                        fail = !(s_u_traffic == 1 && s_u_vol == 1);
                        snprintf(un, sizeof un, "cop chase: traffic=%d vol=%d (asked LOW=1 after VERY HIGH), %d traffic cars",
                                 s_u_traffic, s_u_vol, s_u_max_traffic);
                        break;
                    case 54:
                        fail = !(s_u_tier == 2);
                        snprintf(un, sizeof un, "drag: difficulty tier %d (asked 2 after 0)", s_u_tier);
                        break;
                    case 61:   /* [round UE] Q1 */
                        fail = !(s_u_wanted == 1 && s_u_traffic == 0 && s_u_vol == 0 && s_u_max_traffic == 0);
                        snprintf(un, sizeof un, "cop chase: wanted=%d traffic=%d vol=%d (asked OFF after VERY HIGH), "
                                 "%d traffic cars live at most", s_u_wanted, s_u_traffic, s_u_vol, s_u_max_traffic);
                        break;
                    case 62:   /* [round UE] Q2..Q6 + no gap */
                        fail = frontend_ue_rows_selftest(un, sizeof un);
                        break;
                    case 71:   /* [round UF] split-screen car grid RANDOM */
                        fail = frontend_uf_mp_random_selftest(un, sizeof un);
                        break;
                    case 83:   /* [round VA] item 3: no high scores after a drag race */
                        fail = frontend_v3_drag_hs_selftest(un, sizeof un);
                        break;
                    case 106:  /* [round VC] SP cop chase: no place at the end, BUSTED / ESCAPED per speeder */
                        fail = st_v6_verdict(un, sizeof un);
                        break;
                    case 120: { /* [round Y YC item 1] Montego track-pool lookups */
                        const int pool = td5_asset_track_pool_index(17, 0);
                        const int prof = td5_camera_trackside_profile_count_for_pool(pool);
                        const int rec  = td5_asset_resolve_checkpoint_record_index(17, 0);
                        const int traf = td5_asset_resolve_traffic_model_index(17, 0, 0);
                        const int rpool = td5_asset_track_pool_index(17, 1);
                        const int ccnt = td5_game_get_minimap_checkpoint_count();
                        const int cs0  = td5_game_get_minimap_checkpoint_span(0);
                        fail = !(s_u_track == 17 && pool == 39 && prof == 13 && rec == 38 && traf == -1 &&
                                 rpool == 0 && ccnt == 5 && cs0 == 35);
                        snprintf(un, sizeof un, "track %d: pool %d (want 39), replay cam profiles %d (want 13), "
                                 "checkpoint record %d (want 38), live checkpoints %d first span %d (want 5/35), "
                                 "traffic model %d (want -1), reverse pool %d (want 0), %d traffic cars live",
                                 s_u_track, pool, prof, rec, ccnt, cs0, traf, rpool, s_u_max_traffic);
                        break;
                    }
                    case 601: case 602: case 603: case 604:  /* [round F FD wrecks] pushable wrecks */
                        fail = st_fdw_verdict(sc->u_check, un, sizeof un);
                        break;
                    case 403: case 404:  /* [round Z ZB] item 2: traffic wrecks retire */
                        fail = st_zb2_verdict(sc->u_check, un, sizeof un);
                        break;
                    case 401: case 402:  /* [round Z ZB] item 1: AI wedge reverse out */
                        fail = st_zb1_verdict(sc->u_check, un, sizeof un);
                        break;
                    case 202:  /* [round Y YE] item 1: an AI racer gets past a wreck in its lane */
                        fail = st_ye1_verdict(un, sizeof un);
                        break;
                    case 201:  /* [round Y YE] item 3: an infected target is dropped by the AI cop */
                        fail = st_ye3_verdict(un, sizeof un);
                        break;
                    case 301: case 302: case 303: case 304:   /* [integ round Y] one row per YH fix */
                        fail = st_yh_verdict(sc->u_check, un, sizeof un);
                        break;
                    case 411: case 412:   /* [round Z ZA] AI racers through TD6 branches */
                        fail = st_za_verdict(un, sizeof un);
                        break;
                    case 501:   /* [round F FD] item 1: left corridors on the auto track */
                        fail = st_fd1_verdict(un, sizeof un);
                        break;
                    case 503:   /* [round F FD] item 2: a full field through Moscow's forks */
                        snprintf(un, sizeof un, "finished %d/%d, stalls %d (corridor %d)", s_fd1_finished, s_fd1_racers,
                                 s_fd1_stall_left + s_fd1_stall_other, s_fd1_stall_left);
                        fail = s_fd1_racers <= 0 || s_fd1_finished < s_fd1_racers;
                        break;
                    case 505: { /* [round F FD feature 5] divided stretches: both carriageways, traffic directions */
                        int b, no = 0, nra = 0;
                        for (b = 0; b < 32; b++) { no += (s_fd5_onc >> b) & 1u; nra += (s_fd5_race >> b) & 1u; }
                        snprintf(un, sizeof un, "finished %d/%d stalls %d; racers on an oncoming carriageway %d; on a race "
                                 "carriageway %d; traffic on oncoming %ld samples (wrong way %ld); on race %ld (wrong way %ld); "
                                 "one-lane waits %d",
                                 s_fd1_finished, s_fd1_racers, s_fd1_stall_left + s_fd1_stall_other, no, nra,
                                 s_fd5_trf_onc, s_fd5_trf_onc_bad, s_fd5_trf_race, s_fd5_trf_race_bad,
                                 td5_ai_traffic_div_wait_count());
                        fail = s_fd1_racers <= 0 || s_fd1_finished < s_fd1_racers || no <= 0 || nra <= 0 ||
                               s_fd5_trf_onc_bad > 0 || s_fd5_trf_race_bad > 0 || s_fd5_trf_onc + s_fd5_trf_race <= 0;
                        break;
                    }
                    case 506: { /* [round F FD feature 6] the road-through arch: everybody through it and home */
                        int b, nu = 0;
                        for (b = 0; b < 32; b++) nu += (s_fd6_under >> b) & 1u;
                        snprintf(un, sizeof un, "arch span %d; finished %d/%d stalls %d; racers through the arch %d",
                                 td5_trackgen_arch_span(), s_fd1_finished, s_fd1_racers,
                                 s_fd1_stall_left + s_fd1_stall_other, nu);
                        fail = td5_trackgen_arch_span() < 0 || s_fd1_racers <= 0 || s_fd1_finished < s_fd1_racers ||
                               nu < s_fd1_racers;
                        break;
                    }
                    case 507:   /* [round F FD feature 3] shortcuts: taken, and quicker */
                        fail = st_fd3_verdict(un, sizeof un);
                        break;
                    case 504:   /* [round F FD feature 4] roundabouts: both halves, arm traffic */
                        fail = st_fd4_verdict(un, sizeof un);
                        break;
                    case 502:   /* [round F FD] item 1: lane-assisted player out of a left corridor */
                        fail = st_fd1_assist_verdict(un, sizeof un);
                        break;
                    case 63: { /* [round UE] shadows follow the drawn sun (RT off) */
                        const float d = s_ue_shadow[0] * s_ue_sky[0] + s_ue_shadow[1] * s_ue_sky[1] +
                                        s_ue_shadow[2] * s_ue_sky[2];
                        if (s_ue_shadow_cls == -99) { fail = 1; snprintf(un, sizeof un, "shadow sun never sampled"); break; }
                        fail = !(td5_rt_active() == 0 && s_ue_sky_cls == TD5_SKY_SUNNY &&
                                 s_ue_shadow_cls == TD5_SKY_SUNNY && d > 0.9999f);
                        snprintf(un, sizeof un, "rt=%d sky cls %d (%.3f,%.3f,%.3f) shadow cls %d (%.3f,%.3f,%.3f) dot %.5f",
                                 td5_rt_active(), s_ue_sky_cls, s_ue_sky[0], s_ue_sky[1], s_ue_sky[2], s_ue_shadow_cls,
                                 s_ue_shadow[0], s_ue_shadow[1], s_ue_shadow[2], (double)d);
                        break;
                    }
                    }
                    TD5_LOG_I(LOG_TAG, "%s: %s -> %s", sc->name, un, fail ? "FAIL" : "PASS");
                    if (fail) { status = ST_FAIL; snprintf(note, sizeof(note), "%s", un); }
                    else {
                        size_t nl = strlen(note);
                        if (nl < sizeof(note) - 1) snprintf(note + nl, sizeof(note) - nl, " | %s", un);
                    }
                }
                /* [round X item 12] x12-overrides-*: byte +0x01 after the load = the original's */
                if (sc->strip_check && status < ST_FAIL) {
                    char xn[220];
                    const int fail = st_x12_verdict(sc, xn, sizeof xn);
                    TD5_LOG_I(LOG_TAG, "%s: %s -> %s", sc->name, xn, fail ? "FAIL" : "PASS");
                    if (fail) { status = ST_FAIL; snprintf(note, sizeof(note), "%.115s", xn); }
                    else {
                        size_t nl = strlen(note);
                        if (nl < sizeof(note) - 1) {
                            int w = snprintf(note + nl, sizeof(note) - nl, " | %.100s", xn);
                            (void)w;   /* a long note is cut, never a warning */
                        }
                    }
                }
                /* [round TA] t3-laps-shipped: the race ran the LAPS picked after the race type, and ended there. */
                if (sc->laps_menu > 0 && !sc->roam && status < ST_FAIL) {
                    const int used = g_td5.circuit_lap_count;
                    size_t nl = strlen(note);
                    if (used != sc->laps_menu || s_t3_max_lap != sc->laps_menu) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note), "laps: asked %d, race used %d, player finished lap %d",
                                 sc->laps_menu, used, s_t3_max_lap);
                    } else if (nl < sizeof(note) - 1) {
                        snprintf(note + nl, sizeof(note) - nl, " laps asked %d used %d finished %d",
                                 sc->laps_menu, used, s_t3_max_lap);
                    }
                }
                /* [round UG] ug-shadow-visible*: the RT-off sun-shadow pass darkens real shadows. */
                if (sc->ug_check && status < ST_FAIL) {
                    size_t nl = strlen(note);
                    if (s_ug_fail != 0) {
                        status = ST_FAIL;
                        int w = snprintf(note, sizeof(note), "ug: %.100s", s_ug_fail < 0 ? "never judged" : s_ug_note);
                        (void)w;   /* return used: a long note is cut, never a warning */
                    } else if (nl < sizeof(note) - 1) {
                        int w = snprintf(note + nl, sizeof(note) - nl, " %.100s", s_ug_note);
                        (void)w;
                    }
                }
                /* [round Z ZF] z-rows */
                if ((sc->z_check == 601 || sc->z_check == 602) && status < ST_FAIL) {
                    char zn[220];
                    if (st_zf_verdict(sc->z_check, zn, sizeof zn)) status = ST_FAIL;
                    TD5_LOG_I(LOG_TAG, "zf verdict %s: %s", sc->name, zn);
                    int w = snprintf(note, sizeof(note), "%s%.100s", status == ST_FAIL ? "zf FAIL: " : "", zn);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round F FF] ff-mods-*: judged at arm time, before the race */
                if (sc->mods_check) {
                    if (sc->mods_check >= 7) st_ff_verdict(sc->mods_check);   /* [round F FF item 2] after-race rows */
                    if (s_ff_fail != 0) status = ST_FAIL;
                    int w = snprintf(note, sizeof(note), "%s%.110s", s_ff_fail != 0 ? "ff FAIL: " : "",
                                     s_ff_fail < 0 ? "never judged" : s_ff_note);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round Z ZC] zc-smart-line-* */
                if (sc->zc_check && status < ST_FAIL) {
                    char zn[200];
                    if (st_zc_verdict(sc, zn, sizeof zn)) status = ST_FAIL;
                    int w = snprintf(note, sizeof(note), "%s%.110s", status == ST_FAIL ? "zc FAIL: " : "", zn);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round F FC] fc rows */
                if (sc->fc_check && status < ST_FAIL) {
                    char fn[200];
                    if (st_fc_verdict(sc, fn, sizeof fn)) status = ST_FAIL;
                    int w = snprintf(note, sizeof(note), "%s%.110s", status == ST_FAIL ? "fc FAIL: " : "", fn);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round G GD] gd rows */
                if (sc->gd_check && status < ST_FAIL) {
                    char gn[200];
                    if (st_gd_verdict(sc, gn, sizeof gn)) status = ST_FAIL;
                    int w = snprintf(note, sizeof(note), "%s%.110s", status == ST_FAIL ? "gd FAIL: " : "", gn);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round Y YI] y-rows */
                if (sc->y_check && status < ST_FAIL) {
                    char yn[150];
                    if (st_yi_verdict(sc, yn, sizeof yn)) status = ST_FAIL;
                    int w = snprintf(note, sizeof(note), "%s%.110s", status == ST_FAIL ? "yi FAIL: " : "", yn);
                    (void)w;   /* return used: a long note is cut, never a warning */
                }
                /* [round VB] v4-tunnel-no-shadow: no sun-shadow wedges under the tunnel roof. */
                if (sc->vb_check && status < ST_FAIL) {
                    size_t nl = strlen(note);
                    if (s_vb_fail != 0) {
                        status = ST_FAIL;
                        int w = snprintf(note, sizeof(note), "vb: %.100s", s_vb_fail < 0 ? "never judged" : s_vb_note);
                        (void)w;
                    } else if (nl < sizeof(note) - 1) {
                        int w = snprintf(note + nl, sizeof(note) - nl, " %.100s", s_vb_note);
                        (void)w;
                    }
                }
                /* [round UC] u7-sun-in-sky*: the sun disc at race start was over sky. */
                if (sc->sun_check && status < ST_FAIL) {
                    size_t nl = strlen(note);
                    if (s_u7_res != 1) {
                        status = ST_FAIL;
                        int w = snprintf(note, sizeof(note), "sun: %.90s (check %d)",
                                         s_u7_res == -99 ? "never sampled" : s_u7_note, s_u7_res);
                        (void)w;   /* return used: a long note is cut, never a warning */
                    } else if (nl < sizeof(note) - 1) {
                        int w = snprintf(note + nl, sizeof(note) - nl, " %.95s", s_u7_note);
                        (void)w;
                    }
                }
                /* [CHAOS CO-OP 2026-09-30] A chaos row must have ROTATED. The
                 * whole mode hangs off the rotation firing, and every other
                 * signal (seat table, HUD strip, role lookup) is inert-looking
                 * rather than wrong when it does not — so without this the row
                 * would PASS on a mode that never engaged at all.
                 *
                 * Read through the module's own read-only query rather than
                 * scraping race.log for "[CHAOS] swap": the counters are plain
                 * statics that survive the race teardown (nothing clears them
                 * until the next td5_chaos_race_begin), so this is exact, and it
                 * does not depend on the log sink being enabled or on a text
                 * format nobody promised to keep. Both teams are checked: they
                 * rotate on their OWN milestones, and under the TIME trigger
                 * both share one race clock, so both must have swapped. */
                if (sc->chaos_seats > 0) {
                    int st0 = td5_chaos_rotation_step(0);
                    int st1 = td5_chaos_rotation_step(1);
                    /* [CHAOS CO-OP 2026-10-01] The per-pane binding verdict
                     * sampled mid-race outranks everything below: a race whose
                     * panes showed no car is broken however well it rotated. */
                    if (s_chaos_pane_status == ST_FAIL) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note), "%s", s_chaos_pane_note);
                    } else if (!s_chaos_pane_sampled) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note),
                                 "chaos: pane check never sampled (race too short?)");
                    } else if (st0 <= 0 || st1 <= 0) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note),
                                 "chaos: no swap in %d ticks (steps %d/%d, "
                                 "seats %d, TIME trigger %ss)",
                                 row->sim_ticks, st0, st1, sc->chaos_seats,
                                 ST_CHAOS_PERIOD_SECS);
                    } else {
                        /* APPEND, don't overwrite: st_inv_result's note carries
                         * the per-row telemetry (air/spd/jmp/prog/span) that is
                         * recorded even on PASS. Truncates safely if full. */
                        size_t nl = strlen(note);
                        if (nl < sizeof(note) - 1)
                            snprintf(note + nl, sizeof(note) - nl,
                                     " chaos=%d seats swaps %d/%d",
                                     sc->chaos_seats, st0, st1);
                    }
                }
                /* [NEW SUITE] a MAIN packed row that took invariant damage
                 * gets single-axis isolation variants queued after the pass to
                 * pinpoint the culprit option (isolation rows never recurse). */
                {   /* [round I IA item 2] the race must be the row's race type, MP mode and human count */
                    char mn[96];
                    if (st_mode_verdict(sc, mn, sizeof mn)) {
                        char keep[120];
                        snprintf(keep, sizeof keep, "%s", note);
                        status = ST_FAIL;
                        st_note_join(note, sizeof(note), mn, keep);
                    }
                }
                /* [round I IA item 7] an RT row (.rt) on a machine without ray tracing ran at LOW and proved nothing
                 * about RT: SKIP, shown as SKIP, never PASS. With RT available, RT must have been on in the race. */
                if (sc->rt && !st_rt_avail() && status == ST_PASS) {
                    snprintf(note, sizeof(note), "SKIP: ray tracing unavailable here (the row needs it)");
                    if (row) row->skipped = 1;
                    st_finish_row(row, status, note);
                    st_reset_scenario_fields();
                    st_next_step();
                    break;
                }
                if (sc->rt && st_rt_avail() && s_rt_row_active == 0 && status < ST_FAIL) {
                    status = ST_FAIL;
                    snprintf(note, sizeof(note), "RT row: ray tracing never active (%d ticks)", s_rt_row_ticks);
                }
                if (s_tg_want_seed) {   /* [round I IA2] the auto track this row raced is the seed it pinned */
                    FILE *gf = fopen("re/assets/levels/level090/GENSTAMP.TXT", "rb");
                    char gl[256] = "";
                    unsigned got = 0;
                    const char *sp;
                    if (gf) { if (!fgets(gl, sizeof gl, gf)) gl[0] = 0; fclose(gf); }
                    sp = strstr(gl, "seed=");
                    if (sp) got = (unsigned)strtoul(sp + 5, NULL, 10);
                    TD5_LOG_I(LOG_TAG, "%s: auto track seed built %u, row seed %u", sc->name, got, s_tg_want_seed);
                    if (got != s_tg_want_seed) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note), "raced auto-track seed %u, the row pins %u (GENSTAMP.TXT)", got, s_tg_want_seed);
                    }
                }
                if (s_ia.kind != IA_NONE) {   /* [round I IA item 9] coverage flows */
                    char fn[120];
                    const int fb = st_ia_verdict(sc, fn, sizeof fn);
                    TD5_LOG_I(LOG_TAG, "ia9 %s: %s -> %s", sc->name, fn, fb ? "FAIL" : "PASS");
                    if (fb) { status = ST_FAIL; snprintf(note, sizeof(note), "%s", fn); }
                    else if (status == ST_PASS) { char keep[120]; snprintf(keep, sizeof keep, "%s", note); st_note_join(note, sizeof(note), fn, keep); }
                }
                if (st_hand_row(sc)) {   /* [round I IA item 8] the check the row used to leave to a human */
                    char hn[120];
                    const int hb = st_hand_verdict(sc, hn, sizeof hn);
                    st_probe_disarm();
                    TD5_LOG_I(LOG_TAG, "hand-row %s: %s -> %s", sc->name, hn, hb ? "FAIL" : "PASS");
                    if (hb) { status = ST_FAIL; snprintf(note, sizeof(note), "%s", hn); }
                    else if (status == ST_PASS) { char keep[120]; snprintf(keep, sizeof keep, "%s", note); st_note_join(note, sizeof(note), hn, keep); }
                }
                {   /* [round I IA item 5] the option the row applied, read back from the race */
                    char rn[120];
                    if (st_readback_verdict(sc, rn, sizeof rn)) {
                        status = ST_FAIL;
                        snprintf(note, sizeof(note), "%s", rn);
                    } else if (rn[0] && status == ST_PASS) {
                        char keep[120];
                        snprintf(keep, sizeof keep, "%s", note);
                        st_note_join(note, sizeof(note), rn, keep);
                    }
                }
                if (invstatus == ST_FAIL && s_step < s_n_races)
                    st_enqueue_isolation(sc);
                st_finish_row(row, status, note);
            }
            st_reset_scenario_fields();
            st_next_step();
        }
        break;

    default:
        s_sub = SS_ENTER;
        break;
    }

    /* RUNNING is handled outside the switch so the histogram samples the
     * frame cadence on every frame the race is live. */
    if (s_sub == SS_RACE_WAIT_START && g_td5.game_state == TD5_GAMESTATE_RACE)
        s_sub = SS_RACE_RUNNING;

    if (s_sub == SS_RACE_RUNNING) {
        int tick = g_td5.simulation_tick_counter;
        if (s_deg_frame_ms > 0) Sleep((DWORD)s_deg_frame_ms);   /* [round I IA item 4] DEV frame-time injection */
        if (s_ia.kind >= IA_P_RESUME) st_ia_pause_frame(tick);   /* [round I IA item 9] */
        if (sc->ug_check) st_ug_frame();   /* [round UG] per rendered frame, not per sim tick */
        if (sc->vb_check) st_vb_frame();   /* [round VB] */
        if (sc->y_check) st_yi_frame(sc);  /* [round Y YI] */
        if (tick != s_last_sim_tick) {          /* sim is advancing */
            st_histo_add(now);
            /* [round Y YK] the race samples run per SIM TICK from td5_selftest_sim_tick (TD5RE_SELFTEST_TICK_SAMPLE=0:
             * here, once per rendered frame on the frame's last tick, as before) */
            if (!st_tick_sample_on()) st_sim_sample(sc, tick);
            s_last_sim_tick = tick;
        }
        /* [GPU TDR guard] Warm up each race at FF=1 (see s_race_warmup_ms) so
         * the cold first frames don't slam the GPU past the 2s TDR watchdog,
         * then ramp to the scenario FF. */
        if (s_race_warmup_ms > 0 &&
            (int32_t)(now - s_race_start_ms) < s_race_warmup_ms) {
            g_td5.ini.trace_fast_forward = 1.0f;
        } else {
            g_td5.ini.trace_fast_forward = s_scenario_ff;
            /* [round I IA item 5] the speed read-back's window: from the first frame past the warmup AND half the
             * row's tick budget (the countdown and the start ran fewer ticks per second at every FF: 0.72x) */
            if (!s_rb.ms0 && tick - s_race_start_tick >= s_race_budget / 2) { s_rb.ms0 = now; s_rb.tick0 = tick; }
            s_rb.ms1 = now; s_rb.tick1 = tick;
        }
        if (sc->ve_check) st_ve_race_frame(sc, now);   /* [round VE] the finish: data + frames */
        /* [roam F2-D] judge the scripted drive while the provider's counters still exist */
        if (sc->roam > 0 && !s_roam_captured &&
            (st_roam_done() || tick - s_race_start_tick >= s_race_budget ||
             (int32_t)(now - s_step_deadline_ms) >= 0))
            st_roam_capture();
        if (g_td5.game_state != TD5_GAMESTATE_RACE) {
            /* Natural finish (or knockout): the fade already returned us. */
            s_sub = SS_RACE_WAIT_MENU;
        } else if (!sc->natural_finish &&
                   (tick - s_race_start_tick >= s_race_budget || (sc->roam > 0 && !sc->ve_check && st_roam_done()) ||
                    (sc->police > 0 && td5_police_test_done()))) {
            td5_game_selftest_end_race();
            s_step_deadline_ms = now + 30000u;
            s_sub = SS_RACE_WAIT_MENU;
        } else if ((int32_t)(now - s_step_deadline_ms) >= 0) {
            st_finish_row(row, ST_FAIL, "race never reached tick budget (timeout)");
            td5_game_selftest_end_race();
            s_step_deadline_ms = now + 30000u;
            s_sub = SS_RACE_WAIT_MENU;
        }
    }
}

/* [round UG2] TD5RE_UG_DUMP=1: also write each capture as log/ug_<race>_<what>.png
 * (the row's verdict is a ratio, the frames show WHAT changed). */
static void st_ug_dump(const unsigned char *bgra, int w, int h, const char *what)
{
    static int s_on = -1;
    unsigned char *rgba;
    char path[96];
    int i, n = w * h;
    if (s_on < 0) s_on = td5_env_int("TD5RE_UG_DUMP", 0, 0, 1);
    if (!s_on || !bgra || n <= 0) return;
    rgba = (unsigned char *)malloc((size_t)n * 4);
    if (!rgba) return;
    for (i = 0; i < n; i++) {
        rgba[i * 4 + 0] = bgra[i * 4 + 2]; rgba[i * 4 + 1] = bgra[i * 4 + 1];
        rgba[i * 4 + 2] = bgra[i * 4 + 0]; rgba[i * 4 + 3] = 255;
    }
    snprintf(path, sizeof path, "log/ug_%d_%s.png", s_ug_seq, what);
    td5_plat_write_png_rgba(path, rgba, w, h);
    free(rgba);
}

/* [round UG] Luminance copy of the latest presented frame (Backend_GetCapture, BGRA). */
static unsigned char *st_ug_grab(int *w, int *h, const char *what)
{
    unsigned char *px = NULL, *lum;
    int i, n;
    if (!Backend_GetCapture(&px, w, h) || !px || *w <= 0 || *h <= 0) return NULL;
    st_ug_dump(px, *w, *h, what);
    n = *w * *h;
    lum = (unsigned char *)malloc((size_t)n);
    if (!lum) return NULL;
    for (i = 0; i < n; i++)
        lum[i] = (unsigned char)(((int)px[i * 4 + 0] + px[i * 4 + 1] + px[i * 4 + 2]) / 3);
    return lum;
}

/* [round UG2] Median of a ratio histogram (bin i = ratio i/1000); 1.0 when it is empty. */
static double st_ug_hist_median(const int *hist, int bins, long long total)
{
    long long acc = 0;
    int i;
    if (total <= 0) return 1.0;
    for (i = 0; i < bins; i++) {
        acc += hist[i];
        if (2 * acc >= total) return (double)i / 1000.0;
    }
    return (double)(bins - 1) / 1000.0;
}

/* [round UG] ug-shadow-visible: runs once per rendered race frame. The countdown holds the cars and the chase
 * camera still, so three captures a few frames apart see the same scene: shadows ON, OFF, and the pass drawn
 * as an opaque mask. The capture is read 6 frames after each switch (readback latency is 1-2 presents). */
static void st_ug_frame(void)
{
    enum { UG_F0 = 30, UG_GAP = 6 };
    const int f = s_ug_frame++;
    if (s_ug_done) return;
    if (f == UG_F0) {
        s_ug_seq++;
        td5_plat_capture_arm(1);
        s_ug_sun_saved = td5_light2_sun_shadows();
        td5_light2_set_sun_shadows(1);
    } else if (f == UG_F0 + UG_GAP) {
        s_ug_on = st_ug_grab(&s_ug_w, &s_ug_h, "on");
        td5_light2_set_sun_shadows(0);
    } else if (f == UG_F0 + 2 * UG_GAP) {
        int w = 0, h = 0;
        s_ug_off = st_ug_grab(&w, &h, "off");
        if (w != s_ug_w || h != s_ug_h) { free(s_ug_off); s_ug_off = NULL; }
        td5_light2_set_sun_shadows(1);
        td5_plat_render_shadow_mask_view(1);
    } else if (f == UG_F0 + 3 * UG_GAP) {
        unsigned char *px = NULL;
        int w = 0, h = 0;
        long long nb = 0, nw = 0, nbl = 0;
        double on_b = 0, off_b = 0, on_w = 0, off_w = 0;
        const int got = Backend_GetCapture(&px, &w, &h);
        if (got) st_ug_dump(px, w, h, "mask");
        td5_plat_render_shadow_mask_view(0);
        td5_plat_capture_arm(-1);
        td5_light2_set_sun_shadows(s_ug_sun_saved);
        s_ug_done = 1;
        s_ug_fail = 1;
        if (!got || !px || !s_ug_on || !s_ug_off || w != s_ug_w || h != s_ug_h) {
            snprintf(s_ug_note, sizeof s_ug_note, "capture missing (on=%d off=%d mask=%d %dx%d vs %dx%d)",
                     s_ug_on != NULL, s_ug_off != NULL, got, w, h, s_ug_w, s_ug_h);
        } else {
            /* [round UG2] The verdict is the MEDIAN per-pixel on/off ratio, not the ratio of sums. The tyre
             * smoke behind the car is bright, moves between the three captures and sits on the car's own
             * shadow: a few hundred smoke pixels landing in the ON frame (or the OFF one) swung the summed
             * ratio from 0.77 to 0.92 with the shadow itself unchanged (median 0.762 vs 0.763). Where the
             * smoke lands follows the session RNG (the AI's countdown revs), so the row failed whenever any
             * race ran before it. The sums stay in the note for comparison with older reports. */
            enum { UG_HB = 2001 };   /* ratio bins 0.000 .. 2.000 */
            static int hb[UG_HB], hw[UG_HB];
            long long kb = 0, kw = 0;
            int i, n = w * h;
            memset(hb, 0, sizeof hb); memset(hw, 0, sizeof hw);
            for (i = 0; i < n; i++) {
                const int b = px[i * 4 + 0], g = px[i * 4 + 1], r = px[i * 4 + 2];
                const int black = (r < 24 && g < 24 && b < 24), white = (r > 232 && g > 232 && b > 232);
                if (black)      { nb++; on_b += s_ug_on[i]; off_b += s_ug_off[i]; }
                else if (white) { nw++; on_w += s_ug_on[i]; off_w += s_ug_off[i]; }
                else if (b > 200 && r < 40 && g < 40) nbl++;
                if ((black || white) && s_ug_off[i] >= 16) {   /* near-black OFF pixels carry no ratio */
                    int q = (int)(1000L * s_ug_on[i] / s_ug_off[i]);
                    if (q > UG_HB - 1) q = UG_HB - 1;
                    if (black) { hb[q]++; kb++; } else { hw[q]++; kw++; }
                }
            }
            {
                const double frac = (nb + nw) ? (double)nb / (double)(nb + nw) : 0.0;
                const double sb = off_b > 0 ? on_b / off_b : 1.0;   /* shadowed pixels: sum on / sum off */
                const double sw = off_w > 0 ? on_w / off_w : 1.0;   /* lit pixels */
                const double rb = st_ug_hist_median(hb, UG_HB, kb);   /* shadowed pixels: median on/off */
                const double rw = st_ug_hist_median(hw, UG_HB, kw);   /* lit pixels */
                const double mask_share = (double)(nb + nw + nbl) / (double)n;
                s_ug_fail = !(mask_share >= 0.30 && frac >= 0.005 && frac <= 0.80 && rw >= 0.97 && rw - rb >= 0.10);
                snprintf(s_ug_note, sizeof s_ug_note,
                         "shadowed %.1f%%, median on/off shadowed %.3f lit %.3f (sum %.3f/%.3f), mask %.0f%% %dx%d",
                         frac * 100.0, rb, rw, sb, sw, mask_share * 100.0, w, h);
            }
        }
        free(s_ug_on); s_ug_on = NULL;
        free(s_ug_off); s_ug_off = NULL;
        TD5_LOG_I(LOG_TAG, "ug-shadow-visible: %s -> %s", s_ug_note, s_ug_fail ? "FAIL" : "PASS");
    }
}

/* [round VB] v4-tunnel-no-shadow: runs once per rendered race frame during the countdown. Draws the sun-shadow
 * pass as its opaque MASK (td5_plat_render_shadow_mask_view: pure black = shadowed, pure white = lit, as the
 * ug-shadow-visible row) and captures one frame 6 presents later (readback latency). A single capture: comparing
 * an ON and an OFF frame failed on the countdown camera sway (every edge differed). Counts the scene pixels the
 * pass marked shadowed; the HUD corners and an 8% border are left out. With the roof probe the pass is skipped
 * under the tunnel roof, so no mask pixels appear at all; with TD5RE_SHADOW_ENCLOSURE=0 the wedges show black. */
static void st_vb_frame(void)
{
    enum { VB_F0 = 30, VB_GAP = 6 };
    const int f = s_vb_frame++;
    if (s_vb_done) return;
    if (f == VB_F0) {
        s_ug_seq++;   /* shares the ug dump numbering (TD5RE_UG_DUMP=1 -> log/ug_<n>_vb_mask.png) */
        td5_plat_capture_arm(1);
        s_vb_sun_saved = td5_light2_sun_shadows();
        td5_light2_set_sun_shadows(1);
        td5_plat_render_shadow_mask_view(1);
    } else if (f == VB_F0 + VB_GAP) {
        unsigned char *px = NULL;
        int w = 0, h = 0;
        float frac = -1.0f, fade = -1.0f, str = -1.0f;
        const int got = Backend_GetCapture(&px, &w, &h);
        const int q = td5_render_shadow_enclosure_query(0, &frac, &fade, &str);
        if (got) st_ug_dump(px, w, h, "vb_mask");
        td5_plat_render_shadow_mask_view(0);
        td5_plat_capture_arm(-1);
        td5_light2_set_sun_shadows(s_vb_sun_saved);
        s_vb_done = 1;
        s_vb_fail = 1;
        if (!got || !px || w <= 0 || h <= 0) {
            snprintf(s_vb_note, sizeof s_vb_note, "capture missing");
        } else {
            long long n = 0, black = 0, white = 0;
            int x, y;
            for (y = h * 8 / 100; y < h * 92 / 100; y++)
                for (x = w * 8 / 100; x < w * 92 / 100; x++) {
                    const unsigned char *c = px + ((size_t)y * w + x) * 4;
                    if (x < w * 40 / 100 && y < h * 36 / 100) continue;   /* debug text */
                    if (x < w * 17 / 100 && y > h * 70 / 100) continue;   /* minimap */
                    if (x > w * 80 / 100 && y > h * 68 / 100) continue;   /* gauge */
                    n++;
                    if (c[0] == 0 && c[1] == 0 && c[2] == 0) black++;
                    else if (c[0] == 255 && c[1] == 255 && c[2] == 255) white++;
                }
            {
                const double sh = n ? (double)black / (double)n : 1.0;
                const double ms = n ? (double)(black + white) / (double)n : 1.0;
                /* RT on: the mask view is the RT-off pass's, so the RT verdict is the strength the RT sun-shadow
                 * pass ran with (the probe skips it under the roof). */
                const int rt = td5_rt_active();
                s_vb_fail = rt ? !(q && frac >= 0.5f && fade >= 0.9f && str <= 0.01f)
                               : !(q && frac >= 0.5f && fade >= 0.9f && sh <= 0.002);
                snprintf(s_vb_note, sizeof s_vb_note,
                         "%sshadowed %.3f%% (mask drawn on %.1f%%) of %lld scene px, roof probe covered %.2f fade %.2f "
                         "strength %.3f %dx%d", rt ? "RT " : "", sh * 100.0, ms * 100.0, n, (double)frac, (double)fade,
                         (double)str, w, h);
            }
        }
        TD5_LOG_I(LOG_TAG, "v4-tunnel-no-shadow: %s -> %s", s_vb_note, s_vb_fail ? "FAIL" : "PASS");
    }
}

void td5_selftest_tick(void)
{
    uint32_t now;
    st_handtest_frame();   /* [round H HD] DEV hand-test knobs */
    if (!s_active || s_phase == PH_DONE) return;
    now = td5_plat_time_ms();

    /* Global suite watchdog — the process must always terminate. */
    if ((int32_t)(now - s_suite_deadline_ms) >= 0 && s_phase != PH_REPORT) {
        TD5_LOG_E(LOG_TAG, "GLOBAL TIMEOUT — aborting suite");
        s_exit_code = 1;
        {
            StepRow *r = st_new_row("suite-global-timeout", 'D');
            if (r) { r->status = ST_FAIL;
                     snprintf(r->note, sizeof(r->note), "suite deadline exceeded"); }
        }
        st_suite_finish();
        return;
    }

    switch (s_phase) {
    case PH_WAIT_FIRST_MENU:
        /* StartScreen=MAIN_MENU boot: wait until the frontend is live, then
         * optionally dwell (TD5RE_SELFTEST_START_DELAY_MS) so a recorder can be
         * armed before the phases start. */
        if (g_td5.game_state == TD5_GAMESTATE_MENU &&
            td5_frontend_get_screen() == TD5_SCREEN_MAIN_MENU) {
            if (!s_first_menu_seen) {
                s_first_menu_seen = 1;
                s_first_menu_ms   = now;
                if (s_start_delay_ms > 0)
                    TD5_LOG_I(LOG_TAG, "start delay: dwelling %d ms on main menu",
                              s_start_delay_ms);
            }
            if ((int32_t)(now - s_first_menu_ms) >= s_start_delay_ms) {
                TD5_LOG_I(LOG_TAG, "frontend live after %u ms — starting phases",
                          now - s_suite_start_ms);
                if (s_no_rows_why[0] || (s_n_screens <= 0 && s_n_races <= 0)) {
                    /* [round X item 3] nothing to run: fail cleanly, never index an empty list */
                    StepRow *r = st_new_row("suite-no-rows", 'D');
                    TD5_LOG_E(LOG_TAG, "no rows to run: %s",
                              s_no_rows_why[0] ? s_no_rows_why : "0 screens and 0 races");
                    if (r) { r->status = ST_FAIL;
                             snprintf(r->note, sizeof(r->note), "%.*s", (int)sizeof(r->note) - 1,
                                      s_no_rows_why[0] ? s_no_rows_why : "0 screens and 0 races"); }
                    s_exit_code = 1;
                    s_phase = PH_REPORT;
                    break;
                }
                if (s_table_err[0]) {   /* [round I IA item 2] the rows still run; the suite FAILS */
                    StepRow *r = st_new_row("suite-row-table", 'D');
                    r->status = ST_FAIL;
                    snprintf(r->note, sizeof(r->note), "%.119s", s_table_err);
                    s_exit_code = 1;
                }
                s_phase = (s_n_screens > 0) ? PH_SCREENS : PH_RACES;
                s_step = 0;
                s_sub = SS_ENTER;
            }
        }
        break;

    case PH_SCREENS:
        st_tick_screens(now);
        break;

    case PH_RACES:
        st_tick_races(now);
        break;

    case PH_REPORT:
        st_suite_finish();
        break;

    default:
        break;
    }
}

#endif /* !TD5RE_RELEASE */
