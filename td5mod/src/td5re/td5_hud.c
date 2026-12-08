/**
 * td5_hud.c -- Race HUD, minimap, text rendering, pause menu overlay
 *
 * Translated from the original TD5_d3d.exe binary. All screen positions
 * scale from a 640x480 virtual resolution. The HUD renders after the 3D
 * scene using pre-transformed D3D vertices (textured quads via the
 * translucent primitive pipeline).
 *
 * Original addresses:
 *   0x4377B0  InitializeRaceOverlayResources
 *   0x437BA0  InitializeRaceHudLayout
 *   0x4388A0  RenderRaceHudOverlays
 *   0x4397B0  BuildRaceHudMetricDigits
 *   0x439B60  SetRaceHudIndicatorState
 *   0x439B70  DrawRaceStatusText
 *   0x43A220  RenderTrackMinimapOverlay
 *   0x43B0A0  InitializeMinimapLayout
 *   0x43B7C0  InitializePauseMenuOverlayLayout
 *   0x428240  InitializeRaceHudFontGlyphAtlas
 *   0x428320  QueueRaceHudFormattedText
 *   0x428570  FlushQueuedRaceHudText
 */

#include "td5_hud.h"
#include "td5_mods.h"   /* [round F FF] MODS folder: td5_mods_fopen */
#include "td5_page_map.h"   /* HUD_WHITE_TEX_PAGE + shared D3D page layout */
#include "td5_math_util.h"
#include "td5_platform.h"
#include "td5_asset.h"
#include "td5_render.h"
#include "td5_damage.h"   /* [CAR DAMAGE] player HUD health bar */
#include "td5_input.h"    /* [CAR BROKE DOWN] recovery-key label per input source */
#include "td5_laneassist.h" /* lane-assist per-viewport indicator */
#include "td5_minimap_streets.h" /* [MINIMAP STREETS] side streets under the route */
#include "td5_track.h"
#include "td5_trackgen.h" /* [1030 C] generated-slot gate for the varlen fork rows */
#include "td5_camera.h"
#include "td5_pick.h"     /* dev free-cam geometry picker HUD label */
#include "td5_game.h"
#include "td5_net.h"      /* [S31] td5_net_get_slot_name for the PAUSED BY overlay */
#include "td5_save.h"
#include "td5_physics.h"
#include "td5_ai.h"
#include "td5re.h"
/* TD5_ACTOR_STRIDE: now sizeof(TD5_Actor), so the struct must be in scope. */
#include "../../../re/include/td5_actor_struct.h"
#include "td5_vectorui.h"   /* resolution-independent VectorUI primitives (SDF gauge, text) */
#include "td5_font.h"       /* shared native menu TTF glyph cache (pause-menu text) */
#include "td5_i18n.h"       /* [I18N] TR() runtime string translation */
#include "td5_pending.h"    /* dev/QA pending-test list for the in-race overlay */
#include "td5_config.h"     /* shared TD5RE_* env-knob accessors */
#include "td5_chaos.h"      /* [CHAOS CO-OP] per-pane role strip + swap countdown */
#include "td5_geo.h"        /* [1011 C3] the route's per-node street names */
#include "td5_geo_roads.h"  /* [1018 L] the street under a car on a block-loop corridor */
#include "td5_race_state.h" /* [1011 C3] td5_game_get_slot_span */
#include "td5_roam_mode.h"   /* GEO FREE ROAM: speedo-only HUD, relabelled pause row */
#include "td5_roam_race.h"     /* [HF] route-driven WRONG WAY */
#include "td5_roam_route_ui.h" /* GEO FREE ROAM F5-A: roam minimap (street map + route) */
#include "td5_script.h"   /* [round F FF item 2] mod script effects / events */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

#define LOG_TAG "hud"

/* Screen centre in render-target pixels — single source for the HUD's
 * centred overlays (pause panel, TTF pause text, sliders). */
static inline void hud_screen_center(float *cx, float *cy)
{
    *cx = g_render_width_f  * 0.5f;
    *cy = g_render_height_f * 0.5f;
}

/* ------------------------------------------------------------------------
 * HUD wave knobs (all default = fixed/on; set the env var to "0" for the
 * pre-fix behaviour). Read once, cached. [HUD HIGH-DPI / TTF wave 2026-06-14]
 * ------------------------------------------------------------------------ */
static int hud_knob_on(const char *name)
{
    /* default on (return 1) unless the var is explicitly "0" */
    return td5_env_flag_on(name);
}

/* (1) Scale in-race race text + the whole pause overlay with the window size,
 * the same way the speedo/minimap already do. */
static int hud_dpi_scale_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_HUD_DPI_SCALE");
        TD5_LOG_I(LOG_TAG, "HUD high-DPI text/pause scaling: %s", s ? "on" : "off");
    }
    return s;
}

/* [#10 BITMAP HUD-TEXT DPI 2026-06-15] When VectorUI is OFF, td5_hud_queue_text
 * falls back to the fixed-pixel bitmap glyph atlas, which built every glyph quad
 * at its native cell size with NO window scale — so the per-pane POSITION ("1ST")
 * and TIME labels stayed a fixed size while the speedo/minimap (drawn as sx/sy
 * quads) grew with the window. When on (default), the bitmap glyph path applies
 * the SAME hud_active_text_scale() + hud_scale_text_pos() the VectorUI path
 * already uses, so the position/time labels scale with DPI like the rest of the
 * HUD. Set TD5RE_HUD_TEXT_DPI=0 for the legacy fixed-pixel bitmap text. */
static int hud_text_dpi_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_HUD_TEXT_DPI");
        TD5_LOG_I(LOG_TAG, "bitmap HUD-text DPI scaling: %s", s ? "on" : "off");
    }
    return s;
}

/* [#3 DEMO-MODE HUD 2026-06-15] When the attract/demo flag g_demo_mode is set,
 * hide EVERY in-race HUD element (speedo, minimap, timers, labels, split
 * dividers, etc.) and draw only a single centred "DEMO MODE" caption. Default on;
 * set TD5RE_DEMO_HUD=0 to keep the full HUD during the demo. */
static int hud_demo_hud_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_DEMO_HUD");
        TD5_LOG_I(LOG_TAG, "demo-mode HUD hide (caption only): %s", s ? "on" : "off");
    }
    return s;
}

/* (3) Baseline multiplier on the in-race HUD text/element scale [user follow-up
 * 2026-06-14: "in-race elements too big"]. The high-DPI factor above tracks the
 * window size; this trims the BASELINE so the race text/elements render ~25%
 * smaller while still scaling with the window. Applied as a constant factor on
 * hud_active_text_scale(), so it multiplies BOTH the glyph cap and the
 * line-pitch/anchor math (which derive from the same scale) — no overlap drift.
 * Tunable: TD5RE_HUD_SCALE = the multiplier in percent (default 75 => 0.75x).
 * "0" or unset both mean default (75); set e.g. 100 for the old size, 50 for
 * half. The pause overlay keeps its own 1:1 window scale (hud_pause_scale). */
static float hud_size_mul(void)
{
    static float s = -1.0f;
    if (s < 0.0f) {
        const char *e = getenv("TD5RE_HUD_SCALE");
        long pct = (e && e[0]) ? strtol(e, NULL, 10) : 0;
        /* 0 / blank / non-numeric -> default 75%. Clamp to a sane 10..400%. */
        if (pct <= 0)   pct = 75;
        if (pct < 10)   pct = 10;
        if (pct > 400)  pct = 400;
        s = (float)pct / 100.0f;
        TD5_LOG_I(LOG_TAG, "HUD in-race text/element size multiplier: %.2fx", (double)s);
    }
    return s;
}

/* (2) Route the 3/2/1/GO race-start countdown digit through the TTF font path
 * instead of the NUMBERS bitmap atlas. */
static int hud_countdown_ttf_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_COUNTDOWN_TTF");
        TD5_LOG_I(LOG_TAG, "countdown TTF font: %s", s ? "on" : "off");
    }
    return s;
}

/* [#11 COUNTDOWN ON EVERY VIEW 2026-06-16] During the race-start countdown, draw
 * the 3/2/1 digit on EVERY viewport from the shared countdown timer instead of the
 * per-view s_indicator_state[] array. With many panes (e.g. a 3x3 SpectateScreens
 * dev race) the camera fly-in's UpdateCameraTransitionHudIndicator (td5_camera.c)
 * overwrites s_indicator_state[v] with the pane car's race_position+2 every tick
 * (its one-shot can't fire while the grid is paused), and tick_race_countdown()
 * only re-asserts the digit on a LEVEL transition (~1 tick in 40). So for most of
 * the countdown the high panes hold race_position+2 — and the pane following the
 * LAST-place car gets >=10, which the digit block suppresses (the <=9 atlas clamp),
 * leaving e.g. "AI Viewport Player 9" with no digit. When on (default), the digit
 * for the countdown window is derived from g_cameraTransitionActive directly (the
 * exact level math tick_race_countdown uses), so it is identical and present on
 * every pane; the indicator array is still used outside the countdown (finish
 * place). Set TD5RE_COUNTDOWN_ALLVIEWS=0 for the legacy per-view-array behaviour. */
static int hud_countdown_allviews_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_COUNTDOWN_ALLVIEWS");
        TD5_LOG_I(LOG_TAG, "countdown digit on every viewport: %s", s ? "on" : "off");
    }
    return s;
}

/* (18) Render the replay "R" indicator with the TTF font (same blink cadence /
 * transparency) instead of the REPLAY texture. */
static int hud_replay_r_ttf_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_REPLAY_R_TTF");
        TD5_LOG_I(LOG_TAG, "replay R indicator TTF: %s", s ? "on" : "off");
    }
    return s;
}

/* (23) Fix the branched-circuit minimap: centre the road walk on the branch-
 * collapsed (parallel-main) span and window car/traffic dots by collapsed span,
 * so all geometry + every marker render regardless of which branch you're on. */
static int hud_minimap_branch_fix_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MINIMAP_BRANCH_FIX");
        TD5_LOG_I(LOG_TAG, "minimap branch fix: %s", s ? "on" : "off");
    }
    return s;
}

/* [2026-09-12] Minimap fork/merge connector. On a branched TD5 fork track
 * (Moscow, Newcastle, ...) the branch road is drawn as a parallel mirror at its
 * OWN world position (spans in [ring, total)); nothing bridged the main road at
 * the fork span to the branch's FIRST span, nor the branch's LAST span back to
 * the main road at the merge span. The branch therefore started/ended detached,
 * leaving a notch where the road looked like it "shrank" into one branch. When on
 * (default) a short connector quad is drawn from the parent fork span to the
 * branch start (and branch end -> merge span), closing the Y for both fork
 * directions and both ends. Set TD5RE_MINIMAP_FORK_LINK=0 for the old behaviour. */
static int hud_minimap_fork_link_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MINIMAP_FORK_LINK");
        TD5_LOG_I(LOG_TAG, "minimap fork/merge connector: %s", s ? "on" : "off");
    }
    return s;
}

/* [#6 2026-06-15] Minimap forward look-ahead. The in-race minimap walked a fixed
 * 48-quad window (~144 spans ahead) so on sharp turns the player could see the
 * end of the drawn track. When on (default), extend the forward span window so
 * more track renders ahead. Set TD5RE_MINIMAP_AHEAD=0 for the original 48-quad
 * reach. The walk count is clamped to MINIMAP_SEG_MAX (256) so it never overflows
 * the segment arrays. */
static int hud_minimap_ahead_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MINIMAP_AHEAD");
        TD5_LOG_I(LOG_TAG, "minimap forward look-ahead: %s", s ? "on" : "off");
    }
    return s;
}

/* [ROUND 1030 C item 22] PORT-ONLY. "On the minimap near pos 981148,-741666 it
 * renders a diagonal non existent road." The minimap models every fork as the
 * original's same-length MIRROR of the main road (branch span = main span +
 * delta). A generated track's fork corridors are NOT the same length as the main
 * stretch they bypass (La Plata: 106 spans against 76, 344 against 347), so the
 * mirror row ended mid-corridor and the merge connector joined that span to the
 * wrong main span: a 38 430-unit diagonal across the block at the end of the
 * span 953-1029 loop, and a 219 440-unit one at the span 577 merge. With this on
 * (default) a generated track's branch rows end at their corridor's own type-10
 * span, the merge connector goes to the main span that corridor really rejoins,
 * the corridor is drawn whole at its own position, and a car on a corridor
 * centres the walk on its own row. TD5RE_MINIMAP_VARLEN_FORKS=0 restores the
 * mirror model. Shipped tracks never take this path. */
static int hud_minimap_varlen_forks_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MINIMAP_VARLEN_FORKS");
        TD5_LOG_I(LOG_TAG, "minimap variable-length fork corridors: %s", s ? "on" : "off");
    }
    return s;
}

/* [#9 MP CAR LABELS 2026-06-15] Floating name labels over the OTHER players'
 * cars in each split-screen pane (coloured plate + black text, shrinking with
 * distance, gone beyond a cutoff). Default on; set TD5RE_MP_CAR_LABELS=0 to
 * disable. */
static int hud_mp_car_labels_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MP_CAR_LABELS");
        TD5_LOG_I(LOG_TAG, "MP car name labels: %s", s ? "on" : "off");
    }
    return s;
}

/* [#4 LINEAR MP LABEL SCALE 2026-06-16] Scale each floating MP car label LINEARLY
 * with the camera->car distance: ~nothing when the car is far, growing straight-
 * line up to the player's OWN bottom-of-pane name-plate size when the car is near.
 * The previous ramp used a smoothstep ease toward a 0.35x floor, so it was neither
 * linear nor did it shrink to nothing far away. When on (default) the glyph scale
 * is full*(1 - t) with t the 0..1 linear depth between NEAR_D and FAR_D; set
 * TD5RE_MP_LABEL_SCALE=0 for the legacy smoothstep-to-floor ramp. */
static int hud_mp_label_scale_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_MP_LABEL_SCALE");
        TD5_LOG_I(LOG_TAG, "MP car label linear distance scale: %s", s ? "on" : "off");
    }
    return s;
}

/* [#11 EMPTY GRID-CELL FILLER 2026-06-15] When the split-screen grid has empty
 * cells (player count < cols*rows, e.g. 3 players in a 2x2), fill each empty cell
 * with either a whole-track MAP (default / content id 0 or 1) or a STANDINGS list
 * (content id 2), per g_td5.split_missing_content[]. Default on; set
 * TD5RE_GRID_FILLER=0 to leave empty cells black (legacy behaviour). */
static int hud_grid_filler_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_GRID_FILLER");
        TD5_LOG_I(LOG_TAG, "split-screen empty-cell filler: %s", s ? "on" : "off");
    }
    return s;
}

/* [#1 NET-RACE FILLER SUPPRESS 2026-06-16] In a LAN/network race the local
 * machine renders exactly ONE viewport (the player's own car), so the grid has
 * no legitimate "empty local cells" to fill — yet the split-cell occupancy query
 * reports every other grid cell as free and the filler paints the track
 * map/standings over the whole screen. Suppress the empty-cell filler outright
 * when g_td5.network_active is set. Default on (suppress); set
 * TD5RE_GRID_FILLER_NET=0 to restore drawing the filler in net races.
 * Single-machine split-screen (network_active == 0) is unaffected. */
static int hud_grid_filler_net_suppress_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_GRID_FILLER_NET");
        TD5_LOG_I(LOG_TAG, "net-race empty-cell filler suppress: %s", s ? "on" : "off");
    }
    return s;
}

/* [#dedup 2026-06-25] Never show the same filler content in two empty cells. With
 * 7 players the grid is 3x3 -> TWO empty cells; if both content selectors happen to
 * be the same kind (e.g. both MAP) the screen would show the same thing twice. When
 * de-dup is on (default) the second empty cell flips to the unused kind so two empty
 * cells always read as one MAP + one STANDINGS. Set TD5RE_GRID_FILLER_DEDUP=0 to
 * honour the raw per-cell selectors even when they collide. */
static int hud_grid_filler_dedup_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_GRID_FILLER_DEDUP");
        TD5_LOG_I(LOG_TAG, "empty-cell filler de-dup (MAP+STANDINGS): %s", s ? "on" : "off");
    }
    return s;
}

/* [#5 2026-06-15] Tighten the inter-digit spacing of the speedometer readout.
 * The left-most digit stays put; the per-digit advance (pitch) shrinks so the
 * other digits move toward it, closing the gaps a little. Default on; set
 * TD5RE_SPEEDO_SPACING=0 to restore the original glyph_w + 2px pitch. */
static int hud_speedo_spacing_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = hud_knob_on("TD5RE_SPEEDO_SPACING");
        TD5_LOG_I(LOG_TAG, "speedo digit tighten: %s", s ? "on" : "off");
    }
    return s;
}

#ifndef TD5RE_RELEASE
/* [CHAOS CO-OP 2026-09-29] Dev-only LAYOUT PREVIEW for the per-pane role strip.
 * TD5RE_CHAOS_HUD_PREVIEW=1 draws the strip, the 3/2/1 swap countdown and the
 * SWAP! flash from SYNTHETIC values (a team of 4 per pane, a cycling countdown)
 * even when the mode is off, so the layout can be framedumped in an ordinary
 * race. Default off; compiled out of RELEASE. */
static int chaos_hud_preview_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_off("TD5RE_CHAOS_HUD_PREVIEW");
        if (s)
            TD5_LOG_I(LOG_TAG, "[CHAOS CO-OP] HUD preview ON (TD5RE_CHAOS_HUD_PREVIEW=1): "
                               "synthetic 4-seat role strip, cycling swap countdown + flash");
    }
    return s;
}
#endif

/* [CHAOS CO-OP 2026-09-29] 1 while the role strip owns the bottom edge of the
 * team panes — the mode is running, or the dev layout preview is on. Every
 * chaos-specific branch in this file hangs off this one query, so a normal race
 * takes exactly its old path. */
static int chaos_hud_strip_on(void)
{
#ifndef TD5RE_RELEASE
    if (chaos_hud_preview_on()) return 1;
#endif
    return td5_chaos_active();
}

/* Pause-overlay scale: the pause panel is screen-centred (not per-view), so it
 * uses the global render scale (min of W/640, H/480 to keep it square), matching
 * the speedo's uniform-scale convention. */
static float hud_pause_scale(void)
{
    if (!hud_dpi_scale_on()) return 1.0f;
    float sx = g_render_width_f  * (1.0f / 640.0f);
    float sy = g_render_height_f * (1.0f / 480.0f);
    float s  = (sx < sy) ? sx : sy;
    return (s > 0.05f) ? s : 1.0f;
}

/* ========================================================================
 * HUD-owned globals (migrated from td5re_stubs.c)
 * ======================================================================== */

int     g_hud_metric_mode       = 0;
int     g_kph_mode              = 0;

/* HUD string table: 13 entries per player (matches Language.dll SNK exports).
 * [0..5] = position labels, [6..12] = UI labels (LAP, TIME, DEMO MODE, etc.) */
static const char *s_default_position_strings[] = {
    "1ST", "2ND", "3RD", "4TH", "5TH", "6TH",
    "WRONG WAY", "PIT STOP", "FINISH", "BEST LAP",
    "DEMO MODE", "TIME", "LAP",
    /* P2 copy */
    "1ST", "2ND", "3RD", "4TH", "5TH", "6TH",
    "WRONG WAY", "PIT STOP", "FINISH", "BEST LAP",
    "DEMO MODE", "TIME", "LAP"
};
const char **g_position_strings = s_default_position_strings;

/* Cop-chase "wanted" dispatch two-liners. [FIX 2026-05-30 cop-chase]
 * The original has 8 message PAIRS in an interleaved pointer table at
 * 0x474038 (line1 base) / 0x47403C (line2 base = +4, i.e. one pointer into
 * the same array), each read with stride index*2. DrawRaceStatusText @
 * 0x00439BC8 selects index = rand() & 7 on first contact with a new suspect.
 * The previous port had invented placeholders ("YOU ARE / WANTED!") and only
 * 2 valid entries (rand()%2). Real strings transcribed from the binary table
 * (cross-checked re/sessions/2026-03-20-cop-chase-mode-analysis.md). */
static const char *s_wanted_msg_table[16] = {
    /* idx0 */ "SUSPECT IS WANTED FOR", "ARMED ROBBERY.",
    /* idx1 */ "SUSPECT IS WANTED FOR", "SPEEDING.",
    /* idx2 */ "SUSPECT IS ARMED",      "AND DANGEROUS.",
    /* idx3 */ "SUSPECT IS WANTED",     "FOR 1ST DEGREE MURDER.",
    /* idx4 */ "SUSPECT IS WANTED",     "FOR ILLEGAL LICENSE PLATES.",
    /* idx5 */ "SUSPECT IS WANTED",     "FOR GRAND THEFT AUTO.",
    /* idx6 */ "SUSPECT IS WANTED",     "FOR CHICKEN PLUCKING.",
    /* idx7 */ "SUSPECT IS WANTED",     "FOR SOFTWARE PIRACY.",
};
/* line1 = table[index*2], line2 = table[index*2 + 1] — mirrors the orig's
 * two base pointers 4 bytes apart, both indexed by index*2. */
const char **g_wanted_msg_line1 = &s_wanted_msg_table[0];
const char **g_wanted_msg_line2 = &s_wanted_msg_table[1];

int     g_wanted_msg_timer      = 0;
int     g_wanted_msg_index      = 0;

/* Pause-menu font glyph widths — extracted from original binary at 0x4660C8.
 * 256 signed bytes: one per character code.  Row 0-1 (chars 0-31) are special
 * graphics in the PAUSETXT atlas; row 2+ are normal printable ASCII. */
const int8_t g_pause_glyph_widths[256] = {
    /* 0x00 */ 54, 84, 72,  0, 37, 51,100,  0, 37, 51,100, 75, 80, 72,  0,  0,
    /* 0x10 */ 37, 51,100, 77, 80, 72,  0,  0, 37,100, 32, 37,115,  0,  0,  0,
    /* 0x20 */  8,  8, 10, 14, 14, 25, 21,  9,  9,  9, 10, 14, 10, 10,  8, 13,
    /* 0x30 */ 17, 10, 17, 16, 17, 16, 16, 17, 17, 17,  8, 10, 12, 13, 11, 13,
    /* 0x40 */ 18, 19, 15, 15, 17, 13, 13, 19, 17,  8, 12, 18, 13, 23, 17, 20,
    /* 0x50 */ 16, 19, 16, 14, 14, 17, 18, 24, 19, 18, 17,  9, 13,  9, 13, 14,
    /* 0x60 */  9, 16, 16, 11, 15, 15, 11, 15, 15,  8,  8, 15,  8, 21, 15, 16,
    /* 0x70 */ 15, 16, 12, 12, 11, 15, 16, 22, 16, 16, 14,  9,  6, 10, 20, 20,
    /* 0x80 */ 20, 20, 20, 20, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    /* 0x90 */ 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    /* 0xA0 */ 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    /* 0xB0 */ 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 20,
    /* 0xC0 */ 18, 18, 18, 18, 18, 18, 24, 13, 12, 12, 12, 13,  8,  8, 10, 11,
    /* 0xD0 */ 18, 16, 19, 19, 18, 18, 12, 18, 15, 15, 15, 15, 17, 14, 15, 14,
    /* 0xE0 */ 14, 14, 14, 14, 14, 23, 11, 14, 14, 14, 14,  7,  7, 10, 12, 12,
    /* 0xF0 */ 14, 14, 14, 14, 14, 14, 12, 14, 14, 14, 14, 14, 14, 15, 15, 12,
};

/* English pause-menu overlay string table (0x4744B8).
 * [PORT REWORK 2026-06-05 / S15] The original had 6 entries
 * (PAUSED, VIEW/MUSIC/SOUND, CONTINUE/EXIT). Per user feedback the MUSIC
 * slider row is removed (music is silenced while paused, see td5_game.c
 * pause-enter), and two action rows are added: RESTART RACE (re-run the same
 * race) and EXIT GAME (clean app shutdown). The old "EXIT" (return to menu)
 * is relabelled "QUIT TO MENU" to disambiguate it from EXIT GAME.
 * [RADIO + END RACE NOW 2026-06-30] A RADIO volume slider sits at row 2 and an
 * END RACE NOW action row was added; the action rows shifted down accordingly.
 * Layout — title + selectable rows (cursor indices in parentheses):
 *   PAUSED(title) / VIEW(0) SOUND(1) RADIO(2) [sliders] /
 *   CONTINUE(3) RESTART RACE(4) [END RACE NOW(5) — local split-screen MP only]
 *   [BACK TO LOBBY — any MP only] QUIT TO MENU EXIT GAME.
 * [END RACE NOW GATING 2026-07-02] Force-finish (END RACE NOW) now shown ONLY
 * in local split-screen MP (num_human_players>1) — single-player and
 * network-only (1 local human) races drop the row (skipped without advancing
 * y, same pattern as BACK TO LOBBY). BACK TO LOBBY remains gated on ANY
 * multiplayer session (network or local). RESTART RACE / QUIT TO MENU / EXIT
 * GAME / BACK TO LOBBY now also arm a YES/NO confirmation prompt (mirroring
 * END RACE NOW's) when in local split-screen MP, since those actions end the
 * shared race for every pad on the screen — see td5_game.c's row_* locals and
 * td5_game_pause_execute_action(). Single-player / network-only keep the
 * original immediate (no confirm) behavior (BACK TO LOBBY is MP-only either way).
 * This is source-port-only UI (no original pause-restart/exit-game equiv). */
static const char *s_eng_pause_strings[] = {
    "PAUSED",         (const char *)(intptr_t)2,
    "VIEW",           (const char *)(intptr_t)0,
    "SOUND",          (const char *)(intptr_t)0,
    "RADIO",          (const char *)(intptr_t)0,
    "CONTINUE",       (const char *)(intptr_t)2,
    "FREE CAMERA",    (const char *)(intptr_t)2,   /* [FREE CAMERA 2026-08-04] DEV-only row (skipped in RELEASE) */
    "RESTART RACE",   (const char *)(intptr_t)2,
    "END RACE NOW",   (const char *)(intptr_t)2,   /* [END RACE NOW 2026-06-30] force-finish */
    "BACK TO LOBBY",  (const char *)(intptr_t)2,
    "QUIT TO MENU",   (const char *)(intptr_t)2,
    "EXIT GAME",      (const char *)(intptr_t)2,
    NULL
};
const char **g_pause_page_strings[8] = {
    s_eng_pause_strings, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};
const int g_pause_page_sizes[8] = { 256, 0, 0, 0, 0, 0, 0, 0 };

/* ========================================================================
 * Module-local state
 * ======================================================================== */

#define MAX_HUD_VIEWS       TD5_MAX_VIEWPORTS   /* PORT: N-way split (was 2) */
#define SPEEDO_QUAD_OFF     0x04       /* offset into view storage for speedo */
#define NEEDLE_QUAD_OFF     0x39C      /* needle quad offset */
#define GEAR_QUAD_OFF       0x0BC      /* gear indicator offset */
#define SPEEDFONT_BASE_OFF  0x174      /* speed font first digit offset */
#define HUD_VIEW_BLOCK      0xC00      /* per-view HUD primitive block stride
                                        * [PORT: N-way split]. Quads occupy
                                        * +0x04..~0x8A4; 0xC00 leaves generous
                                        * margin so a view's quads can't spill into
                                        * the next view's block. Flag words are now
                                        * held separately in s_hud_flag_words[]. */

/* Per-view HUD primitive storage (0x1148 bytes each) */
static uint8_t *s_hud_prim_storage;      /* 0x4B0C00 */
static uint32_t *s_hud_flags[MAX_HUD_VIEWS]; /* per-view visibility bitmask ptrs */
/* [PORT: N-way] Dedicated flag-word storage. The flag word originally lived at
 * the start of each view's quad block inside s_hud_prim_storage, but per-view
 * quad builds spill past their block and clobber the NEXT view's flag word
 * (observed as float screen-coords 0x431C4000=156.0f in the mask -> views 1..N
 * rendered no HUD). Keeping the words in their own array decouples them from the
 * quad storage so every view always reads a valid visibility mask. */
static uint32_t s_hud_flag_words[MAX_HUD_VIEWS];

/* Active view pointers (set per iteration in render loop) */
static uint32_t *s_cur_flags;            /* 0x4B0BFC */
static float    *s_cur_scale;            /* 0x4B0FA4 */

/* Per-view layouts */
static TD5_HudViewLayout s_view_layout[MAX_HUD_VIEWS];

/* [PORT 2026-06-08] Per-racer-slot player identity for the in-race overlays:
 * a coloured frame around each viewport + a name indicator under the car, so
 * everyone can see who is driving which pane. Set by the multiplayer frontend
 * at race start; cleared for single-player races. */
static char     s_hud_id_name[TD5_MAX_RACER_SLOTS][TD5_PLAYER_NAME_BUF];
static uint32_t s_hud_id_accent[TD5_MAX_RACER_SLOTS];
static int      s_hud_id_active;

void td5_hud_clear_player_identities(void)
{
    memset(s_hud_id_name, 0, sizeof(s_hud_id_name));
    s_hud_id_active = 0;
}

void td5_hud_set_player_identity(int slot, const char *name, uint32_t rgb)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    if (name) { strncpy(s_hud_id_name[slot], name, sizeof(s_hud_id_name[slot]) - 1);
                s_hud_id_name[slot][sizeof(s_hud_id_name[slot]) - 1] = '\0'; }
    else        s_hud_id_name[slot][0] = '\0';
    s_hud_id_accent[slot] = (rgb & 0x00FFFFFFu) | 0xFF000000u;
    s_hud_id_active = 1;
}

/* [TUTORIAL NAMES 2026-10-01] Read-only view of the same per-racer-slot name the
 * pane frames / name plates use, so the pre-race tutorial overlay can spell out
 * WHICH player still has to confirm. NULL when that slot has no name (single
 * player, or a race that never went through the local-MP flow) — callers fall
 * back to "PLAYER N". */
const char *td5_hud_get_player_identity_name(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return NULL;
    return s_hud_id_name[slot][0] ? s_hud_id_name[slot] : NULL;
}

/* Global scale factors */
static float s_scale_x;                  /* 0x4B1138 */
static float s_scale_y;                  /* 0x4B113C */
static int   s_view_count;              /* 0x4B1134 */
static int   s_cur_view;               /* 0x4B11B0 */

/* Atlas entry pointers */
static TD5_AtlasEntry *s_numbers_atlas;  /* 0x4B0A3C */
static TD5_AtlasEntry *s_semicol_atlas;  /* 0x4B0FAC */
static TD5_AtlasEntry *s_speedofont_atlas; /* 0x4B11B4 */
static TD5_AtlasEntry *s_gearnumbers_atlas; /* 0x4B112C */
static TD5_AtlasEntry *s_fadewht_atlas;    /* 0x4B0BF0 */

/* Fade overlay quads (5 quads) */
static TD5_SpriteQuad s_fade_quads[5];   /* 0x4B0C08 */

/* Split-screen divider quads */
static TD5_SpriteQuad s_divider_quad_h;  /* 0x4B0FB0 */
static TD5_SpriteQuad s_divider_quad_v;  /* 0x4B1068 */

/* Radial pulse state */
static float s_radial_pulse_progress;    /* 0x4B0FA0 */

/* [DA-T5 audit 2026-05-22] Accessors for td5_render_radial_pulse so the
 * renderer can read/update the phase without exposing the static. */
float td5_hud_radial_pulse_get(void)        { return s_radial_pulse_progress; }
void  td5_hud_radial_pulse_set(float value) { s_radial_pulse_progress = value; }

/* [CONFIRMED @ 0x0043a210 ResetHudRadialPulseOverlay; Tier 4 port 2026-05-24]
 * Resets the radial pulse overlay so the effect starts from the beginning
 * on the next trigger. Orig is a 10-byte stub: MOV [_g_hudRadialPulsePhase], 0.
 * Note: orig writes 0 (which starts the pulse animation from radius=0,
 * alpha=0 ramping up); port's td5_hud_init uses -1.0f to mean "inactive /
 * suppressed". After this reset is called the pulse becomes visible. Called
 * by orig RunRaceFrame @ 0x0042b687 and BeginRaceFadeOutTransition @
 * 0x0042cc6f -- both wired in the port at td5_game.c. */
void td5_hud_reset_radial_pulse(void) { s_radial_pulse_progress = 0.0f; }

/* [REMOVED 2026-06-05] The TD6 synthesized-checkpoint "CHECKPOINT n/N" flash
 * acknowledgement (s_td6_cp_flash_until/reached/total + td5_hud_set_td6_checkpoint_flash)
 * was removed along with its draw block in td5_hud_render_overlays — the user did
 * not want the on-screen checkpoint indicator. The split-time registration in
 * td5_game.c stays; it simply no longer pokes the HUD. */

/* Screen-center flash counter for HUD */
static int   s_wrong_way_counter[MAX_HUD_VIEWS]; /* 0x4B0A64 */
static int   s_prev_span_pos[MAX_HUD_VIEWS];     /* 0x4B1120 */
static int   s_indicator_state[MAX_HUD_VIEWS];    /* 0x4B11A8 */

/* [SHIFT TIMING 2026-07-23 PORT ENHANCEMENT] Per-view wall-clock timestamp
 * (ms) of when this pane's car began continuously over-revving in a forward,
 * upshiftable gear. 0 = not currently over-revving. Used to trigger the
 * pulsating-red HUD border after the car has been bouncing off the limiter
 * for TD5RE_OVERREV_WARN_MS. */
static uint32_t s_overrev_since_ms[MAX_HUD_VIEWS];

/* String table pointer and "is player 1" flag */
static const char **s_hud_string_table;  /* 0x4B0BF8 */
static int   s_is_first_player;          /* 0x4B0BF4 */

/* Metric display state */
static uint32_t s_metric_value;          /* 0x4B11C8 */

/* Minimap state */
static uint8_t *s_minimap_quad_buf;      /* 0x4B0A6C */
static float s_minimap_x;               /* 0x4B0A40 */
static float s_minimap_y;               /* 0x4B0A44 */
static float s_minimap_width;           /* 0x4B1130 */
static float s_minimap_height;          /* 0x4B11B8 */
static float s_minimap_dot_size;        /* 0x4B1128 */
static float s_minimap_world_scale_x;   /* 0x4B0A48 */
static float s_minimap_world_scale_y;   /* 0x4B0A4C */
static float s_minimap_tile_width;      /* 0x4B0A50 */
static float s_minimap_tile_height;     /* 0x4B0A54 */

/* Minimap scandots sprite info (stored at init, used per-frame for dot draws) */
static int   s_minimap_scandots_tex_page;  /* texture_page for scandots sprite */
static float s_minimap_dot_atlas_u;        /* scandots atlas_x + 0.5 */
static float s_minimap_dot_atlas_v;        /* scandots atlas_y + 0.5 */
static float s_minimap_dot_atlas_vstride;  /* row stride in pixels (7.0f) */

/* Minimap route segment tables. Original is [64] (TD5 tracks stay under it), but
 * migrated TD6 tracks have many more junctions (London: 56 primary + ~28 branch
 * rows = ~85), which overflowed [64] and corrupted the adjacent branch_start/
 * primary_end statics (garbage 146M) -> incoherent/invisible minimap. Enlarged +
 * bounds-checked below. */
#define MINIMAP_SEG_MAX 256
static int   s_minimap_seg_primary_end;  /* 0x4B0A58 */
static int   s_minimap_seg_branch_start; /* 0x4B0A5C */
static int16_t s_minimap_seg_start[MINIMAP_SEG_MAX];  /* 0x4B0A70 */
static int16_t s_minimap_seg_end[MINIMAP_SEG_MAX];    /* 0x4B0A72 */
static int16_t s_minimap_seg_branch[MINIMAP_SEG_MAX]; /* 0x4B0A74 */
/* [ROUND 1030 C item 22] PORT-ONLY. Set by the init on a generated track whose
 * branch rows were re-measured from the strip (see minimap_varlen_fix_rows):
 * a branch row then ends at its corridor's own type-10 span, and
 * s_minimap_seg_merge holds the main span that corridor rejoins (-1 = none). */
static int   s_minimap_varlen;
static int16_t s_minimap_seg_merge[MINIMAP_SEG_MAX];

/* --- Text rendering state --- */
static TD5_GlyphRecord *s_glyph_table;  /* 0x4A2CB8: heap, 64 entries + tex ptr */

/* [ROUND 1013 F1b] The glyph table is 64 x 16-byte records followed by a 4-byte
 * texture-page slot at BYTE offset 0x400. It was written and read as
 * `((void **)table)[0x100]`, which is byte offset 0x800 on x86_64: 0x404 bytes
 * past the end of the 0x404-byte block, so every launch overran its calloc'd
 * block by 8 bytes (heap corruption) and a launch whose block ended a mapped
 * heap segment died here with an access violation (log/crash.log, RIP in
 * td5_hud_init_font_atlas, `mov %rax,0x800(%r10)`). The slot is a texture PAGE
 * INDEX (an int), not a pointer, so it is stored as one at the original byte
 * offset through memcpy. */
_Static_assert(sizeof(TD5_GlyphRecord) * TD5_HUD_FONT_GLYPH_COUNT == TD5_HUD_GLYPH_TEXPAGE_OFS,
               "glyph records must end where the texture-page slot starts");
_Static_assert(TD5_HUD_GLYPH_TEXPAGE_OFS + sizeof(int32_t) <= TD5_HUD_GLYPH_TABLE_SIZE,
               "the texture-page slot must lie inside the glyph table block");

static void hud_glyph_table_set_page(TD5_GlyphRecord *table, int page)
{
    const int32_t v = (int32_t)page;
    memcpy((uint8_t *)table + TD5_HUD_GLYPH_TEXPAGE_OFS, &v, sizeof v);
}

static int hud_glyph_table_get_page(const TD5_GlyphRecord *table)
{
    int32_t v;
    memcpy(&v, (const uint8_t *)table + TD5_HUD_GLYPH_TEXPAGE_OFS, sizeof v);
    return (int)v;
}
static uint8_t *s_text_quad_buf;         /* 0x4A2CBC: heap, 0xB800 bytes */
static int   s_queued_glyph_count;       /* 0x4A2CC0 */

/* Pause menu state */
static const char **s_pause_menu_strings; /* 0x4BCB74 */
static float s_pause_half_width;          /* 0x4B11D4 */
static int   s_pause_quad_count;          /* 0x4B1368 */
static TD5_AtlasEntry *s_pause_slider_atlas; /* 0x4B1358 */
static uint8_t *s_pause_sel_box;          /* 0x4BCB70 */
static void *s_pause_slider_ptrs[3];      /* 0x4B11D8..0x4B11E4 */
/* Persistent storage for pre-built pause menu quads (submitted each frame) */
static uint8_t s_pause_quad_buf[TD5_HUD_PAUSE_MAX_QUADS * 0xB8];
/* Cached selbox atlas entry and coordinates for dynamic update */
static TD5_AtlasEntry *s_pause_selbox_atlas;   /* cached during init for dynamic update */
static float s_pause_selbox_x0;                /* left edge of selbox, relative to cx */
static float s_pause_selbox_x1;                /* right edge of selbox, relative to cx */
static float s_pause_selbox_base_y;            /* y-center of row 0 (= -52.0f) */
static float s_pause_bar_x0 = 10.0f;
static float s_pause_bar_x1;  /* = s_pause_half_width - 4.0f, set during init */
/* Page index of the current pause menu — td5_hud_update_pause_overlay rebuilds
 * the quads from it (with the live screen centre) every frame. */
static int   s_pause_page_index;

/* VectorUI: pause-menu text lines recorded at init (instead of baking PAUSETXT
 * glyph quads) and rendered crisply via the pause-font SDF at draw time. */
typedef struct { float y; int alignment; char s[48]; } PauseTextLine;
static PauseTextLine s_pause_vui_lines[16];
static int s_pause_vui_line_count;

/* Pause overlay dimmer state.
 * Must NOT be 898 (TD5_SHARED_FONT_PAGE) — that would clobber BodyText.tga
 * and cause white boxes on all frontend text after returning from a race.
 * HUD_WHITE_TEX_PAGE now lives in td5_page_map.h (value unchanged: 899). */
static int s_hud_white_tex_uploaded;

static void hud_log_atlas_status(const char *name, const TD5_AtlasEntry *entry)
{
    TD5_LOG_I(LOG_TAG, "atlas %s: %s", name, entry ? "found" : "missing");
}

/* ASCII -> glyph index remap table (128 bytes) */
static const uint8_t s_char_remap[128] = {
    /* 0x00-0x0F: control chars -> space (0x1F) */
    0x1F,0x1F,0x1F,0x1F, 0x1F,0x1F,0x1F,0x1F,
    0x1F,0x1F,0x1F,0x1F, 0x1F,0x1F,0x1F,0x1F,
    /* 0x10-0x1F */
    0x1F,0x1F,0x1F,0x1F, 0x1F,0x1F,0x1F,0x1F,
    0x1F,0x1F,0x1F,0x1F, 0x1F,0x1F,0x1F,0x1F,
    /* 0x20 (space) -> 0x1F */
    0x1F,
    /* 0x21-0x39: !"#..9 -> 0x20-0x39 */
    0x20,0x21,0x22,0x23, 0x24,0x25,0x26,0x27,
    0x28,0x29,0x2A,0x2B, 0x2C,0x2D,0x2E,0x2F,
    0x30,0x31,0x32,0x33, 0x34,0x35,0x36,0x37,
    /* 0x3A-0x3F */
    0x38,0x39,0x1F,0x1F, 0x1F,0x1F,0x1F,
    /* 0x40 '@' -> space */
    0x1F,
    /* 0x41-0x5A: A-Z -> 0x00-0x19 */
    0x00,0x01,0x02,0x03, 0x04,0x05,0x06,0x07,
    0x08,0x09,0x0A,0x0B, 0x0C,0x0D,0x0E,0x0F,
    0x10,0x11,0x12,0x13, 0x14,0x15,0x16,0x17,
    0x18,0x19,
    /* 0x5B-0x60: [\]^_` -> space */
    0x1F,0x1F,0x1F,0x1F, 0x1F,0x1F,
    /* 0x61-0x7A: a-z -> 0x00-0x19 (same as uppercase) */
    0x00,0x01,0x02,0x03, 0x04,0x05,0x06,0x07,
    0x08,0x09,0x0A,0x0B, 0x0C,0x0D,0x0E,0x0F,
    0x10,0x11,0x12,0x13, 0x14,0x15,0x16,0x17,
    0x18,0x19,
    /* 0x7B-0x7F */
    0x1F,0x1F,0x1F,0x1F, 0x1F
};

/* ========================================================================
 * Helper: Build a sprite quad parameter block
 *
 * The original BuildSpriteQuadTemplate (0x432BD0) takes a packed struct
 * with destination pointer, mode flags, screen coords, UV coords, vertex
 * colors, and texture page. This helper wraps the interface.
 * ======================================================================== */

typedef struct TD5_QuadParams {
    void     *dest;
    int       mode_flags;        /* 0=position only, 1=position+color, 2=UV only */
    float     x0, x1, x2, x3;   /* screen x for 4 verts */
    float     y0, y1, y2, y3;   /* screen y for 4 verts */
    float     depth0, depth1, depth2, depth3; /* z-depth (usually 128.1) */
    float     u0, u1, u2, u3;   /* texture U */
    float     v0, v1, v2, v3;   /* texture V */
    uint32_t  color0, color1, color2, color3; /* vertex diffuse */
    int       texture_page;
    int       reserved;
} TD5_QuadParams;

static void hud_build_quad(void *dest, int mode, int tex_page,
                            float x0, float y0, float x1, float y1,
                            float u0, float v0, float u1, float v1,
                            uint32_t color, float depth)
{
    /* Pack into the layout expected by td5_render_build_sprite_quad.
     * The original function reads a contiguous block starting from a
     * pointer to the first field (dest, mode, then positions, UVs,
     * colors, texture page). */
    struct {
        void     *dest;
        int       mode;
        float     scr_x[4]; /* TL, BL, TR, BR */
        float     scr_y[4];
        float     depth_z[4];
        float     tex_u[4];
        float     tex_v[4];
        uint32_t  diffuse[4];
        int       texture_page;
        int       pad;
    } p;

    p.dest = dest;
    p.mode = mode;

    p.scr_x[0] = x0; p.scr_x[1] = x0; p.scr_x[2] = x1; p.scr_x[3] = x1;
    p.scr_y[0] = y0; p.scr_y[1] = y1; p.scr_y[2] = y1; p.scr_y[3] = y0;

    p.depth_z[0] = depth; p.depth_z[1] = depth;
    p.depth_z[2] = depth; p.depth_z[3] = depth;

    /* Normalize pixel atlas UVs to [0,1] for D3D11 sampler.
     * Original engine uses 1/256 for both axes (BuildSpriteQuadTemplate
     * @ 0x432BD0, constant [0x4749D0] = 0.00390625 = 1/256).
     * Query actual texture dimensions so hi-res replacement pages work. */
    {
        int tw = 256, th = 256;
        td5_plat_render_get_texture_dims(tex_page, &tw, &th);
        u0 /= (float)tw; v0 /= (float)th;
        u1 /= (float)tw; v1 /= (float)th;
    }

    p.tex_u[0] = u0; p.tex_u[1] = u0; p.tex_u[2] = u1; p.tex_u[3] = u1;
    p.tex_v[0] = v0; p.tex_v[1] = v1; p.tex_v[2] = v1; p.tex_v[3] = v0;

    p.diffuse[0] = color; p.diffuse[1] = color;
    p.diffuse[2] = color; p.diffuse[3] = color;

    p.texture_page = tex_page;
    p.pad = 0;

    td5_render_build_sprite_quad((int *)&p);
}

/* Helper: submit a pre-built sprite quad.
 * Routes through td5_render_submit_translucent_hud (alpha_ref=1) to match orig
 * M2DX DXD3D::SetRenderState @ M2DX.dll 0x10001770 ALPHAREF=0/NOTEQUAL — orig
 * discards only fully-transparent pixels. The non-HUD TRANSLUCENT_LINEAR path
 * keeps its 0x80 cutoff for bilinear-fringe pruning on world props. */
static void hud_submit_quad(void *quad_data)
{
    td5_render_submit_translucent_hud((uint16_t *)quad_data);
}

/* Helper: build a warped 4-corner quad.
 *
 * Corner ordering MUST match td5_render_build_sprite_quad's slot mapping.
 * The render builder maps input slots to output verts as:
 *   dst->v0 = scr[0]   dst->v1 = scr[3]
 *   dst->v3 = scr[1]   dst->v2 = scr[2]
 * and the index buffer [0,1,2, 0,2,3] produces tris (v0,v1,v2) + (v0,v2,v3).
 * To get a consistent 4-corner quad, pass slots as TL, BL, BR, TR
 * (front-left, back-left, back-right, front-right in minimap terms).
 */
static void hud_build_quad_warped(void *dest, int tex_page,
                                   float tl_x, float tl_y,
                                   float bl_x, float bl_y,
                                   float br_x, float br_y,
                                   float tr_x, float tr_y,
                                   float u0, float v0, float u1, float v1,
                                   uint32_t color, float depth)
{
    struct {
        void     *dest;
        int       mode;
        float     scr_x[4];
        float     scr_y[4];
        float     depth_z[4];
        float     tex_u[4];
        float     tex_v[4];
        uint32_t  diffuse[4];
        int       texture_page;
        int       pad;
    } p;

    p.dest = dest;
    p.mode = 0;

    p.scr_x[0] = tl_x; p.scr_y[0] = tl_y; /* slot 0 → dst.v0 = TL */
    p.scr_x[1] = bl_x; p.scr_y[1] = bl_y; /* slot 1 → dst.v3 = BL */
    p.scr_x[2] = br_x; p.scr_y[2] = br_y; /* slot 2 → dst.v2 = BR */
    p.scr_x[3] = tr_x; p.scr_y[3] = tr_y; /* slot 3 → dst.v1 = TR */

    p.depth_z[0] = depth; p.depth_z[1] = depth;
    p.depth_z[2] = depth; p.depth_z[3] = depth;

    {
        int tw = 256, th = 256;
        td5_plat_render_get_texture_dims(tex_page, &tw, &th);
        u0 /= (float)tw; v0 /= (float)th;
        u1 /= (float)tw; v1 /= (float)th;
    }

    /* UV assignment mirrors hud_build_quad's axis-aligned slot pattern. */
    p.tex_u[0] = u0; p.tex_v[0] = v0;
    p.tex_u[1] = u0; p.tex_v[1] = v1;
    p.tex_u[2] = u1; p.tex_v[2] = v1;
    p.tex_u[3] = u1; p.tex_v[3] = v0;

    p.diffuse[0] = color; p.diffuse[1] = color;
    p.diffuse[2] = color; p.diffuse[3] = color;

    p.texture_page = tex_page;
    p.pad = 0;

    td5_render_build_sprite_quad((int *)&p);
}

/* Minimap span-type → right-edge vertex delta table.
 *
 * Layout at DAT_00473fd8 in TD5_d3d.exe is a SINGLE int32[8][2] table (8 rows
 * of 2 columns). The decomp reads column 0 via `*(int *)(&DAT_00473fd8 + t*8)`
 * for the near-span vertex-1 formula, and column 1 via
 * `*(int *)(&DAT_00473fdc + t*8)` for the far-span vertex-3 formula —
 * two columns of the same row. Types 0..7 are valid.
 * [CONFIRMED via memory_read @ 0x00473fd8..0x00474018]
 *
 *     type | col 0 | col 1
 *       0  |   0   |   0
 *       1  |   0   |   0
 *       2  |  -1   |   0
 *       3  |  -1   |   0
 *       4  |  -2   |   0
 *       5  |   0   |  -1
 *       6  |   0   |  -1
 *       7  |   0   |  -2
 */
static const int32_t s_minimap_vtx_delta_col0[8] = {
    0,  0, -1, -1, -2,  0,  0,  0
};
static const int32_t s_minimap_vtx_delta_col1[8] = {
    0,  0,  0,  0,  0, -1, -1, -2
};

/* Depth constant for HUD overlay quads.
 * Must be in [0,1] range for D3D11: the vertex shader applies saturate()
 * to the Z component, so values outside [0,1] get clamped to 1.0 (far
 * plane) and fail the LESS_EQUAL depth test against scene geometry.
 * Use values near 0 so HUD always passes depth test. */
#define HUD_DEPTH  0.0f
#define HUD_DEPTH2 0.0f
#define HUD_DEPTH3 0.0f
#define HUD_DEPTH4 0.0f

/* ========================================================================
 * Actor field accessors
 *
 * These read fields from the 0x388-byte actor structs. The offsets come
 * from the Ghidra decompilation of RenderRaceHudOverlays and friends.
 * ======================================================================== */

static inline void *actor_ptr(int slot)
{
    if (!g_actor_pool) {
        static uint8_t s_null_actor[TD5_ACTOR_STRIDE] = {0};
        return s_null_actor;
    }
    return (uint8_t *)g_actor_pool + slot * TD5_ACTOR_STRIDE;
}

static inline uint8_t actor_race_position(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->race_position; /* race position byte */
}

static inline uint8_t actor_gear(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->current_gear; /* current gear */
}

/* engine_speed_accum: smoothed RPM counter, drives the tachometer needle.
 * Original formula: (engine_speed * 0xA5A) / max_rpm + 0x400 */
static inline int32_t actor_engine_speed(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->engine_speed_accum; /* engine_speed_accum */
}

/* max_rpm from carparam+0x72: raw integer engine redline (e.g. 6000).
 * Used as the divisor in the needle formula — no fixed-point shift. */
static inline int16_t actor_max_rpm(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    void *tuning = ((const TD5_Actor *)a)->tuning_data_ptr;
    if (!tuning) return 6000;
    return *(int16_t *)((uint8_t *)tuning + 0x72);
}

/* [SHIFT TIMING 2026-08-05] Per-gear tuned shift RPM from carparam: the auto
 * box's upshift threshold (phys+0x3E+gear*2) and downshift threshold
 * (phys+0x4E+gear*2), matching td5_physics_auto_gear_select. Gear byte:
 * 2=1st .. 7=6th. Returns 0 when unavailable so callers fall back to the flat
 * %-of-redline model. */
static inline int32_t actor_gear_upshift_rpm(int slot, int gear)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    void *tuning = ((const TD5_Actor *)a)->tuning_data_ptr;
    if (!tuning || gear < 0 || gear > 8) return 0;
    return *(int16_t *)((uint8_t *)tuning + 0x3E + gear * 2);
}
static inline int32_t actor_gear_downshift_rpm(int slot, int gear)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    void *tuning = ((const TD5_Actor *)a)->tuning_data_ptr;
    if (!tuning || gear < 0 || gear > 8) return 0;
    return *(int16_t *)((uint8_t *)tuning + 0x4E + gear * 2);
}

static inline int16_t actor_span_index(int slot)
{
    /* track_state[0] at +0x80 is the actively-updated span index
     * (written by update_position_recursive in td5_track.c).
     * +0x82 is track_span_normalized which is NOT updated per-frame. */
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return *(int16_t *)(a + 0x80);
}

static inline int32_t actor_world_x(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->world_pos.x;
}

static inline int32_t actor_world_z(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->world_pos.z;
}

static inline int32_t actor_heading(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->euler_accum.yaw;
}

static inline uint16_t actor_lap_time(int slot, int lap_index)
{
    return (uint16_t)td5_game_get_race_timer(slot, lap_index);
}

/* Original BuildRaceHudMetricDigits @ 0x004397b0 case 0:
 *   gHudMetricValue = (uint)(*(ushort *)(actor + 0x344) >> 8);
 * actor+0x344 is pending_finish_timer (the P2P checkpoint countdown). */
static inline uint16_t actor_pending_finish_hi(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return (uint16_t)(TD5_ACTOR_AT(a)->pending_finish_timer >> 8);
}

static inline uint8_t actor_route_index(int slot)
{
    uint8_t *a = (uint8_t *)actor_ptr(slot);
    return TD5_ACTOR_AT(a)->slot_index;
}

/* ========================================================================
 * InitializeRaceHudFontGlyphAtlas (0x428240)
 *
 * Allocates the text quad buffer and glyph UV/size table. Loads the
 * "font" atlas entry and builds a 4x16 glyph grid.
 *
 * [ARCH-DIVERGENCE: glyph-strip font replaces original bitmap font; L5 sweep 2026-05-21]
 *   Original loaded the "font" atlas entry and built a 4x16 UV grid with
 *   constants (base_u+1.5, base_v+2.5, 10×16 stride, 8×12 glyph). Port
 *   keeps the same grid math, but adds: PNG-first asset path (re/assets),
 *   GDI-synthesized fallback for missing tpage5.dat, atlas entry lookup
 *   via td5_asset_find_atlas_entry. Glyph layout and 0x22/0x26 width
 *   overrides match orig.
 * ======================================================================== */

void td5_hud_init_font_atlas(void)
{
    s_text_quad_buf = (uint8_t *)td5_game_heap_alloc(TD5_HUD_TEXT_BUF_SIZE);
    s_glyph_table = (TD5_GlyphRecord *)td5_game_heap_alloc(TD5_HUD_GLYPH_TABLE_SIZE);

    TD5_AtlasEntry *font_entry = td5_asset_find_atlas_entry(NULL, "font");

    /* Store the texture page at the +0x400 BYTE offset of the table. In the
     * original this is: glyph_table_ptr[0x100] = texture_page_ptr (4-byte
     * pointers); the port stores the page index itself. See
     * hud_glyph_table_set_page for why this is not `((void **)table)[0x100]`. */
    hud_glyph_table_set_page(s_glyph_table, (int)font_entry->texture_page);

    /* Build 4x16 glyph grid */
    float base_u = (float)font_entry->atlas_x;
    float base_v = (float)font_entry->atlas_y;

    for (int row = 0; row < TD5_HUD_FONT_GRID_ROWS; row++) {
        for (int col = 0; col < TD5_HUD_FONT_GRID_COLS; col++) {
            int idx = row * TD5_HUD_FONT_GRID_COLS + col;
            s_glyph_table[idx].atlas_u = base_u + 1.5f + (float)col * 10.0f;
            s_glyph_table[idx].atlas_v = base_v + 2.5f + (float)row * 16.0f;
            s_glyph_table[idx].width   = 8.0f;
            s_glyph_table[idx].height  = 12.0f;
        }
    }

    /* Width overrides for narrow glyphs */
    /* Index 0x22 = glyph '"' -> 4px; 0xB6 and 0xE6 also 4px in extended table.
     * Since we only have 64 entries, these are at offset 0x22*4 = glyph 0x22. */
    if (0x22 < TD5_HUD_FONT_GLYPH_COUNT * 4) {
        /* Glyph table stores 4 floats per entry. The "width" overrides
         * reference into the raw float array at element index * 4 + 2. */
        float *raw = (float *)s_glyph_table;
        raw[0x22 * 4 + 2] = 4.0f;  /* glyph 0x22: narrow */
        raw[0x26 * 4 + 2] = 7.0f;  /* glyph 0x26: slightly narrow */
    }

    s_queued_glyph_count = 0;

    /* Generate synthetic font texture for the FONT static-atlas page (slot 5,
     * D3D page STATIC_ATLAS_BASE+5) using GDI.
     * Only runs when tpage5.dat is absent.  When the real runtime dump
     * is available (captured via dump_tpages or ASI mod), it contains
     * SPEEDOFONT, GEARNUMBERS, FONT, etc. and should be used as-is. */
    if (font_entry->texture_page > 0 &&
        !td5_asset_static_tpage_is_real(
            td5_asset_static_page_to_slot((int)font_entry->texture_page))) {
        /* 256x256 BGRA = 256 KB; static to avoid stack overflow.
         * Atlas pages are 256x256 (confirmed by UV scale = 1/256 for both axes).
         * Pre-fill with tpage5.dat so NUMBERS/GEARNUMBERS/etc. art is preserved;
         * the GDI synthesis only overwrites the FONT columns (x >= atlas_x). */
        static uint8_t s_font_page_buf[256 * 256 * 4];
        {
            int tpage_slot = td5_asset_static_page_to_slot((int)font_entry->texture_page);
            int loaded = 0;

            /* Try PNG from re/assets first */
            {
                char png_path[128];
                void *png_pixels = NULL;
                int pw = 0, ph = 0;
                snprintf(png_path, sizeof(png_path),
                         "re/assets/static/tpage%d.png", tpage_slot);
                if (td5_asset_decode_png_rgba32(png_path, &png_pixels, &pw, &ph)
                    && pw == 256 && ph == 256) {
                    memcpy(s_font_page_buf, png_pixels, 256 * 256 * 4);
                    free(png_pixels);
                    loaded = 1;
                } else if (png_pixels) {
                    free(png_pixels);
                }
            }

            /* Fallback: raw .dat BGRA */
            if (!loaded) {
                char tpage_path[128];
                snprintf(tpage_path, sizeof(tpage_path),
                         "re/assets/static/tpage%d.dat", tpage_slot);
                FILE *tf = td5_mods_fopen(tpage_path, "rb");   /* [round F FF] */
                if (tf) {
                    fread(s_font_page_buf, 1, sizeof(s_font_page_buf), tf);
                    fclose(tf);
                } else {
                    memset(s_font_page_buf, 0, sizeof(s_font_page_buf));
                }
            }
        }

        /* Character rendered for each glyph index (4 rows x 16 cols = 64):
         *   row 0 (0x00-0x0F): A-P
         *   row 1 (0x10-0x1F): Q-Z then space (0x1A-0x1F unmapped)
         *   row 2 (0x20-0x2F): !"#$%&'()*+,-./0
         *   row 3 (0x30-0x3F): 1-9:; then space (0x3C-0x3F unmapped) */
        static const char k_glyph_chars[64] = {
            'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O','P',
            'Q','R','S','T','U','V','W','X','Y','Z',' ',' ',' ',' ',' ',' ',
            '!','"','#','$','%','&','\'','(',')','*','+',',','-','.','/','0',
            '1','2','3','4','5','6','7','8','9',':',' ',' ',' ',' ',' ',' '
        };

        /* The font region occupies rows atlas_y..atlas_y+63 in the full page.
         * We render into a 256x64 DIB (top-down) and blit into s_font_page_buf. */
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = 256;
        bmi.bmiHeader.biHeight      = -64; /* negative = top-down */
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void *dib_bits = NULL;
        HDC hdc_mem = CreateCompatibleDC(NULL);
        HBITMAP hbmp = CreateDIBSection(hdc_mem, &bmi, DIB_RGB_COLORS,
                                        &dib_bits, NULL, 0);

        if (hbmp && dib_bits) {
            HBITMAP old_bmp = (HBITMAP)SelectObject(hdc_mem, hbmp);
            HFONT hfont = (HFONT)GetStockObject(SYSTEM_FIXED_FONT);
            HFONT old_font = (HFONT)SelectObject(hdc_mem, hfont);

            RECT fill_rc = {0, 0, 256, 64};
            FillRect(hdc_mem, &fill_rc,
                     (HBRUSH)GetStockObject(BLACK_BRUSH));

            SetBkMode(hdc_mem, OPAQUE);
            SetBkColor(hdc_mem, RGB(0, 0, 0));
            SetTextColor(hdc_mem, RGB(255, 255, 255));

            int ax = font_entry->atlas_x; /* 96 */
            /* atlas_y offset is applied when copying into s_font_page_buf */

            for (int gi = 0; gi < TD5_HUD_FONT_GLYPH_COUNT; gi++) {
                char c = k_glyph_chars[gi];
                if (c == ' ') continue;
                int col = gi % TD5_HUD_FONT_GRID_COLS;
                int row = gi / TD5_HUD_FONT_GRID_COLS;
                /* Pixel position in the DIB: column stride=10, row stride=16.
                 * +1/+2 match the 1.5/2.5 sub-pixel offsets in the glyph table. */
                int px = ax + col * 10 + 1;
                int py = row * 16 + 2;
                TextOutA(hdc_mem, px, py, &c, 1);
            }

            GdiFlush();

            /* Convert DIB pixels (BGRX) to BGRA with luminance alpha.
             * White GDI text -> full alpha; black background -> transparent.
             * Only overwrite columns >= atlas_x so NUMBERS/GEARNUMBERS
             * data from tpage.dat (at x=0..95) is preserved. */
            const uint8_t *src = (const uint8_t *)dib_bits;
            int ay = font_entry->atlas_y; /* 192 */
            int font_x_start = font_entry->atlas_x; /* 96 */
            for (int y = 0; y < 64; y++) {
                for (int x = font_x_start; x < 256; x++) {
                    int si = (y * 256 + x) * 4;
                    uint8_t b = src[si + 0];
                    uint8_t g_ch = src[si + 1];
                    uint8_t r = src[si + 2];
                    uint8_t alpha = (uint8_t)((r * 77u + g_ch * 150u + b * 29u) >> 8);
                    int di = ((ay + y) * 256 + x) * 4;
                    s_font_page_buf[di + 0] = 0xFF; /* B */
                    s_font_page_buf[di + 1] = 0xFF; /* G */
                    s_font_page_buf[di + 2] = 0xFF; /* R */
                    s_font_page_buf[di + 3] = alpha; /* A */
                }
            }

            SelectObject(hdc_mem, old_font);
            SelectObject(hdc_mem, old_bmp);
            DeleteObject(hbmp);
        }
        DeleteDC(hdc_mem);

        /* SPEEDOFONT: digits 0-9 at atlas (96,160) 160×32 — 16px wide × 32px tall each.
         * Speed digit UVs are selected as: u = atlas_x + digit * 16. */
        {
            TD5_AtlasEntry *sf_entry = td5_asset_find_atlas_entry(NULL, "SPEEDOFONT");
            if (sf_entry && sf_entry->width > 0) {
                BITMAPINFO sf_bmi;
                memset(&sf_bmi, 0, sizeof(sf_bmi));
                sf_bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                sf_bmi.bmiHeader.biWidth       = 160;
                sf_bmi.bmiHeader.biHeight      = -32;
                sf_bmi.bmiHeader.biPlanes      = 1;
                sf_bmi.bmiHeader.biBitCount    = 32;
                sf_bmi.bmiHeader.biCompression = BI_RGB;
                void *sf_bits = NULL;
                HDC   sf_hdc  = CreateCompatibleDC(NULL);
                HBITMAP sf_bmp = CreateDIBSection(sf_hdc, &sf_bmi, DIB_RGB_COLORS,
                                                  &sf_bits, NULL, 0);
                if (sf_bmp && sf_bits) {
                    HBITMAP sf_old = (HBITMAP)SelectObject(sf_hdc, sf_bmp);
                    RECT sf_rc = {0, 0, 160, 32};
                    FillRect(sf_hdc, &sf_rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    /* Bold proportional font scaled to fit 16×32 cells */
                    HFONT sf_font = CreateFontA(-22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                        NONANTIALIASED_QUALITY, FIXED_PITCH | FF_DONTCARE, "Courier New");
                    if (!sf_font) sf_font = (HFONT)GetStockObject(ANSI_FIXED_FONT);
                    HFONT sf_oldf = (HFONT)SelectObject(sf_hdc, sf_font);
                    SetBkMode(sf_hdc, TRANSPARENT);
                    SetTextColor(sf_hdc, RGB(255, 255, 255));
                    for (int d = 0; d < 10; d++) {
                        char ch[2] = {(char)('0' + d), '\0'};
                        TextOutA(sf_hdc, d * 16 + 2, 4, ch, 1);
                    }
                    GdiFlush();
                    SelectObject(sf_hdc, sf_oldf);
                    DeleteObject(sf_font);
                    const uint8_t *sf_src = (const uint8_t *)sf_bits;
                    int sf_ay = sf_entry->atlas_y;
                    int sf_ax = sf_entry->atlas_x;
                    for (int ry = 0; ry < 32; ry++) {
                        for (int rx2 = 0; rx2 < 160; rx2++) {
                            int si = (ry * 160 + rx2) * 4;
                            uint8_t b = sf_src[si], g = sf_src[si+1], r = sf_src[si+2];
                            uint8_t al = (uint8_t)((r*77u + g*150u + b*29u) >> 8);
                            int di = ((sf_ay + ry) * 256 + sf_ax + rx2) * 4;
                            s_font_page_buf[di+0] = 0xFF;
                            s_font_page_buf[di+1] = 0xFF;
                            s_font_page_buf[di+2] = 0xFF;
                            s_font_page_buf[di+3] = al;
                        }
                    }
                    SelectObject(sf_hdc, sf_old);
                    DeleteObject(sf_bmp);
                }
                DeleteDC(sf_hdc);
            }
        }

        /* GEARNUMBERS: labels R,N,1-6 at atlas (128,128) 128×16 — 16px per slot.
         * Real game atlas order matches gear byte: 0=R, 1=N, 2=1, 3=2, ...
         * Gear UV: u = atlas_x + gear_byte * 16. */
        {
            TD5_AtlasEntry *gn_entry = td5_asset_find_atlas_entry(NULL, "GEARNUMBERS");
            if (gn_entry && gn_entry->width > 0) {
                static const char k_gear_chars[8] = {'R','N','1','2','3','4','5','6'};
                BITMAPINFO gn_bmi;
                memset(&gn_bmi, 0, sizeof(gn_bmi));
                gn_bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                gn_bmi.bmiHeader.biWidth       = 128;
                gn_bmi.bmiHeader.biHeight      = -16;
                gn_bmi.bmiHeader.biPlanes      = 1;
                gn_bmi.bmiHeader.biBitCount    = 32;
                gn_bmi.bmiHeader.biCompression = BI_RGB;
                void *gn_bits = NULL;
                HDC   gn_hdc  = CreateCompatibleDC(NULL);
                HBITMAP gn_bmp = CreateDIBSection(gn_hdc, &gn_bmi, DIB_RGB_COLORS,
                                                  &gn_bits, NULL, 0);
                if (gn_bmp && gn_bits) {
                    HBITMAP gn_old = (HBITMAP)SelectObject(gn_hdc, gn_bmp);
                    RECT gn_rc = {0, 0, 128, 16};
                    FillRect(gn_hdc, &gn_rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    HFONT gn_font = (HFONT)GetStockObject(SYSTEM_FIXED_FONT);
                    HFONT gn_oldf = (HFONT)SelectObject(gn_hdc, gn_font);
                    SetBkMode(gn_hdc, TRANSPARENT);
                    SetTextColor(gn_hdc, RGB(255, 255, 255));
                    for (int gi = 0; gi < 8; gi++) {
                        if (k_gear_chars[gi] == ' ') continue;
                        char ch[2] = {k_gear_chars[gi], '\0'};
                        TextOutA(gn_hdc, gi * 16 + 4, 2, ch, 1);
                    }
                    GdiFlush();
                    SelectObject(gn_hdc, gn_oldf);
                    const uint8_t *gn_src = (const uint8_t *)gn_bits;
                    int gn_ay = gn_entry->atlas_y;
                    int gn_ax = gn_entry->atlas_x;
                    for (int gy = 0; gy < 16; gy++) {
                        for (int gx = 0; gx < 128; gx++) {
                            int si = (gy * 128 + gx) * 4;
                            uint8_t b = gn_src[si], g = gn_src[si+1], r = gn_src[si+2];
                            uint8_t al = (uint8_t)((r*77u + g*150u + b*29u) >> 8);
                            int di = ((gn_ay + gy) * 256 + gn_ax + gx) * 4;
                            s_font_page_buf[di+0] = 0xFF;
                            s_font_page_buf[di+1] = 0xFF;
                            s_font_page_buf[di+2] = 0xFF;
                            s_font_page_buf[di+3] = al;
                        }
                    }
                    SelectObject(gn_hdc, gn_old);
                    DeleteObject(gn_bmp);
                }
                DeleteDC(gn_hdc);
            }
        }

        td5_plat_render_upload_texture(font_entry->texture_page,
                                       s_font_page_buf, 256, 256, 2);
    }

    /* Generate synthetic speedometer dial for the SPEEDO static-atlas page
     * (slot 4, D3D page STATIC_ATLAS_BASE+4) using GDI.
     * tpage4.dat is assembled at runtime by the original engine
     * (UploadRaceTexturePage @ 0x40B590) and has no on-disk .dat file.
     * We draw a simple circular gauge (96×96) into the 256×256 BGRA32 page
     * at the SPEEDO atlas offset (atlas_x=0, atlas_y=0).
     *
     * Angle convention (screen coords, Y down): θ=0 → right, increases CW.
     * Scale: 0-120 mph, 240° sweep.  Start: 150° (8 o'clock), mid: 270°
     * (12 o'clock) at 60 mph, end: 390°=30° (2 o'clock) at 120 mph. */
    {
        TD5_AtlasEntry *speedo_entry = td5_asset_find_atlas_entry(NULL, "SPEEDO");
        if (speedo_entry && speedo_entry->texture_page > 0 &&
            !td5_asset_static_tpage_is_real(
                td5_asset_static_page_to_slot((int)speedo_entry->texture_page))) {
            /* Only generate synthetic speedo dial when tpage4.dat is missing.
             * When the real dump texture exists, use it as-is. */
            static uint8_t s_speedo_page_buf[256 * 256 * 4];
            memset(s_speedo_page_buf, 0, sizeof(s_speedo_page_buf));

            BITMAPINFO sp_bmi;
            memset(&sp_bmi, 0, sizeof(sp_bmi));
            sp_bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            sp_bmi.bmiHeader.biWidth       = 96;
            sp_bmi.bmiHeader.biHeight      = -96; /* top-down */
            sp_bmi.bmiHeader.biPlanes      = 1;
            sp_bmi.bmiHeader.biBitCount    = 32;
            sp_bmi.bmiHeader.biCompression = BI_RGB;

            void *sp_dib = NULL;
            HDC   sp_hdc = CreateCompatibleDC(NULL);
            HBITMAP sp_bmp = CreateDIBSection(sp_hdc, &sp_bmi, DIB_RGB_COLORS,
                                              &sp_dib, NULL, 0);
            if (sp_bmp && sp_dib) {
                HBITMAP sp_old = (HBITMAP)SelectObject(sp_hdc, sp_bmp);

                /* Fill background with magenta key → becomes alpha=0 */
                HBRUSH sp_key = CreateSolidBrush(RGB(255, 0, 255));
                RECT sp_rc = {0, 0, 96, 96};
                FillRect(sp_hdc, &sp_rc, sp_key);
                DeleteObject(sp_key);

                /* Filled dark circle: dial face */
                HBRUSH sp_face  = CreateSolidBrush(RGB(25, 25, 30));
                HPEN   sp_null  = (HPEN)GetStockObject(NULL_PEN);
                HPEN   sp_opold = (HPEN)SelectObject(sp_hdc, sp_null);
                HBRUSH sp_obold = (HBRUSH)SelectObject(sp_hdc, sp_face);
                Ellipse(sp_hdc, 1, 1, 95, 95);

                /* White outer ring */
                HPEN sp_ring = CreatePen(PS_SOLID, 2, RGB(200, 200, 210));
                SelectObject(sp_hdc, sp_ring);
                SelectObject(sp_hdc, (HBRUSH)GetStockObject(NULL_BRUSH));
                Ellipse(sp_hdc, 2, 2, 94, 94);

                /* Tick marks: 0,10,20,...,120 mph (13 positions) */
                HPEN sp_maj = CreatePen(PS_SOLID, 2, RGB(220, 220, 220));
                HPEN sp_min = CreatePen(PS_SOLID, 1, RGB(150, 150, 150));
                int sp_cx = 48, sp_cy = 48;
                for (int ti = 0; ti <= 12; ti++) {
                    double speed_v   = ti * 10.0;
                    double angle_deg = 150.0 + (speed_v / 120.0) * 240.0;
                    double angle_rad = angle_deg * 3.14159265358979 / 180.0;
                    double ca = cos(angle_rad);
                    double sa = sin(angle_rad);
                    int is_major = (ti % 2 == 0); /* every 20 mph */
                    int r_in  = is_major ? 35 : 40;
                    int r_out = 43;
                    SelectObject(sp_hdc, is_major ? sp_maj : sp_min);
                    MoveToEx(sp_hdc,
                             sp_cx + (int)(r_out * ca),
                             sp_cy + (int)(r_out * sa), NULL);
                    LineTo(sp_hdc,
                           sp_cx + (int)(r_in  * ca),
                           sp_cy + (int)(r_in  * sa));
                }

                /* Center pivot dot */
                HBRUSH sp_piv = CreateSolidBrush(RGB(180, 180, 180));
                SelectObject(sp_hdc, sp_null);
                SelectObject(sp_hdc, sp_piv);
                Ellipse(sp_hdc, sp_cx - 4, sp_cy - 4, sp_cx + 5, sp_cy + 5);

                GdiFlush();
                SelectObject(sp_hdc, sp_opold);
                SelectObject(sp_hdc, sp_obold);
                DeleteObject(sp_face);
                DeleteObject(sp_ring);
                DeleteObject(sp_maj);
                DeleteObject(sp_min);
                DeleteObject(sp_piv);

                /* Convert 96×96 BGRX → BGRA32 in s_speedo_page_buf at (0,0).
                 * Magenta key (R=255,G=0,B=255) → alpha=0 (transparent). */
                const uint8_t *sp_src = (const uint8_t *)sp_dib;
                for (int ry = 0; ry < 96; ry++) {
                    for (int rx = 0; rx < 96; rx++) {
                        int si = (ry * 96 + rx) * 4;
                        uint8_t pb = sp_src[si + 0];
                        uint8_t pg = sp_src[si + 1];
                        uint8_t pr = sp_src[si + 2];
                        uint8_t pa = (pr == 255 && pg == 0 && pb == 255) ? 0 : 255;
                        int di = (ry * 256 + rx) * 4;
                        s_speedo_page_buf[di + 0] = pb;
                        s_speedo_page_buf[di + 1] = pg;
                        s_speedo_page_buf[di + 2] = pr;
                        s_speedo_page_buf[di + 3] = pa;
                    }
                }

                SelectObject(sp_hdc, sp_old);
                DeleteObject(sp_bmp);
            }
            DeleteDC(sp_hdc);

            td5_plat_render_upload_texture(speedo_entry->texture_page,
                                           s_speedo_page_buf, 256, 256, 2);
        }
    }

    /* Upload 1x1 white texture for solid-color overlays (pause dimmer) */
    if (!s_hud_white_tex_uploaded) {
        static const uint32_t k_white = 0xFFFFFFFF;
        s_hud_white_tex_uploaded = td5_plat_render_upload_texture(
            HUD_WHITE_TEX_PAGE, &k_white, 1, 1, 2);
    }
}

/* ========================================================================
 * Draw the pause menu overlay (BLACKBOX panel, selbox, sliders, text).
 * No full-screen dimmer — original uses only the BLACKBOX panel (0x43C1E2).
 * ======================================================================== */

void td5_hud_draw_pause_overlay(void)
{
    int i;

    /* No full-screen dimmer — original only uses the BLACKBOX panel (0x43C1E2).
     * Submit pre-built pause menu panel, selection, sliders, and text. */
    for (i = 0; i < s_pause_quad_count && i < TD5_HUD_PAUSE_MAX_QUADS; i++) {
        hud_submit_quad(s_pause_quad_buf + i * 0xB8);
    }

    /* [SMALL-FONT TTF SWAP 2026-06-05] Native TTF path: render the pause-menu
     * text in the SAME face as the frontend menu / buttons / small font (menu.ttf),
     * instead of the pause-font SDF / PAUSETXT bitmap, so the in-race pause menu
     * matches the rest of the UI. The pause panel is drawn at a FIXED pixel size
     * centred on screen (cx/cy, no sx/sy), so glyphs are naturally square — no
     * aspect stretch and no 4:3 lock needed here (unlike the frontend). Advances
     * come straight from the TTF so the row self-sizes; centred rows (alignment 2)
     * use those same advances. Tunable: PAUSE_TTF_CAP (cap px in the 16px row) /
     * PAUSE_TTF_BASELINE (px from the row top down to the baseline). Falls through
     * to the SDF/bitmap path below when no TTF is loaded. */
    if (s_pause_vui_line_count > 0 && td5_font_ready()) {
        /* Vertical: the SELBOX highlight for cursor row c spans [base_y+c*16,
         * +16] while that row's text line sits at L->y = base_y-3+c*16, so the
         * selbox CENTRE is at L->y + 11. Put the cap centre there:
         *   cap_centre = baseline - CAP/2 = L->y + BASELINE - CAP/2 == L->y + 11
         *   => BASELINE = 11 + CAP/2  (= 17 for CAP 12). */
        /* [HUD high-DPI 2026-06-14] Scale cap + offsets by the same screen scale
         * the panel/selbox were rebuilt with, so the text grows with the panel
         * and stays centred on each (scaled) selbox row. ps==1.0 => old layout. */
        float ps = hud_pause_scale();
        const float PAUSE_TTF_CAP      = 12.0f * ps;
        const float PAUSE_TTF_BASELINE = 17.0f * ps;   /* 11 + CAP/2; centres caps on the selbox */
        const float PAUSE_TTF_TRACK    = 0.0f;
        float cx, cy;
        hud_screen_center(&cx, &cy);
        static int s_logged_pause_ttf = 0;
        if (!s_logged_pause_ttf) {
            s_logged_pause_ttf = 1;
            TD5_LOG_I(LOG_TAG, "pause menu: native TTF active (cap=%.1f baseline=%.1f ps=%.2f)",
                      (double)PAUSE_TTF_CAP, (double)PAUSE_TTF_BASELINE, (double)ps);
        }
        /* pass 1: rasterise every glyph into the shared atlas, then ONE GPU upload */
        for (int li = 0; li < s_pause_vui_line_count; li++) {
            const char *s = s_pause_vui_lines[li].s;
            for (int c = 0; s[c]; c++) { td5_glyph g; td5_font_get((unsigned char)s[c], PAUSE_TTF_CAP, &g); }
        }
        td5_font_flush_uploads();
        /* pass 2: lay out + draw (cache hits) */
        for (int li = 0; li < s_pause_vui_line_count; li++) {
            PauseTextLine *L = &s_pause_vui_lines[li];
            const char *s = L->s;
            float total_w = 0.0f;
            for (int c = 0; s[c]; c++)
                total_w += td5_font_advance((unsigned char)s[c], PAUSE_TTF_CAP) + PAUSE_TTF_TRACK;
            float start_x  = (L->alignment == 2) ? -(total_w * 0.5f)
                                                 : ((4.0f - s_pause_half_width) * ps);
            float baseline = cy + L->y * ps + PAUSE_TTF_BASELINE;
            float curx     = cx + start_x;
            for (int c = 0; s[c]; c++) {
                td5_glyph g; td5_font_get((unsigned char)s[c], PAUSE_TTF_CAP, &g);
                if (g.valid && g.w > 0.0f) {
                    /* Snap the glyph quad to the pixel grid. The pause panel is
                     * fixed-pixel-size, so glyphs are rasterised small (~12px); at
                     * that size, fractional positions + linear sampling read soft.
                     * Integer-aligning the top-left (w/h are already integer raster
                     * dims) makes texels map 1:1 to pixels => crisp edges. */
                    float gx = (float)(int)(curx + g.xoff + 0.5f);
                    float gy = (float)(int)(baseline + g.yoff + 0.5f);
                    td5_vui_quad(gx, gy, g.w, g.h,
                                 0xFFFFFFFFu, g.page, g.u0, g.v0, g.u1, g.v1);
                }
                curx += g.advance + PAUSE_TTF_TRACK;
            }
        }
        return;
    }

    /* VectorUI: render the menu text crisply via the pause-font SDF (the glyph
     * quads were NOT baked above). Mirrors the original PAUSETXT layout exactly
     * (alignment, glyph_w = width*2/3, +2 spacing, char-code -> 16x16 cell UV). */
    if (g_td5.ini.vector_ui && td5_vui_pausefont_page() >= 0 && s_pause_vui_line_count > 0) {
        int page = td5_vui_pausefont_page();
        float cx, cy;
        hud_screen_center(&cx, &cy);
        float ps = hud_pause_scale();   /* [HUD high-DPI 2026-06-14] scale to match panel */
        const float INV = 1.0f / 256.0f;          /* pause SDF page is 256x256 */
        for (int li = 0; li < s_pause_vui_line_count; li++) {
            PauseTextLine *L = &s_pause_vui_lines[li];
            int len = (int)strlen(L->s);
            float start_x;
            if (L->alignment == 2) {
                float total_w = 0.0f;
                for (int c = 0; c < len; c++) {
                    uint8_t ch = (uint8_t)L->s[c];
                    total_w += (float)(((g_pause_glyph_widths[ch] * 2) / 3) + 2);
                }
                start_x = -(total_w * 0.5f) * ps;
            } else {
                start_x = (4.0f - s_pause_half_width) * ps;
            }
            float curx = start_x;
            for (int c = 0; c < len; c++) {
                uint8_t ch = (uint8_t)L->s[c];
                int glyph_w = (g_pause_glyph_widths[ch] * 2) / 3;
                float gu = (float)(ch & 0x0F) * 16.0f;
                float gv = (float)(ch >> 4)   * 16.0f;
                float u0 = (gu + 0.5f) * INV,                 v0 = (gv + 0.5f)  * INV;
                float u1 = (gu + 0.5f + (float)(glyph_w - 1)) * INV, v1 = (gv + 16.5f) * INV;
                td5_vui_msdf_quad(cx + curx + 0.5f * ps, cy + L->y * ps + 0.5f * ps,
                                  (float)(glyph_w - 1) * ps, 15.5f * ps,
                                  0xFFFFFFFFu, page, u0, v0, u1, v1);
                curx += (float)(glyph_w + 2) * ps;
            }
        }
    }
}

/* ========================================================================
 * [S27 2026-06-05] Controller-disconnect modal (per split-screen viewport)
 *
 * Draws a semi-transparent dimmer + a centered "reconnect" message over the
 * viewport of each player whose controller has dropped, scoped to that player's
 * pane. s_view_layout[v] holds the pixel-space rect; viewport v == player v ==
 * device slot v (per td5_game_init_viewport_layout), so g_actor_slot_map[v]
 * gives the player whose disconnect state we check. No-op unless a controller is
 * currently missing. SOURCE-PORT FEATURE — no original equivalent.
 *
 * Uses the immediate-mode VectorUI primitives: td5_vui_quad self-blends via the
 * HUD translucent preset (so a low-alpha fill is genuinely see-through), and
 * td5_vui_text_centered is crisp MSDF text. Both fall back to the bitmap path
 * when VectorUI is disabled, so this needs no quad pre-bake.
 * ======================================================================== */
/* ========================================================================
 * [#9 MP CAR LABELS 2026-06-15] Floating name labels over the OTHER players'
 * cars, drawn per split-screen pane. SOURCE-PORT FEATURE.
 *
 * Each label is a world-space billboard anchored above the target car's roof,
 * projected to screen through THAT pane's camera (the same renderer transform
 * pipeline the VFX particles / wanted-damage indicator use:
 * td5_camera_get_basis -> td5_render_load_rotation + load_translation(0) ->
 * td5_render_transform_and_project of the world point). The label shrinks with
 * camera distance and disappears past a cutoff so far cars don't clutter.
 *
 * The renderer's projection is per-PANE: td5_render_configure_projection sets
 * the focal length + a pane-LOCAL screen centre, and the per-view render pass
 * used a hardware viewport offset to place those local coords on screen. By HUD
 * time the viewport is reset to full-screen, so projected coords come back
 * pane-local (0..pane_w / 0..pane_h) and we add the pane's screen offset
 * (vp_int_left/top) to land them in the full render target.
 *
 * Camera funcs come from td5_camera.h (included at the top); the render/
 * transform funcs come from td5_render.h.
 * ======================================================================== */

/* [#23 MP LABEL DISTANCE 2026-06-19] World-unit thresholds for the floating
 * other-player labels, env-tunable so they can be seen from further away and
 * reach full size sooner. TD5RE_MP_LABEL_NEAR = full-size plateau out to this
 * distance; _FAR = distance at which the linear shrink hits its floor; _CUT =
 * drop the label entirely past this. <=0 / unset -> the (widened) default. */
static float hud_mp_label_dist(const char *env, float def)
{
    const char *e = getenv(env);
    if (!e || !e[0]) return def;
    float v = (float)atof(e);
    return (v > 0.0f) ? v : def;
}

static void hud_draw_mp_car_labels(void)
{
    int views = s_view_count;
    if (!hud_mp_car_labels_on()) return;
    /* [COP CHASE 2026-06-27] No floating player-name labels in cop chase — user:
     * "the labels of other players should not be visible in this gamemode". The
     * mode is about hunting suspects, not coordinating with named teammates, so
     * the name plates over other cars are suppressed here (port-only feature;
     * see hud_draw_mp_car_labels history). */
    if (g_td5.wanted_mode_enabled) return;
    if (!s_hud_id_active) return;            /* MP identities not set -> off */
    if (views < 2) return;                   /* only meaningful when split */
    /* Multiple humans share the screen (split). network_active single-pane
     * netplay has only one local human per machine, so there is no "other
     * player's car in my pane" to label there. */
    if (g_td5.num_human_players < 2) return;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    /* Sub-tick position interpolation, matching the rendered car body
     * (td5_render.c: world_pos + linear_velocity * g_subTickFraction). */
    float frac = g_subTickFraction;
    if (frac < 0.0f) frac = 0.0f; else if (frac > 1.0f) frac = 1.0f;

    const float FP = 1.0f / 256.0f;          /* 24.8 fixed -> world units */

    /* [#MP LABEL BELOW WHEELS 2026-06-24] Anchor the label BELOW the wheels
     * instead of over the roof, so it never blocks the driver's view of the road
     * ahead. World is Y-DOWN (td5_render.c: +Y world pushes a car DOWN toward the
     * ground), so ADDING to world-Y drops the anchor below the car body. The drop
     * (DROP_WS, world units) is cached below alongside NEAR_D/FAR_D/CUT_D and is
     * env-tunable (TD5RE_MP_LABEL_DROP) so it can be dialled to "just below the
     * wheels" without a rebuild. */

    /* Distance shrink / cutoff, expressed in view-space depth (= 1/rhw, the
     * camera->point distance along the view axis, world units). NEAR_D and far
     * are tuned for the chase camera: full size up close, shrinking linearly to
     * the floor scale by FAR_D, and skipped entirely past CUT_D. */
    /* [#23 2026-06-19] Widened from 2500/22000/30000 so other players' labels
     * appear from further away and stay full size sooner (env-overridable). */
    static float NEAR_D = -1.0f, FAR_D = -1.0f, CUT_D = -1.0f, DROP_WS = -1.0f;
    if (NEAR_D < 0.0f) {
        NEAR_D = hud_mp_label_dist("TD5RE_MP_LABEL_NEAR",  6000.0f);  /* full-size plateau */
        FAR_D  = hud_mp_label_dist("TD5RE_MP_LABEL_FAR",  22000.0f);  /* shrink-floor distance */
        CUT_D  = hud_mp_label_dist("TD5RE_MP_LABEL_CUT",  30000.0f);  /* hard cutoff (now true XZ dist) */
        DROP_WS = hud_mp_label_dist("TD5RE_MP_LABEL_DROP", 250.0f);   /* below-wheels anchor drop */
    }
    const float SCALE_NEAR = 1.0f;           /* multiplier on the base text scale */
    const float SCALE_FAR  = 0.35f;

    for (int v = 0; v < views; v++) {
        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float L = vl->vp_int_left,  T = vl->vp_int_top;
        float R = vl->vp_int_right, B = vl->vp_int_bottom;
        float pane_w = R - L, pane_h = B - T;
        int owner = g_actor_slot_map[v];
        if (pane_w < 2.0f || pane_h < 2.0f) continue;

        /* Re-establish pane v's camera + projection (idempotent for the default
         * new pipeline: it rebuilds from the cached pose at the current
         * sub-tick fraction, reproducing exactly the camera that rendered this
         * pane). */
        td5_camera_apply_view(v);
        td5_render_configure_projection((int)(pane_w + 0.5f), (int)(pane_h + 0.5f));

        TD5_Mat3x3 cam_rot;
        td5_camera_get_basis(&cam_rot.m[0], &cam_rot.m[3], &cam_rot.m[6]);
        TD5_Vec3f zero_pos = { 0.0f, 0.0f, 0.0f };
        td5_render_push_transform();
        td5_render_load_rotation(&cam_rot);
        td5_render_load_translation(&zero_pos);  /* m[9..11] = basis*(-camPos) */

        /* [#7 LABEL EVERY PLAYER 2026-06-15] Label every OTHER human player's car
         * in this pane. The previous version iterated the VIEWPORTS (u<views) and
         * labelled each pane's owner — so it only ever drew a car that was itself
         * a pane owner, AND under the #6 MP position-select remap (viewport ->
         * arbitrary actor slot, td5_frontend_mp_view_actor_slot) two panes could
         * resolve to the same slot / a human's slot might not be any pane's owner,
         * leaving only player 1's label on screen. Iterate the RACER SLOTS instead
         * and gate on the per-slot MP identity: td5_hud_set_player_identity stamps a
         * non-zero accent (| 0xFF000000) for exactly the human slots (0..humans-1)
         * and leaves AI/unused slots at 0, so s_hud_id_accent[slot]!=0 is a clean
         * "this slot is a human player" test. Result: every human's car is labelled
         * in every pane it's visible in, regardless of the viewport<->slot mapping.
         * Skip the pane owner (never label your own car). */
        for (int slot = 0; slot < TD5_MAX_RACER_SLOTS; slot++) {
            if (slot == owner) continue;     /* never label your own car */
            if (!s_hud_id_accent[slot]) continue;  /* not a human MP identity */

            uint8_t *a = (uint8_t *)actor_ptr(slot);
            int32_t vx = TD5_ACTOR_AT(a)->linear_velocity_x;   /* linear_velocity_x */
            int32_t vz = TD5_ACTOR_AT(a)->linear_velocity_z;   /* linear_velocity_z */
            float wx = ((float)actor_world_x(slot) + (float)vx * frac) * FP;
            float wy = ((float)(TD5_ACTOR_AT(a)->world_pos.y) + DROP_WS) * FP; /* below wheels, Y down = +Y */
            float wz = ((float)actor_world_z(slot) + (float)vz * frac) * FP;

            float sx, sy, sz, rhw;
            if (!td5_render_transform_and_project(wx, wy, wz, &sx, &sy, &sz, &rhw))
                continue;                    /* behind the near plane */
            if (rhw <= 0.0f) continue;
            /* [#R7 2026-06-19] Use the TRUE camera->car XZ distance, not the
             * view-space depth (1/rhw). Depth underestimates distance for an
             * off-axis car (a car far to the side reads "near"), which is why a
             * far player's label kept popping in at certain camera angles. The
             * true distance is angle-independent. g_camWorldPos[v] is the raw
             * 24.8 camera world position for this pane; FP scales to world units
             * to match NEAR_D/FAR_D/CUT_D. */
            int64_t dcx = (int64_t)actor_world_x(slot) - (int64_t)g_camWorldPos[v][0];
            int64_t dcz = (int64_t)actor_world_z(slot) - (int64_t)g_camWorldPos[v][2];
            float dist = sqrtf((float)(dcx * dcx + dcz * dcz)) * FP;
            if (dist > CUT_D) continue;      /* too far -> no label */

            /* Normalised 0..1 between NEAR_D (closest, t=0) and FAR_D (farthest,
             * t=1); the SAME near/far cutoffs feed both ramps below. */
            float t = (dist - NEAR_D) / (FAR_D - NEAR_D);
            if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;

            /* Pane-local -> full render-target coords. */
            float fx = L + sx;
            float fy = T + sy;

            float ts;
            if (hud_mp_label_scale_on()) {
                /* [#4 LINEAR MP LABEL SCALE 2026-06-16] Grow the label LINEARLY with
                 * proximity: full size when near, ~nothing when far. "Full" is the
                 * exact size of the player's OWN bottom-of-pane name plate
                 * (td5_hud_draw_player_id_overlays: ts = (w/640)*0.95, clamp 0.40..1.2)
                 * so a car right next to you reads at the same size as your own plate.
                 * Linear in distance: ts = full * (1 - t), so t=0 (near) -> full and
                 * t=1 (far) -> 0. No smoothstep / no 1/z curve. A tiny floor keeps a
                 * just-visible sliver right up to the CUT_D cutoff instead of popping
                 * to nothing one pixel early. */
                float full_ts = (pane_w / 640.0f) * 0.95f;
                /* [#2 2026-06-19] Match the bottom name-plate's DPI size trim
                 * (hud_size_mul, the FPS/MS indicator's factor) so a near label
                 * reads at exactly the player's own plate size. */
                if (hud_dpi_scale_on()) full_ts *= hud_size_mul();
                if (full_ts < 0.40f) full_ts = 0.40f;
                if (full_ts > 1.60f) full_ts = 1.60f;
                ts = full_ts * (1.0f - t);
                if (ts < 0.04f) ts = 0.04f;   /* ~nothing, but not exactly 0 */
            } else {
                /* Legacy ramp: smoothstep ease toward a 0.35x floor (never -> 0). */
                float te = t * t * (3.0f - 2.0f * t);   /* smoothstep */
                float dscale = SCALE_NEAR + (SCALE_FAR - SCALE_NEAR) * te;
                float base_ts = (pane_w / 640.0f) * hud_size_mul();
                ts = base_ts * dscale;
                if (ts < 0.32f) ts = 0.32f;
                if (ts > 1.20f) ts = 1.20f;
            }

            uint32_t accent = s_hud_id_accent[slot] ? s_hud_id_accent[slot]
                                                    : 0xFFB0B0B0u;
            char nm[20];
            if (s_hud_id_name[slot][0]) snprintf(nm, sizeof nm, "%s", s_hud_id_name[slot]);
            else                        snprintf(nm, sizeof nm, "PLAYER %d", slot + 1);

            /* Plate sized to the text (same cap-height math the bottom name
             * plate uses: visible caps span 15 design-px; fe/vui text anchors y
             * at the glyph CELL top, caps centred 15.5*ts below it). */
            float tw      = td5_vui_text_width(nm, ts);
            float cap_h   = 15.0f * ts;
            float pad_y   = 4.0f  * ts;
            float plate_h = cap_h + 2.0f * pad_y;
            float plate_w = tw + 10.0f * ts;
            /* Centre the plate horizontally on the projected anchor and hang it
             * BELOW the anchor (top at the anchor, growing downward) so the text
             * sits just under the wheels and never covers the car or the road. */
            float plate_l = fx - plate_w * 0.5f;
            float plate_t = fy;
            float plate_b = plate_t + plate_h;

            /* Clamp horizontally inside the pane so an off-centre car's label
             * stays readable instead of bleeding into the neighbouring pane. */
            if (plate_l < L + 1.0f)              plate_l = L + 1.0f;
            if (plate_l + plate_w > R - 1.0f)    plate_l = R - 1.0f - plate_w;
            /* Skip if the plate would fall entirely outside this pane (car off the
             * bottom or top of the view). Then clamp the bottom edge inside the
             * pane so a low car's downward label can't bleed into the pane beneath it. */
            if (plate_t > B - 2.0f) continue;
            if (plate_b < T + 2.0f) continue;
            if (plate_b > B - 1.0f) { plate_b = B - 1.0f; plate_t = plate_b - plate_h; }

            /* [#MP LABEL 50% OPACITY 2026-06-24] Accent box + black/white text,
             * both at HALF opacity so the marker never fully occludes the car or
             * the road behind it. The VectorUI quad (TRANSLUCENT_LINEAR_HUD) and
             * text (translucent MSDF) paths both blend the 0xAARRGGBB alpha, so
             * forcing the alpha byte to 0x80 (~50%) is all that's needed. Text
             * colour is picked from the OPAQUE accent luminance (alpha-independent). */
            int r8 = (accent >> 16) & 0xFF, g8 = (accent >> 8) & 0xFF, b8 = accent & 0xFF;
            int lum = (r8 * 30 + g8 * 59 + b8 * 11) / 100;
            uint32_t box_col  = (accent & 0x00FFFFFFu) | 0x80000000u;                    /* 50% box  */
            uint32_t text_col = ((lum > 150) ? 0x00101010u : 0x00FFFFFFu) | 0x80000000u; /* 50% text */
            td5_vui_quad(plate_l, plate_t, plate_w, plate_h, box_col, -1, 0, 0, 0, 0);
            float ny = (plate_t + plate_b) * 0.5f - 15.5f * ts;  /* caps centred in plate */
            td5_vui_text_centered(plate_l + plate_w * 0.5f, ny, nm, text_col, ts, ts);
        }

        td5_render_pop_transform();
    }

    /* Restore full-screen projection (the documented post-per-view-loop state;
     * mirrors the reset at the top of td5_hud_render_overlays' minimap path).
     * Subsequent overlays draw in full render-target coords. */
    td5_render_configure_projection((int)g_render_width_f, (int)g_render_height_f);
    td5_render_set_projection_center(g_render_width_f * 0.5f, g_render_height_f * 0.5f);
}

/* ========================================================================
 * Per-viewport player identity: a coloured frame in the player's accent colour
 * around each split-screen pane + a name plate flush along the BOTTOM edge of
 * the pane, so everyone can tell who is driving which viewport at a glance.
 * SOURCE-PORT FEATURE. [PORT 2026-06-08]
 * ======================================================================== */
void td5_hud_draw_player_id_overlays(void)
{
    int views = s_view_count;
    /* [#3 DEMO-MODE HUD 2026-06-15] During the demo, hide the per-pane player
     * identity frames + name plates AND the MP car labels (drawn at the tail of
     * this function) — the only on-screen element is the centred "DEMO MODE"
     * caption from td5_hud_render_overlays. Gate off (TD5RE_DEMO_HUD=0) to keep
     * them. */
    if (g_demo_mode != 0 && hud_demo_hud_on()) return;
    if (!s_hud_id_active) return;
    if (views < 2) return;                  /* only meaningful when split */
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (int v = 0; v < views; v++) {
        int slot = g_actor_slot_map[v];
        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float L = vl->vp_int_left,  T = vl->vp_int_top;
        float R = vl->vp_int_right, B = vl->vp_int_bottom;
        float w = R - L, h = B - T;
        uint32_t accent;
        char nm[20];
        float bt, ts, cx, ny, tw;
        int r8, g8, b8, lum;
        uint32_t tcol;
        if (w < 2.0f || h < 2.0f) continue;
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;

        accent = s_hud_id_accent[slot] ? s_hud_id_accent[slot] : 0xFFB0B0B0u;

        /* Coloured frame around this pane. */
        bt = 3.0f * (w / 640.0f);
        if (bt < 2.0f) bt = 2.0f;
        if (bt > 5.0f) bt = 5.0f;
        td5_vui_quad(L, T, w, bt, accent, -1, 0, 0, 0, 0);
        td5_vui_quad(L, B - bt, w, bt, accent, -1, 0, 0, 0, 0);
        td5_vui_quad(L, T, bt, h, accent, -1, 0, 0, 0, 0);
        td5_vui_quad(R - bt, T, bt, h, accent, -1, 0, 0, 0, 0);

        /* [CHAOS CO-OP 2026-09-29] In CHAOS CO-OP a pane is a TEAM, not a
         * player, and the role strip already names every seat driving it — and
         * the strip sits exactly where this plate does. Keep the coloured frame
         * (it still identifies the pane) and drop just the plate on the two team
         * panes. Inert outside the mode / the layout preview. */
        if (chaos_hud_strip_on() && slot < TD5_CHAOS_TEAMS) continue;

        /* Name plate flush along the BOTTOM edge of the pane, sized to fit the
         * text. fe_draw_text anchors its `y` at the glyph CELL TOP, and the
         * visible caps occupy cell rows 8..23 (15 design-px tall) in both the TTF
         * and bitmap paths — so the cap band's vertical centre sits 15.5*ts below
         * the passed y. We size the plate to that cap height plus a little
         * padding and place the text so the caps sit centred inside the plate. */
        if (s_hud_id_name[slot][0]) snprintf(nm, sizeof nm, "%s", s_hud_id_name[slot]);
        else                        snprintf(nm, sizeof nm, "PLAYER %d", slot + 1);
        ts = (w / 640.0f) * 0.95f;
        /* [#2 MP LABEL DPI 2026-06-19] Apply the same size trim the FPS/MS
         * indicator uses (hud_active_text_scale -> hud_size_mul, default 0.75)
         * so this bottom position/name plate keeps the FPS indicator's relative
         * size as the window DPI scales, instead of running large at high DPI. */
        if (hud_dpi_scale_on()) ts *= hud_size_mul();
        if (ts > 1.6f) ts = 1.6f;
        if (ts < 0.40f) ts = 0.40f;
        cx = (L + R) * 0.5f;
        tw = td5_vui_text_width(nm, ts);
        {
            float cap_h   = 15.0f * ts;             /* visible cap height (both font paths) */
            float pad_y   = 5.0f  * ts;             /* breathing room above + below the caps */
            float plate_h = cap_h + 2.0f * pad_y;
            float plate_w = tw + 12.0f * ts;        /* 6*ts side padding each side */
            float plate_b = B - bt;                 /* flush against the inside of the bottom frame */
            float plate_t = plate_b - plate_h;
            ny = (plate_t + plate_b) * 0.5f - 15.5f * ts;   /* cell top -> caps centred in plate */
            td5_vui_quad(cx - plate_w * 0.5f, plate_t, plate_w, plate_h,
                         accent, -1, 0, 0, 0, 0);
            r8 = (accent >> 16) & 0xFF; g8 = (accent >> 8) & 0xFF; b8 = accent & 0xFF;
            lum = (r8 * 30 + g8 * 59 + b8 * 11) / 100;
            tcol = (lum > 150) ? 0xFF101010u : 0xFFFFFFFFu;
            td5_vui_text_centered(cx, ny, nm, tcol, ts, ts);
        }
    }

    /* [#9] Floating name labels over the OTHER players' cars in each pane.
     * Same MP-identity / split gate as the frames above. (This function is
     * called twice per frame from RunRaceFrame; the labels are opaque accent
     * plates + black text, so a second identical draw is visually idempotent,
     * exactly like the frames/plates above — and the projection state is
     * restored to full-screen inside, so call count does not leak state.) */
    hud_draw_mp_car_labels();
}

/* [DMG BAR TOP-CENTRE 2026-07-02] Extra Y offset every top-centre HUD element
 * (checkpoint countdown, WRECKS/ARRESTS/POINTS) applies while
 * the player damage bar occupies the pane's top-centre slot. 0 when the bar is
 * disabled. Defined next to hud_draw_player_damage_bar. */
static float hud_top_center_shift_y(int view_index);

/* ========================================================================
 * [TRAFFIC BATTLE 2026-06-28] Live "WRECKS N" indicator per viewport. Battle
 * mode ignores placement — the only number that matters is how many traffic
 * cars you have destroyed (td5_game_get_wanted_kills). Drawn top-centre of each
 * pane (same place cop chase puts its ARRESTS scoreboard). No-op outside battle.
 * SOURCE-PORT FEATURE.
 * ======================================================================== */
void td5_hud_draw_battle_wrecks(void)
{
    if (!td5_game_battle_mode_active()) return;
    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (int v = 0; v < views; v++) {
        int slot = g_actor_slot_map[v];
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;

        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float w = vl->vp_int_right - vl->vp_int_left;
        if (w < 2.0f) continue;

        int wrecks = td5_game_get_wanted_kills(slot);
        /* [DMG BAR TOP-CENTRE 2026-07-02] drop below the top-centre damage bar */
        float tshift = hud_top_center_shift_y(v);

        if (td5_hudfont_ready()) {
            float ts = (w / 640.0f) * 0.95f;
            if (hud_dpi_scale_on()) ts *= hud_size_mul();
            if (ts < 0.45f) ts = 0.45f;
            if (ts > 1.50f) ts = 1.50f;
            char buf[24];
            snprintf(buf, sizeof buf, "WRECKS %d", wrecks);
            td5_vui_text_centered(vl->center_x, vl->vp_int_top + 8.0f + tshift, buf,
                                  0xFFFFC040u, ts, ts);   /* amber-gold */
            /* [CHECKPOINTS] Deadline gap — how many spans ahead of the chaser
             * (turns red as it closes in; "CAUGHT" once passed). */
            if (td5_game_battle_chase_active()) {
                int gap = td5_game_battle_chase_gap(slot);
                char gb[24]; uint32_t gc;
                if (gap <= 0)        { snprintf(gb, sizeof gb, "CAUGHT");        gc = 0xFFFF3030u; }
                else if (gap < 40)   { snprintf(gb, sizeof gb, "DEADLINE %d", gap); gc = 0xFFFF6030u; }
                else                 { snprintf(gb, sizeof gb, "DEADLINE %d", gap); gc = 0xFF60FF80u; }
                td5_vui_text_centered(vl->center_x, vl->vp_int_top + 8.0f + tshift + 18.0f * ts,
                                      gb, gc, ts * 0.85f, ts * 0.85f);
            }
            /* [TRAFFIC BATTLE FINISH TIMER] Once someone finishes, everyone sees
             * the countdown to the battle end (turns red in the last 10 s). Stacks
             * below the CHECKPOINTS deadline line when both are showing. */
            int fsecs = td5_game_battle_finish_secs_left();
            if (fsecs >= 0) {
                float yoff = 8.0f + tshift + 18.0f * ts +
                             (td5_game_battle_chase_active() ? 18.0f * ts : 0.0f);
                char fb[24];
                uint32_t fc = (fsecs <= 10) ? 0xFFFF3030u : 0xFFFFD040u;
                snprintf(fb, sizeof fb, "ENDS %d:%02d", fsecs / 60, fsecs % 60);
                td5_vui_text_centered(vl->center_x, vl->vp_int_top + yoff,
                                      fb, fc, ts * 0.85f, ts * 0.85f);
            }
        } else {
            td5_hud_queue_text(0, (int)vl->center_x, (int)(vl->vp_int_top + 8.0f + tshift), 1,
                               "WRECKS %d", wrecks);
            int fsecs = td5_game_battle_finish_secs_left();
            if (fsecs >= 0)
                td5_hud_queue_text(0, (int)vl->center_x,
                                   (int)(vl->vp_int_top + 22.0f + tshift), 1,
                                   "ENDS %d:%02d", fsecs / 60, fsecs % 60);
        }
    }
}

/* ========================================================================
 * [CAR BROKE DOWN 2026-07-10] "PRESS TO CONTINUE" prompt (SOURCE-PORT FEATURE).
 *
 * When a HUMAN pane's car is knocked out (broken down), the race no longer ends
 * around the player — it waits. This centred prompt tells them to press their
 * recovery control to force-recover (30 spans back, brief ghost). Shown only for
 * a knocked-out human pane; disappears the instant the car is recovered (health
 * restored -> no longer knocked out). Recovery-key label follows the pane's input
 * source (keyboard R / joystick SELECT). No-op when CarDamage's wreck mechanic is
 * off (nothing is ever knocked out) or the whole recovery feature is disabled.
 * ======================================================================== */
void td5_hud_draw_brokedown_prompt(void)
{
    if (!td5_damage_enabled()) return;
    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    /* ~2 Hz gentle pulse on the CONTINUE line so it reads as an active call to
     * action; time-based (render), display-only. */
    int on = (((int)(td5_plat_time_ms() / 400)) & 1) == 0;

    for (int v = 0; v < views; v++) {
        int slot = g_actor_slot_map[v];
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;
        if (!td5_physics_slot_is_human(slot)) continue;   /* human panes only */
        if (!td5_damage_slot_knocked_out(slot)) continue; /* only while broken down */

        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float w = vl->vp_int_right - vl->vp_int_left;
        if (w < 2.0f) continue;

        /* Recovery key label from this pane's input source (0 = keyboard). */
        const char *key = (td5_input_get_input_source(v) == 0) ? "R" : "SELECT";
        char line2[48];
        snprintf(line2, sizeof line2, "PRESS %s TO CONTINUE", key);

        float cx = vl->center_x;
        float cy = vl->center_y;

        if (td5_hudfont_ready()) {
            float ts = (w / 640.0f) * 1.15f;
            if (hud_dpi_scale_on()) ts *= hud_size_mul();
            if (ts < 0.55f) ts = 0.55f;
            if (ts > 1.80f) ts = 1.80f;
            td5_vui_text_centered(cx, cy - 14.0f * ts, "CAR BROKE DOWN",
                                  0xFFFF4030u, ts, ts);          /* red */
            if (on)
                td5_vui_text_centered(cx, cy + 12.0f * ts, line2,
                                      0xFFFFFFFFu, ts * 0.8f, ts * 0.8f);  /* white, pulsing */
        } else {
            td5_hud_queue_text(0, (int)cx, (int)(cy - 12.0f), 1, "CAR BROKE DOWN");
            if (on)
                td5_hud_queue_text(0, (int)cx, (int)(cy + 8.0f), 1, "%s", line2);
        }
    }
}

/* [LANE ASSIST 2026-06-28] Per-viewport "LANE ASSIST" indicator. Visible whenever
 * the optional steering aid is enabled for the player driving that pane, so the L
 * toggle has an obvious on-screen on/off difference; the trailing arrow shows
 * which way the aid is currently steering (<< left, >> right, -- centred). Drawn
 * top-centre, just under where the countdown sits, on top of the HUD. */
void td5_hud_draw_laneassist_indicator(void)
{
    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (int v = 0; v < views; v++) {
        int slot = g_actor_slot_map[v];
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;
        if (!td5_laneassist_enabled(slot)) continue;

        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float L = vl->vp_int_left,  T = vl->vp_int_top;
        float R = vl->vp_int_right, Bb = vl->vp_int_bottom;
        float w = R - L, h = Bb - T;
        if (w < 2.0f || h < 2.0f) continue;

        int active = td5_laneassist_hud_active(slot);
        int dir    = td5_laneassist_hud_dir(slot);
        const char *label;
        uint32_t col;
        if (!active) {
            /* Enabled but not steering right now (car airborne/crashed/too slow,
             * or you're steering hard yourself): amber "paused" so a temporary
             * pause never reads as the aid having broken. */
            label = "LANE ASSIST (paused)";
            col   = 0xFFFFB000u;          /* amber */
        } else {
            label = (dir < 0) ? "LANE ASSIST <<"
                  : (dir > 0) ? "LANE ASSIST >>"
                              : "LANE ASSIST --";
            col   = 0xFF40FF80u;          /* green = actively steering */
        }

        float ts = (w / 640.0f) * 0.7f;
        if (hud_dpi_scale_on()) ts *= hud_size_mul();
        if (ts > 1.2f)  ts = 1.2f;
        if (ts < 0.35f) ts = 0.35f;

        float tw     = td5_vui_text_width(label, ts);
        float pad    = 5.0f * ts;
        float chip_w = tw + 2.0f * pad;
        float chip_h = 15.0f * ts + 2.0f * pad;
        float cx     = vl->center_x - chip_w * 0.5f;
        float cy     = T + h * 0.065f;

        td5_vui_quad(cx, cy, chip_w, chip_h, 0xC0102818u, -1, 0, 0, 0, 0);
        td5_vui_quad(cx, cy, chip_w, 3.0f * ts, col, -1, 0, 0, 0, 0);
        td5_vui_text_centered(cx + chip_w * 0.5f, cy + chip_h * 0.5f - 7.5f * ts,
                              label, col, ts, ts);
    }
}

void td5_hud_draw_disconnect_overlays(void)
{
    if (!td5_game_device_disconnect_active()) return;   /* fast out: nothing lost */

    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (int v = 0; v < views; v++) {
        int player = g_actor_slot_map[v];               /* viewport v -> player slot */
        if (!td5_game_player_disconnected(player)) continue;

        const TD5_HudViewLayout *vl = &s_view_layout[v];
        float L = vl->vp_int_left,  T = vl->vp_int_top;
        float R = vl->vp_int_right, B = vl->vp_int_bottom;
        float w = R - L, h = B - T;
        if (w < 2.0f || h < 2.0f) continue;

        /* Semi-transparent dark dimmer over the whole pane (~72% black). */
        td5_vui_quad(L, T, w, h, 0xB8000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);

        /* Throttled confirmation that the modal draw path runs with a sane pane
         * rect (once/sec/view, not per-frame spam). Lets a headless run verify
         * the overlay without a screenshot of the D3D swapchain. */
        {
            static uint32_t s_dc_log_ctr;
            if ((s_dc_log_ctr++ % 60u) == 0u)
                TD5_LOG_I("hud", "disconnect modal: view=%d player=%d rect=(%.0f,%.0f %.0fx%.0f)",
                          v, player, L, T, w, h);
        }

        /* Message scaled to the pane so it fits in split-screen: start from a
         * width-proportional scale, then shrink until the longest line fits
         * ~88% of the pane width. */
        const char *l1 = "CONTROLLER DISCONNECTED";
        const char *l2 = "RECONNECT TO CONTINUE";
        float ts = w / 640.0f;
        if (ts > 1.5f) ts = 1.5f;
        if (ts < 0.35f) ts = 0.35f;
        float maxw = w * 0.88f;
        for (int guard = 0; guard < 10; guard++) {
            if (td5_vui_text_width(l1, ts) <= maxw) break;
            ts *= 0.88f;
        }

        float cx = (L + R) * 0.5f;
        float cy = (T + B) * 0.5f;
        float line_h = 26.0f * ts;

        if (views > 1) {                                /* which player, when split */
            char who[24];
            snprintf(who, sizeof who, "PLAYER %d", player + 1);
            float ts2 = ts * 0.8f;
            td5_vui_text_centered(cx, cy - line_h * 1.6f, who, 0xFF66FF66u, ts2, ts2);
        }
        td5_vui_text_centered(cx, cy - line_h * 0.5f, l1, 0xFFFFFFFFu, ts, ts);
        td5_vui_text_centered(cx, cy + line_h * 0.6f, l2, 0xFFFFC050u, ts * 0.85f, ts * 0.85f);
    }
}

/* [S31] Net-race pause indicator: a REMOTE player opened their pause menu,
 * so the whole lockstep race is frozen. Dim the view and say who paused. */
void td5_hud_draw_net_pause_overlay(void)
{
    int slot = td5_game_net_remote_pause_slot();
    char l1[64];
    const char *nm;
    if (slot < 0) return;

    const TD5_HudViewLayout *vl = &s_view_layout[0];   /* net races: 1 pane */
    float L = vl->vp_int_left,  T = vl->vp_int_top;
    float R = vl->vp_int_right, B = vl->vp_int_bottom;
    float w = R - L, h = B - T;
    if (w < 2.0f || h < 2.0f) return;

    td5_vui_quad(L, T, w, h, 0x90000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);

    nm = td5_net_get_race_slot_name(slot);   /* [round F FA] race-frozen name */
    snprintf(l1, sizeof l1, TR("PAUSED BY %s"), (nm && nm[0]) ? nm : TR("A PLAYER"));

    float ts = w / 640.0f;
    if (ts > 1.5f)  ts = 1.5f;
    if (ts < 0.35f) ts = 0.35f;
    float maxw = w * 0.88f;
    for (int guard = 0; guard < 10; guard++) {
        if (td5_vui_text_width(l1, ts) <= maxw) break;
        ts *= 0.88f;
    }
    float cx = (L + R) * 0.5f;
    float cy = (T + B) * 0.5f;
    float line_h = 26.0f * ts;
    td5_vui_text_centered(cx, cy - line_h * 0.5f, l1, 0xFFFFFFFFu, ts, ts);
    td5_vui_text_centered(cx, cy + line_h * 0.6f, TR("WAITING FOR THEM TO CONTINUE"),
                          0xFFFFC050u, ts * 0.7f, ts * 0.7f);
}

/* [round F FA] Net-race lockstep stall + dropped-player notice. Render-only:
 * reads the net layer's wall-clock stall time, never touches sim state. */
void td5_hud_draw_net_wait_overlay(void)
{
    static uint32_t s_seen_dropped;
    static uint32_t s_dropped_note_ms;
    static int      s_dropped_note_slot = -1;
    static int      s_wait_logged_slot = -1; /* [round G GB item 2] one log line per wait */
    static uint32_t s_back_note_ms;          /* [round G GB item 1] "<name> IS BACK" */
    static int      s_back_note_slot = -1;
    const TD5_HudViewLayout *vl;
    float L, T, R, B, w, h, ts, cx, cy, line_h;
    uint32_t who = 0, stall, dropped;
    char l1[96];
    int slot;

    if (!g_td5.network_active || !td5_net_is_active()) {
        s_seen_dropped = 0;
        s_dropped_note_slot = -1;
        s_back_note_slot = -1;
        return;
    }
    vl = &s_view_layout[0];   /* net races: 1 pane */
    L = vl->vp_int_left;  T = vl->vp_int_top;
    R = vl->vp_int_right; B = vl->vp_int_bottom;
    w = R - L; h = B - T;
    if (w < 2.0f || h < 2.0f) return;
    ts = w / 640.0f;
    if (ts > 1.5f)  ts = 1.5f;
    if (ts < 0.35f) ts = 0.35f;
    cx = (L + R) * 0.5f;
    cy = (T + B) * 0.5f;
    line_h = 26.0f * ts;

    /* [round G GB item 1] This machine is rejoining a running race: the replay
     * (fast-forward behind a dim overlay with the progress), then the takeover
     * countdown at normal speed while the AI still drives the car. */
    {
        uint32_t backlog = 0;
        int pct = 0, tin = -1;
        if (td5_net_rejoin_status(&backlog, &pct, &tin)) {
            if (tin < 0 || tin > 100) {
                td5_vui_quad(L, T, w, h, 0xA0000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);
                td5_vui_text_centered(cx, cy - line_h * 0.5f, TR("REJOINING THE RACE"), 0xFFFFFFFFu, ts, ts);
                snprintf(l1, sizeof l1, TR("CATCHING UP %d%%"), pct);
                td5_vui_text_centered(cx, cy + line_h * 0.6f, l1, 0xFFFFC050u, ts * 0.8f, ts * 0.8f);
            } else {
                snprintf(l1, sizeof l1, TR("YOUR CAR IN %d"), (tin + 29) / 30 > 0 ? (tin + 29) / 30 : 1);
                td5_vui_text_centered(cx, T + h * 0.30f, l1, 0xFFFFFFFFu, ts * 1.3f, ts * 1.3f);
            }
            return;
        }
    }

    /* A newly dropped slot: name it for 5 s near the top of the view. */
    dropped = td5_net_dropped_mask();
    if (s_seen_dropped & ~dropped) {   /* [round G GB item 1] a dropped player took their car back */
        uint32_t back = s_seen_dropped & ~dropped;
        for (slot = 0; slot < TD5_NET_MAX_PLAYERS; slot++)
            if (back & (1u << slot)) break;
        s_back_note_slot = slot;
        s_back_note_ms = td5_plat_time_ms();
        s_seen_dropped = dropped;
        if (s_dropped_note_slot == slot) s_dropped_note_slot = -1;
    }
    if (s_back_note_slot >= 0 && td5_plat_time_ms() - s_back_note_ms < 4000u) {
        const char *nm = td5_net_get_slot_name(s_back_note_slot);
        snprintf(l1, sizeof l1, TR("%s IS BACK"), (nm && nm[0]) ? nm : TR("A PLAYER"));
        td5_vui_text_centered(cx, T + h * 0.18f, l1, 0xFF60FF60u, ts * 0.8f, ts * 0.8f);
    }
    {   /* players replaying the race to rejoin (every peer sees it) */
        uint32_t rj = td5_net_rejoin_mask();
        for (slot = 0; slot < TD5_NET_MAX_PLAYERS && rj; slot++) {
            if (!(rj & (1u << slot))) continue;
            {
                const char *nm = td5_net_get_slot_name(slot);
                snprintf(l1, sizeof l1, TR("%s IS REJOINING"), (nm && nm[0]) ? nm : TR("A PLAYER"));
            }
            td5_vui_text_centered(cx, T + h * 0.24f, l1, 0xFFFFC050u, ts * 0.7f, ts * 0.7f);
            break;
        }
    }
    if (dropped & ~s_seen_dropped) {
        uint32_t fresh = dropped & ~s_seen_dropped;
        for (slot = 0; slot < TD5_NET_MAX_PLAYERS; slot++)
            if (fresh & (1u << slot)) break;
        s_dropped_note_slot = slot;
        s_dropped_note_ms = td5_plat_time_ms();
        s_seen_dropped = dropped;
    }
    if (s_dropped_note_slot >= 0 && td5_plat_time_ms() - s_dropped_note_ms < 5000u) {
        const char *nm = td5_net_get_slot_name(s_dropped_note_slot);
        snprintf(l1, sizeof l1, TR("%s LEFT THE RACE"), (nm && nm[0]) ? nm : TR("A PLAYER"));
        td5_vui_text_centered(cx, T + h * 0.18f, l1, 0xFFFFC050u, ts * 0.8f, ts * 0.8f);
    }

    stall = td5_net_stall_info(&who);
    if (!who || stall < (uint32_t)td5_net_wait_show_ms()) { s_wait_logged_slot = -1; return; }
    for (slot = 0; slot < TD5_NET_MAX_PLAYERS; slot++)
        if (who & (1u << slot)) break;
    if (slot >= TD5_NET_MAX_PLAYERS) return;
    {
        const char *nm = td5_net_get_slot_name(slot);
        snprintf(l1, sizeof l1, TR("WAITING FOR %s"), (nm && nm[0]) ? nm : TR("A PLAYER"));
        if (slot != s_wait_logged_slot) {   /* once per wait (the harness reads it) */
            s_wait_logged_slot = slot;
            TD5_LOG_I(LOG_TAG, "net wait overlay: WAITING FOR %s (slot %d, round waits %u ms, drop after %d ms)",
                      (nm && nm[0]) ? nm : "?", slot, (unsigned)stall, td5_net_drop_ms());
        }
    }
    td5_vui_quad(L, T, w, h, 0x90000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);
    {
        float maxw = w * 0.88f;
        int guard;
        for (guard = 0; guard < 10; guard++) {
            if (td5_vui_text_width(l1, ts) <= maxw) break;
            ts *= 0.88f;
        }
    }
    td5_vui_text_centered(cx, cy - line_h * 0.5f, l1, 0xFFFFFFFFu, ts, ts);
    td5_vui_text_centered(cx, cy + line_h * 0.6f, TR("CONNECTION PROBLEM - ESC TO LEAVE"),
                          0xFFFFC050u, ts * 0.7f, ts * 0.7f);
    {   /* [round G GB item 2] how long until that player is dropped (the AI takes the car) */
        int left = (td5_net_drop_ms() - (int)stall + 999) / 1000;
        if (left < 0) left = 0;
        snprintf(l1, sizeof l1, TR("DROPPED IN %d S"), left);
        td5_vui_text_centered(cx, cy + line_h * 1.5f, l1, 0xFFB0B0B0u, ts * 0.6f, ts * 0.6f);
    }
}

/* [PAUSED-BY INDICATOR 2026-08-05] Local split-screen MP: label above the
 * shared, screen-centred pause panel naming which player opened the menu, so
 * the other seated players know who to hand the pad to. Self-gated: no-op
 * unless td5_game_pause_local_slot() returns a real slot (>1 human, local,
 * menu up). Uses the same screen-centre + pause scale as the panel so it
 * tracks the panel at any window size. PORT-ONLY. */
void td5_hud_draw_pause_paused_by(void)
{
    int slot = td5_game_pause_local_slot();
    if (slot < 0) return;

    float cx, cy;
    hud_screen_center(&cx, &cy);
    float ps = hud_pause_scale();

    /* [PAUSED BY NAME 2026-09-29] Name the pauser by their loaded PROFILE name
     * (the MP frontend pushes it into s_hud_id_name via
     * td5_hud_set_player_identity) instead of the generic slot number, so the
     * label reads "PAUSED BY MARIANO". A slot with no identity set (AI-filled
     * pane, identity cleared for SP) falls back to "PLAYER N". */
    char buf[TD5_PLAYER_NAME_BUF + 24];
    if (slot < TD5_MAX_RACER_SLOTS && s_hud_id_name[slot][0])
        snprintf(buf, sizeof buf, "PAUSED BY %s", s_hud_id_name[slot]);
    else
        snprintf(buf, sizeof buf, "PAUSED BY PLAYER %d", slot + 1);

    /* The BLACKBOX panel spans roughly y=[-56..56]*ps around cy (see
     * td5_hud_init_pause_menu); sit the label a little above its top edge. */
    float y  = cy - 74.0f * ps;
    float ts = 0.8f * ps;
    /* Long profile names must not overrun the panel: shrink to fit the same
     * width band the panel occupies (112*2 design px), like the net overlay. */
    {
        float maxw = 224.0f * ps;
        for (int guard = 0; guard < 10; guard++) {
            if (td5_vui_text_width(buf, ts) <= maxw) break;
            ts *= 0.88f;
        }
    }
    td5_vui_text_centered(cx, y, buf, 0xFF66FF66u, ts, ts);   /* green, matches PLAYER labels */
}

/* [END RACE NOW 2026-06-30] Confirmation modal for the pause-menu force-finish.
 * Self-gated: draws nothing unless td5_game has armed the prompt (the player
 * highlighted END RACE NOW and pressed confirm once). Mirrors the frontend
 * mp_confirm_modal_render look (full-screen dim + gold question + white footer)
 * but in the in-race HUD pixel space. Drawn on TOP of the pause panel so it reads
 * as a sub-prompt of the menu. Port-only feature (no original equivalent). */
void td5_hud_draw_endrace_confirm(void)
{
    if (!td5_game_pause_endrace_confirm_active()) return;

    float sw = g_render_width_f;
    float sh = g_render_height_f;
    if (sw < 2.0f || sh < 2.0f) return;

    /* Dim the whole screen so the question stands out over the (already-drawn)
     * pause panel and the frozen race behind it. */
    td5_vui_quad(0.0f, 0.0f, sw, sh, 0xC0000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);

    float cx = sw * 0.5f;
    float cy = sh * 0.5f;
    /* [DPI FIX 2026-07-04] Use the SAME uniform scale as the pause panel behind
     * this modal (hud_pause_scale: min(W/640, H/480), DPI-guarded, no upper
     * cap). The previous width-only `sw/640` ratio with a 1.6x hard cap fell
     * far short of the panel's scale on high-res displays (e.g. 3.0x at
     * 2560x1440) -- the modal rendered at ~53% of the panel's size, reading as
     * "too small" on higher-DPI machines. [user: "too small on downstairs PC"] */
    float ts = hud_pause_scale();
    float line_h = 30.0f * ts;
    /* Gold matches the frontend confirm-title accent (MP_TITLE_GOLD 0xFFE3D708). */
    td5_vui_text_centered(cx, cy - line_h * 0.6f, "END RACE NOW?",
                          0xFFE3D708u, ts, ts);
    td5_vui_text_centered(cx, cy + line_h * 0.6f,
                          "A / ENTER = YES        B / ESC = NO",
                          0xFFFFFFFFu, ts * 0.65f, ts * 0.65f);
}

/* [PAUSE CONFIRM 2026-07-02] Confirmation modal for the pause-menu RESTART
 * RACE / QUIT TO MENU / EXIT GAME actions. Self-gated: draws nothing unless
 * td5_game has armed one of the three prompts (only possible in local
 * split-screen MP — num_human_players>1 — since these actions end the shared
 * race for every pad on the screen). Same look as td5_hud_draw_endrace_confirm,
 * with the question text swapped per action. Port-only feature. */
void td5_hud_draw_pause_action_confirm(void)
{
    int action = td5_game_pause_action_confirm();
    if (!action) return;

    float sw = g_render_width_f;
    float sh = g_render_height_f;
    if (sw < 2.0f || sh < 2.0f) return;

    /* Dim the whole screen so the question stands out over the (already-drawn)
     * pause panel and the frozen race behind it. */
    td5_vui_quad(0.0f, 0.0f, sw, sh, 0xC0000000u, -1, 0.0f, 0.0f, 0.0f, 0.0f);

    float cx = sw * 0.5f;
    float cy = sh * 0.5f;
    /* [DPI FIX 2026-07-04] Same fix as td5_hud_draw_endrace_confirm above --
     * use hud_pause_scale() (the pause panel's own uniform scale) instead of a
     * width-only ratio capped at 1.6x, which undersized this modal relative to
     * the panel behind it on higher-resolution displays. */
    float ts = hud_pause_scale();
    float line_h = 30.0f * ts;

    const char *question = "";
    switch (action) {
        case 1: question = "RESTART RACE?";  break;
        case 2: question = td5_roam_active() ? "LEAVE FREE ROAM?" : "QUIT TO MENU?";  break;   /* [GEO FREE ROAM F2-A] */
        case 3: question = "EXIT GAME?";     break;
        case 4: question = "BACK TO LOBBY?"; break;
        default: break;
    }
    /* Gold matches the frontend confirm-title accent (MP_TITLE_GOLD 0xFFE3D708). */
    td5_vui_text_centered(cx, cy - line_h * 0.6f, question,
                          0xFFE3D708u, ts, ts);
    td5_vui_text_centered(cx, cy + line_h * 0.6f,
                          "A / ENTER = YES        B / ESC = NO",
                          0xFFFFFFFFu, ts * 0.65f, ts * 0.65f);
}

/* Called each frame while paused to update SELBOX position and slider thumb positions.
 * cursor: rows VIEW(0) / SOUND(1) / RADIO(2) / CONTINUE(3) / ... .
 * [RADIO 2026-06-30] Three sliders now: row 0 = VIEW (view distance), row 1 =
 * SOUND (SFX master), row 2 = RADIO (internet-radio volume). The 3rd float arg
 * (historically MUSIC) carries the radio fraction. */
void td5_hud_update_pause_overlay(int cursor, float view_dist_frac, float radio_frac, float sfx_frac)
{

    /* Rebuild the panel/selbox/slider quads from the LIVE screen centre every
     * frame (compute-at-draw). There is no baked-centre state left to drift
     * from the live-centred text when the render dimensions change — the old
     * bake-once + re-bake-on-dim-mismatch dance is gone. Cheap: a handful of
     * quads + atlas lookups, and only while the pause menu is up. */
    td5_hud_init_pause_menu(s_pause_page_index);

    float cx, cy;
    hud_screen_center(&cx, &cy);
    /* [HUD high-DPI 2026-06-14] Same screen scale the panel was rebuilt with this
     * frame (td5_hud_init_pause_menu above), so the selbox + sliders stay aligned
     * with the scaled panel/text. */
    float ps = hud_pause_scale();
    /* row 0 = VIEW, row 1 = SOUND, row 2 = RADIO */
    float fracs[3] = { view_dist_frac, sfx_frac, radio_frac };

    {
        static float s_last_view_frac = -1.0f;
        static int s_last_cursor = -1;
        if (view_dist_frac != s_last_view_frac || cursor != s_last_cursor) {
            TD5_LOG_I("hud", "PAUSE OVERLAY: cursor=%d view_dist_frac=%.3f radio=%.2f sfx=%.2f",
                      cursor, view_dist_frac, radio_frac, sfx_frac);
            s_last_view_frac = view_dist_frac;
            s_last_cursor    = cursor;
        }
    }

    /* Move SELBOX to cursor row using atlas texture */
    if (s_pause_sel_box && s_pause_selbox_atlas) {
        float row_y = s_pause_selbox_base_y + (float)cursor * 16.0f;
        float su0 = (float)s_pause_selbox_atlas->atlas_x + 0.5f;
        float sv0 = (float)s_pause_selbox_atlas->atlas_y + 0.5f;
        hud_build_quad(s_pause_sel_box, 0, s_pause_selbox_atlas->texture_page,
                       cx + s_pause_selbox_x0 * ps, cy + row_y * ps,
                       cx + s_pause_selbox_x1 * ps, cy + (row_y + 16.0f) * ps,
                       su0, sv0, su0 + 255.0f, sv0 + 15.0f,
                       0xFFFFFFFF, HUD_DEPTH);
    }

    /* Update slider fill bar using atlas texture.
     * Fill scale = 128.0f (0x0045D600), UV scale = frac*255.0 (0x0045D684).
     * [RADIO 2026-06-30] Three sliders (VIEW, SOUND, RADIO). */
    for (int row = 0; row < 3; row++) {
        if (!s_pause_slider_ptrs[row]) continue;
        float frac = fracs[row];
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        float row_y = (float)row * 16.0f;
        float fill_x1 = s_pause_bar_x0 + frac * 128.0f;
        int sl_page = s_pause_slider_atlas ? s_pause_slider_atlas->texture_page : HUD_WHITE_TEX_PAGE;
        float slu0 = s_pause_slider_atlas ? (float)s_pause_slider_atlas->atlas_x + 0.5f : 0.25f;
        float slu1 = s_pause_slider_atlas ? (float)s_pause_slider_atlas->atlas_x + 0.5f + frac * 255.0f : 0.25f;
        float slv  = s_pause_slider_atlas ? (float)s_pause_slider_atlas->atlas_y + 0.5f : 0.25f;
        hud_build_quad(s_pause_slider_ptrs[row], 0, sl_page,
                       cx + s_pause_bar_x0 * ps, cy + (row_y - 28.0f) * ps,
                       cx + fill_x1 * ps,        cy + (row_y - 22.0f) * ps,
                       slu0, slv, slu1, slv,
                       0xFFFFFFFF, HUD_DEPTH);
    }
}

/* ---- VectorUI HUD text (MSDF) ------------------------------------------
 * When [Frontend] VectorUI is on, td5_hud_queue_text records the formatted
 * ASCII string + position instead of building bitmap glyph quads, and
 * td5_hud_flush_text renders them crisply via the shared MSDF text renderer
 * (td5_vui_text). Recorded (not drawn immediately) so they layer on top of the
 * gauge/scene exactly like the bitmap flush did. Falls back to the bitmap glyph
 * atlas when VectorUI is off or the MSDF font is unavailable. */
typedef struct { float x, y; int centered; float scale; char s[64]; } HudVuiText;
static HudVuiText s_hud_vui_text[96];
/* One-shot size multiplier for the NEXT td5_hud_queue_text call (1.0 = normal).
 * Lets a caller (e.g. the WRONG WAY caption) draw an oversized label without a
 * wider API; reset to 1.0 by queue_text after it's consumed. */
static float s_hud_next_text_scale = 1.0f;
static int        s_hud_vui_text_count;

/* Uniform HUD text scale for the active view (the same factor the speedo/minimap
 * use, already aspect-fitted to the pane). s_cur_scale points at the active
 * view's layout during ALL race-text queueing (both td5_hud_render_overlays and
 * td5_hud_draw_status_text set it before queueing). 1.0 when scaling is off or no
 * view is active. [HUD high-DPI 2026-06-14] */
static int s_hud_text_anchor_to_view = 1;   /* fwd: see below */
static float hud_active_text_scale(void)
{
    if (!hud_dpi_scale_on()) return 1.0f;
    /* (3) Trim the BASELINE by the size multiplier (default 0.75) on top of the
     * window-tracking factor below, so in-race text/elements render ~25% smaller
     * but still scale with the window. e->scale carries this through to BOTH the
     * glyph cap and the line-pitch/anchor math, keeping them consistent. */
    float mul = hud_size_mul();
    /* Post-loop overlays (FPS/debug) draw at absolute screen coords -> use the
     * screen-level scale, not the (possibly tiny) last pane's scale. */
    if (!s_hud_text_anchor_to_view) {
        float sx = g_render_width_f  * (1.0f / 640.0f);
        float sy = g_render_height_f * (1.0f / 480.0f);
        float s  = (sx < sy) ? sx : sy;
        s *= mul;
        return (s > 0.05f) ? s : 1.0f;
    }
    if (!s_cur_scale) return 1.0f;
    float s = ((const TD5_HudViewLayout *)s_cur_scale)->scale_x * mul;
    return (s > 0.05f) ? s : 1.0f;
}

/* When the FPS/debug overlay text is queued (after the per-view loop), it uses
 * ABSOLUTE render-target coords anchored to the screen's top-left, so it must
 * NOT be re-anchored to a pane corner — only its glyph size scales. Set false
 * around those queue calls. (Forward-declared above for hud_active_text_scale.) */

/* Re-anchor a queued race-text position so it grows away from its pane corner
 * (or centre) by `scale`, instead of off-screen, when high-DPI scaling is on.
 * Mirrors how the speedo/minimap anchor their scaled elements to the pane edges.
 * No-op (returns the input) when scaling is off or no view layout is active. */
static void hud_scale_text_pos(float *x, float *y, int centered, float scale)
{
    if (scale == 1.0f) return;

    /* Screen-anchored text (FPS counter + debug overlay): these are queued AFTER
     * the per-view loop at absolute top-left coords (s_hud_text_anchor_to_view==0)
     * and were previously NOT re-anchored, so only the glyph SIZE scaled while the
     * per-line y stayed fixed -> stacked lines collided once the cap exceeded the
     * raw 14px row pitch. [FIX #13 overlap 2026-06-14] Scale the y (and left-
     * anchored x) about the screen top-left by the SAME factor as the glyph cap so
     * the line pitch and baseline step grow with the text and never overlap. */
    if (!s_hud_text_anchor_to_view) {
        *y *= scale;
        if (!centered) *x *= scale;   /* both columns are left-anchored at x=8 */
        return;
    }

    if (!s_cur_scale) return;
    const TD5_HudViewLayout *vl = (const TD5_HudViewLayout *)s_cur_scale;

    /* Vertical: race text is top-anchored within the pane. */
    *y = vl->vp_int_top + (*y - vl->vp_int_top) * scale;

    if (centered) {
        /* Keep centred about the pane centre (the centring math handles width). */
        *x = vl->center_x + (*x - vl->center_x) * scale;
        return;
    }
    /* Horizontal: anchor to whichever pane edge the text sits nearer, so left-
     * aligned corner labels and right-aligned timers both stay inside the pane. */
    float dl = *x - vl->vp_int_left;     /* >=0 for left-anchored */
    float dr = *x - vl->vp_int_right;    /* <=0 for right-anchored */
    if (-dr < dl) *x = vl->vp_int_right + dr * scale;  /* nearer right edge */
    else          *x = vl->vp_int_left  + dl * scale;  /* nearer left edge  */
}

/* ========================================================================
 * [W5 POSITION POP 2026-09-29 — PORT-ONLY] Race-position gain animation.
 *
 * Per pane, remember the race position last drawn. When it IMPROVES (a smaller
 * ordinal) start a short "pop": the POSITION label scales up and eases back to
 * normal. Driven off g_td5.simulation_tick_counter (30 Hz) rather than the
 * render frame, so the pop lasts the same wall-clock time at 30 or 180 fps.
 *
 * Knobs: TD5RE_HUD_POS_POP     1 = on (default), 0 = off
 *        TD5RE_HUD_POS_POP_PCT peak size in percent over normal (default 70)
 *        TD5RE_HUD_POS_POP_TICKS animation length in sim ticks (default 20)
 * ======================================================================== */
static uint8_t  s_pos_pop_prev[MAX_HUD_VIEWS];
static uint8_t  s_pos_pop_seen[MAX_HUD_VIEWS];
static uint32_t s_pos_pop_start[MAX_HUD_VIEWS];

static int hud_position_pop_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_flag_on("TD5RE_HUD_POS_POP");   /* default ON */
    return v;
}

static int hud_position_pop_pct(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_HUD_POS_POP_PCT", 70, 0, 300);
    return v;
}

static int hud_position_pop_ticks(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_HUD_POS_POP_TICKS", 20, 1, 120);
    return v;
}

static void td5_hud_reset_position_pop(void)
{
    memset(s_pos_pop_prev,  0, sizeof(s_pos_pop_prev));
    memset(s_pos_pop_seen,  0, sizeof(s_pos_pop_seen));
    memset(s_pos_pop_start, 0, sizeof(s_pos_pop_start));
}

/* Returns the size multiplier to draw pane `view`'s POSITION label at this
 * frame (1.0 = normal). Also latches the position change. */
static float hud_position_pop_scale(int view, int pos)
{
    if (view < 0 || view >= MAX_HUD_VIEWS) return 1.0f;
    if (!hud_position_pop_on()) return 1.0f;

    uint32_t now = (uint32_t)g_td5.simulation_tick_counter;

    if (!s_pos_pop_seen[view]) {
        /* First sight of this pane: latch, never animate (a race start would
         * otherwise pop every pane that is not last). */
        s_pos_pop_seen[view] = 1;
        s_pos_pop_prev[view] = (uint8_t)pos;
        return 1.0f;
    }

    if ((uint8_t)pos != s_pos_pop_prev[view]) {
        int gained = (pos < (int)s_pos_pop_prev[view]);
        s_pos_pop_prev[view] = (uint8_t)pos;
        if (gained) {
            s_pos_pop_start[view] = now ? now : 1u;
            TD5_LOG_I(LOG_TAG, "position pop: view=%d gained -> P%d", view, pos + 1);
        }
    }

#ifndef TD5RE_RELEASE
    /* QA harness: TD5RE_HUD_POS_POP_TEST=1 retriggers the pop as soon as it
     * settles, so the animation can be framedumped without having to catch a
     * real overtake. Dev builds only; never affects a shipped race. */
    if (s_pos_pop_start[view] == 0u &&
        td5_env_int("TD5RE_HUD_POS_POP_TEST", 0, 0, 1))
        s_pos_pop_start[view] = now ? now : 1u;
#endif

    if (s_pos_pop_start[view] == 0u) return 1.0f;

    uint32_t dur = (uint32_t)hud_position_pop_ticks();
    uint32_t age = now - s_pos_pop_start[view];
    if (age >= dur) { s_pos_pop_start[view] = 0u; return 1.0f; }

    /* Ease: full size instantly, then decay back over the window (a half sine
     * would peak late and read as a wobble; the snap-then-settle reads as a
     * "punch"). t goes 1 -> 0. */
    float t = 1.0f - ((float)age / (float)dur);
    return 1.0f + ((float)hud_position_pop_pct() / 100.0f) * t * t;
}

/* [COP-CHASE HUD 2026-06-21] Tunables for the cop-chase HUD polish:
 *   TD5RE_COPCHASE_HUD_SCALE = ARRESTS/POINTS readout size, percent (default 135).
 *   TD5RE_COPCHASE_VECTOR    = 1 (default) draws the suspect chase indicator as
 *                              the faithful cyan down-ARROW + red→green bust BAR in
 *                              crisp vector geometry; 0 = the legacy DAMAGE sprites. */
static float copchase_hud_text_scale(void) {
    static float cached = -1.0f;
    if (cached < 0.0f) {
        const char *e = getenv("TD5RE_COPCHASE_HUD_SCALE");
        int pct = e ? atoi(e) : 135;
        if (pct < 50)  pct = 50;
        if (pct > 400) pct = 400;
        cached = (float)pct / 100.0f;
    }
    return cached;
}
static int td5_hud_copchase_vector_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = td5_env_flag_on("TD5RE_COPCHASE_VECTOR");
    }
    return cached;
}
/* [COP CHASE STATUS BARS 2026-06-25] When ON (default), the bust-progress indicator
 * is drawn over EVERY live suspect at once (not just the single last-rammed slot),
 * shrinks with camera distance like the MP name labels, and is HIDDEN once that
 * suspect is arrested. TD5RE_COPCHASE_MULTI_BAR=0 reverts to the faithful single
 * fixed-size indicator on the last-rammed suspect. */
static int td5_copchase_multi_bar_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = td5_env_flag_on("TD5RE_COPCHASE_MULTI_BAR");
    }
    return cached;
}

/* [COP CHASE ARROW-ON-HIT 2026-06-27] The bust ARROW/indicator only shows over a
 * suspect for this many sim-ticks (30Hz) after you crash into it — user: the
 * arrow should appear when you ram a car, not persist over every suspect. Returns
 * the window in ticks (default 45 ≈ 1.5s). TD5RE_COPCHASE_ARROW_TICKS overrides;
 * set it to 0 to disable the gate entirely (revert to the persistent indicator). */
static int td5_copchase_arrow_window_ticks(void) {
    static int cached = -2;
    if (cached == -2) {
        cached = td5_env_int("TD5RE_COPCHASE_ARROW_TICKS", 45, 0, 1000000000);
    }
    return cached;
}

/* [HUD TTF SWAP 2026-06-05] The in-race HUD overlay text renders in the menu's
 * SECONDARY native face (Rajdhani, td5_hudfont_*) when loaded, instead of the
 * HUD-font SDF / tpage5 bitmap. Like the pause menu, the HUD text path is
 * FIXED-pixel (the original 8x12-cell layout, unscaled in g_render_width_f
 * space), so glyphs are naturally square — no 4:3 lock. Advances come from the
 * TTF so layout self-sizes; both the flush (centring) and hud_text_width (FPS
 * right-anchor) use the SAME advances so positions stay consistent. Sizes are in
 * HUD design px (the ~12px-tall cell). Tunable:
 *   CAP      = cap height px (orig caps were ~11 in the 12px cell)
 *   BASELINE = px from the queued cell-top y down to the baseline. */
#define HUD_TTF_CAP       11.0f
#define HUD_TTF_BASELINE  11.0f

/* ========================================================================
 * QueueRaceHudFormattedText (0x428320)
 *
 * Printf-style text queue. Characters are remapped through the glyph
 * table and built into sprite quads for batch rendering.
 * ======================================================================== */

void td5_hud_queue_text(int font_index, int x, int y, int centered,
                         const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    int len = (int)strlen(buf);

    /* Consume the one-shot size multiplier (1.0 unless a caller bumped it). */
    float scl_mul = s_hud_next_text_scale;
    s_hud_next_text_scale = 1.0f;

    /* VectorUI: record the raw ASCII string for crisp rendering at flush — via
     * the native HUD TTF (Rajdhani) when loaded, else the HUD-font SDF. The
     * original glyph table / char remap is applied in the SDF path; the TTF path
     * renders the ASCII codepoints directly. */
    if (g_td5.ini.vector_ui && (td5_hudfont_ready() || td5_vui_hudfont_page() >= 0)) {
        int n = (int)(sizeof(s_hud_vui_text) / sizeof(s_hud_vui_text[0]));
        if (s_hud_vui_text_count < n) {
            HudVuiText *e = &s_hud_vui_text[s_hud_vui_text_count++];
            /* [HUD high-DPI 2026-06-14] Scale the glyph size with the window and
             * re-anchor the position to the pane corner so labels/timers grow
             * inside the pane instead of off-screen. scale==1.0 => byte-identical
             * to the old fixed-pixel layout. */
            float fx = (float)x, fy = (float)y;
            e->scale = hud_active_text_scale() * scl_mul;
            hud_scale_text_pos(&fx, &fy, centered, e->scale);
            e->x = fx;  e->y = fy;  e->centered = centered;
            strncpy(e->s, buf, sizeof(e->s) - 1);
            e->s[sizeof(e->s) - 1] = '\0';
        }
        return;
    }

    if (s_queued_glyph_count + len > TD5_HUD_MAX_TEXT_GLYPHS) {
        return; /* overflow guard */
    }

    /* Select glyph table for font index (only font 0 used in race HUD). Only
     * TD5_HUD_FONT_TABLES tables are allocated, so an index past them would read
     * beyond the block: every caller passes 0, and anything else is held to 0. */
    if (font_index < 0 || font_index >= TD5_HUD_FONT_TABLES) font_index = 0;
    int font_offset = font_index * TD5_HUD_GLYPH_TABLE_SIZE;
    TD5_GlyphRecord *glyphs = (TD5_GlyphRecord *)((uint8_t *)s_glyph_table + font_offset);
    int tex_page = hud_glyph_table_get_page(glyphs);

    /* Remap characters through ASCII table */
    for (int i = 0; i < len; i++) {
        uint8_t c = (uint8_t)buf[i];
        buf[i] = (char)s_char_remap[c & 0x7F];
    }

    /* [#10 BITMAP HUD-TEXT DPI 2026-06-15] Scale the bitmap glyphs with the window
     * the SAME way the VectorUI path (above) already does, so the per-pane
     * POSITION/TIME labels grow with DPI like the speedo/minimap instead of
     * staying at their native cell size. sc==1.0 (knob off, or scaling disabled)
     * reproduces the legacy fixed-pixel layout byte-for-byte. The start position
     * is re-anchored to the pane corner/centre by the same hud_scale_text_pos used
     * by the VectorUI branch. */
    float sc = (hud_text_dpi_on() ? hud_active_text_scale() : 1.0f) * scl_mul;
    float cursor_x = (float)x;
    float cursor_y = (float)y;
    if (sc != 1.0f) {
        hud_scale_text_pos(&cursor_x, &cursor_y, centered, sc);
    }

    if (centered) {
        float total_w = 0.0f;
        for (int i = 0; i < len; i++) {
            uint8_t gi = (uint8_t)buf[i];
            total_w += glyphs[gi].width;
        }
        /* Total advance = sum of widths + (len-1) spacing pixels (scaled). */
        cursor_x -= ((float)(len - 1) + total_w) * 0.5f * sc;
    }

    /* Build a sprite quad for each glyph */
    uint8_t *quad_ptr = s_text_quad_buf + s_queued_glyph_count * TD5_HUD_GLYPH_QUAD_SIZE;

    for (int i = 0; i < len; i++) {
        uint8_t gi = (uint8_t)buf[i];
        TD5_GlyphRecord *g = &glyphs[gi];
        float gw = g->width * sc, gh = g->height * sc;

        hud_build_quad(
            quad_ptr,
            0,                          /* mode: standard */
            tex_page,
            cursor_x, cursor_y,                       /* top-left */
            cursor_x + gw, cursor_y + gh,             /* bottom-right (scaled) */
            g->atlas_u, g->atlas_v,                    /* UV top-left */
            g->atlas_u + g->width, g->atlas_v + g->height, /* UV bottom-right */
            0xFFFFFFFF,                 /* white diffuse */
            HUD_DEPTH
        );

        cursor_x += (g->width + 1.0f) * sc;
        quad_ptr += TD5_HUD_GLYPH_QUAD_SIZE;
    }

    s_queued_glyph_count += len;
}

/* ========================================================================
 * FlushQueuedRaceHudText (0x428570)
 *
 * Iterates all queued glyph quads and submits them to the translucent
 * pipeline, then resets the queue.
 *
 * [CONFIRMED @ 0x00428570 FlushQueuedRaceHudText; L5 sweep 2026-05-21]
 *   Byte-faithful: walk g_hudGlyphQueueBuf with stride 0xB8 (0x5C ushort),
 *   SubmitImmediateTranslucentPrimitive per quad, reset count to 0. Port's
 *   while(>0) handles the count==0 case orig guards explicitly — semantic
 *   identity preserved.
 * ======================================================================== */

void td5_hud_flush_text(void)
{
    /* Native HUD TTF (Rajdhani): render the recorded strings in the menu's
     * secondary face. Fixed-pixel layout (glyphs are square, no aspect lock);
     * advances + centring come from the TTF, matching hud_text_width. Each glyph
     * quad is pixel-snapped so the small fixed-size text stays crisp under linear
     * sampling. Takes priority over the SDF/bitmap when the TTF is loaded. */
    if (g_td5.ini.vector_ui && s_hud_vui_text_count > 0 && td5_hudfont_ready()) {
        static int s_logged_hud_ttf = 0;
        if (!s_logged_hud_ttf) {
            s_logged_hud_ttf = 1;
            TD5_LOG_I(LOG_TAG, "HUD text: native TTF active (cap=%.1f baseline=%.1f)",
                      (double)HUD_TTF_CAP, (double)HUD_TTF_BASELINE);
        }
        /* pass 1: rasterise every glyph into the shared atlas, then ONE upload.
         * [HUD high-DPI 2026-06-14] cap scales per entry so larger windows get a
         * proportionally larger race font (cap*scale rounds to the cache key). */
        for (int i = 0; i < s_hud_vui_text_count; i++) {
            HudVuiText *e = &s_hud_vui_text[i];
            float cap = HUD_TTF_CAP * e->scale;
            for (int k = 0; e->s[k]; k++) { td5_glyph g; td5_hudfont_get((unsigned char)e->s[k], cap, &g); }
        }
        td5_font_flush_uploads();
        /* pass 2: lay out + draw (cache hits) */
        for (int i = 0; i < s_hud_vui_text_count; i++) {
            HudVuiText *e = &s_hud_vui_text[i];
            const char *s = e->s;
            float cap = HUD_TTF_CAP * e->scale;
            float total_w = 0.0f;
            for (int k = 0; s[k]; k++) total_w += td5_hudfont_advance((unsigned char)s[k], cap);
            float cx = e->x;
            if (e->centered) cx -= total_w * 0.5f;
            float baseline = e->y + HUD_TTF_BASELINE * e->scale;
            for (int k = 0; s[k]; k++) {
                td5_glyph g; td5_hudfont_get((unsigned char)s[k], cap, &g);
                if (g.valid && g.w > 0.0f) {
                    float gx = (float)(int)(cx + g.xoff + 0.5f);
                    float gy = (float)(int)(baseline + g.yoff + 0.5f);
                    td5_vui_quad(gx, gy, g.w, g.h, 0xFFFFFFFFu, g.page, g.u0, g.v0, g.u1, g.v1);
                }
                cx += g.advance;
            }
        }
        s_hud_vui_text_count = 0;
    } else
    /* VectorUI: render the recorded strings via the HUD-font SDF atlas, reusing
     * the ORIGINAL glyph table (typeface, per-glyph widths, char remap, centered
     * math, +1 spacing) -- identical layout to the bitmap path, just crisp. */
    if (g_td5.ini.vector_ui && td5_vui_hudfont_page() >= 0 && s_hud_vui_text_count > 0) {
        int page = td5_vui_hudfont_page();
        TD5_GlyphRecord *glyphs = s_glyph_table;   /* font 0 */
        const float INV = 1.0f / 256.0f;           /* SDF page is 256x256, texel UVs */
        for (int i = 0; i < s_hud_vui_text_count; i++) {
            HudVuiText *e = &s_hud_vui_text[i];
            int len = (int)strlen(e->s);
            float total_w = 0.0f;
            for (int k = 0; k < len; k++) {
                uint8_t gi = s_char_remap[(uint8_t)e->s[k] & 0x7F];
                total_w += glyphs[gi].width;
            }
            /* [HUD high-DPI 2026-06-14] scale glyph size + advance by e->scale. */
            float sc = e->scale;
            float cx = e->x;
            if (e->centered) cx -= ((float)(len - 1) + total_w) * 0.5f * sc;
            for (int k = 0; k < len; k++) {
                uint8_t gi = s_char_remap[(uint8_t)e->s[k] & 0x7F];
                TD5_GlyphRecord *g = &glyphs[gi];
                float u0 = g->atlas_u * INV,                v0 = g->atlas_v * INV;
                float u1 = (g->atlas_u + g->width)  * INV,  v1 = (g->atlas_v + g->height) * INV;
                td5_vui_msdf_quad(cx, e->y, g->width * sc, g->height * sc, 0xFFFFFFFFu, page, u0, v0, u1, v1);
                cx += (g->width + 1.0f) * sc;
            }
        }
        s_hud_vui_text_count = 0;
    }

    uint8_t *ptr = s_text_quad_buf;
    int count = s_queued_glyph_count;

    while (count > 0) {
        hud_submit_quad(ptr);
        ptr += TD5_HUD_GLYPH_QUAD_SIZE;
        count--;
    }

    s_queued_glyph_count = 0;
}

/* [removed 2026-06-05] hud_text_width() was added in S12 solely to right-anchor
 * the FPS/MS counter to the screen's right edge. The counter now draws top-LEFT
 * at a fixed x=8 (below the POSITION label), so the width measurement is no
 * longer needed and the helper was removed to avoid an unused-function warning.
 * (Master's TTF-aware revision of it, 48d480c, only served that same right-anchor
 * caller, which this change replaces — so nothing else depends on it.) */

/* ========================================================================
 * InitializeRaceOverlayResources (0x4377B0)
 *
 * Allocates HUD primitive storage, sets visibility bitmask based on
 * race mode, and loads the fade/divider sprites.
 *
 * [CONFIRMED @ 0x004377B0] — Ghidra-verified: orig allocates 0x1148 bytes
 * via HeapAllocTracked, splits into two halves with the secondary view
 * pointer at +0x229*4 (= 0x894 bytes offset, matching port s_hud_prim_storage
 * +0x894 at line 1158). Bitmask construction mirrors orig: race_mode==0 path
 * writes 0x80000000 (replay banner) when g_replayModeFlag==0 (port: same
 * inverted convention); race_mode!=0 path ORs bits 4|0x10|0x40|0x20|8
 * (port: TD5_HUD_SPEEDOMETER|UTURN|METRIC|RESERVED_5|RESERVED_3 — bits
 * 4|0x10|0x40|0x20|8) then conditionally adds 1|2 for position/lap timers
 * driven by g_raceOverlayPresetMode (port: g_game_type with semantic-
 * equivalent gating). Bit 0x80 (total-timer) under preset 2 with special-
 * encounter gate matches port lines 1191-1193 (g_game_type==2 with
 * race_rule_variant 0/4). Bits 0x80|0x100 for preset 4 matches port lines
 * 1194-1196. Circuit-lap bit 0x200 at lines 1199-1201 matches orig
 * gTrackIsCircuit gate at LAB_004378c9. FADEWHT atlas lookup + 5-element
 * fade-quad build + COLOURS split-screen divider builds all match.
 *
 * [ARCH-DIVERGENCE: BuildSpriteQuadTemplate D3D3 scratch → hud_build_quad
 *  D3D11 buffer] — orig writes 4-vertex packed quads into the scratch ring
 *  at gHudFadeQuadTemplateArray + i*0xB8 via BuildSpriteQuadTemplate (D3D3
 *  immediate-mode FVF); port writes equivalent geometry into the s_fade_quads
 *  array via hud_build_quad (D3D11 vertex stream). Same geometry, different
 *  submission model. Documented class-level in td5_hud_render_overlays
 *  comment lines 1878-1885. L5 promotion sweep 2026-05-21.
 * ======================================================================== */

void td5_hud_init_overlay_resources(int race_mode, int string_table_offset)
{
    /* [I18N] Static-init tables can't hold TR() calls, so refresh a translated
     * shadow of the position/label table on every race init (the language
     * can't change mid-race; catalog pointers stay valid until a switch). */
    static const char *s_tr_position_strings[26];
    for (int ts = 0; ts < 26; ts++)
        s_tr_position_strings[ts] = td5_tr(s_default_position_strings[ts]);
    if (g_position_strings == s_default_position_strings ||
        g_position_strings == s_tr_position_strings)
        g_position_strings = s_tr_position_strings;

    /* Set string table based on game mode offset */
    s_hud_string_table = g_position_strings + string_table_offset * 13;
    s_is_first_player = (string_table_offset == 0) ? 1 : 0;

    for (int v = 0; v < MAX_HUD_VIEWS; v++)
        s_wrong_way_counter[v] = 0;

    for (int v = 0; v < MAX_HUD_VIEWS; v++)
        s_overrev_since_ms[v] = 0u;   /* clear over-rev warning state per race */

    /* Allocate per-view HUD primitive storage [PORT ENHANCEMENT: N-way split].
     * Each view's flag word + quad block lives at +v*0x894 (orig +0x229*4).
     * Allocate room for every pane so views >=2 don't deref an uninitialised
     * flag pointer (the legacy code only set s_hud_flags[0]/[1]). */
    s_hud_prim_storage = (uint8_t *)td5_game_heap_alloc(
        (size_t)MAX_HUD_VIEWS * HUD_VIEW_BLOCK);
    for (int v = 0; v < MAX_HUD_VIEWS; v++)
        s_hud_flags[v] = &s_hud_flag_words[v];   /* dedicated array — never clobbered by quad spill */

    /* Set visibility bitmask based on race mode */
    if (race_mode == 0) {
        /* race_mode==0 is passed only for View Replay or benchmark (orig
         * InitializeRaceOverlayResources param_1==0). The replay sub-path lights
         * the flashing "REPLAY" banner (bit 0x80000000); benchmark shows nothing.
         * [CONFIRMED orig @0x437805: param_1==0 && view_z==0.0 (NOT benchmark)
         *  → flags=0x80000000; else flags=0.] The previous port keyed this on
         * g_replay_mode==0, which (combined with the caller hardcoding race_mode=1)
         * left the banner permanently dead and showed "DEMO MODE" during replay. */
        /* [PORT: N-way] write the flag word for every pane, not just 0/1. */
        for (int hv = 0; hv < MAX_HUD_VIEWS; hv++)
            *s_hud_flags[hv] = (!g_td5.benchmark_active) ? TD5_HUD_REPLAY_BANNER : 0;
    } else {
        /* Active race mode -- build bitmask */
        uint32_t flags = TD5_HUD_SPEEDOMETER
                       | TD5_HUD_UTURN_WARNING
                       | TD5_HUD_METRIC_DIGITS
                       | TD5_HUD_RESERVED_5
                       | TD5_HUD_RESERVED_3;

        /* Position label and lap timers for most modes.
         * [COP CHASE 2026-06-27] Cop chase is checked FIRST so it wins over the
         * generic game_type 0/1/2 branch. SP cop chase is game_type==8; LOCAL MP
         * cop chase reuses the wanted-mode machinery WITHOUT setting game_type==8
         * (td5_game.c:1802) — so key off g_td5.wanted_mode_enabled, which both
         * paths set. This is why MP cop chase used to fall into the generic branch
         * and wrongly show "1ST/2ND" position with no arrest counter. The orig
         * preset-4 bitmask OMITS the race POSITION label (0x01) + per-racer LAP
         * TIMERS (0x02) and adds the total timer (0x80) + bust/arrest counter
         * (0x100) [CONFIRMED InitializeRaceOverlayResources @ 0x004378a9]. */
        if (g_game_type == 8 || g_td5.wanted_mode_enabled) {
            flags |= TD5_HUD_TOTAL_TIMER | TD5_HUD_LAP_COUNTER;
            TD5_LOG_I(LOG_TAG,
                      "overlay flags: cop chase (game_type=%d wanted=%d) — no "
                      "position/lap-timers, arrest counter on",
                      g_game_type, g_td5.wanted_mode_enabled);
        } else if (g_game_type == 7) {
            /* Time Trial (preset 3 @ 0x004377B0): no flag-driven timers.
             * The main TIME readout is emitted from td5_hud_draw_status_text
             * (DrawRaceStatusText @ 0x00439B70), not from the overlay bitmask. */
            TD5_LOG_I(LOG_TAG, "overlay flags: time-trial (game_type=7) baseline only");
        } else if (g_game_type == 2 || g_game_type == 0 || g_game_type == 1) {
            flags |= TD5_HUD_POSITION_LABEL | TD5_HUD_LAP_TIMERS;
        } else if (g_game_type == 5) {
            if (g_special_encounter == 0) {
                flags |= TD5_HUD_POSITION_LABEL | TD5_HUD_LAP_TIMERS;
            }
        } else {
            flags |= TD5_HUD_POSITION_LABEL | TD5_HUD_LAP_TIMERS;
        }

        /* Total timer for time-attack / checkpoint modes */
        if (g_game_type == 2) {
            if (g_race_rule_variant == 0 || g_race_rule_variant == 4) {
                flags |= TD5_HUD_TOTAL_TIMER;
            }
        }
        if (g_game_type == 4) {
            flags |= TD5_HUD_TOTAL_TIMER | TD5_HUD_LAP_COUNTER;
        }

        /* Circuit lap count for circuit tracks */
        if (g_track_is_circuit != 0 && g_game_type != 3) {
            flags |= TD5_HUD_CIRCUIT_LAPS;
        }

        /* [GEO FREE ROAM F2-A] roam shows the speedometer only: no position, lap timers /
         * counters, total timer, metric digits (odometer / checkpoint timer read the span)
         * or U-turn warning (reads the span and the route table). The minimap is gated
         * in td5_hud_render_minimap. */
        if (td5_roam_active())    /* [HF] + the U-turn flag: in roam it only draws the route-driven WRONG WAY */
            flags = TD5_HUD_SPEEDOMETER | TD5_HUD_UTURN_WARNING | TD5_HUD_RESERVED_5 | TD5_HUD_RESERVED_3;

        /* [PORT: N-way] every pane shows the same HUD element set. */
        for (int hv = 0; hv < MAX_HUD_VIEWS; hv++)
            *s_hud_flags[hv] = flags;
    }

    /* Load FADEWHT sprite for screen-fade overlays */
    s_fadewht_atlas = td5_asset_find_atlas_entry(NULL, "FADEWHT");
    hud_log_atlas_status("FADEWHT", s_fadewht_atlas);

    float fu0 = (float)s_fadewht_atlas->atlas_x + 0.5f;
    float fv0 = (float)s_fadewht_atlas->atlas_y + 0.5f;
    int   ftex = s_fadewht_atlas->texture_page;

    for (int i = 0; i < 5; i++) {
        hud_build_quad(
            &s_fade_quads[i],
            0, ftex,
            0.0f, 0.0f, 0.0f, 0.0f,  /* positions filled at render time */
            fu0, fv0, fu0, fv0,
            0xFFFFFFFF,
            HUD_DEPTH2
        );
    }

    /* Initialize radial pulse to inactive */
    s_radial_pulse_progress = -1.0f;

    /* Split-screen divider bars */
    if (g_split_screen_mode != 0) {
        TD5_AtlasEntry *colours = td5_asset_find_atlas_entry(NULL, "COLOURS");
        hud_log_atlas_status("COLOURS", colours);
        float cu0 = (float)colours->atlas_x + 0.5f;
        float cv0 = (float)colours->atlas_y + 0.5f;
        int   ctex = colours->texture_page;

        /* Horizontal divider (for left/right split) */
        hud_build_quad(
            &s_divider_quad_h,
            0, ctex,
            -1.0f, g_render_height_f * 0.5f,
            1.0f, g_render_height_f * 0.5f,
            cu0, cv0, cu0, cv0,
            0xFFFFFFFF, HUD_DEPTH2
        );

        /* Vertical divider (for top/bottom split) */
        hud_build_quad(
            &s_divider_quad_v,
            0, ctex,
            g_render_width_f * 0.5f, -1.0f,
            g_render_width_f * 0.5f, 1.0f,
            cu0, cv0, cu0, cv0,
            0xFFFFFFFF, HUD_DEPTH2
        );
    }
}

/* ========================================================================
 * InitializeRaceHudLayout (0x437BA0)
 *
 * Computes scale factors and per-view viewport bounds. Loads all sprite
 * atlas entries for HUD elements and builds their quad templates.
 *
 * [CONFIRMED @ 0x00437BA0] — Ghidra-verified scale math: g_hudPrimaryScaleX =
 * g_renderWidthF * _DAT_0045d64c (= 1/640); g_hudPrimaryScaleY =
 * g_renderHeightF * _DAT_0045d6ec (= 1/480) — port lines 1273-1274 emit
 * the same constants. Viewport-mode dispatch matches:
 *   mode 0: single full-screen (orig sets vp_left=W*-0.5, vp_right=W*0.5
 *           with centered coords; port sets [0..W] in pixel-space)
 *   mode 1: left/right split (scales halved on X)
 *   mode 2: top/bottom split (scales halved on Y)
 * Per-view derivation loop at 0x437C70 (puVar7 += 0xE) matches port loop
 * at lines 1339-1349 (TD5_HudViewLayout stride). Atlas lookups follow the
 * same order: numbers, SEMICOL, SPEEDO, SPEEDOFONT, GEARNUMBERS, UTURN,
 * REPLAY. SPEEDO quad offsets (gHudCurrentFlagsPtr + 4 / +0xBC / +0x39C
 * / +0x67C / +0x7EC) align with port's view_base offsets in the master
 * dispatcher comment block lines 1799-1854.
 *
 * [ARCH-DIVERGENCE: centered-coord BuildSpriteQuadTemplate scratch →
 *  pixel-space hud_build_quad; per-view layout struct vs DAT_004B1160-
 *  stride table] — orig stores 14 floats per view at DAT_004B1160 + v*0xE
 *  (pfVar5 at 0x437D8B); port uses named TD5_HudViewLayout struct with
 *  scale_x/scale_y/vp_int_X/center_X/half_X. Equivalent storage. Orig also
 *  emits centered-origin coords consumed by BuildSpriteQuadTemplate which
 *  internally adds screen_center; port emits pixel-space coords directly to
 *  D3D11. Documented class-level in render_overlays comment lines 1887-1894.
 *  L5 promotion sweep 2026-05-21.
 * ======================================================================== */

void td5_hud_init_layout(void)
{
    td5_hud_reset_position_pop();   /* [W5] per-race position-pop state */

    /* Load numbers atlas (used by metric display) */
    s_numbers_atlas = td5_asset_find_atlas_entry(NULL, "numbers");
    hud_log_atlas_status("numbers", s_numbers_atlas);

    /* Compute base scale factors. [S01 2026-06-04] Use a UNIFORM scale (the
     * smaller of the two axes) for HUD element SIZING so round elements — speedo
     * dial, tach, minimap grid, gauges — stay circular on non-4:3 / widescreen
     * windows instead of stretching. Element POSITIONS still use the full per-view
     * vp_* bounds below, so the HUD stays pinned to the correct screen corners. At
     * 4:3 sx==sy, so this is a no-op (byte-identical to the original layout). */
    s_scale_x = g_render_width_f * (1.0f / 640.0f);
    s_scale_y = g_render_height_f * (1.0f / 480.0f);
    {
        float uniform_scale = (s_scale_x < s_scale_y) ? s_scale_x : s_scale_y;
        s_scale_x = uniform_scale;
        s_scale_y = uniform_scale;
    }

    /* Set up per-view layout in pixel-space coordinates.
     *
     * The original binary uses a centered coordinate system where origin is
     * the screen center (vp_left = -width/2, vp_right = +width/2).
     * BuildSpriteQuadTemplate @ 0x432BD0 adds screen_center to each vertex
     * before submitting to hardware.  Our source port submits vertices
     * directly to D3D11 without that centering step, so all HUD positions
     * must be in pixel-space (vp_left = 0, vp_right = width). */
    /* [PORT ENHANCEMENT] N-way HUD layout, driven by g_td5.viewport_count
     * (the live pane count) over the shared split grid. */
    int views = g_td5.viewport_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;
    s_view_count = views;

    /* Pane rects come from td5_game_get_pane_rect — the SAME function that
     * places the 3D viewports — so HUD panes align with the rendered panes by
     * construction (including the integer pane-size truncation). A uniform
     * per-pane scale (min of the pane's width/height fraction) keeps HUD
     * element aspect inside each pane; the grid is uniform, so pane 0's
     * fractions hold for every pane. (Single view: full target, sfrac=1.) */
    /* [W5 PER-PANE HUD SCALE 2026-09-29] Fit the 640x480 HUD design directly
     * into the PANE, i.e. min(pane_w / 640, pane_h / 480), instead of taking the
     * whole-window fit and then multiplying by the pane's area fraction.
     *
     * The old form was `min(W/640, H/480) * min(pane_w/W, pane_h/H)`, which
     * takes the limiting axis of the WINDOW and the limiting axis of the PANE
     * independently. When those are different axes it under-scales: on 1920x1080
     * with a LEFT|RIGHT 2-player split (pane 960x1080) it gave 2.25 * 0.5 =
     * 1.125 where the pane can carry min(1.5, 2.25) = 1.5, so the speedo and
     * minimap were a third smaller than the pane allowed. On a TOP/BOTTOM split
     * (the 2-player default) and on 2x2 both forms agree exactly, so those
     * layouts are unchanged. Single view is identical to before by definition.
     * Element POSITIONS still come from the per-view vp_* bounds below. */
    {
        int px, py, pw, ph;
        td5_game_get_pane_rect(views, 0, g_td5.render_width, g_td5.render_height,
                               &px, &py, &pw, &ph);
        float fx = (float)pw * (1.0f / 640.0f);
        float fy = (float)ph * (1.0f / 480.0f);
        float pane_scale = (fx < fy) ? fx : fy;   /* uniform fit inside the pane */
        s_scale_x = pane_scale;
        s_scale_y = pane_scale;
        TD5_LOG_I(LOG_TAG,
                  "hud layout: views=%d pane=%dx%d scale=%.3f (was %.3f)",
                  views, pw, ph, pane_scale,
                  ((g_render_width_f * (1.0f / 640.0f) < g_render_height_f * (1.0f / 480.0f))
                       ? g_render_width_f * (1.0f / 640.0f)
                       : g_render_height_f * (1.0f / 480.0f)) *
                      (((float)pw / g_render_width_f < (float)ph / g_render_height_f)
                           ? (float)pw / g_render_width_f
                           : (float)ph / g_render_height_f));
    }
    for (int v = 0; v < views; v++) {
        int px, py, pw, ph;
        /* [#9 2026-06-15] Place pane v's HUD overlays in the grid CELL that pane v
         * actually renders into (the position screen permutes panes across cells),
         * so each pane's speedo/timer/minimap sit over the right viewport rather
         * than the identity cell v. td5_game_get_pane_cell returns v when the
         * layout fix is off / no permutation committed, so this is byte-identical
         * for AutoRace / the harness / non-positioned MP. */
        int cell = td5_game_get_pane_cell(views, v);
        td5_game_get_pane_rect(views, cell, g_td5.render_width, g_td5.render_height,
                               &px, &py, &pw, &ph);
        s_view_layout[v].scale_x  = s_scale_x;
        s_view_layout[v].scale_y  = s_scale_y;
        s_view_layout[v].vp_left   = (float)px;
        s_view_layout[v].vp_right  = (float)(px + pw);
        s_view_layout[v].vp_top    = (float)py;
        s_view_layout[v].vp_bottom = (float)(py + ph);
    }

    /* Compute derived viewport values for each view.
     * center_x/center_y = viewport center in pixel coords.
     * half_width = center_x (used by text centering code as horizontal pivot).
     * vp_int_* = pixel-space edges (same as vp_* for our pipeline). */
    for (int v = 0; v < s_view_count; v++) {
        TD5_HudViewLayout *vl = &s_view_layout[v];
        vl->center_x    = (vl->vp_left  + vl->vp_right)  * 0.5f;
        vl->center_y    = (vl->vp_top   + vl->vp_bottom) * 0.5f;
        vl->half_width  = vl->center_x;   /* used as horizontal pivot for text */
        vl->half_height = vl->center_y;
        vl->vp_int_left   = vl->vp_left;
        vl->vp_int_top    = vl->vp_top;
        vl->vp_int_right  = vl->vp_right;
        vl->vp_int_bottom = vl->vp_bottom;
    }

    /* Load semicolon atlas */
    s_semicol_atlas = td5_asset_find_atlas_entry(NULL, "SEMICOL");
    hud_log_atlas_status("SEMICOL", s_semicol_atlas);

    /* Build per-view HUD element quads */
    s_cur_view = 0;
    for (int v = 0; v < s_view_count; v++) {
        s_cur_scale = (float *)&s_view_layout[v];
        s_cur_flags = s_hud_flags[v];

        float sx = s_view_layout[v].scale_x;
        float sy = s_view_layout[v].scale_y;
        float vp_r = s_view_layout[v].vp_int_right;
        float vp_b = s_view_layout[v].vp_int_bottom;
        float vp_l = s_view_layout[v].vp_int_left;
        float vp_t = s_view_layout[v].vp_int_top;

        /* [user 2026-06-13] Speedometer cluster +15%. All speedo elements are
         * anchored to the bottom-right corner via sx/sy offsets, so a scaled
         * ssx/ssy grows the dial+digits+gear uniformly about the corner; the
         * needle-render block applies the SAME 1.15 so everything stays aligned. */
        float ssx = sx * 1.15f;
        float ssy = sy * 1.15f;

        /* --- Speedometer dial --- */
        TD5_AtlasEntry *speedo = td5_asset_find_atlas_entry(NULL, "SPEEDO");
        if (v == 0) {
            hud_log_atlas_status("SPEEDO", speedo);
        }
        float speedo_x = vp_r - ssx * 96.0f - ssx * 16.0f;
        float speedo_y = vp_b - ssy * 96.0f - ssy * 8.0f;

        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;
        hud_build_quad(
            view_base + SPEEDO_QUAD_OFF,
            0, speedo->texture_page,
            speedo_x, speedo_y,
            speedo_x + ssx * 96.0f, speedo_y + ssy * 96.0f,
            (float)speedo->atlas_x + 0.5f,
            (float)speedo->atlas_y + 0.5f,
            (float)(speedo->atlas_x + speedo->width) - 0.5f,
            (float)(speedo->atlas_y + speedo->height) - 0.5f,
            0xFFFFFFFF, HUD_DEPTH
        );

        /* --- Speed digit font (SPEEDOFONT) --- */
        s_speedofont_atlas = td5_asset_find_atlas_entry(NULL, "SPEEDOFONT");
        if (v == 0) {
            hud_log_atlas_status("SPEEDOFONT", s_speedofont_atlas);
        }

        float font_glyph_w = ssx * 15.0f;
        float font_x_start = vp_r - ssx * 60.0f;
        float font_y = vp_b - ssy * 23.0f - ssy * 8.0f;

        /* Build 3 digit quads (ones, tens, hundreds -- right to left)
         * [DA-T3 audit 2026-05-22] orig step = font_glyph_w + 2.0f
         * (NOT +1.0f); orig height = sy * 23.0f (NOT sy * 24.0f) per
         * 0x00437BA0 layout 0x174/+0x22C/+0x2E4. */
        for (int d = 0; d < 3; d++) {
            float dx = font_x_start + (float)d * (font_glyph_w + 2.0f);
            hud_build_quad(
                view_base + SPEEDFONT_BASE_OFF + d * TD5_HUD_GLYPH_QUAD_SIZE,
                0, s_speedofont_atlas->texture_page,
                dx, font_y,
                dx + font_glyph_w, font_y + ssy * 23.0f,
                0.0f, 0.0f, 0.0f, 0.0f, /* UV set at render time per digit */
                0xFFFFFFFF, HUD_DEPTH
            );
        }

        /* --- Gear indicator (GEARNUMBERS) --- */
        s_gearnumbers_atlas = td5_asset_find_atlas_entry(NULL, "GEARNUMBERS");
        if (v == 0) {
            hud_log_atlas_status("GEARNUMBERS", s_gearnumbers_atlas);
        }

        float gear_x = vp_r - ssx * 32.0f;
        float gear_y = vp_b - ssy * 16.0f - ssy * 56.0f;

        hud_build_quad(
            view_base + GEAR_QUAD_OFF,
            0, s_gearnumbers_atlas->texture_page,
            gear_x, gear_y,
            gear_x + ssx * 16.0f, gear_y + ssy * 16.0f,
            0.0f, 0.0f, 0.0f, 0.0f, /* UV set at render time */
            0xFFFFFFFF, HUD_DEPTH
        );

        /* --- Metric digit quads (numbers atlas, 4 digits) ---
         * [DA-T3 audit 2026-05-22] Per InitializeRaceHudLayout @ 0x00437BA0
         * layout offsets +0x734/+0x454/+0x50C/+0x5C4:
         *   - glyph width = sx * 15 (was sx * 16) — anchor shifts left ~2.5px
         *   - y offset = vp_t + 12.0 raw px, NOT scaled by sy (preserves
         *     12px top inset across all resolutions)
         *   - glyph height = sx * 23 (orig quirk: sx not sy — yes really) */
        float metric_glyph_w = sx * 15.0f;
        float metric_x = s_view_layout[v].center_x - metric_glyph_w * 2.5f;
        float metric_y = vp_t + 12.0f;

        for (int d = 0; d < 4; d++) {
            float mdx = metric_x + (float)d * metric_glyph_w;
            /* These are built with UV-only mode since the atlas lookup is per-frame */
            hud_build_quad(
                view_base + 0x734 + d * TD5_HUD_GLYPH_QUAD_SIZE,
                0, s_numbers_atlas->texture_page,
                mdx, metric_y,
                mdx + metric_glyph_w, metric_y + sx * 23.0f,
                0.0f, 0.0f, 0.0f, 0.0f,
                0xFFFFFFFF, HUD_DEPTH
            );
        }

        /* --- Semicolon quad for timer display --- */
        hud_build_quad(
            view_base + NEEDLE_QUAD_OFF,
            0, s_semicol_atlas->texture_page,
            0.0f, 0.0f, 0.0f, 0.0f,
            (float)(s_semicol_atlas->atlas_x + 5),
            (float)(s_semicol_atlas->atlas_y + 1),
            (float)(s_semicol_atlas->atlas_x + 5),
            (float)(s_semicol_atlas->atlas_y + 1),
            0xFFFFFFFF, HUD_DEPTH
        );

        /* --- U-turn warning icon (UTURN, centered) --- */
        TD5_AtlasEntry *uturn = td5_asset_find_atlas_entry(NULL, "UTURN");
        if (v == 0) {
            hud_log_atlas_status("UTURN", uturn);
        }
        float uturn_half_x = sx * 64.0f * 0.5f;
        float uturn_half_y = sy * 64.0f * 0.5f;
        float uturn_cx = s_view_layout[v].center_x;
        float uturn_cy = s_view_layout[v].center_y;

        hud_build_quad(
            view_base + 0x67C,
            0, uturn->texture_page,
            uturn_cx - uturn_half_x, uturn_cy - uturn_half_y,
            uturn_cx + uturn_half_x, uturn_cy + uturn_half_y,
            (float)uturn->atlas_x + 0.5f,
            (float)uturn->atlas_y + 0.5f,
            (float)(uturn->atlas_x + uturn->width) - 0.5f,
            (float)(uturn->atlas_y + uturn->height) - 0.5f,
            0xFFFFFFFF, HUD_DEPTH
        );

        /* --- Replay banner (REPLAY, top-left) --- */
        TD5_AtlasEntry *replay = td5_asset_find_atlas_entry(NULL, "REPLAY");
        if (v == 0) {
            hud_log_atlas_status("REPLAY", replay);
        }
        float replay_x = sx * 16.0f + vp_l;
        float replay_y = sy * 16.0f + vp_t;

        hud_build_quad(
            view_base + 0x7EC,
            0, replay->texture_page,
            replay_x, replay_y,
            replay_x + sx * 60.0f, replay_y + sy * 60.0f,
            (float)replay->atlas_x + 0.5f,
            (float)replay->atlas_y + 0.5f,
            (float)(replay->atlas_x + replay->width) - 0.5f,
            (float)(replay->atlas_y + replay->height) - 0.5f,
            0xFFFFFFFF, HUD_DEPTH
        );

        s_cur_view++;
    }

    /* Initialize minimap */
    td5_hud_init_minimap_layout();
}

/* ========================================================================
 * BuildRaceHudMetricDigits (0x4397B0)
 *
 * Updates the metric digit display (speed, FPS, odometer, etc.) and
 * builds UV coordinates for the numbers atlas quads.
 * ======================================================================== */

int td5_hud_build_metric_digits(void)
{
    int actor_slot = g_actor_slot_map[s_cur_view];

    /* Select metric value based on display mode */
    switch (g_hud_metric_mode) {
    case TD5_METRIC_FINISH_TIMER:
        /* Original BuildRaceHudMetricDigits case 0 @ 0x004397d8:
         *   gHudMetricValue = (uint)(*(ushort *)(actor + 0x344) >> 8);
         * Reads the pending_finish_timer hi-byte (P2P countdown), NOT
         * the cumulative lap timer. The bit-0x40 dispatch is gated on
         * g_special_encounter so this only runs in P2P races. */
        s_metric_value = (uint32_t)actor_pending_finish_hi(actor_slot);
        break;
    case TD5_METRIC_FPS:
        s_metric_value = (uint32_t)(g_td5.instant_fps + 0.5f);
        break;
    case TD5_METRIC_ODOMETER: {
        /* 4-digit display, needs extra thousands digit quad */
        uint32_t raw = (uint32_t)actor_span_index(actor_slot);
        s_metric_value = raw % 10000;

        /* Build thousands digit UV */
        uint32_t d3 = s_metric_value / 1000;
        int col = (int)(d3 % 5);
        int row = (int)(d3 / 5);

        float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
        float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;

        /* Update the 4th digit quad UV */
        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;
        hud_build_quad(
            view_base + 0x734,
            0, s_numbers_atlas->texture_page,  /* mode 0: write screen positions every call (port has no layout-init step that mode=2 would rely on) */
            0.0f, 0.0f, 0.0f, 0.0f,
            u0, v0, u0 + 15.0f, v0 + 23.0f,
            0xFFFFFFFF, HUD_DEPTH
        );
        break;
    }
    case TD5_METRIC_BYTE_METRIC:
        s_metric_value = (uint32_t)actor_gear(actor_slot);
        break;
    default:
        g_hud_metric_mode = 3; /* wrap around */
        s_metric_value = 0;
        break;
    }

    /* Extract and display 3 digits (hundreds, tens, ones) */
    uint32_t val = s_metric_value % 1000;

    /* Screen positions — sprites are 16w × 24h. Top-center of view 0:
     * three digits side by side, hundreds left of tens left of ones,
     * total width 48px centered on the viewport half-width.
     *
     * The original initializes these positions during HUD layout setup
     * and the per-frame BuildRaceHudMetricDigits only updates UVs —
     * port has no equivalent layout step, so we set positions inline
     * each call. This is a known port-shape divergence; user-visible
     * result is identical (digits at the right place). */
    TD5_HudViewLayout *vl0 = &s_view_layout[0];
    float center_x = vl0->vp_left + vl0->half_width;
    /* [DMG BAR TOP-CENTRE 2026-07-02] digits position from view 0 (known port
     * shape, see above) -> shift below the damage bar with view 0's metrics. */
    float dy0 = vl0->vp_top + 8.0f + hud_top_center_shift_y(0);
    float dy1 = dy0 + 23.0f;
    float dx_h0 = center_x - 24.0f;  /* hundreds */
    float dx_t0 = center_x - 8.0f;   /* tens */
    float dx_o0 = center_x + 8.0f;   /* ones */

    /* Hundreds */
    {
        uint32_t d = val / 100;
        int col = (int)(d % 5);
        int row = (int)(d / 5);
        float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
        float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;

        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;
        hud_build_quad(
            view_base + 0x454,
            0, s_numbers_atlas->texture_page,  /* mode 0: write screen positions every call (port has no layout-init step that mode=2 would rely on) */
            dx_h0, dy0, dx_h0 + 15.0f, dy1,
            u0, v0, u0 + 15.0f, v0 + 23.0f,
            0xFFFFFFFF, HUD_DEPTH
        );
    }

    /* Tens */
    val = val % 100;
    {
        uint32_t d = val / 10;
        int col = (int)(d % 5);
        int row = (int)(d / 5);
        float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
        float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;

        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;
        hud_build_quad(
            view_base + 0x50C,
            0, s_numbers_atlas->texture_page,  /* mode 0: write screen positions every call (port has no layout-init step that mode=2 would rely on) */
            dx_t0, dy0, dx_t0 + 15.0f, dy1,
            u0, v0, u0 + 15.0f, v0 + 23.0f,
            0xFFFFFFFF, HUD_DEPTH
        );
    }

    /* Ones */
    {
        uint32_t d = val % 10;
        int col = (int)(d % 5);
        int row = (int)(d / 5);
        float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
        float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;

        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;
        hud_build_quad(
            view_base + 0x5C4,
            0, s_numbers_atlas->texture_page,  /* mode 0: write screen positions every call (port has no layout-init step that mode=2 would rely on) */
            dx_o0, dy0, dx_o0 + 15.0f, dy1,
            u0, v0, u0 + 15.0f, v0 + 23.0f,
            0xFFFFFFFF, HUD_DEPTH
        );
    }

    return 1;
}

/* ========================================================================
 * SetRaceHudIndicatorState (0x439B60)
 *
 * Sets the countdown/finish indicator digit for a view.
 * ======================================================================== */

void td5_hud_set_indicator_state(int view_index, int value)
{
    s_indicator_state[view_index] = value;
}

/* Forward decl: the TTF centred-digit helper is defined further down the file
 * (used by the countdown digit); the finishing-place digit below reuses it. */
static int hud_draw_centered_ttf_char(char ch, float cx, float cy,
                                      float cap_px, uint32_t color);

/* ========================================================================
 * Finishing-position center-screen digit (port enhancement, user 2026-05-30)
 *
 * Draws the player's finishing place as one BIG digit centered on the screen
 * during the race-end victory window. position is 1-based (1 = 1st). The
 * ORIGINAL shows the finishing position only on the post-race results screen
 * (BuildRaceResultsTable @ 0x0040a8c0) — this overlays it on the race view per
 * user request.
 *
 * [user 2026-06-24: "old number ... instead of the TTF"] Route the digit
 * through the native HUD TTF (Rajdhani — the SAME face as the race-start
 * countdown digit and the rest of the in-race vector text) instead of the
 * legacy NUMBERS bitmap atlas, which read as an "old" pixel digit clashing
 * with the TTF HUD. Cap height = the bitmap cell's 24px glyph at the view
 * scale, so the size is unchanged. Gated on the same TD5RE_COUNTDOWN_TTF knob
 * as the countdown digit; falls back to the NUMBERS bitmap quads below when the
 * font isn't ready / the knob is off.
 * ======================================================================== */
/* [round VC 2026-11-09] Monotonic count of finishing-place digit draws (one per
 * pane per frame), so a test can prove a mode shows NO place: read it at race
 * start and at the end, the delta is the frames the digit was on screen. */
static unsigned s_finish_pos_draws;
unsigned td5_hud_finish_position_draws(void) { return s_finish_pos_draws; }

void td5_hud_draw_finish_position(int position)
{
    s_finish_pos_draws++;
    if (position < 1) position = 1;
    if (position > 9) position = 9;   /* single digit (max 6 racers) */

    /* TTF path (preferred) — same helper the 3/2/1 countdown digit uses. */
    {
        int vw_t = (s_cur_view >= 0 && s_cur_view < s_view_count) ? s_cur_view : 0;
        float sy_t = s_view_layout[vw_t].scale_y;
        float cx_t = s_view_layout[vw_t].center_x;
        float cy_t = s_view_layout[vw_t].center_y;
        if (hud_countdown_ttf_on() &&
            hud_draw_centered_ttf_char((char)('0' + position), cx_t, cy_t,
                                       sy_t * 24.0f, 0xFFFFFFFFu)) {
            return;
        }
    }

    /* Bitmap fallback (original NUMBERS-atlas path). */
    if (!s_numbers_atlas) return;

    int digit = position;             /* NUMBERS cell index == digit glyph */
    int col = digit % 5;
    int row = digit / 5;
    float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
    float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;

    /* Same size as the in-race checkpoint indicator digit: a 16x24 NUMBERS cell
     * scaled by the view's HUD scale (sx,sy), centered on the screen.
     * [user 2026-05-30: number "has to be the same size as the checkpoint
     *  indicator number" and "in the middle of the screen".] The indicator
     *  (see td5_hud_render_overlays) draws sx*16 x sy*24 — match it exactly and
     *  drop the prior 1.5x blow-up that read "bigger than the indicator". */
    /* Draw in the CURRENT view's pane (s_cur_view), not always view 0, so each
     * split-screen viewport shows its OWN finishing-place digit when that
     * player finishes. [MP per-viewport finish 2026-06-13] */
    int vw = (s_cur_view >= 0 && s_cur_view < s_view_count) ? s_cur_view : 0;
    float sx = s_view_layout[vw].scale_x;
    float sy = s_view_layout[vw].scale_y;
    float w = 16.0f * sx;
    float h = 24.0f * sy;
    /* Center in HUD/view space (the indicator's basis), NOT g_td5.render_width —
     * HUD quads live in the per-view layout space (vp_left..vp_right), which is
     * what the checkpoint indicator centers on. Using g_td5.render_width put the
     * digit off-center because the backbuffer != HUD virtual width. */
    float cx = s_view_layout[vw].center_x;
    float cy = s_view_layout[vw].center_y;
    float x0 = cx - w * 0.5f;
    float y0 = cy - h * 0.5f;

    /* Drop-shadow pass: the same glyph in opaque black, offset down-right, so the
     * white digit stays readable over the white victory star (white-on-white) and
     * over bright scenery. [guards against the number "not being present" visually
     * once the star itself became white.] */
    static uint8_t s_finish_pos_shadow[0xB8];
    float off = (sx > 1.0f ? sx : 1.0f) * 2.0f;
    hud_build_quad(s_finish_pos_shadow, 0, s_numbers_atlas->texture_page,
                   x0 + off, y0 + off, x0 + w + off, y0 + h + off,
                   u0, v0, u0 + 15.0f, v0 + 23.0f,
                   0xFF000000, HUD_DEPTH);
    hud_submit_quad(s_finish_pos_shadow);

    static uint8_t s_finish_pos_quad[0xB8];
    hud_build_quad(s_finish_pos_quad, 0, s_numbers_atlas->texture_page,
                   x0, y0, x0 + w, y0 + h,
                   u0, v0, u0 + 15.0f, v0 + 23.0f,
                   0xFFFFFFFF, HUD_DEPTH);
    hud_submit_quad(s_finish_pos_quad);
}

/* ========================================================================
 * DrawRaceStatusText (0x439B70)
 *
 * Per-view text overlays: race status messages, wanted messages, time
 * trial timers, lap time comparisons.
 *
 * [CONFIRMED @ 0x00439B70] — Ghidra-verified: orig early-exits on
 * g_inputPlaybackActive!=0 (port: not gated — port handles replay through
 * the g_replay_mode path lines 1735-1742 below, equivalent semantics).
 * g_replayModeFlag!=0 path emits "DEMO MODE" centered at (vpL+0x10, vpT+0x10)
 * — port lines 1735-1742 match (vp_half_w, vp_top+16, alignment=1).
 * g_wantedModeEnabled && g_hudStatusTextEnabled && timer<300 branch emits
 * SUSPECT_IS_WANTED/ARMED_ROBBERY two-liner with flash gate at frame 0x10e
 * (=270) and even-frame mask — port lines 1745-1762 match exactly
 * (timer 270, & 1 == 0).
 * g_selectedGameType!=0 path emits "%s %02d:%02d.%03d" total timer at
 * (curLayout[10]+8, vpT+8, align=0) — port lines 1759-1786 emit at
 * (vp_int_left+8, vp_top+8) with the same MM:SS.HHH format.
 * Best-lap + best-race indicator paths at orig actorRuntimeState._808/_1712
 * with side-effect writes (_780_4_=0, _830_2_=0xfc00, _877_1_=1) — port
 * lines 1789-1816 implement the lap comparison + race-end check via
 * g_pending_finish_timer + g_actor_best_lap/best_race globals.
 *
 * [ARCH-DIVERGENCE: QueueRaceHudFormattedText (D3D3 deferred queue) →
 *  td5_hud_queue_text (D3D11 immediate); per-view layout array offset
 *  vs struct field access] — orig indexes g_hudCurrentLayoutPtr via
 *  [8]/[0xB]/[10] integer indexes into the 14-float layout table; port uses
 *  named fields vp_int_left/vp_int_top/half_width. Same memory semantics.
 *  Orig also writes side-effect actor-state clears (lap-time taken
 *  indicators); port handles these via td5_input clear paths. Documented
 *  class-level in render_overlays comment lines 1887-1894. L5 promotion
 *  sweep 2026-05-21.
 * ======================================================================== */

/* [COP-CHASE 2026-06-21] Draw one centred line of the wanted-objective banner in
 * the big HUD vector face at an EXPLICIT position (bypasses the queue_text DPI
 * scaling so it lands exactly where we want — upper-third, clear of the top-centre
 * score and the centre countdown digit). caps_cy = vertical centre of the caps. */
static void hud_draw_wanted_banner_line(float cx, float caps_cy, float cap,
                                        const char *s, uint32_t color) {
    for (int k = 0; s[k]; k++) { td5_glyph g; td5_hudfont_get((unsigned char)s[k], cap, &g); }
    td5_font_flush_uploads();
    float total_w = 0.0f;
    for (int k = 0; s[k]; k++) total_w += td5_hudfont_advance((unsigned char)s[k], cap);
    float baseline = caps_cy + cap * 0.5f;
    float pen = cx - total_w * 0.5f;
    float off = cap * (1.0f / 16.0f); if (off < 1.0f) off = 1.0f;
    for (int k = 0; s[k]; k++) {
        td5_glyph g; td5_hudfont_get((unsigned char)s[k], cap, &g);
        if (g.valid && g.w > 0.0f) {
            float gx = pen + g.xoff, gy = baseline + g.yoff;
            td5_vui_quad(gx + off, gy + off, g.w, g.h, 0xFF000000u, g.page, g.u0, g.v0, g.u1, g.v1);
            td5_vui_quad(gx, gy, g.w, g.h, color, g.page, g.u0, g.v0, g.u1, g.v1);
        }
        pen += g.advance;
    }
}

/* [ROUND 1011 C3] Draw one line of UTF-8 text, left-anchored at `x`.
 *
 * WHY A SEPARATE HELPER instead of td5_hud_queue_text. Every text path in this
 * file reads `(unsigned char)s[k]` -- one BYTE, one glyph. That is correct for
 * everything the HUD draws today, because the i18n catalog is decoded to
 * Latin-1 once at load. It is wrong for an OSM street name, which is UTF-8 at
 * runtime: "Azcuenaga" holds C3 A9 for its e-acute, and drawing those two
 * bytes as two Latin-1 glyphs (A-tilde, copyright sign) IS the reported
 * mojibake. So this decodes codepoints with td5_utf8_next and draws them with
 * the non-folding glyph calls, which keep the accent instead of spelling a
 * real street name wrong.
 *
 * Returns the width drawn, so a caller can right-align or centre by measuring
 * first with `color = 0` suppressed (pass draw = 0). */
static float hud_draw_utf8_line(float x, float baseline, float cap,
                                const char *s, uint32_t color, int draw)
{
    float pen = x;
    float off = cap * (1.0f / 16.0f);
    int i = 0;
    if (!s || !s[0]) return 0.0f;
    if (off < 1.0f) off = 1.0f;

    if (draw) {
        /* Rasterise the whole line before drawing any of it: the glyphs share
         * one GPU atlas page and the upload has to happen before the quads. */
        int j = 0;
        while (s[j]) {
            int adv = 1;
            const int cp = td5_utf8_next(s + j, &adv);
            td5_glyph g;
            if (!cp) break;
            td5_hudfont_get_exact(cp, cap, &g);
            j += adv;
        }
        td5_font_flush_uploads();
    }

    while (s[i]) {
        int adv = 1;
        const int cp = td5_utf8_next(s + i, &adv);
        td5_glyph g;
        if (!cp) break;
        td5_hudfont_get_exact(cp, cap, &g);
        if (draw && g.valid && g.w > 0.0f) {
            const float gx = pen + g.xoff, gy = baseline + g.yoff;
            td5_vui_quad(gx + off, gy + off, g.w, g.h, 0xFF000000u,
                         g.page, g.u0, g.v0, g.u1, g.v1);
            td5_vui_quad(gx, gy, g.w, g.h, color, g.page, g.u0, g.v0, g.u1, g.v1);
        }
        pen += g.valid ? g.advance : td5_hudfont_advance_exact(cp, cap);
        i += adv;
    }
    return pen - x;
}

/* [roam HB] the UTF-8 HUD line for the roam minimap's street names (td5_roam_route_ui.c). 0 width = font not ready. */
float td5_hud_utf8_line(float x, float baseline, float cap, const char *s, uint32_t color, int draw)
{
    if (!td5_hudfont_ready()) return 0.0f;
    return hud_draw_utf8_line(x, baseline, cap, s, color, draw);
}

/* [COP CHASE SCOREBOARD REMOVED 2026-08-19] The top-of-pane per-cop arrest
 * strip (hud_draw_copchase_arrest_strip, added 2026-06-27) is gone at user
 * request: its token read "COP<slot+1> <arrests>" (e.g. "COP10") with a short
 * accent underline under the pane owner's own tally, which was unreadable as
 * an arrest tally. Cop chase now draws nothing for HUD bit 0x100; the cop's
 * own POINTS line (bit 0x80) is untouched. */

/* [CAR DAMAGE 2026-06-28] Player HUD health bar (defined near the hud_*_quad
 * helpers below). Forward-declared so td5_hud_draw_status_text can call it. */
static void hud_draw_player_damage_bar(int player_slot, int view_index);

void td5_hud_draw_status_text(int player_slot, int view_index)
{
    (void)player_slot;   /* unused in this body (round I IB item 11: -Wunused-parameter) */
    /* Skip during special render mode */
    /* g_special_render_mode at 0x466E9C */
    if (g_special_render_mode != 0) return;

    s_cur_scale = (float *)&s_view_layout[view_index];
    s_hud_text_anchor_to_view = 1;   /* status text re-anchors to its pane */
    float vp_half_w = s_view_layout[view_index].half_width;
    float vp_top    = s_view_layout[view_index].vp_int_top;
    float vp_bottom = s_view_layout[view_index].vp_int_bottom;

    /* [CONFIRMED orig DrawRaceStatusText @0x439B70] During View Replay (input
     * playback) the original EARLY-EXITS here: NO status text — the flashing
     * "REPLAY" banner is supplied by the overlay bitmask, not this path. The
     * previous port instead drew "DEMO MODE" whenever g_replay_mode!=0, which is
     * exactly why a real replay showed the DEMO-MODE banner. */
    if (g_replay_mode != 0) {
        return;
    }

    /* Attract demo: show "DEMO MODE" text (orig g_replayModeFlag!=0 path). */
    if (g_demo_mode != 0) {
        /* [#3 DEMO-MODE HUD 2026-06-15] When the demo-HUD knob is on, ALL the
         * per-pane status text (this DEMO line, plus the position/timer/wanted
         * lines below) is suppressed: td5_hud_render_overlays draws ONE centred
         * "DEMO MODE" caption for the whole screen instead, so nothing here should
         * also draw it (that would double up, once per pane). Just return. With the
         * knob off, keep the legacy per-pane DEMO caption. */
        if (!hud_demo_hud_on()) {
            td5_hud_queue_text(0,
                (int)vp_half_w,
                (int)(vp_top + 16.0f),
                1, /* centered */
                "%s", s_hud_string_table[10]); /* "DEMO MODE" */
        }
        return;
    }

    /* [CAR DAMAGE 2026-06-29 split-screen fix] The per-player car-health bar is
     * NO LONGER drawn here. td5_hud_draw_status_text runs INSIDE the per-pane 3D
     * viewport loop (td5_game.c), where the D3D11 viewport is offset/sized to the
     * pane (RSSetViewports + per-pane viewport CB @ td5_platform_win32.c). A
     * screen-space HUD quad drawn there is remapped/clipped to that pane and lands
     * off-screen for every pane with a nonzero offset -> the bar was invisible in
     * split-screen (and only worked in single-player, whose sole viewport is
     * full-screen). It now draws from td5_hud_draw_damage_bars() in the full-screen
     * HUD overlay pass, alongside the speedo / wrecks tally / lane-assist chip --
     * which is where the original draws its general per-pane HUD (RenderRaceHud-
     * Overlays under the full-screen clip rect, RunRaceFrame @ 0x0042B580). */

    /* [round F FF item 2] MOD SCRIPT hud_text(): one centred line under the top of the pane. */
    {
        const char *st = td5_script_hud_text();
        if (st) td5_hud_queue_text(0, (int)vp_half_w, (int)(vp_top + 64.0f), 1, "%s", st);
    }

    /* Wanted mode messages — the suspect's "SUSPECT IS WANTED FOR <crime>" objective.
     * [COP-CHASE 2026-06-21] Moved to the UPPER-THIRD and drawn MUCH larger so it
     * clears the relocated top-centre ARRESTS/POINTS scoreboard and the centre
     * countdown banner. Shown from race start (g_wanted_msg_timer begins at 0) so
     * it's readable through the pre-race countdown; the crime re-randomises on the
     * first ram (td5_ai.c). Faithful 2-line wording (g_wanted_msg_line1/2). */
    /* [AI COP 2026-06-23] Per-pane objective: the COP hunts, a SUSPECT evades. In
     * MP cop chase show it on EVERY pane (each player sees their own role); SP
     * wanted keeps the single first-pane banner. */
    int wb_pane_slot = g_actor_slot_map[view_index];
    int wb_mp_cop    = (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active);
    int wb_show      = wb_mp_cop ? 1 : (s_is_first_player != 0);
    if (g_td5.wanted_mode_enabled != 0 && wb_show && g_wanted_msg_timer < 360) {
        /* Don't burn the display timer during the pre-race countdown — hold the
         * objective solid until the race is actually running, then it lives its
         * full ~10s and blinks out. Advance once per frame (first pane only). */
        if (!td5_game_is_countdown_active() && s_is_first_player != 0)
            g_wanted_msg_timer++;

        /* Flash out over the last 30 frames (odd frames hidden). */
        if (g_wanted_msg_timer < 330 || (g_wanted_msg_timer & 1) == 0) {
            /* Objective depends on THIS pane's role: a suspect evades, the cop
             * hunts. (SP wanted / the human-cop pane -> "CHASE THE SUSPECTS".)
             * [multi-cop 2026-06-24] is_cop is mask-aware, so every cop pane (not
             * just the primary) shows the cop objective + "YOU ARE THE COP". */
            int wb_is_cop = wb_mp_cop ? td5_game_cop_chase_is_cop(wb_pane_slot) : 1;
            const char *msg = wb_is_cop ? TR("CHASE THE SUSPECTS") : TR("EVADE THE COP");
            /* [MP COP CHASE ROLE 2026-06-24] Explicit per-pane role label so each
             * split-screen player instantly knows whether THEY are the cop or a
             * suspect ("clarify who's cop, who's suspect"). Cop label gold, suspect
             * red; drawn on EVERY pane (the objective banner above already loops per
             * view), so it is no longer P1-only. */
            const char *role  = wb_is_cop ? TR("YOU ARE THE COP") : TR("YOU ARE A SUSPECT");
            uint32_t    rcol  = wb_is_cop ? 0xFFFFD23Cu : 0xFFFF5050u;
            float pane_h = vp_bottom - vp_top;
            if (pane_h < 1.0f) pane_h = 480.0f;
            float cx = s_view_layout[view_index].center_x;
            if (td5_hudfont_ready()) {
                float sy  = s_view_layout[view_index].scale_y;
                float cap = sy * 20.0f;                       /* big single-line banner */
                float y1  = vp_top + pane_h * 0.24f;          /* caps centre */
                hud_draw_wanted_banner_line(cx, y1, cap, msg, 0xFFFFFFFFu);
                if (wb_mp_cop)   /* role label below the objective (clear of top score) */
                    hud_draw_wanted_banner_line(cx, y1 + cap * 1.35f, cap * 0.78f, role, rcol);
            } else {
                /* Bitmap fallback (vector_ui off): top, via the queue path. */
                s_hud_next_text_scale = 1.8f;
                td5_hud_queue_text(0, (int)cx, (int)(vp_top + 20.0f), 1, "%s", msg);
                if (wb_mp_cop) {
                    s_hud_next_text_scale = 1.4f;
                    td5_hud_queue_text(0, (int)cx, (int)(vp_top + 46.0f), 1, "%s", role);
                }
            }
        }
    }

    /* [MP COP CHASE ARREST 2026-06-24] When the suspect THIS pane follows has been
     * fully arrested (wanted damage drained to 0 — see td5_ai_wanted_cop_hit), splash
     * a big red "ARRESTED" across the centre of that pane. Keyed off the pane's OWN
     * followed actor (g_actor_slot_map[view_index]) so the arrested player sees it on
     * THEIR screen — every split-screen pane, not just player 1. Independent of the
     * objective-banner timer: it holds for as long as the suspect stays busted. */
    if (g_td5.wanted_mode_enabled != 0 &&
        g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active) {
        int arr_slot = g_actor_slot_map[view_index];
        if (td5_game_cop_chase_is_suspect(arr_slot) &&
            g_wanted_damage_state[arr_slot] <= 0) {
            float pane_h = vp_bottom - vp_top;
            if (pane_h < 1.0f) pane_h = 480.0f;
            float cx = s_view_layout[view_index].center_x;
            float cy = vp_top + pane_h * 0.5f;   /* [2026-06-25] true centre of the pane */
            if (td5_hudfont_ready()) {
                float sy = s_view_layout[view_index].scale_y;
                hud_draw_wanted_banner_line(cx, cy, sy * 30.0f, TR("ARRESTED"), 0xFFFF2A2Au);
            } else {
                s_hud_next_text_scale = 2.6f;
                td5_hud_queue_text(0, (int)cx, (int)cy, 1, "%s", TR("ARRESTED"));
            }
        }
    }

    /* [COP CHASE SIREN REMINDER 2026-06-27] If the cop driving THIS pane rammed a
     * suspect with its siren OFF (no arrest credited — see td5_ai_wanted_cop_hit),
     * flash a reminder for a short window so the player learns to switch the siren
     * on (HORN key) before chasing. Per-cop: g_cop_siren_warn_tick is stamped for
     * the ramming cop only, and this draws on that cop's own pane. */
    if (g_td5.wanted_mode_enabled != 0 &&
        g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active) {
        int cop = g_actor_slot_map[view_index];
        if (cop >= 0 && cop < TD5_MAX_RACER_SLOTS && td5_game_cop_chase_is_cop(cop)) {
            int dt = g_td5.simulation_tick_counter - g_cop_siren_warn_tick[cop];
            if (dt >= 0 && dt < 75 && ((dt / 6) & 1) == 0) {   /* ~2.5s window, blink */
                float pane_h = vp_bottom - vp_top;
                if (pane_h < 1.0f) pane_h = 480.0f;
                float cx = s_view_layout[view_index].center_x;
                float cy = vp_top + pane_h * 0.40f;
                if (td5_hudfont_ready()) {
                    float sy = s_view_layout[view_index].scale_y;
                    hud_draw_wanted_banner_line(cx, cy, sy * 16.0f,
                                                "TURN ON YOUR SIREN!", 0xFFFF3030u);
                    hud_draw_wanted_banner_line(cx, cy + sy * 16.0f * 1.35f, sy * 10.0f,
                                                "(PRESS HORN TO ARREST)", 0xFFFFC050u);
                } else {
                    s_hud_next_text_scale = 1.6f;
                    td5_hud_queue_text(0, (int)cx, (int)cy, 1, "TURN ON YOUR SIREN!");
                }
            }
        }
    }

    /* Time trial timer — text "TIME mm:ss.hhh" at top-left.
     * In P2P races (g_special_encounter), the canonical readout is the
     * 3-digit dialed countdown widget (bit 0x40 metric-digits dispatch
     * below) so we don't draw the cumulative text timer here — that
     * duplicated/overlapped the position label. */
    if (g_td5.time_trial_enabled) {
        /* Main player timer */
        int actor_slot = g_actor_slot_map[view_index];
        uint16_t time_raw = actor_lap_time(actor_slot, 0);
        int total_ms = ((int)time_raw * 100) / 30;
        if (total_ms != 0) {
            int mins = total_ms / 6000;
            int secs = (total_ms / 100) % 60;
            int hundredths = total_ms % 100;

            td5_hud_queue_text(0,
                (int)(s_view_layout[view_index].vp_int_left + 8.0f),
                (int)(vp_top + 8.0f),
                0,
                "%s %02d:%02d.%03d",
                s_hud_string_table[11], /* "TIME" */
                mins, secs, hundredths);
        }

        /* Check for finished race / new best lap indicators */

        if (g_pending_finish_timer == 0 && g_race_end_state == 0) {
            /* Show best lap comparison if applicable */
            if (g_actor_best_lap != 0) {
                int bl_ms = ((int)g_actor_best_lap * 100) / 30;
                td5_hud_queue_text(0,
                    (int)vp_half_w,
                    (int)(vp_top + 8.0f),
                    1,
                    "%s %02d:%02d.%03d",
                    s_hud_string_table[7], /* "LAP" */
                    bl_ms / 6000, (bl_ms / 100) % 60, bl_ms % 100);
            }
            if (g_actor_best_race != 0) {
                int br_ms = ((int)g_actor_best_race * 100) / 30;
                td5_hud_queue_text(0,
                    (int)vp_half_w,
                    (int)(vp_top + 24.0f),
                    1,
                    "%s %02d:%02d.%03d",
                    s_hud_string_table[11],
                    br_ms / 6000, (br_ms / 100) % 60, br_ms % 100);
            }
        }
    }

    {
        static int s_hud_layout_logged = 0;
        if (!s_hud_layout_logged) {
            TD5_LOG_I(LOG_TAG,
                      "hud layout: scale=(%.3f, %.3f) viewport=%dx%d views=%d",
                      s_scale_x, s_scale_y,
                      g_render_width, g_render_height, s_view_count);
            s_hud_layout_logged = 1;
        }
    }
}

/* ========================================================================
 * RenderRaceHudOverlays (0x4388A0)
 *
 * Master per-frame HUD rendering function. Iterates all views and
 * renders: position labels, timers, speedometer, needle, gear indicator,
 * speed digits, metric digits, U-turn warning, replay banner, minimap,
 * screen fade, and split-screen dividers.
 *
 * L5 promotion sweep audit (2026-05-18, TD5_pool0 read-only) -- master
 * HUD dispatcher is structurally faithful to orig 3854 bytes
 * (0x004388A0..0x004397AE). The function is large because it inlines
 * every HUD widget; the per-widget submission order matches orig
 * 1:1. Two ARCH-DIVERGENCEs documented.
 *
 * Per-widget mapping (orig flag bits in DAT_004B0BFC -> port hud flags):
 *
 *   Bit 0  (0x01) -- Position label
 *     orig: QueueRaceHudFormattedText(0, vpL+8, vpT+8, 0,
 *           s_hudFontGlyphAtlasPtr + (actor.field_0x383 * 4));
 *     port: td5_hud_queue_text() at vp_int_left+8, vp_int_top+8 with
 *           s_hud_string_table[pos]. byte-faithful.
 *
 *   Bit 1  (0x02) -- Lap-timer column (6 slots)
 *     orig: 6-slot loop reading (actor.field_0x34C [slot 0] or
 *           DAT_004AB454 + slot*2) as 30-Hz ticks, formatted as
 *           "%s %02d:%02d.%02d" / "%02d:%02d.%02d" -- first slot anchors
 *           on right-120, rest on right-80 with 16px row stride.
 *     port: identical right-anchor layout, td5_hud_queue_text with
 *           actor_lap_time(slot,r) -> 100/30 conversion to centiseconds.
 *           byte-faithful.
 *
 *   Bit 2  (0x04) -- Speedometer (dial+needle+gear+digits)
 *     orig: needle angle = (rpm*0xA5A)/maxRPM + 0x400; cos/sin float
 *           LUT (CosFloat12bit, SinFloat12bit); 4-vertex quad at
 *           +0xE7 in the quad buffer; speed_display = (long_speed *
 *           256 + 625)/1252 [MPH] or +389/778 [KPH]; up to 3 digits
 *           emitted right-to-left from anchor at (vp_int_right - 60,
 *           vp_int_bottom - 23 - 8) with 17px step, 16x24 cells from
 *           SPEEDOFONT atlas; gear quad from GEARNUMBERS @ +0xB.
 *     port: identical formula end-to-end (engine_speed*0xA5A/max_rpm +
 *           0x400; td5_cos_12bit / td5_sin_12bit; same MPH/KPH math at
 *           lines 1964-1968; 3-digit anchor with sf_step at line 1976).
 *           hud_build_quad / hud_submit_quad replace BuildSpriteQuad
 *           Template / SubmitImmediateTranslucentPrimitive.
 *           [CONFIRMED @ orig 0x00438A40-0x00438C40 vs td5_hud.c:1859-
 *           2047.]
 *
 *   Bit 4  (0x10) -- U-turn warning + counter
 *     orig: counter increments on cur_span < prev_span, clears on
 *           prev_span < cur_span; flashes when counter > 2 and
 *           heading_delta in (0x3FF, 0xC00) at 8Hz (tick & 0x1F > 8).
 *     port: identical at lines 2082-2110 -- same span counter
 *           semantics, same heading_delta range, same flash cadence.
 *
 *   Bit 6  (0x40) -- Metric/odometer digits
 *     orig: gated on g_specialEncounterType != 0; call
 *           BuildRaceHudMetricDigits + 3 or 4 submits at quad offsets
 *           +0x115 / +0x143 / +0x171 (hundreds/tens/ones) + +0x1CD in
 *           odometer mode (DAT_00473E30 == 4).
 *     port: td5_hud_build_metric_digits() + same offset submits at
 *           lines 2067-2079. byte-faithful.
 *
 *   Bit 7  (0x80) -- Total timer
 *     orig: QueueRaceHudFormattedText(... vpL+8, vpT+0x18, "%s %d").
 *     port: td5_hud_queue_text() at vp_int_left+8, vp_int_top+24 with
 *           s_hud_string_table[11]. byte-faithful.
 *
 *   Bit 8  (0x100) -- Lap/checkpoint counter
 *     orig: vpL+8, vpT+8, "%s %d".
 *     port: identical at lines 1820-1826.
 *
 *   Bit 9  (0x200) -- Circuit-lap progress
 *     orig: vpL+8, vpT+0x28, "%s %d/%d".
 *     port: identical at lines 1809-1817.
 *
 *   Bit 31 (0x80000000) -- Replay banner
 *     orig: SubmitImmediateTranslucentPrimitive at quad offset +0x1FB
 *           when g_simulationTickCounter & 0x20.
 *     port: hud_submit_quad at view_base + 0x7EC when
 *           g_tick_counter & 0x20. byte-faithful (offset 0x7EC is the
 *           port's expanded quad pool, same logical slot as orig
 *           +0x1FB).
 *
 *   Indicator digit (countdown / finish):
 *     orig: per-view DAT_004B11A8 entry -1 = digit index (col=%5,
 *           row=/5), 16x24 cell from NUMBERS atlas, centered at
 *           pfVar9[2..3] - (0x0E, 0x0C) offsets.
 *     port: s_indicator_state[v] -> same col/row decomposition; centred
 *           on (vp_center_x - 16*sx, vp_center_y - 24*sy). byte-faithful.
 *
 *   Tail of per-view loop:
 *     orig: minimap RenderTrackMinimapOverlay (single-player + bit 0x10
 *           + non-circuit + no race-end fade);
 *           SetProjectedClipRect(0, render_w, 0, render_h);
 *           SetProjectionCenterOffset(render_cx, render_cy);
 *           FlushQueuedRaceHudText();
 *           RenderHudRadialPulseOverlay(param_1);
 *           if (split_screen_mode) submit divider at DAT_004B0EF8 +
 *               mode * 0xB8.
 *     port: same restore order -- td5_hud_render_minimap +
 *           td5_render_set_clip_rect/center, td5_hud_flush_text,
 *           td5_render_radial_pulse, divider quad submission. Gates
 *           radial pulse on additional !network && !drag_race conditions
 *           (orig RunRaceFrame @ 0x42B67F also has these gates -- the
 *           port lifts them from the caller into the renderer; net same
 *           observable behaviour).
 *
 * [ARCH-DIVERGENCE: orig BuildSpriteQuadTemplate emits 4-vertex
 * structures into a fixed scratch region (DAT_004B0BFC + quad-offset)
 * consumed by SubmitImmediateTranslucentPrimitive (D3D3 immediate-mode
 * translucent primitive queue with DDraw surface keys). Port replaces
 * the scratch ring with a per-view dynamic quad buffer
 * (s_hud_prim_storage) consumed by hud_submit_quad ->
 * td5_plat_render_draw_tris (D3D11 immediate-mode tri stream). Same
 * geometry, different submission model.]
 *
 * [ARCH-DIVERGENCE: orig's per-view scale/layout reads from
 * DAT_004B1160-stride table (14 floats per view); port reads from
 * s_view_layout[TD5_HudViewLayout] structs with named fields
 * (.vp_int_left/.scale_x/.center_x/etc). Equivalent storage, named
 * for clarity; same indexing semantics. The DAT_004B112C / DAT_004B11B4
 * speedo/digit atlas-anchor pointers are replaced by
 * s_gearnumbers_atlas / s_speedofont_atlas / s_numbers_atlas struct
 * pointers loaded at HUD init.]
 *
 * Cosmetic additions in port (not in orig):
 *  - Debug overlay (g_td5.ini.debug_overlay) draws FPS + POS + YAW/
 *    PITCH/ROLL + SPD + RPM + GEAR + STEER + SUSP + WHEELS + SPAN
 *    text. Gated by INI; zero impact when disabled.
 *  - hud_layout once-only INFO log at line 1748.
 *  - speedometer per-frame INFO log at line 1892.
 *  - metric-digits gate diagnostic log at line 2057.
 *
 * No code edit needed. Effective level after audit: L5 +
 * [ARCH-DIVERGENCE] (2 items above) for D3D3 queue -> D3D11 immediate-
 * mode and for the per-view layout table representation.
 * ======================================================================== */

/* [PORT: N-way] Recompute the (global) minimap layout for one split-screen
 * pane so the minimap can be drawn inside each viewport instead of once at a
 * fixed full-screen position. Mirrors td5_hud_init_minimap_layout but uses the
 * per-view scale + pane bounds. For a single full-screen view this reproduces
 * the init values exactly. */
static void hud_set_minimap_for_view(int v)
{
    TD5_HudViewLayout *vl = &s_view_layout[v];
    float sx = vl->scale_x, sy = vl->scale_y;
    s_minimap_width   = sx * 115.0f;   /* [user 2026-06-13] +15% minimap */
    s_minimap_height  = sy * 115.0f;
    s_minimap_dot_size = sx * 7.0f;
    s_minimap_x = vl->vp_int_left + sx * 8.0f;
    s_minimap_y = vl->vp_int_bottom - s_minimap_height - sy * 8.0f;
    s_minimap_world_scale_x = sx * (1.0f / 1024.0f);
    s_minimap_world_scale_y = sy * (1.0f / 1024.0f);
    s_minimap_tile_width  = s_minimap_width;
    s_minimap_tile_height = s_minimap_height;
}

/* [PORT: N-way] Draw thin divider lines between split-screen panes matching the
 * viewport ladder grid. Replaces the legacy single-quad divider (which only
 * handled the 2-view case and used degenerate coords). */
static void hud_draw_split_dividers(void)
{
    if (g_td5.viewport_count <= 1) return;
    int views = g_td5.viewport_count;
    int cols, rows;
    /* Same shared resolver as the viewport + HUD layouts so the divider lines
     * land on the actual pane seams (vertical lines for a LEFT/RIGHT grid,
     * horizontal for UP/DOWN) instead of a hardcoded orientation. */
    td5_game_resolve_split_grid(views, &cols, &rows);

    TD5_AtlasEntry *colours = td5_asset_find_atlas_entry(NULL, "COLOURS");
    if (!colours) return;
    float cu = (float)colours->atlas_x + 0.5f;
    float cv = (float)colours->atlas_y + 0.5f;
    int   ctex = colours->texture_page;
    float W = g_render_width_f, H = g_render_height_f;
    const float t = 1.0f;   /* half-thickness (~2px) */
    TD5_SpriteQuad q;

    /* Seam positions from the SAME pane rects the 3D viewports + HUD use
     * (pane v=c sits in row 0 / column c; pane v=r*cols starts row r). */
    for (int c = 1; c < cols; c++) {
        int px, py, pw, ph;
        td5_game_get_pane_rect(views, c, g_td5.render_width, g_td5.render_height,
                               &px, &py, &pw, &ph);
        float x = (float)px;
        hud_build_quad(&q, 0, ctex, x - t, 0.0f, x + t, H,
                       cu, cv, cu, cv, 0xFF000000, HUD_DEPTH2);
        hud_submit_quad(&q);
    }
    for (int r = 1; r < rows; r++) {
        int px, py, pw, ph;
        td5_game_get_pane_rect(views, r * cols, g_td5.render_width, g_td5.render_height,
                               &px, &py, &pw, &ph);
        float y = (float)py;
        hud_build_quad(&q, 0, ctex, 0.0f, y - t, W, y + t,
                       cu, cv, cu, cv, 0xFF000000, HUD_DEPTH2);
        hud_submit_quad(&q);
    }
}

/* ------------------------------------------------------------------------
 * Vectorized speedometer / tachometer arc (VectorUI)
 *
 * Replaces the baked SPEEDO texture (tpage4 / GDI fallback) with a crisp
 * analytic SDF reproduction that stays sharp at any resolution. Faithful to
 * the original art (extracted from tpage4.dat): an ARC of tick marks (NOT a
 * filled dial, no full ring -- the centre is transparent), with a static red
 * "bar" baked at the top end. Only the needle (drawn separately) animates.
 *
 * Geometry from the real texture (dial centred, 96px, radius ~47):
 *   - tick arc sweeps 90deg (the "0" at 6 o'clock, just left of the speed
 *     digits) clockwise up the left + over the top to ~282deg;
 *   - 8 major ticks (longer) with fine minor ticks between -- "8 subdivisions";
 *   - a solid RED bar from ~282deg to 322.9deg (the redline, above the gear).
 * Angles are screen degrees (angle*360/4096; screen Y-down, CW). The full
 * 90..322.9 span is exactly the needle's RPM range (0x400 .. 0x400+0xA5A), so
 * the needle sweeps the whole arc and points into the red bar at redline.
 *
 * cx/cy is the centre in render px; drawn as a true circle (radius from sy)
 * so it stays circular at any aspect ratio. ------------------------------*/
static void hud_vector_speedo_tach(float cx, float cy, float sy)
{
    const float A0 = (float)0x400 * 360.0f / 4096.0f;           /* 90.0  (idle)   */
    const float A1 = (float)(0x400 + 0xA5A) * 360.0f / 4096.0f; /* 322.9 (redline)*/
    const float RL_FRAC = 0.80f;                  /* red zone = top 20% of the arc */
    float rl = A0 + RL_FRAC * (A1 - A0);          /* red zone start angle (~276)   */

    TD5_VuiGauge g;
    memset(&g, 0, sizeof(g));
    g.cx = cx;  g.cy = cy;
    g.radius       = 50.0f * sy;      /* outer semi-transparent disc (no border)         */
    g.inner_radius = 15.0f * sy;      /* concentric inner circle -> 3D recessed look     */
    g.tick_out     = 46.0f * sy;      /* tooth outer radius (near the rim)               */
    g.sweep_start_deg = A0;           /* "0" tooth at 6 o'clock (left of the digits)     */
    g.sweep_end_deg   = A1;           /* subdivisions span the FULL arc incl. the red    */
    g.tick_count   = 33;              /* 9 majors (every 4th) => 8 subdivisions + minors */
    g.major_every  = 4;
    g.major_len_px = 9.0f * sy;       /* long major teeth                                */
    g.minor_len_px = 5.0f * sy;       /* short minor teeth                               */
    g.pivot_px     = 3.0f * sy;       /* small needle-pivot hub                          */
    /* Red zone: teeth here render RED and a red arc runs along the rim. The
     * last subdivision falls inside it (top 20% of the sweep). */
    g.redline_start_deg = rl;
    g.redline_end_deg   = A1;
    g.rim_red_px   = 4.0f * sy;
    g.face_color   = 0x80181820u;     /* semi-transparent dark disc (no border line)     */
    g.inner_color  = 0xC00A0A10u;     /* darker inner disc -> recessed 3D centre         */
    g.tick_color   = 0xFFECECECu;     /* white teeth                                     */
    g.redline_color= 0xFFE0202Au;     /* red teeth + red rim                             */
    g.pivot_color  = 0xFF8A8A8Au;     /* grey hub                                        */
    td5_vui_gauge(&g);
}

/* Draw one speed digit (0-9) from the Technology-font SDF (a 7-segment LCD
 * digital typeface baked into the HUD-font SDF page at a 5x2 grid of 30x48
 * cells, top-left). SPEEDOFONT is empty in the asset; this gives a real digital
 * speedometer font, crisp at any resolution and tinted via `color`. */
static void hud_vector_speed_digit(int d, float x, float y, float w, float h, uint32_t color)
{
    int page = td5_vui_hudfont_page();
    if (page < 0 || d < 0 || d > 9) return;
    int col = d % 5, row = d / 5;
    float gx = (float)(col * 30), gy = (float)(row * 48);
    const float INV = 1.0f / 256.0f;
    td5_vui_msdf_quad(x, y, w, h, color, page,
                      (gx + 0.5f) * INV, (gy + 0.5f) * INV,
                      (gx + 29.5f) * INV, (gy + 47.5f) * INV);
}

/* Draw a single ASCII character through the native HUD TTF (Rajdhani — the same
 * face the rest of the in-race text uses), centred on (cx, cy) with caps `cap_px`
 * tall, in `color`. Adds a 1/16-cap black drop-shadow so a bright digit stays
 * legible over light scenery. Returns 1 if drawn via the TTF, 0 if it is not
 * loaded (so the caller can fall back to the bitmap path). Used by the race
 * countdown digit. (The replay "R" draws its glyph inline without a shadow to
 * stay faithful to the plain REPLAY texture.) [HUD TTF wave 2026-06-14] */
static int hud_draw_centered_ttf_char(char ch, float cx, float cy,
                                      float cap_px, uint32_t color)
{
    if (!td5_hudfont_ready() || cap_px < 1.0f) return 0;

    /* Rasterise + upload first so the cache is warm before we lay out. */
    td5_glyph g;
    td5_hudfont_get((unsigned char)ch, cap_px, &g);
    td5_font_flush_uploads();
    td5_hudfont_get((unsigned char)ch, cap_px, &g);
    if (!g.valid || g.w <= 0.0f) return 1;   /* TTF active but glyph empty */

    /* Centre the glyph cell on (cx, cy). xoff/yoff position the raster relative
     * to the pen/baseline; centring the cell of size (w,h) is enough here. */
    float gx = cx - g.w * 0.5f;
    float gy = cy - g.h * 0.5f;

    float off = cap_px * (1.0f / 16.0f);
    if (off < 1.0f) off = 1.0f;
    /* Drop-shadow alpha tracks the digit's own alpha so a fading/blinking glyph
     * (replay R) keeps shadow + glyph in sync. */
    uint32_t shadow = 0x000000u | (color & 0xFF000000u);
    td5_vui_quad(gx + off, gy + off, g.w, g.h, shadow, g.page, g.u0, g.v0, g.u1, g.v1);
    td5_vui_quad(gx, gy, g.w, g.h, color, g.page, g.u0, g.v0, g.u1, g.v1);
    return 1;
}

/* [#1 CHECKPOINT TIMER FONT 2026-06-19] Draw the P2P checkpoint countdown timer
 * (the metric-digits FINISH_TIMER value) through the native HUD TTF — the same
 * Rajdhani face as the race-start 3/2/1 countdown — DPI-scaled to the view,
 * instead of the fixed-pixel NUMBERS bitmap atlas (which never scaled with DPI).
 * Sized a little smaller than the giant countdown: countdown caps are sy*24*2.2,
 * this uses sy*24*MUL with MUL default 1.40 (env TD5RE_CKPT_TIMER_SCALE, percent).
 * Returns 1 if drawn via TTF, 0 if the font isn't ready / the countdown-TTF knob
 * is off (the caller then falls back to the original bitmap-digit quads). */
static int hud_draw_checkpoint_timer_ttf(int view_idx, uint32_t value)
{
    if (!hud_countdown_ttf_on() || !td5_hudfont_ready()) return 0;
    if (view_idx < 0 || view_idx >= MAX_HUD_VIEWS) return 0;
    const TD5_HudViewLayout *vl = &s_view_layout[view_idx];
    float sy = vl->scale_y;
    if (sy < 0.05f) sy = 1.0f;

    static float mul = -1.0f;
    if (mul < 0.0f) {
        const char *e = getenv("TD5RE_CKPT_TIMER_SCALE");
        long pct = (e && e[0]) ? strtol(e, NULL, 10) : 0;
        /* [#R3-9 2026-06-19] 30% smaller than the race countdown: countdown is
         * 2.20x the 24px base, so 0.70*2.20 = 1.54x. Same Rajdhani TTF face. */
        if (pct <= 0)  pct = 154;            /* 1.54x base = 70% of the 2.2x countdown */
        if (pct < 30)  pct = 30;
        if (pct > 400) pct = 400;
        mul = (float)pct / 100.0f;
    }

    float cap = sy * 24.0f * mul;
    char buf[8];
    snprintf(buf, sizeof buf, "%u", (unsigned)(value % 1000u));

    /* [#2 2026-06-20] Lay the digits out directly in the Rajdhani HUD face — the
     * SAME face the in-race overlay text (position / lap / time) uses — so the
     * checkpoint countdown matches it exactly. The previous td5_vui_text_centered
     * path drew through fe_draw_text, which uses the frontend MENU face (a
     * different typeface), so the number visibly clashed with the rest of the HUD.
     * Mirrors the overlay flush layout (td5_hud_flush_text): centre the digit
     * string on the pane centre, place the baseline so the caps centre sits just
     * below the pane top, with a 1/16-cap black drop-shadow for legibility. */
    for (int k = 0; buf[k]; k++) { td5_glyph g; td5_hudfont_get((unsigned char)buf[k], cap, &g); }
    td5_font_flush_uploads();

    float total_w = 0.0f;
    for (int k = 0; buf[k]; k++) total_w += td5_hudfont_advance((unsigned char)buf[k], cap);

    float cx       = vl->center_x;
    /* [DMG BAR TOP-CENTRE 2026-07-02] countdown yields the very top to the
     * damage bar and sits just below it (shift = 0 when the bar is off). */
    float caps_cy  = vl->vp_top + cap * 0.5f + 6.0f * sy + hud_top_center_shift_y(view_idx);
    float baseline = caps_cy + cap * 0.5f;                 /* caps centre at caps_cy */
    float pen      = cx - total_w * 0.5f;
    float off      = cap * (1.0f / 16.0f);
    if (off < 1.0f) off = 1.0f;
    for (int k = 0; buf[k]; k++) {
        td5_glyph g; td5_hudfont_get((unsigned char)buf[k], cap, &g);
        if (g.valid && g.w > 0.0f) {
            float gx = pen + g.xoff;
            float gy = baseline + g.yoff;
            td5_vui_quad(gx + off, gy + off, g.w, g.h, 0xFF000000u, g.page, g.u0, g.v0, g.u1, g.v1);  /* shadow */
            td5_vui_quad(gx, gy, g.w, g.h, 0xFFFFFFFFu, g.page, g.u0, g.v0, g.u1, g.v1);
        }
        pen += g.advance;
    }
    return 1;
}

/* ========================================================================
 * [#11 EMPTY GRID-CELL FILLER 2026-06-15]  SOURCE-PORT FEATURE.
 *
 * Fill the unused panes of a split-screen grid (cells s_view_count ..
 * cols*rows-1) with one of two informative widgets so they aren't dead black:
 *
 *   - MAP  (default, content id 0/unset or 1): a NON-rotated, NON-recentred,
 *     UN-culled whole-track overview (like the track-selection preview). The
 *     whole route is fit into the cell; every active racer is a dot in its
 *     accent colour with a NAME label and a thin connector line from the label
 *     to the dot. Labels run a vertical declutter pass so they + their lines
 *     don't pile on top of each other.
 *
 *   - STANDINGS (content id 2): one accent-coloured rectangle per racer stacked
 *     1st-on-top -> last-on-bottom (live order via td5_game_get_race_order),
 *     with luminance-picked black/white text "N. NAME".
 *
 * Everything is drawn with the same immediate-mode primitives the rest of the
 * HUD uses (hud_build_quad_warped/hud_submit_quad for shapes — each its own
 * draw call honouring the current scissor — and td5_vui_* for crisp text), so a
 * per-cell hardware clip rect keeps the widget inside its pane. The caller
 * restores the full-screen clip + projection centre after this returns.
 * ======================================================================== */

/* [#1 2026-06-15] Branch-corridor enumeration (td5_track.h). Used by the
 * empty-cell MAP overlay to add the fork corridors to the drawn track outline
 * so branches aren't missing from the map. */

/* ===== SECTION: split-screen filler pane (map/standings) + pending overlay ===== */

/* Stable, bright, well-separated fallback accent for a racer slot that has no MP
 * identity colour (AI opponents, or single-player). Spreads hue by slot via a
 * fixed 6-colour wheel so dots/labels stay distinguishable. */
static uint32_t hud_filler_slot_color(int slot)
{
    static const uint32_t wheel[6] = {
        0xFFE24A4Au, /* red    */
        0xFF4A8CE2u, /* blue   */
        0xFF46C84Eu, /* green  */
        0xFFE2C84Au, /* amber  */
        0xFFB066E2u, /* purple */
        0xFF46C8C8u, /* teal   */
    };
    return wheel[((slot % 6) + 6) % 6];
}

/* Draw a thin line segment (a + b are screen px) as a 1x1-white warped quad,
 * tinted `col`, `half` px half-thickness. Clipped by the active scissor. */
static void hud_filler_line(float ax, float ay, float bx, float by,
                            float half, uint32_t col)
{
    float dx = bx - ax, dy = by - ay;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.5f) return;
    float px = -dy / len * half, py = dx / len * half;   /* perpendicular offset */
    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        ax + px, ay + py, bx + px, by + py,
        bx - px, by - py, ax - px, ay - py,
        0.0f, 0.0f, 0.0f, 0.0f, col, HUD_DEPTH);
    hud_submit_quad(&q);
}

/* World-space centre (midpoint of the two rails) of strip span `idx`. Returns 1
 * on success, 0 if the span index or its right-rail vertex index is invalid.
 * Shared by the empty-cell MAP road polyline, the branch corridor polylines, and
 * the branch->main-road connector stubs so all three read identical geometry. */
static int hud_filler_span_centre_world(const uint8_t *span_base,
                                        const uint8_t *vert_base,
                                        int span_count, int idx,
                                        float *out_cx, float *out_cz)
{
    if (idx < 0 || idx >= span_count) return 0;
    const uint8_t *s = span_base + (size_t)idx * 24;
    int32_t  ox   = *(const int32_t *)(s + 0x0C);
    int32_t  oz   = *(const int32_t *)(s + 0x14);
    uint16_t vi_l = *(const uint16_t *)(s + 0x04);
    uint8_t  type = s[0];
    uint8_t  nib  = s[3] & 0x0F;
    int32_t  col0 = s_minimap_vtx_delta_col0[type & 0x07];
    int32_t  vi_r = (int32_t)vi_l + (int32_t)nib + col0;
    if (vi_r < 0) return 0;
    const int16_t *vl = (const int16_t *)(vert_base + (uint32_t)vi_l * 6);
    const int16_t *vr = (const int16_t *)(vert_base + (uint32_t)vi_r * 6);
    *out_cx = ((float)((int)vl[0] + ox) + (float)((int)vr[0] + ox)) * 0.5f;
    *out_cz = ((float)((int)vl[2] + oz) + (float)((int)vr[2] + oz)) * 0.5f;
    return 1;
}

/* Filled square cap, `half` px half-size, centred at (cx,cy) (screen px). Drawn
 * at each polyline vertex to fill the V-notch that two consecutive thick line
 * segments leave at their shared joint — without it the road/branch outline reads
 * as a chain of disjoint rectangles (the "jagged edges" the map showed at every
 * turn). Clipped by the active scissor like hud_filler_line. */
static void hud_filler_dot(float cx, float cy, float half, uint32_t col)
{
    if (half < 0.5f) return;
    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        cx - half, cy - half,    /* TL */
        cx - half, cy + half,    /* BL */
        cx + half, cy + half,    /* BR */
        cx + half, cy - half,    /* TR */
        0.0f, 0.0f, 0.0f, 0.0f, col, HUD_DEPTH);
    hud_submit_quad(&q);
}

/* [#1 2026-06-15] Draw a triangular ARROW marker centred at (cx,cy) pointing in
 * the car's facing direction, `half` px from centre to tip. `dirx`/`diry` is the
 * unit forward direction in MAP screen space (screen Y grows down). Built as a
 * single warped quad shaped like an arrowhead: tip + two back corners + a notched
 * back-centre, so the silhouette reads as an arrow rather than a square. The
 * forward axis is (dirx,diry); the lateral axis is its perpendicular (-diry,dirx). */
static void hud_filler_arrow(float cx, float cy, float half,
                             float dirx, float diry, uint32_t col)
{
    /* Normalise the direction (defensive — caller passes a unit vector). */
    float dl = sqrtf(dirx * dirx + diry * diry);
    if (dl < 1e-4f) { dirx = 0.0f; diry = -1.0f; }
    else            { dirx /= dl; diry /= dl; }
    float perpx = -diry, perpy = dirx;           /* +90deg in screen space */

    float tipx = cx + dirx * half;
    float tipy = cy + diry * half;
    /* Two rear corners splayed out by the lateral axis, pulled back along -forward. */
    float backf = half * 0.85f;                  /* how far the base sits behind centre */
    float wide  = half * 0.80f;                  /* half-width of the arrow base */
    float blx = cx - dirx * backf + perpx * wide;
    float bly = cy - diry * backf + perpy * wide;
    float brx = cx - dirx * backf - perpx * wide;
    float bry = cy - diry * backf - perpy * wide;
    /* Notched back-centre (tucked forward) gives the classic arrowhead concavity. */
    float ncx = cx - dirx * (backf * 0.35f);
    float ncy = cy - diry * (backf * 0.35f);

    /* hud_build_quad_warped takes 4 corners in TL,BL,BR,TR order; we map them to
     * tip -> left-back -> notch -> right-back so the quad traces the arrowhead. */
    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        tipx, tipy,   /* "TL" = tip            */
        blx,  bly,    /* "BL" = left rear      */
        ncx,  ncy,    /* "BR" = back notch     */
        brx,  bry,    /* "TR" = right rear     */
        0.0f, 0.0f, 0.0f, 0.0f, col, HUD_DEPTH);
    hud_submit_quad(&q);
}

/* MAP widget for one empty cell. Projects the whole track route + all racer dots
 * + decluttered labels into [cl,ct,cr,cb] (already clipped by the caller).
 * state_slot (0..1) keys this cell's persistent zoom/rotation smoothing state so
 * the map eases between frames instead of snapping (see the [#stable] block). */
static void hud_filler_draw_map(float cl, float ct, float cr, float cb, int state_slot)
{
    uint8_t *span_base = (uint8_t *)g_strip_span_base;
    uint8_t *vert_base = (uint8_t *)g_strip_vertex_base;
    if (!span_base || !vert_base || g_strip_span_count <= 1) return;

    /* Gather the racers that are STILL in the race, up front. Two reasons it has
     * to happen before the fit:
     *   1. A player who has already crossed the line is dropped here (the overlay
     *      should only show who's still driving — not finished cars frozen on the
     *      map), and
     *   2. the LIVE field's world positions drive the zoom window below, so the
     *      map fits to the stretch of track from the rear car to the leader rather
     *      than always showing the whole route at minimum scale.
     * Only the raw world coords + heading + identity are captured now; the screen
     * projection (dx/dy/fx/fy) is filled in once the fit + optional rotation are
     * known. `td5_game_slot_is_finished` is the same per-slot finish query the
     * per-viewport end-of-race HUD uses (post_finish_metric_base != 0). */
    struct { float wx, wz, dx, dy, ly, fx, fy; uint32_t h12, col; char nm[20]; }
        lab[TD5_MAX_RACER_SLOTS];
    int n = 0;
    for (int r = 0; r < g_racer_count && r < TD5_MAX_RACER_SLOTS; r++) {
        if (td5_game_get_slot_state(r) == 3) continue;       /* decoration slot   */
        if (td5_game_slot_is_finished(r))    continue;       /* already finished  */
        /* [COP CHASE 2026-06-25] Drop arrested suspects from the empty-cell minimap —
         * a busted, immobilized car shouldn't clutter the live-field overlay. */
        if (g_td5.wanted_mode_enabled && td5_game_cop_chase_is_suspect(r) &&
            g_wanted_damage_state[r] <= 0) continue;          /* arrested          */
        lab[n].wx  = (float)actor_world_x(r) * (1.0f / 256.0f);
        lab[n].wz  = (float)actor_world_z(r) * (1.0f / 256.0f);
        lab[n].h12 = (uint32_t)((actor_heading(r) >> 8) & 0xFFF);
        lab[n].col = s_hud_id_accent[r] ? s_hud_id_accent[r] : hud_filler_slot_color(r);
        if (s_hud_id_name[r][0]) snprintf(lab[n].nm, sizeof lab[n].nm, "%s", s_hud_id_name[r]);
        else                     snprintf(lab[n].nm, sizeof lab[n].nm, "CAR %d", r + 1);
        n++;
    }

    /* Walk just the main ring (branch spans live past it and would blow up the
     * extent); fall back to the full strip when no ring length is known. */
    int ring = g_td5.track_span_ring_length;
    if (ring <= 0 || ring > g_strip_span_count) ring = g_strip_span_count;

    /* Pass 1: world-space AABB of every drawn span's BOTH rails. This must cover
     * EVERYTHING the passes below project — the main ring AND the branch corridors
     * — or the zoom-to-fit + centring math (which fits/centres this AABB) leaves
     * the un-measured geometry to spill past a cell edge. That was the Australia
     * top-crop: the ring AABB was centred and zoomed to fill the cell, leaving zero
     * margin, and the branch corridors (drawn through the same projection but never
     * measured) projected ABOVE the centred ring and got sliced by the cell scissor.
     * Folding the branch spans in here makes the AABB the true extent of all drawn
     * road, so the symmetric centre + min(w,h) fit contains the whole map. */
    #define MAP_FOLD_SPAN_RAILS(SPAN_IDX) do {                                    \
        int _si = (SPAN_IDX);                                                     \
        if (_si >= 0 && _si < g_strip_span_count) {                              \
            uint8_t *s = span_base + _si * 24;                                    \
            int32_t ox = *(int32_t *)(s + 0x0C);                                  \
            int32_t oz = *(int32_t *)(s + 0x14);                                  \
            uint16_t vi_l = *(uint16_t *)(s + 0x04);                              \
            uint8_t  type = s[0];                                                 \
            uint8_t  nib  = s[3] & 0x0F;                                          \
            int32_t  col0 = s_minimap_vtx_delta_col0[type & 0x07];               \
            int32_t  vi_r = (int32_t)vi_l + (int32_t)nib + col0;                  \
            if (vi_r >= 0) {                                                      \
                int16_t *vl = (int16_t *)(vert_base + (uint32_t)vi_l * 6);        \
                int16_t *vr = (int16_t *)(vert_base + (uint32_t)vi_r * 6);        \
                float lx = (float)((int)vl[0] + ox), lz = (float)((int)vl[2] + oz); \
                float rx = (float)((int)vr[0] + ox), rz = (float)((int)vr[2] + oz); \
                if (lx < minx) minx = lx;                                        \
                if (lx > maxx) maxx = lx;                                        \
                if (rx < minx) minx = rx;                                        \
                if (rx > maxx) maxx = rx;                                        \
                if (lz < minz) minz = lz;                                        \
                if (lz > maxz) maxz = lz;                                        \
                if (rz < minz) minz = rz;                                        \
                if (rz > maxz) maxz = rz;                                        \
            }                                                                    \
        }                                                                        \
    } while (0)

    float minx = 1e30f, maxx = -1e30f, minz = 1e30f, maxz = -1e30f;
    for (int si = 0; si < ring; si++) {
        MAP_FOLD_SPAN_RAILS(si);
        /* Fold this main-ring span's parallel branch corridors too (same spans the
         * branch-drawing pass below stitches), so forks are inside the fit. */
        int nc = td5_track_count_branch_corridors(si);
        for (int w = 0; w < nc; w++)
            MAP_FOLD_SPAN_RAILS(td5_track_branch_corridor_span(si, w));
    }
    #undef MAP_FOLD_SPAN_RAILS
    if (maxx <= minx || maxz <= minz) return;

    /* [#zoom 2026-06-24 / #stable 2026-06-25] Interactive zoom-to-field with
     * temporal smoothing. The fit below works off [minx..maxx]x[minz..maxz]. By
     * default that's the whole-track AABB just computed (the fallback when nobody
     * is on the track). When there ARE live racers, the TARGET window is a box
     * around just the active field so the map ZOOMS to where everyone is — from
     * the rear car to the leader — making positions legible in the cramped cell.
     *
     * Two safeguards on the target window:
     *   - floored to MIN_EXT (a fraction of the track's longer axis) so a tight
     *     pack — or a lone surviving car — doesn't zoom to a featureless pinhole, and
     *   - grown by a MARGIN on every side so the rear/front arrows + name plates
     *     sit inside the cell instead of right on the clipped edge.
     *
     * [#stable] The RAW per-frame target jitters as cars move, and the cell's
     * preferred orientation flips the instant the window aspect crosses square —
     * which made the map snap-rotate and flicker. To stabilise it, the window
     * centre + half-extents and the rotation are now carried in PER-CELL state and
     * eased toward the target every frame:
     *   - the window is low-pass filtered (smooth, progressive zoom), and
     *   - the orientation is picked with HYSTERESIS (only flips when the other
     *     orientation is clearly better) and the rotation ANGLE is interpolated
     *     continuously between 0deg and 90deg instead of snapping. */
    #define MAP_FILLER_SLOTS 2
    static int   s_win_init[MAP_FILLER_SLOTS] = {0, 0};
    static float s_win_cx[MAP_FILLER_SLOTS],  s_win_cz[MAP_FILLER_SLOTS]; /* smoothed window centre (world) */
    static float s_win_hx[MAP_FILLER_SLOTS],  s_win_hz[MAP_FILLER_SLOTS]; /* smoothed window half-extents   */
    static float s_rot_cur[MAP_FILLER_SLOTS];                              /* current rotation amount 0..1   */
    static int   s_rot_tgt[MAP_FILLER_SLOTS];                              /* chosen orientation 0/1         */
    int slot = state_slot;
    if (slot < 0) slot = 0;
    if (slot >= MAP_FILLER_SLOTS) slot = MAP_FILLER_SLOTS - 1;
    #undef MAP_FILLER_SLOTS

    /* Frame-rate-independent easing. normalized_frame_dt is in 30Hz-tick units
     * (1.0 == one sim tick == 1/30 s), so these per-frame factors give the SAME
     * real-time smoothing whether the HUD runs at 30 or 200+ fps — a fixed
     * per-frame lerp would converge in <0.1 s (i.e. still snap) on a fast
     * machine. Clamp so a single long stall frame can't jump the whole way. */
    float ndt = g_td5.normalized_frame_dt;
    if (ndt < 0.0f) ndt = 0.0f;
    if (ndt > 3.0f) ndt = 3.0f;
    float win_a    = 1.0f - powf(1.0f - 0.18f, ndt);  /* window low-pass, ~0.18s time-constant */
    float rot_step = 0.07f * ndt;                      /* full 0deg->90deg turn in ~0.5 s      */

    /* Whole-track footprint (always available): drives MIN_EXT and the far-jump
     * reset threshold. */
    float full_w = maxx - minx, full_h = maxz - minz;
    float full_max = (full_w > full_h) ? full_w : full_h;

    /* TARGET window centre + half-extents (world space). */
    float tgt_cx, tgt_cz, tgt_hx, tgt_hz;
    if (n > 0) {
        float pminx = 1e30f, pmaxx = -1e30f, pminz = 1e30f, pmaxz = -1e30f;
        for (int i = 0; i < n; i++) {
            if (lab[i].wx < pminx) pminx = lab[i].wx;
            if (lab[i].wx > pmaxx) pmaxx = lab[i].wx;
            if (lab[i].wz < pminz) pminz = lab[i].wz;
            if (lab[i].wz > pmaxz) pmaxz = lab[i].wz;
        }
        float min_ext = full_max * 0.18f;        /* don't zoom past ~18% of track */
        float pw = pmaxx - pminx, ph = pmaxz - pminz;
        if (pw < min_ext) pw = min_ext;
        if (ph < min_ext) ph = min_ext;
        float mx = pw * 0.30f, mz = ph * 0.30f;  /* edge offset so nothing clips */
        tgt_cx = (pminx + pmaxx) * 0.5f;  tgt_cz = (pminz + pmaxz) * 0.5f;
        tgt_hx = pw * 0.5f + mx;          tgt_hz = ph * 0.5f + mz;
    } else {
        tgt_cx = (minx + maxx) * 0.5f;  tgt_cz = (minz + maxz) * 0.5f;
        tgt_hx = full_w * 0.5f;         tgt_hz = full_h * 0.5f;
    }

    /* Ease the smoothed window toward the target. SNAP (no glide) on first use or
     * when the target jumps farther than the whole-track span — that means a new
     * race / track / a content flip into this cell, where a slow pan across the
     * whole map would look worse than an instant cut. */
    int snapped;
    {
        float dxj = tgt_cx - s_win_cx[slot], dzj = tgt_cz - s_win_cz[slot];
        int far_jump = (dxj * dxj + dzj * dzj) > (full_max * full_max);
        snapped = (!s_win_init[slot] || far_jump);
        if (snapped) {
            s_win_cx[slot] = tgt_cx;  s_win_cz[slot] = tgt_cz;
            s_win_hx[slot] = tgt_hx;  s_win_hz[slot] = tgt_hz;
            s_win_init[slot] = 1;
        } else {
            s_win_cx[slot] += (tgt_cx - s_win_cx[slot]) * win_a;
            s_win_cz[slot] += (tgt_cz - s_win_cz[slot]) * win_a;
            s_win_hx[slot] += (tgt_hx - s_win_hx[slot]) * win_a;
            s_win_hz[slot] += (tgt_hz - s_win_hz[slot]) * win_a;
        }
    }

    /* Working AABB is the SMOOTHED window from here on. */
    minx = s_win_cx[slot] - s_win_hx[slot];  maxx = s_win_cx[slot] + s_win_hx[slot];
    minz = s_win_cz[slot] - s_win_hz[slot];  maxz = s_win_cz[slot] + s_win_hz[slot];

    /* [#8 2026-06-15] Fit the (smoothed) world AABB into the cell, choosing the
     * orientation in {0deg, 90deg-left} that best fills the (often non-square)
     * cell. Uniform scale keeps the track's real shape. */
    float pad = (cr - cl) * 0.10f;
    float in_w = (cr - cl) - 2.0f * pad, in_h = (cb - ct) - 2.0f * pad;
    if (in_w < 8.0f || in_h < 8.0f) return;
    float wx_w = maxx - minx, wz_h = maxz - minz;
    if (wx_w < 1.0f) wx_w = 1.0f;
    if (wz_h < 1.0f) wz_h = 1.0f;

    /* fit_0: no rotation (X->W, Z->H). fit_90: 90deg (Z->W, X->H). MIN of the
     * width-fit and height-fit ratios so BOTH bbox extents land inside the inner
     * rect. These choose the TARGET orientation only; the rendered angle is
     * interpolated (below) so the actual fit is recomputed for the live angle. */
    float fit_0  = (in_w / wx_w < in_h / wz_h) ? (in_w / wx_w) : (in_h / wz_h);
    float fit_90 = (in_w / wz_h < in_h / wx_w) ? (in_w / wz_h) : (in_h / wx_w);

    /* Orientation target with HYSTERESIS: only switch when the OTHER orientation
     * is clearly (>12%) better, so a near-square window can't oscillate the map
     * between portrait/landscape every few frames. Snap target + angle on the
     * first frame for this cell (no spurious spin-up from 0deg at race start). */
    int want_rot = (fit_90 > fit_0) ? 1 : 0;
    if (snapped) {
        s_rot_tgt[slot] = want_rot;
        s_rot_cur[slot] = (float)want_rot;
    } else {
        int cur_t = s_rot_tgt[slot];
        float fit_cur   = cur_t ? fit_90 : fit_0;
        float fit_other = cur_t ? fit_0  : fit_90;
        if (fit_other > fit_cur * 1.12f) cur_t = !cur_t;   /* flip only if clearly better */
        s_rot_tgt[slot] = cur_t;
        /* Ease the rotation amount toward the (0 or 1) target for a continuous,
         * progressive turn rather than an instant 90deg snap (rate is per-frame
         * dt-scaled above, so the turn takes ~0.5 s at any frame rate). */
        float rt = (float)cur_t;
        if      (s_rot_cur[slot] < rt) { s_rot_cur[slot] += rot_step; if (s_rot_cur[slot] > rt) s_rot_cur[slot] = rt; }
        else if (s_rot_cur[slot] > rt) { s_rot_cur[slot] -= rot_step; if (s_rot_cur[slot] < rt) s_rot_cur[slot] = rt; }
    }

    /* Continuous rotation by s_rot_cur*90deg. cos_a,sin_a >= 0 over [0,90deg]. */
    float angle = s_rot_cur[slot] * 1.5707963f;             /* 0 .. pi/2 (90deg LEFT) */
    float cos_a = cosf(angle), sin_a = sinf(angle);

    /* On-screen bbox extent under the LIVE angle: screen width = wx_w*cos + wz_h*sin,
     * height = wz_h*cos + wx_w*sin. The fit is the limiting min of the width/height
     * ratios, so the map never overflows the cell at ANY angle during the turn — at
     * the 0deg / 90deg endpoints this reduces exactly to fit_0 / fit_90. */
    float scr_full_w = wx_w * cos_a + wz_h * sin_a;
    float scr_full_h = wz_h * cos_a + wx_w * sin_a;
    if (scr_full_w < 1.0f) scr_full_w = 1.0f;
    if (scr_full_h < 1.0f) scr_full_h = 1.0f;
    float fit = (in_w / scr_full_w < in_h / scr_full_h) ? (in_w / scr_full_w) : (in_h / scr_full_h);

    {
        static int s_map_rot_log = 0;
        if ((s_map_rot_log++ % 240) == 0)
            TD5_LOG_I(LOG_TAG,
                      "grid-filler map[%d]: bbox=%.0fx%.0f cell=%.0fx%.0f fit0=%.4f fit90=%.4f tgt=%s rot=%.2f zoom=%.4f win=%.0fx%.0f",
                      slot, wx_w, wz_h, in_w, in_h, fit_0, fit_90,
                      s_rot_tgt[slot] ? "rot90-left" : "no-rot", s_rot_cur[slot], fit,
                      s_win_hx[slot] * 2.0f, s_win_hz[slot] * 2.0f);
    }

    /* Centre the (scaled) bbox in the cell on BOTH axes: map the bbox centre
     * (wcx,wcz) -> cell centre (ccx,ccy). The fit guarantees the scaled map is
     * inset from every edge by >=pad, so nothing is clipped. */
    float wcx = (minx + maxx) * 0.5f, wcz = (minz + maxz) * 0.5f;
    float ccx = (cl + cr) * 0.5f,     ccy = (ct + cb) * 0.5f;
    /* Continuous-rotation projection. relative (dx,dz)=(WX-wcx, WZ-wcz):
     *   screenX = ( dx*cos + dz*sin) * fit,  screenY = ( dz*cos - dx*sin) * fit.
     * At angle 0 this is (dx,dz); at 90deg LEFT (CCW, screen Y-down) it is
     * (dz,-dx), matching the old discrete rot90 path. Road, branches, dots,
     * arrows and labels all go through these so they rotate + zoom together. */
    #define MAPPX(WX, WZ) ( ccx + ( ((WX) - wcx) * cos_a + ((WZ) - wcz) * sin_a ) * fit )
    #define MAPPY(WX, WZ) ( ccy + ( ((WZ) - wcz) * cos_a - ((WX) - wcx) * sin_a ) * fit )

    /* Faint panel so the cell reads as a deliberate map, not a render glitch. */
    td5_vui_quad(cl, ct, cr - cl, cb - ct, 0x66101820u, -1, 0, 0, 0, 0);

    /* Road: thin centreline polyline along the route (whole-track overview). The
     * centre of each span is (left_rail + right_rail)/2; connect consecutive
     * centres. The polyline is closed back to span 0 ONLY on circuit tracks
     * (g_track_is_circuit) — point-to-point routes (e.g. Sydney/Australia,
     * levelinf track_type=0) are left OPEN so the start and finish spans don't
     * get a spurious diagonal chord drawn between them. Matches the per-view
     * minimap, which gates loop-closure the same way. Robust + cheap vs.
     * per-type quad geometry. */
    /* [#fix] Stroke half-thickness: the old 0.006*width gave a ~11px-thick road
     * on a half-screen quadrant cell ("geometry too wide"). Scale down and clamp
     * to an absolute ceiling so the overview reads as crisp thin roads on cells
     * of any size, and so the joint caps below stay subtle. */
    float road_half = (cr - cl) * 0.0035f;
    if (road_half < 1.0f) road_half = 1.0f;
    if (road_half > 3.5f) road_half = 3.5f;
    const uint32_t ROAD_COL = 0xFFB4B4B4u;
    float prev_x = 0.0f, prev_y = 0.0f; int have_prev = 0;
    float first_x = 0.0f, first_y = 0.0f;
    /* Finer tessellation (was ~240) so curves on long tracks are less faceted. */
    int   step = (ring > 360) ? (ring / 360) : 1;   /* cap to ~360 segments */
    if (step < 1) step = 1;
    /* Circuit tracks form a closed ring and wrap the polyline back to span 0;
     * point-to-point routes do not. This mirrors the original's in-race minimap
     * road-walk, which breaks out (no wrap, no close) when gTrackIsCircuit == 0
     * and wraps the span index to 0 only on circuits (TD5_d3d.exe @ 0x0043a220).
     * Without this gate every track got a spurious finish->start diagonal chord
     * (the Sydney/Australia "circuit" artifact). */
    int circuit = (g_track_is_circuit != 0);
    {
        static int s_map_stroke_log = 0;
        if ((s_map_stroke_log++ % 240) == 0)
            TD5_LOG_I(LOG_TAG,
                      "grid-filler map stroke: road_half=%.2f step=%d ring=%d circuit=%d loop=%s (thin+capped, branch connectors on)",
                      road_half, step, ring, circuit, circuit ? "closed" : "open");
    }
    for (int si = 0; si <= ring; si += step) {
        if (si >= ring && !circuit) break;          /* P2P: leave the route open */
        int idx = (si >= ring) ? 0 : si;            /* circuit: wrap back to span 0 */
        float cxw, czw;
        if (!hud_filler_span_centre_world(span_base, vert_base, g_strip_span_count,
                                          idx, &cxw, &czw)) { have_prev = 0; continue; }
        float sxp = MAPPX(cxw, czw), syp = MAPPY(cxw, czw);
        if (have_prev) {
            hud_filler_line(prev_x, prev_y, sxp, syp, road_half, ROAD_COL);
            hud_filler_dot(sxp, syp, road_half, ROAD_COL);   /* fill the joint notch */
        } else {
            first_x = sxp; first_y = syp;
            hud_filler_dot(sxp, syp, road_half, ROAD_COL);   /* round the start cap */
        }
        prev_x = sxp; prev_y = syp; have_prev = 1;
        if (si >= ring && circuit) hud_filler_line(prev_x, prev_y, first_x, first_y, road_half, ROAD_COL);
    }

    /* [#1 2026-06-15] BRANCH CORRIDORS: the loop above walks the main ring only,
     * so forks (alternate corridors) were missing from the overlay outline. For
     * each main-ring span, enumerate the parallel branch corridors via the strip
     * jump table (td5_track_count_branch_corridors / _branch_corridor_span) and
     * stitch each corridor's span centres into its own polyline, using the SAME
     * MAPPX/MAPPY fit as the main ring. Corridors live in [ring, total_spans); they
     * run parallel to the main road, so they project inside the cell — any that
     * fall outside are clipped by the caller's per-cell scissor (matching how the
     * minimap windows its branch quads). Drawn a touch dimmer than the main road
     * so the primary route still reads as the dominant line. */
    {
        #define MAP_MAX_CORRIDORS 4
        const uint32_t BRANCH_COL = 0xFF8C8C8Cu;
        float bprev_x[MAP_MAX_CORRIDORS], bprev_y[MAP_MAX_CORRIDORS];
        int   bhave[MAP_MAX_CORRIDORS];
        for (int w = 0; w < MAP_MAX_CORRIDORS; w++) bhave[w] = 0;
        for (int si = 0; si < ring; si += step) {
            /* [#fix] Main-road centre at THIS span, in screen space. A branch that
             * starts (diverges) or ends (merges) at si is stitched to this point so
             * the fork reads as a connected Y instead of a free-floating parallel
             * line ("branches look disconnected from main road"). */
            float mcxw, mczw, msx = 0.0f, msy = 0.0f; int have_main = 0;
            if (hud_filler_span_centre_world(span_base, vert_base, g_strip_span_count,
                                             si, &mcxw, &mczw)) {
                msx = MAPPX(mcxw, mczw); msy = MAPPY(mcxw, mczw); have_main = 1;
            }
            int nc = td5_track_count_branch_corridors(si);
            if (nc > MAP_MAX_CORRIDORS) nc = MAP_MAX_CORRIDORS;
            for (int w = 0; w < nc; w++) {
                int bsp = td5_track_branch_corridor_span(si, w);
                float bcxw, bczw;
                if (bsp < 0 || bsp >= g_strip_span_count ||
                    !hud_filler_span_centre_world(span_base, vert_base,
                                                  g_strip_span_count, bsp, &bcxw, &bczw)) {
                    /* Corridor drops out here -> stitch its tail back to the road. */
                    if (bhave[w] && have_main) {
                        hud_filler_line(bprev_x[w], bprev_y[w], msx, msy, road_half, BRANCH_COL);
                        hud_filler_dot(msx, msy, road_half, BRANCH_COL);
                    }
                    bhave[w] = 0;
                    continue;
                }
                float bsxp = MAPPX(bcxw, bczw), bsyp = MAPPY(bcxw, bczw);
                if (bhave[w]) {
                    hud_filler_line(bprev_x[w], bprev_y[w], bsxp, bsyp, road_half, BRANCH_COL);
                    hud_filler_dot(bsxp, bsyp, road_half, BRANCH_COL);   /* joint cap */
                } else {
                    /* Divergence: connect the main road to the branch's first span. */
                    if (have_main) {
                        hud_filler_line(msx, msy, bsxp, bsyp, road_half, BRANCH_COL);
                        hud_filler_dot(msx, msy, road_half, BRANCH_COL);
                    }
                    hud_filler_dot(bsxp, bsyp, road_half, BRANCH_COL);
                }
                bprev_x[w] = bsxp; bprev_y[w] = bsyp; bhave[w] = 1;
            }
            /* Corridor slots this span no longer feeds: stitch their tail back to
             * the main road (merge) so the fork doesn't just stop in mid-air, then
             * drop the polyline state so a gap can't bridge two unrelated corridors. */
            for (int w = nc; w < MAP_MAX_CORRIDORS; w++) {
                if (bhave[w] && have_main) {
                    hud_filler_line(bprev_x[w], bprev_y[w], msx, msy, road_half, BRANCH_COL);
                    hud_filler_dot(msx, msy, road_half, BRANCH_COL);
                }
                bhave[w] = 0;
            }
        }
        #undef MAP_MAX_CORRIDORS
    }

    /* Project the active racers gathered up top (finished cars already dropped)
     * into MAP screen space, now that the fit + live rotation angle are known.
     * fx/fy is the car's forward heading in MAP screen space: the body-longitudinal
     * world direction is (sin h, cos h) over (X,Z) [see the speedo body-frame
     * projection]; at angle 0 the map sends world X->screen X, world Z->screen Y,
     * so the on-screen forward is (sin h, cos h) too. [#stable] The heading is then
     * rotated by the SAME interpolated angle as the positions so each arrow keeps
     * pointing the way the car actually drives, all the way through the turn. */
    for (int i = 0; i < n; i++) {
        lab[i].dx = MAPPX(lab[i].wx, lab[i].wz);
        lab[i].dy = MAPPY(lab[i].wx, lab[i].wz);
        float fwd_x = td5_sin_12bit(lab[i].h12);
        float fwd_y = td5_cos_12bit(lab[i].h12);
        /* Rotate the heading by the SAME live angle as the positions so each
         * arrow keeps pointing the way the car actually drives through the turn. */
        lab[i].fx = fwd_x * cos_a + fwd_y * sin_a;
        lab[i].fy = fwd_y * cos_a - fwd_x * sin_a;
    }

    /* Label text size tracks the cell, trimmed by the HUD size multiplier. */
    float ts = ((cr - cl) / 640.0f) * hud_size_mul();
    if (ts < 0.30f) ts = 0.30f;
    if (ts > 0.70f) ts = 0.70f;
    float cap_h = 15.0f * ts;
    float row_h = cap_h + 4.0f * ts;       /* min vertical gap between labels */

    /* Anti-overlap pass: order labels by dot-y, then sweep top->bottom forcing a
     * minimum row pitch so neither the labels nor their connector lines collide.
     * ly starts at the dot's y and only gets pushed down as needed. */
    for (int i = 0; i < n; i++) lab[i].ly = lab[i].dy;
    for (int i = 0; i < n - 1; i++)            /* selection sort by ly (small n) */
        for (int j = i + 1; j < n; j++)
            if (lab[j].ly < lab[i].ly) { __typeof__(lab[0]) t = lab[i]; lab[i] = lab[j]; lab[j] = t; }
    float top_limit = ct + cap_h * 0.5f + 2.0f;
    float bot_limit = cb - cap_h * 0.5f - 2.0f;
    for (int i = 0; i < n; i++) {
        if (lab[i].ly < top_limit) lab[i].ly = top_limit;
        if (i > 0 && lab[i].ly < lab[i - 1].ly + row_h)
            lab[i].ly = lab[i - 1].ly + row_h;
    }
    /* If we ran past the bottom, shift the whole stack up to fit. */
    if (n > 0 && lab[n - 1].ly > bot_limit) {
        float shift = lab[n - 1].ly - bot_limit;
        for (int i = 0; i < n; i++) {
            lab[i].ly -= shift;
            if (lab[i].ly < top_limit) lab[i].ly = top_limit;
        }
    }

    /* Draw connector line, label plate + text, then the dot on top. Place the
     * label on whichever side of the cell centre keeps it inside the cell. */
    for (int i = 0; i < n; i++) {
        float tw = td5_vui_text_width(lab[i].nm, ts);
        float pad_x = 4.0f * ts, pad_y = 2.0f * ts;
        float plate_w = tw + 2.0f * pad_x, plate_h = cap_h + 2.0f * pad_y;
        int left_side = (lab[i].dx > (cl + cr) * 0.5f);   /* dot on right -> label left */
        float plate_l = left_side ? (lab[i].dx - 8.0f - plate_w) : (lab[i].dx + 8.0f);
        if (plate_l < cl + 1.0f)               plate_l = cl + 1.0f;
        if (plate_l + plate_w > cr - 1.0f)     plate_l = cr - 1.0f - plate_w;
        float plate_t = lab[i].ly - plate_h * 0.5f;
        if (plate_t < ct + 1.0f)               plate_t = ct + 1.0f;
        if (plate_t + plate_h > cb - 1.0f)     plate_t = cb - 1.0f - plate_h;
        /* connector: label anchor (nearest plate edge mid) -> dot */
        float anchor_x = left_side ? (plate_l + plate_w) : plate_l;
        float anchor_y = plate_t + plate_h * 0.5f;
        hud_filler_line(anchor_x, anchor_y, lab[i].dx, lab[i].dy,
                        road_half * 0.8f, lab[i].col);
        /* plate + luminance-picked text */
        td5_vui_quad(plate_l, plate_t, plate_w, plate_h, lab[i].col, -1, 0, 0, 0, 0);
        int r8 = (lab[i].col >> 16) & 0xFF, g8 = (lab[i].col >> 8) & 0xFF, b8 = lab[i].col & 0xFF;
        int lum = (r8 * 30 + g8 * 59 + b8 * 11) / 100;
        uint32_t tcol = (lum > 150) ? 0xFF101010u : 0xFFFFFFFFu;
        float ny = (plate_t + plate_t + plate_h) * 0.5f - 15.5f * ts;
        td5_vui_text_centered(plate_l + plate_w * 0.5f, ny, lab[i].nm, tcol, ts, ts);
        /* [#1 2026-06-15] Marker last so it sits on top of the line/plate. An ARROW
         * pointing in the car's facing direction (fx,fy) replaces the old square
         * dot; keep the per-player accent colour and a black outline arrow behind
         * it for contrast against the road line. */
        float arr_half = (cr - cl) * 0.018f; if (arr_half < 3.0f) arr_half = 3.0f;
        hud_filler_arrow(lab[i].dx, lab[i].dy, arr_half + 1.0f,
                         lab[i].fx, lab[i].fy, 0xFF000000u);   /* outline */
        hud_filler_arrow(lab[i].dx, lab[i].dy, arr_half,
                         lab[i].fx, lab[i].fy, lab[i].col);
    }
    #undef MAPPX
    #undef MAPPY
}

/* STANDINGS widget for one empty cell: stacked accent rows, 1st on top. */
static void hud_filler_draw_standings(float cl, float ct, float cr, float cb)
{
    /* Faint backdrop so the list reads as deliberate. */
    td5_vui_quad(cl, ct, cr - cl, cb - ct, 0x66101820u, -1, 0, 0, 0, 0);

    /* Collect the live race order (leader first), active racers only. */
    int slots[TD5_MAX_RACER_SLOTS]; int n = 0;
    for (int pos = 0; pos < g_racer_count && pos < TD5_MAX_RACER_SLOTS; pos++) {
        int slot = td5_game_get_race_order(pos);
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;
        if (td5_game_get_slot_state(slot) == 3) continue;    /* decoration slot */
        slots[n++] = slot;
    }
    if (n <= 0) return;

    float pad = (cr - cl) * 0.06f;
    float x0 = cl + pad, x1 = cr - pad;
    float y0 = ct + pad, y1 = cb - pad;
    float gap = 2.0f;
    float row_h = (y1 - y0 - gap * (float)(n - 1)) / (float)n;
    if (row_h < 6.0f) row_h = 6.0f;

    /* Text sized to the row height (caps span 15 design-px). Leave breathing room. */
    float ts = (row_h * 0.62f) / 15.0f;
    {
        float maxts = ((cr - cl) / 640.0f) * hud_size_mul() * 1.4f;
        if (maxts > 0.05f && ts > maxts) ts = maxts;
    }
    if (ts < 0.28f) ts = 0.28f;

    for (int i = 0; i < n; i++) {
        int slot = slots[i];
        float ry = y0 + (float)i * (row_h + gap);
        uint32_t col = s_hud_id_accent[slot] ? s_hud_id_accent[slot]
                                             : hud_filler_slot_color(slot);
        td5_vui_quad(x0, ry, x1 - x0, row_h, col, -1, 0, 0, 0, 0);

        int r8 = (col >> 16) & 0xFF, g8 = (col >> 8) & 0xFF, b8 = col & 0xFF;
        int lum = (r8 * 30 + g8 * 59 + b8 * 11) / 100;
        uint32_t tcol = (lum > 150) ? 0xFF101010u : 0xFFFFFFFFu;  /* black on light */

        char nm[20];
        if (s_hud_id_name[slot][0]) snprintf(nm, sizeof nm, "%s", s_hud_id_name[slot]);
        else                        snprintf(nm, sizeof nm, "CAR %d", slot + 1);
        char line[28];
        snprintf(line, sizeof line, "%d. %s", i + 1, nm);

        float ny = ry + row_h * 0.5f - 15.5f * ts;   /* cell-top anchor -> caps centred */
        td5_vui_text(x0 + 6.0f * ts, ny, line, tcol, ts, ts);
    }
}

/* [round F FA item 3] Network race: a compact positions list (live race order,
 * each net player by nickname in their car colour, AI as CAR n) at the right edge
 * of the single pane. Names and colours come from the race identities set at
 * race start from the DXPSTART config, so every peer shows the same list.
 * TD5RE_NET_STANDINGS=0 hides it. */
static int hud_net_standings_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_STANDINGS", 1, 0, 1);
    return v;
}

void td5_hud_draw_net_standings(void)
{
    const TD5_HudViewLayout *vl;
    float L, T, R, B, w, h, row_h, cl, cr, ct, cb;
    int n = 0, pos;
    if (!g_td5.network_active || !s_hud_id_active || !hud_net_standings_on()) return;
    if (g_demo_mode != 0) return;
    for (pos = 0; pos < g_racer_count && pos < TD5_MAX_RACER_SLOTS; pos++) {
        int slot = td5_game_get_race_order(pos);
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;
        if (td5_game_get_slot_state(slot) == 3) continue;
        n++;
    }
    if (n < 2) return;
    vl = &s_view_layout[0];
    L = vl->vp_int_left;  T = vl->vp_int_top;
    R = vl->vp_int_right; B = vl->vp_int_bottom;
    w = R - L; h = B - T;
    if (w < 100.0f || h < 100.0f) return;
    row_h = h * 0.042f;
    if (row_h < 10.0f) row_h = 10.0f;
    cr = R - w * 0.012f;
    cl = cr - w * 0.19f;
    ct = T + h * 0.30f;
    cb = ct + (row_h + 2.0f) * (float)n + (cr - cl) * 0.12f;
    hud_filler_draw_standings(cl, ct, cr, cb);
}

/* Fill every grid cell NOT occupied by a player viewport (per the authoritative
 * td5_game_split_cell_is_viewport query, which honours the position screen's cell
 * permutation) with its configured widget. Sets/restores a per-cell hardware clip
 * rect around each draw. */
static void hud_draw_empty_cells(void)
{
    if (!hud_grid_filler_on()) return;
    /* [#1 NET-RACE FILLER SUPPRESS 2026-06-16] In a network race this machine has
     * exactly one local viewport, so there are no real "empty local cells" — the
     * split-cell query would otherwise flag every remote-player cell as free and
     * the filler would paint the map over the whole screen. Skip it for net races
     * (knob default); single-machine split-screen (network_active == 0) falls
     * through unchanged. */
    if (g_td5.network_active && hud_grid_filler_net_suppress_on()) return;
    /* [#1 2026-06-15] MULTIPLAYER-ONLY: the empty-cell map/standings overlay is a
     * split-screen feature; in single-player leave any empty cell black. The
     * established MP signal in this file is num_human_players > 1 (see the MP car
     * labels at hud_mp_car_labels_on usage and the pause-sync gate). */
    if (g_td5.num_human_players <= 1) return;
    /* [#9 EMPTY-CELL OVERLAP FIX 2026-06-15] Derive occupancy from the
     * authoritative split-cell queries (td5_game), which reflect the position
     * screen's per-player cell PERMUTATION built in td5_game_init_viewport_layout.
     * Panes are no longer guaranteed to fill the contiguous head 0..N-1 (a player
     * can park their pane in any cell), so the old "empty cells are the tail
     * views..total-1" assumption put a map/standings filler on top of a player's
     * viewport. Now we iterate EVERY grid cell and draw the filler only where
     * td5_game_split_cell_is_viewport() reports the cell is free; the per-empty
     * content index is a running count of empties (not cell - views). */
    int views = g_td5.viewport_count;
    if (views < 1) return;
    if (views > TD5_MAX_VIEWPORTS) views = TD5_MAX_VIEWPORTS;
    int cols, rows;
    td5_game_resolve_split_grid(views, &cols, &rows);
    int total = cols * rows;
    if (total <= views) return;             /* grid is full -> no empty cells */

    {
        static int s_filler_log = 0;
        if ((s_filler_log++ % 120) == 0)
            TD5_LOG_I(LOG_TAG, "grid filler: views=%d grid=%dx%d empties=%d content[0]=%d content[1]=%d",
                      views, cols, rows, total - views,
                      g_td5.split_missing_content[0], g_td5.split_missing_content[1]);
    }

    int empties_seen = 0;
    int dedup = hud_grid_filler_dedup_on();
    int used_kind_mask = 0;   /* bit0 (1) = MAP drawn, bit1 (2) = STANDINGS drawn */
    for (int cell = 0; cell < total; cell++) {
        /* Authoritative occupancy: skip any cell a player viewport renders into. */
        if (td5_game_split_cell_is_viewport(views, cell)) continue;

        int px, py, pw, ph;
        td5_game_get_pane_rect(views, cell, g_td5.render_width, g_td5.render_height,
                               &px, &py, &pw, &ph);
        if (pw < 8 || ph < 8) continue;

        float cl = (float)px, ct = (float)py;
        float cr = (float)(px + pw), cb = (float)(py + ph);

        /* Inset a hair so the widget never paints over the divider seams. */
        float inset = 2.0f;
        cl += inset; ct += inset; cr -= inset; cb -= inset;
        if (cr - cl < 8.0f || cb - ct < 8.0f) continue;

        td5_render_set_clip_rect(cl, cr, ct, cb);

        /* [#8 2026-06-15] Solid BLACK backing behind the empty cell FIRST, so the
         * map/standings widget reads as a deliberate panel on a clean black field
         * (and the last race frame's scene doesn't bleed through the empty pane).
         * Drawn before the widget's own faint backdrop, which then layers on top. */
        td5_vui_quad(cl, ct, cr - cl, cb - ct, 0xFF000000u, -1, 0, 0, 0, 0);

        /* k-th empty cell -> content id (clamp into the 2-entry array; treat
         * EMPTY/unset (0) and MAP (1) both as the MAP default, 2 = STANDINGS).
         * k counts empties in cell order (not cell - views), so the content
         * assignment is stable under the position screen's cell permutation. */
        int k = empties_seen++; if (k < 0) k = 0; if (k > 1) k = 1;
        int content = g_td5.split_missing_content[k];
        int want_standings = (content == 2);   /* configured kind: STANDINGS vs MAP */
        /* [#dedup 2026-06-25] Never show the same thing twice. If this cell's
         * configured kind was already drawn in another empty cell AND the other
         * kind is still free, flip to it — so with 7 players (two empty cells) the
         * screen always shows one MAP + one STANDINGS rather than two of a kind. */
        if (dedup) {
            int kind_bit  = want_standings ? 2 : 1;
            int other_bit = want_standings ? 1 : 2;
            if ((used_kind_mask & kind_bit) && !(used_kind_mask & other_bit))
                want_standings = !want_standings;
            used_kind_mask |= (want_standings ? 2 : 1);
        }
        if (want_standings) hud_filler_draw_standings(cl, ct, cr, cb);
        else                hud_filler_draw_map(cl, ct, cr, cb, k);
    }
}

/* [PENDING TO TEST 2026-06-25] In-race overlay -- a right-justified list of the
 * features still awaiting manual testing, drawn in the SAME HUD font/size as the
 * debug-stats overlay (no background panel). Mirrors that overlay's mechanism:
 * absolute (anchor=0) HUD font-0 text, glyph cap = HUD_TTF_CAP * the screen text
 * scale, 14-unit line pitch. queue_text multiplies left-anchored coords by the
 * scale, so we pre-divide x by it to land the text's RIGHT edge at the margin. */
static float hud_pending_line_width(const char *s, float cap) {
    float w = 0.0f; int k;
    for (k = 0; s[k]; k++) w += td5_hudfont_advance((unsigned char)s[k], cap);
    return w;
}

void td5_hud_draw_pending_overlay(void) {
    int   n, i, shown = 0;
    float scale, cap, dy, y_des, w, xd;
    const float MARGIN_PX = 10.0f;
    const char *hdr = "PENDING TO TEST";

    if (!td5_pending_overlay_on()) return;
    if (!td5_hudfont_ready())      return;   /* the right-justify width needs TTF advances */
    n = td5_pending_count();
    if (n <= 0) return;

    s_hud_text_anchor_to_view = 0;           /* absolute render-target coords (like debug) */
    scale = hud_active_text_scale();
    if (scale < 0.05f) scale = 1.0f;
    cap   = HUD_TTF_CAP * scale;
    dy    = 14.0f;                            /* design units (scaled at draw), like debug */
    y_des = 10.0f;

    w  = hud_pending_line_width(hdr, cap);
    xd = (g_render_width_f - MARGIN_PX - w) / scale;
    td5_hud_queue_text(0, (int)xd, (int)y_des, 0, "%s", hdr);
    y_des += dy * 1.3f;

    for (i = 0; i < n; i++) {
        const char *t = td5_pending_text(i);
        w  = hud_pending_line_width(t, cap);
        xd = (g_render_width_f - MARGIN_PX - w) / scale;
        td5_hud_queue_text(0, (int)xd, (int)y_des, 0, "%s", t);
        y_des += dy;
        if (++shown >= 20 || (y_des * scale) > (g_render_height_f - dy * scale)) break;
    }
    if (shown < n) {
        char more[40];
        snprintf(more, sizeof more, "+%d MORE...", n - shown);
        w  = hud_pending_line_width(more, cap);
        xd = (g_render_width_f - MARGIN_PX - w) / scale;
        td5_hud_queue_text(0, (int)xd, (int)y_des, 0, "%s", more);
    }
    td5_hud_flush_text();
}

/* ===== SECTION: CHAOS CO-OP per-pane role strip [CHAOS CO-OP 2026-09-29] =====
 *
 * CHAOS CO-OP puts several humans on ONE car: team t drives racer slot t and
 * pane t, and each seat of that team holds a single control axis whose role
 * rotates at track milestones (docs/plans/CHAOS_COOP_MODE_PLAN.md section 6.5).
 * The strip along the bottom of each team pane is what tells a player which axis
 * is theirs right now:
 *
 *   P1 LEFT   P4 RIGHT   P7 THROTTLE   P3 BRAKE          SWAP AT CP 3/5
 *
 * Entries follow the team's CURRENT ROW ORDER (the row carries the role, not the
 * player); the player number takes that player's identity colour, the role name
 * is white, and the right-hand readout is whatever td5_chaos_next_milestone_label
 * reports. While a swap countdown runs the strip pulses and the pane centre gets
 * a big 3/2/1 in the race-start countdown's look (its look only — the digit comes
 * from the swap timer, not from g_cameraTransitionActive). For 1.5 s after the
 * swap the strip enlarges and a SWAP! banner sits at the pane centre.
 *
 * Placement: the strip is fenced between the minimap (bottom-left) and the speedo
 * cluster (bottom-right) using the same anchors those two use, and it shrinks its
 * own text to fit that gap — so it clears both at 1x2 and 2x1 split sizes. The
 * per-pane name plate is suppressed for team panes (see
 * td5_hud_draw_player_id_overlays) because it occupies the same band.
 * ============================================================================ */

/* A team holds at most half the seats. */
#define CHAOS_HUD_MAX_ROWS (TD5_CHAOS_MAX_SEATS / TD5_CHAOS_TEAMS)

typedef struct ChaosStripRow {
    int         player;   /* 1-based label number: seat 2 -> "P3"        */
    uint32_t    color;    /* that player's identity colour               */
    const char *role;     /* translated role name ("LEFT", "PEDALS", ...) */
} ChaosStripRow;

typedef struct ChaosStripState {
    ChaosStripRow rows[CHAOS_HUD_MAX_ROWS];
    int           row_count;
    int           swap_ticks;    /* >0 while the swap countdown runs */
    int           flash_ticks;   /* >0 during the post-swap flash    */
    char          label[40];     /* right-hand readout, "" when none */
} ChaosStripState;

/* Collect everything one team pane draws this frame. Returns 0 (nothing to
 * draw) when the mode is off and the preview knob is not set. */
static int chaos_hud_build_state(int team, ChaosStripState *st)
{
    int seats, size, row, seat;

    memset(st, 0, sizeof *st);
    if (team < 0 || team >= TD5_CHAOS_TEAMS) return 0;

#ifndef TD5RE_RELEASE
    if (!td5_chaos_active() && chaos_hud_preview_on()) {
        /* Synthetic team of 4 on a 4.5 s cycle (3 s of countdown, 1.5 s of
         * flash), the two teams half a cycle apart so ONE framedump catches both
         * states at once. Render clock: preview only, no sim state touched. */
        uint32_t ms = (uint32_t)((td5_plat_time_ms() + (uint32_t)team * 2250u) % 4500u);
        for (row = 0; row < CHAOS_HUD_MAX_ROWS; row++) {
            int p = team * CHAOS_HUD_MAX_ROWS + row;
            st->rows[row].player = p + 1;
            st->rows[row].color  = td5_chaos_seat_color(p);
            st->rows[row].role   = td5_tr(td5_chaos_role_name(
                                      td5_chaos_role_for_row(CHAOS_HUD_MAX_ROWS, row)));
        }
        st->row_count = CHAOS_HUD_MAX_ROWS;
        if (ms < 3000u)
            st->swap_ticks  = TD5_CHAOS_SWAP_COUNTDOWN_TICKS -
                              (int)(ms * TD5_CHAOS_SWAP_COUNTDOWN_TICKS / 3000u);
        else
            st->flash_ticks = TD5_CHAOS_SWAP_FLASH_TICKS -
                              (int)((ms - 3000u) * TD5_CHAOS_SWAP_FLASH_TICKS / 1500u);
        snprintf(st->label, sizeof st->label, "%s CP 3/5", td5_tr("SWAP AT"));
        return 1;
    }
#endif

    if (!td5_chaos_active()) return 0;
    seats = td5_chaos_seat_count();
    size  = td5_chaos_team_size();
    if (size < 1 || size > CHAOS_HUD_MAX_ROWS) return 0;

    /* Row order, not seat order: row 0 is whoever currently sits in row 0. */
    for (row = 0; row < size; row++) {
        for (seat = 0; seat < seats; seat++) {
            if (td5_chaos_team_of_seat(seat) != team) continue;
            if (td5_chaos_row_of_seat(seat)  != row)  continue;
            st->rows[st->row_count].player = seat + 1;
            /* [CHAOS CO-OP 2026-09-30] td5_chaos_seat_color, NOT the 6-wide
             * hud_filler_slot_color wheel: at 8 seats that wheel repeated, and
             * seats 0 and 6 (the collision) are on the SAME team under the
             * board's alternating seating, so one pane drew two identically
             * coloured rows. This is also the exact table the CHAOS TEAMS
             * board uses, so a seat keeps its colour from board to race. */
            st->rows[st->row_count].color  = td5_chaos_seat_color(seat);
            st->rows[st->row_count].role   =
                td5_tr(td5_chaos_role_name(td5_chaos_role_of_seat(seat)));
            st->row_count++;
            break;
        }
    }
    if (st->row_count <= 0) return 0;

    st->swap_ticks  = td5_chaos_swap_ticks_left(team);
    st->flash_ticks = td5_chaos_swap_flash_ticks(team);
    {
        /* The module writes the bare milestone ("CP 3/5", "LAP 2", "0:12"); the
         * "SWAP AT" wording is the HUD's, so it stays translatable here. */
        char raw[24];
        if (td5_chaos_next_milestone_label(team, raw, (int)sizeof raw) > 0 && raw[0])
            snprintf(st->label, sizeof st->label, "%s %s", td5_tr("SWAP AT"), raw);
    }
    return 1;
}

/* Big centred swap digit in the race-start countdown's LOOK: native HUD TTF
 * first (same helper + same COUNTDOWN_DIGIT_SCALE cap as the start countdown),
 * NUMBERS atlas cell as the fallback. */
static void chaos_hud_draw_big_digit(int digit, float cx, float cy, float sx, float sy)
{
    const float SCALE = 2.2f;   /* == COUNTDOWN_DIGIT_SCALE in the start countdown */
    if (digit < 0 || digit > 9) return;
    if (hud_countdown_ttf_on() &&
        hud_draw_centered_ttf_char((char)('0' + digit), cx, cy,
                                   sy * 24.0f * SCALE, 0xFFFFE070u))
        return;
    if (s_numbers_atlas) {
        int col = digit % 5, row = digit / 5;
        float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
        float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;
        float dw = sx * 16.0f * SCALE;
        float dh = sy * 24.0f * SCALE;
        TD5_SpriteQuad q;
        hud_build_quad(&q, 0, s_numbers_atlas->texture_page,
                       cx - dw * 0.5f, cy - dh * 0.5f,
                       cx + dw * 0.5f, cy + dh * 0.5f,
                       u0, v0, u0 + 15.0f, v0 + 23.0f, 0xFFFFFFFFu, HUD_DEPTH);
        hud_submit_quad(&q);
    }
}

/* Bitmap fallback (VectorUI/TTF not loaded): one centred line per pane, plus a
 * centred digit / SWAP! word. Same information, no per-entry colour — the text
 * queue is single-colour by construction. */
static void chaos_hud_draw_pane_bitmap(const TD5_HudViewLayout *vl,
                                       const ChaosStripState *st)
{
    char line[160];
    int  i, n = 0;

    line[0] = '\0';
    for (i = 0; i < st->row_count; i++)
        n += snprintf(line + n, (n < (int)sizeof line) ? sizeof line - (size_t)n : 0,
                      "%sP%d %s", i ? "   " : "", st->rows[i].player, st->rows[i].role);
    if (st->label[0])
        snprintf(line + n, (n < (int)sizeof line) ? sizeof line - (size_t)n : 0,
                 "   %s", st->label);

    td5_hud_queue_text(0, (int)vl->center_x, (int)(vl->vp_int_bottom - 20.0f), 1,
                       "%s", line);
    if (st->swap_ticks > 0) {
        int digit = (st->swap_ticks + 29) / 30;
        if (digit > 3) digit = 3;
        if (digit >= 1)
            td5_hud_queue_text(0, (int)vl->center_x, (int)vl->center_y, 1, "%d", digit);
    } else if (st->flash_ticks > 0) {
        td5_hud_queue_text(0, (int)vl->center_x, (int)vl->center_y, 1,
                           "%s", td5_tr("SWAP!"));
    }
    td5_hud_flush_text();
}

/* Lay out and draw one team pane's strip. */
static void chaos_hud_draw_pane(int v, const ChaosStripState *st)
{
    const TD5_HudViewLayout *vl = &s_view_layout[v];
    float L = vl->vp_int_left, R = vl->vp_int_right, B = vl->vp_int_bottom;
    float w = R - L;
    float sx, sy, ssx, inner_l, inner_r, avail, ts, gap, need, frame;
    float band_h, band_b, band_t, x, ny;
    int   i, pulse;
    char  pbuf[8];
    uint32_t band_col, label_col;

    if (w < 2.0f) return;
    sx  = vl->scale_x;
    sy  = vl->scale_y;
    ssx = sx * 1.15f;                       /* the speedo cluster's +15% scale */

    /* Fence the strip between the two bottom-corner widgets, using THEIR anchors:
     * the minimap spans vp_left + sx*8 .. + sx*115 (hud_set_minimap_for_view), the
     * speedo dial starts at vp_right - ssx*(96+16) (td5_hud_init_layout). */
    inner_l = L + sx * (8.0f + 115.0f + 6.0f);
    inner_r = R - ssx * 112.0f - sx * 6.0f;
    avail   = inner_r - inner_l;
    if (avail < 60.0f) return;              /* pane too small for a readable strip */

    if (!td5_hudfont_ready()) {             /* TTF-first, bitmap fallback */
        chaos_hud_draw_pane_bitmap(vl, st);
        return;
    }

    /* Same sizing treatment as the other per-pane text (name plate, WRECKS). */
    ts = (w / 640.0f) * 0.80f;
    if (hud_dpi_scale_on()) ts *= hud_size_mul();
    if (ts > 1.30f) ts = 1.30f;
    if (ts < 0.35f) ts = 0.35f;
    /* Enlarged role entries during the post-swap flash (plan 6.5). */
    if (st->flash_ticks > 0) ts *= 1.35f;
    gap = 14.0f * ts;

    /* Shrink to the fenced width so neither the flash nor a long readout can
     * push an entry under the speedo. */
    need = 0.0f;
    for (i = 0; i < st->row_count; i++) {
        snprintf(pbuf, sizeof pbuf, "P%d", st->rows[i].player);
        need += td5_vui_text_width(pbuf, ts) + 5.0f * ts
              + td5_vui_text_width(st->rows[i].role, ts) + gap;
    }
    if (st->label[0]) need += td5_vui_text_width(st->label, ts);
    if (need > avail && need > 1.0f) {
        float k = avail / need;
        ts  *= k;
        gap *= k;
        if (ts < 0.20f) return;             /* would be unreadable anyway */
    }

    /* Tuck the band inside the pane's identity frame when one is drawn. */
    frame = 0.0f;
    if (s_hud_id_active && s_view_count >= 2) {
        frame = 3.0f * (w / 640.0f);
        if (frame < 2.0f) frame = 2.0f;
        if (frame > 5.0f) frame = 5.0f;
    }
    band_h = 25.0f * ts;                    /* 15*ts cap band + 5*ts padding each side */
    band_b = B - frame - 2.0f * sy;
    band_t = band_b - band_h;

    /* ~3 Hz pulse while the countdown runs — render clock, display only (the
     * same trick td5_hud_draw_brokedown_prompt uses for its CONTINUE line). */
    pulse     = (st->swap_ticks > 0) && ((((int)(td5_plat_time_ms() / 160)) & 1) == 0);
    band_col  = pulse ? 0xC0384050u : 0xA0101018u;
    label_col = pulse ? 0xFFFFE070u : 0xFFC8C8C8u;

    td5_vui_quad(inner_l - 6.0f * ts, band_t,
                 avail + 12.0f * ts, band_h, band_col, -1, 0, 0, 0, 0);

    /* fe_draw_text anchors `y` at the glyph CELL TOP and the caps occupy cell
     * rows 8..23, so the cap band centres 15.5*ts below it (name-plate rule). */
    ny = (band_t + band_b) * 0.5f - 15.5f * ts;
    x  = inner_l;
    for (i = 0; i < st->row_count; i++) {
        snprintf(pbuf, sizeof pbuf, "P%d", st->rows[i].player);
        td5_vui_text(x, ny, pbuf, st->rows[i].color, ts, ts);
        x += td5_vui_text_width(pbuf, ts) + 5.0f * ts;
        td5_vui_text(x, ny, st->rows[i].role, 0xFFFFFFFFu, ts, ts);
        x += td5_vui_text_width(st->rows[i].role, ts) + gap;
    }
    if (st->label[0]) {
        float lx = inner_r - td5_vui_text_width(st->label, ts);
        if (lx < x) lx = x;                 /* never sit on the last entry */
        td5_vui_text(lx, ny, st->label, label_col, ts, ts);
    }

    if (st->swap_ticks > 0) {
        int digit = (st->swap_ticks + 29) / 30;   /* 90..61 -> 3, 60..31 -> 2, 30..1 -> 1 */
        if (digit > 3) digit = 3;
        if (digit >= 1)
            chaos_hud_draw_big_digit(digit, vl->center_x, vl->center_y, sx, sy);
    } else if (st->flash_ticks > 0) {
        float bs = ts * 2.0f;
        td5_vui_text_centered(vl->center_x, vl->center_y - 15.5f * bs,
                              td5_tr("SWAP!"), 0xFFFFE070u, bs, bs);
    }
}

/* Draw the CHAOS CO-OP role strips. Called from the tail of
 * td5_hud_render_overlays, in the restored full-screen pass (the same context
 * the damage bars and the BROKE DOWN prompt draw in). No-op unless the mode is
 * running or the dev layout preview is on. */
static void hud_draw_chaos_role_strips(void)
{
    int views, v;

    if (!chaos_hud_strip_on()) return;
    if (g_demo_mode != 0 && hud_demo_hud_on()) return;   /* demo shows the caption only */

    views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (v = 0; v < views; v++) {
        ChaosStripState st;
        int team = g_actor_slot_map[v];     /* team t drives racer slot t and pane t */
        if (team < 0 || team >= TD5_CHAOS_TEAMS) continue;
        if (!chaos_hud_build_state(team, &st)) continue;
        chaos_hud_draw_pane(v, &st);
    }
}

void td5_hud_render_overlays(float dt)
{
    /* dt is normalized 30 Hz frame time from td5_game.c. */

    /* [#3 DEMO-MODE HUD 2026-06-15] During the attract/demo (g_demo_mode), hide
     * the ENTIRE in-race HUD — speedo, minimap, timers, position/lap labels,
     * split dividers, MP car labels, FPS/debug overlay, etc. — and draw ONLY a
     * single centred "DEMO MODE" caption. Early-return here so none of the
     * per-view widgets, the post-loop overlays, or the split dividers below run.
     * The per-pane status text + player-id/MP-label paths self-gate on the same
     * knob (see td5_hud_draw_status_text / td5_hud_draw_player_id_overlays), so
     * this caption is the only HUD element on screen. Gate off (TD5RE_DEMO_HUD=0)
     * to keep the full HUD during the demo. */
    if (g_demo_mode != 0 && hud_demo_hud_on()) {
        float cx = g_render_width_f  * 0.5f;
        float cy = g_render_height_f * 0.5f;
        /* Screen-level scale (min of W/640, H/480), matching the post-loop
         * overlays + pause panel; trimmed by the in-race size multiplier so the
         * caption tracks the window like the rest of the HUD would. */
        float ssx = g_render_width_f  * (1.0f / 640.0f);
        float ssy = g_render_height_f * (1.0f / 480.0f);
        float sc  = (ssx < ssy) ? ssx : ssy;
        sc *= hud_size_mul();
        if (sc < 0.05f) sc = 1.0f;
        const char *cap = s_hud_string_table ? s_hud_string_table[10] : TR("DEMO MODE");

        /* Resolution-independent VectorUI text when available; otherwise fall back
         * to the bitmap glyph queue so the caption still shows with VectorUI off.
         * Caps span 15 design-px (cell-top anchor), so lift the y by 15.5 cap-units
         * to vertically centre the caption on the screen. */
        if (g_td5.ini.vector_ui && (td5_hudfont_ready() || td5_vui_hudfont_page() >= 0)) {
            float ts = sc * 1.6f;   /* a touch larger than body text — it's the only element */
            td5_vui_text_centered(cx, cy - 15.5f * ts, cap, 0xFFFFFFFFu, ts, ts);
        } else {
            /* Bitmap path: queue centred at screen coords. With the anchor flag
             * off, the #10 bitmap-DPI path scales the glyph size by the screen
             * scale and multiplies y by that same factor (hud_scale_text_pos),
             * so pre-divide y by sc to land back at the screen centre. (x is
             * centred, which hud_scale_text_pos leaves untouched.) When the #10
             * knob is off sc collapses to 1 there, so the raw centre is used. */
            s_hud_text_anchor_to_view = 0;
            s_cur_scale = NULL;
            float qy = hud_text_dpi_on() ? (cy / sc) : cy;
            td5_hud_queue_text(0, (int)cx, (int)qy, 1, "%s", cap);
            td5_hud_flush_text();
        }
        return;
    }

    s_cur_view = 0;
    s_hud_text_anchor_to_view = 1;   /* race text re-anchors to its pane */

    for (int v = 0; v < s_view_count; v++) {
        s_cur_view = v;
        s_cur_flags = s_hud_flags[v];
        s_cur_scale = (float *)&s_view_layout[v];
        s_hud_text_anchor_to_view = 1;   /* race text stays pane-anchored */
        /* [#R8 2026-06-19] In MP split-screen, size the per-pane status text
         * (race position, lap/total time, etc.) at the SCREEN scale like the
         * FPS/MS overlay — the pane scale_x is sfrac-reduced so the labels read
         * smaller than FPS. Only the QUEUED TEXT reads s_cur_scale->scale_x (via
         * hud_active_text_scale); the speedo/minimap/countdown read
         * vl->scale_x/_y directly, so pointing s_cur_scale at a temp layout with
         * scale_x = the screen scale enlarges ONLY the text, while anchor=1 keeps
         * it positioned in its pane. Knob TD5RE_MP_HUD_SCREEN_SCALE (default on). */
        {
            static int s_mp_screen_scale = -1;
            if (s_mp_screen_scale < 0) {
                s_mp_screen_scale = td5_env_flag_on("TD5RE_MP_HUD_SCREEN_SCALE");
            }
            if (s_view_count > 1 && s_mp_screen_scale) {
                static TD5_HudViewLayout s_status_layout;
                s_status_layout = s_view_layout[v];          /* keep pane vp coords */
                float ssx = g_render_width_f  * (1.0f / 640.0f);
                float ssy = g_render_height_f * (1.0f / 480.0f);
                s_status_layout.scale_x = (ssx < ssy) ? ssx : ssy;  /* screen scale, like FPS */
                s_cur_scale = (float *)&s_status_layout;
            }
        }
        int actor_slot = g_actor_slot_map[v];

        TD5_HudViewLayout *vl = &s_view_layout[v];
        float sx = vl->scale_x;
        float sy = vl->scale_y;
        uint32_t flags = *s_cur_flags;

        if ((g_tick_counter % 60u) == 0u) {
            TD5_LOG_D(LOG_TAG,
                      "overlay view %d: visible_mask=0x%08X",
                      v, (unsigned int)flags);
        }

        uint8_t *view_base = s_hud_prim_storage + (size_t)s_cur_view * HUD_VIEW_BLOCK;

        /* [REMOVED 2026-06-05] The TD6 synthesized "CHECKPOINT n/N" drive-through
         * banner (centered, ~2.5 s) was drawn here. User did not want a checkpoint
         * indicator at the top of the screen when passing a checkpoint, so the
         * draw block and its flash-timer state (s_td6_cp_flash_*) + setter were
         * removed. The underlying split-time checkpoint registration in td5_game.c
         * is unaffected — only the on-screen acknowledgement is gone. */

        /* --- Bit 0: Race position label --- */
        if (flags & TD5_HUD_POSITION_LABEL) {
            uint8_t pos = actor_race_position(actor_slot);
            char pos_txt[16];
            float px = vl->vp_int_left + 8.0f;
            float py = vl->vp_int_top + 8.0f;

            if (pos < 6) {
                snprintf(pos_txt, sizeof(pos_txt), "%s", s_hud_string_table[pos]);
            } else {
                /* [PORT: N-way] The SNK position table only has 1ST..6TH; for a
                 * >6-racer field generate the ordinal (positions 7..16 are all
                 * "TH"). Without this, 7th+ read the next table entries
                 * ("WRONG WAY", "PIT STOP", ...). */
                snprintf(pos_txt, sizeof(pos_txt), "%dTH", (int)pos + 1);
            }

            /* [W5 POSITION POP 2026-09-29] When this pane's car GAINS a place,
             * punch the label up and let it settle back. Per-pane state, keyed
             * on the sim tick (not the frame) so the animation lasts the same
             * wall time at any frame rate, and the growth is CENTRED on the
             * label instead of pushing it out of the pane corner. Losing a
             * place is deliberately silent. */
            float pop = hud_position_pop_scale(v, (int)pos);
            if (pop > 1.0f) {
                /* hud_scale_text_pos re-anchors a left/top-aligned label as
                 * (corner + offset * scale), so the offset has to be
                 * pre-divided by the pop and shifted by half the label's growth
                 * to keep the glyph block centred on where it normally sits.
                 * Nominal unscaled cell: ~10 px per glyph, ~14 px tall. */
                float nom_w = (float)strlen(pos_txt) * 10.0f;
                float nom_h = 14.0f;
                float dx = (8.0f + nom_w * 0.5f * (1.0f - pop)) / pop;
                float dy = (8.0f + nom_h * 0.5f * (1.0f - pop)) / pop;
                px = vl->vp_int_left + dx;
                py = vl->vp_int_top  + dy;
                s_hud_next_text_scale = pop;
            }
            td5_hud_queue_text(0, (int)px, (int)py, 0, "%s", pos_txt);
        }

        /* --- Bit 7: Total timer "%s %d" / cop-chase POINTS --- */
        if (flags & TD5_HUD_TOTAL_TIMER) {
            if (g_td5.wanted_mode_enabled) {
                /* Cop chase: bit 0x80 is the "POINTS" line (the ram score —
                 * +10 light hit / +20 heavy / +50 bust), NOT a timer. Confirmed
                 * against the original's on-screen HUD ("POINTS N" under
                 * "ARRESTS N"). [FIX 2026-05-31] The score accrues to the
                 * player/cop at accumulated_score (+0x2C8). */
                /* [COP-CHASE 2026-06-21] Top-CENTRE, larger HUD face, just below the
                 * ARRESTS line (from the LAP_COUNTER block). Scale via
                 * TD5RE_COPCHASE_HUD_SCALE.
                 * [AI COP 2026-06-23] Show the cop score (POINTS/ARRESTS) only on
                 * the COP's own pane — keyed off the effective cop slot, NOT a
                 * hardcoded slot 0. With an AI cop no human pane is the cop, so the
                 * suspects no longer see (and read as) the cop.
                 * [multi-cop 2026-06-24] is_cop is mask-aware: each cop pane shows
                 * its OWN score (per-actor), not just the primary cop. */
                if (td5_game_cop_chase_is_cop(actor_slot)) {
                    s_hud_next_text_scale = copchase_hud_text_scale();
                    td5_hud_queue_text(0,
                        (int)vl->center_x,
                        (int)(vl->vp_int_top + 30.0f + hud_top_center_shift_y(v)),
                        1,
                        "POINTS %d", (int)td5_game_get_result_secondary(actor_slot));
                }
            } else {
                td5_hud_queue_text(0,
                    (int)(vl->vp_int_left + 8.0f),
                    (int)(vl->vp_int_top + 24.0f),
                    0,
                    "%s %d", s_hud_string_table[11], 0 /* timer value */);
            }
        }

        /* --- Bit 9: Circuit lap count --- */
        if (flags & TD5_HUD_CIRCUIT_LAPS) {
            int cur_lap = td5_game_get_player_lap(actor_slot) + 1;
            int total_laps = g_td5.circuit_lap_count;
            /* [LAP CLAMP 2026-09-12] td5_game_get_player_lap returns COMPLETED laps
             * (checkpoint_index). When the player crosses the finish line of the
             * final lap the counter increments one past the total, so on a 1-lap
             * circuit the end-of-race animation showed "LAP 2/1". You are never
             * legitimately STARTING a lap beyond the last, so clamp the displayed
             * current lap to the total. Display-only — no sim state touched. */
            if (cur_lap > total_laps) cur_lap = total_laps;
            td5_hud_queue_text(0,
                (int)(vl->vp_int_left + 8.0f),
                (int)(vl->vp_int_top + 40.0f),
                0,
                "%s %d/%d", s_hud_string_table[12], cur_lap, total_laps);
        }

        /* --- Bit 8: Lap/checkpoint counter --- */
        if (flags & TD5_HUD_LAP_COUNTER) {
            if (g_td5.wanted_mode_enabled) {
                /* Cop chase: bit 0x100 was the arrest indicator (orig
                 * g_wantedArrestCounter @ 0x004bead0, "ARRESTS N"; the port's
                 * 2026-06-27 per-cop scoreboard). [2026-08-19] Removed at user
                 * request — nothing is drawn here in cop chase now. */
            } else {
                td5_hud_queue_text(0,
                    (int)(vl->vp_int_left + 8.0f),
                    (int)(vl->vp_int_top + 8.0f),
                    0,
                    "%s %d", s_hud_string_table[11], 0);
            }
        }

        /* --- Bit 1: Lap timers --- */
        if (flags & TD5_HUD_LAP_TIMERS) {
            for (int r = 0; r < 6; r++) {
                uint16_t time_raw = actor_lap_time(actor_slot, r);
                int total_cs = ((int)time_raw * 100) / 30;
                if (total_cs == 0) continue;

                int mins = total_cs / 6000;
                int secs = (total_cs / 100) % 60;
                int hundredths = total_cs % 100;

                if (r == 0) {
                    td5_hud_queue_text(0,
                        (int)(vl->vp_int_right - 120.0f),
                        (int)(vl->vp_int_top + 8.0f),
                        0,
                        "%s %02d:%02d.%02d",
                        s_hud_string_table[11],
                        mins, secs, hundredths);
                } else {
                    td5_hud_queue_text(0,
                        (int)(vl->vp_int_right - 80.0f),
                        (int)(vl->vp_int_top + 8.0f + r * 16.0f),
                        0,
                        "%02d:%02d.%02d",
                        mins, secs, hundredths);
                }
            }
        }

        /* --- Bit 2: Speedometer (needle + gear + digits) --- */
        if (flags & TD5_HUD_SPEEDOMETER) {
            int32_t engine_speed = actor_engine_speed(actor_slot);
            int16_t max_rpm     = actor_max_rpm(actor_slot);

            /* Needle sweeps clockwise from ~7 o'clock (0 RPM) to ~5 o'clock (redline).
             * Base 0x400 (90° in 12-bit); add RPM contribution to sweep clockwise.
             * Sweep range 0xA5A ≈ 233° matches the original dial arc.
             * Original formula: angle = (speed * 0xA5A) / maxRPM + 0x400 */
            uint32_t needle_angle;
            if (max_rpm > 0) {
                uint32_t rpm_offset = (uint32_t)((engine_speed * 0xA5A) / (int32_t)max_rpm);
                needle_angle = (rpm_offset + 0x400) & 0xFFF;
            } else {
                needle_angle = 0x400;
            }

            float cos_a = td5_cos_12bit(needle_angle);
            float sin_a = td5_sin_12bit(needle_angle);

            /* [user 2026-06-13] Speedometer +15%. Every speedo element is
             * anchored to the bottom-right corner via sx/sy offsets, so scaling
             * sx/sy by 1.15 for the whole cluster (dial, needle, digits, gear)
             * grows it uniformly about that corner and stays aligned. */
            const float SPEEDO_SCALE = 1.15f;
            float ssx = sx * SPEEDO_SCALE;
            float ssy = sy * SPEEDO_SCALE;
            /* Needle center is at speedometer center */
            float cx = vl->vp_int_right - ssx * 64.0f;
            float cy = vl->vp_int_bottom - ssy * 56.0f;

            /* When the vectorized dial is active it is drawn as a true CIRCLE
             * (radius from sy), so the needle uses a uniform sy scale on both
             * axes to stay inside the circular face. Without it (baked-dial
             * fallback) the needle keeps the original elliptical sx/sy scale to
             * match the stretched 96x96 texture. */
            int   use_vec = td5_vui_gauge_available();
            /* Vector dial: circular needle (uniform sy scale) so it stays inside
             * the circular SDF dial. Baked-dial fallback keeps the faithful
             * elliptical sx/sy needle. */
            float nsx = use_vec ? ssy : ssx;
            float nsy = ssy;

            /* V0: near end (9 units into dial), V2: far tip (45 units out) */
            float near_x = cx - cos_a * nsx * 9.0f;
            float near_y = cy - sin_a * nsy * 9.0f;

            float base_offset_x = sin_a * nsx * 2.0f;
            float base_offset_y = cos_a * nsy * 2.0f;

            float tip_x = cx + cos_a * nsx * 45.0f;
            float tip_y = cy + sin_a * nsy * 45.0f;

            TD5_LOG_I(LOG_TAG, "speedo: rpm=%d max=%d angle=0x%03X cos=%.3f sin=%.3f cx=%.1f cy=%.1f tip=(%.1f,%.1f) near=(%.1f,%.1f)",
                engine_speed, max_rpm, needle_angle, cos_a, sin_a, cx, cy, tip_x, tip_y, near_x, near_y);

            /* Build needle quad: V0=near(9), V1=left-perp, V2=far-tip(45), V3=right-perp */
            /* Needle uses mode 1 (position + color, no texture) */
            struct {
                void *dest;
                int   mode;
                float x[4], y[4];
                float depth[4];
                float u[4], v[4];
                uint32_t color[4];
                int tex, pad;
            } needle_params;

            needle_params.dest = view_base + 0x39C; /* needle quad offset */
            needle_params.mode = 1;
            needle_params.x[0] = near_x;
            needle_params.x[1] = cx - base_offset_x;
            needle_params.x[2] = tip_x;
            needle_params.x[3] = cx + base_offset_x;
            needle_params.y[0] = near_y;
            needle_params.y[1] = cy + base_offset_y;
            needle_params.y[2] = tip_y;
            needle_params.y[3] = cy - base_offset_y;
            for (int i = 0; i < 4; i++) needle_params.depth[i] = HUD_DEPTH;
            memset(needle_params.u, 0, sizeof(needle_params.u));
            memset(needle_params.v, 0, sizeof(needle_params.v));
            for (int i = 0; i < 4; i++) needle_params.color[i] = 0xFFFFFFFF;
            needle_params.tex = HUD_WHITE_TEX_PAGE;
            needle_params.pad = 0;

            td5_render_build_sprite_quad((int *)&needle_params);

            /* Update gear indicator UV from GEARNUMBERS atlas (linear strip,
             * 8 slots × 16px wide). Real atlas order matches gear byte:
             * 0=R, 1=N, 2=1st, 3=2nd, 4=3rd, 5=4th, 6=5th, 7=6th.
             * No remapping needed — atlas_idx == gear byte. */
            uint8_t gear = actor_gear(actor_slot);
            uint8_t atlas_idx = gear & 7;
            {
                float gu = (float)atlas_idx * 16.0f + (float)s_gearnumbers_atlas->atlas_x;
                float gv = (float)s_gearnumbers_atlas->atlas_y;
                hud_build_quad(
                    view_base + GEAR_QUAD_OFF,
                    2, s_gearnumbers_atlas->texture_page,
                    0.0f, 0.0f, 0.0f, 0.0f,
                    gu + 0.5f, gv + 0.5f,
                    gu + 15.5f, gv + 15.5f,
                    0xFFFFFFFF, HUD_DEPTH
                );
            }

            /* Compute speed from actual world velocity, not CRGT pseudo-speed.
             * actor+0x314 (longitudinal_speed) is RPM-encoded by CRGT for RWD/AWD
             * and drops to 0 when throttle is released, even though the car is
             * still moving. Instead, project world velocity onto heading. */
            uint8_t *_actor_a = (uint8_t *)actor_ptr(actor_slot);
            int32_t vx = TD5_ACTOR_AT(_actor_a)->linear_velocity_x;  /* linear_velocity_x */
            int32_t vz = TD5_ACTOR_AT(_actor_a)->linear_velocity_z;  /* linear_velocity_z */
            int32_t heading_accum = TD5_ACTOR_AT(_actor_a)->euler_accum.yaw; /* euler_accum.yaw */
            int32_t h12 = (heading_accum >> 8) & 0xFFF;
            double hrad = (double)h12 * (2.0 * 3.14159265358979323846 / 4096.0);
            int32_t sin_h = (int32_t)(sin(hrad) * 4096.0);
            int32_t cos_h = (int32_t)(cos(hrad) * 4096.0);
            int32_t speed_raw = (vx * sin_h + vz * cos_h) >> 12; /* body-frame longitudinal */
            /* Original clamps negative speed to 0 [CONFIRMED @ 0x4388A0].
             * [RUN1 2026-09-26] PORT CHANGE (user request): show the magnitude
             * while reversing too, so the readout tracks reverse speed instead
             * of sitting at 0. */
            if (speed_raw < 0) speed_raw = -speed_raw;
            speed_raw >>= 8;

            /* [S01 2026-06-04] Units from the live Display-options setting
             * (g_td5.ini.speed_units; 0=MPH, 1=KPH). g_kph_mode was initialized
             * to 0 and NEVER synced to the saved preference, so the speedo always
             * showed MPH regardless of the menu choice — read the INI value and
             * keep g_kph_mode mirrored for any other reader. The MPH round-to-
             * nearest bias is +626 (orig +0x272 @0x438ed4), not 625. */
            int speed_display;
            g_kph_mode = g_td5.ini.speed_units;
            if (g_kph_mode == 0) {
                speed_display = (speed_raw * 256 + 626) / 1252; /* MPH [CONFIRMED @0x438ed4] */
            } else {
                speed_display = (speed_raw * 256 + 389) / 778;  /* KPH [CONFIRMED @0x438ebc] */
            }

            /* Build and submit speed digit quads using SPEEDOFONT atlas
             * (linear strip of 10 digits, 16px wide each at atlas (96,160)).
             * Original renders right-to-left: ones at anchor, each additional
             * digit subtracts (glyph_w + 2.0) moving LEFT (0x438E90).
             * Inter-digit gap is 2.0 [CONFIRMED @ 0x45d6d8]. */
            /* Bigger digits, kept at the same spot (left anchor + original
             * bottom edge, growing upward). */
            float sf_gw = ssx * 19.0f;   /* speed digits scale with the +15% dial */
            float dh    = ssy * 32.0f;
            /* [#5 2026-06-15] Inter-digit pitch. Original advance is glyph_w + 2px
             * [CONFIRMED @ 0x45d6d8]; when the tighten knob is on, drop the 2px gap
             * and pull each digit ~14% closer (pitch = glyph_w * 0.86). The glyph
             * WIDTH (sf_gw) is unchanged so digits aren't squished — only the
             * advance shrinks. sf_x0 (the left-most digit anchor, below) is left
             * untouched, so only the non-leftmost digits move left. */
            float sf_step = hud_speedo_spacing_on() ? (sf_gw * 0.86f) : (sf_gw + 2.0f);
            float sf_x0 = vl->vp_int_right - ssx * 60.0f;
            float sf_y1 = vl->vp_int_bottom - ssy * 7.0f;   /* original bottom edge */
            float sf_y0 = sf_y1 - dh;
            float digit_u_base = (float)s_speedofont_atlas->atlas_x;
            float digit_v_base = (float)s_speedofont_atlas->atlas_y;
            int   sf_pg = s_speedofont_atlas->texture_page;

            int ones = speed_display % 10;
            int tens_val = (speed_display / 10) % 10;
            int hundreds_val = speed_display / 100;

            /* Determine digit count to compute right-shifted anchor.
             * All digits shift right so the leftmost digit stays at sf_x0. */
            int num_digits = 1;
            if (speed_display >= 100) num_digits = 3;
            else if (speed_display >= 10) num_digits = 2;

            /* Ones anchor: rightmost position = sf_x0 + (num_digits-1) * step */
            float ones_x = sf_x0 + (float)(num_digits - 1) * sf_step;

            /* Submit speedo dial: crisp SDF dial + RPM tach arc when VectorUI
             * is available, otherwise the baked 96x96 GDI dial texture. Drawn
             * BEFORE the needle (immediate-mode call order = z-order) so the
             * needle/digits paint on top of the dial face. */
            if (use_vec) {
                hud_vector_speedo_tach(cx, cy, ssy);   /* +15% radius */
            } else {
                hud_submit_quad(view_base + SPEEDO_QUAD_OFF);
            }
            /* Submit needle */
            hud_submit_quad(view_base + 0x39C);

            /* Speed digits: VectorUI draws crisp GREEN digits from the NUMBERS
             * SDF (SPEEDOFONT is empty in the asset); otherwise the baked
             * SPEEDOFONT quads. Right-to-left: ones at anchor, then tens/hundreds. */
            const uint32_t SPEED_GREEN = 0xFF3CDC3Cu;
            float dx = ones_x;
            if (use_vec) {
                hud_vector_speed_digit(ones, dx, sf_y0, sf_gw, dh, SPEED_GREEN);
            } else {
                float u_ones = digit_u_base + (float)ones * 16.0f + 0.5f;
                hud_build_quad(view_base + SPEEDFONT_BASE_OFF, 0, sf_pg,
                    dx, sf_y0, dx + sf_gw, sf_y1,
                    u_ones, digit_v_base + 0.5f, u_ones + 15.5f, digit_v_base + 23.5f,
                    0xFFFFFFFF, HUD_DEPTH);
                hud_submit_quad(view_base + SPEEDFONT_BASE_OFF);
            }

            /* Tens digit if speed >= 10 (one step LEFT of ones) */
            if (speed_display >= 10) {
                dx = ones_x - sf_step;
                if (use_vec) {
                    hud_vector_speed_digit(tens_val, dx, sf_y0, sf_gw, dh, SPEED_GREEN);
                } else {
                    float u_tens = digit_u_base + (float)tens_val * 16.0f + 0.5f;
                    hud_build_quad(view_base + SPEEDFONT_BASE_OFF + TD5_HUD_GLYPH_QUAD_SIZE, 0, sf_pg,
                        dx, sf_y0, dx + sf_gw, sf_y1,
                        u_tens, digit_v_base + 0.5f, u_tens + 15.5f, digit_v_base + 23.5f,
                        0xFFFFFFFF, HUD_DEPTH);
                    hud_submit_quad(view_base + SPEEDFONT_BASE_OFF + TD5_HUD_GLYPH_QUAD_SIZE);
                }

                /* Hundreds digit if speed >= 100 (two steps LEFT of ones) */
                if (speed_display >= 100) {
                    dx = ones_x - 2.0f * sf_step;
                    if (use_vec) {
                        hud_vector_speed_digit(hundreds_val, dx, sf_y0, sf_gw, dh, SPEED_GREEN);
                    } else {
                        float u_hund = digit_u_base + (float)hundreds_val * 16.0f + 0.5f;
                        hud_build_quad(view_base + SPEEDFONT_BASE_OFF + 2 * TD5_HUD_GLYPH_QUAD_SIZE, 0, sf_pg,
                            dx, sf_y0, dx + sf_gw, sf_y1,
                            u_hund, digit_v_base + 0.5f, u_hund + 15.5f, digit_v_base + 23.5f,
                            0xFFFFFFFF, HUD_DEPTH);
                        hud_submit_quad(view_base + SPEEDFONT_BASE_OFF + 2 * TD5_HUD_GLYPH_QUAD_SIZE);
                    }
                }
            }

            /* Gear indicator: VectorUI draws a gold gear character from the FONT
             * SDF (GEARNUMBERS is empty in the asset); otherwise the baked quad. */
            /* Submit gear indicator */
            hud_submit_quad(view_base + GEAR_QUAD_OFF);

            /* [PORT ENHANCEMENT 2026-07-20] Shift-change arrow indicators.
             * A flashing UP triangle appears just above the dial as engine
             * revs approach and pass the ideal shift point; its COLOUR reads
             * out the rev band so the player knows WHEN to shift:
             *   BLUE  (>= TD5RE_SHIFT_BLUE_PCT)  approaching — get ready
             *   GREEN (>= TD5RE_SHIFT_UP_PCT)    ideal shift-up window
             *   RED   (>= TD5RE_SHIFT_RED_PCT)   over-revving — shift NOW
             * A steady AMBER DOWN triangle appears when revs fall too low in a
             * forward gear (lugging) prompting a shift DOWN. Only one shows at
             * a time; drawn per-pane so each split-screen player sees their own.
             * Active in ALL race modes (drag included). If the car keeps over-
             * revving (red) for TD5RE_OVERREV_WARN_MS a pulsating red border is
             * drawn around this pane. The colour bands here MATCH the timing
             * penalty applied at the manual-upshift event in td5_input.c. Knobs:
             *   TD5RE_SHIFT_INDICATOR  1=on (default), 0=off
             *   TD5RE_SHIFT_BLUE_PCT   redline fraction for "approaching" (78)
             *   TD5RE_SHIFT_UP_PCT     redline fraction for ideal shift-up (90)
             *   TD5RE_SHIFT_RED_PCT    redline fraction for over-rev (97)
             *   TD5RE_SHIFT_DOWN_PCT   low-rev fraction for shift-down (def 25)
             *   TD5RE_OVERREV_WARN_MS  ms of continuous over-rev before the
             *                          pulsating border shows (default 1500)
             * Gear byte: 0=R 1=N 2=1st .. 7=6th. Up only in a forward gear
             * below top gear; down only in 2nd gear (byte 3) or higher. */
            {
                static int s_shift_init = 0;
                static int s_shift_on = 1;
                static int s_blue_pct = 78, s_green_pct = 90, s_red_pct = 97, s_dn_pct = 25;
                static int s_overrev_warn_ms = 1500;
                if (!s_shift_init) {
                    s_shift_on    = td5_env_int("TD5RE_SHIFT_INDICATOR", 1, 0, 1);
                    s_green_pct   = td5_env_int("TD5RE_SHIFT_UP_PCT", 90, 50, 100);
                    s_blue_pct    = td5_env_int("TD5RE_SHIFT_BLUE_PCT", 78, 40, 99);
                    s_red_pct     = td5_env_int("TD5RE_SHIFT_RED_PCT", 97, 60, 100);
                    s_dn_pct      = td5_env_int("TD5RE_SHIFT_DOWN_PCT", 25, 0, 60);
                    s_overrev_warn_ms = td5_env_int("TD5RE_OVERREV_WARN_MS", 1500, 300, 8000);
                    /* keep the bands strictly ordered: blue < green < red */
                    if (s_blue_pct >= s_green_pct) s_blue_pct = s_green_pct - 1;
                    if (s_red_pct  <= s_green_pct) s_red_pct  = s_green_pct + 1;
                    s_shift_init = 1;
                    TD5_LOG_I(LOG_TAG,
                        "Shift indicator: on=%d blue=%d%% green=%d%% red=%d%% down=%d%% warn=%dms",
                        s_shift_on, s_blue_pct, s_green_pct, s_red_pct, s_dn_pct, s_overrev_warn_ms);
                }
                if (s_shift_on && max_rpm > 0 && v >= 0 && v < MAX_HUD_VIEWS) {
                    /* [SHIFT TIMING 2026-08-05] The GREEN "ideal shift-up" band
                     * now tracks the car's OWN tuned per-gear upshift RPM
                     * (carparam phys+0x3E+gear*2) instead of a flat % of
                     * redline, so the ideal point is right for each gear (low
                     * gears whose tuned shift RPM sits below 90%-redline no
                     * longer feel "too short"). BLUE (approaching) and RED
                     * (over-rev) keep their proportional offset around GREEN so
                     * the *_PCT knobs still express the approach / over-rev
                     * margins. DOWN uses the tuned downshift RPM. Falls back to
                     * the flat %-of-redline model when the carparam threshold is
                     * missing or degenerate (<=0 or >= redline). */
                    int blue_thr, green_thr, red_thr, dn_thr;
                    {
                        int up_rpm = (gear >= 2 && gear <= 7)
                                   ? actor_gear_upshift_rpm(actor_slot, gear) : 0;
                        int dn_rpm = (gear >= 2 && gear <= 7)
                                   ? actor_gear_downshift_rpm(actor_slot, gear) : 0;
                        if (up_rpm > 0 && up_rpm < (int)max_rpm && s_green_pct > 0) {
                            green_thr = up_rpm;
                            blue_thr  = green_thr * s_blue_pct / s_green_pct;
                            red_thr   = green_thr * s_red_pct  / s_green_pct;
                            if (red_thr >= (int)max_rpm) red_thr = (int)max_rpm;
                            if (red_thr <= green_thr)    red_thr = green_thr + 1;
                        } else {
                            blue_thr  = (int)max_rpm * s_blue_pct  / 100;
                            green_thr = (int)max_rpm * s_green_pct / 100;
                            red_thr   = (int)max_rpm * s_red_pct   / 100;
                        }
                        dn_thr = (dn_rpm > 0 && dn_rpm < (int)max_rpm)
                               ? dn_rpm : ((int)max_rpm * s_dn_pct / 100);
                    }

                    int upshiftable = (gear >= 2 && gear < 7);
                    int want_up     = upshiftable && engine_speed >= blue_thr;
                    int want_down   = (gear >= 3 && engine_speed <= dn_thr);
                    if (want_up) want_down = 0;   /* mutually exclusive; up wins */

                    /* Up-arrow colour reads out the rev band. */
                    uint32_t up_col;
                    int overrev = 0;
                    if (engine_speed >= red_thr) {
                        up_col  = 0xFFE0202Au;   /* red   — over-revving */
                        overrev = 1;
                    } else if (engine_speed >= green_thr) {
                        up_col  = 0xFF3CDC3Cu;   /* green — ideal shift-up */
                    } else {
                        up_col  = 0xFF3C9CFFu;   /* blue  — approaching */
                    }

                    /* Track continuous over-rev time in a forward, upshiftable
                     * gear so the pulsating warning only fires when the player
                     * is genuinely bouncing off the limiter (not in top gear
                     * or neutral). */
                    uint32_t now_ms = td5_plat_time_ms();
                    if (overrev && upshiftable) {
                        if (s_overrev_since_ms[v] == 0u) s_overrev_since_ms[v] = now_ms;
                    } else {
                        s_overrev_since_ms[v] = 0u;
                    }

                    /* Blink; the red (over-rev) arrow blinks faster to read as
                     * urgent. Draw the arrow on white so the vertex colour is
                     * exact (sampling the COLOURS atlas texel rendered black). */
                    uint32_t blink_div = overrev ? 100u : 180u;
                    if ((want_up || want_down) &&
                        (((now_ms / blink_div) & 1u) == 0u)) {
                        float half   = ssx * 9.0f;          /* half base width */
                        float ay_top = cy - ssy * 66.0f;    /* just above dial */
                        float ay_bot = cy - ssy * 52.0f;
                        const uint32_t DN_COL = 0xFFFF9420u;  /* amber: shift down */
                        TD5_SpriteQuad q;
                        if (want_up) {
                            /* apex up: TL=TR=apex(top,centre); BL/BR=base(bottom) */
                            hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
                                cx,        ay_top,   /* TL (apex) */
                                cx - half, ay_bot,   /* BL */
                                cx + half, ay_bot,   /* BR */
                                cx,        ay_top,   /* TR (apex) */
                                0.0f, 0.0f, 0.0f, 0.0f, up_col, HUD_DEPTH);
                        } else {
                            /* apex down: base at top, BL=BR=apex(bottom,centre) */
                            hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
                                cx - half, ay_top,   /* TL */
                                cx,        ay_bot,   /* BL (apex) */
                                cx,        ay_bot,   /* BR (apex) */
                                cx + half, ay_top,   /* TR */
                                0.0f, 0.0f, 0.0f, 0.0f, DN_COL, HUD_DEPTH);
                        }
                        hud_submit_quad(&q);
                    }

                    /* [GEARBOX REWORK 2026-08-20] Earned manual-bonus readout.
                     * Driving manual pays a floor bonus; clean (green-band)
                     * shifts earn it up toward TD5RE_MANUAL_MAX_PCT, and mistimed
                     * shifts give it back. An invisible reward is no reward, so
                     * show the live number under the dial with the streak pips so
                     * the player can watch it build and decay. -1 = nothing to
                     * show (automatic gearbox / feature off). */
                    {
                        int bonus_pct = td5_physics_shift_quality_hud_pct(actor_slot);
                        if (bonus_pct >= 0) {
                            int streak = td5_physics_shift_quality_streak(actor_slot);
                            int len    = td5_physics_shift_quality_streak_len();
                            /* Compact streak bar, e.g. "+38% ***--" at 3/5. */
                            char pips[24];
                            int np = (len > 20) ? 20 : len;
                            for (int i = 0; i < np; i++)
                                pips[i] = (i < streak) ? '*' : '-';
                            pips[np] = '\0';
                            td5_hud_queue_text(0, (int)cx,
                                               (int)(cy + ssy * 30.0f), 1,
                                               "+%d%% %s", bonus_pct, pips);
                        }
                    }

                    /* Pulsating red border once the car has been over-revving
                     * continuously for TD5RE_OVERREV_WARN_MS — a loud "you are
                     * hurting the engine, SHIFT" cue. Four edge bars around the
                     * pane, alpha pulsing on a ~600ms triangle wave. Drawn on
                     * the 1x1 white page (alpha-blended like the pause dimmer). */
                    if (s_overrev_since_ms[v] != 0u &&
                        (now_ms - s_overrev_since_ms[v]) >= (uint32_t)s_overrev_warn_ms) {
                        uint32_t ph = now_ms % 600u;
                        float pulse = (ph < 300u) ? ((float)ph / 300.0f)
                                                  : (1.0f - (float)(ph - 300u) / 300.0f);
                        uint32_t alpha = (uint32_t)(60.0f + pulse * 150.0f);  /* 60..210 */
                        uint32_t bcol  = (alpha << 24) | 0x00E01818u;         /* red */
                        float L = vl->vp_int_left,  R = vl->vp_int_right;
                        float T = vl->vp_int_top,   B = vl->vp_int_bottom;
                        float th = (B - T) * 0.055f;                          /* bar thickness */
                        TD5_SpriteQuad qb;
                        /* top */
                        hud_build_quad_warped(&qb, HUD_WHITE_TEX_PAGE,
                            L, T, L, T + th, R, T + th, R, T,
                            0.0f, 0.0f, 0.0f, 0.0f, bcol, HUD_DEPTH);
                        hud_submit_quad(&qb);
                        /* bottom */
                        hud_build_quad_warped(&qb, HUD_WHITE_TEX_PAGE,
                            L, B - th, L, B, R, B, R, B - th,
                            0.0f, 0.0f, 0.0f, 0.0f, bcol, HUD_DEPTH);
                        hud_submit_quad(&qb);
                        /* left — inset vertically to [T+th, B-th] so it butts
                         * against (does not overlap) the top/bottom bars. The
                         * old full-height left/right bars double-covered all
                         * four corners; with alpha blend the corners composited
                         * at ~2x alpha and pulsed brighter ("shown double").
                         * Each corner is now covered by exactly one bar. */
                        hud_build_quad_warped(&qb, HUD_WHITE_TEX_PAGE,
                            L, T + th, L, B - th, L + th, B - th, L + th, T + th,
                            0.0f, 0.0f, 0.0f, 0.0f, bcol, HUD_DEPTH);
                        hud_submit_quad(&qb);
                        /* right — inset vertically to [T+th, B-th] (see left) */
                        hud_build_quad_warped(&qb, HUD_WHITE_TEX_PAGE,
                            R - th, T + th, R - th, B - th, R, B - th, R, T + th,
                            0.0f, 0.0f, 0.0f, 0.0f, bcol, HUD_DEPTH);
                        hud_submit_quad(&qb);
                    }
                }
            }
        }

        /* --- Bit 6: Metric digit display ---
         * Original RenderRaceHudOverlays @ 0x004391CC gates this on
         * g_specialEncounterType != 0 — the metric-digits widget is
         * the P2P checkpoint countdown sprite block (digits at quad
         * offsets +0x115/+0x143/+0x171, +0x1cd in odometer mode). */
        {
            static int s_log_div = 0;
            if ((++s_log_div % 60) == 0) {
                TD5_LOG_I(LOG_TAG,
                          "metric-digits gate: flags=0x%08X bit40=%d se=%d atlas=%p mode=%d val=%u",
                          (unsigned int)flags,
                          (int)((flags & TD5_HUD_METRIC_DIGITS) != 0),
                          g_special_encounter,
                          (void *)s_numbers_atlas,
                          g_hud_metric_mode,
                          (unsigned int)s_metric_value);
            }
        }
        if ((flags & TD5_HUD_METRIC_DIGITS) && g_special_encounter != 0 && s_numbers_atlas != NULL) {
            int metric_ok = td5_hud_build_metric_digits();
            if (metric_ok) {
                /* [#1 2026-06-19] The checkpoint countdown (FINISH_TIMER mode)
                 * draws through the race-countdown TTF, DPI-scaled; only fall
                 * back to the fixed-pixel bitmap digits if the TTF didn't draw.
                 * Other metric modes (FPS/odometer/gear) keep the bitmap path. */
                int drew_ttf = 0;
                if (g_hud_metric_mode == TD5_METRIC_FINISH_TIMER)
                    drew_ttf = hud_draw_checkpoint_timer_ttf(s_cur_view, s_metric_value);
                if (!drew_ttf) {
                    /* Submit the 4th digit if in odometer mode */
                    if (g_hud_metric_mode == TD5_METRIC_ODOMETER) {
                        hud_submit_quad(view_base + 0x734);
                    }
                    /* Submit hundreds, tens, ones */
                    hud_submit_quad(view_base + 0x454);
                    hud_submit_quad(view_base + 0x50C);
                    hud_submit_quad(view_base + 0x5C4);
                }
            }
        }

        /* --- Bit 4: U-turn warning --- */
        if ((flags & TD5_HUD_UTURN_WARNING) && td5_roam_active()) {
            /* [GEO FREE ROAM HF] the stock U-turn icon + WRONG WAY caption, driven from the route
             * direction (td5_roam_race_wrong_way) instead of the span counters (roam has no spans) */
            /* [roam RA] each pane its own human's FINISH / WRONG WAY (pane 0 = slot 0 in single player) */
            if (td5_roam_race_human_finished(actor_slot) && (g_tick_counter & 0x3Fu) < 0x30u) {
                s_hud_next_text_scale = 1.6f;   /* the stock FINISH caption */
                td5_hud_queue_text(0, (int)vl->center_x,
                                   (int)(vl->vp_int_top + (vl->vp_int_bottom - vl->vp_int_top) * 0.14f),
                                   1, "%s", s_hud_string_table[8]);
            }
            if (td5_roam_race_human_wrong_way(actor_slot) && (g_tick_counter & 0x7Fu) < 0x60u) {
                hud_submit_quad(view_base + 0x67C);
                s_hud_next_text_scale = 1.6f;
                td5_hud_queue_text(0, (int)vl->center_x,
                                   (int)(vl->vp_int_top + (vl->vp_int_bottom - vl->vp_int_top) * 0.14f),
                                   1, "%s", s_hud_string_table[6]);
            }
        } else if (flags & TD5_HUD_UTURN_WARNING) {
            int16_t cur_span = actor_span_index(actor_slot);
            int prev_span = s_prev_span_pos[v];

            /* Track wrong-way movement */
            if ((int)cur_span < prev_span) {
                s_wrong_way_counter[v]++;
            }
            if (prev_span < (int)cur_span) {
                s_wrong_way_counter[v] = 0;
            }

            /* Check heading delta for > 90 degree wrong way */
            /* [FIX 2026-05-25 crash-compute-heading-delta-stride]: see matching
             * fix in td5_physics.c.  route_state stride is 0x47 DWORDS not BYTES;
             * use the helper that applies the correct stride.  route_idx is
             * captured but no longer multiplied in (helper re-derives slot from
             * the route_state's own RS_SLOT_INDEX). */
            (void)actor_route_index(actor_slot); /* side-effect: ensure index resolves */
            int32_t *rs_hud = td5_ai_get_route_state(actor_slot);  /* td5_ai.h */
            uint32_t heading_delta = rs_hud ? td5_compute_heading_delta(rs_hud) : 0;

            /* [FIX 2026-06-05b wrong-way detection — THE real bug]
             * td5_compute_heading_delta returns the NEGATED 12-bit route-vs-yaw
             * angle (its last op is `return 0u - t`), so the raw uint32 is either
             * 0 (car aligned with the route) or 0xFFFFFxxx (off-axis). The old
             * port test compared that RAW value against (0x3FF,0xC00) and so could
             * essentially never match (0xFFFFFxxx > 0xC00) — that is exactly why
             * "no wrong-way sign ever appears". Mask to 12 bits to recover the
             * real angular separation; the band is symmetric about 0x800 so it
             * correctly flags the car facing >90deg off-route. Confirmed live:
             * reversing gave heading_delta=0xFFFFF770 -> hd12=0x770 (in band) with
             * s_wrong_way_counter climbing 1..14. Kept the faithful two-signal
             * design: facing the wrong way AND sustained backward span progression
             * (the span counter, ++ when the span index drops below last frame's,
             * reset when it climbs). */
            uint32_t hd12 = heading_delta & 0xFFFu;
            int wrong_way = (hd12 > 0x3FF && hd12 < 0xC00) &&
                            (s_wrong_way_counter[v] > 2);

            if (wrong_way) {
                /* Slow, readable blink: ON for 96 of every 128 ticks (~75% duty).
                 * Slowed again 2026-06-19 (was 0x3F/0x30 = 64-tick period) at user
                 * request — flicker a little slower. Mostly-on so the warning stays
                 * legible while still pulsing for attention. */
                if ((g_tick_counter & 0x7Fu) < 0x60u) {
                    /* Pre-baked U-turn icon (UTURN sprite, centered). */
                    hud_submit_quad(view_base + 0x67C);
                    /* [FIX 2026-06-05 wrong-way warning — source-port HUD, no
                     * original equivalent] The UTURN icon alone did not read as a
                     * clear "you are going the wrong way" sign (user feedback: "no
                     * sign when going in the wrong direction"), so also draw a
                     * prominent flashing "WRONG WAY" caption through the same
                     * VectorUI HUD text path as the rest of the overlay. Drawn
                     * per-viewport: positioned from THIS view's layout and gated by
                     * this view's s_wrong_way_counter[v], so each split-screen pane
                     * shows its own warning. s_hud_string_table[6] is the SNK
                     * "WRONG WAY" label (see s_default_position_strings[6]). */
                    /* [2026-06-19] Bigger caption, moved higher (0.28->0.14 of the
                     * pane) so it sits ABOVE the U-turn icon/HUD textures instead of
                     * overlapping them. 1.6x via the one-shot size multiplier. */
                    s_hud_next_text_scale = 1.6f;
                    td5_hud_queue_text(0,
                        (int)vl->center_x,
                        (int)(vl->vp_int_top +
                              (vl->vp_int_bottom - vl->vp_int_top) * 0.14f),
                        1,
                        "%s", s_hud_string_table[6]);
                }
                if ((g_tick_counter % 30u) == 0u) {
                    TD5_LOG_I(LOG_TAG,
                        "wrong-way warning view %d active: hd12=0x%X counter=%d",
                        v, (unsigned int)hd12, s_wrong_way_counter[v]);
                }
            }

            s_prev_span_pos[v] = (int)cur_span;
        }

        /* --- Bit 31: Replay banner / "R" indicator (flashes every 32 ticks) --- */
        if ((flags & TD5_HUD_REPLAY_BANNER) && (g_tick_counter & 0x20)) {
            /* (18) [2026-06-14] Render the replay "R" with the native HUD TTF
             * instead of the REPLAY texture, preserving the original look: same
             * top-left box, same on/off blink cadence (g_tick_counter & 0x20, so
             * the glyph is simply present this frame), and the alpha comes from
             * the glyph coverage just like the texture's. Falls back to the
             * texture quad when the TTF isn't loaded or the knob is off. */
            int drawn_r = 0;
            if (hud_replay_r_ttf_on() && td5_hudfont_ready()) {
                /* Same 60x60 box the REPLAY quad occupies (see td5_hud_init_layout:
                 * replay_x = sx*16 + vp_l, replay_y = sy*16 + vp_t, size sx*60 x
                 * sy*60). Centre an "R" cap ~44px (in the 60px cell) inside it. */
                float rbx = sx * 16.0f + vl->vp_int_left;
                float rby = sy * 16.0f + vl->vp_int_top;
                float rcx = rbx + sx * 30.0f;
                float rcy = rby + sy * 30.0f;
                float cap = sy * 44.0f;

                td5_glyph g;
                td5_hudfont_get('R', cap, &g);
                td5_font_flush_uploads();
                td5_hudfont_get('R', cap, &g);
                if (g.valid && g.w > 0.0f) {
                    td5_vui_quad(rcx - g.w * 0.5f, rcy - g.h * 0.5f, g.w, g.h,
                                 0xFFFFFFFFu, g.page, g.u0, g.v0, g.u1, g.v1);
                }
                drawn_r = 1;   /* TTF active: don't also draw the texture */
            }
            if (!drawn_r) {
                hud_submit_quad(view_base + 0x7EC);
            }
        }

        /* --- Indicator digit (countdown/finish) --- */
        /* [2026-06-08] Clamp to a renderable single-digit cell. The NUMBERS atlas
         * is a 5x2 grid (cells 0-9); an indicator >9 (e.g. a spectator pane that
         * briefly carried a last-place car's race_position+2 during the fly-in)
         * would index row>=2, outside the glyph region, drawing a "blue square".
         * Suppress those instead of sampling garbage (mirrors the existing
         * countdown-timer indicator>=4 suppression in UpdateRaceCameraTransitionTimer). */
        /* [#11 COUNTDOWN ON EVERY VIEW 2026-06-16] Prefer the shared countdown timer
         * as the digit source while the race-start countdown is running, so EVERY
         * pane shows the same 3/2/1 even when the camera fly-in has clobbered this
         * pane's s_indicator_state[v] with a race_position+2 value (>=10 for the
         * last-place car -> previously blank, e.g. "AI Viewport Player 9"). Outside
         * the countdown (timer == 0) the per-view indicator array still drives the
         * finish-position digit. See hud_countdown_allviews_on(). The level math is
         * the same as tick_race_countdown(): level = timer/0x2800, digit = level+1
         * for level<=2 (i.e. 3/2/1), else 0/hidden. */
        int indicator_digit = s_indicator_state[v];
        if (hud_countdown_allviews_on() && g_cameraTransitionActive > 0) {
            int cd_level = g_cameraTransitionActive / 0x2800;
            indicator_digit = (cd_level <= 2) ? (cd_level + 1) : 0;
        }
#ifndef TD5RE_RELEASE
        /* [FREE CAMERA 2026-08-04] Hide the 3/2/1 start countdown digit while
         * flying the free-roam camera — the sim is frozen, so the digit would
         * just sit on screen cluttering the inspection view. */
        if (td5_camera_freecam_active()) indicator_digit = 0;
#endif
        if (indicator_digit >= 1 && indicator_digit <= 9 && s_numbers_atlas) {
            int digit_val = indicator_digit;

            /* [user 2026-06-13: race countdown numbers too small] The digit is
             * blown up COUNTDOWN_DIGIT_SCALE× and centred on the view. */
            const float COUNTDOWN_DIGIT_SCALE = 2.2f;

            /* (2) [2026-06-14] Route the 3/2/1 countdown digit through the native
             * HUD TTF (same face as the other vector race text) instead of the
             * NUMBERS bitmap atlas. Falls back to the bitmap cell when the TTF
             * isn't loaded or the knob is off. Cap height matches the bitmap
             * cell's 24px glyph at the same scale, so the size is unchanged. */
            int drawn_ttf = 0;
            if (hud_countdown_ttf_on()) {
                float cap = sy * 24.0f * COUNTDOWN_DIGIT_SCALE;
                drawn_ttf = hud_draw_centered_ttf_char((char)('0' + digit_val),
                                                       vl->center_x, vl->center_y,
                                                       cap, 0xFFFFFFFFu);
            }
            if (!drawn_ttf) {
                int col = digit_val % 5;
                int row = digit_val / 5;
                float u0 = (float)(col * 16 + s_numbers_atlas->atlas_x) + 0.5f;
                float v0 = (float)(row * 24 + s_numbers_atlas->atlas_y) + 0.5f;
                float dw = sx * 16.0f * COUNTDOWN_DIGIT_SCALE;
                float dh = sy * 24.0f * COUNTDOWN_DIGIT_SCALE;
                TD5_SpriteQuad indicator_quad;
                float ind_x = vl->center_x - dw * 0.5f;
                float ind_y = vl->center_y - dh * 0.5f;
                hud_build_quad(
                    &indicator_quad,
                    0, s_numbers_atlas->texture_page,
                    ind_x, ind_y,
                    ind_x + dw, ind_y + dh,
                    u0, v0, u0 + 15.0f, v0 + 23.0f,
                    0xFFFFFFFF, HUD_DEPTH
                );
                hud_submit_quad(&indicator_quad);
            }
        }

        /* Finishing-position digit — drawn HERE inside the per-view loop (same
         * render context as the speedo/indicator, which land correctly).
         * [MP per-viewport finish 2026-06-13] Shown on ANY view whose player has
         * crossed the line — so each split-screen player gets their own
         * end-of-race indicator the instant they finish, while the others keep
         * racing. Falls back to the global victory position for view 0 during
         * the full race-end fade. */
        {
            int vplace = td5_game_slot_finish_place(g_actor_slot_map[v]);
            if (vplace <= 0 && v == 0 && g_td5.race_end_fade_state > 0) {
                vplace = td5_game_get_victory_position();
            }
            if (vplace > 0) td5_hud_draw_finish_position(vplace);
        }

        s_cur_view++;
    }

    /* Past the per-view loop: FPS/debug text uses absolute screen coords, so
     * stop re-anchoring queued text to a pane corner (glyph size still scales
     * via the screen-level factor). [HUD high-DPI 2026-06-14] */
    s_hud_text_anchor_to_view = 0;

    /* --- Minimap (per-view) [PORT: N-way + circuit enhancement] ---
     * Drawn inside each pane via the per-view minimap layout. For a single view
     * this is identical to the legacy full-screen minimap.
     * Faithful: P2P only (g_track_type_mode == 0). Port enhancement: also draw
     * on circuit tracks when [Game] CircuitMinimap is on (default) — the
     * renderer re-checks the knob and picks the circuit ring-walk path.
     * [REBASE MERGE: master's circuit-minimap knob + branch's per-view loop.] */
    if (g_track_type_mode == 0 || g_td5.ini.circuit_minimap) {
        for (int v = 0; v < s_view_count; v++) {
            /* [GEO FREE ROAM F5-A] roam keeps the span-reading U-turn flag off but still wants its minimap */
            if (!(*s_hud_flags[v] & TD5_HUD_UTURN_WARNING) && !(td5_roam_active() && v == 0)) continue;
            hud_set_minimap_for_view(v);
            td5_hud_render_minimap(g_actor_slot_map[v]);
        }
    }

    /* [#11] Fill empty split-screen grid cells (no player) with a track MAP or a
     * STANDINGS list. Runs after the per-view minimap loop and sets its own
     * per-cell clip rect; the full-screen restore below resets it. */
    hud_draw_empty_cells();

    /* Restore full-screen viewport and projection center.
     * Passing half-dims restores the projection origin to screen center, matching
     * RunRaceFrame's per-frame SetProjectionCenterOffset(gViewportCenterX, Y). */
    td5_render_set_clip_rect(0.0f, (float)g_render_width, 0.0f, (float)g_render_height);
    td5_render_set_projection_center(g_render_width_f * 0.5f, g_render_height_f * 0.5f);

    /* FPS/MS counter, top-LEFT — stacked directly BELOW the per-viewport race
     * POSITION label and ABOVE the debug overlay. [user request 2026-06-05]
     * Moved back from the S12 top-RIGHT anchor: the user wants it grouped in the
     * top-left corner under the race position. Left-aligned at x=8 so it lines up
     * with both the POSITION label (drawn at vp_int_left+8, top row y=8) and the
     * debug overlay column (x=8). The position label is one ~16px font-0 line at
     * y=8 (spans ~8..24), and the debug overlay starts at y=52, so y=24 sits one
     * line below position with a clear gap above debug. Drawn here (after the
     * full-screen viewport is restored) so the coords are render-target px.
     * In split-screen this sits below the TOP-LEFT pane's position label.
     * [S01 2026-06-04] gated by the Display-options Show FPS toggle. peak = worst
     * frame time over the last ~250ms. Both values refresh at 4 Hz (every 250ms);
     * values from td5_game_update_fps_overlay(). */
    if (g_td5.ini.show_fps) {
        char fps_buf[48];
        snprintf(fps_buf, sizeof(fps_buf), "FPS %.0f  %dMS",
                 (double)g_td5_display_fps, g_td5_peak_frame_ms);
        int fps_x = 8;
        int fps_y = 24;   /* below POSITION (y=8, ~16px tall), above debug (y=52) */
        { static int s_fps_logged = 0;   /* one-shot */
          if (!s_fps_logged) {
              s_fps_logged = 1;
              TD5_LOG_I(LOG_TAG, "race FPS overlay top-left: x=%d y=%d", fps_x, fps_y);
          } }
        td5_hud_queue_text(0, fps_x, fps_y, 0, "%s", fps_buf);
    }

#ifndef TD5RE_RELEASE
    /* [PICK] Free-cam geometry picker label (no-op unless the free camera is
     * flying). Queued into the same text batch flushed just below. */
    td5_pick_hud_draw();
#endif

    /* Flush queued text glyphs */
    td5_hud_flush_text();

    /* Debug overlay (gated by td5re.ini DebugOverlay setting) — FPS now lives in
     * the always-on counter above, so this block only carries POS/YAW/etc. */
    if (g_td5.ini.debug_overlay) {
        int dbg_slot = g_actor_slot_map[0];
        uint8_t *dbg_a = (uint8_t *)actor_ptr(dbg_slot);
        int dbg_y = 52;
        const int dbg_dy = 14;

        /* World position (24.8 fixed-point -> float) */
        int32_t wx = TD5_ACTOR_AT(dbg_a)->world_pos.x;
        int32_t wy = TD5_ACTOR_AT(dbg_a)->world_pos.y;
        int32_t wz = TD5_ACTOR_AT(dbg_a)->world_pos.z;
        td5_hud_queue_text(0, 8, dbg_y, 0, "POS: %.1f %.1f %.1f",
                           (float)wx / 256.0f, (float)wy / 256.0f, (float)wz / 256.0f);
        dbg_y += dbg_dy;

        /* Euler angles: yaw(heading), pitch, roll — 20-bit accum, display as degrees */
        int32_t yaw_acc   = TD5_ACTOR_AT(dbg_a)->euler_accum.yaw;
        int32_t pitch_acc = TD5_ACTOR_AT(dbg_a)->euler_accum.pitch;
        int32_t roll_acc  = TD5_ACTOR_AT(dbg_a)->euler_accum.roll;
        float yaw_deg   = (float)((yaw_acc >> 8) & 0xFFF) * (360.0f / 4096.0f);
        float pitch_deg = (float)((pitch_acc >> 8) & 0xFFF) * (360.0f / 4096.0f);
        float roll_deg  = (float)((roll_acc >> 8) & 0xFFF) * (360.0f / 4096.0f);
        td5_hud_queue_text(0, 8, dbg_y, 0, "YAW: %.1f  PITCH: %.1f  ROLL: %.1f",
                           yaw_deg, pitch_deg, roll_deg);
        dbg_y += dbg_dy;

        /* [WHEELGAP DIAG 2026-05-27] Per-wheel RENDERED world-Y minus GROUND
         * contact-Y, in world units (÷256). Wheels render rigidly at
         * render_pos + body_matrix*wheel_display_angles[w] (td5_render.c ~5054),
         * so gap = render_wheel_y - ground_y; positive => that wheel floats
         * above the road. Pins which wheels lift on slopes per orientation. */
        {
            float wpy = (float)(TD5_ACTOR_AT(dbg_a)->world_pos.y) / 256.0f;
            /* body->world Y = ROW 1 of rotation matrix: m[3],m[4],m[5]
             * (+0x12C/+0x130/+0x134). Matches the actual wheel render
             * (mat3x4 out[1]) and orig 0x0042E2E0. Was reading COL 1
             * (m[1],m[4],m[7]) → transposed, wrong gaps. [FIX 2026-05-27 PM-7] */
            float m3 = *(float *)(dbg_a + 0x12C);
            float m4 = *(float *)(dbg_a + 0x130);
            float m5 = *(float *)(dbg_a + 0x134);
            int gap[4];
            for (int w = 0; w < 4; w++) {
                int16_t wx = TD5_ACTOR_AT(dbg_a)->wheel_display_angles[w][0];
                int16_t wy = TD5_ACTOR_AT(dbg_a)->wheel_display_angles[w][1];
                int16_t wz = TD5_ACTOR_AT(dbg_a)->wheel_display_angles[w][2];
                float rot_y    = m3*(float)wx + m4*(float)wy + m5*(float)wz;
                float render_y = wpy + rot_y;
                float ground_y = (float)(*(int32_t *)(dbg_a + 0xF0 + w*12 + 4)) / 256.0f;
                gap[w] = (int)(render_y - ground_y);
            }
            td5_hud_queue_text(0, 8, dbg_y, 0,
                "WHEELGAP: FL=%d FR=%d RL=%d RR=%d",
                gap[0], gap[1], gap[2], gap[3]);
            dbg_y += dbg_dy;
        }

        /* Speed: longitudinal + lateral (body-frame, 8.8 fp) */
        int32_t long_spd = TD5_ACTOR_AT(dbg_a)->longitudinal_speed;
        int32_t lat_spd  = TD5_ACTOR_AT(dbg_a)->lateral_speed;
        td5_hud_queue_text(0, 8, dbg_y, 0, "SPD: fwd=%d  lat=%d",
                           long_spd >> 8, lat_spd >> 8);
        dbg_y += dbg_dy;

        /* Engine RPM + gear */
        int32_t rpm = TD5_ACTOR_AT(dbg_a)->engine_speed_accum;
        uint8_t gear = TD5_ACTOR_AT(dbg_a)->current_gear;
        td5_hud_queue_text(0, 8, dbg_y, 0, "RPM: %d  GEAR: %d", rpm, (int)gear);
        dbg_y += dbg_dy;

        /* Steering command + brake flag + handbrake flag */
        int32_t steer = TD5_ACTOR_AT(dbg_a)->steering_command;
        uint8_t brake = TD5_ACTOR_AT(dbg_a)->brake_flag;
        uint8_t hbrake = TD5_ACTOR_AT(dbg_a)->handbrake_flag;
        td5_hud_queue_text(0, 8, dbg_y, 0, "STEER: %d  BRAKE: %s  HBRAKE: %s",
                           steer, brake ? "ON" : "OFF", hbrake ? "ON" : "OFF");
        dbg_y += dbg_dy;

        /* Suspension: roll (center) and pitch (wheel[0]) positions */
        int32_t susp_roll  = TD5_ACTOR_AT(dbg_a)->center_suspension_pos;
        int32_t susp_pitch = TD5_ACTOR_AT(dbg_a)->wheel_suspension_pos[0];
        td5_hud_queue_text(0, 8, dbg_y, 0, "SUSP: roll=%d  pitch=%d",
                           susp_roll, susp_pitch);
        dbg_y += dbg_dy;

        /* Collision / contact state */
        uint8_t wall_flag    = TD5_ACTOR_AT(dbg_a)->track_contact_flag;  /* track_contact_flag: 0=none, 1=wall, 2=edge */
        uint8_t veh_mode     = TD5_ACTOR_AT(dbg_a)->vehicle_mode;  /* vehicle_mode: 0=normal, 1=recovery */
        uint8_t wheel_contact = TD5_ACTOR_AT(dbg_a)->wheel_contact_bitmask; /* wheel airborne mask THIS tick (NEW) */
        uint8_t dmg_lockout   = TD5_ACTOR_AT(dbg_a)->damage_lockout; /* wheel airborne mask PREV tick (OLD snapshot) */

        const char *wall_str = "NONE";
        if (wall_flag == 1) wall_str = "WALL";
        else if (wall_flag == 2) wall_str = "EDGE";

        td5_hud_queue_text(0, 8, dbg_y, 0, "COL: %s  MODE: %s  DMG: %d",
                           wall_str,
                           veh_mode ? "RECOVERY" : "NORMAL",
                           (int)dmg_lockout);
        dbg_y += dbg_dy;

        td5_hud_queue_text(0, 8, dbg_y, 0, "WHEELS: %c%c%c%c",
                           (wheel_contact & 1) ? 'L' : '-',
                           (wheel_contact & 2) ? 'R' : '-',
                           (wheel_contact & 4) ? 'l' : '-',
                           (wheel_contact & 8) ? 'r' : '-');
        dbg_y += dbg_dy;

        /* Track span index + current sub-lane / lane count.
         * sub_lane = actor+0x8C (ACTOR_SUB_LANE_INDEX, signed); lane count is the
         * current span's geometry nibble via td5_track_get_span_lane_count. */
        int16_t span = *(int16_t *)(dbg_a + 0x82);
        int16_t span_raw = *(int16_t *)(dbg_a + 0x80);
        /* [FORK KINDS 2026-09-06] On a branch corridor the raw span (>= ring)
         * is the one the car is physically on; the normalized span names the
         * main road beside it. Show both, and take the lane count from the
         * physical span so the line matches the road under the car. */
        int phys = ((int)span_raw >= 0 && (int)span_raw < td5_track_get_span_count())
                 ? (int)span_raw : (int)span;
        if (phys != (int)span)
            td5_hud_queue_text(0, 8, dbg_y, 0, "SPAN: %d (corridor %d)", (int)span, phys);
        else
            td5_hud_queue_text(0, 8, dbg_y, 0, "SPAN: %d", (int)span);
        dbg_y += dbg_dy;

        int cur_sub_lane  = (int)*(int8_t *)(dbg_a + 0x8C);
        int cur_lane_cnt  = td5_track_get_span_lane_count(phys);
        td5_hud_queue_text(0, 8, dbg_y, 0, "LANE: sub=%d  lanes=%d", cur_sub_lane, cur_lane_cnt);

        td5_hud_flush_text();
    }

    /* [PENDING TO TEST 2026-06-25] Right-justified "still to test" overlay, in the
     * same font/size as the debug stats above. anchor==0 + full-screen viewport are
     * already in effect here; the call self-skips unless the overlay is toggled on. */
    td5_hud_draw_pending_overlay();

    /* Radial pulse effect — only active in single-player free race.
     * Original RunRaceFrame @ 0x42B67F gates on:
     *   g_humanPlayerCount==1 && !dead && !network && selectedGameType==0
     *   && !g_dragRaceModeEnabled
     * [RE basis: research agent deep pass]
     * [DRAG STAR DRAW 2026-09-28] SP drag is armed by the finish path
     * (td5_game.c, [DRAG STAR 2026-09-12]) but this draw gate still excluded
     * drag, so the star never showed and the frozen fade left the player
     * watching the car roll on. Mirror the arming condition here. Safe:
     * td5_render_radial_pulse returns early until the finish arms it. */
    if (!g_split_screen_mode &&
        !g_td5.network_active &&
        ((g_td5.game_type == TD5_GAMETYPE_SINGLE_RACE && !g_td5.drag_race_enabled) ||
         (g_td5.drag_race_enabled && !td5_game_drag_mp_active()))) {
        td5_render_radial_pulse(dt);
    }

    /* [CHAOS CO-OP 2026-09-29] Per-pane role strip + swap countdown / flash.
     * Drawn here, at the tail of the full-screen overlay pass, because the mode
     * has no call site of its own in td5_game.c's overlay list; the projection
     * and clip rect are already back to full-screen (restored above), which is
     * what the strip's absolute pane coordinates need. Self-gated: no draw calls
     * at all unless CHAOS CO-OP is running (or the dev preview knob is set). */
    hud_draw_chaos_role_strips();

    /* Split-screen divider bars [PORT: N-way grid] */
    hud_draw_split_dividers();
}

/* ========================================================================
 * RenderTrackMinimapOverlay (0x43A220)
 *
 * Renders the minimap for point-to-point tracks. Draws the track
 * segments, checkpoint markers, and racer dots relative to the player's
 * heading.
 * ======================================================================== */


/* ===== SECTION: vector minimap (span quads, connectors, checkpoints) ===== */

/* Branch-collapse a raw strip-span index into the main-road linear range,
 * replicating the value the original stores at actor+0x82
 * (track_span_normalized) via ResolveActorSegmentBoundary @ 0x00443FF0
 * (store @ 0x0044400d). Main-road spans (raw < ring_length) pass through
 * unchanged; branch spans (raw >= ring_length) map back using the appended
 * branch-mirror rows of the minimap segment table — the same collapse the
 * player's remapped_span uses for centering. Used by the actor/traffic dot
 * filters so vehicles on a DIFFERENT branch than the player aren't culled by
 * the +/-144 span gate (the port can't read +0x82 directly: it isn't kept
 * current per-frame for racers, only on traffic recycle). */
/* Branch span -> main span through the appended mirror rows. The faithful rule
 * takes the first row whose END is past the span, which assumes the rows are
 * sorted by start; [ROUND 1030 C] on a re-measured generated track the rows are
 * not (La Plata's span 953 fork owns corridor 2798..2903, listed before the
 * 2507.. and 2678.. corridors), so a row must CONTAIN the span, and the span maps
 * proportionally onto the main stretch the corridor bypasses. */
static int minimap_branch_remap(int span)
{
    for (int si = s_minimap_seg_branch_start; si < s_minimap_seg_primary_end; si++) {
        if (s_minimap_varlen) {
            const int bs = s_minimap_seg_start[si], be = s_minimap_seg_end[si];
            const int fm = s_minimap_seg_branch[si], mm = s_minimap_seg_merge[si];
            if (span < bs || span > be || fm < 0) continue;
            if (mm > fm && be > bs)
                return fm + (int)((int64_t)(span - bs) * (mm - fm) / (be - bs));
            return span + fm - bs;
        }
        if (span <= (int)s_minimap_seg_end[si])
            return span + (int)s_minimap_seg_branch[si] - (int)s_minimap_seg_start[si];
    }
    return span;
}

static int minimap_normalize_span(int raw_span)
{
    int ring_length = g_td5.track_span_ring_length;
    if (ring_length <= 0) ring_length = g_strip_span_count;
    int norm = raw_span;
    if (norm >= ring_length) {
        /* [task#20 2026-06-13] TD6: collapse a branch span to its parallel MAIN
         * span via the authoritative strip segment-remap table (the minimap's own
         * seg-table stores TD6 corridor rows with branch=-1 and can't supply the
         * parent). Keeps cross-branch racer/traffic dots on the right main span. */
        if (g_active_td6_level > 0) {
            norm = td5_track_branch_to_main_span(raw_span);
        } else if (s_minimap_seg_branch_start < s_minimap_seg_primary_end) {
            norm = minimap_branch_remap(norm);
        }
    }
    return norm;
}

/* [FIX 2026-06-05 Rome end-of-race stray minimap line — source-port HUD, no
 * original equivalent] True when a built minimap road quad's on-screen extent
 * dwarfs the whole minimap (here: > 2.5x its width/height). A legitimate per-span
 * road quad spans only a few px at minimap scale; a quad this large means its
 * NEAR and FAR spans are geometrically DISCONTINUOUS in world space. That happens
 * on the TD6 P2P tracks (e.g. Rome) whose strip continues PAST the finish line
 * into a disconnected out-of-bounds tail: a quad bridging the last on-route span
 * and the first tail span stretches a long stray line clear across the minimap
 * right when the player reaches the finish ("at the end of the race"). The quad's
 * AABB still overlaps the minimap rect (one corner is on-route), so the existing
 * fully-offscreen cull does NOT drop it — this extent test does. Rejecting these
 * is purely additive to the faithful path: real road quads never approach this
 * size, so faithful TD5 minimaps are unchanged. */
static int minimap_quad_is_stray(float min_x, float max_x, float min_y, float max_y)
{
    return (max_x - min_x) > 2.5f * s_minimap_width ||
           (max_y - min_y) > 2.5f * s_minimap_height;
}

/* Emit one minimap "checkpoint-connector" road quad spanning [span_a .. span_a+2].
 * BOTH edges use the span record's +0x06 back-vertex (orig Quad3 @ 0x43a9b1/0x43aa45,
 * Quad4 @ 0x43ac51/0x43ad40 — unlike the primary quad which uses +0x04 for the near
 * edge). The right-edge col1 delta is indexed by span_a's type byte for BOTH edges
 * (the orig carries cp's type in EDI across both right-edge computations). Shading
 * matches the port's primary road quad (HUD_WHITE_TEX_PAGE, 0xFF9A9A9A). Returns 1
 * if a quad was submitted, 0 if skipped (bad index / fully offscreen).
 * [CONFIRMED @ 0x43a9a9-0x43aeb4]. */
static int minimap_emit_connector(uint8_t *span_base, uint8_t *vert_base, int span_a,
                                  float offset_x, float offset_z,
                                  float cos_h, float sin_h,
                                  float mm_cx, float mm_cy)
{
    int span_b = span_a + 2;
    if (!span_base || !vert_base) return 0;
    if (span_a < 0 || span_b < 0 ||
        span_a >= g_strip_span_count || span_b >= g_strip_span_count) return 0;

    uint8_t *sa = span_base + span_a * 24;
    uint8_t *sb = span_base + span_b * 24;
    int32_t ox_a = *(int32_t *)(sa + 0x0C), oz_a = *(int32_t *)(sa + 0x14);
    int32_t ox_b = *(int32_t *)(sb + 0x0C), oz_b = *(int32_t *)(sb + 0x14);

    int32_t col1 = s_minimap_vtx_delta_col1[span_base[span_a * 24] & 0x07];

    uint16_t vi_a_l = *(uint16_t *)(sa + 0x06);
    int32_t  vi_a_r = (int32_t)vi_a_l + (int32_t)(sa[3] & 0x0F) + col1;
    uint16_t vi_b_l = *(uint16_t *)(sb + 0x06);
    int32_t  vi_b_r = (int32_t)vi_b_l + (int32_t)(sb[3] & 0x0F) + col1;
    if (vi_a_r < 0 || vi_b_r < 0) return 0;

    int16_t *va_l = (int16_t *)(vert_base + (uint32_t)vi_a_l * 6);
    int16_t *va_r = (int16_t *)(vert_base + (uint32_t)vi_a_r * 6);
    int16_t *vb_l = (int16_t *)(vert_base + (uint32_t)vi_b_l * 6);
    int16_t *vb_r = (int16_t *)(vert_base + (uint32_t)vi_b_r * 6);

    /* TL=front-left (span_a left), BL=back-left (span_b left),
     * BR=back-right (span_b right), TR=front-right (span_a right). */
    float wx_tl = (float)((int)va_l[0] + ox_a) + offset_x;
    float wz_tl = (float)((int)va_l[2] + oz_a) + offset_z;
    float wx_tr = (float)((int)va_r[0] + ox_a) + offset_x;
    float wz_tr = (float)((int)va_r[2] + oz_a) + offset_z;
    float wx_bl = (float)((int)vb_l[0] + ox_b) + offset_x;
    float wz_bl = (float)((int)vb_l[2] + oz_b) + offset_z;
    float wx_br = (float)((int)vb_r[0] + ox_b) + offset_x;
    float wz_br = (float)((int)vb_r[2] + oz_b) + offset_z;

    float tl_x = mm_cx + (wx_tl * cos_h + wz_tl * sin_h) * s_minimap_world_scale_x;
    float tl_y = mm_cy + (wz_tl * cos_h - wx_tl * sin_h) * s_minimap_world_scale_y;
    float tr_x = mm_cx + (wx_tr * cos_h + wz_tr * sin_h) * s_minimap_world_scale_x;
    float tr_y = mm_cy + (wz_tr * cos_h - wx_tr * sin_h) * s_minimap_world_scale_y;
    float bl_x = mm_cx + (wx_bl * cos_h + wz_bl * sin_h) * s_minimap_world_scale_x;
    float bl_y = mm_cy + (wz_bl * cos_h - wx_bl * sin_h) * s_minimap_world_scale_y;
    float br_x = mm_cx + (wx_br * cos_h + wz_br * sin_h) * s_minimap_world_scale_x;
    float br_y = mm_cy + (wz_br * cos_h - wx_br * sin_h) * s_minimap_world_scale_y;

    float mm_l = s_minimap_x, mm_t = s_minimap_y;
    float mm_r = s_minimap_x + s_minimap_width, mm_b = s_minimap_y + s_minimap_height;
    float min_x = tl_x, max_x = tl_x, min_y = tl_y, max_y = tl_y;
    if (tr_x < min_x) min_x = tr_x;
    if (tr_x > max_x) max_x = tr_x;
    if (bl_x < min_x) min_x = bl_x;
    if (bl_x > max_x) max_x = bl_x;
    if (br_x < min_x) min_x = br_x;
    if (br_x > max_x) max_x = br_x;
    if (tr_y < min_y) min_y = tr_y;
    if (tr_y > max_y) max_y = tr_y;
    if (bl_y < min_y) min_y = bl_y;
    if (bl_y > max_y) max_y = bl_y;
    if (br_y < min_y) min_y = br_y;
    if (br_y > max_y) max_y = br_y;
    if (max_x < mm_l || min_x > mm_r || max_y < mm_t || min_y > mm_b) return 0;
    if (minimap_quad_is_stray(min_x, max_x, min_y, max_y)) return 0; /* [S25] discontinuous spans */

    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        tl_x, tl_y, bl_x, bl_y, br_x, br_y, tr_x, tr_y,
        0.0f, 0.0f, 0.0f, 0.0f, 0xFF9A9A9A, HUD_DEPTH);
    hud_submit_quad(&q);
    return 1;
}

/* Emit one minimap PRIMARY road quad spanning [near_idx .. far_idx].
 * The near edge uses the span record's +0x04 front-vertex (col0 delta) and the
 * far edge uses +0x06 (col1 delta) — identical geometry to the inline primary
 * quad built in the P2P road-walk loop below. Factored out so the circuit
 * ring-walk can reuse the exact same per-span quad build. Returns 1 if a quad
 * was submitted, 0 if skipped (bad index / degenerate / fully offscreen).
 * [mirrors the inline build @ td5_hud.c P2P loop; orig 0x0043a220 primary quad]. */
static int minimap_emit_road_quad(uint8_t *span_base, uint8_t *vert_base,
                                  int near_idx, int far_idx,
                                  float offset_x, float offset_z,
                                  float cos_h, float sin_h,
                                  float mm_cx, float mm_cy)
{
    if (!span_base || !vert_base) return 0;
    if (near_idx < 0 || far_idx < 0 ||
        near_idx >= g_strip_span_count || far_idx >= g_strip_span_count) return 0;

    uint8_t *sn = span_base + near_idx * 24;
    uint8_t *sf = span_base + far_idx  * 24;

    int32_t ox_n = *(int32_t *)(sn + 0x0C);
    int32_t oz_n = *(int32_t *)(sn + 0x14);
    int32_t ox_f = *(int32_t *)(sf + 0x0C);
    int32_t oz_f = *(int32_t *)(sf + 0x14);

    /* NEAR span: base vertex from +0x04, column-0 delta for the right edge. */
    uint16_t vi_n_l  = *(uint16_t *)(sn + 0x04);
    uint8_t  type_n  = sn[0];
    uint8_t  nib_n   = sn[3] & 0x0F;
    int32_t  col0    = s_minimap_vtx_delta_col0[type_n & 0x07];
    int32_t  vi_n_r  = (int32_t)vi_n_l + (int32_t)nib_n + col0;

    /* FAR span: base vertex from +0x06, column-1 delta for the right edge. */
    uint16_t vi_f_l  = *(uint16_t *)(sf + 0x06);
    uint8_t  type_f  = sf[0];
    uint8_t  nib_f   = sf[3] & 0x0F;
    int32_t  col1    = s_minimap_vtx_delta_col1[type_f & 0x07];
    int32_t  vi_f_r  = (int32_t)vi_f_l + (int32_t)nib_f + col1;

    if (vi_n_r < 0 || vi_f_r < 0) return 0;

    int16_t *vn_l = (int16_t *)(vert_base + (uint32_t)vi_n_l * 6);
    int16_t *vn_r = (int16_t *)(vert_base + (uint32_t)vi_n_r * 6);
    int16_t *vf_l = (int16_t *)(vert_base + (uint32_t)vi_f_l * 6);
    int16_t *vf_r = (int16_t *)(vert_base + (uint32_t)vi_f_r * 6);

    float wx_fl = (float)((int)vn_l[0] + ox_n) + offset_x;
    float wz_fl = (float)((int)vn_l[2] + oz_n) + offset_z;
    float wx_fr = (float)((int)vn_r[0] + ox_n) + offset_x;
    float wz_fr = (float)((int)vn_r[2] + oz_n) + offset_z;
    float wx_bl = (float)((int)vf_l[0] + ox_f) + offset_x;
    float wz_bl = (float)((int)vf_l[2] + oz_f) + offset_z;
    float wx_br = (float)((int)vf_r[0] + ox_f) + offset_x;
    float wz_br = (float)((int)vf_r[2] + oz_f) + offset_z;

    float fl_x = mm_cx + (wx_fl * cos_h + wz_fl * sin_h) * s_minimap_world_scale_x;
    float fl_y = mm_cy + (wz_fl * cos_h - wx_fl * sin_h) * s_minimap_world_scale_y;
    float fr_x = mm_cx + (wx_fr * cos_h + wz_fr * sin_h) * s_minimap_world_scale_x;
    float fr_y = mm_cy + (wz_fr * cos_h - wx_fr * sin_h) * s_minimap_world_scale_y;
    float bl_x = mm_cx + (wx_bl * cos_h + wz_bl * sin_h) * s_minimap_world_scale_x;
    float bl_y = mm_cy + (wz_bl * cos_h - wx_bl * sin_h) * s_minimap_world_scale_y;
    float br_x = mm_cx + (wx_br * cos_h + wz_br * sin_h) * s_minimap_world_scale_x;
    float br_y = mm_cy + (wz_br * cos_h - wx_br * sin_h) * s_minimap_world_scale_y;

    float mm_l = s_minimap_x, mm_t = s_minimap_y;
    float mm_r = s_minimap_x + s_minimap_width, mm_b = s_minimap_y + s_minimap_height;
    float min_x = fl_x, max_x = fl_x, min_y = fl_y, max_y = fl_y;
    if (fr_x < min_x) min_x = fr_x;
    if (fr_x > max_x) max_x = fr_x;
    if (bl_x < min_x) min_x = bl_x;
    if (bl_x > max_x) max_x = bl_x;
    if (br_x < min_x) min_x = br_x;
    if (br_x > max_x) max_x = br_x;
    if (fr_y < min_y) min_y = fr_y;
    if (fr_y > max_y) max_y = fr_y;
    if (bl_y < min_y) min_y = bl_y;
    if (bl_y > max_y) max_y = bl_y;
    if (br_y < min_y) min_y = br_y;
    if (br_y > max_y) max_y = br_y;
    if (max_x < mm_l || min_x > mm_r || max_y < mm_t || min_y > mm_b) return 0;
    if (minimap_quad_is_stray(min_x, max_x, min_y, max_y)) return 0; /* [S25] discontinuous spans */

    /* TL=front-left, BL=back-left, BR=back-right, TR=front-right */
    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        fl_x, fl_y, bl_x, bl_y, br_x, br_y, fr_x, fr_y,
        0.0f, 0.0f, 0.0f, 0.0f, 0xFF9A9A9A, HUD_DEPTH);
    hud_submit_quad(&q);
    return 1;
}

/* [2026-09-12] Read one road cross-section (left + right rail vertices) of span
 * `span`. `use_back` picks the leading (+0x06 / col1) edge, otherwise the near
 * (+0x04 / col0) edge — the same two edges the primary quad uses for its far and
 * near sides. Fills the two rail vertex pointers and the span origin. Returns 0
 * on a bad index / negative right-vertex (same guards as the quad builders). */
static int minimap_span_edge(uint8_t *span_base, uint8_t *vert_base, int span,
                             int use_back, int16_t **out_l, int16_t **out_r,
                             int32_t *out_ox, int32_t *out_oz)
{
    if (!span_base || !vert_base) return 0;
    if (span < 0 || span >= g_strip_span_count) return 0;
    uint8_t *s = span_base + span * 24;
    int      off = use_back ? 0x06 : 0x04;
    uint16_t vi_l = *(uint16_t *)(s + off);
    uint8_t  type = s[0];
    uint8_t  nib  = s[3] & 0x0F;
    int32_t  cold = use_back ? s_minimap_vtx_delta_col1[type & 0x07]
                             : s_minimap_vtx_delta_col0[type & 0x07];
    int32_t  vi_r = (int32_t)vi_l + (int32_t)nib + cold;
    if (vi_r < 0) return 0;
    *out_l  = (int16_t *)(vert_base + (uint32_t)vi_l * 6);
    *out_r  = (int16_t *)(vert_base + (uint32_t)vi_r * 6);
    *out_ox = *(int32_t *)(s + 0x0C);
    *out_oz = *(int32_t *)(s + 0x14);
    return 1;
}

/* [2026-09-12] Project one rail endpoint of `span` to minimap screen space.
 * `use_back` picks the +0x06 (leading) vs +0x04 (near) edge; `want_right` picks
 * the right rail (base + nibble + column-delta) vs the left rail (base vertex).
 * Returns 0 on a bad index / negative right-vertex. */
static int minimap_rail_point(uint8_t *span_base, uint8_t *vert_base, int span,
                              int use_back, int want_right,
                              float offset_x, float offset_z,
                              float cos_h, float sin_h, float mm_cx, float mm_cy,
                              float *out_x, float *out_y)
{
    int16_t *l, *r; int32_t ox, oz;
    if (!minimap_span_edge(span_base, vert_base, span, use_back, &l, &r, &ox, &oz))
        return 0;
    int16_t *v = want_right ? r : l;
    float wx = (float)((int)v[0] + ox) + offset_x;
    float wz = (float)((int)v[2] + oz) + offset_z;
    *out_x = mm_cx + (wx * cos_h + wz * sin_h) * s_minimap_world_scale_x;
    *out_y = mm_cy + (wz * cos_h - wx * sin_h) * s_minimap_world_scale_y;
    return 1;
}

/* [2026-09-12] Fill the sliver between two rails: railA runs along `side_a` of
 * span_a (near, +0x04) .. span_a2 (leading, +0x06); railB along `side_b` of span_b
 * .. span_b2. Used to close the thin grass slit between the parent road's inner
 * rail and the branch's inner rail at a fork (and the symmetric merge), so the
 * fork reads as a solid Y base instead of two nearly-touching strips. Same window
 * + stray culling as the road quads. Returns 1 if a quad was submitted, 0/-1
 * otherwise (culled / bad vertex). */
static int minimap_emit_rail_gap(uint8_t *span_base, uint8_t *vert_base,
                                 int span_a, int span_a2, int side_a_right,
                                 int span_b, int span_b2, int side_b_right,
                                 float offset_x, float offset_z,
                                 float cos_h, float sin_h, float mm_cx, float mm_cy)
{
    float tl_x, tl_y, bl_x, bl_y, br_x, br_y, tr_x, tr_y;
    if (!minimap_rail_point(span_base, vert_base, span_a,  0, side_a_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &tl_x, &tl_y) ||
        !minimap_rail_point(span_base, vert_base, span_a2, 1, side_a_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &bl_x, &bl_y) ||
        !minimap_rail_point(span_base, vert_base, span_b,  0, side_b_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &tr_x, &tr_y) ||
        !minimap_rail_point(span_base, vert_base, span_b2, 1, side_b_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &br_x, &br_y))
        return -1;

    float mm_l = s_minimap_x, mm_t = s_minimap_y;
    float mm_rr = s_minimap_x + s_minimap_width, mm_bb = s_minimap_y + s_minimap_height;
    float min_x = fminf(fminf(tl_x, tr_x), fminf(bl_x, br_x));
    float max_x = fmaxf(fmaxf(tl_x, tr_x), fmaxf(bl_x, br_x));
    float min_y = fminf(fminf(tl_y, tr_y), fminf(bl_y, br_y));
    float max_y = fmaxf(fmaxf(tl_y, tr_y), fmaxf(bl_y, br_y));
    if (max_x < mm_l || min_x > mm_rr || max_y < mm_t || min_y > mm_bb) return 0;
    if (minimap_quad_is_stray(min_x, max_x, min_y, max_y)) return 0;

    TD5_SpriteQuad q;
    hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
        tl_x, tl_y, bl_x, bl_y, br_x, br_y, tr_x, tr_y,
        0.0f, 0.0f, 0.0f, 0.0f, 0xFF9A9A9Au, HUD_DEPTH);
    hud_submit_quad(&q);
    return 1;
}

/* [2026-09-12] Draw the fork + merge connectors for every branch mirror row with
 * a valid back-link (seg_branch != -1 — the parent primary's start span). For a
 * fork whose parent primary is [fork_main .. merge_main] with a parallel branch
 * [br_first .. br_last]:
 *   - fork:  bridge the parent fork span to the branch's first span
 *   - merge: bridge the branch's last span back to the parent merge span
 * Each connector self-culls to the minimap window, so only the fork the player is
 * near actually draws. Shared by the P2P and circuit road walks. Corridor rows
 * (seg_branch == -1, e.g. TD6/trackgen) carry no parent link and are skipped. */
/* Screen distance^2 between two rails at a span (used to pick the INNER rails). */
static float minimap_rail_dist2(uint8_t *span_base, uint8_t *vert_base,
                                int span_a, int a_right, int span_b, int b_right,
                                float offset_x, float offset_z,
                                float cos_h, float sin_h, float mm_cx, float mm_cy)
{
    float ax, ay, bx, by;
    if (!minimap_rail_point(span_base, vert_base, span_a, 0, a_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &ax, &ay) ||
        !minimap_rail_point(span_base, vert_base, span_b, 0, b_right,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &bx, &by))
        return 1e30f;
    float dx = ax - bx, dy = ay - by;
    return dx * dx + dy * dy;
}

/* Fill the notch slit at one junction: `main_span` is the parent trunk span, and
 * the branch's own span there is `br_span`; `dir` = +1 walks forward into the
 * fork, -1 walks backward from the merge. Picks the two INNER rails (nearest at
 * the junction) and fills the sliver between them for a few spans while they stay
 * close (stops once they separate past ~1.5 road-widths — that region is a real
 * grass crotch, not a notch). */
static int minimap_fill_junction_slit(uint8_t *span_base, uint8_t *vert_base,
                                      int main_span, int br_span, int dir,
                                      float offset_x, float offset_z,
                                      float cos_h, float sin_h, float mm_cx, float mm_cy)
{
    /* Choose inner rails = the (main side, branch side) pair closest at the junction. */
    float best = 1e30f; int main_r = 0, br_r = 0;
    for (int mr = 0; mr <= 1; mr++)
        for (int brr = 0; brr <= 1; brr++) {
            float d = minimap_rail_dist2(span_base, vert_base, main_span, mr, br_span, brr,
                                         offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
            if (d < best) { best = d; main_r = mr; br_r = brr; }
        }
    if (best > 1e29f) return 0;

    /* Approx road width in screen px from the parent cross-section at the junction. */
    float pl_x, pl_y, pr_x, pr_y;
    if (!minimap_rail_point(span_base, vert_base, main_span, 0, 0,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &pl_x, &pl_y) ||
        !minimap_rail_point(span_base, vert_base, main_span, 0, 1,
                            offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy, &pr_x, &pr_y))
        return 0;
    float rw = sqrtf((pr_x - pl_x) * (pr_x - pl_x) + (pr_y - pl_y) * (pr_y - pl_y));
    /* [RUN1 2026-09-26] Was 1.5 road-widths: the fill kept going well into the
     * grass crotch between the two diverging roads, so every fork/merge showed
     * a solid TRIANGLE instead of a clean Y. Only close the true slit where the
     * inner rails nearly coincide (TD5RE_MINIMAP_SLIT_PCT % of the road width,
     * default 35). */
    static int s_slit_pct = -1;
    if (s_slit_pct < 0) s_slit_pct = td5_env_int("TD5RE_MINIMAP_SLIT_PCT", 10, 0, 300);   /* RUN2: 35 still left a small triangle */
    float gl = rw * (float)s_slit_pct / 100.0f;
    float gap_lim2 = gl * gl;
    if (gap_lim2 < 4.0f) gap_lim2 = 4.0f;

    int step = 3;
    int max_k = 18;   /* cap the walk length (spans) */
    int drawn = 0;
    for (int k = 0; k < max_k; k += step) {
        int ma = main_span + dir * k,       mb = main_span + dir * (k + step);
        int ba = br_span   + dir * k,       bb = br_span   + dir * (k + step);
        if (ma < 0 || mb < 0 || ba < 0 || bb < 0) break;
        if (ma >= g_strip_span_count || mb >= g_strip_span_count ||
            ba >= g_strip_span_count || bb >= g_strip_span_count) break;
        /* Stop once the inner rails have separated (real crotch beyond here). */
        float d = minimap_rail_dist2(span_base, vert_base, ma, main_r, ba, br_r,
                                     offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        if (d > gap_lim2) break;
        /* dir<0 walks backward, so swap near/far so the quad edges stay ordered. */
        int a0 = (dir > 0) ? ma : mb, a1 = (dir > 0) ? mb : ma;
        int b0 = (dir > 0) ? ba : bb, b1 = (dir > 0) ? bb : ba;
        int r = minimap_emit_rail_gap(span_base, vert_base,
                                      a0, a1, main_r, b0, b1, br_r,
                                      offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        if (r == 1) drawn++;
    }
    return drawn;
}

static void minimap_emit_fork_connectors(uint8_t *span_base, uint8_t *vert_base,
                                         float offset_x, float offset_z,
                                         float cos_h, float sin_h,
                                         float mm_cx, float mm_cy)
{
    if (!span_base || !vert_base) return;
    for (int bi = s_minimap_seg_branch_start; bi < s_minimap_seg_primary_end; bi++) {
        int br_first  = (int)s_minimap_seg_start[bi];
        int br_last   = (int)s_minimap_seg_end[bi];
        int fork_main = (int)s_minimap_seg_branch[bi];   /* parent primary start */
        if (fork_main < 0 || br_last < br_first) continue;
        int merge_main = fork_main + (br_last - br_first);
        /* [ROUND 1030 C] a re-measured corridor rejoins where its own type-10
         * link says, not at fork + its length */
        if (s_minimap_varlen && s_minimap_seg_merge[bi] >= 0)
            merge_main = (int)s_minimap_seg_merge[bi];
        {   /* [RUN2 2026-09-26] one-shot geometry line per branch row */
            static unsigned char s_logged[64];
            int k = bi & 63;
            if (!s_logged[k]) {
                s_logged[k] = 1;
                TD5_LOG_I(LOG_TAG, "minimap fork row %d: fork_main=%d br=[%d..%d] merge_main=%d",
                          bi, fork_main, br_first, br_last, merge_main);
            }
        }
        /* Fork end: walk forward from (fork_main, br_first). Merge end: walk
         * backward from (merge_main, br_last). Each self-culls to the window. */
        /* [RUN2 2026-09-26] Road-width lead-in / lead-out: one quad from the
         * trunk's cross-section at the fork to the branch's first span (and
         * the branch's last span into the trunk at the merge). This closes the
         * start gap with ROAD, not with a crotch fill, so no triangle forms. */
        minimap_emit_road_quad(span_base, vert_base, fork_main, br_first,
                               offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        minimap_emit_road_quad(span_base, vert_base, br_last, merge_main,
                               offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        /* Overlap the trunk across the fork/merge span too: the trunk quads
         * leave a hairline seam exactly there (the thin dark line at the start
         * of the fork). */
        minimap_emit_road_quad(span_base, vert_base, fork_main - 1, fork_main + 1,
                               offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        minimap_emit_road_quad(span_base, vert_base, merge_main - 1, merge_main + 1,
                               offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        minimap_fill_junction_slit(span_base, vert_base, fork_main, br_first, +1,
                                   offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
        minimap_fill_junction_slit(span_base, vert_base, merge_main, br_last, -1,
                                   offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);
    }
}

/* [task#11 2026-06-12] Emit a DASHED perpendicular checkpoint marker across the
 * road at `cp_span`. The original TD6 minimap shows dashed lines at each
 * checkpoint; the port previously only drew the invisible road-fill connector
 * quads there (Quad3/Quad4), so no marker was visible (user: "dashes missing").
 * Draw the left-rail -> right-rail line broken into dashes (every other segment)
 * in bright white. Window-AABB + stray culled like the road quads. Returns 1 if
 * any dash was drawn. */
static int minimap_emit_checkpoint_dash(uint8_t *span_base, uint8_t *vert_base, int cp_span,
                                        float offset_x, float offset_z,
                                        float cos_h, float sin_h,
                                        float mm_cx, float mm_cy)
{
    if (!span_base || !vert_base) return 0;
    if (cp_span < 0 || cp_span >= g_strip_span_count) return 0;

    uint8_t *s = span_base + cp_span * 24;
    int32_t ox = *(int32_t *)(s + 0x0C);
    int32_t oz = *(int32_t *)(s + 0x14);

    uint16_t vi_l  = *(uint16_t *)(s + 0x04);
    uint8_t  type  = s[0];
    uint8_t  nib   = s[3] & 0x0F;
    int32_t  col0  = s_minimap_vtx_delta_col0[type & 0x07];
    int32_t  vi_r  = (int32_t)vi_l + (int32_t)nib + col0;
    if (vi_r < 0) return 0;

    int16_t *vl = (int16_t *)(vert_base + (uint32_t)vi_l * 6);
    int16_t *vr = (int16_t *)(vert_base + (uint32_t)vi_r * 6);

    float wx_l = (float)((int)vl[0] + ox) + offset_x;
    float wz_l = (float)((int)vl[2] + oz) + offset_z;
    float wx_r = (float)((int)vr[0] + ox) + offset_x;
    float wz_r = (float)((int)vr[2] + oz) + offset_z;

    float lx = mm_cx + (wx_l * cos_h + wz_l * sin_h) * s_minimap_world_scale_x;
    float ly = mm_cy + (wz_l * cos_h - wx_l * sin_h) * s_minimap_world_scale_y;
    float rx = mm_cx + (wx_r * cos_h + wz_r * sin_h) * s_minimap_world_scale_x;
    float ry = mm_cy + (wz_r * cos_h - wx_r * sin_h) * s_minimap_world_scale_y;

    float mm_l = s_minimap_x, mm_t = s_minimap_y;
    float mm_rr = s_minimap_x + s_minimap_width, mm_b = s_minimap_y + s_minimap_height;
    float min_x = lx < rx ? lx : rx, max_x = lx < rx ? rx : lx;
    float min_y = ly < ry ? ly : ry, max_y = ly < ry ? ry : ly;
    if (max_x < mm_l || min_x > mm_rr || max_y < mm_t || min_y > mm_b) return 0;
    if (minimap_quad_is_stray(min_x, max_x, min_y, max_y)) return 0;

    float dx = rx - lx, dy = ry - ly;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 2.0f) return 0;
    float px = -dy / len, py = dx / len;     /* unit perpendicular = dash thickness axis */
    /* Thicker + amber so the checkpoint line reads clearly over the grey road on
     * the green minimap (the earlier 1.5px white dashes were ~invisible). Scale
     * thickness a touch with the minimap size so it holds up at any resolution. */
    float half = s_minimap_width * 0.010f;   /* dash half-thickness in px */
    if (half < 2.0f) half = 2.0f;
    const uint32_t DASH_COL = 0xFFFFC828u;   /* amber */
    const int NDASH = 5;                     /* odd -> a dash at both rails */
    int drawn = 0;
    for (int k = 0; k < NDASH; k++) {
        if (k & 1) continue;                 /* gaps on odd segments */
        float t0 = (float)k / (float)NDASH, t1 = (float)(k + 1) / (float)NDASH;
        float ax = lx + dx * t0, ay = ly + dy * t0;
        float bx = lx + dx * t1, by = ly + dy * t1;
        TD5_SpriteQuad q;
        hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
            ax + px * half, ay + py * half,
            bx + px * half, by + py * half,
            bx - px * half, by - py * half,
            ax - px * half, ay - py * half,
            0.0f, 0.0f, 0.0f, 0.0f, DASH_COL, HUD_DEPTH);
        hud_submit_quad(&q);
        drawn++;
    }
    return drawn > 0;
}

/* [round TB item 4] PORT-ONLY. A police car on the race minimap, the free-roam map's mark (td5_roam_route_ui.c
 * draw_cops, [G1a]): a cop in a chase blinks red / blue every 8 sim ticks, any other cop (patrol, roadblock car) is a
 * plain dark blue dot, both on a black rim. Same colours and blink rate as the roam map. An octagon from 4 warped
 * HUD quads (centre + 3 rim points each) on the white page, through the same batch as the racer dots. */
static void hud_minimap_disc(float cx, float cy, float r, uint32_t col)
{
    float px[9], py[9];
    for (int k = 0; k <= 8; k++) {
        const float a = (float)k * 0.78539816f;
        px[k] = cx + cosf(a) * r;
        py[k] = cy + sinf(a) * r;
    }
    for (int i = 0; i < 4; i++) {
        TD5_SpriteQuad q;
        /* slots TL, BL, BR, TR -> tris (TL, TR, BR) + (TL, BR, BL): (c, p0, p1) + (c, p1, p2) */
        hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
            cx, cy, px[2 * i + 2], py[2 * i + 2], px[2 * i + 1], py[2 * i + 1], px[2 * i], py[2 * i],
            0.0f, 0.0f, 0.0f, 0.0f, col, HUD_DEPTH);
        hud_submit_quad(&q);
    }
}

static int s_cop_dot_log;   /* the minimap police-dot log line, one per 300 marks */
static long s_cop_marks[3]; /* marks drawn: pursuing red phase / pursuing blue phase / patrol (td5_hud_police_marks) */

void td5_hud_police_marks(long out[3]) { out[0] = s_cop_marks[0]; out[1] = s_cop_marks[1]; out[2] = s_cop_marks[2]; }
void td5_hud_police_marks_reset(void) { s_cop_marks[0] = s_cop_marks[1] = s_cop_marks[2] = 0; }

static void hud_minimap_police_dot(float cx, float cy, int pursuing)
{
    const float r = s_minimap_dot_size * 0.6f;
    const int blink = (g_td5.simulation_tick_counter / 8) & 1;
    s_cop_marks[pursuing ? (blink ? 0 : 1) : 2]++;
    hud_minimap_disc(cx, cy, r + s_minimap_dot_size * 0.21f, 0xFF0A0A0A);
    hud_minimap_disc(cx, cy, r, pursuing ? (blink ? 0xFFE23B3B : 0xFF2F6BFF) : 0xFF1F3A7A);
}

/* Vectorized minimap "grid" (VectorUI). The original tiles a small rose "+"
 * SCANBACK sprite 4x4; this replaces it with a clean radar-style grid: a darker
 * semi-transparent GREEN background panel + continuous lighter-green grid lines
 * (graph-paper). Solid axis-aligned quads -> crisp + resolution-independent.
 * Screen-space (the grid does not rotate; the route rotates within it). Drawn
 * before the route + dots so they read on top. */
static void hud_vector_minimap_grid(float mm_cx, float mm_cy)
{
    float x0 = s_minimap_x, y0 = s_minimap_y;
    float w  = s_minimap_width, h = s_minimap_height;

    /* darker semi-transparent green background panel */
    td5_vui_quad(x0, y0, w, h, 0x620E2614u, -1, 0.0f, 0.0f, 0.0f, 0.0f);

    /* continuous lighter-green grid lines at the original 4-cell spacing
     * (lines run through the former crosshair positions, edge to edge) */
    uint32_t gcol = 0x7034A052u;                 /* lighter green, semi-transparent */
    float lw = w * 0.012f;  if (lw < 1.0f) lw = 1.0f;   /* ~1px, scales with res */
    const float f[4] = { -0.375f, -0.125f, 0.125f, 0.375f };
    for (int i = 0; i < 4; i++) {
        float vx = mm_cx + f[i] * s_minimap_tile_width;   /* vertical line   */
        td5_vui_quad(vx - lw * 0.5f, y0, lw, h, gcol, -1, 0.0f, 0.0f, 0.0f, 0.0f);
        float hy = mm_cy + f[i] * s_minimap_tile_height;  /* horizontal line */
        td5_vui_quad(x0, hy - lw * 0.5f, w, lw, gcol, -1, 0.0f, 0.0f, 0.0f, 0.0f);
    }
}

/* [MINIMAP STREETS 2026-10-07] Draw the surrounding street network under the
 * race route. Mariano: "in race I should be able to see in the minimap the
 * perpendicular streets that are not part of the race."
 *
 * The segments come from td5_minimap_streets.c already in WORLD units, in the
 * same frame the span records use, so this applies exactly the transform the
 * road quads apply -- translate by the player offset, rotate by the heading,
 * scale. Nothing here is faithful: a shipped track has no street source, the
 * sync() returns 0, and the minimap is byte-for-byte the one the original drew.
 *
 * COST. One pass over a flat array (about 9 400 chords on La Plata) with a
 * four-compare bbox reject against the window the minimap can actually show,
 * so only the ~1% that survive are projected. There is no spatial index on
 * purpose: at this array size a grid would cost more code than the scan.
 *
 * CLIPPING is the GPU scissor td5_hud_render_minimap already set to the
 * minimap rect, so a street that leaves the window is cut at the frame rather
 * than bleeding over the HUD. The screen-AABB reject below is only there to
 * keep offscreen quads out of the submit queue.
 *
 * Returns the number of quads submitted (for the dev log line). */
static int hud_minimap_streets(float offset_x, float offset_z,
                               float cos_h, float sin_h,
                               float mm_cx, float mm_cy)
{
    /* ARGB per TD5_MMS_RANK_*, and the line width in units of the minimap's
     * own UI scale. The route quads are opaque 0xFF9A9A9A and a full road wide
     * (~18 px at 1080p), so every value here is dimmer AND thinner than the
     * route by a wide margin -- that is the whole visual grammar: the route
     * reads as the road you are on, these as the map around it. */
    static const uint32_t k_col[TD5_MMS_RANK_COUNT] = {
        0xA8707070u,   /* MINOR  -- service / back street / country lane */
        0xC4808080u,   /* STREET -- residential, tertiary                */
        0xE0989898u    /* MAJOR  -- secondary and up, avenues            */
    };
    static const float k_wide[TD5_MMS_RANK_COUNT] = { 0.45f, 0.62f, 0.85f };

    const int n = td5_mmstreets_sync();
    const TD5_MMStreetSeg *segs = td5_mmstreets_segs();
    float ui, px, pz, reach, mm_l, mm_t, mm_r, mm_b;
    int i, drawn = 0;

    if (n <= 0 || !segs) return 0;
    if (s_minimap_world_scale_x <= 0.0f || s_minimap_world_scale_y <= 0.0f) return 0;

    /* The player sits at the minimap centre and offset_* is its negation (see
     * the offset_x/offset_z comment in the caller). */
    px = -offset_x;
    pz = -offset_z;

    /* Everything the window can reach, whatever the heading: the half-extents
     * in world units, combined as a diagonal because the map rotates. */
    {
        const float hx = (s_minimap_width  * 0.5f) / s_minimap_world_scale_x;
        const float hy = (s_minimap_height * 0.5f) / s_minimap_world_scale_y;
        reach = sqrtf(hx * hx + hy * hy);
    }

    ui = s_minimap_width * (1.0f / 115.0f);   /* 1.0 at the 640x480 reference */
    mm_l = s_minimap_x;
    mm_t = s_minimap_y;
    mm_r = s_minimap_x + s_minimap_width;
    mm_b = s_minimap_y + s_minimap_height;

    for (i = 0; i < n; i++) {
        const TD5_MMStreetSeg *s = &segs[i];
        float wx0, wz0, wx1, wz1, ax, ay, bx, by, dx, dy, len, nx, ny, hw;
        TD5_SpriteQuad q;

        if (s->maxx < px - reach || s->minx > px + reach ||
            s->maxz < pz - reach || s->minz > pz + reach) continue;

        wx0 = s->x0 + offset_x; wz0 = s->z0 + offset_z;
        wx1 = s->x1 + offset_x; wz1 = s->z1 + offset_z;

        ax = mm_cx + (wx0 * cos_h + wz0 * sin_h) * s_minimap_world_scale_x;
        ay = mm_cy + (wz0 * cos_h - wx0 * sin_h) * s_minimap_world_scale_y;
        bx = mm_cx + (wx1 * cos_h + wz1 * sin_h) * s_minimap_world_scale_x;
        by = mm_cy + (wz1 * cos_h - wx1 * sin_h) * s_minimap_world_scale_y;

        hw = k_wide[s->rank] * ui;
        if (hw < 0.5f) hw = 0.5f;

        if ((ax < mm_l - hw && bx < mm_l - hw) || (ax > mm_r + hw && bx > mm_r + hw) ||
            (ay < mm_t - hw && by < mm_t - hw) || (ay > mm_b + hw && by > mm_b + hw))
            continue;

        dx = bx - ax; dy = by - ay;
        len = sqrtf(dx * dx + dy * dy);
        if (len < 0.35f) continue;            /* sub-pixel: nothing to see */
        nx = (-dy / len) * hw;                /* half-width normal, screen px */
        ny = ( dx / len) * hw;

        hud_build_quad_warped(&q, HUD_WHITE_TEX_PAGE,
            ax + nx, ay + ny, bx + nx, by + ny,
            bx - nx, by - ny, ax - nx, ay - ny,
            0.0f, 0.0f, 0.0f, 0.0f, k_col[s->rank], HUD_DEPTH);
        hud_submit_quad(&q);
        drawn++;
    }
    return drawn;
}

/* [ROUND 1022 S] Street-NAME labels on the minimap (plan: GEO_MASTARM_PLATES.md,
 * "Minimap street labels"). Race-time text, not a page emitter: the names are
 * UTF-8 OSM strings drawn with the HUD face through hud_draw_utf8_line, so an
 * accent stays an accent.
 *
 * WHAT GETS A LABEL. The minimap window is ~275 m across, so a 20-letter name
 * is about the length of a block and only a handful of streets are in view at
 * once. The rule is therefore: named streets of rank STREET or MAJOR (service
 * roads and lanes stay silent), ONE label per name however many ways carry it,
 * placed on the chord of that street nearest the player (outside a keep-clear
 * box around the player dot; the street the player is driving on is not
 * excluded since round SA removed the source that named it), nearest streets
 * first, at most MM_LABELS_MAX, and a label that would overlap
 * an accepted one or the player box is dropped. Labels are horizontal -- the
 * map rotates with the heading, and text rotated through every angle shimmers
 * and blurs at 7-10 px -- and are shifted along x to stay inside the window.
 *
 * Draw order matters: td5_vui_quad is immediate, so this runs AFTER the street
 * and route quads (which are queued by hud_submit_quad as they are built and
 * flushed in order) and BEFORE the dots, putting the text on top of the map and
 * under the racers. Knob: TD5RE_MINIMAP_LABELS=0 turns it off. */
typedef struct { int id; float d2, mx, my; int banned; } MmLabelCand;

static int hud_minimap_street_labels(float offset_x, float offset_z,
                                     float cos_h, float sin_h, float mm_cx, float mm_cy)
{
    enum { CAND_MAX = 96, LABELS_MAX = 5 };
    static MmLabelCand cand[CAND_MAX];
    float rects[LABELS_MAX][4];
    const int n = td5_mmstreets_count();
    const TD5_MMStreetSeg *segs = td5_mmstreets_segs();
    float ui, cap, px, pz, reach, mm_l, mm_t, mm_r, mm_b, keep;
    int nc = 0, placed = 0, i, j;

    if (n <= 0 || !segs) return 0;     /* shipped tracks stop here, before any getenv */
    if (!hud_knob_on("TD5RE_MINIMAP_LABELS")) return 0;
    if (s_minimap_world_scale_x <= 0.0f || s_minimap_world_scale_y <= 0.0f) return 0;
    if (!td5_hudfont_ready()) return 0;

    ui  = s_minimap_width * (1.0f / 115.0f);
    cap = 4.0f * ui;
    if (cap < 6.0f) cap = 6.0f;
    keep = 9.0f * ui;
    mm_l = s_minimap_x;                      mm_t = s_minimap_y;
    mm_r = s_minimap_x + s_minimap_width;    mm_b = s_minimap_y + s_minimap_height;
    px = -offset_x;
    pz = -offset_z;
    {
        const float hx = (s_minimap_width  * 0.5f) / s_minimap_world_scale_x;
        const float hy = (s_minimap_height * 0.5f) / s_minimap_world_scale_y;
        reach = sqrtf(hx * hx + hy * hy);
    }

    for (i = 0; i < n; i++) {
        const TD5_MMStreetSeg *s = &segs[i];
        float wx0, wz0, wx1, wz1, ax, ay, bx, by, mx, my, dx, dy, d2;
        MmLabelCand *c = NULL;

        if (s->name_id < 0 || s->rank < TD5_MMS_RANK_STREET) continue;
        if (s->maxx < px - reach || s->minx > px + reach ||
            s->maxz < pz - reach || s->minz > pz + reach) continue;

        wx0 = s->x0 + offset_x; wz0 = s->z0 + offset_z;
        wx1 = s->x1 + offset_x; wz1 = s->z1 + offset_z;
        ax = mm_cx + (wx0 * cos_h + wz0 * sin_h) * s_minimap_world_scale_x;
        ay = mm_cy + (wz0 * cos_h - wx0 * sin_h) * s_minimap_world_scale_y;
        bx = mm_cx + (wx1 * cos_h + wz1 * sin_h) * s_minimap_world_scale_x;
        by = mm_cy + (wz1 * cos_h - wx1 * sin_h) * s_minimap_world_scale_y;
        mx = (ax + bx) * 0.5f;
        my = (ay + by) * 0.5f;
        /* the midpoint must be well inside the window: a label is centred on it */
        if (mx < mm_l + 6.0f * ui || mx > mm_r - 6.0f * ui ||
            my < mm_t + cap     || my > mm_b - cap) continue;
        dx = mx - mm_cx; dy = my - mm_cy;
        d2 = dx * dx + dy * dy;
        if (d2 < keep * keep) continue;

        for (j = 0; j < nc; j++) if (cand[j].id == s->name_id) { c = &cand[j]; break; }
        if (!c) {
            if (nc >= CAND_MAX) continue;
            c = &cand[nc++];
            c->id = s->name_id;
            c->d2 = d2; c->mx = mx; c->my = my;
            c->banned = 0;   /* [roam SA] the street the player is ON came from the strip's OSM attributes (deleted) */
        } else if (d2 < c->d2) {
            c->d2 = d2; c->mx = mx; c->my = my;
        }
    }
    if (nc == 0) return 0;

    /* nearest first (insertion sort: nc is tiny) */
    for (i = 1; i < nc; i++) {
        MmLabelCand t = cand[i];
        for (j = i - 1; j >= 0 && cand[j].d2 > t.d2; j--) cand[j + 1] = cand[j];
        cand[j + 1] = t;
    }

    for (i = 0; i < nc && placed < LABELS_MAX; i++) {
        const char *name;
        float w, x0, base, r[4];
        int clash = 0;
        if (cand[i].banned) continue;
        name = td5_mmstreets_name(cand[i].id);
        if (!name[0]) continue;
        w = hud_draw_utf8_line(0.0f, 0.0f, cap, name, 0u, 0);
        if (w <= 0.0f || w > s_minimap_width - 8.0f * ui) continue;
        x0 = cand[i].mx - w * 0.5f;
        if (x0 < mm_l + 3.0f * ui)         x0 = mm_l + 3.0f * ui;
        if (x0 + w > mm_r - 3.0f * ui)     x0 = mm_r - 3.0f * ui - w;
        if (fabsf((x0 + w * 0.5f) - cand[i].mx) > w * 0.35f) continue;
        base = cand[i].my + cap * 0.5f;
        r[0] = x0 - 2.0f * ui;  r[1] = base - cap - 1.5f * ui;
        r[2] = x0 + w + 2.0f * ui;  r[3] = base + 2.5f * ui;
        /* keep-clear box round the player dot */
        if (r[2] > mm_cx - keep && r[0] < mm_cx + keep &&
            r[3] > mm_cy - keep && r[1] < mm_cy + keep) continue;
        for (j = 0; j < placed; j++)
            if (r[2] > rects[j][0] && r[0] < rects[j][2] &&
                r[3] > rects[j][1] && r[1] < rects[j][3]) { clash = 1; break; }
        if (clash) continue;
        memcpy(rects[placed], r, sizeof r);
        placed++;
        /* dark backing so the text reads over the grey route and the grid */
        td5_vui_quad(r[0], r[1], r[2] - r[0], r[3] - r[1], 0x8C0A140Eu, -1,
                     0.0f, 0.0f, 0.0f, 0.0f);
        hud_draw_utf8_line(x0, base, cap, name, 0xFFF2F6FFu, 1);
    }
    return placed;
}

void td5_hud_prim_tris(const struct TD5_D3DVertex *v, int nv, const uint16_t *idx, int ni)
{
    if (!v || !idx || nv < 3 || ni < 3) return;
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_LINEAR_HUD);
    td5_plat_render_bind_texture(HUD_WHITE_TEX_PAGE);
    td5_plat_render_draw_tris((const TD5_D3DVertex *)v, nv, idx, ni);
}

void td5_hud_render_minimap(int actor_slot)
{
    /* Faithful: the original disabled the whole minimap on circuit tracks via an
     * early-return on gTrackIsCircuit @ 0x0043A231 (the dead circuit-aware code
     * inside RenderTrackMinimapOverlay shows the wrap behaviour the devs intended
     * but never shipped). Port enhancement: re-enable it behind the [Game]
     * CircuitMinimap knob (default on). Knob off → restore the faithful "no
     * minimap on circuits" behaviour. The road-walk below branches on `circuit`;
     * everything else (background tiles, racer/traffic dots) is shared and the
     * dot loops already handle the circuit modulo-wrap span window. */
    int circuit = (g_track_is_circuit != 0);
    if (circuit && !g_td5.ini.circuit_minimap) return;
    if (td5_roam_active()) {   /* [GEO FREE ROAM F5-A] roam draws its own street map + the planned route */
        td5_roam_route_ui_draw_minimap_slot(actor_slot, s_minimap_x, s_minimap_y, s_minimap_width, s_minimap_height);   /* [roam RA] the pane's car */
        return;
    }

    /* Guard against the span-wrap modulo dividing by zero before the track
     * strip is loaded (g_strip_span_count == 0) -- crashed on early race frames
     * (0xC0000094 integer divide-by-zero in the ring-walk). No spans => no map. */
    if (g_strip_span_count <= 0) return;

    /* Set minimap clip rect */
    td5_render_set_clip_rect(
        s_minimap_x, s_minimap_x + s_minimap_width,
        s_minimap_y, s_minimap_y + s_minimap_height);

    td5_render_set_projection_center(
        s_minimap_width * 0.5f + s_minimap_x,
        s_minimap_height * 0.5f + s_minimap_y);

    /* Minimap screen center — used directly for 2D coord offsets below. */
    float mm_cx = s_minimap_width * 0.5f + s_minimap_x;
    float mm_cy = s_minimap_height * 0.5f + s_minimap_y;

    /* Compute player heading rotation */
    int32_t heading = actor_heading(actor_slot);
    uint32_t rot_angle = 0x800 - (uint32_t)(heading >> 8);

    float cos_h = td5_cos_12bit(rot_angle);
    float sin_h = td5_sin_12bit(rot_angle);

    /* World-to-minimap offset (player centered).
     * World coordinates are 24.8 fixed-point; multiply by 1/256 to convert
     * to float world units before applying s_minimap_world_scale_x.
     * Binary: fVar9 = -(worldX * _DAT_004749d0) where _DAT_004749d0 = 1/256. */
    const float kFP = 1.0f / 256.0f;
    float offset_x = -(float)actor_world_x(actor_slot) * kFP;
    float offset_z = -(float)actor_world_z(actor_slot) * kFP;

    /* Background "grid" of 16 SCANBACK crosshairs. VectorUI: draw them as crisp
     * procedural bars (resolution-independent); otherwise submit the 16 baked
     * texture tiles (binary: offset 0x4500..0x507F, stride 0xB8) via the
     * low-alpha-ref translucent path (TRANSLUCENT_POINT, alpha_ref=1). */
    if (g_td5.ini.vector_ui) {
        hud_vector_minimap_grid(mm_cx, mm_cy);
    } else {
        for (int i = 0; i < 16; i++) {
            int buf_off = 0x4500 + i * TD5_HUD_GLYPH_QUAD_SIZE;
            td5_render_submit_translucent_low_ref(
                (uint16_t *)(s_minimap_quad_buf + buf_off));
        }
    }

    /* [MINIMAP STREETS] Surrounding street network, between the background and
     * the route so the route always wins the overlap. No-op on shipped tracks. */
    hud_minimap_streets(offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);

    /* Walk track spans and render road segments using the pre-built segment table.
     * Original @ 0x43A220 iterates the segment table (built in InitMinimapLayout),
     * starting from the segment containing start_span [CONFIRMED @ 0x43A350-0x43A380],
     * rendering up to 48 segments [CONFIRMED @ 0x43B09B: while (local_8c < 0x30)].
     *
     * start_span = ((player_span / 24) - 6) * 24 [CONFIRMED @ 0x43A380]:
     * round down to 24-span group, go back 6 groups (144 spans behind player). */
    int16_t player_span = actor_span_index(actor_slot);

    /* Validate that the span tracker's answer is near the player's actual
     * world position.  The boundary-walk tracker (td5_track.c) can fall
     * behind when the car moves many spans per frame, leaving player_span
     * pointing at a stale region.  If the span origin is too far from the
     * actor, do a brute-force nearest-span search so the minimap stays
     * centred on the car.
     *
     * P2P only: the test compares the actor position to the span ORIGIN
     * (+0x0C/+0x14), which on some circuit tracks (e.g. Maui) sits far from the
     * road centerline, so it misfires every frame — the search returns the same
     * span (a no-op that spams the log + rescans the whole strip, and could even
     * mis-recenter to a coincidentally-close origin). The circuit ring-walk
     * below centres via `player_span % ring`, which tolerates a slightly-stale
     * tracker, so skip this P2P-tuned heuristic on circuits.
     *
     * [2026-06-12] Also skip on TD6 tracks (g_active_td6_level > 0): their span
     * ORIGIN is SECTION-CONSTANT (per-vertex offsets carry the real road
     * movement), so it sits ~17000u from the car on EVERY span — far past the
     * 4000u threshold — making this misfire every single frame (97k+ log lines +
     * full-strip rescans per London race, and it can mis-recenter the player dot
     * to a coincidentally-close section origin). The boundary-walk tracker is
     * already correct by span INDEX on TD6. */
    if (!circuit && g_active_td6_level == 0) {
        int32_t px = actor_world_x(actor_slot) >> 8; /* 24.8 FP → world units */
        int32_t pz = actor_world_z(actor_slot) >> 8;
        uint8_t *sb = (uint8_t *)g_strip_span_base;
        if (sb && player_span >= 0 && player_span < g_strip_span_count) {
            int32_t sox = *(int32_t *)(sb + (int)player_span * 24 + 0x0C);
            int32_t soz = *(int32_t *)(sb + (int)player_span * 24 + 0x14);
            int64_t dx = (int64_t)(px - sox);
            int64_t dz = (int64_t)(pz - soz);
            int64_t dist2 = dx * dx + dz * dz;
            /* If span origin is more than ~4000 world units away, search */
            if (dist2 > (int64_t)4000 * 4000) {
                int best = (int)player_span;
                int64_t best_d = dist2;
                /* Scan every 6th span for speed (same stride as render loop) */
                for (int si = 0; si < g_strip_span_count; si += 6) {
                    int32_t cx = *(int32_t *)(sb + si * 24 + 0x0C);
                    int32_t cz = *(int32_t *)(sb + si * 24 + 0x14);
                    int64_t ddx = (int64_t)(px - cx);
                    int64_t ddz = (int64_t)(pz - cz);
                    int64_t d2 = ddx * ddx + ddz * ddz;
                    if (d2 < best_d) { best_d = d2; best = si; }
                }
                TD5_LOG_W(LOG_TAG, "minimap: span tracker stale %d→%d (dist %.0f)",
                          (int)player_span, best, (float)dx);
                player_span = (int16_t)best;
            }
        }
    }

    /* Branch remap [CONFIRMED @ 0x43A311-0x43A38E]: when the player is on a
     * branch segment (player_span >= ring_length, i.e. past the main road),
     * remap back into the primary track range using the appended rows of the
     * segment table. Original tests DAT_004c3d90 (ring_length = main road
     * count) NOT the total span count — branch spans live past the main road
     * in the strip, so the correct gate is ring_length, not g_strip_span_count
     * (which includes branches). */
    int ring_length = g_td5.track_span_ring_length;
    if (ring_length <= 0) ring_length = g_strip_span_count;
    int remapped_span = (int)player_span;
    if (remapped_span >= ring_length) {
        if (g_active_td6_level > 0) {
            /* [task#20 2026-06-13] TD6: use the authoritative segment-remap table
             * (branch span -> parallel MAIN span) so the road walk CENTRES on the
             * main ring the branch parallels — otherwise the walk starts at a
             * garbage span and the main road lands off-window, leaving only the
             * branch corridors visible (user: "on a branch the minimap only shows
             * the branch, not all the geometry"). The minimap's own seg-table now
             * stores corridor rows with branch=-1, so it can't supply the parent;
             * the strip jump table can. */
            remapped_span = td5_track_branch_to_main_span((int)player_span);
        } else if (s_minimap_seg_branch_start < s_minimap_seg_primary_end) {
            remapped_span = minimap_branch_remap(remapped_span);
        }
    }

    int start_span = (remapped_span / 24 - 6) * 24;
    if (start_span < 0) start_span = 0;

    uint8_t *span_base = (uint8_t *)g_strip_span_base;
    uint8_t *vert_base = (uint8_t *)g_strip_vertex_base;
    TD5_SpriteQuad map_quad;

    /* Minimap boundary for software clip (original: software-only globals @ 0x43E640,
     * not GPU scissor; we enforce same constraint as bounds check before submit). */
    float mm_r = s_minimap_x + s_minimap_width;
    float mm_b = s_minimap_y + s_minimap_height;

    /* Walk up to 48 road quads [CONFIRMED @ 0x43A220: while (local_8c < 0x30)].
     *
     * Per iteration, two span records are read: NEAR at `local_a4` and FAR at
     * `local_a4 + 5` (clamped). The primary quad is built from 4 corners:
     *
     *   vert0 (front-left ) = pool[near[+0x04]]
     *   vert1 (front-right) = vert0 + (near[3]&0xf) + delta_col0[near[0]]
     *   vert2 (back-left  ) = pool[ far[+0x06]]      ← note +0x06, not +0x04
     *   vert3 (back-right ) = vert2 + ( far[3]&0xf) + delta_col1[ far[0]]
     *
     * Origins from each respective span (+0x0c, +0x14) are added before rotation.
     * [CONFIRMED @ 0x0043a220 decomp + memory_read @ 0x00473fd8]
     */
    int local_a4 = start_span;
    int seg_rendered = 0;
    int branch_rendered = 0;
    int skip_bounds = 0, skip_vtx = 0, skip_aabb = 0;

    /* [#6 2026-06-15] Forward look-ahead window size (quads). Original is 0x30
     * (48) quads at ~6 spans each; the walk starts ~144 spans behind the player
     * so only ~144 spans render ahead and the road ends mid-screen on sharp
     * turns. With the look-ahead knob on, extend the count so forward reach about
     * doubles (look-behind is set by start_span and is unchanged). Clamped to
     * MINIMAP_SEG_MAX (256) so neither this walk nor the circuit walk below can
     * run past the segment arrays. */
    int mm_walk_quads = hud_minimap_ahead_on() ? 72 : 0x30;
    if (mm_walk_quads > MINIMAP_SEG_MAX) mm_walk_quads = MINIMAP_SEG_MAX;

    /* Current primary segment index (local_90 in the original).
     * Scan the primary rows to find the segment that contains start_span.
     * [CONFIRMED @ 0x43A335-0x43A470] — original uses this index throughout
     * the loop to read seg_end (for far_idx clamp) and seg_branch (for the
     * second branch-quad draw). */
    int cur_seg = 0;
    for (int k = 0; k < s_minimap_seg_branch_start; k++) {
        if ((int)s_minimap_seg_end[k] >= local_a4) { cur_seg = k; break; }
        cur_seg = k + 1;
    }
    if (cur_seg >= s_minimap_seg_branch_start) {
        cur_seg = s_minimap_seg_branch_start - 1;
        if (cur_seg < 0) cur_seg = 0;
    }

    /* `!circuit`: the P2P segment-walk is skipped entirely on circuit tracks —
     * the circuit ring-walk below replaces it. The branch-remap / start_span /
     * cur_seg setup above is computed but unused when circuit (harmless). */
    for (int i = 0; !circuit && span_base && vert_base && i < mm_walk_quads; i++) {
        /* Pre-iter segment advance [CONFIRMED @ 0x43A426]:
         * while (seg_end[cur_seg] < local_a4) cur_seg++ */
        while (cur_seg + 1 < s_minimap_seg_branch_start &&
               (int)s_minimap_seg_end[cur_seg] < local_a4) {
            cur_seg++;
        }

        int near_idx = local_a4;
        int far_idx  = near_idx + 5;

        /* Clamp far_idx to current segment end [CONFIRMED @ 0x43A426-0x43A44E]:
         * if (seg_end[cur_seg] <= far_idx) uVar15 = seg_end[cur_seg] */
        if (cur_seg < s_minimap_seg_branch_start &&
            (int)s_minimap_seg_end[cur_seg] <= far_idx) {
            far_idx = (int)s_minimap_seg_end[cur_seg];
            if (far_idx < near_idx) far_idx = near_idx;
        }

        local_a4 = far_idx + 1; /* advance by up to 6 */

        /* [ROUND 1030 C] past the ring a generated strip holds only the fork
         * corridors, which are drawn whole below; walking on would join the
         * finish to a corridor and one corridor's end to the next one's start. */
        if (s_minimap_varlen && near_idx >= ring_length) break;

        if (near_idx < 0 || far_idx < 0 ||
            near_idx >= g_strip_span_count ||
            far_idx  >= g_strip_span_count) { skip_bounds++; continue; }

        uint8_t *sn = span_base + near_idx * 24;
        uint8_t *sf = span_base + far_idx  * 24;

        int32_t ox_n = *(int32_t *)(sn + 0x0C);
        int32_t oz_n = *(int32_t *)(sn + 0x14);
        int32_t ox_f = *(int32_t *)(sf + 0x0C);
        int32_t oz_f = *(int32_t *)(sf + 0x14);

        /* NEAR span: base vertex from +0x04, column-0 delta for the right edge. */
        uint16_t vi_n_l  = *(uint16_t *)(sn + 0x04);
        uint8_t  type_n  = sn[0];
        uint8_t  nib_n   = sn[3] & 0x0F;
        int32_t  col0    = s_minimap_vtx_delta_col0[type_n & 0x07];
        int32_t  vi_n_r  = (int32_t)vi_n_l + (int32_t)nib_n + col0;

        /* FAR span: base vertex from +0x06, column-1 delta for the right edge. */
        uint16_t vi_f_l  = *(uint16_t *)(sf + 0x06);
        uint8_t  type_f  = sf[0];
        uint8_t  nib_f   = sf[3] & 0x0F;
        int32_t  col1    = s_minimap_vtx_delta_col1[type_f & 0x07];
        int32_t  vi_f_r  = (int32_t)vi_f_l + (int32_t)nib_f + col1;

        if (vi_n_r < 0 || vi_f_r < 0) { skip_vtx++; continue; }

        int16_t *vn_l = (int16_t *)(vert_base + (uint32_t)vi_n_l * 6);
        int16_t *vn_r = (int16_t *)(vert_base + (uint32_t)vi_n_r * 6);
        int16_t *vf_l = (int16_t *)(vert_base + (uint32_t)vi_f_l * 6);
        int16_t *vf_r = (int16_t *)(vert_base + (uint32_t)vi_f_r * 6);

        /* Raw world units (only actor coords use kFP). */
        float wx_fl = (float)((int)vn_l[0] + ox_n) + offset_x;
        float wz_fl = (float)((int)vn_l[2] + oz_n) + offset_z;
        float wx_fr = (float)((int)vn_r[0] + ox_n) + offset_x;
        float wz_fr = (float)((int)vn_r[2] + oz_n) + offset_z;
        float wx_bl = (float)((int)vf_l[0] + ox_f) + offset_x;
        float wz_bl = (float)((int)vf_l[2] + oz_f) + offset_z;
        float wx_br = (float)((int)vf_r[0] + ox_f) + offset_x;
        float wz_br = (float)((int)vf_r[2] + oz_f) + offset_z;

        /* Rotate into player-up minimap space */
        float mx_fl = (wx_fl * cos_h + wz_fl * sin_h) * s_minimap_world_scale_x;
        float my_fl = (wz_fl * cos_h - wx_fl * sin_h) * s_minimap_world_scale_y;
        float mx_fr = (wx_fr * cos_h + wz_fr * sin_h) * s_minimap_world_scale_x;
        float my_fr = (wz_fr * cos_h - wx_fr * sin_h) * s_minimap_world_scale_y;
        float mx_bl = (wx_bl * cos_h + wz_bl * sin_h) * s_minimap_world_scale_x;
        float my_bl = (wz_bl * cos_h - wx_bl * sin_h) * s_minimap_world_scale_y;
        float mx_br = (wx_br * cos_h + wz_br * sin_h) * s_minimap_world_scale_x;
        float my_br = (wz_br * cos_h - wx_br * sin_h) * s_minimap_world_scale_y;

        float fl_x = mm_cx + mx_fl, fl_y = mm_cy + my_fl;
        float fr_x = mm_cx + mx_fr, fr_y = mm_cy + my_fr;
        float bl_x = mm_cx + mx_bl, bl_y = mm_cy + my_bl;
        float br_x = mm_cx + mx_br, br_y = mm_cy + my_br;

        /* Loose AABB reject: drop only when the quad is entirely outside
         * the minimap rect. Hardware scissor (set via td5_render_set_clip_rect
         * at the start of this function) clips partial overhangs at the
         * rasterizer stage, so the road extends naturally to the edge
         * instead of popping in/out as quads enter the rect. */
        float min_x = fl_x, max_x = fl_x, min_y = fl_y, max_y = fl_y;
        if (fr_x < min_x) min_x = fr_x;
        if (fr_x > max_x) max_x = fr_x;
        if (bl_x < min_x) min_x = bl_x;
        if (bl_x > max_x) max_x = bl_x;
        if (br_x < min_x) min_x = br_x;
        if (br_x > max_x) max_x = br_x;
        if (fr_y < min_y) min_y = fr_y;
        if (fr_y > max_y) max_y = fr_y;
        if (bl_y < min_y) min_y = bl_y;
        if (bl_y > max_y) max_y = bl_y;
        if (br_y < min_y) min_y = br_y;
        if (br_y > max_y) max_y = br_y;
        int primary_culled = (max_x < s_minimap_x || min_x > mm_r ||
                              max_y < s_minimap_y || min_y > mm_b);
        /* [FIX 2026-06-05 Rome end-of-race stray minimap line] Also drop a quad
         * whose extent dwarfs the minimap — its NEAR/FAR spans are discontinuous
         * (the strip continues past the P2P finish into a disconnected tail). See
         * minimap_quad_is_stray(). This is the quad that drew the stray line at
         * the Rome finish; its AABB overlaps the rect so the cull above misses it. */
        if (!primary_culled && minimap_quad_is_stray(min_x, max_x, min_y, max_y))
            primary_culled = 1;
        if (primary_culled) {
            /* Log first culled quad per frame for diagnostics */
            if (skip_aabb == 0 && seg_rendered == 0) {
                static int s_aabb_log_ctr = 0;
                if ((s_aabb_log_ctr++ % 60) == 0) {
                    TD5_LOG_W("track", "minimap AABB cull i=%d near=%d: fl=(%.0f,%.0f) fr=(%.0f,%.0f) bl=(%.0f,%.0f) br=(%.0f,%.0f) rect=(%.0f,%.0f)-(%.0f,%.0f) off=(%.0f,%.0f) ox_n=%d oz_n=%d",
                              i, near_idx,
                              fl_x, fl_y, fr_x, fr_y, bl_x, bl_y, br_x, br_y,
                              s_minimap_x, s_minimap_y, mm_r, mm_b,
                              offset_x, offset_z, ox_n, oz_n);
                }
            }
            skip_aabb++;
        } else {
            /* TL=front-left, BL=back-left, BR=back-right, TR=front-right */
            hud_build_quad_warped(
                &map_quad, HUD_WHITE_TEX_PAGE,
                fl_x, fl_y,  /* TL */
                bl_x, bl_y,  /* BL */
                br_x, br_y,  /* BR */
                fr_x, fr_y,  /* TR */
                0.0f, 0.0f, 0.0f, 0.0f,
                0xFF9A9A9A,
                HUD_DEPTH
            );
            hud_submit_quad(&map_quad);
            seg_rendered++;
        }

        /* Branch-quad draw [Ghidra @ 0x43A6E8-0x43A6FC, derived].
         *   if (seg_branch[cur_seg] != -1) {
         *       delta  = seg_branch[cur_seg] - seg_start[cur_seg];
         *       b_near = local_a4 + delta;
         *       b_far  = uVar15  + delta;
         *       <build second quad from spans [b_near] and [b_far]>
         *       <submit>
         *   }
         *
         * Delta is the strip-index offset from primary span to the parallel
         * branch span: if primary seg K is at [start_K, end_K] and its branch
         * link is br, the branch spans live at [br, br + (end_K - start_K)].
         * Walking primary at local_a4 = start_K + k, the parallel branch
         * span is br + k = local_a4 + (br - start_K).
         *
         * Restricted to primary rows (cur_seg < branch_start) so appended
         * back-link rows (seg_branch[new] = seg_start[K] per init) don't
         * double-fire. [ROUND 1030 C] not on a re-measured generated track: its
         * corridors are not same-length mirrors, so near+delta lands on the wrong
         * corridor span (or in the next corridor); they are drawn whole below. */
        if (!s_minimap_varlen && cur_seg < s_minimap_seg_branch_start &&
            s_minimap_seg_branch[cur_seg] != (int16_t)-1) {
            int delta = (int)s_minimap_seg_branch[cur_seg]
                      - (int)s_minimap_seg_start[cur_seg];
            int b_near = near_idx + delta;
            int b_far  = far_idx  + delta;

            /* No b_far clamp — byte-faithful to orig @ 0x43a711 (b_far =
             * far + delta, raw). The branch's last quad INTENTIONALLY reaches
             * the JOIN span (seg_branch[K] + plen): its +0x06 vertex encodes
             * the reconvergence geometry where the branch rejoins the mainline,
             * so drawing it CLOSES the branch line at the rejoin. A prior port
             * guard clamped b_far to br+plen-1 to "stay inside the branch
             * range", which dropped that join quad and produced the taper/
             * cutoff at the branch end (user-reported). The earlier init
             * off-by-one fix corrected the segment boundaries the old guard was
             * compensating for. The b_near<=b_far and <g_strip_span_count
             * guards below keep the raw far in-bounds.
             * [CONFIRMED: orig has no clamp @ 0x43a711]. */
            if (b_near <= b_far &&
                b_near >= 0 && b_far >= 0 &&
                b_near < g_strip_span_count &&
                b_far  < g_strip_span_count) {
                uint8_t *bsn = span_base + b_near * 24;
                uint8_t *bsf = span_base + b_far  * 24;

                int32_t box_n = *(int32_t *)(bsn + 0x0C);
                int32_t boz_n = *(int32_t *)(bsn + 0x14);
                int32_t box_f = *(int32_t *)(bsf + 0x0C);
                int32_t boz_f = *(int32_t *)(bsf + 0x14);

                uint16_t bvi_n_l = *(uint16_t *)(bsn + 0x04);
                uint8_t  btype_n = bsn[0];
                uint8_t  bnib_n  = bsn[3] & 0x0F;
                int32_t  bcol0   = s_minimap_vtx_delta_col0[btype_n & 0x07];
                int32_t  bvi_n_r = (int32_t)bvi_n_l + (int32_t)bnib_n + bcol0;

                uint16_t bvi_f_l = *(uint16_t *)(bsf + 0x06);
                uint8_t  btype_f = bsf[0];
                uint8_t  bnib_f  = bsf[3] & 0x0F;
                int32_t  bcol1   = s_minimap_vtx_delta_col1[btype_f & 0x07];
                int32_t  bvi_f_r = (int32_t)bvi_f_l + (int32_t)bnib_f + bcol1;

                if (bvi_n_r >= 0 && bvi_f_r >= 0) {
                    int16_t *bvn_l = (int16_t *)(vert_base + (uint32_t)bvi_n_l * 6);
                    int16_t *bvn_r = (int16_t *)(vert_base + (uint32_t)bvi_n_r * 6);
                    int16_t *bvf_l = (int16_t *)(vert_base + (uint32_t)bvi_f_l * 6);
                    int16_t *bvf_r = (int16_t *)(vert_base + (uint32_t)bvi_f_r * 6);

                    float bwx_fl = (float)((int)bvn_l[0] + box_n) + offset_x;
                    float bwz_fl = (float)((int)bvn_l[2] + boz_n) + offset_z;
                    float bwx_fr = (float)((int)bvn_r[0] + box_n) + offset_x;
                    float bwz_fr = (float)((int)bvn_r[2] + boz_n) + offset_z;
                    float bwx_bl = (float)((int)bvf_l[0] + box_f) + offset_x;
                    float bwz_bl = (float)((int)bvf_l[2] + boz_f) + offset_z;
                    float bwx_br = (float)((int)bvf_r[0] + box_f) + offset_x;
                    float bwz_br = (float)((int)bvf_r[2] + boz_f) + offset_z;

                    float bmx_fl = (bwx_fl * cos_h + bwz_fl * sin_h) * s_minimap_world_scale_x;
                    float bmy_fl = (bwz_fl * cos_h - bwx_fl * sin_h) * s_minimap_world_scale_y;
                    float bmx_fr = (bwx_fr * cos_h + bwz_fr * sin_h) * s_minimap_world_scale_x;
                    float bmy_fr = (bwz_fr * cos_h - bwx_fr * sin_h) * s_minimap_world_scale_y;
                    float bmx_bl = (bwx_bl * cos_h + bwz_bl * sin_h) * s_minimap_world_scale_x;
                    float bmy_bl = (bwz_bl * cos_h - bwx_bl * sin_h) * s_minimap_world_scale_y;
                    float bmx_br = (bwx_br * cos_h + bwz_br * sin_h) * s_minimap_world_scale_x;
                    float bmy_br = (bwz_br * cos_h - bwx_br * sin_h) * s_minimap_world_scale_y;

                    float bfl_x = mm_cx + bmx_fl, bfl_y = mm_cy + bmy_fl;
                    float bfr_x = mm_cx + bmx_fr, bfr_y = mm_cy + bmy_fr;
                    float bbl_x = mm_cx + bmx_bl, bbl_y = mm_cy + bmy_bl;
                    float bbr_x = mm_cx + bmx_br, bbr_y = mm_cy + bmy_br;

                    float b_min_x = bfl_x, b_max_x = bfl_x;
                    float b_min_y = bfl_y, b_max_y = bfl_y;
                    if (bfr_x < b_min_x) b_min_x = bfr_x;
                    if (bfr_x > b_max_x) b_max_x = bfr_x;
                    if (bbl_x < b_min_x) b_min_x = bbl_x;
                    if (bbl_x > b_max_x) b_max_x = bbl_x;
                    if (bbr_x < b_min_x) b_min_x = bbr_x;
                    if (bbr_x > b_max_x) b_max_x = bbr_x;
                    if (bfr_y < b_min_y) b_min_y = bfr_y;
                    if (bfr_y > b_max_y) b_max_y = bfr_y;
                    if (bbl_y < b_min_y) b_min_y = bbl_y;
                    if (bbl_y > b_max_y) b_max_y = bbl_y;
                    if (bbr_y < b_min_y) b_min_y = bbr_y;
                    if (bbr_y > b_max_y) b_max_y = bbr_y;

                    if (!(b_max_x < s_minimap_x || b_min_x > mm_r ||
                          b_max_y < s_minimap_y || b_min_y > mm_b) &&
                        !minimap_quad_is_stray(b_min_x, b_max_x, b_min_y, b_max_y)) {
                        hud_build_quad_warped(
                            &map_quad, HUD_WHITE_TEX_PAGE,
                            bfl_x, bfl_y,
                            bbl_x, bbl_y,
                            bbr_x, bbr_y,
                            bfr_x, bfr_y,
                            0.0f, 0.0f, 0.0f, 0.0f,
                            0xFF9A9A9A,
                            HUD_DEPTH
                        );
                        hud_submit_quad(&map_quad);
                        if (branch_rendered == 0) {
                            static int s_first_branch_ctr = 0;
                            if ((s_first_branch_ctr++ % 60) == 0) {
                                TD5_LOG_I(LOG_TAG,
                                    "minimap branch: cur_seg=%d start=%d end=%d link=%d delta=%d near=%d->b_near=%d far=%d->b_far=%d",
                                    cur_seg,
                                    (int)s_minimap_seg_start[cur_seg],
                                    (int)s_minimap_seg_end[cur_seg],
                                    (int)s_minimap_seg_branch[cur_seg],
                                    delta, near_idx, b_near, far_idx, b_far);
                            }
                        }
                        branch_rendered++;
                    }
                }
            }
        }

        /* Quad3/Quad4: checkpoint-connector road quads [CONFIRMED @ 0x43a9a9-0x43aeb4].
         * The original draws an extra 2-span connector quad at the checkpoint span
         * `cp` that falls within this quad's [near, far] range, plus its branch-
         * collapsed counterpart when the current segment has a branch link. These
         * bridge the route line through checkpoint seams. Checkpoint spans come
         * from s_active_checkpoint (mirror of g_raceCheckpointTablePtr @ 0x4aed88).
         * Use near_idx (the pre-advance value) for the range test — local_a4 has
         * already been advanced to far_idx+1 above. */
        {
            int cp = 9999; /* orig default 0x270f @ 0x43a3c4 */
            int cp_count = td5_game_get_minimap_checkpoint_count();
            for (int ci = 0; ci < cp_count; ci++) {
                int cs = td5_game_get_minimap_checkpoint_span(ci);
                if (cs >= near_idx && cs < near_idx + 0x120) { cp = cs; break; }
            }
            if (cp <= far_idx) { /* Quad3 gate @ 0x43a9a9 */
                if (minimap_emit_connector(span_base, vert_base, cp,
                                           offset_x, offset_z, cos_h, sin_h,
                                           mm_cx, mm_cy))
                    seg_rendered++;
                /* Quad4: branch-collapsed connector, gated on LINK != -1
                 * (g_minimapSegmentSpanEnd[seg], @ 0x43ac23). cpB = cp + delta
                 * where delta = LINK - segStart (same delta as the branch quad). */
                if (!s_minimap_varlen && cur_seg < s_minimap_seg_branch_start &&
                    s_minimap_seg_branch[cur_seg] != (int16_t)-1) {
                    int cpB = cp + ((int)s_minimap_seg_branch[cur_seg]
                                  - (int)s_minimap_seg_start[cur_seg]);
                    if (minimap_emit_connector(span_base, vert_base, cpB,
                                               offset_x, offset_z, cos_h, sin_h,
                                               mm_cx, mm_cy))
                        branch_rendered++;
                }
            }
        }
    }
    {
        static int s_mm_log_counter = 0;
        if ((s_mm_log_counter++ % 60) == 0) {
            TD5_LOG_I("track", "minimap: span=%d remap=%d start=%d last_a4=%d cur_seg=%d(start=%d end=%d link=%d) primary=%d branch=%d skip_bounds=%d skip_vtx=%d skip_aabb=%d primaries=%d branches=%d total=%d",
                      (int)player_span, remapped_span, start_span, local_a4,
                      cur_seg,
                      (cur_seg < s_minimap_seg_branch_start ? (int)s_minimap_seg_start[cur_seg] : -1),
                      (cur_seg < s_minimap_seg_branch_start ? (int)s_minimap_seg_end[cur_seg] : -1),
                      (cur_seg < s_minimap_seg_branch_start ? (int)s_minimap_seg_branch[cur_seg] : -1),
                      seg_rendered, branch_rendered,
                      skip_bounds, skip_vtx, skip_aabb,
                      (int)s_minimap_seg_branch_start,
                      (int)s_minimap_seg_primary_end - (int)s_minimap_seg_branch_start,
                      g_strip_span_count);
        }
    }

    /* [2026-09-12] Close the Y at each fork/merge (P2P). The branch-quad block
     * above draws the parallel branch at its own world position but nothing
     * bridged the parent fork span to the branch's first span (nor branch-end back
     * to the merge span), so the branch started/ended detached — the reported
     * notch. minimap_emit_fork_connectors bridges both ends for every branch
     * mirror row; each connector self-culls to the minimap window. */
    if (!circuit && hud_minimap_fork_link_on())
        minimap_emit_fork_connectors(span_base, vert_base,
                                     offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);

    /* [task#10 2026-06-12] TD6 branch corridors on the P2P (non-circuit) minimap.
     * London et al. are flagged is_circuit=0, so the circuit branch-row draw
     * below never runs, and the P2P branch-quad draw only fires for TD5-style
     * mirror links (which TD6 has none of -> "branches missing on minimap").
     * Draw the appended TD6 corridor rows here, each at its own world position;
     * the window AABB cull inside minimap_emit_road_quad keeps only the corridors
     * near the player. [ROUND 1030 C] Also a re-measured generated track's
     * corridors (the branch-quad mirror draw above is off for them). */
    if (!circuit && (g_active_td6_level > 0 || s_minimap_varlen) && span_base && vert_base &&
        s_minimap_seg_branch_start < s_minimap_seg_primary_end) {
        int td6_branch_drawn = 0;
        for (int bi = s_minimap_seg_branch_start; bi < s_minimap_seg_primary_end; bi++) {
            int bstart = (int)s_minimap_seg_start[bi];
            int bend   = (int)s_minimap_seg_end[bi];
            if (bend <= bstart) continue;
            for (int bs = bstart; bs <= bend; bs += 6) {
                int bf = bs + 5;
                if (bf > bend) bf = bend;
                if (minimap_emit_road_quad(span_base, vert_base, bs, bf,
                                           offset_x, offset_z, cos_h, sin_h,
                                           mm_cx, mm_cy))
                    td6_branch_drawn++;
            }
        }
        {
            static int s_td6_branch_log = 0;
            if ((s_td6_branch_log++ % 60) == 0)
                TD5_LOG_I(LOG_TAG, "minimap TD6 branch corridors: rows=%d drawn=%d",
                          (int)(s_minimap_seg_primary_end - s_minimap_seg_branch_start),
                          td6_branch_drawn);
        }
    }

    /* --- Circuit road walk (port enhancement; orig early-returned) ---
     * Re-enables the minimap road geometry for circuit tracks. The MAIN LOOP is
     * drawn by a player-centred ring walk modelled on the main track render's
     * circuit entry walk (td5_render.c circuit branch; td5_track_get_ring_length)
     * — "the same logic as the tracks, in the minimap's format". Same 48-quad /
     * ±144-span window and the same per-span quad geometry as the P2P path
     * (minimap_emit_road_quad), but the span index wraps modulo the ring so the
     * road stays continuous across the start/finish seam — fixing the limitation
     * the original avoided by simply not drawing the minimap on circuits (whose
     * dead code reset the index to 0 at the seam instead of true-wrapping).
     * BRANCH / FORK roads are then drawn from the appended branch-mirror rows of
     * the segment table (built by the init for every track; branch spans live in
     * [ring, total_spans)), so forks show up the same as on P2P tracks. */
    if (circuit) {
        int ring = g_td5.track_span_ring_length;
        if (ring <= 0) ring = g_strip_span_count;
        int circuit_rendered = 0;
        int circuit_branches  = 0;
        if (ring > 0 && span_base && vert_base) {
            /* (23) [2026-06-14] Centre on the BRANCH-COLLAPSED span. When the
             * player drives a branch, raw player_span >= ring, so `player_span %
             * ring` lands at a garbage ring position -> the main loop is walked
             * far from the player and AABB-culled, leaving only the branch quads
             * near the player visible ("on the right branch you only see branch
             * pieces"). remapped_span is the parallel MAIN span (computed above
             * for both TD6 and native branched circuits); using it centres the
             * ring walk on the road the branch parallels. On the main ring
             * remapped_span == player_span, so this is a no-op there. */
            int center_span = hud_minimap_branch_fix_on() ? remapped_span : (int)player_span;
            int center = center_span % ring;
            if (center < 0) center += ring;
            /* start_span = ((player_span/24) - 6) * 24 — 144 spans behind the
             * player, same formula as the P2P path [orig @ 0x43A372-0x43A3B7]. */
            int start = (center / 24 - 6) * 24;
            /* [2026-08-09] Walk the WHOLE ring, not a fixed 48/72-quad window.
             * On a big circuit (Newcastle, ring=634) a 72-quad window only reaches
             * ~432 spans, so far-but-visible parts of the loop — e.g. the road
             * that passes UNDER the start/finish bridge — were never walked and the
             * line "finished abruptly" mid-rectangle. The per-quad AABB cull inside
             * minimap_emit_road_quad already drops everything outside the minimap
             * rectangle, so covering the full ring shows exactly what's visible and
             * no more. The break-at-a-lap guard still terminates after one ring;
             * near/far index the span pool via modulo, so a large count can't
             * overflow any array. (P2P keeps its mm_walk_quads window — its strip
             * doesn't loop, and widening it risks redrawing the disconnected
             * post-finish tail.) */
            int mm_ring_quads = ring / 6 + 2;           /* enough to cover one lap */
            if (!hud_knob_on("TD5RE_MINIMAP_FULLRING"))  /* =0 restores the old window */
                mm_ring_quads = mm_walk_quads;
            for (int i = 0; i < mm_ring_quads; i++) {
                int near_raw = start + i * 6;           /* advance ~6 spans / quad */
                if (near_raw - start >= ring) break;    /* covered a full lap; stop */
                int far_raw  = near_raw + 5;
                /* True modulo wrap into [0, ring). The ring closes (span ring-1
                 * ≈ span 0) so a quad bridging the seam is geometrically valid. */
                int near_idx = ((near_raw % ring) + ring) % ring;
                int far_idx  = ((far_raw  % ring) + ring) % ring;
                if (minimap_emit_road_quad(span_base, vert_base, near_idx, far_idx,
                                           offset_x, offset_z, cos_h, sin_h,
                                           mm_cx, mm_cy))
                    circuit_rendered++;
            }

            /* Branch / fork roads. The init appends one segment row per branch
             * link [s_minimap_seg_branch_start .. s_minimap_seg_primary_end):
             * seg_start = branch's first span, seg_end = branch's last span (both
             * in the [ring, total_spans) branch region). Walk each range and draw
             * it at its OWN world position (each branch span carries its origin +
             * vertices). The window AABB cull inside minimap_emit_road_quad keeps
             * only the branch quads near the player, matching the windowed view.
             * No overlap with the ring walk above (which stays in [0, ring)). */
            for (int bi = s_minimap_seg_branch_start;
                 bi < s_minimap_seg_primary_end; bi++) {
                int bstart = (int)s_minimap_seg_start[bi];
                int bend   = (int)s_minimap_seg_end[bi];
                if (bend <= bstart) continue;
                for (int bs = bstart; bs <= bend; bs += 6) {
                    int bf = bs + 5;
                    if (bf > bend) bf = bend;
                    if (minimap_emit_road_quad(span_base, vert_base, bs, bf,
                                               offset_x, offset_z, cos_h, sin_h,
                                               mm_cx, mm_cy)) {
                        circuit_rendered++;
                        circuit_branches++;
                    }
                }
            }
            /* [2026-09-12] Close the Y at each fork/merge on the circuit path too
             * (same as the P2P call above). */
            if (hud_minimap_fork_link_on())
                minimap_emit_fork_connectors(span_base, vert_base,
                                             offset_x, offset_z, cos_h, sin_h,
                                             mm_cx, mm_cy);
        }
        {
            static int s_mm_circuit_log = 0;
            if ((s_mm_circuit_log++ % 60) == 0) {
                TD5_LOG_I(LOG_TAG, "minimap circuit: span=%d ring=%d rendered=%d (branch=%d) branch_rows=%d span_count=%d",
                          (int)player_span, ring, circuit_rendered, circuit_branches,
                          (int)s_minimap_seg_primary_end - (int)s_minimap_seg_branch_start,
                          g_strip_span_count);
            }
        }
    }

    /* [task#11 2026-06-12] TD6 checkpoint dashes. Draw a dashed line across the
     * road at each checkpoint span so migrated TD6 tracks show the checkpoint
     * markers the original game does. Runs for both P2P and circuit TD6 tracks;
     * the dash helper culls to the minimap window. Native TD5 keeps its existing
     * connector-quad behaviour (gate on TD6). */
    if (g_active_td6_level > 0 && span_base && vert_base) {
        int cp_count = td5_game_get_minimap_checkpoint_count();
        int cp_drawn = 0;
        for (int ci = 0; ci < cp_count; ci++) {
            int cs = td5_game_get_minimap_checkpoint_span(ci);
            int bs;
            if (cs < 0) continue;
            if (minimap_emit_checkpoint_dash(span_base, vert_base, cs,
                                             offset_x, offset_z, cos_h, sin_h,
                                             mm_cx, mm_cy))
                cp_drawn++;
            /* [#10] If the route forks across this checkpoint, also dash the
             * parallel BRANCH corridor span so the marker shows on BOTH tracks
             * (user: "checkpoint line only on one track of a branch"). */
            bs = td5_track_main_to_branch_span(cs);
            if (bs >= 0 && bs != cs &&
                minimap_emit_checkpoint_dash(span_base, vert_base, bs,
                                             offset_x, offset_z, cos_h, sin_h,
                                             mm_cx, mm_cy))
                cp_drawn++;
        }
        {
            static int s_cp_dash_log = 0;
            if ((s_cp_dash_log++ % 60) == 0)
                TD5_LOG_I(LOG_TAG, "minimap TD6 checkpoint dashes: count=%d drawn=%d",
                          cp_count, cp_drawn);
        }
    }

    /* [ROUND 1022 S] Street-name labels over the map, under the racer dots. */
    hud_minimap_street_labels(offset_x, offset_z, cos_h, sin_h, mm_cx, mm_cy);

    /* Render racer dot markers.
     *
     * Skip slots in state==3 (decoration) so drag-race decoration slots
     * 2-5 (parked at span=1 by the spawn override) don't show up as
     * minimap dots at the back wall. Without this gate the player saw
     * "two cars at the back of the strip" — actually 4 minimap dots for
     * slots 2-5 piled on top of each other since their lanes (0-3) are
     * within minimap dot size. [CONFIRMED via render diagnostic 2026-04-28]
     *
     * The original [@ 0x00432EAE InitializeRaceActorRuntime] sets
     * g_racerCount=2 for game_type!=0 which prunes the loop bound to 2
     * for drag/cup/etc. The port keeps g_racer_count=6 for cup/wanted
     * (they need to draw all opponents), so per-slot state filtering
     * is the correct port-side equivalent. */
    for (int r = 0; r < g_racer_count; r++) {
        if (r < TD5_MAX_RACER_SLOTS && td5_game_get_slot_state(r) == 3)
            continue;
        int16_t racer_span = actor_span_index(r);
        int span_delta;
        if (g_track_is_circuit) {
            /* (23) [2026-06-14] Window cross-branch dots by the BRANCH-COLLAPSED
             * span around the RING (not the raw span around the total count). On
             * a branched circuit a racer on the main ring vs a player on a branch
             * (raw span >= ring) get a huge raw delta -> the dot is culled and NO
             * markers show. Collapsing both to their parallel-main span + wrapping
             * modulo the ring puts them on the same scale so every marker renders.
             * Main-ring tracks (no branches) collapse to themselves and wrap on
             * ring==span_count -> identical to the old behaviour. */
            if (hud_minimap_branch_fix_on()) {
                int ring = g_td5.track_span_ring_length;
                if (ring <= 0) ring = g_strip_span_count;
                int rn = minimap_normalize_span((int)racer_span) % ring;
                int pn = remapped_span % ring;
                if (rn < 0) rn += ring;
                if (pn < 0) pn += ring;
                /* +ring before %ring keeps the intermediate non-negative so a dot
                 * near the start/finish seam isn't dropped by a negative modulo. */
                span_delta = (((ring / 2 - rn) + pn) % ring + ring) % ring - ring / 2;
            } else {
                span_delta = ((g_strip_span_count / 2 - (int)racer_span) + (int)player_span)
                             % g_strip_span_count - g_strip_span_count / 2;
            }
        } else {
            /* Branch-aware gate: compare branch-collapsed (normalized) spans,
             * matching the original which reads actor+0x82 for both player and
             * racer [CONFIRMED @ 0x43aefa/0x43af2c]. remapped_span is the
             * player's normalized span (already computed for centering);
             * minimap_normalize_span() collapses the racer's raw span the same
             * way. Without this, an opponent on a different branch has a
             * raw-span delta far beyond +/-144 and is culled (the reported
             * "can't see opponents on the other branch"). */
            int racer_norm = minimap_normalize_span((int)racer_span);
            span_delta = remapped_span - racer_norm;

            /* One-shot-per-second diagnostic when a racer is on a different
             * branch than the player (raw span differs from normalized). */
            if (r != actor_slot && (int)racer_span != racer_norm) {
                static int s_xbranch_log_ctr = 0;
                if ((s_xbranch_log_ctr++ % 60) == 0) {
                    TD5_LOG_I(LOG_TAG,
                        "minimap xbranch: r=%d raw=%d norm=%d player_norm=%d span_delta=%d shown=%d",
                        r, (int)racer_span, racer_norm, remapped_span, span_delta,
                        (span_delta > -0x91 && span_delta < 0x91));
                }
            }
        }

        /* Only show racers within +/-144 spans */
        if (span_delta > -0x91 && span_delta < 0x91) {
            float rwx = (float)actor_world_x(r) * kFP + offset_x;
            float rwz = (float)actor_world_z(r) * kFP + offset_z;

            float dmx = (rwx * cos_h + rwz * sin_h) * s_minimap_world_scale_x;
            float dmy = (rwz * cos_h - rwx * sin_h) * s_minimap_world_scale_y;

            float half_dot = s_minimap_dot_size * 0.5f;

            /* Hardware scissor clips dots that fall outside the minimap rect
             * at the rasterizer stage. Loose AABB reject skips dots fully
             * offscreen so we don't spend CPU building their quads. */
            float dot_x = mm_cx + dmx;
            float dot_y = mm_cy + dmy;
            if (dot_x + half_dot < s_minimap_x ||
                dot_x - half_dot > s_minimap_x + s_minimap_width ||
                dot_y + half_dot < s_minimap_y ||
                dot_y - half_dot > s_minimap_y + s_minimap_height) {
                continue;
            }

            /* Use scandots texture: 3 dots arranged horizontally in tpage5.
             * Confirmed Ghidra constants @ 0x45D724=8.5, 0x45D720=16.5 are
             * U-axis offsets: player at u=atlas_x+0.5, AI at +8.5, other at +16.5.
             * Pixel data: player(64,200)=red, AI(72,200)=blue, other(80,200)=teal. */
            /* [round TB item 4] cop chase: another racer that is a COP is a police mark (it is always chasing:
             * blinks red / blue). This pane's own car keeps its red dot. */
            if (r != actor_slot && g_td5.wanted_mode_enabled && td5_game_cop_chase_is_cop(r)) {
                hud_minimap_police_dot(dot_x, dot_y, 1);
                continue;
            }
            int dot_tex = s_minimap_scandots_tex_page ? s_minimap_scandots_tex_page : HUD_WHITE_TEX_PAGE;
            float dot_u0;
            if (r == actor_slot) {
                /* [PORT: N-way] THIS pane's own car is red — actor_slot is the
                 * view's player (was hardcoded to g_actor_slot_map[0], so panes
                 * 1..N drew their own car blue). */
                dot_u0 = s_minimap_dot_atlas_u;          /* col 0: player (red) */
            } else {
                /* [PORT: N-way] every OTHER racer is blue. This loop only draws
                 * racers (r < g_racer_count), so the legacy `r < 6 ? blue : teal`
                 * split wrongly painted racer slots 6..15 teal in a big field.
                 * Teal (col 2) is reserved for the traffic-dot loop below. */
                dot_u0 = s_minimap_dot_atlas_u + 8.5f;  /* col 1: other racer (blue) [@ 0x45D724] */
            }
            hud_build_quad(
                &map_quad,
                0, dot_tex,
                dot_x - half_dot, dot_y - half_dot,
                dot_x + half_dot, dot_y + half_dot,
                dot_u0, s_minimap_dot_atlas_v,
                dot_u0 + 7.0f,
                s_minimap_dot_atlas_v + 7.0f,
                0xFFFFFFFF,
                HUD_DEPTH
            );
            hud_submit_quad(&map_quad);
        }
    }

    /* Traffic actor dots [orig RenderTrackMinimapOverlay @ 0x0043A220 second
     * loop]. Orig walks the traffic pool (DAT_004ab304, stride 0x388) for
     * count DAT_004aaf00, drawing teal dots (col 2 = atlas_u + 16.5) using
     * the same world-to-minimap transform and ±144-span window as racers.
     * Port previously omitted this loop entirely, so traffic vehicles were
     * absent from the minimap. Traffic actors share the unified actor pool
     * at slots TD5_MAX_RACER_SLOTS..total-1; mesh==NULL is the "slot
     * inactive" indicator (matches the render path at td5_render.c:2185). */
    int total_actors = td5_game_get_total_actor_count();
    for (int t = g_traffic_slot_base; t < total_actors && t < TD5_MAX_TOTAL_ACTORS; t++) {
        if (!td5_render_get_vehicle_mesh(t))
            continue;
        /* [dynamic-traffic] despawned (parked) traffic has no minimap dot. */
        if (td5_ai_traffic_get_draw_alpha(t) == 0)
            continue;
        int16_t traffic_span = actor_span_index(t);
        int span_delta;
        if (g_track_is_circuit) {
            /* (23) [2026-06-14] Same branch-collapsed, ring-wrapped window as the
             * racer loop so cross-branch traffic dots aren't culled. */
            if (hud_minimap_branch_fix_on()) {
                int ring = g_td5.track_span_ring_length;
                if (ring <= 0) ring = g_strip_span_count;
                int tn = minimap_normalize_span((int)traffic_span) % ring;
                int pn = remapped_span % ring;
                if (tn < 0) tn += ring;
                if (pn < 0) pn += ring;
                span_delta = (((ring / 2 - tn) + pn) % ring + ring) % ring - ring / 2;
            } else {
                span_delta = ((g_strip_span_count / 2 - (int)traffic_span) + (int)player_span)
                             % g_strip_span_count - g_strip_span_count / 2;
            }
        } else {
            /* Same branch-collapsed gate as the racer loop above so traffic on
             * a different branch than the player isn't culled by the raw-span
             * delta. [INFERRED — the original's traffic loop shares the racer
             * loop's +/-144 window; the +0x82 normalize matches the racer path
             * at 0x43af2c.] Main-road traffic (raw==norm) is unaffected. */
            span_delta = remapped_span - minimap_normalize_span((int)traffic_span);
        }
        if (span_delta > -0x91 && span_delta < 0x91) {
            float twx = (float)actor_world_x(t) * kFP + offset_x;
            float twz = (float)actor_world_z(t) * kFP + offset_z;
            float dmx = (twx * cos_h + twz * sin_h) * s_minimap_world_scale_x;
            float dmy = (twz * cos_h - twx * sin_h) * s_minimap_world_scale_y;
            float half_dot = s_minimap_dot_size * 0.5f;
            float dot_x = mm_cx + dmx;
            float dot_y = mm_cy + dmy;
            if (dot_x + half_dot < s_minimap_x ||
                dot_x - half_dot > s_minimap_x + s_minimap_width ||
                dot_y + half_dot < s_minimap_y ||
                dot_y - half_dot > s_minimap_y + s_minimap_height) {
                continue;
            }
            /* [round TB item 4] a police car: blinks red / blue while it chases a car, dark blue otherwise
             * (patrol, roadblock car), the free-roam map's mark. Ordinary traffic stays teal. */
            if (td5_ai_actor_is_cop(t)) {
                hud_minimap_police_dot(dot_x, dot_y, td5_ai_cop_target(t) >= 0);
                if ((s_cop_dot_log++ % 300) == 0)
                    TD5_LOG_I(LOG_TAG, "minimap police dot: slot=%d %s at (%.0f,%.0f) pane slot %d",
                              t, td5_ai_cop_target(t) >= 0 ? "pursuing" : "patrol", dot_x, dot_y, actor_slot);
                continue;
            }
            int dot_tex = s_minimap_scandots_tex_page ? s_minimap_scandots_tex_page : HUD_WHITE_TEX_PAGE;
            float dot_u0 = s_minimap_dot_atlas_u + 16.5f;  /* col 2: teal — orig "other" colour */
            hud_build_quad(
                &map_quad,
                0, dot_tex,
                dot_x - half_dot, dot_y - half_dot,
                dot_x + half_dot, dot_y + half_dot,
                dot_u0, s_minimap_dot_atlas_v,
                dot_u0 + 7.0f,
                s_minimap_dot_atlas_v + 7.0f,
                0xFFFFFFFF,
                HUD_DEPTH
            );
            hud_submit_quad(&map_quad);
        }
    }

    /* (per-frame minimap summary suppressed — see minimap_render log for changes) */
}

/* ========================================================================
 * InitializeMinimapLayout (0x43B0A0)
 *
 * Computes minimap bounds, allocates quad buffers, loads sprite assets,
 * and builds the track segment route table.
 * ======================================================================== */

void td5_hud_init_minimap_layout(void)
{
    /* Compute minimap dimensions from scale factors */
    s_minimap_width  = s_scale_x * 115.0f;   /* [user 2026-06-13] +15% minimap */
    s_minimap_height = s_scale_y * 115.0f;
    s_minimap_dot_size = s_scale_x * 7.0f;

    /* Allocate minimap quad buffer */
    s_minimap_quad_buf = (uint8_t *)td5_game_heap_alloc(TD5_HUD_MINIMAP_BUF_SIZE);

    /* Position: bottom-left corner */
    s_minimap_x = s_scale_x * 8.0f;
    s_minimap_y = g_render_height_f - s_minimap_height - s_scale_y * 8.0f;

    /* World-to-minimap scale */
    s_minimap_world_scale_x = s_scale_x * (1.0f / 1024.0f);
    s_minimap_world_scale_y = s_scale_y * (1.0f / 1024.0f);
    s_minimap_tile_width = s_minimap_width;
    s_minimap_tile_height = s_minimap_height;

    /* Load scandots sprite (racer dot markers) */
    TD5_AtlasEntry *scandots = td5_asset_find_atlas_entry(NULL, "scandots");
    float dot_u = (float)scandots->atlas_x + 0.5f;
    float dot_v = (float)scandots->atlas_y + 0.5f;
    float dot_v_stride = 7.0f;

    /* Store for use in td5_hud_render_minimap per-frame dot draws */
    s_minimap_scandots_tex_page  = scandots->texture_page;
    s_minimap_dot_atlas_u        = dot_u;
    s_minimap_dot_atlas_v        = dot_v;
    s_minimap_dot_atlas_vstride  = dot_v_stride;
    TD5_LOG_I(LOG_TAG, "minimap_init: scandots tex_page=%d u=%.1f v=%.1f vstride=%.1f",
              s_minimap_scandots_tex_page, dot_u, dot_v, dot_v_stride);

    /* Build racer dot quads (up to racer_count) */
    uint8_t *dot_buf = s_minimap_quad_buf + 0x51F0;
    for (int r = 0; r < g_racer_count && r < 12; r++) {
        float row_v;
        if (r == g_actor_slot_map[0]) {
            row_v = dot_v; /* player: row 0 */
        } else if (r < 6) {
            row_v = dot_v + dot_v_stride; /* AI: row 1 */
        } else {
            row_v = dot_v + dot_v_stride * 2.0f; /* other: row 2 */
        }

        hud_build_quad(
            dot_buf + r * TD5_HUD_GLYPH_QUAD_SIZE,
            0, scandots->texture_page,
            0.0f, 0.0f, 0.0f, 0.0f,
            dot_u, row_v,
            dot_u + dot_v_stride, row_v + dot_v_stride,
            0xFFFFFFFF, HUD_DEPTH3
        );
    }

    /* Load semicol sprite (track segment connector dots) */
    TD5_AtlasEntry *semicol = td5_asset_find_atlas_entry(NULL, "semicol");
    float sc_u = (float)(semicol->atlas_x + 9);
    float sc_v = (float)(semicol->atlas_y + 1);

    /* Build track connector dot quads (0x30 segment dots) */
    for (int i = 0; i < 3; i++) { /* 3 segment dot types */
        int off = 0x5080 + i * TD5_HUD_GLYPH_QUAD_SIZE;
        if (off + TD5_HUD_GLYPH_QUAD_SIZE <= TD5_HUD_MINIMAP_BUF_SIZE) {
            hud_build_quad(
                s_minimap_quad_buf + off,
                0, semicol->texture_page,
                0.0f, 0.0f, 0.0f, 0.0f,
                sc_u, sc_v, sc_u, sc_v,
                0xFFFFFFFF, HUD_DEPTH4
            );
        }
    }

    /* Load scanback sprite (background tile) */
    TD5_AtlasEntry *scanback = td5_asset_find_atlas_entry(NULL, "scanback");
    float bg_u0 = (float)scanback->atlas_x + 0.5f;
    float bg_v0 = (float)scanback->atlas_y + 0.5f;
    float bg_u1 = (float)(scanback->atlas_x + scanback->width) - 0.5f;
    float bg_v1 = (float)(scanback->atlas_y + scanback->height) - 0.5f;

    TD5_LOG_I(LOG_TAG, "minimap_init: scanback tex_page=%d u0=%.1f v0=%.1f u1=%.1f v1=%.1f",
              scanback->texture_page, bg_u0, bg_v0, bg_u1, bg_v1);

    /* Build 4x4 grid of background tiles. The minimap draws in absolute screen
     * coords (it does not use the render projection center), so we bake the
     * minimap screen center into each tile quad directly. */
    float tile_w = s_minimap_tile_width * 0.25f;
    float tile_h = s_minimap_tile_height * 0.25f;
    float mm_cx = s_minimap_width * 0.5f + s_minimap_x;
    float mm_cy = s_minimap_height * 0.5f + s_minimap_y;

    for (uint32_t t = 0; t < 16; t++) {
        int col = (int)(t & 3);
        int row = (int)(t / 4);

        float tx0 = mm_cx + ((float)col * 0.25f - 0.5f) * s_minimap_tile_width;
        float ty0 = mm_cy + ((float)row * 0.25f - 0.5f) * s_minimap_tile_height;

        int off = 0x4500 + (int)t * TD5_HUD_GLYPH_QUAD_SIZE;
        if (off + TD5_HUD_GLYPH_QUAD_SIZE <= TD5_HUD_MINIMAP_BUF_SIZE) {
            /* Grid tile diffuse: 0x40FFFFFF gives ~25% vertex alpha which,
             * combined with the scanback texture's 0x80 alpha (slot-4 loader),
             * produces a final fragment alpha of 0x20 (~12%) — well below
             * TRANSLUCENT_LINEAR's 0x80 alpha_ref but fine for the
             * TRANSLUCENT_POINT preset (alpha_ref=1) the grid render path
             * uses. Result: ~12% screen-space blend, visible but see-through.
             * Original literal @ 0x0043b250 was 0xFFFFFFFF, but the td5re
             * pipeline clips that to 0x80 via the texture alpha — tuning
             * vertex alpha down here is the cleanest way to reach the
             * subjective "minimap should be more transparent" target. */
            hud_build_quad(
                s_minimap_quad_buf + off,
                0, scanback->texture_page,
                tx0, ty0,
                tx0 + tile_w, ty0 + tile_h,
                bg_u0, bg_v0, bg_u1, bg_v1,
                0x40FFFFFF, HUD_DEPTH4
            );
        }
    }

    /* Build route segment table from track strip data */
    int seg_count = 0;
    int seg_start_val = 0;

    if (g_strip_total_segments > 0) {
        uint8_t *span_base = (uint8_t *)g_strip_span_base;

        for (int s = 0; s < g_strip_total_segments; s++) {
            /* Leave room for the final-segment write + the appended branch rows
             * (defensive; only triggers on tracks with > ~MINIMAP_SEG_MAX/2
             * junctions, far beyond any current TD6 track). */
            if (seg_count >= MINIMAP_SEG_MAX / 2 - 1) break;
            /* Test the CURRENT span's type. Original tests span N at counter N:
             * g_trackStripRecords[N*0x18] [CONFIRMED @ 0x43b6c1]. The prior
             * (s+1)*24 indexing made every segment END land one span short
             * (and read one span PAST the array on the final iteration),
             * truncating the minimap road/branch line at each segment end. */
            uint8_t span_type = span_base[s * 24];

            if (span_type == 0x08) {
                /* Segment end */
                s_minimap_seg_start[seg_count] = (int16_t)seg_start_val;
                s_minimap_seg_end[seg_count]   = (int16_t)s;
                s_minimap_seg_branch[seg_count] = -1;
                seg_start_val = s + 1;
                seg_count++;
            } else if (span_type == 0x0B) {
                /* Branch connector */
                s_minimap_seg_start[seg_count] = (int16_t)seg_start_val;
                s_minimap_seg_end[seg_count]   = (int16_t)(s - 1);
                /* Branch LINK = field +8 of the segment's OPENING span (span
                 * at the prior 0x08), i.e. seg_start_val-1. Original reads
                 * *(short*)(records + local_80 - 0x10) with local_80 =
                 * seg_start_val*0x18  =>  span (seg_start_val-1) record +8
                 * [CONFIRMED @ 0x43b6f4]. Guard the first-segment underflow
                 * (no 0x08 precedes the first 0x0B on shipped tracks). */
                int16_t link = (seg_start_val > 0)
                    ? *(int16_t *)(span_base + (seg_start_val - 1) * 24 + 8)
                    : (int16_t)-1;
                s_minimap_seg_branch[seg_count] = link;
                seg_start_val = s;
                seg_count++;
            }
        }
    }

    /* Final segment */
    s_minimap_seg_start[seg_count] = (int16_t)seg_start_val;
    s_minimap_seg_end[seg_count]   = (int16_t)(g_strip_span_count - 2);
    s_minimap_seg_branch[seg_count] = -1;
    s_minimap_seg_primary_end = seg_count + 1;
    s_minimap_seg_branch_start = s_minimap_seg_primary_end;

    /* Append branch-mirror rows [CONFIRMED @ 0x43B770-0x43B798 in
     * InitializeMinimapLayout]. For each primary row K with seg_branch[K] != -1:
     *   seg_start[new]  = br                   = seg_branch[K]
     *   seg_end[new]    = br + primary_length  = br + (seg_end[K] - seg_start[K])
     *   seg_branch[new] = seg_start[K]         (back-link to parent primary)
     * The primary row K's seg_end is NOT overwritten. */
    int branch_write = s_minimap_seg_primary_end;
    for (int i = 0; i < s_minimap_seg_primary_end; i++) {
        if (branch_write >= MINIMAP_SEG_MAX) break;   /* never overflow the table */
        if (s_minimap_seg_branch[i] != (int16_t)-1) {
            int16_t br    = s_minimap_seg_branch[i];
            int16_t plen  = s_minimap_seg_end[i] - s_minimap_seg_start[i];
            s_minimap_seg_start[branch_write]  = br;
            s_minimap_seg_end[branch_write]    = br + plen;
            s_minimap_seg_branch[branch_write] = s_minimap_seg_start[i];
            branch_write++;
        }
    }
    s_minimap_seg_primary_end = branch_write;

    /* [ROUND 1030 C item 22] Re-measure a generated track's branch rows from the
     * strip (see hud_minimap_varlen_forks_on). Its corridors keep the type-9 ..
     * type-10 layout in [ring, total) and the type-10 span's +8 is the main span
     * the corridor rejoins, so each mirror row's guessed end (fork + main length)
     * is replaced by the corridor's real end and the rejoin is kept per row. */
    s_minimap_varlen = 0;
    for (int bi = 0; bi < MINIMAP_SEG_MAX; bi++) s_minimap_seg_merge[bi] = -1;
    if (g_active_td6_level == 0 && hud_minimap_varlen_forks_on() &&
        td5_trackgen_is_generated_slot(g_td5.track_index) && g_strip_span_base &&
        s_minimap_seg_branch_start < s_minimap_seg_primary_end) {
        const uint8_t *sb3 = (const uint8_t *)g_strip_span_base;
        const int total = g_strip_span_count, ring = g_td5.track_span_ring_length;
        int fixed = 0;
        for (int bi = s_minimap_seg_branch_start; bi < s_minimap_seg_primary_end; bi++) {
            const int bs = s_minimap_seg_start[bi];
            int j = bs, link;
            if (ring <= 0 || bs < ring || bs >= total) continue;
            while (j < total && sb3[j * 24] != 10) j++;
            if (j >= total) continue;
            link = *(const int16_t *)(sb3 + j * 24 + 8);
            TD5_LOG_I(LOG_TAG, "minimap_init: varlen fork row %d: fork %d corridor [%d..%d] "
                      "(mirror said ..%d) rejoins %d (mirror said %d)",
                      bi, (int)s_minimap_seg_branch[bi], bs, j, (int)s_minimap_seg_end[bi], link,
                      (int)s_minimap_seg_branch[bi] + ((int)s_minimap_seg_end[bi] - bs));
            s_minimap_seg_end[bi]   = (int16_t)j;
            s_minimap_seg_merge[bi] = (int16_t)((link >= 0 && link < ring) ? link : -1);
            fixed++;
        }
        s_minimap_varlen = fixed > 0;
    }

    /* [task#10 2026-06-12] TD6 branch corridors. The TD5 mirror logic above does
     * NOT model TD6 branches: they are not same-length parallels of the main road
     * but explicit type-9 SENTINEL_START .. type-10 SENTINEL_END corridors living
     * in the [ring, total) branch region, each carrying its own origin+vertices
     * (drawn at its own world position). The type-8 fork's branch link is in
     * +0x08 (link_next), which the type-0x08 segment-end path above discards, so
     * the appended mirror rows are garbage for TD6. DISCARD them and append one
     * row per real corridor (start..end run) instead. The branch-corridor draw
     * (P2P + circuit) then renders each run; the window AABB cull keeps only the
     * corridors near the player, so a branch shows as you approach its fork —
     * matching the original TD6 minimap which draws the branch pieces. */
    /* Also run for CUSTOM branched tracks (td5_trackgen.py): they are not TD6
     * (g_active_td6_level == 0) but use the same explicit type-9..type-10
     * branch-corridor layout in [ring, total), with NO type-0x0B connector — so
     * the TD5 mirror append above produced NOTHING for them either.
     *
     * [regression fix 2026-06-26] The previous gate `total > ring` ALSO matched
     * shipped TD5 fork tracks: their branch spans live past the ring too, but
     * they encode forks as type-0x08/0x0B mirror pairs (type-9/10 are ordinary
     * branch GEOMETRY span codes here, NOT sentinels — Ghidra: the original
     * build @0x43b6af tests ONLY 0x08/0x0B, has no 0x09/0x0A logic, and never
     * collapses the appended mirror rows). Entering this block for them scanned
     * [ring,total) for type-9, rebuilt the SAME branches as corridor rows with
     * seg_branch=-1, and reset s_minimap_seg_primary_end — destroying the
     * back-links the branch-remap (RenderTrackMinimapOverlay @0x43a30c) needs.
     * On a branch the remap then computed `span += -1 - seg_start` = garbage,
     * start_span jumped far from the player, and NO road geometry drew while the
     * world-positioned racer/traffic dots still showed (user-reported).
     *
     * Correct discriminator: run only when the faithful TD5 mirror append
     * produced NO rows (s_minimap_seg_branch_start == s_minimap_seg_primary_end
     * — true for TD6 type-08 forks and bare-corridor trackgen tracks), or for
     * TD6 levels (whose type-08 mirror rows, if any, are garbage). Shipped TD5
     * fork tracks emit type-0x0B -> real mirror rows -> this block is skipped
     * and their faithful rows survive. */
    if ((g_active_td6_level > 0 ||
         s_minimap_seg_branch_start == s_minimap_seg_primary_end) &&
        g_strip_span_base &&
        g_strip_span_count > g_td5.track_span_ring_length) {
        uint8_t *sb2 = (uint8_t *)g_strip_span_base;
        int total = g_strip_span_count;
        int ring  = g_td5.track_span_ring_length;
        int i2 = (ring > 0 && ring < total) ? ring : 0;
        int bw = s_minimap_seg_branch_start;     /* overwrite the mirror rows */
        while (i2 < total && bw < MINIMAP_SEG_MAX) {
            if (sb2[i2 * 24] == 9) {             /* SENTINEL_START */
                int j = i2 + 1;
                while (j < total && sb2[j * 24] != 10) j++;   /* walk to SENTINEL_END */
                int cend = (j < total) ? j : (total - 1);
                s_minimap_seg_start[bw]  = (int16_t)i2;
                s_minimap_seg_end[bw]    = (int16_t)cend;
                s_minimap_seg_branch[bw] = (int16_t)-1;
                bw++;
                i2 = cend + 1;
            } else {
                i2++;
            }
        }
        s_minimap_seg_primary_end = bw;
        TD5_LOG_I(LOG_TAG, "minimap_init: TD6 corridors appended=%d (ring=%d total=%d)",
                  bw - (int)s_minimap_seg_branch_start, ring, total);
    } else if (s_minimap_seg_branch_start < s_minimap_seg_primary_end) {
        /* Faithful TD5 fork track: type-0x0B mirror rows kept (corridor block
         * skipped) so the branch-remap back-links survive. [regression fix] */
        TD5_LOG_I(LOG_TAG, "minimap_init: TD5 mirror rows kept=%d (ring=%d total=%d)",
                  (int)(s_minimap_seg_primary_end - s_minimap_seg_branch_start),
                  g_td5.track_span_ring_length, g_strip_span_count);
    }

    TD5_LOG_I(LOG_TAG, "minimap_init: seg_table primaries=%d branches_appended=%d total_spans=%d",
              (int)s_minimap_seg_branch_start,
              (int)(s_minimap_seg_primary_end - s_minimap_seg_branch_start),
              g_strip_span_count);
}

/* ========================================================================
 * InitializePauseMenuOverlayLayout (0x43B7C0)
 *
 * Builds the pause menu overlay: background panel, selection highlight,
 * slider bars, option row backgrounds, and text glyphs.
 *
 * [CONFIRMED @ 0x0043B7C0] — Ghidra-verified: orig clamps param_1<8 (port:
 * page_index<TD5_HUD_PAUSE_MAX_PAGES). String table at &PTR_s_PAUSED_004744B8
 * + param_1*0xC (port: g_pause_page_strings[page_index]). Half-width
 * computation: orig reads (&g_pauseOverlayLanguageWidthTable)[param_1] then
 * multiplies by 0.5f (port: g_pause_page_sizes[page_index] * 0.5f).
 *
 * BLACKBOX panel: orig uses x=[-half_w..+half_w], y=[-56..56] (orig
 * local_84=-half_w, local_78=+half_w, local_68=-56.0, local_70=56.0). Port
 * lines 3209-3213 match: PAUSE_ADD(-s_pause_half_width, -56.0f,
 * s_pause_half_width, 56.0f, ...). UV taps single-texel via blackbox_e
 * atlas_x/y + 0.5f.
 *
 * SELBOX highlight: orig x=[1-half_w..half_w-1], y=[-1..15] initial then
 * dynamic per cursor row (orig DAT_0045d75c row stride =16, base row=3=
 * CONTINUE for default cursor placement). Port lines 3221-3236 match
 * sel_x0/sel_x1 (1-half_w, half_w-1), selbox_base_y=-33 + 3*16 = init_y.
 *
 * BLACKBAR/SLIDER 3-row loop: orig walks 3 rows with row_y = row*16, dark
 * trough x=[half_w-131..half_w-1] y=[row_y-29..row_y-21], slider fill bar
 * x=[half_w-130..(dynamic)] y=[row_y-28..row_y-22]. Port lines 3244-3263
 * match (bar_x0/bar_x1 differ by 1 for the slider extent — same orig).
 *
 * PAUSETXT glyph emission: orig walks string_offset 0..0x2F step 8 (12
 * strings × 2 ints), reads alignment word at +4, dispatches alignment==2
 * → centered (compute total_w from per-char widths via PTR_DAT_004660C8
 * lookup table, glyph_w = char_w*2/3, +2 inter-glyph gap), else
 * left-aligned at x = 4 - half_w. Per glyph: UV at (ch&0xF)*16+0.5,
 * (ch>>4)*16+0.5, glyph_w-1 width, 16px height. Port lines 3271-3306
 * match exactly (g_pause_glyph_widths[ch]*2/3, +2 spacing,
 * (ch & 0x0F)*16, (ch >> 4)*16).
 *
 * [ARCH-DIVERGENCE: BuildSpriteQuadTemplate (centered-coord D3D3 scratch
 *  ring) → hud_build_quad (pixel-space D3D11 buffer); cx/cy screen-center
 *  offset applied explicitly in port] — orig emits coords centered around
 *  screen origin (consumed by BuildSpriteQuadTemplate which adds screen
 *  center internally); port adds g_render_width_f*0.5 / g_render_height_f
 *  *0.5 to every PAUSE_ADD coordinate inline. Same observable geometry.
 *  Documented at port lines 3192-3193. L5 promotion sweep 2026-05-21.
 * ======================================================================== */

void td5_hud_init_pause_menu(int page_index)
{
    if (page_index >= TD5_HUD_PAUSE_MAX_PAGES) {
        page_index = 0;
    }

    /* Select page string table */
    s_pause_menu_strings = g_pause_page_strings[page_index];

    /* Compute page-dependent half-width */
    float page_size = (float)g_pause_page_sizes[page_index];
    s_pause_half_width = page_size * 0.5f;
    s_pause_quad_count = 0;
    memset(s_pause_quad_buf, 0, sizeof(s_pause_quad_buf));

    /* The original uses centered coords (origin = screen center).
     * Our pipeline uses pixel-space coords, so offset all positions by
     * the screen center so the panel appears in the middle of the screen. */
    float cx, cy;
    hud_screen_center(&cx, &cy);

    /* [HUD high-DPI 2026-06-14] Scale every panel/selbox/slider/text offset by
     * the uniform screen scale so the whole pause overlay grows with the window
     * (the speedo/minimap already do). ps==1.0 => byte-identical fixed layout.
     * The selbox/slider live-update (td5_hud_update_pause_overlay) and the TTF/
     * SDF text (td5_hud_draw_pause_overlay) read the SAME ps, so all parts stay
     * aligned; the menu is rebuilt every frame from the live centre so there is
     * no baked-vs-live drift on a dim/scale change. */
    float ps = hud_pause_scale();

    s_pause_page_index = page_index;

#define PAUSE_BUF(n) (s_pause_quad_buf + (n) * 0xB8)
#define PAUSE_ADD(x0, y0, x1, y1, u0, v0, u1, v1, page, col) \
    do { \
        if (s_pause_quad_count < TD5_HUD_PAUSE_MAX_QUADS) { \
            hud_build_quad(PAUSE_BUF(s_pause_quad_count), 0, (page), \
                           cx + (x0) * ps, cy + (y0) * ps, \
                           cx + (x1) * ps, cy + (y1) * ps, \
                           (u0), (v0), (u1), (v1), (col), HUD_DEPTH); \
            s_pause_quad_count++; \
        } \
    } while (0)

    /* Look up atlas entries for pause overlay textures (all on tpage12) */
    TD5_AtlasEntry *blackbox_e = td5_asset_find_atlas_entry(NULL, "BLACKBOX");
    TD5_AtlasEntry *selbox_e   = td5_asset_find_atlas_entry(NULL, "SELBOX");
    TD5_AtlasEntry *blackbar_e = td5_asset_find_atlas_entry(NULL, "BLACKBAR");
    TD5_AtlasEntry *slider_e   = td5_asset_find_atlas_entry(NULL, "SLIDER");

    /* BLACKBOX: dark semi-transparent panel. Original y was fixed ±56 (5 rows
     * below the PAUSED title). [PORT REWORK 2026-06-05 / S15] The reworked menu
     * has 6 rows (the bottom EXIT GAME row + its selbox reach ~+63), so the
     * panel bottom is grown to +68 to frame the extra row. Top stays -56 (the
     * title at -52 keeps a 4px margin). From binary 0x43B7C0: single-texel
     * sample. Texture alpha (A=128 after ARGB channel remap) provides
     * semi-transparency naturally. */
    /* [MP 2026-06-13] BACK TO LOBBY only exists in a multiplayer/network session.
     * [END RACE NOW GATING 2026-07-02] END RACE NOW only exists in a LOCAL
     * split-screen multiplayer session (num_human_players>1) — a plain
     * network-only race (1 local human) or single-player drop that row too
     * (see the build loop below), so the panel shrinks accordingly. */
    int local_mp = (g_td5.num_human_players > 1);
    int pause_mp = (g_td5.network_active || local_mp);
    /* [END RACE NOW DEV-ALWAYS 2026-07-20] DEV builds show END RACE NOW in every
     * race (single-player included) to cut a race short for replay/end-of-race
     * testing; RELEASE keeps it local-split-screen-MP only. Must match the
     * identical gate in the pause-menu row math in td5_game.c. */
#ifdef TD5RE_RELEASE
    int endrace_row = local_mp;
    int freecam_row = 0;   /* [FREE CAMERA] dev-only — never shown in RELEASE */
#else
    int endrace_row = 1;
    int freecam_row = 1;   /* [FREE CAMERA] dev builds always expose the row */
#endif
    if (td5_roam_active()) endrace_row = 0;   /* [GEO FREE ROAM F2-A] matches td5_game.c */
    {
        float bu = (float)blackbox_e->atlas_x + 0.5f;
        float bv = (float)blackbox_e->atlas_y + 0.5f;
        /* [RADIO 2026-06-30] +1 selectable row over the original (RADIO slider
         * at row 2). [END RACE NOW GATING 2026-07-02] END RACE NOW is now a
         * conditional 2nd extra row (local-MP only) instead of always present:
         * base (no END RACE NOW, no BACK TO LOBBY) = 84; +16 per extra row
         * present (END RACE NOW and/or BACK TO LOBBY). Reproduces the previous
         * fixed 100/116 for the two cases that existed before this gating
         * (single-player=84 now vs 100 before, since END RACE NOW no longer
         * shows there; MP unchanged at 116). */
        float panel_bottom = 84.0f + 16.0f * ((endrace_row ? 1 : 0) + (pause_mp ? 1 : 0) + (freecam_row ? 1 : 0));
        PAUSE_ADD(-s_pause_half_width, -56.0f,
                   s_pause_half_width,  panel_bottom,
                   bu, bv, bu, bv,
                   blackbox_e->texture_page, 0xFFFFFFFF);
    }

    /* SELBOX: grayscale highlight bar (256x16 atlas texture).
     * From binary: x0=1-half_w, x1=half_w-1. [PORT REWORK 2026-06-05 / S15]
     * Default cursor is now CONTINUE = row 2 (was row 3, before MUSIC removal).
     * This initial position is overwritten every frame by
     * td5_hud_update_pause_overlay(cursor,...). */
    s_pause_selbox_atlas = selbox_e;
    s_pause_sel_box = NULL;
    s_pause_selbox_base_y = -33.0f;  /* 0x0045D75C: selbox starts at row 1 (VIEW), not row 0 (PAUSED) */
    {
        float sel_x0 = 1.0f - s_pause_half_width;
        float sel_x1 = s_pause_half_width - 1.0f;
        s_pause_selbox_x0 = sel_x0;
        s_pause_selbox_x1 = sel_x1;
        s_pause_sel_box = (s_pause_quad_count < TD5_HUD_PAUSE_MAX_QUADS)
                          ? PAUSE_BUF(s_pause_quad_count) : NULL;
        float su0 = (float)selbox_e->atlas_x + 0.5f;
        float sv0 = (float)selbox_e->atlas_y + 0.5f;
        float su1 = su0 + 255.0f;
        float sv1 = sv0 + 15.0f;
        float init_y = s_pause_selbox_base_y + 3.0f * 16.0f;  /* default = CONTINUE (row 3) */
        PAUSE_ADD(sel_x0, init_y, sel_x1, init_y + 16.0f,
                  su0, sv0, su1, sv1,
                  selbox_e->texture_page, 0xFFFFFFFF);
    }

    /* BLACKBAR (trough) + SLIDER (fill bar) using atlas textures.
     * From binary: bar x=[half_w-131, half_w-1], row N y=[N*16-29, N*16-21]. */
    s_pause_slider_atlas = slider_e;
    s_pause_bar_x0 = s_pause_half_width - 130.0f;  /* 0x0045D73C */
    s_pause_bar_x1 = s_pause_half_width - 1.0f;

    /* [RADIO 2026-06-30] Three sliders: VIEW (row 0), SOUND (row 1),
     * RADIO (row 2, internet-radio volume). */
    for (int row = 0; row < 3; row++) {
        float row_y = (float)row * 16.0f;
        /* Dark background trough — single-texel BLACKBAR */
        float bbu = (float)blackbar_e->atlas_x + 0.5f;
        float bbv = (float)blackbar_e->atlas_y + 0.5f;
        PAUSE_ADD(s_pause_bar_x0, row_y - 29.0f,
                  s_pause_bar_x1,  row_y - 21.0f,
                  bbu, bbv, bbu, bbv,
                  blackbar_e->texture_page, 0xFFFFFFFF);
        /* Slider fill bar — SLIDER atlas texture (256x8) */
        s_pause_slider_ptrs[row] = (s_pause_quad_count < TD5_HUD_PAUSE_MAX_QUADS)
                                    ? PAUSE_BUF(s_pause_quad_count) : NULL;
        float slu0 = (float)slider_e->atlas_x + 0.5f;
        float slu1 = (float)slider_e->atlas_x + 0.5f;  /* zero-width initially, updated per frame */
        float slv  = (float)slider_e->atlas_y + 0.5f;
        PAUSE_ADD(s_pause_bar_x0, row_y - 28.0f,
                  s_pause_bar_x0, row_y - 22.0f,
                  slu0, slv, slu1, slv,
                  slider_e->texture_page, 0xFFFFFFFF);
    }

    /* Build text glyphs from PAUSETXT atlas */
    TD5_AtlasEntry *pausetxt = td5_asset_find_atlas_entry(NULL, "PAUSETXT");
    hud_log_atlas_status("PAUSETXT", pausetxt);

    float text_y = -52.0f;
    int string_offset = 0;

    /* VectorUI: record lines for crisp SDF rendering at draw time instead of
     * baking the bitmap PAUSETXT glyph quads. */
    int pause_vec = (g_td5.ini.vector_ui && td5_vui_pausefont_page() >= 0);
    s_pause_vui_line_count = 0;

    /* [REWORK 2026-06-05 / S15] The offset cap was 0x30 (6 string entries × 8B),
     * sized for the original PAUSED+5-row table. The reworked menu has 7 entries
     * (PAUSED + 6 rows), so EXIT GAME (entry 7, offset 0x30) was dropped. Raised
     * to 0x80 (16 entries, matching the s_pause_vui_lines[16] guard); the NULL
     * terminator (`if (str == NULL) break;`) is the real stop. */
    while (pausetxt && s_pause_menu_strings && string_offset < 0x80) {
        const char *str = s_pause_menu_strings[string_offset / 4];
        if (str == NULL) break;

        /* [MP 2026-06-13] Omit BACK TO LOBBY outside any multiplayer session (no
         * lobby). Skip WITHOUT advancing text_y so the rows below close the gap
         * and shift up. */
        if (!pause_mp && strcmp(str, "BACK TO LOBBY") == 0) {
            string_offset += 8;
            continue;
        }

        /* [END RACE NOW GATING 2026-07-02] Omit END RACE NOW outside LOCAL
         * split-screen multiplayer (num_human_players>1) — force-finishing only
         * makes sense when there's more than one local racer sharing this pause
         * menu; single-player and plain network-only (1 local human) races drop
         * the row, same skip-without-advancing-y pattern as BACK TO LOBBY. */
        if (!endrace_row && strcmp(str, "END RACE NOW") == 0) {
            string_offset += 8;
            continue;
        }

        /* [FREE CAMERA 2026-08-04] Dev-only free-roam row — omit in RELEASE
         * (same skip-without-advancing-y pattern as the gated rows above). */
        if (!freecam_row && strcmp(str, "FREE CAMERA") == 0) {
            string_offset += 8;
            continue;
        }

        /* Alignment is the pointer slot right after the string. Read it as an
         * ARRAY ELEMENT, not raw base+offset+4 bytes: the old `+4` assumed 4-byte
         * pointers and on the x64 build read the (zero) high half of a pointer, so
         * every row came back alignment 0 = left-justified (the align-2 rows
         * CONTINUE/RESTART/QUIT/EXIT stopped centring). string_offset/4 indexes the
         * string element; +1 is its alignment; both scale with sizeof(ptr). */
        int alignment = (int)(intptr_t)s_pause_menu_strings[string_offset / 4 + 1];
        /* [I18N] Translate AFTER the English-keyed gating strcmps above. The
         * PAUSETXT bitmap atlas + pause SDF font are ASCII-only, so pause-menu
         * catalog entries deliberately avoid accents ("SALIR AL MENU"). */
        {
            /* [GEO FREE ROAM F2-A] the QUIT TO MENU row leaves free roam */
            const int roam_quit = td5_roam_active() && strcmp(str, "QUIT TO MENU") == 0;
            str = td5_tr(str);
            if (roam_quit) str = "LEAVE FREE ROAM";
        }
        int len = (int)strlen(str);

        if (pause_vec) {
            if (s_pause_vui_line_count < 16) {
                PauseTextLine *L = &s_pause_vui_lines[s_pause_vui_line_count++];
                L->y = text_y;  L->alignment = alignment;
                strncpy(L->s, str, sizeof(L->s) - 1);
                L->s[sizeof(L->s) - 1] = '\0';
            }
            text_y += 16.0f;
            string_offset += 8;
            if (string_offset > 0x7F) break;  /* [S15] was 0x2F (6 entries); see while-cap note above */
            continue;
        }

        float start_x;
        if (alignment == 2) {
            float total_w = 0.0f;
            for (int c = 0; c < len; c++) {
                uint8_t ch = (uint8_t)str[c];
                int glyph_w = (g_pause_glyph_widths[ch] * 2) / 3;
                total_w += (float)(glyph_w + 2);
            }
            start_x = -(total_w * 0.5f);
        } else {
            start_x = 4.0f - s_pause_half_width;
        }

        float cursor_x = start_x;
        /* Glyph UVs are absolute pixel coords in the 256x256 texture page —
         * the character code itself encodes the cell position (0x43BDB0).
         * Do NOT add atlas_x/atlas_y offset. */
        for (int c = 0; c < len; c++) {
            uint8_t ch = (uint8_t)str[c];
            int glyph_w = (g_pause_glyph_widths[ch] * 2) / 3;
            float glyph_u = (float)(ch & 0x0F) * 16.0f + 0.5f;
            float glyph_v = (float)(ch >> 4) * 16.0f + 0.5f;
            PAUSE_ADD(cursor_x + 0.5f, text_y + 0.5f,
                      cursor_x + (float)(glyph_w - 1) + 0.5f, text_y + 16.0f,
                      glyph_u, glyph_v,
                      glyph_u + (float)(glyph_w - 1), glyph_v + 16.0f,
                      pausetxt->texture_page, 0xFFFFFFFF);
            cursor_x += (float)(glyph_w + 2);
        }

        text_y += 16.0f;
        string_offset += 8;
        if (string_offset > 0x7F) break;  /* [S15] was 0x2F (6 entries); see while-cap note above */
    }
#undef PAUSE_ADD
#undef PAUSE_BUF

    TD5_LOG_I(LOG_TAG,
              "pause menu: page=%d items=%d quads=%d half_w=%.0f "
              "pausetxt_atlas=(%d,%d) selbox_base_y=%.0f",
              page_index, string_offset / 8, s_pause_quad_count,
              s_pause_half_width,
              pausetxt ? pausetxt->atlas_x : -1,
              pausetxt ? pausetxt->atlas_y : -1,
              s_pause_selbox_base_y);
}

/* ========================================================================
 * Module lifecycle
 * ======================================================================== */

int td5_hud_init(void)
{
    s_scale_x = 1.0f;
    s_scale_y = 1.0f;
    s_view_count = 1;
    s_cur_view = 0;
    s_queued_glyph_count = 0;

    s_hud_prim_storage = NULL;
    s_minimap_quad_buf = NULL;
    s_glyph_table = NULL;
    s_text_quad_buf = NULL;

    memset(s_wrong_way_counter, 0, sizeof(s_wrong_way_counter));
    memset(s_prev_span_pos, 0, sizeof(s_prev_span_pos));
    memset(s_indicator_state, 0, sizeof(s_indicator_state));

    s_radial_pulse_progress = -1.0f;

    TD5_LOG_I("hud", "HUD module initialized");
    return 1;
}

void td5_hud_shutdown(void)
{
    /* Resources are freed by the game heap reset; no individual frees needed. */
    s_hud_prim_storage = NULL;
    s_minimap_quad_buf = NULL;
    s_glyph_table = NULL;
    s_text_quad_buf = NULL;

    TD5_LOG_I("hud", "HUD module shut down");
}

void td5_hud_render(void)
{
    /* Entry point called from the main render frame.
     * Delegates to td5_hud_render_overlays with normalized 30 Hz frame dt. */
    td5_hud_render_overlays(g_td5.normalized_frame_dt);
}

/* ========================================================================
 * Race End Fade — Directional screen wipe (0x43E750 SetClipBounds)
 *
 * Renders black bars that close in from opposite screen edges.
 * progress: 0.0 = no coverage, 255.0 = full screen black.
 * direction: 0 = horizontal (left/right), 1 = vertical (top/bottom).
 * Drawn via the flat (textureless) opaque path — see the FOLIAGE-AA OPACITY
 * FIX note in the body for why it must NOT use a textured OPAQUE preset.
 *
 * [ARCH-DIVERGENCE: 0x0043E750 SetClipBounds is the orig projection
 *  clip-rect setter, NOT a fade renderer; L5 promotion sweep 2026-05-21]
 *  — Ghidra-verified: orig 0x0043E750 takes 4 floats (param_1..param_4),
 *  pairwise-mins them (`if (param_2 < param_1) param_1 = param_2;` etc.),
 *  and stores to globals at g_clipBoundsMinX/0x3c/0x40/0x44 (the projection
 *  clip rect used by later vertex transforms). This is the equivalent of
 *  td5_render_set_clip_rect (td5_render.c:5570) which casts to int and
 *  pushes to td5_plat_render_set_clip_rect (D3D11 scissor). The port's
 *  td5_hud_draw_race_fade is a separate function unrelated to 0x0043E750
 *  — it implements the directional-wipe FADEWHT bar render that the orig
 *  builds inside RenderRaceHudOverlays (0x4388A0, dispatched from the
 *  per-view tail at 0x4397.. as part of bit 0x80000000 handling). The
 *  0x0043E750 SetClipBounds entry point itself has no direct port analog;
 *  D3D11 backend writes scissor rects directly without staging them in
 *  global float fields.
 * ======================================================================== */

void td5_hud_draw_race_fade(float progress, int direction)
{
    if (progress <= 0.0f) return;

    float frac = progress / 255.0f;
    if (frac > 1.0f) frac = 1.0f;

    float sw = g_render_width_f;
    float sh = g_render_height_f;

    /* Two bars closing toward center. At frac=1.0 they each cover half
     * the screen, meeting in the middle for full black. */
    float bar_size;
    float x0a, y0a, x1a, y1a;  /* bar A */
    float x0b, y0b, x1b, y1b;  /* bar B */

    if (direction == 0) {
        /* Horizontal: bars from left and right edges */
        bar_size = sw * 0.5f * frac;
        x0a = 0.0f;      y0a = 0.0f;  x1a = bar_size;        y1a = sh;
        x0b = sw - bar_size; y0b = 0.0f;  x1b = sw;           y1b = sh;
    } else {
        /* Vertical: bars from top and bottom edges */
        bar_size = sh * 0.5f * frac;
        x0a = 0.0f; y0a = 0.0f;           x1a = sw; y1a = bar_size;
        x0b = 0.0f; y0b = sh - bar_size;  x1b = sw; y1b = sh;
    }

    /* Draw two opaque black bars via the flat (textureless) draw path.
     *
     * [FOLIAGE-AA OPACITY FIX 2026-07-10] These MUST use
     * td5_plat_render_draw_tris_flat, NOT the textured td5_plat_render_draw_tris
     * with TD5_PRESET_OPAQUE_LINEAR + FADEWHT. The textured/opaque path trips the
     * foliage-AA classifier (Backend_IsFoliageAA in d3d11_backend_pipeline.c):
     * that fires for any draw with alpha-test ON, blend OFF, and a bound texture
     * flagged has_alpha — which is exactly OPAQUE_LINEAR + the colour-keyed
     * FADEWHT atlas page. When it fires, Backend_ApplyStateCache OVERRIDES the
     * requested opaque blend with BLEND_SRCALPHA_INVSRC (+ the SampleFoliageAA
     * shader path, alphaRef=0.5), so the "opaque" black bars rendered ~50%
     * translucent — the race-end transition showed the scene through it (user
     * report 2026-07-10, "not finishing first"; the 2026-07-04 flush-reorder fix
     * addressed HUD text stamping over the bars but not the bars' own blend).
     * The flat path writes vertex colour directly through a 1x1 white texel with
     * BLEND_OPAQUE, alpha-test off, and bypasses the state cache entirely, so the
     * classifier never sees it and the bars are guaranteed opaque. No source
     * texture is needed (white texel * black vertex = black). */
    {
        TD5_D3DVertex verts[8];
        uint16_t indices[12] = { 0, 1, 2, 0, 2, 3,   4, 5, 6, 4, 6, 7 };

        /* Bar A */
        verts[0] = (TD5_D3DVertex){ x0a, y0a, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[1] = (TD5_D3DVertex){ x0a, y1a, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[2] = (TD5_D3DVertex){ x1a, y1a, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[3] = (TD5_D3DVertex){ x1a, y0a, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        /* Bar B */
        verts[4] = (TD5_D3DVertex){ x0b, y0b, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[5] = (TD5_D3DVertex){ x0b, y1b, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[6] = (TD5_D3DVertex){ x1b, y1b, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };
        verts[7] = (TD5_D3DVertex){ x1b, y0b, 0.0f, 1.0f, 0xFF000000, 0, 0.0f, 0.0f };

        td5_plat_render_draw_tris_flat(verts, 8, indices, 12);
    }
}

/* ============================================================
 * [CITATION-SWEEP 2026-05-21] Phase 1 audit-header refresh
 *
 * The following L3 Ghidra functions are ported (or folded) into
 * this file but were missed by build_confidence_map.py's
 * 2026-05-18 citation scan due to snake_case rename or
 * multi-line comment wraps. Listed here so the next confidence-
 * map run promotes them L3 -> L4 (cited without precision
 * keywords). Per-function audits remain a separate Phase 4 task.
 *
 * Source: re/analysis/l3_triage_2026-05-21.csv +
 *         re/analysis/phase1_manifest_assignment.csv
 *
 *   0x00414F40  RenderPositionerGlyphStrip  (density-match, verify in Phase 4)
 */


/* ============================================================
 * [ARCH-DIVERGENCE: HUD glyph strip render] Phase 5(a) class manifest (2026-05-21)
 *
 * Orig RenderPositionerGlyphStrip rasterizes 8x8 glyphs into a DDraw HUD
 * surface for the positioner/race-position overlay. Port uses the unified
 * glyph-strip atlas + fe_draw_text helper (td5_hud references
 * td5_frontend's font system). Source-port collapses the HUD-specific
 * glyph rasterizer into the shared font path.
 *
 *   0x00414F40  RenderPositionerGlyphStrip  [ARCH-DIVERGENCE: HudGlyph]
 */

/* ========================================================================
 * UpdateWantedDamageIndicator — cop-chase damage HUD (Tier 1 port 2026-05-24)
 *
 * Port of UpdateWantedDamageIndicator @ 0x0043d4e0 (420B).
 *
 * Orig behavior: per-actor render-time call that emits 2 translucent quads
 * for the active cop's damage state.
 *   - Outer frame quad: fixed white outline above the cop's roof.
 *   - Inner fill quad : height scales with remaining damage
 *     ((0x1000 - gWantedDamageStateTable[slot]) → emptier as cop takes hits).
 * Anchored at model-space (0, 120, 0) projected through the current render
 * transform (which the per-actor render path has just loaded).
 *
 * Port replaces the orig BuildSpriteQuadTemplate-into-scratch +
 * QueueTranslucentPrimitiveBatch sequence with direct screen-space billboard
 * emission via the existing td5_plat_render_draw_tris pipeline
 * (TRANSLUCENT_POINT preset — same pattern as brake/tracked-marker billboards).
 *
 * Gate (orig @ 0x0043d4f5):
 *   wanted_mode_enabled != 0 && slot == g_wantedDamageHudOverlayCount
 * Port mirrors via td5_game_is_wanted_mode() + matching slot index.
 *
 * [CONFIRMED @ 0x0043d4e0 + orig disassembly]:
 *   - Anchor (0, 120, 0)        — DAT_00474868
 *   - Frame fill 128.0 / 128.0  — DAT_0045d600 / shared with depth_z=128
 *   - Half-extent constant 0.5  — _g_halfFloatConstant @ 0x0045d5d0
 *   - Vertical stride 2.0       — _g_simTickBudgetCap @ 0x0045d650
 *   - Damage scale * 1/4096     — DAT_0045d698
 * ======================================================================== */

/* [FIX 2026-05-24 OVERSIGHT: wanted-mode-init; orig 0x004aaf68]
 * The previously-extern'd g_wanted_mode_enabled was a stale parallel
 * global from a 2026 stub-migration commit (cf0777f) that was never
 * written anywhere — it shadowed the real flag g_td5.wanted_mode_enabled
 * (set by ConfigureGameTypeFlags case 8 @ td5_frontend.c:2820, mirroring
 * orig 0x00410ED2). Today's Tier 1 UpdateWantedDamageIndicator port
 * (commit fa1e910) hooked into the dead global, leaving the damage HUD
 * permanently inert in cop chase. Route through the real flag here. */

/* Mirrors orig g_wantedDamageHudOverlayCount @ 0x004bf504 — selects the
 * single slot whose damage bar is displayed each frame.
 *
 * [FIX 2026-05-30 cop-chase] Previously hardcoded 0 (the player/cop slot),
 * but the player never takes ram damage, so the bar never appeared. The
 * orig sets this to the LAST-RAMMED SUSPECT (1..5) on first contact in
 * AwardWantedDamageScore @ 0x0043D690; the port tracks that slot in td5_ai.c
 * and exposes it here. Returns -1 when no suspect has been hit yet (gate
 * below rejects it, so no bar shows until the first ram). */
static int hud_wanted_active_slot(void) {
    return td5_ai_get_wanted_overlay_slot();
}

/* [COP-CHASE 2026-06-21] Solid / vertical-gradient / triangle screen-space
 * primitives for the vectorised cop-chase chase indicator. They bind the HUD 1x1
 * white page so the per-vertex diffuse IS the colour (no atlas sprite), and use
 * the projected billboard depth (sz/rhw) so they composite with the 3D scene
 * exactly like the DAMAGE/DAMAGEB1 sprites they replace. */
static void hud_solid_quad(float l, float t, float r, float b,
                           float sz, float rhw, uint32_t color) {
    TD5_D3DVertex q[4];
    q[0].screen_x=l; q[0].screen_y=t;  q[1].screen_x=l; q[1].screen_y=b;
    q[2].screen_x=r; q[2].screen_y=t;  q[3].screen_x=r; q[3].screen_y=b;
    for (int i=0;i<4;i++){ q[i].depth_z=sz; q[i].rhw=rhw; q[i].diffuse=color; q[i].specular=0; q[i].tex_u=0.0f; q[i].tex_v=0.0f; }
    uint16_t idx[6]={0,1,2,1,3,2};
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
    td5_plat_render_bind_texture(HUD_WHITE_TEX_PAGE);
    td5_plat_render_draw_tris(q,4,idx,6);
}
static void hud_grad_quad(float l, float t, float r, float b,
                          float sz, float rhw, uint32_t top, uint32_t bot) {
    TD5_D3DVertex q[4];
    q[0].screen_x=l; q[0].screen_y=t; q[0].diffuse=top;
    q[1].screen_x=l; q[1].screen_y=b; q[1].diffuse=bot;
    q[2].screen_x=r; q[2].screen_y=t; q[2].diffuse=top;
    q[3].screen_x=r; q[3].screen_y=b; q[3].diffuse=bot;
    for (int i=0;i<4;i++){ q[i].depth_z=sz; q[i].rhw=rhw; q[i].specular=0; q[i].tex_u=0.0f; q[i].tex_v=0.0f; }
    uint16_t idx[6]={0,1,2,1,3,2};
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
    td5_plat_render_bind_texture(HUD_WHITE_TEX_PAGE);
    td5_plat_render_draw_tris(q,4,idx,6);
}
static void hud_solid_tri(float x0,float y0,float x1,float y1,float x2,float y2,
                          float sz, float rhw, uint32_t color) {
    TD5_D3DVertex q[3];
    q[0].screen_x=x0; q[0].screen_y=y0;  q[1].screen_x=x1; q[1].screen_y=y1;  q[2].screen_x=x2; q[2].screen_y=y2;
    for (int i=0;i<3;i++){ q[i].depth_z=sz; q[i].rhw=rhw; q[i].diffuse=color; q[i].specular=0; q[i].tex_u=0.0f; q[i].tex_v=0.0f; }
    uint16_t idx[3]={0,1,2};
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
    td5_plat_render_bind_texture(HUD_WHITE_TEX_PAGE);
    td5_plat_render_draw_tris(q,3,idx,3);
}

/* [DMG BAR TOP-CENTRE 2026-07-02] Textured screen-space sibling of
 * hud_solid_quad: samples an atlas page with NORMALIZED UVs, diffuse white
 * (texture passthrough). Used by the pause-style damage bar below. */
static void hud_tex_quad(float l, float t, float r, float b,
                         float sz, float rhw, int page,
                         float u0, float v0, float u1, float v1) {
    TD5_D3DVertex q[4];
    q[0].screen_x=l; q[0].screen_y=t; q[0].tex_u=u0; q[0].tex_v=v0;
    q[1].screen_x=l; q[1].screen_y=b; q[1].tex_u=u0; q[1].tex_v=v1;
    q[2].screen_x=r; q[2].screen_y=t; q[2].tex_u=u1; q[2].tex_v=v0;
    q[3].screen_x=r; q[3].screen_y=b; q[3].tex_u=u1; q[3].tex_v=v1;
    for (int i=0;i<4;i++){ q[i].depth_z=sz; q[i].rhw=rhw; q[i].diffuse=0xFFFFFFFFu; q[i].specular=0; }
    uint16_t idx[6]={0,1,2,1,3,2};
    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
    td5_plat_render_bind_texture(page);
    td5_plat_render_draw_tris(q,4,idx,6);
}

/* [DMG BAR TOP-CENTRE 2026-07-02] Shared pane scale for the damage bar and the
 * top-centre shift (same 640-base clamp the bar has always used). */
static float hud_damage_bar_scale(const TD5_HudViewLayout *vl)
{
    float pane_w = vl->vp_int_right - vl->vp_int_left;
    if (pane_w < 2.0f) pane_w = g_render_width_f;
    float sc = pane_w / 640.0f;
    if (sc < 0.5f) sc = 0.5f; else if (sc > 2.0f) sc = 2.0f;
    return sc;
}

/* Y offset every top-centre HUD element adds while the damage bar owns the
 * pane's top-centre slot: bar top (12sc) + trough height (8sc) + clearance
 * (4sc). Keyed on the DAMAGE BAR toggle alone (not per-frame health validity)
 * so the elements never jump mid-race. Declared near the top of the file. */
static float hud_top_center_shift_y(int view_index)
{
    if (!td5_damage_bar_enabled()) return 0.0f;
    /* [REPLAY 2026-07-22] The bar is suppressed during a View Replay, so
     * top-centre HUD elements reclaim the space instead of dropping below it. */
    if (g_replay_mode) return 0.0f;
    if (view_index < 0 || view_index >= MAX_HUD_VIEWS) return 0.0f;
    return 24.0f * hud_damage_bar_scale(&s_view_layout[view_index]);
}

/* [CAR DAMAGE 2026-06-28 / DMG BAR TOP-CENTRE 2026-07-02] Player HUD car-health
 * bar, anchored TOP-CENTRE of the pane (user 2026-07-02; was top-left) and drawn
 * in the pause-menu slider style: single-texel BLACKBAR trough + SLIDER 256x8
 * gradient fill (blue -> red) whose width AND revealed UV extent scale with
 * health -- the exact mapping td5_hud_update_pause_overlay uses
 * (fill_x1 = x0 + frac*128, u1 = u0 + frac*255). Legacy solid-colour bar kept
 * as fallback when the atlas entries are missing. Inert when the DAMAGE BAR
 * toggle is off / the slot is uninitialized. */
static void hud_draw_player_damage_bar(int player_slot, int view_index)
{
    /* [CAR DAMAGE 2026-06-29] Gate on the DAMAGE BAR sub-toggle (Game Options),
     * not just the master CarDamage: with the bar off the wreck mechanic is also
     * disabled (see td5_damage_actor_knocked_out), so no bar should show. Global
     * toggle, drawn per pane -> every split-screen player gets the bar or none. */
    if (!td5_damage_bar_enabled()) return;
    if (g_replay_mode) return;   /* [REPLAY 2026-07-22] no health bar during View Replay */
    if (view_index < 0 || view_index >= MAX_HUD_VIEWS) return;
    float h = td5_damage_health01(player_slot);
    if (h < 0.0f) return;                      /* uninitialized this race */
    if (h > 1.0f) h = 1.0f;

    const TD5_HudViewLayout *vl = &s_view_layout[view_index];
    float pane_w = vl->vp_int_right - vl->vp_int_left;
    if (pane_w < 2.0f) pane_w = g_render_width_f;
    float sc = hud_damage_bar_scale(vl);

    float bw = pane_w * 0.20f;                 /* fill max width (128px @640 = pause slider) */
    float bh = 8.0f * sc;                      /* trough height (pause rows: 8px) */
    float bl = vl->center_x - bw * 0.5f;       /* [2026-07-02] top-CENTRE anchor  */
    float bt = vl->vp_int_top + 12.0f * sc;
    const float sz = 0.0f, rhw = 1.0f;

    /* Pause-slider atlas pieces (same keys td5_hud_init_pause_menu looks up). */
    TD5_AtlasEntry *trough_e = td5_asset_find_atlas_entry(NULL, "BLACKBAR");
    TD5_AtlasEntry *slider_e = td5_asset_find_atlas_entry(NULL, "SLIDER");

    /* [CAR DAMAGE 2026-06-29] One-shot per-pane diagnostic: rect vs pane bounds
     * plus the style path taken and the shift the other elements inherit. */
    {
        static int s_dbg_n = 0;
        if (s_dbg_n < MAX_HUD_VIEWS) {
            s_dbg_n++;
            TD5_LOG_I(LOG_TAG, "damage_bar v=%d slot=%d hp=%.2f rect=[%.0f,%.0f %.0fx%.0f] "
                      "style=%s shift=%.1f pane=[%.0f,%.0f -> %.0f,%.0f]",
                      view_index, player_slot, (double)h,
                      (double)bl, (double)bt, (double)bw, (double)bh,
                      (trough_e && slider_e) ? "pause-slider" : "solid-fallback",
                      (double)hud_top_center_shift_y(view_index),
                      (double)vl->vp_int_left, (double)vl->vp_int_top,
                      (double)vl->vp_int_right, (double)vl->vp_int_bottom);
        }
    }

    if (trough_e && slider_e) {
        /* Trough: single-texel BLACKBAR stretch, 1sc wider than the fill max
         * (the pause trough is 129px against its 128px fill). */
        int ttw = 256, tth = 256;
        td5_plat_render_get_texture_dims(trough_e->texture_page, &ttw, &tth);
        float bbu = ((float)trough_e->atlas_x + 0.5f) / (float)ttw;
        float bbv = ((float)trough_e->atlas_y + 0.5f) / (float)tth;
        hud_tex_quad(bl, bt, bl + bw + 1.0f * sc, bt + bh, sz, rhw,
                     trough_e->texture_page, bbu, bbv, bbu, bbv);

        /* Fill: SLIDER gradient revealed proportionally -- width = h*bw,
         * u1 = u0 + h*255 texels, inset 1px top/bottom like the pause rows. */
        float fw = bw * h;
        if (fw > 0.5f) {
            int stw = 256, sth = 256;
            td5_plat_render_get_texture_dims(slider_e->texture_page, &stw, &sth);
            float su0 = ((float)slider_e->atlas_x + 0.5f) / (float)stw;
            float su1 = ((float)slider_e->atlas_x + 0.5f + h * 255.0f) / (float)stw;
            float sv  = ((float)slider_e->atlas_y + 0.5f) / (float)sth;
            hud_tex_quad(bl, bt + 1.0f * sc, bl + fw, bt + bh - 1.0f * sc, sz, rhw,
                         slider_e->texture_page, su0, sv, su1, sv);
        }
        return;
    }

    /* Solid-colour fallback (BLACKBAR/SLIDER atlas missing): the legacy
     * green (full) -> yellow (half) -> red (wrecked) bar at the new anchor. */
    float ob = 2.0f * sc; if (ob < 1.5f) ob = 1.5f;
    int r, g; const int b = 0x22;
    if (h > 0.5f) { float t = (1.0f - h) * 2.0f; r = (int)(0x20 + t * (0xE0 - 0x20)); g = 0xD0; }
    else          { float t = (0.5f - h) * 2.0f; r = 0xE0; g = (int)(0xD0 - t * (0xD0 - 0x20)); }
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    if (g < 0) g = 0;
    if (g > 255) g = 255;
    uint32_t fill = td5_argb8(0xFFu, (uint32_t)r, (uint32_t)g, (uint32_t)b);

    hud_solid_quad(bl - ob, bt - ob, bl + bw + ob, bt + bh + ob, sz, rhw, 0xFF000000u); /* border */
    hud_solid_quad(bl, bt, bl + bw, bt + bh, sz, rhw, 0xC0202020u);                      /* track  */
    float fw = bw * h;
    if (fw > 0.5f)
        hud_solid_quad(bl, bt, bl + fw, bt + bh, sz, rhw, fill);                         /* fill   */
}

/* [CAR DAMAGE 2026-06-29 split-screen fix] Draw every pane's car-health bar from
 * the FULL-SCREEN HUD overlay pass. Mirrors td5_hud_draw_battle_wrecks /
 * td5_hud_draw_laneassist_indicator: loop the live views, resolve each pane's
 * OWN actor via g_actor_slot_map[v] (NOT the raw viewport index, which is why the
 * old per-pane call mis-targeted health), and position from s_view_layout[v].
 * MUST run after the per-viewport 3D loop has reset the D3D viewport+clip to
 * full-screen, so the screen-space bar quads map correctly into every pane
 * instead of being clipped to one offset viewport. A single full-screen race is
 * one iteration (v=0) -> byte-identical to the old single-player draw. */
/* [round H HH] Pane geometry for the self-gated overlays of other modules (td5_police_draw_hud): the live pane
 * count, and pane v's pixel rect. 0 when v is not a live pane. */
int td5_hud_pane_count(void)
{
    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;
    return views;
}

int td5_hud_pane_rect(int v, float *x0, float *y0, float *w, float *h)
{
    const TD5_HudViewLayout *vl;
    if (v < 0 || v >= td5_hud_pane_count()) return 0;
    vl = &s_view_layout[v];
    *x0 = vl->vp_int_left;
    *y0 = vl->vp_int_top;
    *w  = vl->vp_int_right - vl->vp_int_left;
    *h  = vl->vp_int_bottom - vl->vp_int_top;
    if (*w < 2.0f || *h < 2.0f) { *x0 = 0.0f; *y0 = 0.0f; *w = g_render_width_f; *h = g_render_height_f; }
    return 1;
}

void td5_hud_draw_damage_bars(void)
{
    if (!td5_damage_bar_enabled()) return;
    if (g_replay_mode) return;   /* [REPLAY 2026-07-22] no health bar during View Replay */
    int views = s_view_count;
    if (views < 1) views = 1;
    if (views > MAX_HUD_VIEWS) views = MAX_HUD_VIEWS;

    for (int v = 0; v < views; v++) {
        int slot = g_actor_slot_map[v];
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) continue;
        hud_draw_player_damage_bar(slot, v);   /* slot -> health, v -> pane layout */
    }
}

void td5_hud_update_wanted_damage_indicator(int actor_slot)
{
    /* Gate matches orig 0x0043d4f5:
     *   if (wanted_mode_enabled != 0 && slot == g_wantedDamageHudOverlayCount) */
    if (!g_td5.wanted_mode_enabled) return;
    /* [TRAFFIC GATE DRIFT 2026-08-20] Racer slots only (g_traffic_slot_base),
     * not the stale TD5_MAX_RACER_SLOTS — see td5_game_cop_chase_is_suspect. */
    if (actor_slot < 0 || actor_slot >= g_traffic_slot_base) return;

    /* [COP CHASE ARROW-ON-HIT 2026-06-27] Only show the indicator for a short
     * window after a crash into THIS suspect. g_wanted_hit_tick[slot] is stamped
     * by td5_ai_wanted_cop_hit on every material cop<->suspect collision; outside
     * the window the arrow is hidden so it no longer hovers over every suspect at
     * once. Window 0 (TD5RE_COPCHASE_ARROW_TICKS=0) disables the gate. */
    {
        int win = td5_copchase_arrow_window_ticks();
        if (win > 0) {
            int dt = g_td5.simulation_tick_counter - g_wanted_hit_tick[actor_slot];
            if (dt < 0 || dt > win) return;     /* not freshly rammed -> hidden */
        }
    }

    if (td5_copchase_multi_bar_enabled()) {
        /* [COP CHASE STATUS BARS 2026-06-25] Draw the bust-progress indicator over
         * EVERY live suspect at once (not just the last-rammed slot), and HIDE it the
         * moment that suspect is arrested — the big centre "ARRESTED" splash and the
         * frozen car convey the bust from then on. */
        if (!td5_game_cop_chase_is_suspect(actor_slot)) return;
        if (g_wanted_damage_state[actor_slot] <= 0) return;   /* arrested -> gone */
    } else {
        if (actor_slot != hud_wanted_active_slot()) return;   /* faithful single bar */
    }

    /* Project model anchor (0, 120, 0) through the current render
     * transform — same hook the orig uses (WritePointToCurrent
     * RenderTransform @ 0x0042e4f0 from DAT_00474868). Then perspective-
     * project to screen space exactly like the brake/tracked-marker
     * billboards. */
    float sx, sy, sz, rhw;
    if (!td5_render_transform_and_project(0.0f, 120.0f, 0.0f,
                                          &sx, &sy, &sz, &rhw)) {
        /* Anchor behind near plane — nothing to draw this frame. */
        return;
    }

    /* Pulse-w base = (0x1000 - damage) * (1/4096) — orig at 0x0043d637:
     *   fVar3 = (0x1000 - gWantedDamageStateTable[slot]) * fVar2 * fVar1
     *           * _DAT_0045d698
     * where fVar1 = view_height * 1/4096 and fVar2 = fVar1 * digit_step.
     * Port uses fixed pixel constants for the bar size (screen-space
     * billboard floats above the car). The remaining-damage scalar is the
     * fraction we use to scale the inner fill height. */
    int16_t  dmg     = g_wanted_damage_state[actor_slot];
    if (dmg < 0)    dmg = 0;
    if (dmg > 0x1000) dmg = 0x1000;
    float    health  = (float)dmg * (1.0f / 4096.0f);             /* 1.0 = full */
    float    damage_frac = 1.0f - health;                          /* 0.0 = full */
    if (damage_frac < 0.0f) damage_frac = 0.0f;
    if (damage_frac > 1.0f) damage_frac = 1.0f;

    /* [FIX 2026-05-30 cop-chase, orig UpdateWantedDamageIndicator 0x0043D4E0]
     * Faithful sprite geometry. The orig draws a TEXTURED square frame (DAMAGE
     * sprite, side fVar2) with a narrow VERTICAL fill strip (DAMAGEB1 sprite)
     * that drains top-down as the suspect takes damage — NOT the previous port's
     * wide horizontal green->red solid rect. Both quads use a white (texture-
     * passthrough) diffuse; the sprite art carries the color. The orig uses a
     * FIXED screen size (it does not perspective-scale the quad), positioned at
     * the projected (0,120,0) anchor.
     *
     * Size: orig fVar1 = S*0.0015625 (= S/640), fVar2 = fVar1*16, where S
     * (0x004aaf08) is the ACTIVE DISPLAY WIDTH in px — written by
     * InitializeRaceSession @ 0x0042B4AD from the selected display mode
     * (CONFIRMED 2026-05-31). So the bar scales linearly with resolution: at
     * 640px fVar2=16, at 1280px fVar2=32, etc. The previous port hardcoded 16
     * (640 only), so the bar read too small at higher resolutions. */
    /* [COP CHASE STATUS BARS 2026-06-25] Shrink the indicator with camera distance,
     * matched to the MP name labels (NEAR_D/FAR_D), but readable to 2x the label
     * cutoff. `depth` is the view-space distance (1/rhw, world units) from the anchor
     * projected above. Faithful single-bar mode keeps the original FIXED size. */
    float dscale = 1.0f;
    if (td5_copchase_multi_bar_enabled()) {
        const float NEAR_D = 6000.0f, FAR_D = 22000.0f, CUT_D = 30000.0f;
        float depth = (rhw > 1e-6f) ? (1.0f / rhw) : (CUT_D * 2.0f + 1.0f);
        if (depth > CUT_D * 2.0f) return;            /* visible 2x as far as labels */
        float t = (depth - NEAR_D) / (FAR_D - NEAR_D);
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        dscale = 1.0f - 0.65f * t;                   /* 1.0 near -> 0.35 floor far */
    }
    const float FV1 = g_render_width_f * (1.0f / 640.0f) * dscale;  /* orig fVar1 = S/640 */
    /* Original sizes: fVar2 = fVar1*16 (frame side); DAMAGEB1 needle = fVar1*4.
     * [USER DIVERGENCE 2026-06-01: 3x upscale per user — bigger damage indicator
     * over the suspect cars. fVar2 -> fVar1*48, needle -> fVar1*12 (keeps 4:1).] */
    const float FV2 = FV1 * 48.0f;                          /* frame side (px) — 3x orig */
    const float fill_w = FV1 * 12.0f;                       /* DAMAGEB1 needle width — 3x orig */

    /* [COP-CHASE INDICATOR 2026-06-21] Faithful vector recreation of the original
     * chase indicator (orig UpdateWantedDamageIndicator @ 0x0043D4E0): a cyan
     * down-ARROW hovering above the suspect, with a red→green BUST-PROGRESS bar
     * pinned to its RIGHT side. The bar FILLS top-down as you ram the suspect —
     * full bar = arrest — it is NOT a draining health bar. (Original: DAMAGE = the
     * 32×32 cyan arrow sprite, DAMAGEB1 = the 4×32 red→green bar fill.) Drawn as
     * crisp solid-colour geometry from the 1×1 white page so it stays sharp at any
     * resolution. TD5RE_COPCHASE_VECTOR=0 falls back to the real sprites below. */
    if (td5_hud_copchase_vector_enabled()) {
        /* Real DOWN-ARROW (a vertical shaft + a wider arrowhead, NOT a bare
         * triangle), cyan with a blue outline, floating above the suspect and
         * pointing down at it. */
        const float aw = FV2, ah = FV2;
        const float cx    = sx;                     /* arrow centre x */
        const float top_y = sy - ah * 1.6f;         /* shaft top */
        const float mid_y = top_y + ah * 0.52f;     /* shaft → head transition */
        const float tip_y = top_y + ah;             /* arrow tip (points down at car) */
        const float sh_w  = aw * 0.30f;             /* shaft width */
        const float hd_w  = aw;                     /* arrowhead width */
        const uint32_t cyan = 0xFF91FEFDu;          /* ~(145,254,253) light-blue fill */
        const uint32_t blue = 0xFF6478FFu;          /* periwinkle-blue outline        */
        float ob = FV1 * 3.0f; if (ob < 1.5f) ob = 1.5f;

        /* Blue outline (slightly larger) — shaft rect + head triangle. */
        hud_solid_quad(cx - sh_w*0.5f - ob, top_y - ob, cx + sh_w*0.5f + ob, mid_y + ob, sz, rhw, blue);
        hud_solid_tri (cx - hd_w*0.5f - ob, mid_y - ob, cx + hd_w*0.5f + ob, mid_y - ob, cx, tip_y + ob*1.5f, sz, rhw, blue);
        /* Cyan fill — shaft rect + head triangle. */
        hud_solid_quad(cx - sh_w*0.5f, top_y, cx + sh_w*0.5f, mid_y, sz, rhw, cyan);
        hud_solid_tri (cx - hd_w*0.5f, mid_y, cx + hd_w*0.5f, mid_y, cx, tip_y, sz, rhw, cyan);

        /* Bust-progress bar pinned to the RIGHT of the arrow, same height. It FILLS
         * FROM THE BOTTOM UP as you ram the suspect (full = arrest): green at the
         * bottom → red at the top, matching the original DAMAGEB1 sprite. */
        const float bar_l = cx + hd_w*0.5f + FV1 * 5.0f;
        const float bar_w = FV2 * 0.30f;
        const float bar_r = bar_l + bar_w;
        const float bar_t = top_y;
        const float bar_h = ah;
        hud_solid_quad(bar_l - ob, bar_t - ob, bar_r + ob, bar_t + bar_h + ob,
                       sz, rhw, 0xC0200000u);       /* dark backing for the empty meter */
        float fillh = bar_h * damage_frac;          /* damage_frac = bust progress (0→1) */
        if (fillh > 0.5f) {
            const uint32_t green = 0xFF00FF00u;     /* bottom (0,255,0) */
            uint8_t tr = (uint8_t)(251.0f * damage_frac);
            uint8_t tg = (uint8_t)(5.0f + 250.0f * (1.0f - damage_frac));
            uint32_t topc = 0xFF000000u | ((uint32_t)tr << 16) | ((uint32_t)tg << 8);
            float fill_top = bar_t + bar_h - fillh; /* grows UP from the bottom */
            hud_grad_quad(bar_l, fill_top, bar_r, bar_t + bar_h, sz, rhw, topc, green);
        }
        td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
        return;
    }

    /* Frame square: orig cx = anchorX - fVar2*0.5, cy = anchorY - (fVar2*0.5 +
     * fVar2) — centered on the projected anchor and lifted ~1.5*fVar2 above. */
    float frame_left   = sx - FV2 * 0.5f;
    float frame_top    = sy - (FV2 * 0.5f + FV2);
    float frame_right  = frame_left + FV2;
    float frame_bottom = frame_top  + FV2;

    /* [FIX 2026-05-24 damage-bar-atlas; orig 0x0043d4e0]
     * Orig InitializeWantedHudOverlays @ 0x0043d2d0 calls
     *   FindArchiveEntryByName(..., "DAMAGE")   -> 0x004beae0 frame quad
     *   FindArchiveEntryByName(..., "DAMAGEB1") -> 0x004bf448 fill  quad
     * (confirmed via Ghidra string refs s_DAMAGE_004748b8 + s_DAMAGEB1_004748ac;
     *  both keys present in re/assets/static/static.hed alongside DAMAGEB2).
     * The port samples a 1-pixel UV from each entry so the bound page just
     * needs to be the page that actually contains the sprite; using the
     * correct entries also makes the bar pick up the right tpage transparency
     * preset at bind time. */
    TD5_AtlasEntry *frame_atlas = td5_asset_find_atlas_entry(NULL, "DAMAGE");
    TD5_AtlasEntry *fill_atlas  = td5_asset_find_atlas_entry(NULL, "DAMAGEB1");
    int frame_page = frame_atlas ? frame_atlas->texture_page : -1;
    int fill_page  = fill_atlas  ? fill_atlas->texture_page  : -1;
    if (frame_page <= 0 || fill_page <= 0)
        return; /* atlas missing DAMAGE/DAMAGEB1 — silently skip */

    int frame_tw = 256, frame_th = 256;
    int fill_tw  = 256, fill_th  = 256;
    td5_plat_render_get_texture_dims(frame_page, &frame_tw, &frame_th);
    td5_plat_render_get_texture_dims(fill_page,  &fill_tw,  &fill_th);
    /* Full-sprite UVs (half-texel inset) — the orig draws the WHOLE DAMAGE /
     * DAMAGEB1 sprite, not a 1-pixel solid-color sample. */
    float frame_u0 = ((float)frame_atlas->atlas_x + 0.5f) / (float)frame_tw;
    float frame_v0 = ((float)frame_atlas->atlas_y + 0.5f) / (float)frame_th;
    float frame_u1 = ((float)(frame_atlas->atlas_x + frame_atlas->width)  - 0.5f) / (float)frame_tw;
    float frame_v1 = ((float)(frame_atlas->atlas_y + frame_atlas->height) - 0.5f) / (float)frame_th;
    float fill_u0  = ((float)fill_atlas->atlas_x  + 0.5f) / (float)fill_tw;
    float fill_v0  = ((float)fill_atlas->atlas_y  + 0.5f) / (float)fill_th;
    float fill_u1  = ((float)(fill_atlas->atlas_x + fill_atlas->width)  - 0.5f) / (float)fill_tw;
    float fill_v1  = ((float)(fill_atlas->atlas_y + fill_atlas->height) - 0.5f) / (float)fill_th;

    /* --- Quad 1: DAMAGE frame sprite (square, white = texture passthrough) --- */
    {
        TD5_D3DVertex q[4];
        q[0].screen_x = frame_left;  q[0].screen_y = frame_top;
        q[1].screen_x = frame_left;  q[1].screen_y = frame_bottom;
        q[2].screen_x = frame_right; q[2].screen_y = frame_top;
        q[3].screen_x = frame_right; q[3].screen_y = frame_bottom;
        q[0].tex_u = frame_u0; q[0].tex_v = frame_v0;
        q[1].tex_u = frame_u0; q[1].tex_v = frame_v1;
        q[2].tex_u = frame_u1; q[2].tex_v = frame_v0;
        q[3].tex_u = frame_u1; q[3].tex_v = frame_v1;
        for (int i = 0; i < 4; i++) {
            q[i].depth_z  = sz;
            q[i].rhw      = rhw;
            q[i].diffuse  = 0xFFFFFFFFu;   /* texture passthrough */
            q[i].specular = 0;
        }
        uint16_t idx[6] = { 0, 1, 2, 1, 3, 2 };
        td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
        td5_plat_render_bind_texture(frame_page);
        td5_plat_render_draw_tris(q, 4, idx, 6);
    }

    /* --- Quad 2: DAMAGEB1 fill needle (orig 0x4bf448) ---
     * [FIX 2026-06-01, re-decoded UpdateWantedDamageIndicator @ 0x0043D4E0]
     * The needle is a THIN vertical bar sitting at the frame's RIGHT EDGE
     * (x0 = frame_right, width = fVar1*4), draining from the TOP as health
     * drops — NOT centered inside the frame. So the frame + needle read as the
     * "damage indicator and arrow one near the other" the user expects.
     *   fVar3 (top inset) = fVar2 * (0x1000 - dmg)/0x1000  (= FV2 * damage_frac;
     *     orig literal fVar2*fVar1*(0x1000-dmg)/4096, identical at the 640 base)
     *   top = frame_top + fVar3 ; bottom = frame_bottom ; height = FV2 - fVar3 */
    {
        float fVar3 = FV2 * damage_frac;           /* top inset grows with damage */
        float fill_height = FV2 - fVar3;           /* = FV2 * health */
        if (fill_height > 0.5f) {
            float fl = frame_right;                /* immediately right of the frame */
            float fr = fl + fill_w;
            float ft = frame_top + fVar3;
            float fb = frame_bottom;

            TD5_D3DVertex q[4];
            q[0].screen_x = fl; q[0].screen_y = ft;
            q[1].screen_x = fl; q[1].screen_y = fb;
            q[2].screen_x = fr; q[2].screen_y = ft;
            q[3].screen_x = fr; q[3].screen_y = fb;
            q[0].tex_u = fill_u0; q[0].tex_v = fill_v0;
            q[1].tex_u = fill_u0; q[1].tex_v = fill_v1;
            q[2].tex_u = fill_u1; q[2].tex_v = fill_v0;
            q[3].tex_u = fill_u1; q[3].tex_v = fill_v1;
            for (int i = 0; i < 4; i++) {
                q[i].depth_z  = sz;
                q[i].rhw      = rhw;
                q[i].diffuse  = 0xFFFFFFFFu;   /* texture passthrough */
                q[i].specular = 0;
            }
            uint16_t idx[6] = { 0, 1, 2, 1, 3, 2 };
            td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_POINT);
            td5_plat_render_bind_texture(fill_page);
            td5_plat_render_draw_tris(q, 4, idx, 6);
        }
    }

    /* Restore opaque preset so it doesn't leak into the next per-actor
     * pass (mirrors brake_lights / tracked-marker tails). */
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
}
