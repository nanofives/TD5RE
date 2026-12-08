/**
 * td5_rt_bench.c -- LIGHTING tier from a measured ray-tracing benchmark (PORT-ONLY, round F FC item 4).
 * Contract, triggers and what it stores: td5_rt_bench.h.
 *
 * State machine (main thread):
 *   IDLE -> ARMED (requested) -> LAUNCHED (race fields set, AutoRace armed; the MENU frame consumes it)
 *        -> RACE (td5_rt_bench_race_frame counts rendered frames: warm, MEDIUM window, switch, HIGH window)
 *        -> EXITING (forced race exit requested) -> back in MENU: restore, apply, store -> IDLE.
 * A run whose race does not start within RB_LAUNCH_TIMEOUT_MS, or whose race ends on its own, or that
 * loses RT, is abandoned (BenchDone=2, the tier is left as it was).
 *
 * No GPU work of its own: it renders an ordinary race and reads the existing per-pass timestamps.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "td5re.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_types.h"
#include "td5_frontend.h"
#include "td5_race_state.h"
#include "td5_rt.h"
#include "td5_rt_bench.h"
#include "td5_selftest.h"   /* td5_selftest_active: no first-boot run during a selftest */

#define LOG_TAG "rtbench"

#define RB_TRACK               0       /* Moscow: the heaviest ray-traced track measured (round UA)   */
#define RB_WARM_FRAMES         60      /* after the countdown: the car gets going                     */
#define RB_SWITCH_FRAMES       40      /* after MEDIUM -> HIGH: GI masks, two frames of late stamps   */
#define RB_WINDOW_FRAMES       240
#define RB_WINDOW_MAX_MS       6000    /* a slow GPU: end the window on time (needs RB_MIN_SAMPLES)    */
#define RB_MIN_SAMPLES         30
#define RB_LAUNCH_TIMEOUT_MS   60000

enum { RB_IDLE = 0, RB_ARMED, RB_LAUNCHED, RB_RACE, RB_EXITING };
enum { RB_PH_WARM = 0, RB_PH_MED, RB_PH_SWITCH, RB_PH_HIGH, RB_PH_DONE };

typedef struct {
    int default_track, default_game_type, laps, default_opponents, default_players, traffic, cops;
    int default_reverse, spectate_screens, player_is_ai, auto_throttle, tutorial_overlay, checkpoint_timers;
    int lq, rays, sres, rq, rrng, gi, probe, lightq;     /* the LIGHTING fields (td5_perf_apply_lighting_tier) */
} RBSaved;

static struct {
    int      state, phase, return_screen, frames, boot_checked;
    int      scripted_seen, scripted;   /* AutoRace / StartScreen latched at the first MENU frame (they are consumed) */
    uint32_t t_state, t_phase;
    float    med_p50, med_p95, high_p50, high_p95, med_tot, high_tot;
    int      med_n, high_n;
    int      verdict;               /* tier picked, -1 none */
    int      tier_before;
    char     why[96];
    RBSaved  saved;
} s_rb = { .verdict = -1 };

/* [round G GC item 6] Mariano 2026-12-06: the tier aims for the refresh rate of the monitor the window is on,
 * not for 60 fps. The RT share of a frame stays what round F FC measured it against: 8.5 ms of a 60 Hz frame
 * (51%), so the budget is 8.5 * 60 / target_hz ms (60 Hz -> 8.5, 144 Hz -> 3.54). Target: TD5RE_RT_BENCH_TARGET_FPS
 * (0 = the monitor's refresh, the default; N = aim for N fps; 60 = the round F FC budget), the refresh read by
 * td5_plat_display_refresh_hz (60 when it is unknown). TD5RE_RT_BENCH_BUDGET_MS, when set, still wins over both. */
int td5_rt_bench_target_hz(void)
{
    int fps = td5_env_int("TD5RE_RT_BENCH_TARGET_FPS", 0, 0, 1000);
    if (fps > 0) return fps;
    fps = td5_plat_display_refresh_hz();
    return fps > 0 ? fps : 60;
}

float td5_rt_bench_budget_for_hz(int hz)
{
    if (hz <= 0) hz = 60;
    return 8.5f * 60.0f / (float)hz;
}

static float rb_budget(void)
{
    const char *e = getenv("TD5RE_RT_BENCH_BUDGET_MS");
    float v;
    int hz;
    if (e && *e) return td5_env_float("TD5RE_RT_BENCH_BUDGET_MS", 8.5f, 0.5f, 100.0f);
    hz = td5_rt_bench_target_hz();   /* read per run: the window may have moved to another monitor */
    v = td5_rt_bench_budget_for_hz(hz);
    if (v < 0.5f) v = 0.5f;
    return v;
}

int td5_rt_bench_pick(float medium_p95, float high_p95, float budget_ms)
{
    if (medium_p95 < 0.0f && high_p95 < 0.0f) return -1;
    if (high_p95 >= 0.0f && high_p95 <= budget_ms) return TD5_QTIER_HIGH;
    if (medium_p95 >= 0.0f && medium_p95 <= budget_ms) return TD5_QTIER_MEDIUM;
    if (medium_p95 < 0.0f) return -1;          /* only HIGH measured and over: no verdict on MEDIUM */
    return TD5_QTIER_LOW;
}

int td5_rt_bench_boot_wanted(int knob_on, int fresh_install, int dxr, int bench_done, int tier_now,
                             int tier_auto, int cli_gfx_override, int selftest, int scripted_boot)
{
    return knob_on && fresh_install && dxr && !bench_done && tier_now == tier_auto && !cli_gfx_override && !selftest &&
           !scripted_boot;
}

int td5_rt_bench_active(void) { return s_rb.state != RB_IDLE; }

/* Decided by Mariano 2026-12-08: the lighting benchmark does NOT run by itself on first boot, it stays on demand.
 * Default 0 stays; TD5RE_RT_BENCH_BOOT=1 is kept for testing the boot path. */
int td5_rt_bench_boot_knob(void) { return td5_env_int("TD5RE_RT_BENCH_BOOT", 0, 0, 1); }

int td5_rt_bench_last(int *tier, float *medium_p95, float *high_p95)
{
    char buf[32];
    if (td5_ini_get_int("Lighting", "BenchDone", 0) != 1) return 0;
    if (tier) *tier = td5_ini_get_int("Lighting", "BenchTier", -1);
    if (medium_p95) { td5_ini_get_str("Lighting", "BenchMediumMs", "-1", buf, sizeof buf); *medium_p95 = (float)atof(buf); }
    if (high_p95)   { td5_ini_get_str("Lighting", "BenchHighMs", "-1", buf, sizeof buf); *high_p95 = (float)atof(buf); }
    return 1;
}

void td5_rt_bench_request(int return_screen)
{
    if (s_rb.state != RB_IDLE) return;
    TD5_LOG_I(LOG_TAG, "lighting benchmark: target %d fps (TD5RE_RT_BENCH_TARGET_FPS=%d, monitor refresh %d Hz) -> RT budget "
              "%.2f ms", td5_rt_bench_target_hz(), td5_env_int("TD5RE_RT_BENCH_TARGET_FPS", 0, 0, 1000),
              td5_plat_display_refresh_hz(), (double)rb_budget());
    if (!td5_rt_available()) {
        TD5_LOG_I(LOG_TAG, "lighting benchmark: no ray-tracing GPU, nothing to measure");
        return;
    }
    s_rb.state = RB_ARMED;
    s_rb.return_screen = return_screen;
    s_rb.t_state = td5_plat_time_ms();
    TD5_LOG_I(LOG_TAG, "lighting benchmark: requested (return to screen %d)", return_screen);
}

static void rb_save_and_set(void)
{
    RBSaved *v = &s_rb.saved;
    v->default_track = g_td5.ini.default_track;       v->default_game_type = g_td5.ini.default_game_type;
    v->laps = g_td5.ini.laps;                         v->default_opponents = g_td5.ini.default_opponents;
    v->default_players = g_td5.ini.default_players;   v->traffic = g_td5.ini.traffic;
    v->cops = g_td5.ini.cops;                         v->default_reverse = g_td5.ini.default_reverse;
    v->spectate_screens = g_td5.ini.spectate_screens; v->player_is_ai = g_td5.ini.player_is_ai;
    v->auto_throttle = g_td5.ini.auto_throttle;       v->tutorial_overlay = g_td5.ini.tutorial_overlay;
    v->checkpoint_timers = g_td5.ini.checkpoint_timers;
    v->lq = g_td5.ini.lighting_quality;   v->rays = g_td5.ini.rt_shadow_rays; v->sres = g_td5.ini.rt_shadow_res;
    v->rq = g_td5.ini.rt_reflection_q;    v->rrng = g_td5.ini.rt_reflection_rng;
    v->gi = g_td5.ini.rt_gi_quality;      v->probe = g_td5.ini.rt_sun_probe;   v->lightq = g_td5.ini.rt_light_quality;
    s_rb.tier_before = td5_perf_lighting_tier();
    td5_frontend_bench_snapshot(1);

    g_td5.ini.default_track = RB_TRACK;  g_td5.ini.default_game_type = 0;  g_td5.ini.laps = 0;
    g_td5.ini.default_opponents = 1;     g_td5.ini.default_players = -1;   g_td5.ini.traffic = 0;
    g_td5.ini.cops = 0;                  g_td5.ini.default_reverse = 0;    g_td5.ini.spectate_screens = 0;
    g_td5.ini.player_is_ai = 1;          g_td5.ini.auto_throttle = 0;      g_td5.ini.tutorial_overlay = 0;
    g_td5.ini.checkpoint_timers = 0;
    td5_perf_apply_lighting_tier(TD5_QTIER_MEDIUM, 1);   /* the race loads with RT on: warmup on the loading screen */
}

static void rb_restore(void)
{
    const RBSaved *v = &s_rb.saved;
    g_td5.ini.default_track = v->default_track;       g_td5.ini.default_game_type = v->default_game_type;
    g_td5.ini.laps = v->laps;                         g_td5.ini.default_opponents = v->default_opponents;
    g_td5.ini.default_players = v->default_players;   g_td5.ini.traffic = v->traffic;
    g_td5.ini.cops = v->cops;                         g_td5.ini.default_reverse = v->default_reverse;
    g_td5.ini.spectate_screens = v->spectate_screens; g_td5.ini.player_is_ai = v->player_is_ai;
    g_td5.ini.auto_throttle = v->auto_throttle;       g_td5.ini.tutorial_overlay = v->tutorial_overlay;
    g_td5.ini.checkpoint_timers = v->checkpoint_timers;
    td5_frontend_bench_snapshot(0);
}

static void rb_restore_lighting(void)
{
    const RBSaved *v = &s_rb.saved;
    g_td5.ini.lighting_quality = v->lq;   g_td5.ini.rt_shadow_rays = v->rays; g_td5.ini.rt_shadow_res = v->sres;
    g_td5.ini.rt_reflection_q = v->rq;    g_td5.ini.rt_reflection_rng = v->rrng;
    g_td5.ini.rt_gi_quality = v->gi;      g_td5.ini.rt_sun_probe = v->probe;  g_td5.ini.rt_light_quality = v->lightq;
    td5_rt_set_quality(v->lq);
    td5_rt_apply_lighting_options();
}

static void rb_abandon(const char *why)
{
    snprintf(s_rb.why, sizeof s_rb.why, "%s", why);
    TD5_LOG_W(LOG_TAG, "lighting benchmark: could not finish (%s); LIGHTING stays %s", why,
              td5_perf_tier_name(s_rb.tier_before));
    td5_plat_rt_bench_window(0);
    s_rb.verdict = -1;
    if (g_td5.game_state == TD5_GAMESTATE_RACE) {
        td5_game_request_race_exit();
        s_rb.state = RB_EXITING;
    } else {
        rb_restore();
        rb_restore_lighting();
        td5_ini_write_str("Lighting", "BenchDone", "2");
        s_rb.state = RB_IDLE;
    }
}

static void rb_finish(void)
{
    char buf[64];
    rb_restore();
    if (s_rb.verdict >= 0) {
        int w = 0, h = 0;
        td5_perf_apply_lighting_tier(s_rb.verdict, 1);
        td5_ini_persist_options();
        td5_ini_write_str("Lighting", "BenchDone", "1");
        snprintf(buf, sizeof buf, "%d", s_rb.verdict);              td5_ini_write_str("Lighting", "BenchTier", buf);
        snprintf(buf, sizeof buf, "%.2f", (double)s_rb.med_p95);   td5_ini_write_str("Lighting", "BenchMediumMs", buf);
        snprintf(buf, sizeof buf, "%.2f", (double)s_rb.high_p95);  td5_ini_write_str("Lighting", "BenchHighMs", buf);
        td5_plat_get_window_size(&w, &h);
        snprintf(buf, sizeof buf, "%dx%d", w, h);                   td5_ini_write_str("Lighting", "BenchRes", buf);
        td5_ini_write_str("Lighting", "BenchGpu", td5_perf_adapter_name());
        TD5_LOG_I(LOG_TAG, "lighting benchmark: MEDIUM RT p50/p95 %.2f/%.2f ms (%d frames), HIGH %.2f/%.2f ms "
                  "(%d frames), whole-frame GPU p95 %.2f / %.2f ms, budget %.2f ms (target %d fps) at %dx%d -> LIGHTING %s (was %s)",
                  (double)s_rb.med_p50, (double)s_rb.med_p95, s_rb.med_n, (double)s_rb.high_p50,
                  (double)s_rb.high_p95, s_rb.high_n, (double)s_rb.med_tot, (double)s_rb.high_tot,
                  (double)rb_budget(), td5_rt_bench_target_hz(), w, h, td5_perf_tier_name(s_rb.verdict), td5_perf_tier_name(s_rb.tier_before));
    } else {
        rb_restore_lighting();
        td5_ini_write_str("Lighting", "BenchDone", "2");
    }
    td5_frontend_set_screen((TD5_ScreenIndex)(s_rb.return_screen >= 0 ? s_rb.return_screen : TD5_SCREEN_MAIN_MENU));
    s_rb.state = RB_IDLE;
}

void td5_rt_bench_menu_tick(void)
{
    if (!s_rb.scripted_seen) {
        s_rb.scripted_seen = 1;
        s_rb.scripted = (g_td5.ini.auto_race || g_td5.ini.start_screen >= 0);
    }
    if (!s_rb.boot_checked && g_td5.frontend_screen_index == TD5_SCREEN_MAIN_MENU && !g_td5.frontend_init_pending) {
        int knob = td5_rt_bench_boot_knob();
        int done = td5_ini_get_int("Lighting", "BenchDone", 0);
        int now = td5_perf_lighting_tier(), aut = td5_perf_detect_lighting_tier();
        int scripted = s_rb.scripted;
        s_rb.boot_checked = 1;
#ifndef TD5RE_RELEASE
        if (td5_env_int("TD5RE_RT_BENCH_FORCE", 0, 0, 2) && td5_rt_available() && !td5_selftest_active()) {
            /* [round H HD] =2 lands on OPTIONS > PERFORMANCE afterwards, where the result line shows (hand test 14) */
            const int f = td5_env_int("TD5RE_RT_BENCH_FORCE", 0, 0, 2);
            TD5_LOG_I(LOG_TAG, "lighting benchmark: forced at boot (TD5RE_RT_BENCH_FORCE=%d, dev)", f);
            td5_rt_bench_request(f == 2 ? TD5_SCREEN_PERFORMANCE_OPTIONS : TD5_SCREEN_MAIN_MENU);
        } else
#endif
        if (td5_rt_bench_boot_wanted(knob, td5_perf_fresh_install(), td5_rt_available(), done, now, aut,
                                     td5_cli_gfx_overridden(),
                                     td5_selftest_active(), scripted)) {
            TD5_LOG_I(LOG_TAG, "lighting benchmark: first boot on this install, measuring once "
                      "(TD5RE_RT_BENCH_BOOT=1; the default 0 keeps the name-based tier)");
            td5_rt_bench_request(TD5_SCREEN_MAIN_MENU);
        } else {
            TD5_LOG_I(LOG_TAG, "lighting benchmark: not run at boot (knob %d new-install %d dxr %d done %d tier %s auto %s "
                      "cli %d selftest %d scripted %d)", knob, td5_perf_fresh_install(), td5_rt_available(), done,
                      td5_perf_tier_name(now),
                      td5_perf_tier_name(aut), td5_cli_gfx_overridden(), td5_selftest_active(), scripted);
        }
    }
    switch (s_rb.state) {
    case RB_ARMED:
        if (g_td5.race_requested) break;
        rb_save_and_set();
        g_td5.ini.auto_race = 1;      /* the MENU state consumes it right after this call */
        s_rb.state = RB_LAUNCHED;
        s_rb.t_state = td5_plat_time_ms();
        s_rb.phase = RB_PH_WARM; s_rb.frames = 0;
        s_rb.med_p95 = s_rb.high_p95 = -1.0f; s_rb.med_n = s_rb.high_n = 0;
        s_rb.verdict = -1; s_rb.why[0] = 0;
        TD5_LOG_I(LOG_TAG, "lighting benchmark: race launched (track %d, LIGHTING MEDIUM then HIGH)", RB_TRACK);
        break;
    case RB_LAUNCHED:
        if (td5_plat_time_ms() - s_rb.t_state > RB_LAUNCH_TIMEOUT_MS) rb_abandon("the race did not start");
        break;
    case RB_RACE:
        rb_abandon("the race ended before the measurement");
        break;
    case RB_EXITING:
        if (!g_td5.frontend_init_pending) rb_finish();
        break;
    default:
        break;
    }
}

static void rb_close_window(float *p50, float *p95, float *tot, int *n)
{
    float a = -1.0f, b = -1.0f, c = -1.0f;
    int k = td5_plat_rt_bench_stats(&a, &b, &c);
    if (k >= RB_MIN_SAMPLES) { *p50 = a; *p95 = b; *tot = c; *n = k; }
    else { *p95 = -1.0f; *n = k; }
}

void td5_rt_bench_race_frame(void)
{
    uint32_t now;
    if (s_rb.state == RB_LAUNCHED) {
        s_rb.state = RB_RACE;
        s_rb.t_phase = td5_plat_time_ms();
        s_rb.frames = 0;
    }
    if (s_rb.state != RB_RACE) return;
    if (!td5_rt_active()) { rb_abandon("ray tracing went inactive"); return; }
    now = td5_plat_time_ms();
    s_rb.frames++;
    switch (s_rb.phase) {
    case RB_PH_WARM:
        /* measure the race, not the start grid: the countdown camera sits still over parked cars */
        if (td5_game_is_countdown_active()) { s_rb.frames = 0; break; }
        if (s_rb.frames >= RB_WARM_FRAMES) {
            td5_plat_rt_bench_window(1);
            s_rb.phase = RB_PH_MED; s_rb.frames = 0; s_rb.t_phase = now;
        }
        break;
    case RB_PH_MED:
        if (s_rb.frames >= RB_WINDOW_FRAMES || now - s_rb.t_phase > RB_WINDOW_MAX_MS) {
            rb_close_window(&s_rb.med_p50, &s_rb.med_p95, &s_rb.med_tot, &s_rb.med_n);
            td5_plat_rt_bench_window(0);
            td5_perf_apply_lighting_tier(TD5_QTIER_HIGH, 1);
            s_rb.phase = RB_PH_SWITCH; s_rb.frames = 0; s_rb.t_phase = now;
        }
        break;
    case RB_PH_SWITCH:
        if (s_rb.frames >= RB_SWITCH_FRAMES) {
            td5_plat_rt_bench_window(1);
            s_rb.phase = RB_PH_HIGH; s_rb.frames = 0; s_rb.t_phase = now;
        }
        break;
    case RB_PH_HIGH:
        if (s_rb.frames >= RB_WINDOW_FRAMES || now - s_rb.t_phase > RB_WINDOW_MAX_MS) {
            rb_close_window(&s_rb.high_p50, &s_rb.high_p95, &s_rb.high_tot, &s_rb.high_n);
            td5_plat_rt_bench_window(0);
            s_rb.verdict = td5_rt_bench_pick(s_rb.med_p95, s_rb.high_p95, rb_budget());
            s_rb.phase = RB_PH_DONE;
            td5_game_request_race_exit();
            s_rb.state = RB_EXITING;
        }
        break;
    default:
        break;
    }
}
