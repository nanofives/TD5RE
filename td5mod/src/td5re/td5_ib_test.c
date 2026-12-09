/**
 * td5_ib_test.c -- round I IB self-test rows: stop-span brake, split-screen voices, frontend render scale (PORT-ONLY, DEV-ONLY).
 *
 * Contract: td5_ib_test.h. One file-scope struct, reset at every arm. Compiled out of RELEASE.
 *
 *   1 i1-stop-span. slot 0 a human car on AutoThrottle (full gas, straight steering). At the race's first tick the
 *     row sets [Trace] AutoThrottleStopSpan to the car's span + IB_STOP_AHEAD. PASS = the car reached that span, came
 *     to rest (|forward speed| <= IB_REST_SPEED) within IB_REST_TICKS of reaching it, and was still at rest (no
 *     creep, no reverse) over the race's last IB_HOLD_TICKS. The old harness stored 0x100 in the uint8_t brake flag
 *     (= 0, no brake) with throttle 0 (= no brake force either): the car coasted (117 ticks to rest vs 71 braked).
 *
 *   3 i3-split-voices. 2 panes (1 human + 1 AI-driven player) + 4 AI = 6 cars. Every base sound slot has a duplicate
 *     slot (+44) that the SECOND viewport plays. PASS = over the race no base / duplicate slot pair held the SAME live
 *     voice in any mix frame (the S11 one-voice-per-loop-buffer rule merged them while both slots shared one buffer
 *     id), loop voices did play, and the race really had 2 viewports. The note: mix frames, shared pair-frames per
 *     second, new loop voices and loop re-starts per second. TD5RE_SOUND_DUP_CLONE=0 is the control (it must FAIL).
 *
 *   4 i4-fe-renderscale. Judged at row entry, in the MENU state, on the frontend frames drawn before it: the canvas the
 *     frontend laid its last frame out at must be the render target (g_render_width x g_render_height, the window x
 *     RENDER SCALE), which must itself be the window scaled by RENDER SCALE. It only tells the two apart at
 *     RENDER SCALE < 100 (the suite runs at 100: equal sizes, PASS); run it with --RenderScale=50 to see it bite: before
 *     the fix the frontend laid out at the WINDOW size (1280 wide into a 640-wide target: a 2x-zoomed crop).
 */
#ifndef TD5RE_RELEASE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "td5_platform.h"
#include "td5re.h"
#include "td5_types.h"
#include "td5_race_state.h"
#include "td5_ib_test.h"
#include "td5_sound.h"
#include "td5_frontend.h"
#include "td5_render.h"         /* g_render_width / g_render_height */
#include "../../../re/include/td5_actor_struct.h"

#define LOG_TAG "selftest"

#define IB_STOP_AHEAD  20    /* spans past the start span where the harness must brake */
#define IB_REST_SPEED  2     /* |FP_TRUNC(longitudinal_speed)| at or under this = at rest (a held-throttle car reads 84 at 0.8 s) */
#define IB_REST_TICKS  90    /* 3 s at 30 Hz from reaching the stop span to rest: braked 71, the old coast 117 */
#define IB_HOLD_TICKS  60    /* the race's last 2 s must all be at rest */

static struct {
    int  mode;
    /* stop span */
    int  saved_stop_span, stop_span, span0, armed_span;
    long t_reach, t_rest, last_tick, hold_ticks, hold_bad;
    int  v_reach, v_max_after_rest, v_last, span_last;
    /* split voices: process totals at arm */
    long sv_frames0, sv_shared0, sv_starts0, sv_restarts0;
    int  sv_viewports;
    /* frontend render scale (judged at arm) */
    int  fe_canvas_w, fe_canvas_h, fe_render_w, fe_render_h, fe_win_w, fe_win_h;
} s_ib;

void td5_ib_test_arm(int mode)
{
    memset(&s_ib, 0, sizeof s_ib);
    s_ib.mode = mode;
    s_ib.t_reach = s_ib.t_rest = -1;
    s_ib.saved_stop_span = g_td5.ini.auto_throttle_stop_span;
    if (mode == TD5_IB_TEST_STOP_SPAN)
        g_td5.ini.auto_throttle = 1;   /* the harness path under test; the row is a human car */
    if (mode == TD5_IB_TEST_FE_SCALE) {
        td5_frontend_last_canvas_size(&s_ib.fe_canvas_w, &s_ib.fe_canvas_h);
        s_ib.fe_render_w = g_render_width;
        s_ib.fe_render_h = g_render_height;
        td5_plat_get_window_size(&s_ib.fe_win_w, &s_ib.fe_win_h);
    }
    if (mode == TD5_IB_TEST_SPLIT_VOICE) {
        td5_sound_dup_stats(&s_ib.sv_frames0, &s_ib.sv_shared0);
        td5_plat_audio_loop_stats(&s_ib.sv_starts0, &s_ib.sv_restarts0);
    }
    TD5_LOG_I(LOG_TAG, "ib test armed: mode=%d", mode);
}

void td5_ib_test_disarm(void)
{
    if (s_ib.mode == TD5_IB_TEST_STOP_SPAN)
        g_td5.ini.auto_throttle_stop_span = s_ib.saved_stop_span;
    s_ib.mode = TD5_IB_TEST_NONE;
}

static void ib_stop_tick(long rel)
{
    const TD5_Actor *a = td5_game_get_actor(0);
    int span, v;
    if (!a) return;
    span = (int)a->track_span_raw;
    v = (int)(a->longitudinal_speed >> 8);
    if (v < 0) v = -v;
    if (!s_ib.armed_span) {
        s_ib.span0 = span;
        s_ib.stop_span = span + IB_STOP_AHEAD;
        g_td5.ini.auto_throttle_stop_span = s_ib.stop_span;
        s_ib.armed_span = 1;
        TD5_LOG_I(LOG_TAG, "ib stop-span: start span %d, AutoThrottleStopSpan=%d", span, s_ib.stop_span);
    }
    if (s_ib.t_reach < 0 && span >= s_ib.stop_span) {
        s_ib.t_reach = rel;
        s_ib.v_reach = v;
    }
    if (s_ib.t_reach >= 0 && s_ib.t_rest < 0 && v <= IB_REST_SPEED)
        s_ib.t_rest = rel;
    if (s_ib.t_rest >= 0 && v > s_ib.v_max_after_rest)
        s_ib.v_max_after_rest = v;
    s_ib.last_tick = rel;
    s_ib.v_last = v;
    s_ib.span_last = span;
}

void td5_ib_test_tick(long rel_tick)
{
    if (s_ib.mode == TD5_IB_TEST_STOP_SPAN) ib_stop_tick(rel_tick);
    if (s_ib.mode == TD5_IB_TEST_SPLIT_VOICE) {
        s_ib.last_tick = rel_tick;
        if (g_td5.viewport_count > s_ib.sv_viewports) s_ib.sv_viewports = g_td5.viewport_count;
    }
}

static int ib_voice_verdict(char *note, size_t n)
{
    long fr, sh, st, rs;
    double secs = (double)(s_ib.last_tick > 0 ? s_ib.last_tick : 1) / 30.0;
    td5_sound_dup_stats(&fr, &sh);
    td5_plat_audio_loop_stats(&st, &rs);
    fr -= s_ib.sv_frames0; sh -= s_ib.sv_shared0; st -= s_ib.sv_starts0; rs -= s_ib.sv_restarts0;
    snprintf(note, n, "i3: %d vp, %ld mix fr/%.1fs, shared-voice pair-fr %ld (%.1f/s), loop voices %ld, loop restarts %ld",
             s_ib.sv_viewports, fr, secs, sh, (double)sh / secs, st, rs);
    if (s_ib.sv_viewports < 2 || fr <= 0 || st <= 0) return 2;   /* not the situation under test */
    return sh > 0 ? 2 : 0;
}

static int ib_stop_verdict(char *note, size_t n)
{
    /* the hold window: the last IB_HOLD_TICKS ticks of the race must lie after the rest tick and every speed sample
     * since the rest stayed at or under the rest speed */
    if (!s_ib.armed_span) {
        snprintf(note, n, "i1: the race never ticked");
        return 2;
    }
    if (s_ib.t_reach < 0) {
        snprintf(note, n, "i1: never reached stop span %d (start %d, last span %d)", s_ib.stop_span, s_ib.span0,
                 s_ib.span_last);
        return 2;
    }
    if (s_ib.t_rest < 0 || s_ib.t_rest - s_ib.t_reach > IB_REST_TICKS) {
        snprintf(note, n, "i1: no rest within %d ticks of span %d (reach t%ld v%d, rest t%ld, last v%d span %d)",
                 IB_REST_TICKS, s_ib.stop_span, s_ib.t_reach, s_ib.v_reach, s_ib.t_rest, s_ib.v_last, s_ib.span_last);
        return 2;
    }
    if (s_ib.last_tick - s_ib.t_rest < IB_HOLD_TICKS || s_ib.v_max_after_rest > IB_REST_SPEED) {
        snprintf(note, n, "i1: did not hold still (rest t%ld, race end t%ld, max v after rest %d, last span %d)",
                 s_ib.t_rest, s_ib.last_tick, s_ib.v_max_after_rest, s_ib.span_last);
        return 2;
    }
    snprintf(note, n, "i1: stop span %d reached t%ld at v%d, at rest t%ld (%ld ticks), held %ld ticks, max v after %d",
             s_ib.stop_span, s_ib.t_reach, s_ib.v_reach, s_ib.t_rest, s_ib.t_rest - s_ib.t_reach,
             s_ib.last_tick - s_ib.t_rest, s_ib.v_max_after_rest);
    return 0;
}

static int ib_fe_verdict(char *note, size_t n)
{
    const int rs = td5_plat_render_scale_pct();
    int ew = s_ib.fe_win_w, eh = s_ib.fe_win_h;
    if (rs != 100) {   /* plat_resize_native's rule */
        ew = s_ib.fe_win_w * rs / 100; if (ew < 320) ew = 320;
        eh = s_ib.fe_win_h * rs / 100; if (eh < 240) eh = 240;
    }
    snprintf(note, n, "i4: scale %d%%, window %dx%d, render %dx%d (want %dx%d), frontend canvas %dx%d", rs,
             s_ib.fe_win_w, s_ib.fe_win_h, s_ib.fe_render_w, s_ib.fe_render_h, ew, eh, s_ib.fe_canvas_w, s_ib.fe_canvas_h);
    if (s_ib.fe_canvas_w <= 0 || s_ib.fe_canvas_h <= 0) return 2;   /* no frontend frame before the row */
    if (s_ib.fe_render_w != ew || s_ib.fe_render_h != eh) return 2;
    return (s_ib.fe_canvas_w == s_ib.fe_render_w && s_ib.fe_canvas_h == s_ib.fe_render_h) ? 0 : 2;
}

int td5_ib_test_verdict(char *note, size_t n)
{
    int st = 0;
    if (!note || n == 0) return 0;
    note[0] = '\0';
    if (s_ib.mode == TD5_IB_TEST_STOP_SPAN) st = ib_stop_verdict(note, n);
    if (s_ib.mode == TD5_IB_TEST_SPLIT_VOICE) st = ib_voice_verdict(note, n);
    if (s_ib.mode == TD5_IB_TEST_FE_SCALE) st = ib_fe_verdict(note, n);
    TD5_LOG_I(LOG_TAG, "ib test verdict mode=%d status=%d: %s", s_ib.mode, st, note);
    return st;
}

#endif /* !TD5RE_RELEASE */
