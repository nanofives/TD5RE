/*
 * td5_fe_race.c -- frontend screens: race setup + post-race flow.
 *
 * Split out of td5_frontend.c (2026-06). Handlers: QuickRaceMenu[7],
 * CarSelection[20] (incl. the simultaneous-MP grid), TrackSelection[21],
 * PostRaceHighScore[23], RaceResults[24], PostRaceNameEntry[25],
 * CupFailed[26], CupWon[27]. Shared frontend state comes from
 * td5_frontend_internal.h; original binary addresses are noted in the
 * per-screen comments.
 */

#include "td5_frontend.h"
#include "td5_asset.h"
#include "td5_game.h"
#include "td5_input.h"
#include "td5_net.h"
#include "td5_platform.h"
#include "td5_render.h"
#include "td5_physics.h"   /* [PHYSICS 2026-06-26] td5_physics_set_dynamics — Quick Race ARCADE/SIM commit */
#include "td5_save.h"
#include "td5_sound.h"
#include "td5_hud.h"
#include "td5_track.h"
#include "td5_track_registry.h"  /* custom-track registry: selector bound + has-slot */
#include "td5_trackgen.h"        /* [R2 item 25] auto-track slot test + last seed */
#include "td5_trackgen_preview.h" /* AUTO TRACK STUDIO: background route preview */
#include "td5_trackgen_stream.h"  /* ...which must not overlap the scenery worker */
#include "td5_types.h"
#include "td5re.h"
#include "td5_snk_strings.h"
#include "td5_vectorui.h"
#include "td5_font.h"
#include "td5_i18n.h"   /* [I18N] TR() + TD5_TOUPPER (Latin-1 uppercase) */
#include "td5_config.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#define LOG_TAG "frontend"
#include "td5_color.h"
#include "td5_frontend_internal.h"
#include "td5_geo.h"
#include "td5_geo_route.h"  /* [F11b] the strip race built on demand (local multiplayer) */
#include "td5_roam_mode.h"   /* [GEO FREE ROAM F2-A] FREE ROAM car-select entry / launch */
#include "td5_roam_route.h"  /* [F11a] TD5_ROUTE_MAX_WP / TD5_ROUTE_SPRINT */
#include "td5_replay.h"            /* [round F FB] VIEW REPLAY of a city race */
#include "td5_roam_race.h"         /* [round F FB] the time-trial verdict under the results */
#include "td5_roam_handoff.h" /* [F11a] the GEOSPATIAL entry races in the city */
#include "td5_roam_ai.h"      /* [round F FB item 4] td5_roam_ai_max: up to 9 opponents in the city */
#include "td5_geo_buildings.h"

/* [CUP TRACK SELECT 2026-06-25] knob helper — defined just before
 * Screen_TrackSelection but used earlier in Screen_CarSelection. */
static int frontend_cup_track_select_on(void);

/* ====================================================================== *
 * [#6 / #11 2026-06-15] MP position-screen rework + profile management.
 *
 * Cross-file CONSUMERS (declared extern here; NOT defined in this file):
 *   - td5_input.c  : per-player rising-edge getters for the CHANGE CAMERA and
 *                    FRONT VIEW action buttons (keyboard + joystick). [select-vs-x
 *                    2026-06-24] Screen_MpPosition now reads the LAYOUT (X) and
 *                    empty-cell CONTENT (SELECT/START) pad buttons straight from
 *                    each player's per-player scan (td5_plat_input_device_nav), so
 *                    the two controls are distinct. The FRONT-VIEW getter is still
 *                    consumed for the keyboard REAR-VIEW / R3 content path; the
 *                    CHANGE-CAMERA getter is retained for other callers but is no
 *                    longer the layout driver here (it re-ORs the aggregated 0x40,
 *                    which would re-merge SELECT/START onto the layout).
 *                    Both return 1 exactly once per physical press for `player`.
 *   - td5_save.h   : the TD5_Profile store API (already in the header).
 *   - td5_frontend.c shared frontend state (s_mp_* / s_mp_missing_content /
 *                    mp_resolve_layout / mp_split_layouts) via the internal hdr.
 *
 * Cross-file RENDER hooks REQUIRED in td5_frontend.c (one line each — see the
 * REPORT): repoint the TD5_SCREEN_MP_POSITION render to frontend_mp_position_render2
 * and call frontend_mp_setup_profile_render() after frontend_mp_setup_render().
 * ====================================================================== */

/* [#6] Per-player rising-edge getters for the CHANGE CAMERA and FRONT VIEW action buttons:
 * td5_input_frontend_change_camera_pressed / _front_view_pressed (td5_input.c, declared in td5_input.h).
 * (The weak fallback stubs that stood here until td5_input.c exported them were removed in round I IB.) */

/* [#6] New, stable-pulse position-screen renderer (replaces the abrupt-sawtooth
 * frontend_mp_position_render in td5_frontend.c). Exported so the render switch
 * can call it; see the REPORT for the one-line td5_frontend.c change. */
void frontend_mp_position_render2(float sx, float sy);

/* [#11] Profile-management overlay renderer for the MP name/colour step.
 * Exported; td5_frontend.c calls it right after frontend_mp_setup_render(). Also
 * draws the [#4] "LEAVE? Y/N" confirm overlay (works with TD5RE_PROFILES off). */
void frontend_mp_setup_profile_render(float sx, float sy);

/* [#6] Grid cell that human player p occupies (s_mp_player_cell[p] when positions
 * are active, else identity). Exported so the MP CAR-SELECT grid render in
 * td5_frontend.c can place each player in THEIR chosen pane (see the REPORT for the
 * one-line render change). [#12] frontend_mp_flow_reset() clears the per-flow
 * "position picker already shown" latch so a NEW race re-offers the layout. */
int  frontend_mp_player_pane_cell(int p);
void frontend_mp_flow_reset(void);

/* [disconnect-modal 2026-06-21] Shared controller-disconnect modal for the MP
 * simultaneous-setup flow (name/colour, CHOOSE YOUR SCREEN picker, car-select).
 * Exported render: td5_frontend.c draws it on top of the MP setup + picker render
 * paths. Mirrors the in-race per-viewport reconnect modal. The matching update-
 * side freeze is frontend_mp_setup_disconnect_check (static, below). */
void frontend_mp_setup_disconnect_render(float sx, float sy);

/* Public small-font helpers (defined in td5_frontend.c; the only fe_draw_* the
 * linker exposes — fe_draw_quad/fe_draw_text/fe_draw_text_centered are static
 * there). Re-declared up here so the #6/#11 renderers below can use them; the
 * race-summary renderer further down re-declares the same prototypes locally. */
void  fe_draw_small_text(float x, float y, const char *text, uint32_t color, float sx, float sy);
float fe_measure_small_text(const char *text);

/* Centred small-font text (px in). Mirrors td5_frontend.c's static
 * mp_simul_small_centered, which we cannot link to. 4:3-locked glyph width =
 * min(sx,sy), matching fe_glyph_sx. */
static void mp_pos_small_centered(float cx_px, float y_px, const char *t,
                                  uint32_t col, float sx, float sy) {
    float gsx = (sx < sy) ? sx : sy;
    fe_draw_small_text(cx_px - fe_measure_small_text(t) * 0.5f * gsx, y_px, t, col, sx, sy);
}

/* [CHAOS CO-OP 2026-09-29] As above, condensed so it never exceeds max_w_px
 * SCREEN px. Same shrink floor as fe_fit_text_scale. Used for the mode-vote
 * disabled-row reason line, whose Spanish wording is longer than the button. */
static void mp_pos_small_centered_fit(float cx_px, float y_px, const char *t,
                                      uint32_t col, float sx, float sy, float max_w_px) {
    float dw = fe_measure_small_text(t);           /* design px */
    float s  = 1.0f;
    if (max_w_px > 0.0f && dw * fe_glyph_sx(sx, sy) > max_w_px) {
        s = max_w_px / (dw * fe_glyph_sx(sx, sy));
        if (s < 0.55f) s = 0.55f;
    }
    fe_draw_small_text(cx_px - dw * 0.5f * fe_glyph_sx(sx * s, sy * s), y_px, t,
                       col, sx * s, sy * s);
}

/* [#3 2026-06-16] MP per-player panel MAX-WIDTH cap. With few players the split
 * layout makes each pane very wide (2 players -> cols=2 -> 320 px each; the
 * "CHOOSE YOUR SCREEN" cells span 280 px). Cap each pane at the width it would
 * have in a 3x3 grid (canvas/3) and centre the resulting row in the canvas.
 *
 * EXACT FORMULA (canvas width W = 640, cols from mp_resolve_layout):
 *   pane_full = W / cols
 *   cap       = W / 3                       == 213.333 px   (the 3x3-equivalent)
 *   pane_w    = min(pane_full, cap)
 *   row_used  = cols * pane_w
 *   row_x0    = (W - row_used) / 2          (centres the row; +0 when uncapped)
 *   px[col]   = row_x0 + col * pane_w
 * Capping kicks in only when cols < 3 (1->213, 2->213; 3+ already <= cap so
 * pane_w is unchanged and row_x0 == 0, i.e. the >=3-player layouts are
 * untouched). Height is left at canvas/rows (only WIDTH is capped, per spec).
 *
 * Knob TD5RE_MP_PANEL_CAP (default on; "0" restores edge-to-edge full-width
 * panes). Cached once, logged once.
 *
 * SCOPE NOTE: this only governs the per-player panels RENDERED IN THIS FILE (the
 * position-picker cells + the profile/PROFILE-chip overlay). The main name/colour
 * setup panes and the simultaneous car-select panes are drawn in td5_frontend.c
 * (frontend_mp_setup_render / frontend_mp_simul_carsel_render); for the overlay to
 * sit on top of them they must adopt this identical formula. See the REPORT. */
static int mp_panel_cap_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_PANEL_CAP");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP per-player panel width cap (#3) %s (TD5RE_MP_PANEL_CAP=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

/* Capped pane width + centred row origin for `cols` columns across `canvas_w`.
 * Writes the per-pane width to *pane_w and the row's left edge (col 0) to *row_x0.
 * No-op (full width, x0=0) when the cap knob is off. */
static void mp_panel_capped(float canvas_w, int cols, float *pane_w, float *row_x0) {
    float full = canvas_w / (float)(cols < 1 ? 1 : cols);
    float w = full;
    if (mp_panel_cap_on()) {
        /* [layout 2026-06-19] Cap at HALF the canvas (was a third) so a 2-column grid
         * fills it edge-to-edge and only a 1-column grid is restrained — matches
         * frontend_mp_panel_capped in td5_frontend.c so the PROFILE chip + the
         * choose-your-screen grid line up with the (widened) setup/car-select panes. */
        float cap = canvas_w / 2.0f;
        if (w > cap) w = cap;
    }
    if (pane_w)  *pane_w  = w;
    if (row_x0)  *row_x0  = (canvas_w - (float)cols * w) * 0.5f;
}

/* [#6] Knob: TD5RE_MP_POSITIONS already gates the whole picker (mp_positions_enabled
 * in td5_frontend.c). This file reuses it; no separate knob added for #6. */
/* [#11] Knob: TD5RE_PROFILES (default ON; exactly "0" disables the profile panel
 * + the PROFILE button, reverting the name/colour step to NAME/COLOUR/OK only). */
/* [#3 2026-06-15] Exported (was file-static) so the idle nav-band layout in
 * frontend_mp_setup_render (td5_frontend.c) can widen the band to 4 slots
 * (NAME/COLOUR/PROFILE/OK) when profiles are enabled. Declared extern there. */
int mp_profiles_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_PROFILES");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP profile management (#11) %s (TD5RE_PROFILES=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

/* ---- file-local forward declarations (definitions in source order) ---- */
static int frontend_load_car_preview_surface(int car_index, int paint_index);
static int frontend_load_surface_keyed(const char *name, const char *archive, TD5_ColorKeyMode colorkey);
static int frontend_td5_car_cap_inclusive(void);
static int frontend_car_selectable(int i);
static int frontend_car_cycle_step(int cur, int delta, int lo, int hi);
static uint32_t td6_cursor_color(int col, int row);
static void frontend_color_panel_sync_index(void);
static int frontend_track_level_exists(int track_index);
static int frontend_track_is_cup_slot(int track_index);
static int frontend_track_excluded_from_selector(int track_index);
static void frontend_cycle_track(int delta, int track_min, int track_max);
static void frontend_load_selected_car_preview(void);
static void frontend_load_selected_track_preview(void);
static void frontend_apply_color_panel_layout(void);
static void frontend_set_color_panel(int open);
static int frontend_color_panel_mouse(void);
static int frontend_write_cup_data(void);
static void frontend_delete_cup_data(void);
static void frontend_quickrace_cycle_track(int delta);
static void frontend_quickrace_clamp_counts(void);
/* [CHAOS CO-OP 2026-09-29] promoted to td5_frontend_internal.h (td5_fe_chaos.c
 * reuses it for the CHAOS TEAMS per-device cursors). */
static void mp_simul_drop_handle(int *cache, int player, int n);
static void mp_simul_refresh_pane(int player);
static void mp_simul_free_all_panes(int n);
static void mp_simul_cycle_paint(int p, int step, int sfx);
static void frontend_mp_simul_carsel_init(void);
static void mp_simul_back_to_lobby(int n);
static void frontend_mp_simul_carsel_update(void);
static void mp_setup_name_append(int p, char c);
static void mp_setup_name_backspace(int p);
static int mp_repeat_fire(int p, uint32_t held, uint32_t edge, uint32_t now);
/* [MP GAME MODES 2026-06-22] */
static int  mp_game_modes_enabled(void);              /* env TD5RE_MP_GAME_MODES (default ON) */
void mp_mode_config_apply_defaults(int mode);  /* [CHUNK 6] non-static: called from td5_frontend.c hook */
void frontend_mp_mode_vote_render(float sx, float sy);   /* dispatched from td5_frontend.c */
void frontend_mp_mode_config_render(float sx, float sy);
static void frontend_mp_setup_init(void);
static void frontend_mp_setup_update(void);
static void frontend_mp_position_enter(void);   /* [#8] advance phase 0 -> position picker */
/* frontend_mp_setup_disconnect_check: declared in td5_frontend_internal.h
 * [CHAOS CO-OP 2026-09-29] (the CHAOS TEAMS board runs the same lost-pad freeze). */
static int frontend_track_is_circuit(int track_slot);
static void frontend_update_laps_button_visibility(int laps_btn_idx);
static void frontend_update_direction_button_visibility(int dir_btn_idx, int manage_label);
/* [round UE 2026-11-08] Mariano (Q3) hid the LAPS row in single-player time trial
 * (one lap forced). [round VA 2026-11-09] Mariano: "there's no lap configuration on
 * the latest version for circuits on time trials". The row is back: shown on
 * circuit tracks in time trial like in a single race, hidden on point-to-point,
 * and frontend_init_race_schedule commits it for game type 7 too. No mode hides
 * LAPS any more, so the old frontend_laps_row_mode_hidden() is gone. */
/* [CONSOLIDATION 2026-07-21] RACE OPTIONS entry (defined below, near the screen).
 * back_mode: RO_BACK_PARENT returns to the parent; RO_BACK_DRAG_OPPONENT re-enters
 * the SP-drag opponent car-select pass. */
enum { RO_BACK_PARENT = 0, RO_BACK_DRAG_OPPONENT };
static void raceopts_open(int parent_screen, int launch_after, int back_mode);
static int frontend_carsel_hold_enabled(void);   /* [#2/#7] TD5RE_CARSEL_HOLD gate (defined below) */
static int frontend_carsel_hold_repeat(void);    /* hold-to-scroll LEFT/RIGHT auto-repeat (defined below); reused by Quick Race */

/* [#2b/#10 2026-06-16] Cross-module hooks DEFINED in td5_frontend.c, declared in
 * td5_frontend_internal.h (2026-07-09, A9 refactor).
 *   s_postrace_td6_level       — >0 = the post-race table is a TD6 track; this
 *                                FSM sets it, the high-score overlay reads it.
 */

/* [round UB] Indices 12 / 13 held the Quick Race RANDOMIZE buttons. RANDOM is a
 * selector entry now; the two slots are still created (hidden, disabled) so
 * QR_BTN_PHYSICS (14) and QR_BTN_RACEOPTS (15) keep their indices. */
#define QR_BTN_RETIRED_12 12
#define QR_BTN_RETIRED_13 13

static int      s_mp_player_color_idx[TD5_MAX_HUMAN_PLAYERS]; /* palette cursor for TD6 colour cycling */

static uint32_t s_mp_rep_ms[TD5_MAX_HUMAN_PLAYERS];          /* colour-grid auto-repeat next-fire time */

static int  s_car_preview_overlay;      /* g_carSelectionPreviewFrameIndex            */

static int  s_car_roster_max;           /* max car index for current mode */

static int  s_car_roster_min;           /* min car index for current mode */

/* [MP COP CHASE 2026-06-24] Per-pane car roster for the simultaneous MP grid. In
 * cop chase each player's selectable cars depend on their chosen role: the COP
 * picks a POLICE car only (TD5 33-36 + TD6 cp1-4 46-49), suspects pick the full
 * civilian set (TD5 0-32 + TD6 37-75 + custom, no police). Every other MP mode keeps the full shared
 * roster, so these are only consulted when s_mp_simul_copchase is set. */
static int  s_mp_player_roster_min[TD5_MAX_HUMAN_PLAYERS];
static int  s_mp_player_roster_max[TD5_MAX_HUMAN_PLAYERS];
static int  s_mp_player_roster_cop[TD5_MAX_HUMAN_PLAYERS]; /* 1 = police-cars-only pane */
static int  s_mp_simul_copchase;        /* 1 = grid is a cop-chase race (per-role rosters) */

static int  s_p2_paint;

static int  s_p2_config;

static int  s_p2_transmission;

/* Dedicated PLAYER (pass-1) car storage for the drag-race 2-pass CarSelect.
 * The original keeps the player car in g_selectedCarIndex @0x0048f364 and never
 * overwrites it during the opponent pass (the user cycles a SEPARATE scratch
 * register). The port collapsed scratch + player slot into s_selected_car, so
 * the pass-2 navigation clobbered the player car -> both racers ended up with
 * the later (opponent) car. s_p1_car preserves the player's pass-1 choice across
 * the opponent pass. [CONFIRMED root cause @ 0x40dfc0 case-0/case-0x18, 0x40dac0] */
static int  s_p1_car;

static int  s_p1_paint;

static int  s_track_max;               /* max track index for current mode */

/* [AUTOTRACK R2 item 25] AUTO TRACK OPTIONS button index on the track-select
 * column, or -1 when the current pick is not the auto-generated slot. */
static int  s_trksel_auto_btn = -1;
/* [GEO GENERATOR 2026-10-07] GEOSPATIAL TRACK GENERATOR button index on the
 * track-select column. Unlike the STUDIO chip above this one is ALWAYS shown:
 * it is how a player builds a route from a real place in the first place, so
 * gating it on the current pick would hide the only way in. */
static int  s_trksel_geo_btn = -1;
/* [AUTOTRACK QUICKRACE 2026-09-06] AUTO TRACK STUDIO is now reachable from TWO
 * screens (Track Selection and Quick Race), so the studio can no longer hardcode
 * its way back to track-select. Whoever opens it records the parent here, and the
 * studio's return path + td5_frontend.c's parent_of() both read it. Defaults to
 * track-select so any path that forgets to set it behaves exactly as before. */
static int  s_at_parent_screen = TD5_SCREEN_TRACK_SELECTION;
/* Quick Race's own AUTO TRACK STUDIO chip. Unlike the track-select one this is
 * created unconditionally (so the QR_BTN_* indices above it never shift) and is
 * shown/hidden per frame by frontend_qr_refresh_auto_btn(). */
static int  s_qr_auto_btn = -1;
/* [ROUND 1026 L] Quick Race's GEOSPATIAL TRACK GENERATOR chip. Shares row 6 with
 * the STUDIO chip above -- they are mutually exclusive (one shows on the
 * AUTO-GENERATED entry, the other on the GEOSPATIAL entry) -- and, like it, is
 * created unconditionally and shown per pick by frontend_qr_refresh_auto_btn(). */
static int  s_qr_geo_btn = -1;
/* [ARCADE 2026-06-26] ARCADE/SIMULATION selector on Track Selection — APPENDED
 * as the highest button index so the load-bearing 0..8 rows stay put. -1 = not
 * created this entry. Non-static: the value render lives in td5_frontend.c
 * (frontend_render_track_selection_preview), which reads this via the extern in
 * td5_frontend_internal.h. */
int  s_trksel_dyn_btn  = -1;
/* [R3-3 2026-06-19] Previously-focused button on the Track-select screen, so case
 * 4 can tell a focus-CHANGE onto the Track selector (button 0) apart from an
 * explicit LEFT/RIGHT pressed while already on it. -2 = "fresh, treat the next
 * frame as an entry" (reset at screen init so a stale L/R bit can't cycle on the
 * first interactive frame); set to the live focus each interactive frame. */
static int  s_trksel_prev_focus = -2;

/* Race results state */
static int  s_results_button;           /* g_postRaceMenuButtonChoice */

static int  s_results_panel_slide_dir;   /* +1 = right (next), -1 = left (prev) */

/* View Race Data sentinel: when the user clicks "View Race Data" in state
 * 0x0F, we re-enter screen 24 via td5_frontend_set_screen — but state 0's
 * cup-fail early-route and state 3's table-skip gate both check
 * td5_game_slot_is_finished(0) / companion_2, which can be false if the
 * player DNF'd or quit early. Orig relied on actor.slot._808_4_ to detect
 * "race data exists", a field the port doesn't materialize. This flag is
 * set in the View Race Data dispatch and cleared after the state-3 gate
 * passes, forcing the table to display even on a partial race. */
static int  s_results_view_data_request;

/* [TD5RE HS-MP] Once-per-race latch for local split-screen multiplayer high-score
 * registration. Set at RaceResults state 0 when it's a genuine finish (not a VIEW
 * RESULTS re-view), consumed at state 0x0D — so re-viewing the results table never
 * re-inserts (double) records. */
static int  s_mp_hs_pending;

/* [FIX 2026-06-05 race-again-opponent-count] Snapshot the opponent count too,
 * so "Race Again" (and S15's pause-menu RESTART RACE, which reads this same
 * snapshot) reruns with the SAME field size instead of falling back to the
 * legacy 5-opponent default. Defaults to -1 = "no snapshot captured yet". */
static int  s_snap_num_ai_opponents = -1;

/* Post-race name entry state (Screen [25]) */
static int32_t s_post_race_score;       /* g_postRaceQualifyingScore: player's score for qualification */

/* [#2b 2026-06-16] When the post-race track is TD6 (s_postrace_td6_level > 0),
 * the score does NOT go into a TD5 NPC group — it goes into the genuine TD6
 * record store (td5_save). This caches the chosen score TYPE (0 TIME / 1 LAP)
 * between the case-0 qualification step and the case-4 insert. */
static int s_postrace_td6_score_type = 0;

/* [#2a 2026-06-16] View-Replay post-race result SNAPSHOT.
 *
 * "View Replay" (RaceResults state 0x10 case 1) re-enters the race via
 * g_td5.race_requested, which calls td5_game_init_race_session — and that RESETS
 * the live race results (s_results / s_slot_state: slot 0 becomes "not finished",
 * its finish time / top / avg zeroed). So after returning from the replay, the
 * post-race high-score NAME-ENTRY (Screen_PostRaceNameEntry case 0) read ZERO for
 * the player's achieved time and slot_is_finished == 0 -> never qualified ->
 * rendered an EMPTY high-score table that then fell through to the MAIN MENU
 * (the user-reported "empty frontend then main menu"). The replay also can't
 * be guaranteed to re-finish (an ESC-aborted replay leaves slot 0 unfinished).
 *
 * Fix (frontend-only; the race<->frontend transition lives in td5_game.c which is
 * out of scope): capture the genuine post-race qualifying data the moment a
 * replay is launched, and have NAME-ENTRY fall back to it when the live results
 * are no longer valid. s_pr_snap_valid latches a captured snapshot; it is cleared
 * once consumed by NAME-ENTRY and on a fresh real race so a later non-replay race
 * uses its own live data. Gated by TD5RE_REPLAY_QUIT_FLOW (default on). */
static int     s_pr_snap_valid    = 0;
static int     s_pr_snap_finished = 0;
/* [TD5RE HS-DNF] Was that pre-replay finish a GENUINE finish-line crossing? Captured
 * alongside s_pr_snap_finished because the replay re-init clears the slot state this
 * is derived from, and high-score eligibility needs the stricter test (a timed-out
 * P2P run also sets s_pr_snap_finished). */
static int     s_pr_snap_at_line  = 0;
static int32_t s_pr_snap_primary  = 0;   /* result primary metric (finish time)  */
static int32_t s_pr_snap_secondary= 0;   /* result secondary metric (points/lap) */
static int32_t s_pr_snap_best_lap = 0;
static int32_t s_pr_snap_top      = 0;
static int32_t s_pr_snap_avg      = 0;

/* [#2a] TD5RE_REPLAY_QUIT_FLOW gate (default on). When on, the post-race replay
 * preserves the qualifying result across the replay so QUIT routes through the
 * high-score / name-entry flow instead of an empty frontend -> main menu; "0"
 * reverts to the prior behaviour (replay wipes the result). Cached + logged once. */
static int replay_quit_flow_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_REPLAY_QUIT_FLOW");
        TD5_LOG_I(LOG_TAG, "post-race replay->quit flow (#2a) %s (TD5RE_REPLAY_QUIT_FLOW)",
                  v ? "ENABLED" : "disabled");
    }
    return v;
}

/* [#2a] Capture the genuine post-race qualifying data from the LIVE race results
 * (slot 0) just before a replay re-inits the race and wipes them. */
static void frontend_postrace_snapshot_capture(void) {
    s_pr_snap_finished  = td5_game_slot_is_finished(0);
    s_pr_snap_at_line   = td5_game_slot_finished_at_line(0);
    s_pr_snap_primary   = td5_game_get_result_primary(0);
    s_pr_snap_secondary = td5_game_get_result_secondary(0);
    s_pr_snap_best_lap  = td5_game_get_best_lap_time(0);
    s_pr_snap_top       = td5_game_get_result_top_speed(0);
    s_pr_snap_avg       = td5_game_get_result_avg_speed(0);
    s_pr_snap_valid     = 1;
    TD5_LOG_I(LOG_TAG, "PostRace snapshot captured for replay: finished=%d primary=%d "
              "secondary=%d best_lap=%d top=%d avg=%d",
              s_pr_snap_finished, (int)s_pr_snap_primary, (int)s_pr_snap_secondary,
              (int)s_pr_snap_best_lap, (int)s_pr_snap_top, (int)s_pr_snap_avg);
}

/* Snapshotted at NAME_ENTRY case 0 (race-end transition) so case 4 can
 * insert non-zero values even if the actor pool has been torn down by
 * the time we reach the insert step. Without these the inserted entry's
 * AVG/TOP kph columns show 0 (user-reported 2026-05-26). */
static int32_t s_post_race_top_speed;

static int32_t s_post_race_avg_speed;

/* [TD5RE HS-WIRE] COLLISIONS + AIR TIME snapshotted at NAME_ENTRY case 0, for the
 * same reason as the speeds above. These come from g_race_metrics, which survives
 * until the NEXT race init (td5_physics_reset_metrics) rather than actor teardown —
 * so the plain case-4 read was correct for a normal finish, but a View Replay
 * re-inits the race and DOES clear the metrics. On the replay -> quit -> name-entry
 * path the record was therefore stored with coll=0/air=0 while AVG/TOP survived via
 * the snapshot. Captured here so both columns match the race-results screen. */
static int32_t s_post_race_collisions;
static int32_t s_post_race_air_ticks;

static int  s_car_preview_change_loaded;  /* state-11 load-once guard (a missing
                                           * preview, e.g. a TD6 car with no carpic,
                                           * returns 0 — without this the slide
                                           * transition would re-load forever). */

static char s_post_race_name[32];

static int frontend_load_car_preview_surface(int car_index, int paint_index) {
    char entry[32];
    if (car_index < 0 || car_index >= td5_car_total_count() || !s_car_zip_paths[car_index])
        return 0;
    snprintf(entry, sizeof(entry), "CarPic%d.tga", paint_index & 3);
    /* Car preview PNGs have a blue (0,0,90) background — key it out so the
     * car silhouette floats over the CarSel background.
     * [CONFIRMED]: all carpic*.png in re/assets/cars have corners (0,0,90,255). */
    return frontend_load_surface_keyed(entry, s_car_zip_paths[car_index], TD5_COLORKEY_BLUE88);
}

/* Load a TGA/PNG into a surface slot with a caller-specified color key.
 * colorkey = TD5_COLORKEY_BLACK: keys near-black pixels (track previews)
 * colorkey = TD5_COLORKEY_BLUE88: keys (0,0,~90) blue pixels (car previews)
 * colorkey = TD5_COLORKEY_NONE: no keying (opaque blit) */
static int frontend_load_surface_keyed(const char *name, const char *archive, TD5_ColorKeyMode colorkey) {
    int existing_handle;

    const char *bare_name = name;
    const char *slash = strrchr(name, '/');
    if (slash) bare_name = slash + 1;
    slash = strrchr(bare_name, '\\');
    if (slash) bare_name = slash + 1;

    const char *real_archive = archive;
    if (strstr(archive, "FrontEnd.zip") || strstr(archive, "frontend.zip"))
        real_archive = "Front End/frontend.zip";

    existing_handle = frontend_find_surface_by_source(bare_name, real_archive);
    if (existing_handle > 0) return existing_handle;

    /* Try PNG from re/assets first */
    void *pixels = NULL;
    int w = 0, h = 0;
    char png_path[256];

    if (td5_asset_resolve_png_path(bare_name, real_archive, png_path, sizeof(png_path)))
        td5_asset_load_png_to_buffer(png_path, colorkey, &pixels, &w, &h);

    if (!pixels) {
        TD5_LOG_W(LOG_TAG, "LoadSurfaceKeyed failed: %s from %s ck=%d (no PNG found)", name, archive, (int)colorkey);
        return 0;
    }

    int slot = -1;
    for (int i = 0; i < FE_MAX_SURFACES; i++) {
        if (!s_surfaces[i].in_use) { slot = i; break; }
    }
    if (slot < 0) { free(pixels); return 0; }

    int page = FE_SURFACE_PAGE_BASE + slot;
    if (td5_plat_render_upload_texture(page, pixels, w, h, 2)) {
        s_surfaces[slot].in_use = 1;
        s_surfaces[slot].tex_page = page;
        s_surfaces[slot].width = w;
        s_surfaces[slot].height = h;
        strncpy(s_surfaces[slot].source_name, bare_name, sizeof(s_surfaces[slot].source_name) - 1);
        s_surfaces[slot].source_name[sizeof(s_surfaces[slot].source_name) - 1] = '\0';
        strncpy(s_surfaces[slot].source_archive, real_archive, sizeof(s_surfaces[slot].source_archive) - 1);
        s_surfaces[slot].source_archive[sizeof(s_surfaces[slot].source_archive) - 1] = '\0';
        strncpy(s_surfaces[slot].png_path, png_path, sizeof(s_surfaces[slot].png_path) - 1);
        s_surfaces[slot].png_path[sizeof(s_surfaces[slot].png_path) - 1] = '\0';
        free(pixels);
        TD5_LOG_I(LOG_TAG, "LoadSurfaceKeyed OK: %s → slot=%d page=%d %dx%d ck=%d", bare_name, slot, page, w, h, (int)colorkey);
        return slot + 1;
    }
    free(pixels);
    return 0;
}

/* Highest selectable ORIGINAL (TD5) car index, inclusive, for normal cycling.
 * Mirrors the original unlock cap. s_total_unlocked_cars is a COUNT, so the
 * inclusive index is count-1 (this is the off-by-one that produced an
 * "UNKNOWN CAR" entry at index == count). Police (33-36) are excluded from
 * normal cycling by capping at 32. */
static int frontend_td5_car_cap_inclusive(void) {
    if (s_network_active) return TD5_BASE_CAR_COUNT - 1; /* 36 */
    if (s_cheat_unlock_all) return 32;
    int cap = s_total_unlocked_cars - 1;
    if (cap > 32) cap = 32;
    if (cap < 0)  cap = 0;
    return cap;
}

/* Is car index i reachable by normal car cycling for the current game type?
 *   Cop Chase (type 8): ONLY the cop cars (TD5 33-36 + TD6 cp1-4 = 46-49).
 *   Otherwise:          [0..td5_cap] unlocked non-police TD5 + [37..75] TD6,
 *                       with the cop cars excluded.
 * The gap (td5_cap+1 .. 36) — locked TD5 cars + police — is skipped. */
static int frontend_car_selectable(int i) {
    if (i < 0 || i >= td5_car_total_count()) return 0;
    if (s_selected_game_type == 8)                  /* Cop Chase: cops only */
        return frontend_car_is_cop(i);
    if (frontend_car_is_cop(i)) return 0;           /* cops excluded everywhere else */
    if (i >= TD5_BASE_CAR_COUNT) return 1;          /* TD6 (37-75) + custom (76+) */
    return i <= frontend_td5_car_cap_inclusive();   /* unlocked TD5 (police excluded by cap) */
}

/* Step `cur` by `delta` within [lo,hi], skipping unreachable indices so TD6
 * cars (37-75) are cyclable but locked TD5 cars / police are not. For ranges
 * that don't reach the TD6 block (era cup, Masters, Cop Chase) it is a plain
 * wrap. Never returns an out-of-range index, so "UNKNOWN CAR" can't appear. */
static int frontend_car_cycle_step(int cur, int delta, int lo, int hi) {
    int span = hi - lo + 1;
    if (span <= 0) return cur;
    for (int n = 0; n < span; n++) {
        cur += delta;
        if (cur < lo) cur = hi;
        if (cur > hi) cur = lo;
        if (hi < TD5_BASE_CAR_COUNT) return cur;    /* no TD6/police gap in this range */
        if (frontend_car_selectable(cur)) return cur;
    }
    return cur;
}

/* Color at grid cell (col,row): swatch rows = presets; map rows below = HSV map.
 * Only valid on colour rows (row >= TD6_SWATCH_ROW0); control rows pick no colour. */
static uint32_t td6_cursor_color(int col, int row) {
    if (row >= TD6_SWATCH_ROW0 && row < TD6_MAP_ROW0) {
        int idx = (row - TD6_SWATCH_ROW0) * TD6_CP_COLS + col;
        if (idx < 0) idx = 0;
        if (idx >= TD6_PALETTE_N) idx = TD6_PALETTE_N - 1;
        return s_td6_palette[idx];
    }
    float u = (float)col / (float)(TD6_CP_COLS - 1);
    float v = (float)(row - TD6_MAP_ROW0) / (float)(TD6_CP_MAP_ROWS - 1);
    return td6_map_color(u, v);
}

/* The colour currently being edited (MAIN vs SECONDARY). */
static int *td6_active_color_slot(void) {
    return s_paint_target ? &g_td5.ini.td6_paint_color2 : &g_td5.ini.td6_paint_color;
}

/* Move the cursor to the predefined swatch matching the ACTIVE target's colour
 * (if any), so reopening the panel highlights it; else land on the first swatch. */
static void frontend_color_panel_sync_index(void) {
    uint32_t active = (uint32_t)*td6_active_color_slot();
    for (int k = 0; k < TD6_PALETTE_N; k++)
        if (s_td6_palette[k] == active) {
            s_color_cur_row = TD6_SWATCH_ROW0 + k / TD6_CP_COLS;
            s_color_cur_col = k % TD6_CP_COLS;
            return;
        }
    s_color_cur_row = TD6_SWATCH_ROW0;
    s_color_cur_col = 0;
}

/* Check whether level data for a given track index is present on disk.
 * Checks both the zip archive and the loose extracted directory. */
static int frontend_track_level_exists(int track_index) {
    char path[64];
    int level_num;
    if (track_index < 0) return 1; /* -1 = random, always "valid" */
    /* [J8 GEO-PICK 2026-10-03] A generated slot (the auto track, or a real
     * place) has no level on disk until a race entry builds one, so the
     * on-disk test would hide it from the cycler on a fresh install -- and
     * permanently for a place that has never been raced. The level files are
     * not a precondition for these slots, the registry row is, and
     * frontend_track_excluded_from_selector already checks that. */
    if (td5_trackgen_is_generated_slot(track_index)) return 1;
    level_num = td5_asset_level_number(track_index);
    snprintf(path, sizeof(path), "level%03d.zip", level_num);
    if (td5_plat_file_exists(path)) return 1;
    /* Also check for extracted loose-file directory (re/assets/levels/levelNNN/STRIP.DAT) */
    snprintf(path, sizeof(path), "re/assets/levels/level%03d/STRIP.DAT", level_num);
    if (td5_plat_file_exists(path)) return 1;
    /* Pack-on-load: STRIP.DAT may be retired in favour of the strip.json
     * editable source — treat the track as present if either exists. */
    snprintf(path, sizeof(path), "re/assets/levels/level%03d/strip.json", level_num);
    return td5_plat_file_exists(path);
}

/* Schedule slots 20-25 are the six championship CUPS (CHAMPIONSHIP / ERA /
 * CHALLENGE / PITBULL / MASTERS / ULTIMATE), NOT single tracks — they belong to
 * the Championship game type, not the single-race / quick-race track selector.
 * They leaked into the selectors because s_total_unlocked_tracks is forced to 37
 * (TD6 slots 26-36 are always unlocked, extending the cycle bound past the cup
 * range) and td5_asset_level_number(20..25) falls back to level001.zip (so the
 * level-exists check doesn't skip them) — so they showed up as "LOCKED" entries.
 * Treat them as non-selectable so the cyclers hop over them, leaving 0-19 (TD5)
 * and 26-36 (TD6) selectable. The cups remain reachable via the Championship
 * menu and the High Scores browser (which index slots 20-25 directly, not via
 * these cyclers). [user request 2026-06-05] */
static int frontend_track_is_cup_slot(int track_index) {
    return (track_index >= 20 && track_index <= 25);
}

/* Slots the single-race / quick-race track selectors must NOT land on:
 *   - DRAG STRIP (slot 19) — its own race type, not a normal circuit/sprint track
 *   - the six championship CUPS (20-25, frontend_track_is_cup_slot)
 * Both remain reachable elsewhere: the drag strip via its dedicated race type,
 * and the cups via the Championship menu + the High Scores browser (which index
 * slots 20-25 directly, not through these cyclers). Quick Race already excluded
 * the drag strip; this unifies it with Track Selection. [user request 2026-06-05] */
/* [GEO FREE ROAM F2-A] The geo selector's FREE ROAM button hands over to the NORMAL car select.
 * It must look like a fresh single local race: single-race type, one human, no MP / net flow
 * (stale state from an earlier lobby or cup would hijack the car-select exit dispatch). */
void frontend_roam_prepare_car_select(void) {
    s_selected_game_type = 0;
    s_two_player_mode    = 0;
    s_mp_flow            = 0;
    s_mp_simul           = 0;
    s_network_active     = 0;
    s_num_human_players  = 1;
    ConfigureGameTypeFlags();
    s_return_screen      = -1;
}

/* [roam HA] "selecting free roam should take directly to the race instead of selecting car because it
 * has already been selected". 1 once the player has picked a car in the normal flow (the car select's
 * OK, or Quick Race's OK / car cycling): FREE ROAM and RACE ROUTE then launch with that car and skip
 * the car select, which stays the way in only when no car was ever chosen. */
static int s_car_chosen;

int frontend_roam_car_chosen(void) { return s_car_chosen; }

/* Launch the armed roam session (td5_roam_begin already called) with the car and paint chosen earlier,
 * exactly what the car select's OK does in the roam flow. Single race, one local player. */
int frontend_roam_launch_chosen_car(void)
{
    const int actual_car = frontend_current_car_index();   /* before the game type is reset: masters roster */
    if (!s_car_chosen || !td5_roam_armed()) return 0;
    frontend_roam_prepare_car_select();
    s_selected_car = actual_car;
    s_p1_car   = actual_car;
    s_p1_paint = s_selected_paint;
    s_selected_track = td5_roam_host_track();
    TD5_LOG_I(LOG_TAG, "FREE ROAM: car %d paint %d already chosen, launching without the car select (host track %d)",
              actual_car, s_selected_paint, s_selected_track);
    frontend_init_race_schedule();
    frontend_init_display_mode_state();
    return 1;
}

/* [roam RA] 2+ humans on this machine (the multiplayer lobby flow), no network: the city race runs split
 * screen, FREE ROAM (single player) is refused */
int frontend_local_mp(void)
{
    return !s_network_active && (s_num_human_players > 1 || s_two_player_mode || s_mp_flow);
}

/* [roam RA] Local multiplayer: launch the armed roam session with the lobby's humans, cars and split layout
 * as they stand (the MP car select already ran: there is no roam car select for N players). 1 = launched. */
int frontend_roam_launch_mp(void)
{
    if (!frontend_local_mp() || !td5_roam_armed()) return 0;
    s_selected_game_type = 0;
    s_network_active     = 0;
    s_selected_track     = td5_roam_host_track();
    TD5_LOG_I(LOG_TAG, "CITY RACE: local multiplayer, %d human(s) (2p=%d mp_flow=%d), launching on host track %d",
              s_num_human_players, s_two_player_mode, s_mp_flow, s_selected_track);
    frontend_init_race_schedule();
    frontend_init_display_mode_state();
    return 1;
}

/* [round VE] The finished city race's post-race menu (td5_frontend.h). */
static int s_roam_postrace;

void frontend_roam_postrace_begin(void)
{
    s_roam_postrace = 1;
    s_results_rerace_flag = 0;     /* the RACE AGAIN snapshot is this race's car */
    TD5_LOG_I(LOG_TAG, "RaceResults: free-roam race finished -> results + post-race menu (rerun %s)",
              td5_roam_handoff_rerun_valid() ? "remembered" : "MISSING");
}

int frontend_roam_postrace_active(void) { return s_roam_postrace; }

/* RACE AGAIN / SELECT NEW CAR of the city race: arm a new session on the same route. 0 = it could not (the
 * caller returns to the map the race came from). */
static int frontend_roam_postrace_rearm(const char *what)
{
    const int ok = td5_roam_handoff_rearm();
    if (ok) s_selected_track = td5_roam_host_track();
    TD5_LOG_I(LOG_TAG, "RaceResults: free-roam %s -> %s (host track %d)", what,
              ok ? "same route re-armed" : "re-arm FAILED, back to the map", s_selected_track);
    return ok;
}

/* [round F FB item 1] VIEW REPLAY of the finished city race: a new session on the same route (the RACE AGAIN
 * re-arm) in replay mode; td5_replay.h poses it from the race's recording. 0 = it could not (stay on the menu). */
static int frontend_roam_postrace_replay(const char *what)
{
    if (!td5_replay_roam_available()) {
        TD5_LOG_W(LOG_TAG, "RaceResults: free-roam %s: no recording to play", what);
        return 0;
    }
    if (!frontend_roam_postrace_rearm(what)) return 0;
    td5_game_set_demo_mode(0);
    td5_input_set_replay_mode(1);
    td5_input_set_playback_active(1);
    td5_game_set_replay_mode(1);
    g_td5.race_requested = 1;
    TD5_LOG_I(LOG_TAG, "RaceResults: free-roam %s -> replay session armed (%d frame(s))", what, td5_replay_roam_frames());
    return 1;
}

/* The route the GEOSPATIAL entry races: the geo map's pins when it holds 2..max of them, else the
 * place's last city race (routes/geo_map.json, written by every city race). 0 when neither. */
static int frontend_geo_entry_route(int slot, double (*ll)[2], int max, char *src, size_t cap)
{
    const int gi = td5_trackgen_geo_index_for_slot(slot);
    const char *slug = gi >= 0 ? td5_geo_places_slug(gi) : NULL;
    int n = frontend_geo_generator_points(ll, max + 1);
    if (n >= 2 && n <= max) {
        if (src) snprintf(src, cap, "the geo map");
        return n;
    }
    n = (slug && slug[0]) ? td5_roam_handoff_last_route(slug, ll, max, src, cap) : 0;
    return n >= 2 ? n : 0;
}

/* Single player: 1 when the entry can race in the city (a route, its START inside a city map). */
static int frontend_geo_entry_city_ready(void)
{
    double ll[TD5_ROUTE_MAX_WP][2];
    char slug[64];
    int32_t px, pz;
    const int n = frontend_geo_entry_route(s_selected_track, ll, TD5_ROUTE_MAX_WP, NULL, 0);
    if (s_selected_game_type != 0) {
        TD5_LOG_W(LOG_TAG, "geo entry: game type %d has no city race (single player never builds a strip)",
                  s_selected_game_type);
        return 0;
    }
    if (n < 2) {
        TD5_LOG_W(LOG_TAG, "geo entry: no route to race in the city (geo map empty, no saved city race)");
        return 0;
    }
    if (!td5_roam_place_for_latlon(ll[0][0], ll[0][1], slug, sizeof slug, &px, &pz)) {
        TD5_LOG_W(LOG_TAG, "geo entry: START %.5f,%.5f is outside every city map", ll[0][0], ll[0][1]);
        return 0;
    }
    return 1;
}

/* OK on a track selector: 0 = refuse (the caller plays the error sound and stays). Not a geo slot = 1.
 * The GEOSPATIAL entry needs a route the city can race. */
int frontend_geo_entry_on_ok(void)
{
    if (!td5_trackgen_is_geo_slot(s_selected_track)) return 1;
    return frontend_geo_entry_city_ready();
}

/* [GEO FREE ROAM F11a] The GEOSPATIAL entry (Quick Race, or SELECT TRACK in a single race) races IN
 * THE CITY: arm a roam session at the route's START and hand the route over with AUTOSTART, so the
 * race begins on the street once the city's planner has it (td5_roam_handoff.h). The route is the
 * geo map's pins when it holds some, else the place's last city race (routes/geo_map.json).
 * Opponents / traffic / cops follow the menus that launched it (roam: at most 9 opponents, traffic
 * OFF / LOW / HIGH).
 *
 * Not taken: an entry whose OK frontend_geo_entry_on_ok refused. Returns 1 when armed, with
 * s_selected_track moved to the roam host level. */
int frontend_geo_entry_launch_roam(int opponents)
{
    double ll[TD5_ROUTE_MAX_WP][2];
    char src[512] = "the geo map";
    TD5_RoamSpawn sp;
    int n, traffic;
    if (!td5_trackgen_is_geo_slot(s_selected_track)) return 0;
    if (s_selected_game_type != 0) {
        TD5_LOG_E(LOG_TAG, "geo entry: game type %d reached the GEOSPATIAL entry in single player", s_selected_game_type);
        return 0;
    }
    n = frontend_geo_entry_route(s_selected_track, ll, TD5_ROUTE_MAX_WP, src, sizeof src);
    if (n < 2) {
        TD5_LOG_E(LOG_TAG, "geo entry: no route to race in the city (geo map empty, no saved city race)");
        return 0;
    }
    memset(&sp, 0, sizeof sp);
    if (!td5_roam_place_for_latlon(ll[0][0], ll[0][1], sp.place, sizeof sp.place, &sp.spawn_px, &sp.spawn_pz)) {
        TD5_LOG_E(LOG_TAG, "geo entry: START %.5f,%.5f is outside every city map", ll[0][0], ll[0][1]);
        return 0;
    }
    sp.spawn_yaw = -1;
    sp.car_index = frontend_current_car_index();
    /* [round UB 2026-11-08] from the RACE OPTIONS rows, not g_td5.traffic_*: this runs
     * BEFORE frontend_init_race_schedule commits them, so those still held the
     * values of the moment the race type was picked. Roam has 3 levels: MEDIUM and
     * above are HIGH, LOW is LOW. */
    traffic = s_game_option_traffic >= 2 ? 2 : s_game_option_traffic == 1 ? 1 : 0;
    td5_roam_begin(&sp);
    frontend_roam_set_origin(TD5_SCREEN_GEO_GENERATOR);   /* [roam QA] leaving returns to the map, as before */
    if (!td5_roam_handoff_set((const double (*)[2])ll, n, TD5_ROUTE_SPRINT, 1, TD5_HANDOFF_AUTOSTART,
                              opponents < 0 ? -1 : (opponents > td5_roam_ai_max() ? td5_roam_ai_max() : opponents), traffic,
                              s_game_option_cops ? 1 : 0)) {
        td5_roam_cancel();
        return 0;
    }
    s_selected_track = td5_roam_host_track();
    TD5_LOG_I(LOG_TAG, "geo entry: RACE IN THE CITY %d point(s) from %s at %.5f,%.5f (%s), car=%d opponents=%d "
              "traffic=%d cops=%d humans=%d -> host track %d", n, src, ll[0][0], ll[0][1], sp.place, sp.car_index,
              opponents, traffic, s_game_option_cops ? 1 : 0,
              frontend_local_mp() ? s_num_human_players : 1, s_selected_track);
    return 1;
}

/* [ROUND 1026 L] The ONE geo slot the track selectors list as the GEOSPATIAL
 * TRACK entry, or -1 when no real place is registered. Mariano: "on the track
 * selector geospatial generator is still visible ... should be different from
 * auto track studio, put it as different selectors". The generator used to be a
 * button shown on EVERY track (baseline framedump: Moscow, London and the
 * AUTO-GENERATED entry all carried it, next to the STUDIO button on the latter).
 * It is now a selector entry of its own, mirroring the AUTO-GENERATED one: a
 * single list position, not one row per place (round 1008 removed those), and
 * its button exists only on that position.
 *
 * Which place it stands for: the place left in SELECTED.TXT / TD5RE_GEO_PLACE,
 * else the first registered place. Registered = has a slot in the track registry, i.e.
 * raceable. */
int frontend_geo_entry_slot(void) {
    const char *want;
    int i, n, first = -1;
    want = getenv("TD5RE_GEO_PLACE");
    n = td5_geo_places_count();
    for (i = 0; i < n; i++) {
        const int slot = td5_trackgen_geo_slot_for_index(i);
        if (slot < 0 || !td5_track_registry_has_slot(slot)) continue;
        if (first < 0) first = slot;
        if (want && want[0] && !strcmp(want, td5_geo_places_slug(i))) return slot;
    }
    return first;
}

/* [roam QA] Mariano: "i want free roam to be a separate option here [the track selector], when
 * selected it should just prompt for the initial point, time of day, traffic, cops and confirm".
 * The FREE ROAM entry is the list position right after the GEOSPATIAL one. It has no track slot of
 * its own: s_selected_track stays on the geo entry slot (a real, registered slot, so every reader of
 * the pick keeps working) and s_roam_entry says which of the two positions it is. Listed where free
 * roam can run: a single local player in a single race, no network, no strip context (the same
 * contexts the GEOSPATIAL entry races in the city). OK on it opens the FREE ROAM setup
 * (TD5_SCREEN_ROAM_SETUP), never a race. */
static int s_roam_entry;

static int frontend_roam_entry_available(void) {
    if (s_network_active || s_selected_game_type != 0) return 0;
    return frontend_geo_entry_slot() >= 0;
}

int frontend_roam_entry_selected(void) {
    return s_roam_entry && frontend_roam_entry_available() && s_selected_track == frontend_geo_entry_slot();
}

/* Before a cycler's walk: 1 = the step stayed on the geo slot (GEOSPATIAL -> FREE ROAM going right,
 * FREE ROAM -> GEOSPATIAL going left), 0 = walk on (leaving FREE ROAM to the right walks from the geo
 * slot to the next track, exactly as leaving GEOSPATIAL did). */
static int frontend_roam_entry_step_pre(int delta) {
    if (!frontend_roam_entry_available() || s_selected_track != frontend_geo_entry_slot()) {
        s_roam_entry = 0;
        return 0;
    }
    if (s_roam_entry) { s_roam_entry = 0; return delta < 0; }
    if (delta > 0) { s_roam_entry = 1; return 1; }
    return 0;
}

/* After the walk: arriving on the geo slot going LEFT lands on FREE ROAM, the later of the two. */
static void frontend_roam_entry_step_post(int delta) {
    s_roam_entry = (delta < 0 && frontend_roam_entry_available() &&
                    s_selected_track == frontend_geo_entry_slot()) ? 1 : 0;
}

/* OK on the FREE ROAM entry: the setup screen, BACK there returns to `parent`. */
static void frontend_roam_entry_open(int parent) {
    frontend_play_sfx(3);
    frontend_roam_setup_set_parent(parent);
    TD5_LOG_I(LOG_TAG, "FREE ROAM entry: OK opens the FREE ROAM setup (back to screen %d, car chosen %d)",
              parent, s_car_chosen);
    td5_frontend_set_screen(TD5_SCREEN_ROAM_SETUP);
}

static int frontend_track_excluded_from_selector(int track_index) {
    /* [GEO ROW REMOVAL 2026-10-08, Mariano item 5] A real place's own slot is
     * NOT a browsable track: the GEOSPATIAL TRACK GENERATOR entry slot
     * ([ROUND 1026 L]) is the one geo slot the selector lists. */
    if (td5_trackgen_is_geo_slot(track_index)) {
        /* A network lobby never lists it: the peers would each have to hold
         * (and build identically from) the host's real-place cache. */
        if (s_network_active) return 1;
        /* [F11b] the entry races in the city, which has a single race only:
         * a cup / time trial / cop chase never lists it */
        if (s_selected_game_type != 0) return 1;
        /* [roam RA] local multiplayer races it in the city too: a race (not the lobby's cop chase / cup / drag /
         * battle modes), and at most TD5_ROAM_MAX_HUMANS humans (the roam racer field is the 6-slot grid) */
        if (frontend_local_mp() &&
            (g_td5.mp_mode_config.mode != TD5_MP_MODE_RACE || s_num_human_players > TD5_ROAM_MAX_HUMANS)) return 1;
        return track_index != frontend_geo_entry_slot();
    }
    /* Custom slots (>=37) are selectable ONLY when the registry actually has a
     * track there. Otherwise an unregistered slot in [37, slot_max) would
     * resolve via td5_asset_level_number's native fallback to level001 and show
     * up as a phantom "Moscow" entry in the cycler. */
    if (track_index >= TD5_CUSTOM_TRACK_SLOT_BASE)
        return !td5_track_registry_has_slot(track_index);
    return track_index == FE_QUICKRACE_DRAG_STRIP_SCHEDULE_INDEX ||
           frontend_track_is_cup_slot(track_index);
}

/* [roam HA] "both auto-generated track and geospatial generator in the track select the OK button
 * should take to the settings of each mode". OK on a generated entry (AUTO-GENERATED, GEOSPATIAL TRACK
 * GENERATOR) opens that mode's settings screen, the same one its SETTINGS button opens, instead of
 * racing. Coming back (BUILD / OK / BACK there), the NEXT OK races: s_gen_settings_seen remembers the
 * visit, and is cleared by racing, by cycling the track, and by BACK out of the selector. 1 = the
 * screen was opened (the caller returns), 0 = race as before. */
static int s_gen_settings_seen = -1;   /* the slot whose settings were visited, -1 = none */

static int frontend_gen_ok_to_settings(int parent_screen)
{
    const int is_auto = td5_trackgen_is_auto_slot(s_selected_track);
    const int is_geo  = td5_trackgen_is_geo_slot(s_selected_track);
    if (!is_auto && !is_geo) return 0;
    if (s_gen_settings_seen == s_selected_track) { s_gen_settings_seen = -1; return 0; }
    s_gen_settings_seen = s_selected_track;
    frontend_play_sfx(3);
    if (is_auto) {
        s_at_parent_screen = parent_screen;
        td5_frontend_set_screen(TD5_SCREEN_AUTOTRACK_OPTIONS);
    } else {
        frontend_geo_generator_set_parent(parent_screen);
        td5_frontend_set_screen(TD5_SCREEN_GEO_GENERATOR);
    }
    TD5_LOG_I(LOG_TAG, "OK on the %s entry opens its settings", is_auto ? "AUTO-GENERATED" : "GEOSPATIAL");
    return 1;
}

/* Advance track by delta (+1 or -1), skipping indices whose level zips are absent
 * and any slot excluded from the selector (drag strip + cups; see
 * frontend_track_excluded_from_selector).
 * Stops after one full revolution to avoid an infinite loop when no tracks exist. */
static void frontend_cycle_track(int delta, int track_min, int track_max) {
    int start = s_selected_track;
    s_gen_settings_seen = -1;   /* [roam HA] a new pick asks for its settings again */
    int attempts = track_max - track_min + 1;
    if (frontend_roam_entry_step_pre(delta)) return;   /* [roam QA] GEOSPATIAL <-> FREE ROAM */
    while (attempts-- > 0) {
        s_selected_track += delta;
        if (s_selected_track < track_min) s_selected_track = track_max - 1;
        if (s_selected_track >= track_max) s_selected_track = track_min;
        if (frontend_track_excluded_from_selector(s_selected_track)) continue;
        if (frontend_track_level_exists(s_selected_track)) { frontend_roam_entry_step_post(delta); return; }
    }
    /* No available track found -- restore original selection */
    s_selected_track = start;
}

/* ---- [round UB 2026-11-08] RANDOM as a selector ENTRY ----------------------
 * Mariano: "remove randomize from the quick race menu on both car and track,
 * going ONCE to the left on the default option (for car is the dodge viper, for
 * track is moscow russia) it should go to the "Random" option, random of cars
 * should be everything, random on tracks should be everything EXCEPT auto
 * generated track OR la plata city free drive or the other mode".
 *
 * RANDOM sits in each ring between the last entry and the first: LEFT from the
 * first entry lands on it, RIGHT from it returns to the first entry, LEFT from it
 * goes to the last. It is a FLAG (s_car_random / s_track_random), not a sentinel
 * index: while it is shown s_selected_car / s_selected_track stay parked on the
 * first entry, a real, unlocked, plain choice, so every reader of the pick (lock
 * checks, OK routing, the geo / roam / generated-slot tests) keeps working. The
 * renderers draw RANDOM and a "?" card instead. The flags survive the race, so
 * the selector still says RANDOM next time and every launch from a selection
 * screen rolls again (frontend_resolve_random_picks, called by
 * frontend_init_race_schedule). Race Again and the next race of a cup launch
 * from the results screen and keep the car / track already rolled.
 *
 * Offered where the pick is the local player's own: not in network play (each
 * peer would roll its own), not on the Masters roster (its index space is a
 * roster slot), not in drag (the 2-pass player/opponent select), and the track
 * one not on the cup track picker (its list is recorded per race at OK). */
int s_car_random;
int s_track_random;
int s_car_random_outgoing;   /* car select: the entry sliding OUT was RANDOM (render) */

int frontend_car_random_offered(void) {
    if (s_network_active) return 0;
    if (s_selected_game_type == 5 || s_selected_game_type == 9) return 0;
    if (g_td5.drag_race_enabled) return 0;
    return 1;
}

int frontend_track_random_offered(void) {
    if (s_network_active) return 0;
    if (s_flow_context == 4) return 0;
    if (td5_frontend_get_screen() == TD5_SCREEN_CUP_TRACK_SELECT) return 0;
    if (s_selected_game_type >= 1 && s_selected_game_type <= 6) return 0;
    return 1;
}

/* Car RANDOM pool: every car the selector can reach in [lo,hi] (the same rule as
 * frontend_car_cycle_step), minus locked TD5 cars. */
static int frontend_random_car_ok(int i, int lo, int hi) {
    if (i < lo || i > hi) return 0;
    if (hi >= TD5_BASE_CAR_COUNT && !frontend_car_selectable(i)) return 0;
    if (!s_cheat_unlock_all && i >= 0 && i < 37 && s_car_lock_table[i] != 0) return 0;
    return 1;
}

int frontend_random_car_pool(int lo, int hi, int *cand, int cap) {
    int n = 0;
    for (int i = lo; i <= hi && n < cap; i++)
        if (frontend_random_car_ok(i, lo, hi)) cand[n++] = i;
    return n;
}

/* Track RANDOM pool: every entry the selector lists, minus the GENERATED slots
 * (the auto track, the GEOSPATIAL entry and with it FREE ROAM, every real place)
 * and locked or absent tracks. Exported for the u4 selftest row. */
int frontend_random_track_pool(int *cand, int cap) {
    int track_max = s_total_unlocked_tracks;
    int n = 0;
    for (int t = 0; t < track_max && n < cap; t++) {
        if (frontend_track_excluded_from_selector(t)) continue;
        if (td5_trackgen_is_generated_slot(t)) continue;
        if (td5_trackgen_is_geo_slot(t)) continue;
        if (!frontend_track_level_exists(t)) continue;
        if (!s_cheat_unlock_all && t < 37 && s_track_lock_table[t] != 0) continue;
        cand[n++] = t;
    }
    return n;
}

/* The roster a car selector cycles: Quick Race walks [0, TD5_CAR_COUNT-1], the
 * car select screen its per-mode s_car_roster_min..max. */
void frontend_car_ring_bounds(int *lo, int *hi) {
    if (td5_frontend_get_screen() == TD5_SCREEN_QUICK_RACE) { *lo = 0; *hi = TD5_CAR_COUNT - 1; }
    else { *lo = s_car_roster_min; *hi = s_car_roster_max; }
}

/* The RANDOM ring walk shared by the single-player selectors and [round UF] the
 * split-screen car grid panes: `first` / `last` are the ring's ends, `stepped`
 * the plain cycler's answer for `cur`. LEFT from `first` (or RIGHT from `last`)
 * lands on RANDOM, parked on `first`; leaving RANDOM goes to `first` (RIGHT) or
 * `last` (LEFT). Returns the new car, *rnd updated. */
static int frontend_car_ring_walk(int *rnd, int cur, int delta, int first, int last, int stepped) {
    if (*rnd) {
        *rnd = 0;
        return (delta > 0) ? first : last;
    }
    if ((delta < 0 && cur == first) || (delta > 0 && cur == last)) {
        *rnd = 1;
        return first;   /* parked on the first entry while RANDOM shows */
    }
    return stepped;
}

/* One LEFT/RIGHT on a car selector with RANDOM in the ring. Without the offer it
 * is the plain cycler. */
static void frontend_car_ring_step(int delta, int lo, int hi) {
    if (!frontend_car_random_offered()) {
        s_car_random = 0;
        s_selected_car = frontend_car_cycle_step(s_selected_car, delta, lo, hi);
        return;
    }
    s_selected_car = frontend_car_ring_walk(&s_car_random, s_selected_car, delta,
                                            frontend_car_cycle_step(hi, +1, lo, hi),
                                            frontend_car_cycle_step(lo, -1, lo, hi),
                                            frontend_car_cycle_step(s_selected_car, delta, lo, hi));
}

/* [round UF 2026-11-08] RANDOM in the split-screen car grid: each human pane can
 * go LEFT once from the first car to RANDOM. Local split screen only (a network
 * peer would roll its own). Every MP mode, drag and cop chase included: the roll
 * keeps to the pane's own roster (mp_simul_random_car). */
int frontend_mp_car_random_offered(void) {
    return !s_network_active;
}

/* One LEFT/RIGHT on a track selector with RANDOM in the ring. `cycle` is the
 * screen's own walker (it skips excluded / absent slots and steps the FREE ROAM
 * entry). A walk that wraps past either end lands on RANDOM instead. */
static void frontend_track_park_random(void (*cycle)(int));
static void frontend_track_ring_step(int delta, void (*cycle)(int), int track_max) {
    if (!frontend_track_random_offered()) {
        s_track_random = 0;
        cycle(delta);
        return;
    }
    if (s_track_random) {
        s_track_random = 0;
        s_roam_entry = 0;
        /* walk in from just past the end the step comes from */
        s_selected_track = (delta > 0) ? -1 : track_max;
        cycle(delta);
        return;
    }
    {
        const int start = s_selected_track;
        cycle(delta);
        if ((delta > 0 && s_selected_track < start) || (delta < 0 && s_selected_track > start))
            frontend_track_park_random(cycle);   /* wrapped past an end: RANDOM */
    }
}

/* Show RANDOM on a track selector, parked on the first entry. */
static void frontend_track_park_random(void (*cycle)(int)) {
    s_roam_entry = 0;
    s_selected_track = -1;
    cycle(+1);
    s_roam_entry = 0;
    s_track_random = 1;
}

#ifndef TD5RE_RELEASE
int frontend_random_selftest(int race_track, int race_car, char *note, size_t cap) {
    int pool[128], cpool[TD5_CAR_SLOT_MAX];
    int n = frontend_random_track_pool(pool, (int)(sizeof pool / sizeof pool[0]));
    int nc = frontend_random_car_pool(0, TD5_CAR_COUNT - 1, cpool, (int)(sizeof cpool / sizeof cpool[0]));
    int bad = 0, has0 = 0, gen_listed = 0, in_pool = 0, car_in = 0, i, t;
    int seen_t[128] = {0}, distinct_t = 0, distinct_c = 0, last_c = -1;
    const int sv_track = s_selected_track, sv_car = s_selected_car, sv_paint = s_selected_paint;
    const int sv_cfg = s_selected_config, sv_tr = s_track_random, sv_cr = s_car_random;
    const int sv_dir = s_track_direction, sv_rev = g_td5.reverse_direction;
    const TD5_ScreenIndex sv_scr = s_current_screen;
    for (i = 0; i < n; i++) {
        t = pool[i];
        if (td5_trackgen_is_generated_slot(t) || td5_trackgen_is_geo_slot(t)) bad++;
        if (t == 0) has0 = 1;
        if (t == race_track) in_pool = 1;
    }
    /* generated slots the plain selector lists (the auto track, the geo entry) */
    for (t = 0; t < s_total_unlocked_tracks; t++)
        if (td5_trackgen_is_generated_slot(t) && !frontend_track_excluded_from_selector(t)) gen_listed++;
    for (i = 0; i < nc; i++) if (cpool[i] == race_car) car_in = 1;
    /* 16 launches' worth of rolls: they must not all land on one entry */
    for (i = 0; i < 16; i++) {
        int k;
        s_current_screen = TD5_SCREEN_QUICK_RACE;
        s_track_random = 1; s_car_random = 1;
        frontend_resolve_random_picks();
        for (k = 0; k < n; k++) if (pool[k] == s_selected_track && !seen_t[k]) { seen_t[k] = 1; distinct_t++; }
        if (s_selected_car != last_c) { distinct_c++; last_c = s_selected_car; }
    }
    s_current_screen = sv_scr;
    s_selected_track = sv_track; s_selected_car = sv_car; s_selected_paint = sv_paint;
    s_selected_config = sv_cfg; s_track_random = sv_tr; s_car_random = sv_cr;
    s_track_direction = sv_dir; g_td5.reverse_direction = sv_rev;
    snprintf(note, cap, "track pool %d (generated in pool %d, Moscow %s, generated slots listed %d), car pool %d; "
             "race track %d %s, car %d %s; 16 rolls: %d tracks, %d car changes",
             n, bad, has0 ? "in" : "OUT", gen_listed, nc, race_track, in_pool ? "in pool" : "NOT IN POOL",
             race_car, car_in ? "in pool" : "NOT IN POOL", distinct_t, distinct_c);
    return (n > 0 && bad == 0 && has0 && in_pool && car_in && nc > 0 && distinct_t >= 2 && distinct_c >= 2) ? 0 : 1;
}
#endif

/* RANDOM on a track selector: no DIRECTION row (the roll runs forwards), the LAPS
 * row shown (it applies when the roll is a circuit). Call after the screen's own
 * per-track row refresh. */
/* [round UE 2026-11-08] Mariano: "hidden rows must not leave gaps". Stack the
 * VISIBLE rows of a selector column at y0, y0+dy, ... in the given order, so a
 * hidden DIRECTION (RANDOM, forward-only track) or LAPS (point-to-point, time
 * trial) row closes up instead of leaving an empty slot. The value column and
 * the ◄► arrows read s_buttons[].y, so they follow. Hidden rows keep their y. */
static void frontend_reflow_rows(const int *ids, int n, int y0, int dy) {
    int k = 0;
    for (int i = 0; i < n; i++) {
        const int b = ids[i];
        if (b < 0 || b >= s_button_count || s_buttons[b].hidden) continue;
        s_buttons[b].y = y0 + k * dy;
        k++;
    }
}

/* Selector-column geometry of the two track pickers (must match the
 * frontend_create_button calls: QUICK RACE rows QR_ROW_Y(0..2), SELECT TRACK
 * rows y = 97 / 132 / 167). The RACE OPTIONS / SETTINGS / OK / BACK group keeps
 * its own fixed rows below. */
#define TRKSEL_ROW_Y0 97
#define TRKSEL_ROW_DY 35

static void frontend_random_track_rows(int dir_btn, int laps_btn) {
    if (s_track_random) {
        s_track_direction = 0;
        if (dir_btn >= 0 && dir_btn < s_button_count) {
            s_buttons[dir_btn].hidden = 1;
            s_buttons[dir_btn].disabled = 1;
            if (s_selected_button == dir_btn) s_selected_button = 0;
        }
        if (laps_btn >= 0 && laps_btn < s_button_count) {
            s_buttons[laps_btn].hidden = 0;
            s_buttons[laps_btn].disabled = 0;
        }
    }
    /* [round UE] close the gaps (every caller runs this after the per-track
     * DIRECTION / LAPS visibility refresh). */
    if (dir_btn == QR_BTN_DIRECTION && laps_btn == QR_BTN_LAPS) {
        static const int qr_rows[] = { QR_BTN_CAR, QR_BTN_TRACK, QR_BTN_DIRECTION, QR_BTN_LAPS };
        frontend_reflow_rows(qr_rows, 4, QR_ROW_Y0, QR_ROW_DY);
    } else {
        const int ts_rows[] = { 0, dir_btn, laps_btn };   /* TRACK, DIRECTION, LAPS */
        frontend_reflow_rows(ts_rows, 3, TRKSEL_ROW_Y0, TRKSEL_ROW_DY);
    }
}

/* Roll the RANDOM picks into s_selected_car / s_selected_track. Called at the top
 * of frontend_init_race_schedule; only a launch from a selection screen rolls
 * (Race Again and the next cup race launch from the results screen and keep the
 * pick). Logged so the race log names what RANDOM became. */
/* The roll's own generator. rand() restarts from the same seed every boot (and
 * the race reseeds it), so the first RANDOM race after starting the game was
 * always the same car and track. xorshift32, seeded once from the clock, never
 * touches the CRT rand() stream the race and the menus share. */
static uint32_t frontend_random_roll(uint32_t n) {
    static uint32_t st;
    if (st == 0) {   /* splitmix32 finalizer over the performance counter: close seeds, far states */
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        st = (uint32_t)q.QuadPart ^ (uint32_t)(q.QuadPart >> 32) ^ (uint32_t)GetTickCount() ^ td5_plat_time_ms();
        /* [round Y YK] the self-test pins the race seed for repeatable runs (TD5RE_SELFTEST_DETERMINISTIC); the RANDOM
         * roll follows it, or u4-random-pick raced a different track and car every run (Tahoe / Hawaii) */
        if (g_td5.ini.selftest_deterministic) st = 0x1A2B3C4Du;
        st += 0x9E3779B9u;
        st = (st ^ (st >> 16)) * 0x85EBCA6Bu;
        st = (st ^ (st >> 13)) * 0xC2B2AE35u;
        st ^= st >> 16;
    }
    if (st == 0) st = 0x6D2B79F5u;
    st ^= st << 13; st ^= st >> 17; st ^= st << 5;
    return n ? st % n : 0;
}

static char s_random_pick_label[160];   /* the loading screen's "RANDOM: ..." line */

const char *td5_frontend_random_pick_label(void) { return s_random_pick_label; }

static int mp_simul_resolve_random_cars(char *label, size_t cap);   /* [round UF], below */

void frontend_resolve_random_picks(void) {
    const int scr = td5_frontend_get_screen();
    int rolled_car = 0, rolled_track = 0;
    s_random_pick_label[0] = '\0';   /* every launch: only a roll writes it */
    /* [round UF] CUP_TRACK_SELECT added: a cup with the track picker on launches
     * race 1 from there (SP and MP), and its car RANDOM must roll too. The track
     * roll stays off there (frontend_track_random_offered). */
    if (scr != TD5_SCREEN_QUICK_RACE && scr != TD5_SCREEN_CAR_SELECTION &&
        scr != TD5_SCREEN_TRACK_SELECTION && scr != TD5_SCREEN_RACE_OPTIONS &&
        scr != TD5_SCREEN_CUP_TRACK_SELECT)
        return;
    if (s_mp_flow) {
        /* [round UF] the MP car grid keeps one RANDOM flag per pane: each RANDOM
         * player rolls on its own (s_car_random / s_track_random are not used) */
        mp_simul_resolve_random_cars(s_random_pick_label, sizeof s_random_pick_label);
        return;
    }
    if (s_car_random && frontend_car_random_offered()) {
        int lo, hi, n, cand[TD5_CAR_SLOT_MAX];
        if (scr == TD5_SCREEN_QUICK_RACE) { lo = 0; hi = TD5_CAR_COUNT - 1; }
        else { lo = s_car_roster_min; hi = s_car_roster_max; }
        n = frontend_random_car_pool(lo, hi, cand, (int)(sizeof cand / sizeof cand[0]));
        if (n > 0) {
            s_selected_car    = cand[frontend_random_roll((uint32_t)n)];
            s_selected_paint  = 0;
            s_selected_config = 0;
            rolled_car = 1;
        }
        TD5_LOG_I(LOG_TAG, "RANDOM car -> %d %s (pool %d of %d..%d)", s_selected_car,
                  frontend_get_car_display_name(s_selected_car), n, lo, hi);
    }
    if (s_track_random && frontend_track_random_offered()) {
        int cand[128];
        int n = frontend_random_track_pool(cand, (int)(sizeof cand / sizeof cand[0]));
        if (n > 0) {
            s_selected_track = cand[frontend_random_roll((uint32_t)n)];
            /* RANDOM hides the Direction row, so the race runs forwards */
            s_track_direction = 0;
            g_td5.reverse_direction = 0;
            rolled_track = 1;
        }
        TD5_LOG_I(LOG_TAG, "RANDOM track -> %d level=%d %s (pool %d)", s_selected_track,
                  td5_asset_level_number(s_selected_track),
                  frontend_get_track_name(s_selected_track), n);
    }
    if (rolled_track && rolled_car)
        snprintf(s_random_pick_label, sizeof s_random_pick_label, "%s %s / %s", TR("RANDOM:"),
                 frontend_get_track_name(s_selected_track), frontend_get_car_display_name(s_selected_car));
    else if (rolled_track)
        snprintf(s_random_pick_label, sizeof s_random_pick_label, "%s %s", TR("RANDOM:"),
                 frontend_get_track_name(s_selected_track));
    else if (rolled_car)
        snprintf(s_random_pick_label, sizeof s_random_pick_label, "%s %s", TR("RANDOM:"),
                 frontend_get_car_display_name(s_selected_car));
}

/* [#2b 2026-06-16] TD6 high-score placeholder suppression. Default ON: a TD6
 * track's post-race high-score screen shows ONLY genuine records (the player's
 * real runs) — never the fake seed names a clamped TD5 NPC group would render.
 * "0" restores the legacy clamp-to-TD5-group-25 placeholder behaviour. Cached +
 * logged once. Pairs the same-named knob/store in td5_save.c. */
static int td6_no_placeholder_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_TD6_NO_PLACEHOLDER_SCORES");
        TD5_LOG_I(LOG_TAG, "TD6 high-score placeholder suppression (#2b) %s "
                  "(TD5RE_TD6_NO_PLACEHOLDER_SCORES)",
                  v ? "ENABLED (real records only)" : "disabled (legacy clamp)");
    }
    return v;
}

/* [#2b] The active TD6 LEVEL for the post-race track (s_selected_track), or 0 if
 * the track is a normal TD5 track / the feature is off. Uses the established
 * frontend TD6-track test (td5_asset_td6_level_for_slot > 0); also treats any
 * track index >= 26 (past the 26 authored TD5 tracks) as TD6 for robustness. */
static int frontend_postrace_td6_level(void) {
    if (!td6_no_placeholder_on()) return 0;
    int t = s_selected_track;
    if (t < 0) return 0;
    int lvl = td5_asset_td6_level_for_slot(t);
    if (lvl > 0) return lvl;
    if (t >= 26) {                       /* past the 26 authored TD5 tracks */
        int n = td5_asset_level_number(t);
        return n > 0 ? n : t;            /* fall back to a stable per-track key */
    }
    return 0;
}

/* [TD5RE HS-AUTO] Does `track` have a high-score table it can legitimately post
 * into? Returns 0 for tracks that must be excluded from High Scores entirely.
 *
 * Two distinct cases, both of which used to misbehave rather than opt out:
 *
 *  1. AUTO TRACK STUDIO (td5_trackgen_is_auto_slot). The generated track is rebuilt
 *     from a seed and its geometry changes whenever the seed or the generator does,
 *     so a stored lap time describes a course that no longer exists — the times are
 *     not comparable between two runs and a "record" is meaningless. It also has no
 *     home in either store: the TD5 table only spans the 26 authored tracks, and the
 *     auto slot's level key lands past the TD6 record array's capacity, so the insert
 *     returned -1 *after* the player had been prompted for and typed a name.
 *
 *  2. Any other track whose resolved key is out of the TD6 store's range
 *     (td5_save_td6_record_level_valid), for the same silent-failure reason.
 *
 * Without this, the alternative path was worse: with the TD6 store disabled
 * (TD5RE_TD6_NO_PLACEHOLDER_SCORES=0) the group index fell through to the
 * `>= 26 ? 25` clamp and wrote auto-generated-track times into authored group 25's
 * table, corrupting a real track's scores. Callers now bail instead of clamping. */
static int frontend_track_has_high_scores(int track) {
    if (track < 0) return 0;
    /* [J8 GEO-PICK 2026-10-03] Real places are excluded for the SAME two
     * reasons, both still true of a geo track: the seed still randomises
     * scenery, night and the structure table on top of the real road, so a
     * stored time describes a course the next build will not reproduce; and
     * level091+ lands just as far past the TD6 record array's capacity as
     * level090 does, so the insert would fail AFTER the player typed a name. */
    if (td5_trackgen_is_generated_slot(track)) return 0;
    if (track < 26) return 1;               /* authored TD5 track / cup group */
    /* Past the authored range: only storable if the TD6 record store can hold the
     * key. Resolved from the `track` argument (NOT frontend_postrace_td6_level(),
     * which is hardwired to s_selected_track) so the predicate is honest for any
     * track the caller asks about. Same key derivation as that function. */
    if (!td6_no_placeholder_on()) return 0; /* store off => nowhere to put it */
    int lvl = td5_asset_td6_level_for_slot(track);
    if (lvl <= 0) {
        int n = td5_asset_level_number(track);
        lvl = (n > 0) ? n : track;
    }
    return td5_save_td6_record_level_valid(lvl) ? 1 : 0;
}

/* [round VA 2026-11-09] Mariano: "delete random picture". The RANDOM entry shows
 * no preview image (the round UB "?" card, frontend_draw_random_card, is gone):
 * the RANDOM title stays, the picture area stays empty on car select, SELECT
 * TRACK, the cup track picker and the split-screen car grid. */

static void frontend_load_selected_car_preview(void) {
    int car_index = frontend_current_car_index();
    if (s_car_preview_surface > 0) {
        frontend_release_surface(s_car_preview_surface);
        s_car_preview_surface = 0;
    }
    s_car_preview_surface = frontend_load_car_preview_surface(car_index, s_selected_paint);
    /* Invalidate the paint-overlay cache so it RELOADS with the preview. On
     * car-select ENTRY (incl. returning from a race) the car index is unchanged,
     * so the lazy per-car load wouldn't refresh it — and a race may have reused
     * its texture page (it would otherwise paint the WHOLE body from stale
     * content). DROP the handle too (set to 0) — do NOT frontend_release_surface()
     * it: the old overlay slot was already freed by td5_frontend_set_screen's
     * recyclable sweep, and the preview we just loaded may now occupy that very
     * slot. Releasing the stale handle would free the fresh preview; uploading
     * CarPicPaint0 onto it then showed only the painted chassis. Zeroing the
     * handle leaks nothing (slot already free) and guarantees the lazy reload in
     * frontend_draw_car_paint_overlay takes the clean "no prior surface" path. */
    s_paint_overlay_surface = 0;
    s_paint_overlay_car = -1;
    TD5_LOG_I(LOG_TAG, "car preview (re)loaded: car=%d surf=%d; paint overlay cache invalidated",
              car_index, s_car_preview_surface);
}

static void frontend_load_selected_track_preview(void) {
    char entry[32];
    int tga_idx;
    if (s_track_preview_surface > 0) {
        frontend_release_surface(s_track_preview_surface);
        s_track_preview_surface = 0;
    }
    if (s_selected_track < 0) return;
    /* [roam QA] "geospatial generator menu on the track selector should not display a preview of a
     * track": the GEOSPATIAL / FREE ROAM entries load no picture (a geo slot has no trak*.tga, and
     * the panel draws no route for them either, frontend_render_track_selection_preview) */
    if (td5_trackgen_is_geo_slot(s_selected_track)) return;
    /* Use the original binary's gScheduleToPoolIndex table (DAT_00466894):
     * pool_index == trak TGA file number, NOT the schedule slot. */
    tga_idx = (s_selected_track < (int)(sizeof(s_track_schedule_to_tga_index)))
              ? s_track_schedule_to_tga_index[s_selected_track]
              : s_selected_track;
    snprintf(entry, sizeof(entry), "trak%04d.tga", tga_idx);
    /* Black background is color-keyed out so the track outline floats over the scene background. */
    s_track_preview_surface = frontend_load_surface_keyed(entry, "Front End/Tracks/Tracks.zip", TD5_COLORKEY_BLACK);
}

/* Idempotent: position the 6 car-select buttons for the current panel state.
 * Closed = the normal rows. Open = CAR/PAINT shift UP and Stats/Auto/OK/Back drop
 * BELOW the color panel, but compressed so OK/Back don't sit too low. Recomputed
 * from these tables every frame, so it survives button recreation (no drift). */
static void frontend_apply_color_panel_layout(void) {
    /* Closed layout: CAR/PAINT at the top, then a ~52px gap (y=241..293) holding
     * the non-interactive at-a-glance stat-bar panel, then MORE STATS/AUTO/OK/
     * BACK pushed down (gaps tightened 8->4px) so the bottom row still sits inside
     * the y<408 blue-fill area. Open layout (TD6 colour picker) is unchanged — the
     * stat panel is hidden while the picker fills that band. */
    static const int closed_y[6] = { 169, 205, 297, 333, 369, 369 };
    /* [SECONDARY PAINT 2026-06-29] The open panel grew by two selector rows
     * (PATTERN + COLOR target) at the top, so CAR/PAINT shift up a touch to keep
     * the backdrop (now starting at y=216) clear of the PAINT button. */
    static const int open_y[6]   = { 142, 178, 336, 372, 408, 408 };
    const int *y = s_color_panel_visible ? open_y : closed_y;
    for (int i = 0; i < 6 && i < FE_MAX_BUTTONS; i++)
        if (s_buttons[i].active) s_buttons[i].y = y[i];
}

static void frontend_set_color_panel(int open) {
    s_color_panel_visible = open ? 1 : 0;
    if (s_color_panel_visible) {
        s_paint_target = 0;   /* always (re)open editing the MAIN colour */
        frontend_color_panel_sync_index();
    }
    frontend_apply_color_panel_layout();
}

/* Mouse pick inside the open panel: clicking a swatch or a map cell moves the
 * 2D cursor to it. Returns 1 if it set the cursor (caller applies the color).
 * Mouse coords are in 640x480 canvas space, same as the swatch/map rects. */
static int frontend_color_panel_mouse(void) {
    if (!s_mouse_clicked) return 0;
    int mx = s_mouse_x, my = s_mouse_y;
    /* Control rows (full panel width): PATTERN click cycles, COLOR click toggles
     * the edit target. They set no colour cell (the caller skips colour writes on
     * control rows). */
    if (mx >= TD6_CP_LIST_X && mx < TD6_CP_LIST_X + TD6_CP_MAP_W) {
        if (my >= TD6_CP_PATTERN_Y - 1 && my < TD6_CP_PATTERN_Y + 11) {
            g_td5.ini.td6_paint_pattern = (g_td5.ini.td6_paint_pattern + 1) % TD6_PAT_COUNT;
            s_color_cur_row = TD6_ROW_PATTERN;
            return 1;
        }
        if (my >= TD6_CP_TARGET_Y - 1 && my < TD6_CP_TARGET_Y + 11) {
            s_paint_target ^= 1;
            s_color_cur_row = TD6_ROW_TARGET;
            return 1;
        }
    }
    for (int i = 0; i < TD6_PALETTE_N; i++) {
        int c = i % TD6_CP_COLS, r = i / TD6_CP_COLS;
        int x = TD6_CP_LIST_X + c * (TD6_CP_SW + TD6_CP_GAP);
        int y = TD6_CP_LIST_Y + r * (TD6_CP_SW + TD6_CP_GAP);
        if (mx >= x && mx < x + TD6_CP_SW && my >= y && my < y + TD6_CP_SW) {
            s_color_cur_col = c; s_color_cur_row = TD6_SWATCH_ROW0 + r;
            return 1;
        }
    }
    if (mx >= TD6_CP_MAP_X && mx < TD6_CP_MAP_X + TD6_CP_MAP_W &&
        my >= TD6_CP_MAP_Y && my < TD6_CP_MAP_Y + TD6_CP_MAP_H) {
        int col = (mx - TD6_CP_MAP_X) * TD6_CP_COLS / TD6_CP_MAP_W;
        int row = (my - TD6_CP_MAP_Y) * TD6_CP_MAP_ROWS / TD6_CP_MAP_H;
        if (col >= TD6_CP_COLS)     col = TD6_CP_COLS - 1;
        if (row >= TD6_CP_MAP_ROWS) row = TD6_CP_MAP_ROWS - 1;
        s_color_cur_col = col; s_color_cur_row = TD6_MAP_ROW0 + row;
        return 1;
    }
    return 0;
}

/* Write cup data: sync game state into save module, then write file. */
static int frontend_write_cup_data(void) {
    td5_save_sync_cup_from_game(s_race_within_series);
    int ok = td5_save_write_cup_data(NULL);
    TD5_LOG_I(LOG_TAG, "WriteCupData: result=%d race=%d type=%d",
              ok, s_race_within_series, (int)s_selected_game_type);
    return ok;
}

/* Delete cup data file.
 * [CONFIRMED @ 0x423ACD]: original calls _unlink(CupData.td5) directly in
 * ScreenCupWonDialog case 0. Port delegates to td5_plat_file_delete which
 * wraps DeleteFileA — semantically identical. */
static void frontend_delete_cup_data(void) {
    TD5_LOG_I(LOG_TAG, "frontend_delete_cup_data: removing td5re_cup.ini");
    td5_save_delete_cup_data();
}

/* Cycle s_selected_track by delta, skipping the Drag Strip (schedule index 19)
 * and any track whose level data is absent. One full revolution then give up. */
static void frontend_quickrace_cycle_track(int delta) {
    int track_max = s_total_unlocked_tracks; /* exclusive bound (net incl. TD6 26-36 now) */
    if (track_max <= 0) return;
    int start = s_selected_track;
    int attempts = track_max + 1;
    s_gen_settings_seen = -1;   /* [roam QA] as frontend_cycle_track: a new pick asks for its settings again */
    if (frontend_roam_entry_step_pre(delta)) return;   /* [roam QA] GEOSPATIAL <-> FREE ROAM */
    while (attempts-- > 0) {
        s_selected_track += delta;
        if (s_selected_track < 0) s_selected_track = track_max - 1;
        if (s_selected_track >= track_max) s_selected_track = 0;
        if (frontend_track_excluded_from_selector(s_selected_track)) continue; /* skip drag strip + cups */
        if (frontend_track_level_exists(s_selected_track)) { frontend_roam_entry_step_post(delta); return; }
    }
    s_selected_track = start; /* nothing else available — restore (never lands on drag strip / cup) */
}

/* [round UB] SELECT TRACK's walker in the one-argument form
 * frontend_track_ring_step takes (s_track_max is this screen's exclusive bound). */
static void trksel_cycle_track(int delta) {
    frontend_cycle_track(delta, 0, s_track_max);
}

/* [AUTOTRACK QUICKRACE 2026-09-06] Show the Quick Race AUTO TRACK STUDIO chip
 * only while the AUTO-GENERATED slot is the current pick -- the generator knobs
 * mean nothing on a shipped track. The button always EXISTS (index stability),
 * so this toggles hidden+disabled together: hidden alone would still let
 * keyboard/pad focus land on an invisible row.
 * Cheap enough to call every frame; also called right after creation and after
 * any track change. */
static void frontend_qr_refresh_auto_btn(void) {
    int show;
    if (s_qr_auto_btn < 0) return;
    show = td5_trackgen_is_auto_slot(s_selected_track);
    s_buttons[s_qr_auto_btn].hidden   = show ? 0 : 1;
    s_buttons[s_qr_auto_btn].disabled = show ? 0 : 1;
}

/* [ROUND 1026 L] Is the GEOSPATIAL TRACK GENERATOR button to be shown for the
 * current pick? Only on the generator's own selector entry. The fallback keeps
 * the generator reachable when no real place is registered at all (no entry to
 * cycle onto), exactly as before this round. */
static int frontend_geo_btn_wanted(void) {
    if (td5_trackgen_is_geo_slot(s_selected_track)) return 1;
    return frontend_geo_entry_slot() < 0;
}

/* [ROUND 1030 A2] Mariano: "auto-generated track selector should have below the
 * button saying Settings, and the selection for the Geospatial Track Generator
 * should be the title with a settings button below". On SELECT TRACK and QUICK
 * RACE each generated entry's options button now reads SETTINGS, because the
 * entry itself already names the generator (frontend_get_entry_title in
 * td5_frontend.c). The geo button keeps its full name whenever it is NOT sitting
 * under the geo entry -- the no-place
 * fallback shows it on every track, where "SETTINGS" would not say what it
 * opens. */
static void frontend_btn_set_label(int idx, const char *label) {
    if (idx < 0 || idx >= s_button_count) return;
    strncpy(s_buttons[idx].label, label, sizeof(s_buttons[idx].label) - 1);
    s_buttons[idx].label[sizeof(s_buttons[idx].label) - 1] = '\0';
}

/* Show/hide + label for a GEOSPATIAL TRACK GENERATOR button, shared by the
 * SELECT TRACK and QUICK RACE copies so the two screens cannot drift apart. */
static void frontend_refresh_geo_btn(int idx) {
    int show;
    if (idx < 0) return;
    /* [roam QA] the FREE ROAM entry has no options button: its OK opens its setup */
    show = frontend_geo_btn_wanted() && !frontend_roam_entry_selected();
    s_buttons[idx].hidden   = show ? 0 : 1;
    s_buttons[idx].disabled = show ? 0 : 1;
    /* [roam QA] "in the settings menu rename it to sprint/circuit": the geo entry's button opens the
     * SPRINT / CIRCUIT screen and says so ([integ Q] the no-place fallback too) */
    frontend_btn_set_label(idx, TR("SPRINT / CIRCUIT"));
}

static void frontend_qr_refresh_geo_btn(void) {
    frontend_refresh_geo_btn(s_qr_geo_btn);
}

static void frontend_trksel_refresh_geo_btn(void) {
    frontend_refresh_geo_btn(s_trksel_geo_btn);
}

/* [AUTO TRACK STUDIO TRACK-SELECT 2026-09-12] Same show/hide toggle for the Track
 * Selection screen's AUTO TRACK STUDIO button. Previously that button was created
 * ONLY when the auto slot was already the pick at screen init, so cycling ONTO the
 * auto slot mid-screen left it absent -- it appeared only after a RACE OPTIONS
 * round-trip re-ran trksel_build_main_buttons(). The button is now created
 * unconditionally (index-stable, past the fixed rows) and toggled here on every
 * track change, mirroring the Quick Race chip. hidden+disabled together so
 * keyboard/pad focus can't land on it while off the auto slot. */
static void frontend_trksel_refresh_auto_btn(void) {
    int show;
    if (s_trksel_auto_btn < 0) return;
    show = td5_trackgen_is_auto_slot(s_selected_track);
    s_buttons[s_trksel_auto_btn].hidden   = show ? 0 : 1;
    s_buttons[s_trksel_auto_btn].disabled = show ? 0 : 1;
}

/* Clamp the human/AI counts so 1 <= humans <= 6 and 0 <= opponents <= 6-humans.
 * The counts render as value text to the right of the Players/Opponents buttons
 * (frontend_render_quick_race_overlay), so no button labels are touched here. */
static void frontend_quickrace_clamp_counts(void) {
    if (s_num_human_players < 1) s_num_human_players = 1;
    /* [PORT ENHANCEMENT] up to TD5_MAX_HUMAN_PLAYERS (9) local split-screen humans. */
    if (s_num_human_players > TD5_MAX_HUMAN_PLAYERS) s_num_human_players = TD5_MAX_HUMAN_PLAYERS;
    int opp_max = TD5_MAX_RACER_SLOTS - s_num_human_players;
    if (s_num_ai_opponents < 0) s_num_ai_opponents = 0;
    if (s_num_ai_opponents > opp_max) s_num_ai_opponents = opp_max;

    /* [2026-06-08] AI spectator panes: at most one pane per AI car, and the
     * total panes (humans + spectators) cannot exceed the viewport cap. */
    int spectate_max = TD5_MAX_VIEWPORTS - s_num_human_players;
    if (spectate_max > s_num_ai_opponents) spectate_max = s_num_ai_opponents;
    if (spectate_max < 0) spectate_max = 0;
    if (s_num_spectate_screens < 0) s_num_spectate_screens = 0;
    if (s_num_spectate_screens > spectate_max) s_num_spectate_screens = spectate_max;
}

void Screen_QuickRaceMenu(void) {
    switch (s_inner_state) {
    case 0: /* Init: validate indices, create the 8-row improved layout (row 6 =
            * dev Span Offset, row 7 = OK/Back; dev rows hidden in release) */
        frontend_init_return_screen(TD5_SCREEN_QUICK_RACE);
        TD5_LOG_D(LOG_TAG, "QuickRaceMenu: init");
        /* [Bug B fix 2026-06-21] Normalize the game type to single-race every
         * time the Quick Race menu opens, regardless of entry path. Previously
         * this relied solely on the main-menu "Quick Race" button
         * (td5_fe_menu.c:1042-1043) stamping s_selected_game_type=0 before
         * navigating here; re-entry paths that bypass it (e.g. after a Time
         * Trial, which sets s_selected_game_type=7 + solo_mode_synth=1) left the
         * stale type, so the launched race behaved like a Time Trial.
         * ConfigureGameTypeFlags also clears solo_mode_synth (see its reset
         * block) and re-applies the Quick Race traffic/cop options. */
        if (s_selected_game_type != 0) {
            TD5_LOG_I(LOG_TAG, "QuickRaceMenu: normalizing stale game_type=%d -> 0",
                      s_selected_game_type);
        }
        s_selected_game_type = 0;
        ConfigureGameTypeFlags();
        s_anim_complete = 0;
        /* Load background: same as main menu */
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");

        /* Validate car/track indices; never start on the Drag Strip or a cup
         * (excluded from the selector, see frontend_track_excluded_from_selector). */
        if (s_selected_car < 0) s_selected_car = 0;
        if (s_selected_track < 0) s_selected_track = 0;
        /* [AUTOTRACK QUICKRACE 2026-09-06] The >=26 reset used to fire on the
         * AUTO-GENERATED slot (60) too, so picking it here and re-entering the
         * menu silently bounced the selection back to Moscow -- the auto track
         * was effectively unreachable from Quick Race. Exempt the auto slot; the
         * registry-backed exclusion check on the next line still rejects it if
         * the generator never registered a track there. */
        /* [J8 GEO-PICK 2026-10-03] Exempt every GENERATED slot, not just the auto
         * one: a real place picked here would otherwise bounce back to Moscow on
         * the next entry exactly as the auto track used to. */
        if (s_selected_track >= 26 && !td5_trackgen_is_generated_slot(s_selected_track))
            s_selected_track = 0;
        if (frontend_track_excluded_from_selector(s_selected_track)) s_selected_track = 0;

        /* Improved layout (PORT ENHANCEMENT): caption selectors with the selected
         * value drawn to the RIGHT of each button (value column), plus OK/Back on
         * the bottom row. Rows are uniformly spaced (QR_ROW_Y0 + n*QR_ROW_DY). The
         * Direction row hides on forward-only/circuit tracks. Values are drawn by
         * frontend_render_quick_race_overlay at FE_QR_VALUE_X.
         *
         * [S02 (b) 2026-06-04] These caption rows are NOT marked is_selector: the
         * VectorUI procedural-button path (the default) draws a caption only for
         * non-selector buttons, so flagging them as selectors left the captions
         * blank. They render their captions through the shared fe_draw_text path
         * (same as the Track Selection option rows); the ◄► arrows are still drawn
         * by the explicit fe_draw_option_arrows loop in td5_frontend_render_ui_rects. */
        { int bi;
          frontend_create_button(TR("Car"),             QR_COL_X, QR_ROW_Y(0), QR_BTN_W, 32); /* QR_BTN_CAR */
          frontend_create_button(TR("Track"),           QR_COL_X, QR_ROW_Y(1), QR_BTN_W, 32); /* QR_BTN_TRACK */
          frontend_create_button(TR("Direction"),       QR_COL_X, QR_ROW_Y(2), QR_BTN_W, 32); /* QR_BTN_DIRECTION */
          /* [PORT ENHANCEMENT 2026-06] Quick Race is single-player (driven by the
           * active controller); the Players row is hidden — local multiplayer is
           * the main-menu MULTIPLAYER lobby. The row is still CREATED (to keep the
           * QR_BTN_* indices stable) but hidden, and Opponents/Laps/OK/Back close
           * the gap. */
          bi = frontend_create_button("Players",             QR_COL_X, QR_ROW_Y(3), QR_BTN_W, 32); /* QR_BTN_PLAYERS */
          if (bi >= 0) { s_buttons[bi].hidden = 1; s_buttons[bi].disabled = 1; }
          bi = frontend_create_button("Opponents",      QR_COL_X, QR_ROW_Y(3), QR_BTN_W, 32); /* QR_BTN_OPPONENTS */
          /* [QUICK RACE DEBUG 2026-07-21] Opponents moved to RACE OPTIONS -> hide inline. */
          if (bi >= 0) { s_buttons[bi].hidden = 1; s_buttons[bi].disabled = 1; }
          /* [S02 (c) 2026-06-04] Circuit laps, re-homed here from Game Options.
           * Mirrors the Track Selection laps row; edits s_game_option_laps. */
          frontend_create_button(TR("Laps"),            QR_COL_X, QR_ROW_Y(4), QR_BTN_W, 32); /* QR_BTN_LAPS */
          /* [2026-06-08] AI Screens (dev/profiling): render the first N AI cars
           * each in their own split-screen pane. Dev-only — the row is created
           * for index stability but hidden+disabled in release builds (the
           * SpectateScreens knob is also clamped to 0 there).
           * [PHYSICS 2026-06-26] Moved row 5 -> 6: the new Physics (ARCADE/SIM)
           * row took row 5 (right under Laps). */
          bi = frontend_create_button("AI Screens",        QR_COL_X, QR_ROW_Y(6), QR_BTN_W, 32); /* QR_BTN_SPLITSCREENS */
          /* [QUICK RACE DEBUG 2026-07-21] AI SCREENS moved to RACE OPTIONS (dev) -> hide inline. */
          if (bi >= 0) { s_buttons[bi].hidden = 1; s_buttons[bi].disabled = 1; }
        }
        /* [PHYSICS 2026-06-26] OK/Back moved row 7 -> 8 ("a little lower") so the
         * new Physics row (row 5) + the dev rows (AI Screens 6, Span Offset 7) all
         * fit above them. With QR_ROW_DY=40, row 8 = y=416 (bottom 448). */
        frontend_create_button(SNK_OkButTxt,           QR_COL_X,       QR_ROW_Y(8),  96, 32); /* QR_BTN_OK */
        frontend_create_button(SNK_BackButTxt,         QR_COL_X + 108, QR_ROW_Y(8), 112, 32); /* QR_BTN_BACK */
        /* [2026-06-12] Dev-only toggles to the RIGHT of the Opponents row (y=row3):
         * PlayerIsAI (slot 0 = AI) and AutoThrottle (trace auto-throttle). They sit
         * past the Opponents value column; A/Enter flips them, the label shows state.
         * Created AFTER OK/Back so QR_BTN_OK/BACK indices stay 7/8. Hidden in release. */
        { int bp = frontend_create_button("Player AI", FE_QR_VALUE_X + 24, QR_ROW_Y(3), 134, 32); /* QR_BTN_PLAYERAI */
          int bt = frontend_create_button("Auto-Thr",  FE_QR_VALUE_X + 162, QR_ROW_Y(3), 134, 32); /* QR_BTN_AUTOTHR */
          if (bp >= 0) snprintf(s_buttons[bp].label, sizeof s_buttons[bp].label,
                                TR("Player AI: %s"), g_td5.ini.player_is_ai ? TR("ON") : TR("OFF"));
          if (bt >= 0) snprintf(s_buttons[bt].label, sizeof s_buttons[bt].label,
                                TR("Auto-Thr: %s"), g_td5.ini.auto_throttle ? TR("ON") : TR("OFF"));
          /* [QUICK RACE DEBUG 2026-07-21] PLAYER AI + AUTO-THROTTLE moved to RACE
           * OPTIONS (dev) -> hide inline. */
          if (bp >= 0) { s_buttons[bp].hidden = 1; s_buttons[bp].disabled = 1; }
          if (bt >= 0) { s_buttons[bt].hidden = 1; s_buttons[bt].disabled = 1; }
        }
        /* [2026-06-15 TASK A1] Dev-only "Span Offset" click-to-type button on its
         * OWN row below the "AI Screens" row. Created LAST so QR_BTN_OK/BACK/
         * PLAYERAI/AUTOTHR indices stay 7/8/9/10. Activating it toggles the span
         * input-active state (frontend_qr_span_toggle_active in td5_frontend.c,
         * which owns the editable buffer + the value/caret render). Hidden+disabled
         * in release; also gated by the existing TD5RE_DEV_SPAN_FIELD knob via the
         * widget render path.
         * [PHYSICS 2026-06-26] Moved row 6 -> 7 (Physics took row 5, AI Screens 6). */
        { int bs = frontend_create_button("Span Offset", QR_COL_X, QR_ROW_Y(7), QR_BTN_W, 32); /* QR_BTN_SPAN */
          /* [QUICK RACE DEBUG 2026-07-21] SPAN OFFSET moved to RACE OPTIONS (dev)
           * -> hide the inline click-to-type row. */
          if (bs >= 0) { s_buttons[bs].hidden = 1; s_buttons[bs].disabled = 1; }
        }

        /* [round UB 2026-11-08] Slots 12 / 13 were the RANDOMIZE buttons. RANDOM
         * is the entry LEFT of the first car / track now (frontend_car_ring_step,
         * frontend_track_ring_step); the slots stay, hidden and disabled, so every
         * later QR_BTN_* index holds. */
        {
            int r12 = frontend_create_button("", QR_COL_X, QR_ROW_Y(0), 8, 32); /* QR_BTN_RETIRED_12 */
            int r13 = frontend_create_button("", QR_COL_X, QR_ROW_Y(1), 8, 32); /* QR_BTN_RETIRED_13 */
            if (r12 >= 0) { s_buttons[r12].hidden = 1; s_buttons[r12].disabled = 1; }
            if (r13 >= 0) { s_buttons[r13].hidden = 1; s_buttons[r13].disabled = 1; }
        }

        /* [PHYSICS 2026-06-26 / RETIRED 2026-09-29] This slot used to be the
         * ARCADE / SIMULATION (DYNAMICS) selector. DYNAMICS is gone — arcade is
         * the only vehicle model — but the button is still CREATED, hidden and
         * disabled, purely to keep index QR_BTN_PHYSICS=14 occupied so
         * QR_BTN_RACEOPTS stays at 15 and every hard-coded index above holds. */
        { int bph = frontend_create_button("Physics", QR_COL_X, QR_ROW_Y(5), QR_BTN_W, 32); /* QR_BTN_PHYSICS */
          if (bph >= 0) { s_buttons[bph].hidden = 1; s_buttons[bph].disabled = 1; }
        }
        /* [QUICK RACE DEBUG 2026-07-21] RACE OPTIONS entry (created LAST, index
         * QR_BTN_RACEOPTS=15). Opens the dynamic RACE OPTIONS screen with the
         * quick-race context: opponents / physics / traffic / police / ... plus the
         * dev debug rows (PLAYER AI, AUTO-THROTTLE, AI SCREENS, SPAN OFFSET,
         * GAME SPEED, END AT CHKPT). */
        frontend_create_button(SNK_RaceOptionsButTxt, QR_COL_X, QR_ROW_Y(5), QR_BTN_W, 32); /* QR_BTN_RACEOPTS */

        /* [AUTOTRACK QUICKRACE 2026-09-06] AUTO TRACK STUDIO chip, mirroring the
         * one Track Selection grows when the AUTO-GENERATED slot is picked
         * (s_trksel_auto_btn). Created LAST and UNCONDITIONALLY so every
         * hard-coded QR_BTN_* index above stays put; unlike track-select -- which
         * rebuilds its whole button list on every track change -- Quick Race
         * cycles the track in place, so visibility is refreshed per frame by
         * frontend_qr_refresh_auto_btn() instead of at creation time. Row 6 is
         * free (the AI Screens row that lives there is hidden).
         * [ROUND 1030 A2] Labelled SETTINGS, as on SELECT TRACK: it only shows
         * on the AUTO-GENERATED TRACK entry, which already names the studio. */
        s_qr_auto_btn = frontend_create_button(TR("SETTINGS"),
                                               QR_COL_X, QR_ROW_Y(6), QR_BTN_W, 32);
        frontend_qr_refresh_auto_btn();
        /* [ROUND 1026 L] GEOSPATIAL TRACK GENERATOR chip on the same row: Quick
         * Race had no way into the generator at all. Created after the studio
         * chip so no existing index moves; the label is long for 208 px, the
         * shared button loop condenses it (fe_fit_text_scale).
         * [ROUND 1030 A2] frontend_qr_refresh_geo_btn relabels it SETTINGS while
         * the geo entry is the pick (same rule as SELECT TRACK). */
        s_qr_geo_btn = frontend_create_button(TR("SPRINT / CIRCUIT"),
                                              QR_COL_X, QR_ROW_Y(6), QR_BTN_W, 32);
        frontend_qr_refresh_geo_btn();

        /* Reset direction to Forwards on entry (matches TrackSelection); hide the
         * toggle on forward-only/circuit tracks (caption stays "Direction" —
         * manage_label=0). Clamp the player/opponent counts. */
        s_track_direction = 0;
        frontend_update_direction_button_visibility(QR_BTN_DIRECTION, 0);
        /* Hide the Laps row on point-to-point tracks (no laps); show on circuits. */
        frontend_update_laps_button_visibility(QR_BTN_LAPS);
        frontend_random_track_rows(QR_BTN_DIRECTION, QR_BTN_LAPS);   /* [round UB] */
        frontend_quickrace_clamp_counts();

        /* Mouse-interactive screen: restore the cursor in case the prior screen
         * (pad-driven MP grid, harness StartScreen jump) left it hidden.
         * [cursor-fix 2026-06-12] */
        frontend_set_cursor_visible(1);

        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: /* Present + reset counter */
    case 2:
        frontend_present_buffer();
        s_anim_tick = 0;
        s_inner_state++;
        break;

    case 3: /* Slide-in: 39 frames */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;

    case 4: /* Interactive: cycle car/track/direction/players/opponents, OK/Back */
        /* [hold-to-scroll on Quick Race 2026-06-16] Re-synthesize LEFT/RIGHT
         * auto-repeat while a value-cycling row is focused so HOLDING ◄► keeps
         * cycling, exactly like the car-select selector (reuses the same
         * frontend_carsel_hold_repeat / TD5RE_CARSEL_HOLD). Plain ◄► only — SHIFT
         * here is the horizontal focus-move, so skip while SHIFT is held; DIRECTION
         * is a toggle (not a cycler) and is excluded. */
        if (s_anim_complete && s_button_index < 0 &&
            !(td5_plat_input_key_pressed(0x2A) || td5_plat_input_key_pressed(0x36))) {
            int sb = s_selected_button;
            if (sb == QR_BTN_CAR || sb == QR_BTN_TRACK || sb == QR_BTN_OPPONENTS ||
                sb == QR_BTN_PLAYERS || sb == QR_BTN_LAPS || sb == QR_BTN_SPLITSCREENS) {
                int rep = frontend_carsel_hold_repeat();
                if (rep) { s_arrow_input |= rep; s_input_ready = 1; }
            }
        }
        if (s_input_ready) {
            int delta = frontend_option_delta();
            int selected_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            if (selected_button == QR_BTN_CAR && delta != 0) {
                /* Cycle car. TD6 cars (37-75) are included; locked TD5 cars and
                 * police are skipped; the result is always a valid index, so the
                 * old off-by-one "UNKNOWN CAR" entry (index == unlocked count) is
                 * gone. */
                /* [round UB] RANDOM sits LEFT of the first car (the Viper). */
                frontend_car_ring_step(delta, 0, TD5_CAR_COUNT - 1);
                TD5_LOG_I(LOG_TAG, "QuickRace car cycle: %s",
                          s_car_random ? "RANDOM" : frontend_get_car_display_name(s_selected_car));
                frontend_play_sfx(2); /* ping2.wav cycle */
            }

            if (selected_button == QR_BTN_TRACK && delta != 0) {
                /* Cycle track, skipping Drag Strip (index 19) + absent levels.
                 * [round UB] RANDOM sits LEFT of the first track (Moscow). */
                frontend_track_ring_step(delta, frontend_quickrace_cycle_track,
                                         s_total_unlocked_tracks);
                /* Re-evaluate the Direction toggle + Laps row for the new track. */
                frontend_update_direction_button_visibility(QR_BTN_DIRECTION, 0);
                frontend_update_laps_button_visibility(QR_BTN_LAPS);
                frontend_random_track_rows(QR_BTN_DIRECTION, QR_BTN_LAPS);
                /* [AUTOTRACK QUICKRACE 2026-09-06] Grow/drop the STUDIO chip with
                 * the new pick, same as the other track-dependent rows above. */
                frontend_qr_refresh_auto_btn();
                frontend_qr_refresh_geo_btn();
                TD5_LOG_I(LOG_TAG, "QuickRace track cycle: s_selected_track=%d level=%d name=%s",
                          s_selected_track, td5_asset_level_number(s_selected_track),
                          s_track_random ? "RANDOM" : frontend_get_track_name(s_selected_track));
                frontend_play_sfx(2); /* ping2.wav cycle */
            }

            /* Direction toggle: 0=Forwards, 1=Backwards. Inert (and hidden) on
             * forward-only/circuit tracks. Responds to either arrow or button
             * press (mirrors TrackSelection 0x00427630 button-1 behavior). The
             * value renders to the right of the button (caption stays "Direction"). */
            if (selected_button == QR_BTN_DIRECTION && !s_buttons[QR_BTN_DIRECTION].hidden &&
                (delta != 0 || s_button_index == QR_BTN_DIRECTION)) {
                s_track_direction = !s_track_direction;
                frontend_play_sfx(2);
            }

            /* Players (human) count: 1..6. Increasing past the 6-racer cap auto-
             * reduces Opponents (handled in frontend_quickrace_clamp_counts). */
            if (selected_button == QR_BTN_PLAYERS && delta != 0) {
                s_num_human_players += delta;
                frontend_quickrace_clamp_counts();
                frontend_play_sfx(2);
            }

            /* Opponents (AI) count: 0..(6 - humans). */
            if (selected_button == QR_BTN_OPPONENTS && delta != 0) {
                s_num_ai_opponents += delta;
                frontend_quickrace_clamp_counts();
                frontend_play_sfx(2);
            }

            /* [S02 (c) 2026-06-04] Circuit laps (re-homed from Game Options).
             * Stored 0..9, displayed value+1 (so 1..10 laps); race setup reads
             * g_td5.circuit_lap_count = s_game_option_laps + 1. Matches the Track
             * Selection laps row's range. */
            if (selected_button == QR_BTN_LAPS && !s_buttons[QR_BTN_LAPS].hidden &&
                delta != 0) {
                s_game_option_laps += delta;
                if (s_game_option_laps < 0) s_game_option_laps = 0;
                if (s_game_option_laps > 9) s_game_option_laps = 9;
                frontend_play_sfx(2);
            }

            /* [2026-06-08] AI Screens (dev/profiling): 0..min(opponents,
             * TD5_MAX_VIEWPORTS-1). Each step adds an AI car to its own pane.
             * Hidden+disabled in release (see case-0 creation). */
            if (selected_button == QR_BTN_SPLITSCREENS &&
                !s_buttons[QR_BTN_SPLITSCREENS].hidden && delta != 0) {
                s_num_spectate_screens += delta;
                frontend_quickrace_clamp_counts();
                frontend_play_sfx(2);
            }

            /* [2026-06-12] Dev toggles (right of Opponents row): flip on A/Enter.
             * Apply live to g_td5.ini (read at race start) + refresh the label. */
            if (s_button_index == QR_BTN_PLAYERAI && s_button_count > QR_BTN_PLAYERAI &&
                !s_buttons[QR_BTN_PLAYERAI].hidden) {
                g_td5.ini.player_is_ai = !g_td5.ini.player_is_ai;
                snprintf(s_buttons[QR_BTN_PLAYERAI].label, sizeof s_buttons[QR_BTN_PLAYERAI].label,
                         TR("Player AI: %s"), g_td5.ini.player_is_ai ? TR("ON") : TR("OFF"));
                frontend_play_sfx(2);
                TD5_LOG_I(LOG_TAG, "QuickRace dev toggle: PlayerIsAI=%d", g_td5.ini.player_is_ai);
            }
            if (s_button_index == QR_BTN_AUTOTHR && s_button_count > QR_BTN_AUTOTHR &&
                !s_buttons[QR_BTN_AUTOTHR].hidden) {
                g_td5.ini.auto_throttle = !g_td5.ini.auto_throttle;
                snprintf(s_buttons[QR_BTN_AUTOTHR].label, sizeof s_buttons[QR_BTN_AUTOTHR].label,
                         TR("Auto-Thr: %s"), g_td5.ini.auto_throttle ? TR("ON") : TR("OFF"));
                frontend_play_sfx(2);
                TD5_LOG_I(LOG_TAG, "QuickRace dev toggle: AutoThrottle=%d", g_td5.ini.auto_throttle);
            }

#ifndef TD5RE_RELEASE
            /* [2026-06-15 TASK A1] Dev "Span Offset" button: A/Enter (or a click)
             * toggles the click-to-type input-active state. While active, the
             * widget render path captures typed digits/backspace/'-' into the span
             * buffer and commits live to g_td5.ini.start_span_offset; pressing
             * A/Enter again deactivates (commits). State + buffer + render live in
             * td5_frontend.c (frontend_qr_span_toggle_active). */
            if (s_button_index == QR_BTN_SPAN && s_button_count > QR_BTN_SPAN &&
                !s_buttons[QR_BTN_SPAN].hidden) {
                frontend_qr_span_toggle_active();
            }
#endif

            /* [AUTOTRACK QUICKRACE 2026-09-06] AUTO TRACK STUDIO. Same
             * focus-agreement guard the track-select chip uses (s_trksel_auto_btn):
             * this button is created past the fixed rows, so in a flow with fewer
             * buttons a stray s_button_index could alias it and open the screen on
             * a focus change. Record the parent so BACK/OK in the studio return
             * HERE rather than to track-select. */
            if (s_qr_auto_btn >= 0 &&
                s_button_index == s_qr_auto_btn &&
                s_selected_button == s_qr_auto_btn &&
                !s_buttons[s_qr_auto_btn].disabled) {
                frontend_play_sfx(3);
                s_gen_settings_seen = s_selected_track;
                s_at_parent_screen = TD5_SCREEN_QUICK_RACE;
                td5_frontend_set_screen(TD5_SCREEN_AUTOTRACK_OPTIONS);
                return;
            }

            /* [ROUND 1026 L] GEOSPATIAL TRACK GENERATOR chip. Same focus-agreement
             * guard as the studio chip; BACK and BUILD return HERE. */
            if (s_qr_geo_btn >= 0 &&
                s_button_index == s_qr_geo_btn &&
                s_selected_button == s_qr_geo_btn &&
                !s_buttons[s_qr_geo_btn].disabled) {
                frontend_play_sfx(3);
                s_gen_settings_seen = s_selected_track;
                frontend_geo_generator_set_parent(TD5_SCREEN_QUICK_RACE);
                td5_frontend_set_screen(TD5_SCREEN_GEO_GENERATOR);
                return;
            }

            /* [QUICK RACE DEBUG 2026-07-21] RACE OPTIONS button opens the dynamic
             * RACE OPTIONS screen (quick-race context); OK/BACK there return to
             * Quick Race (no launch — Quick Race's own OK launches). */
            if (s_button_index == QR_BTN_RACEOPTS && s_button_count > QR_BTN_RACEOPTS) {
                raceopts_open(TD5_SCREEN_QUICK_RACE, 0, RO_BACK_PARENT);
                return;
            }

            if (s_button_index == QR_BTN_OK) {
                if (frontend_roam_entry_selected()) {   /* [roam QA] FREE ROAM: its setup, the car is this screen's */
                    if (frontend_local_mp()) {          /* [roam RA] FREE ROAM is single player (the subline says so) */
                        frontend_play_sfx(10);
                        TD5_LOG_I(LOG_TAG, "FREE ROAM entry: refused, %d humans (free roam is single player)", s_num_human_players);
                        return;
                    }
                    s_car_chosen = 1;
                    frontend_roam_entry_open(TD5_SCREEN_QUICK_RACE);
                    return;
                }
                if (frontend_gen_ok_to_settings(TD5_SCREEN_QUICK_RACE)) return;   /* [roam HA] */
                /* Block if car or track is locked */
                int car_locked = (!s_cheat_unlock_all && !s_network_active &&
                                  s_selected_car >= 0 && s_selected_car < 37 &&
                                  s_car_lock_table[s_selected_car] != 0);
                int track_locked = (!s_cheat_unlock_all && !s_network_active &&
                                    s_selected_track >= 0 && s_selected_track < 37 &&
                                    s_track_lock_table[s_selected_track] != 0);
                /* [F11b] the GEOSPATIAL entry: a city race (single player) or the strip built
                 * on demand (local multiplayer); refused when neither can start */
                if (car_locked || track_locked || !frontend_geo_entry_on_ok()) {
                    frontend_play_sfx(10); /* rejection */
                } else {
                    /* Commit the selected direction; counts are read by
                     * frontend_init_race_schedule (gated to Quick Race). */
                    g_td5.reverse_direction = s_track_direction;
                    /* [S02 (c) 2026-06-04] Persist the lap choice (re-homed from
                     * Game Options' OK, which no longer owns this setting). */
                    g_td5.ini.laps = s_game_option_laps;
                    td5_ini_persist_options();
                    s_car_chosen = 1;   /* [roam HA] Quick Race picks its car on this screen */
                    /* [F11a] the GEOSPATIAL entry races in the city (no-op otherwise) */
                    if (frontend_geo_entry_launch_roam(s_num_ai_opponents))
                        g_td5.reverse_direction = 0;
                    TD5_LOG_I(LOG_TAG,
                              "QuickRace OK: track=%d dir=%s humans=%d opponents=%d laps=%d",
                              s_selected_track, s_track_direction ? "Backwards" : "Forwards",
                              s_num_human_players, s_num_ai_opponents, s_game_option_laps + 1);
                    s_return_screen = -1; /* launch race */
                    s_inner_state = 5;
                }
            }
            if (s_button_index == QR_BTN_BACK) {
                s_gen_settings_seen = -1;
                s_return_screen = TD5_SCREEN_MAIN_MENU;
                s_inner_state = 5;
            }
        }
        break;

    case 5: /* Prep slide-out */
        frontend_set_cursor_visible(0);
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 6;
        break;

    case 6: /* Slide-out: ~500ms, then dispatch */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            if (s_return_screen == -1) {
                /* Start race */
                frontend_init_race_schedule();
                frontend_init_display_mode_state();
            } else {
                td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
            }
        }
        break;
    }
}

/* This player's navigation bits (same encoding as the platform nav helpers:
 * 1 LEFT 2 RIGHT 4 UP 8 DOWN 0x10 A/confirm 0x20 B/back). Joystick players poll
 * their own device through the shared scan handle; the keyboard player (device 0)
 * reads arrows + Enter/Esc directly. */
uint32_t mp_simul_player_nav(int player) {
    int dev = s_mp_join_device[player];
    uint32_t b = 0;
    /* [MP AI TEST PLAYERS 2026-06-25] Simulated AI slots have no device (sentinel
     * -1) — return no input. Without this guard their dev<0 falls through to the
     * keyboard reads below, so the human's keyboard would drive EVERY AI pane. */
    if (s_mp_slot_is_ai[player]) return 0;
    /* [CHAOS CO-OP 2026-09-29] Once the CHAOS TEAMS board is committed the flow
     * runs on TWO panes (one per team car) while the JOIN map still holds 4/6/8
     * seats, so pane p must read the device of team p's ROW-0 seat instead of
     * join slot p. Re-mapping here (rather than rewriting s_mp_join_device)
     * keeps the full roster intact for a step back to the board / lobby. */
    if (player >= 0 && player < TD5_CHAOS_TEAMS && frontend_chaos_pending())
        dev = frontend_chaos_pane_device(player);
    if (dev > 0) return td5_plat_input_device_nav(dev);
    if (td5_plat_input_key_pressed(0xCB)) b |= 1;     /* Left          */
    if (td5_plat_input_key_pressed(0xCD)) b |= 2;     /* Right         */
    if (td5_plat_input_key_pressed(0xC8)) b |= 4;     /* Up            */
    if (td5_plat_input_key_pressed(0xD0)) b |= 8;     /* Down          */
    if (td5_plat_input_key_pressed(0x1C) || td5_plat_input_key_pressed(0x39)) b |= 0x10; /* Enter/Space */
    if (td5_plat_input_key_pressed(0x0E)) b |= 0x20;  /* Backspace = back (ESC handled globally) */
    /* [HOST CAR OPTIONS 2026-06-28] TAB raises the host-only set-all-cars menu on
     * the keyboard, mirroring the pad's X (0x80). Acted on only for slot 0 (host)
     * at the use-site, so mapping it for any keyboard pane here is harmless. */
    if (td5_plat_input_key_pressed(0x0F)) b |= 0x80;  /* Tab = host options (keyboard) */
    return b;
}

/* Release a pane's cached surface handle, but only if no OTHER pane currently
 * aliases it — the surface cache dedups identical car+paint loads, so two panes
 * picking the same car share one handle. Sets the slot to 0. */
static void mp_simul_drop_handle(int *cache, int player, int n) {
    int old = cache[player];
    if (old > 0) {
        int q, shared = 0;
        for (q = 0; q < n; q++)
            if (q != player && cache[q] == old) { shared = 1; break; }
        if (!shared) frontend_release_surface(old);
    }
    cache[player] = 0;
}

/* ====================================================================== *
 * [PROFILE CAR COLOUR 2026-06-30] Auto-default a paintable car to the player's
 * PROFILE colour (their MP identity accent). TD6 cars take the EXACT accent RGB
 * as their body tint; TD5 cars SNAP to whichever of their 4 baked paint schemes
 * is closest to the accent. Applied as a DEFAULT only — once the player manually
 * cycles PAINT the per-player override flag latches and the auto-default no
 * longer touches that player's car for the rest of the flow.
 * Knob TD5RE_PROFILE_CAR_COLOUR (default on). No original-binary basis: the
 * profile system is a port enhancement.
 * ====================================================================== */
/* 1 = player hand-picked paint/colour this flow (suppresses the auto-default).
 * Reset per fresh race in frontend_mp_flow_reset; persists across a BACK/forward
 * within a flow so a manual pick survives re-entering the grid. */
static int s_mp_car_color_user_set[TD5_MAX_HUMAN_PLAYERS];

static int profile_car_color_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_PROFILE_CAR_COLOUR");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "Profile car-colour default %s (TD5RE_PROFILE_CAR_COLOUR=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

/* Squared RGB distance between two 0xRRGGBB colours. */
static long fe_rgb_dist2(uint32_t a, uint32_t b) {
    long dr = (long)((a >> 16) & 0xFF) - (long)((b >> 16) & 0xFF);
    long dg = (long)((a >>  8) & 0xFF) - (long)((b >>  8) & 0xFF);
    long db = (long)( a        & 0xFF) - (long)( b        & 0xFF);
    return dr*dr + dg*dg + db*db;
}

/* Nearest swatch index in the 16-entry TD6 body palette to `rgb` (so the paint
 * cycler resumes from a sensible cursor after an exact accent tint is applied). */
static int mp_nearest_td6_palette_idx(uint32_t rgb) {
    int k, best = 0; long bd = -1;
    for (k = 0; k < TD6_PALETTE_N; k++) {
        long d = fe_rgb_dist2((uint32_t)s_td6_palette[k] & 0x00FFFFFFu, rgb & 0x00FFFFFFu);
        if (bd < 0 || d < bd) { bd = d; best = k; }
    }
    return best;
}

/* Representative body colour of a TD5 car's paint scheme `paint` (0..3), cached.
 * Computed once by decoding CarPic<paint>.tga (blue preview background keyed to
 * alpha 0) and averaging the opaque body texels, skipping near-black shadows /
 * near-white glass+highlights so the result tracks the body livery rather than
 * trim. Returns 0xRRGGBB, or TD5_PAINT_REP_NONE if the preview couldn't decode. */
#define TD5_PAINT_REP_NONE   0xFFFFFFFFu
#define TD5_PAINT_REP_UNCOMP 0xFFFFFFFEu
static uint32_t s_td5_paint_rep[TD5_BASE_CAR_COUNT][4];
static int      s_td5_paint_rep_ready;
static uint32_t td5_paint_rep_color(int car, int paint) {
    char png_path[256], entry[32];
    void *pixels = NULL;
    int w = 0, h = 0, i, n;
    uint64_t sr = 0, sg = 0, sb = 0; long cnt = 0;
    if (!s_td5_paint_rep_ready) {
        int c, q;
        for (c = 0; c < TD5_BASE_CAR_COUNT; c++)
            for (q = 0; q < 4; q++) s_td5_paint_rep[c][q] = TD5_PAINT_REP_UNCOMP;
        s_td5_paint_rep_ready = 1;
    }
    if (car < 0 || car >= TD5_BASE_CAR_COUNT) return TD5_PAINT_REP_NONE;
    paint &= 3;
    if (s_td5_paint_rep[car][paint] != TD5_PAINT_REP_UNCOMP)
        return s_td5_paint_rep[car][paint];            /* cached (real or NONE) */
    s_td5_paint_rep[car][paint] = TD5_PAINT_REP_NONE;  /* cache failure unless we overwrite */
    if (!s_car_zip_paths[car]) return TD5_PAINT_REP_NONE;
    snprintf(entry, sizeof(entry), "CarPic%d.tga", paint);
    if (!td5_asset_resolve_png_path(entry, s_car_zip_paths[car], png_path, sizeof(png_path)))
        return TD5_PAINT_REP_NONE;
    if (!td5_asset_load_png_to_buffer(png_path, TD5_COLORKEY_BLUE88, &pixels, &w, &h) || !pixels)
        return TD5_PAINT_REP_NONE;
    n = w * h;
    {
        const uint8_t *px = (const uint8_t *)pixels;   /* BGRA32 */
        for (i = 0; i < n; i++) {
            uint8_t b = px[i*4+0], g = px[i*4+1], r = px[i*4+2], a = px[i*4+3];
            int sum;
            if (a == 0) continue;                        /* keyed-out background */
            sum = (int)r + g + b;
            if (sum < 48) continue;                      /* shadow / tyre */
            if (r > 240 && g > 240 && b > 240) continue; /* glass / highlight */
            sr += r; sg += g; sb += b; cnt++;
        }
    }
    free(pixels);
    if (cnt <= 0) return TD5_PAINT_REP_NONE;
    s_td5_paint_rep[car][paint] = ((uint32_t)(sr / (uint64_t)cnt) << 16) |
                                  ((uint32_t)(sg / (uint64_t)cnt) <<  8) |
                                   (uint32_t)(sb / (uint64_t)cnt);
    return s_td5_paint_rep[car][paint];
}

/* Index (0..3) of the TD5 paint whose representative body colour is closest to
 * `target` (0xRRGGBB); falls back to paint 0 if none decode. */
static int td5_nearest_paint(int car, uint32_t target) {
    int paint, best = -1; long bd = -1;
    for (paint = 0; paint < 4; paint++) {
        uint32_t rep = td5_paint_rep_color(car, paint);
        long d;
        if (rep == TD5_PAINT_REP_NONE) continue;
        d = fe_rgb_dist2(rep, target & 0x00FFFFFFu);
        if (bd < 0 || d < bd) { bd = d; best = paint; }
    }
    return (best >= 0) ? best : 0;
}

/* Default player p's paintable car to its PROFILE colour (accent). No-op if the
 * player manually picked a colour/paint this flow, has no profile colour, is an
 * AI pane, or the current car isn't paintable. */
static void mp_apply_profile_car_color(int p) {
    int car;
    uint32_t accent;
    if (!profile_car_color_enabled()) return;
    if (p < 0 || p >= TD5_MAX_HUMAN_PLAYERS) return;
    if (s_mp_slot_is_ai[p]) return;
    if (s_mp_car_color_user_set[p]) return;            /* respect a manual pick */
    accent = (uint32_t)s_mp_player_accent[p] & 0x00FFFFFFu;
    if (accent == 0) return;                           /* no profile colour set */
    car = s_mp_player_car[p];
    /* [TD5 CAR PAINT 2026-09-29] A car on the free colour picker takes the
     * profile accent EXACTLY — that now includes an original car with a paint
     * bake, which used to be snapped to whichever of its four schemes was
     * nearest. Cars without a bake keep the nearest-scheme snap. */
    if (frontend_car_paintable(car)) {
        s_mp_player_color[p]     = (int)accent;        /* exact body tint */
        s_mp_player_color_idx[p] = mp_nearest_td6_palette_idx(accent);
        TD5_LOG_I(LOG_TAG, "Profile car-colour: P%d car=%d exact 0x%06X", p, car, accent);
    } else if (frontend_car_is_td6(car)) {
        return;                                        /* TD6 cop / non-paintable */
    } else {
        if (!frontend_car_has_paint(car)) return;      /* TD5 special / police */
        s_mp_player_paint[p] = td5_nearest_paint(car, accent);
        TD5_LOG_I(LOG_TAG, "Profile car-colour: P%d car=%d TD5 nearest paint=%d (accent 0x%06X)",
                  p, car, s_mp_player_paint[p], accent);
    }
}

/* [TD5 CAR PAINT 2026-09-29] Latch "the player has chosen a colour". A ported
 * TD6 car has always taken the INI colour unconditionally, so this changes
 * nothing for it. An ORIGINAL car with a paint bake needs the latch: for those
 * the INI colour on its own cannot be told apart from "never opened the picker"
 * (it defaults to red), and the car must keep its factory paint until a colour
 * is really chosen. Persisted by the td5_ini_persist_options() that follows,
 * so the choice survives a relaunch. */
static void sp_mark_paint_chosen(void) {
    g_td5.ini.paint_active = 1;
}

/* (Re)load a pane's carpic preview + body-paint overlay for its current
 * car/paint. Loads the new handle BEFORE dropping the old one so the loader
 * can't reuse the old slot mid-swap. A car on the free colour picker (ported
 * TD6, or [TD5 CAR PAINT 2026-09-29] an original car with a paint bake) has no
 * scheme index: its base carpic is always 0, with the body drawn by the overlay. */
static void mp_simul_refresh_pane(int player) {
    int n = s_num_human_players;
    int car = s_mp_player_car[player];
    int picker = frontend_car_is_td6(car) || frontend_car_paintable(car);
    int paint = picker ? 0 : s_mp_player_paint[player];
    int prev_h = frontend_load_car_preview_surface(car, paint);
    int over_h = frontend_car_paintable(car)
                 ? frontend_load_car_paint_overlay_surface(car) : 0;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    if (s_mp_pane_preview[player] != prev_h) {
        mp_simul_drop_handle(s_mp_pane_preview, player, n);
        s_mp_pane_preview[player] = prev_h;
    }
    if (s_mp_pane_overlay[player] != over_h) {
        mp_simul_drop_handle(s_mp_pane_overlay, player, n);
        s_mp_pane_overlay[player] = over_h;
    }
}

/* Free every pane's cached surfaces (on commit / cancel). */
static void mp_simul_free_all_panes(int n) {
    int p;
    for (p = 0; p < n; p++) {
        mp_simul_drop_handle(s_mp_pane_preview, p, n);
        mp_simul_drop_handle(s_mp_pane_overlay, p, n);
    }
}

/* Cycle a pane's paint/colour by `step` (+1/-1). TD6 cars walk the body-colour
 * palette; TD5 cars cycle their 4 paint schemes (no-op for paintless cars).
 * `sfx`=0 mutes the cycle ping — hold-to-repeat (Task #7) passes 0 so the sound
 * plays only on the initial press, not at the repeat rate while held. */
static void mp_simul_cycle_paint(int p, int step, int sfx) {
    int car = s_mp_player_car[p];
    if (frontend_car_paintable(car)) {
        int idx = s_mp_player_color_idx[p] + step;
        if (idx < 0) idx = TD6_PALETTE_N - 1;
        if (idx >= TD6_PALETTE_N) idx = 0;
        s_mp_player_color_idx[p] = idx;
        s_mp_player_color[p]     = (int)s_td6_palette[idx];
        s_mp_car_color_user_set[p] = 1;   /* [PROFILE CAR COLOUR] manual pick latches */
        if (sfx) frontend_play_sfx(2);
    } else if (!frontend_car_is_td6(car) && frontend_car_has_paint(car)) {
        int pa = s_mp_player_paint[p] + step;
        if (pa < 0) pa = 3;
        if (pa > 3) pa = 0;
        s_mp_player_paint[p] = pa;
        s_mp_car_color_user_set[p] = 1;   /* [PROFILE CAR COLOUR] manual pick latches */
        mp_simul_refresh_pane(p);
        if (sfx) frontend_play_sfx(2);
    }
}

/* [MP COP CHASE 2026-06-24] Is pane `p` a COP? True for a cop-chase race with a
 * HUMAN cop on this player's slot. When the cop is AI, every human evades, so all
 * panes are suspects. [multi-cop] Reads cop_slot_mask so EVERY player who chose COP
 * (not just the first) gets the police roster; falls back to the single cop_slot
 * when the mask is 0 (role screen skipped on a back/re-entry). Reads the raw config
 * directly — this runs in the frontend, before wanted_mode_enabled is set, so it
 * cannot route through td5_game_cop_chase_is_cop (which gates on a live race). */
static int mp_simul_pane_is_cop(int p) {
    if (g_td5.mp_mode_config.mode != TD5_MP_MODE_COP_CHASE) return 0;
    if (g_td5.mp_mode_config.cop_is_ai) return 0;
    if (p < 0 || p >= 32) return 0;
    int mask = g_td5.mp_mode_config.cop_slot_mask;
    if (mask != 0) return (mask >> p) & 1;
    return p == g_td5.mp_mode_config.cop_slot;
}

/* Does car index `car` belong in pane `p`'s role roster?  Independent of
 * s_selected_game_type (the MP flow does not reliably stamp game_type==8), so
 * cop panes test frontend_car_is_cop() directly. Suspect panes accept any
 * non-police civilian index (TD5 0-32 + TD6 37-75 + custom), skipping the
 * locked-TD5/police gap; full-roster panes fall back to frontend_car_selectable. */
static int mp_simul_carsel_valid(int p, int car) {
    int lo = s_mp_player_roster_min[p], hi = s_mp_player_roster_max[p];
    if (car < lo || car > hi) return 0;
    if (s_mp_player_roster_cop[p]) return frontend_car_is_cop(car);     /* police only */
    /* Suspect: any non-police CIVILIAN car — unlocked TD5 (0..cap) PLUS all TD6
     * (37-75) and custom (76+). Skips the locked-TD5/police gap (33-36) and the
     * TD6 cop cars. Mirrors frontend_car_selectable's non-cop-chase branch but is
     * INDEPENDENT of s_selected_game_type: the MP flow doesn't reliably stamp
     * game_type==8, and that branch would otherwise wrongly force cops-only here. */
    if (frontend_car_is_cop(car)) return 0;                            /* no police */
    if (car >= TD5_BASE_CAR_COUNT) return 1;                           /* TD6 + custom */
    return car <= frontend_td5_car_cap_inclusive();                    /* unlocked TD5 */
}

/* Step pane `p`'s selected car by `delta`, wrapping inside its role roster and
 * skipping indices that don't match the role (e.g. the cop pane skips the 37-45
 * non-police gap). Never returns an out-of-range / wrong-role index. */
static int mp_simul_carsel_step(int p, int cur, int delta) {
    int lo = s_mp_player_roster_min[p], hi = s_mp_player_roster_max[p];
    int span = hi - lo + 1;
    if (span <= 0) return cur;
    for (int k = 0; k < span; k++) {
        cur += delta;
        if (cur < lo) cur = hi;
        if (cur > hi) cur = lo;
        if (mp_simul_carsel_valid(p, cur)) return cur;
    }
    return cur;
}

/* Resolve pane `p`'s role roster bounds + cop flag into the per-pane arrays. */
static void mp_simul_set_pane_roster(int p) {
    if (s_mp_simul_copchase) {
        int is_cop = mp_simul_pane_is_cop(p);
        s_mp_player_roster_cop[p] = is_cop;
        s_mp_player_roster_min[p] = is_cop ? 33 : 0;
        /* Suspects get the FULL civilian roster (TD5 0-32 + TD6 37-75 + custom 76+),
         * not just TD5 0-32 — mp_simul_carsel_valid skips police + the locked gap so
         * TD6 cars become reachable. Cops stay police-only (33-36 + TD6 cops 46-49).
         * [2026-06-28 user: cop-chase suspects could only pick TD5 cars, no TD6] */
        s_mp_player_roster_max[p] = is_cop ? TD6_COP_LAST : (td5_car_total_count() - 1);
        TD5_LOG_I(LOG_TAG, "MP carsel roster: pane=%d role=%s cars=[%d..%d] mask=0x%X",
                  p, is_cop ? "COP(police)" : "SUSPECT(civilian)",
                  s_mp_player_roster_min[p], s_mp_player_roster_max[p],
                  g_td5.mp_mode_config.cop_slot_mask);
    } else {
        s_mp_player_roster_cop[p] = 0;
        s_mp_player_roster_min[p] = 0;
        s_mp_player_roster_max[p] = TD5_CAR_COUNT - 1;
    }
}

/* ---- [round UF 2026-11-08] RANDOM per pane in the split-screen car grid ----
 * The pane's ring is the one its CAR row cycles: the pane's role roster in a cop
 * chase, the shared [s_car_roster_min, s_car_roster_max] otherwise. */
static int mp_simul_pane_step(int p, int cur, int delta) {
    return s_mp_simul_copchase ? mp_simul_carsel_step(p, cur, delta)
                               : frontend_car_cycle_step(cur, delta, s_car_roster_min, s_car_roster_max);
}

static void mp_simul_pane_ends(int p, int *first, int *last) {
    const int lo = s_mp_simul_copchase ? s_mp_player_roster_min[p] : s_car_roster_min;
    const int hi = s_mp_simul_copchase ? s_mp_player_roster_max[p] : s_car_roster_max;
    *first = mp_simul_pane_step(p, hi, +1);
    *last  = mp_simul_pane_step(p, lo, -1);
}

/* Pane p's RANDOM pool: every car the pane's CAR row reaches. UB's car pool
 * (every reachable, unlocked car of the roster) outside a cop chase; in a cop
 * chase the pane's role roster (a cop pane's police cars are not in UB's pool,
 * which skips police). */
static int mp_simul_random_car_pool(int p, int *cand, int cap) {
    int k = 0;
    if (!s_mp_simul_copchase)
        return frontend_random_car_pool(s_car_roster_min, s_car_roster_max, cand, cap);
    for (int c = s_mp_player_roster_min[p]; c <= s_mp_player_roster_max[p] && k < cap; c++)
        if (mp_simul_carsel_valid(p, c)) cand[k++] = c;
    return k;
}

/* Roll every human pane that shows RANDOM, each on its own draw of UB's roll
 * generator; AI seats keep the car the grid dealt them. Writes the loading
 * screen's "RANDOM: P1 ... / P3 ..." line. Returns the number of panes rolled. */
static int mp_simul_resolve_random_cars(char *label, size_t cap) {
    int p, n = s_num_human_players, rolled = 0;
    size_t len = 0;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    if (!frontend_mp_car_random_offered()) return 0;
    for (p = 0; p < n; p++) {
        int cand[TD5_CAR_SLOT_MAX], k;
        if (!s_mp_player_car_random[p] || s_mp_slot_is_ai[p]) continue;
        k = mp_simul_random_car_pool(p, cand, (int)(sizeof cand / sizeof cand[0]));
        if (k <= 0) continue;
        s_mp_player_car[p]   = cand[frontend_random_roll((uint32_t)k)];
        s_mp_player_paint[p] = 0;
        mp_apply_profile_car_color(p);   /* the new car takes the profile colour */
        if (p == 0) { s_selected_car = s_mp_player_car[0]; s_selected_paint = 0; }
        TD5_LOG_I(LOG_TAG, "RANDOM car (MP pane %d) -> %d %s (pool %d)", p, s_mp_player_car[p],
                  frontend_get_car_display_name(s_mp_player_car[p]), k);
        if (label && len < cap) {
            int w = snprintf(label + len, cap - len, "%s P%d %s", rolled ? " /" : TR("RANDOM:"),
                             p + 1, frontend_get_car_display_name(s_mp_player_car[p]));
            if (w > 0) len += (size_t)w;
        }
        rolled++;
    }
    return rolled;
}

#ifndef TD5RE_RELEASE
static int mp_uf_in_pool(int p, int car) {
    int cand[TD5_CAR_SLOT_MAX];
    int k = mp_simul_random_car_pool(p, cand, (int)(sizeof cand / sizeof cand[0]));
    for (int i = 0; i < k; i++) if (cand[i] == car) return 1;
    return 0;
}

/* [round UF 2026-11-08] uf-mp-random: the split-screen car grid's RANDOM, through
 * the real launch entry (frontend_resolve_random_picks from SELECT TRACK, MP flow).
 * 4 seats: P1, P2 on RANDOM, P3 on a fixed car, P4 an AI seat flagged RANDOM (must
 * keep its car). 16 launches: every roll in the pane's pool, P3 / P4 untouched, P1
 * and P2 roll independently (they differ on most launches, each sees several cars),
 * the loading line names P1 and P2 only. The pane ring: LEFT from the first car
 * lands on RANDOM, RIGHT from RANDOM returns to it, LEFT from RANDOM reaches the
 * last. Cop chase: a cop pane rolls police cars only, a suspect pane never does.
 * Restores every piece of frontend state it touches. 0 = pass, 1 = fail. */
int frontend_uf_mp_random_selftest(char *note, size_t cap) {
    enum { NP = 4 };
    int sv_car[NP], sv_paint[NP], sv_rnd[NP], sv_ai[NP], sv_col[NP], sv_cidx[NP];
    int sv_rmin[NP], sv_rmax[NP], sv_rcop[NP];
    const int sv_flow = s_mp_flow, sv_n = s_num_human_players, sv_cop = s_mp_simul_copchase;
    const int sv_sel = s_selected_car, sv_selp = s_selected_paint;
    const int sv_lo = s_car_roster_min, sv_hi = s_car_roster_max;
    const TD5_ScreenIndex sv_scr = s_current_screen;
    int p, i, fail = 0, differ = 0, bad_pool = 0, moved = 0, label_bad = 0;
    int seen0[TD5_CAR_SLOT_MAX] = {0}, seen1[TD5_CAR_SLOT_MAX] = {0}, d0 = 0, d1 = 0;
    int ring_ok, first, last, car, rnd, cop_bad = 0, sus_bad = 0;
    for (p = 0; p < NP; p++) {
        sv_car[p] = s_mp_player_car[p]; sv_paint[p] = s_mp_player_paint[p];
        sv_rnd[p] = s_mp_player_car_random[p]; sv_ai[p] = s_mp_slot_is_ai[p];
        sv_col[p] = s_mp_player_color[p]; sv_cidx[p] = s_mp_player_color_idx[p];
        sv_rmin[p] = s_mp_player_roster_min[p]; sv_rmax[p] = s_mp_player_roster_max[p];
        sv_rcop[p] = s_mp_player_roster_cop[p];
    }
    s_mp_flow = 1; s_num_human_players = NP; s_mp_simul_copchase = 0;
    s_car_roster_min = 0; s_car_roster_max = TD5_CAR_COUNT - 1;
    s_current_screen = TD5_SCREEN_TRACK_SELECTION;

    /* the pane ring */
    mp_simul_pane_ends(0, &first, &last);
    rnd = 0;
    car = frontend_car_ring_walk(&rnd, first, -1, first, last, mp_simul_pane_step(0, first, -1));
    ring_ok = (rnd == 1 && car == first);
    car = frontend_car_ring_walk(&rnd, car, +1, first, last, mp_simul_pane_step(0, car, +1));
    ring_ok = ring_ok && (rnd == 0 && car == first);
    rnd = 1;
    car = frontend_car_ring_walk(&rnd, first, -1, first, last, mp_simul_pane_step(0, first, -1));
    ring_ok = ring_ok && (rnd == 0 && car == last && last != first);

    /* 16 launches */
    for (i = 0; i < 16; i++) {
        for (p = 0; p < NP; p++) s_mp_slot_is_ai[p] = (p == 3);
        s_mp_player_car_random[0] = 1; s_mp_player_car_random[1] = 1;
        s_mp_player_car_random[2] = 0; s_mp_player_car_random[3] = 1;
        s_mp_player_car[2] = 5; s_mp_player_car[3] = 7;
        frontend_resolve_random_picks();
        if (!mp_uf_in_pool(0, s_mp_player_car[0]) || !mp_uf_in_pool(1, s_mp_player_car[1])) bad_pool++;
        if (s_mp_player_car[2] != 5 || s_mp_player_car[3] != 7) moved++;
        if (s_mp_player_car[0] != s_mp_player_car[1]) differ++;
        if (s_mp_player_car[0] >= 0 && s_mp_player_car[0] < TD5_CAR_SLOT_MAX && !seen0[s_mp_player_car[0]]++) d0++;
        if (s_mp_player_car[1] >= 0 && s_mp_player_car[1] < TD5_CAR_SLOT_MAX && !seen1[s_mp_player_car[1]]++) d1++;
        {
            const char *l = td5_frontend_random_pick_label();
            if (!strstr(l, "P1 ") || !strstr(l, "P2 ") || strstr(l, "P3 ") || strstr(l, "P4 ")) label_bad++;
        }
        if (s_selected_car != s_mp_player_car[0]) bad_pool++;   /* slot 0 = player 1's roll */
    }

    /* cop chase: P1 a cop pane, P2 a suspect pane */
    s_mp_simul_copchase = 1;
    s_mp_player_roster_cop[0] = 1; s_mp_player_roster_min[0] = 33; s_mp_player_roster_max[0] = TD6_COP_LAST;
    s_mp_player_roster_cop[1] = 0; s_mp_player_roster_min[1] = 0;  s_mp_player_roster_max[1] = td5_car_total_count() - 1;
    for (i = 0; i < 8; i++) {
        for (p = 0; p < NP; p++) s_mp_slot_is_ai[p] = (p >= 2);
        s_mp_player_car_random[0] = 1; s_mp_player_car_random[1] = 1;
        frontend_resolve_random_picks();
        if (!frontend_car_is_cop(s_mp_player_car[0])) cop_bad++;
        if (frontend_car_is_cop(s_mp_player_car[1])) sus_bad++;
    }

    for (p = 0; p < NP; p++) {
        s_mp_player_car[p] = sv_car[p]; s_mp_player_paint[p] = sv_paint[p];
        s_mp_player_car_random[p] = sv_rnd[p]; s_mp_slot_is_ai[p] = sv_ai[p];
        s_mp_player_color[p] = sv_col[p]; s_mp_player_color_idx[p] = sv_cidx[p];
        s_mp_player_roster_min[p] = sv_rmin[p]; s_mp_player_roster_max[p] = sv_rmax[p];
        s_mp_player_roster_cop[p] = sv_rcop[p];
    }
    s_mp_flow = sv_flow; s_num_human_players = sv_n; s_mp_simul_copchase = sv_cop;
    s_selected_car = sv_sel; s_selected_paint = sv_selp;
    s_car_roster_min = sv_lo; s_car_roster_max = sv_hi;
    s_current_screen = sv_scr;
    s_random_pick_label[0] = '\0';

    fail = !(ring_ok && bad_pool == 0 && moved == 0 && label_bad == 0 && differ >= 13 &&
             d0 >= 4 && d1 >= 4 && cop_bad == 0 && sus_bad == 0);
    /* compact: the report keeps ~120 chars of the note */
    snprintf(note, cap, "ring %s; 16 rolls P1!=P2 %d, cars P1 %d P2 %d, bad pool %d moved %d label %d; "
             "cop non-police %d, suspect police %d", ring_ok ? "ok" : "BAD", differ, d0, d1, bad_pool, moved,
             label_bad, cop_bad, sus_bad);
    return fail;
}
#endif

static int mp_int_in(const int *set, int ns, int v) {
    int i;
    for (i = 0; i < ns; i++) if (set[i] == v) return 1;
    return 0;
}

/* [HOST CAR OPTIONS 2026-06-28] Pick a random car in speed class `tier` (0=slow,
 * 1=avg, 2=fast — by acceleration + top-speed only) that is valid for pane `p`'s
 * role roster AND, where possible, NOT already dealt to another pane this apply
 * (`used`/`nused`) — so the host's "random slow/avg/fast" gives each player a
 * DIFFERENT car. Fallback levels for restricted rosters / exhausted classes:
 *   1) random among role-valid class cars not yet dealt (the normal case),
 *   2) if the class is exhausted for this roster, allow a repeat from the class,
 *   3) nearest role-valid scored car to the class centre (prefer un-dealt),
 *   4) no scored car fits (e.g. a cop pane in cop-chase) -> next role-valid car. */
static int mp_simul_pick_tier_car(int p, int tier, const int *used, int nused) {
    int fresh[TD5_CAR_COUNT], any[TD5_CAR_COUNT];
    int c, nf = 0, na = 0, best_u = -1, best_a = -1;
    float center, bd_u = 1e30f, bd_a = 1e30f;
    /* 1/2) Class cars valid for this roster, split into not-yet-dealt vs any. */
    for (c = 0; c < TD5_CAR_COUNT; c++) {
        if (frontend_carphys_speed_tier(c) != tier) continue;
        if (!mp_simul_carsel_valid(p, c)) continue;
        any[na++] = c;
        if (!mp_int_in(used, nused, c)) fresh[nf++] = c;
    }
    if (nf > 0) return fresh[rand() % nf];     /* a fresh car of this class      */
    if (na > 0) return any[rand() % na];       /* class exhausted -> allow repeat */
    /* 3) Nearest role-valid scored car to the class centre (prefer un-dealt). */
    center = frontend_speed_tier_center(tier);
    for (c = 0; c < TD5_CAR_COUNT; c++) {
        float nrm = frontend_car_speed_norm(c);
        float d;
        if (nrm < 0.0f) continue;
        if (!mp_simul_carsel_valid(p, c)) continue;
        d = nrm - center; if (d < 0.0f) d = -d;
        if (!mp_int_in(used, nused, c)) { if (d < bd_u) { bd_u = d; best_u = c; } }
        if (d < bd_a) { bd_a = d; best_a = c; }
    }
    if (best_u >= 0) return best_u;
    if (best_a >= 0) return best_a;
    /* 4) No scored car for this roster (cop pane) — next role-valid car. */
    return mp_simul_carsel_step(p, s_mp_player_car[p], +1);
}

/* [HOST CAR OPTIONS 2026-06-28] Apply a host-menu action to EVERY player pane.
 * SAME copies the host's (slot 0) chosen car to all; SLOW/AVG/FAST roll each player
 * an INDEPENDENT random car of that speed class. Every result is clamped to the
 * player's own role roster (mp_simul_carsel_valid/step) so cop-chase cop/suspect
 * rosters stay valid, and the pane preview surface is refreshed on a change. The
 * host is included (a no-op for SAME; a fresh roll for the random tiers). Locked-in
 * (ready) panes are overridden too — the host is the authority here. */
static void mp_simul_host_apply(int opt, int n) {
    int p, host_car = s_mp_player_car[0];
    int used[TD5_MAX_HUMAN_PLAYERS], nused = 0;   /* cars dealt so far (random tiers) */
    for (p = 0; p < n; p++) {
        int car = (opt == MP_HOST_OPT_SAME)
                    ? host_car
                    : mp_simul_pick_tier_car(p, opt - MP_HOST_OPT_SLOW, used, nused);
        if (!mp_simul_carsel_valid(p, car)) car = mp_simul_carsel_step(p, car, +1);
        if (!mp_simul_carsel_valid(p, car)) continue;   /* empty roster -> leave pane as-is */
        /* Track the dealt car so the next pane avoids it (random tiers only — SAME
         * intentionally gives every player the host's identical car). */
        if (opt != MP_HOST_OPT_SAME && nused < (int)(sizeof(used) / sizeof(used[0])))
            used[nused++] = car;
        s_mp_player_car_random[p] = 0;   /* [round UF] the host dealt a real car */
        if (s_mp_player_car[p] != car) {
            s_mp_player_car[p]   = car;
            s_mp_player_paint[p] = 0;     /* reset paint on car change (matches manual cycle) */
            mp_apply_profile_car_color(p);/* re-default the new car to the profile colour */
            mp_simul_refresh_pane(p);
        }
    }
    TD5_LOG_I(LOG_TAG, "MP host car-apply: opt=%d host_car=%d players=%d distinct=%d",
              opt, host_car, n, nused);
}

/* [HOST CAR OPTIONS 2026-06-28] Drive the host-only modal while it is up: ONLY slot
 * 0 (the host) navigates it, every other pane stays frozen. Up/Down move the
 * highlight, A applies the chosen action to all players, B or X cancels. Every
 * pane's nav latch is refreshed each frame so a button held during the modal can't
 * edge-fire when it closes. */
static void mp_simul_host_menu_input(int n, uint32_t now) {
    uint32_t bits = mp_simul_player_nav(0);
    uint32_t edge = bits & ~s_mp_pane_nav_prev[0];
    int p;
    (void)now;
    if (edge & 4) { s_mp_host_menu_sel = (s_mp_host_menu_sel + MP_HOST_OPT_COUNT - 1) % MP_HOST_OPT_COUNT; frontend_play_sfx(2); }
    if (edge & 8) { s_mp_host_menu_sel = (s_mp_host_menu_sel + 1) % MP_HOST_OPT_COUNT;                     frontend_play_sfx(2); }
    if (edge & 0x10) {                          /* A = apply + close */
        mp_simul_host_apply(s_mp_host_menu_sel, n);
        s_mp_host_menu_open = 0;
        frontend_play_sfx(3);
    } else if (edge & (0x20u | 0x80u)) {        /* B or X = cancel */
        s_mp_host_menu_open = 0;
        frontend_play_sfx(5);
    }
    s_mp_pane_nav_prev[0] = bits;
    for (p = 1; p < n; p++) s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
}

/* [MP AI TEST PLAYERS 2026-06-25] Auto-resolve every simulated AI slot so the
 * shared per-player setup screens (name/colour setup, position picker, car grid)
 * advance on the lone human's input. AI take no nav (mp_simul_player_nav returns 0
 * for them), so without this their READY latch would never set and all_ready would
 * stall forever. Idempotent — call once per frame at the top of each such screen.
 * The car grid additionally seeds a random role-valid car at init; here we only
 * keep the ready latch / sub-panels / viewport cells coherent. */
static void mp_ai_autoresolve(int n) {
    int p;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    for (p = 0; p < n; p++) {
        if (!s_mp_slot_is_ai[p]) continue;
        s_mp_player_ready[p]  = 1;     /* always locked in */
        s_mp_setup_sub[p]     = 0;     /* never trapped in a name/colour sub-panel */
        s_mp_pane_substate[p] = 0;     /* never trapped in the stats sheet */
        s_mp_player_cell[p]   = p;     /* distinct viewport cell (human=slot0=cell0) */
    }
}

#ifndef TD5RE_RELEASE
/* [layout preview harness 2026-06-29] Dev-only: jump straight to the N-player
 * simultaneous car-select GRID (phase 1) for screenshot / layout work, without
 * needing N physical controllers. Slot 0 is a keyboard "human"; slots 1..N-1 are
 * simulated AI (the same machinery the lobby "add AI player" tool uses). The
 * StartScreen path calls this when TD5RE_MP_SIMUL_PREVIEW=N and StartScreen=20;
 * Screen_CarSelection then sees s_mp_flow + s_mp_simul + phase 1 and runs the
 * normal grid init/render. Compiled out of the release build. */
void frontend_mp_simul_preview_setup(int n) {
    int p;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    frontend_mp_ai_players_reset();
    /* Slot 0: a real (keyboard) human so add_ai_player's human-count guard passes. */
    s_mp_joined_count    = 1;
    s_mp_slot_is_ai[0]   = 0;
    s_mp_join_device[0]  = 0;
    snprintf(s_mp_player_name[0], sizeof s_mp_player_name[0], "YOU");
    s_mp_player_accent[0] = 0x00E0C040;
    s_mp_player_car[0]   = (s_selected_car >= 0) ? s_selected_car : 0;
    s_mp_player_paint[0] = 0;
    s_mp_player_color[0] = -1;
    s_mp_player_ready[0] = 0;
    while (s_mp_joined_count < n && frontend_mp_add_ai_player()) { /* fills slots 1..n-1 */ }
    s_num_human_players     = s_mp_joined_count;
    g_td5.num_human_players  = s_mp_joined_count;
    s_two_player_mode        = 1;
    s_mp_flow                = 1;
    s_mp_simul               = 1;
    /* [round UE 2026-11-08] TD5RE_MP_MODE_FORCE=N (1 cup .. 4 drag) also seeds the
     * mode the vote would have locked, so the mode-dependent grid (MP drag's greyed
     * MANUAL row) can be screenshotted. */
    {
        const char *mf = getenv("TD5RE_MP_MODE_FORCE");
        if (mf && mf[0] && atoi(mf) > 0 && atoi(mf) < TD5_MP_MODE_COUNT)
            mp_mode_config_apply_defaults(atoi(mf));
    }
    /* [layout preview 2026-07-04] TD5RE_MP_SIMUL_PREVIEW_PHASE=0 lands on the
     * phase-0 PROFILE SELECTION setup screen (name/colour/PROFILE/trans/assist/OK
     * per-pane buttons) instead of the default phase-1 car-select grid, so that
     * screen's button layout can be screenshotted without N controllers. Screen_
     * CarSelection auto-runs frontend_mp_setup_init on the first tick (inner_state
     * 0 -> 0x20 slide-in -> 0x21 interactive). Slot 0 stays an idle human (shows
     * the full button stack); AI slots 1..n-1 auto-ready (show READY). */
    {
        const char *ph = getenv("TD5RE_MP_SIMUL_PREVIEW_PHASE");
        s_mp_phase = (ph && ph[0] == '0' && ph[1] == '\0') ? 0 : 1;
    }
    s_mp_car_player          = 0;
    s_inner_state            = 0;   /* force setup/carsel init on the first screen tick */
    for (p = 0; p < s_mp_joined_count; p++) s_mp_player_cell[p] = p;
    TD5_LOG_I(LOG_TAG, "MP simul PREVIEW: %d players -> %s (dev harness)",
              s_mp_joined_count, s_mp_phase == 0 ? "PROFILE SELECTION (phase 0)"
                                                 : "car-select grid (phase 1)");
}
#endif

static void frontend_mp_simul_carsel_init(void) {
    int p, n = s_num_human_players;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    frontend_init_return_screen(TD5_SCREEN_CAR_SELECTION);
    frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
    frontend_reset_buttons();
    frontend_set_color_panel(0);
    frontend_set_cursor_visible(0);

    /* [HOST CAR OPTIONS 2026-06-28] Never carry a stale host modal into a fresh
     * (or re-entered) grid. */
    s_mp_host_menu_open = 0;
    s_mp_host_menu_sel  = 0;

    /* Drop any per-player EXCLUSIVE devices so the shared non-exclusive scan
     * handles can poll each pad again. On first entry these aren't bound (the
     * lobby skipped that for simul); on re-entry from track select they are. */
    for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++)
        td5_input_set_input_source(p, 0);

    /* Full single-race roster (TD6 cars reachable; cycle_step skips locked gaps).
     * Kept for any reader of the shared roster; the per-pane rosters below drive
     * the cop-chase role filter. */
    s_car_roster_min = 0;
    s_car_roster_max = TD5_CAR_COUNT - 1;

    /* [MP COP CHASE 2026-06-24] When this grid is a cop-chase race, each pane gets
     * a role-specific roster (cop -> police cars, suspect -> civilian cars).
     * [RANDOM COP 2026-06-25] EXCEPT in HUMAN random-cop mode: nobody knows their
     * role yet, so every pane uses the FULL roster (no cop-only police restriction) —
     * the car you pick becomes your cop car if you're drawn as a cop at race start.
     * Require !cop_is_ai so a stale cop_random left on under an AI cop (the menu row
     * hides but keeps its value) still gives the humans their suspect roster. */
    {
        int human_random = g_td5.mp_mode_config.cop_random && !g_td5.mp_mode_config.cop_is_ai;
        s_mp_simul_copchase = (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE) &&
                              !human_random;
    }

    for (p = 0; p < n; p++) {
        mp_simul_set_pane_roster(p);
        /* [MP AI TEST PLAYERS 2026-06-25] Simulated AI pane: pick a RANDOM car valid
         * for this pane's role roster (cop pane -> police car, suspect -> civilian),
         * a random body colour, and lock it in immediately so the grid waits only on
         * the human. Auto-picks "any other option that needs input" at random. */
        if (s_mp_slot_is_ai[p]) {
            int lo = s_mp_player_roster_min[p], hi = s_mp_player_roster_max[p];
            int span = (hi >= lo) ? (hi - lo + 1) : 1;
            int car  = lo + (int)((unsigned)rand() % (unsigned)span);
            if (!mp_simul_carsel_valid(p, car)) car = mp_simul_carsel_step(p, car, +1);
            s_mp_player_car[p]       = car;
            s_mp_player_car_random[p] = 0;    /* [round UF] AI seats unchanged */
            s_mp_player_color_idx[p] = (int)((unsigned)rand() % (unsigned)TD6_PALETTE_N);
            s_mp_player_color[p]     = (int)s_td6_palette[s_mp_player_color_idx[p]];
            s_mp_player_paint[p]     = 0;
            s_mp_player_ready[p]     = 1;     /* locked in */
            s_mp_pane_btn[p]         = MP_BTN_CAR;
            s_mp_pane_substate[p]    = 0;
            s_mp_pane_spec_car[p]    = -1;
            s_mp_pane_preview[p]     = 0;
            s_mp_pane_overlay[p]     = 0;
            s_mp_rep_ms[p]           = 0;
            s_mp_pane_nav_prev[p]    = 0;
            mp_simul_refresh_pane(p);
            continue;
        }
        /* [MP SESSION PERSISTENCE 2026-06] Phase-1 grid: prefer the session-saved
         * car/paint/color/trans (already mirrored into the live arrays by the
         * lobby START restore) over the per-entry defaults, so a returning player
         * keeps their previous pick. Recover the palette cursor from the restored
         * colour where it matches a swatch (so the paint cycler resumes there).
         * Gated by TD5RE_MP_SESSION (off / not-yet-valid => defaults, as before). */
        int has_session = (mp_session_is_valid() && p < mp_session_count());
        int car = s_mp_player_car[p];
        /* Seed each pane at a car valid for ITS role roster (cop -> police,
         * suspect -> civilian); step to the next valid one if the saved pick
         * (or a stale default) lands outside this pane's allowed set. */
        if (!mp_simul_carsel_valid(p, car))
            car = mp_simul_carsel_step(p, car, 1);
        s_mp_player_car[p]       = car;
        s_mp_player_ready[p]     = 0;
        if (!frontend_mp_car_random_offered()) s_mp_player_car_random[p] = 0;   /* [round UF] */
        if (has_session) {
            int k;
            s_mp_player_color_idx[p] = p % TD6_PALETTE_N;      /* fallback cursor */
            for (k = 0; k < TD6_PALETTE_N; k++)
                if ((int)s_td6_palette[k] == s_mp_player_color[p]) { s_mp_player_color_idx[p] = k; break; }
            /* s_mp_player_color / s_mp_player_paint / s_mp_player_trans keep their
             * restored values. */
        } else {
            s_mp_player_color_idx[p] = p % TD6_PALETTE_N;      /* distinct default colour */
            s_mp_player_color[p]     = (int)s_td6_palette[s_mp_player_color_idx[p]];
            s_mp_player_trans[p]     = 0;                      /* Automatic by default */
        }
        s_mp_pane_btn[p]         = MP_BTN_CAR;
        s_mp_pane_substate[p]    = 0;
        s_mp_pane_spec_car[p]    = -1;
        s_mp_pane_preview[p]     = 0;
        s_mp_pane_overlay[p]     = 0;
        s_mp_rep_ms[p]           = 0;   /* [#7] clean CAR/PAINT hold-repeat timer */
        /* Seed the edge tracker with whatever's held now (the START press is
         * probably still down) so it isn't read as an instant action. */
        s_mp_pane_nav_prev[p]    = mp_simul_player_nav(p);
        mp_apply_profile_car_color(p);  /* [PROFILE CAR COLOUR] default paintable car to profile accent */
        mp_simul_refresh_pane(p);
    }
#ifndef TD5RE_RELEASE
    /* [round UF 2026-11-08] Dev harness: TD5RE_MP_SIMUL_PREVIEW_RANDOM=<decimal mask> puts the
     * panes of the set bits on RANDOM so the grid's "?" panes can be framedumped with
     * the TD5RE_MP_SIMUL_PREVIEW grid (its AI seats then draw like a player who picked
     * RANDOM and pressed OK). Display only: the launch roll still skips AI seats. */
    {
        const int mask = td5_env_int("TD5RE_MP_SIMUL_PREVIEW_RANDOM", 0, 0, 0x1FF);
        for (p = 0; p < n; p++)
            if (mask & (1 << p)) s_mp_player_car_random[p] = 1;
        if (mask) TD5_LOG_I(LOG_TAG, "MP simul PREVIEW: RANDOM panes mask 0x%X", mask);
    }
#endif
    s_mp_simul_ready_ms = 0;
    s_mp_simul_anim_ms  = td5_plat_time_ms();   /* start the lobby->grid slide-in */
    s_anim_complete = 1;
    s_inner_state = 0x20;                        /* animation phase */
    /* poll_input is skipped in grid mode, so freeze the shared gamepad-nav cache
     * (a stale held B could make frontend_check_escape fire a spurious back). */
    s_fe_gamepad_nav = 0;
    /* Grid mode reads keys/pads directly (level + own edge detect) and never
     * drains the menu nav FIFO, so clear it on entry/exit to keep stray queued
     * presses from leaking into this screen or the next one. */
    td5_plat_input_flush_nav();
    frontend_check_escape();                     /* swallow any pending ESC latch */
    frontend_play_sfx(4);
    TD5_LOG_I(LOG_TAG, "CarSelect: simultaneous grid for %d players", n);
}

/* Leave the grid back to the MULTIPLAYER LOBBY (B / ESC). Keeps the scan handles
 * alive (the lobby polls them) and re-arms a fresh join. */
static void mp_simul_back_to_lobby(int n) {
    mp_simul_free_all_panes(n);
    td5_plat_input_flush_nav();
    s_mp_simul = 0;
    TD5_LOG_I(LOG_TAG, "CarSelect grid: back -> multiplayer lobby");
    td5_frontend_set_screen(TD5_SCREEN_MP_LOBBY);
}

/* [2026-06-20] BACK from the car-select GRID steps back ONE stage to the
 * "CHOOSE YOUR SCREEN" position picker (when positions are enabled) instead of
 * dropping the whole flow to the lobby. Two reasons:
 *   (1) it re-shows the position screen on the way back (user request), and
 *   (2) it keeps s_mp_simul SET, so the per-player profile snapshot is NOT wiped.
 *       (The lobby path cleared s_mp_simul; re-entering car-select then ran the
 *       s_mp_simul 0->1 reset = frontend_mp_flow_reset, which clears
 *       s_mp_prof_held_saved[] — losing each joystick's loaded profile.)
 * The picker's own BACK continues to the name/colour setup, whose BACK (after the
 * confirm prompt) still reaches the lobby — so the lobby stays reachable, just one
 * step further out. With positions OFF there is no picker, so step back to the
 * name/colour setup (phase 0) instead, still keeping the flow alive.
 * Knob TD5RE_MP_CARSEL_BACK_POS=0 restores the legacy straight-to-lobby BACK. */
static int mp_carsel_back_pos_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_CARSEL_BACK_POS");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP car-select BACK -> position picker %s (TD5RE_MP_CARSEL_BACK_POS=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

static void mp_simul_carsel_back(int n) {
    int q;
    if (!mp_carsel_back_pos_on()) { mp_simul_back_to_lobby(n); return; }
    /* Keep the flow + every player's profile/name/colour/cell; just drop the
     * per-pane preview surfaces and clear the ready latches so the prior stage
     * re-arms. s_mp_simul stays SET (no frontend_mp_flow_reset on re-entry). */
    mp_simul_free_all_panes(n);
    td5_plat_input_flush_nav();
    /* [CHAOS CO-OP 2026-09-29] Stepping back out of the car grid un-does the
     * committed seat table, so the prior stages see the FULL local roster again
     * (the board itself is re-entered from MP MODE CONFIG). */
    frontend_chaos_clear_pending();
    for (q = 0; q < TD5_MAX_HUMAN_PLAYERS; q++) {
        s_mp_player_ready[q]  = 0;
        s_mp_pane_nav_prev[q] = mp_simul_player_nav(q);
    }
    s_mp_simul_ready_ms = 0;
    if (mp_positions_enabled()) {
        /* Re-show the CHOOSE YOUR SCREEN picker; it reads the already-committed
         * s_mp_player_cell[] so players see (and can tweak) their prior layout. */
        TD5_LOG_I(LOG_TAG, "CarSelect grid: back -> choose-your-screen position picker");
        td5_frontend_set_screen(TD5_SCREEN_MP_POSITION);
    } else {
        /* No picker when positions are off — back to name/colour setup (phase 0). */
        s_mp_phase = 0;
        s_inner_state = 0;
        TD5_LOG_I(LOG_TAG, "CarSelect grid: back -> name/colour setup (positions off)");
        td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
    }
}

static int mp_repeat_fire(int p, uint32_t held, uint32_t edge, uint32_t now); /* fwd: defined with the setup window below */

/* [splitscreen back-confirm] Deferred back action for the car-select GRID. */
static void mp_simul_carsel_back_cb(void) {
    int n = s_num_human_players;
    if (s_roam_postrace && td5_roam_armed()) {   /* [round VE] backing out of a city race's re-pick drops it */
        s_roam_postrace = 0;
        td5_roam_cancel();
    }
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    mp_simul_carsel_back(n);
}

static void frontend_mp_simul_carsel_update(void) {
    int p, n = s_num_human_players;
    int all_ready = 1, want_back = 0;
    uint32_t now = td5_plat_time_ms();
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    /* [disconnect-modal] A pad dropped mid car-select -> freeze + show the
     * reconnect modal until it returns (ESC aborts to the lobby). */
    if (frontend_mp_setup_disconnect_check(n)) return;

    mp_ai_autoresolve(n);   /* [MP AI TEST PLAYERS] simulated panes stay locked-in */

    /* [persist-on-edit 2026-06-21] Keep the session store in sync with the live
     * car picks so they survive backing out (even to the main menu) pre-race. */
    mp_session_save_live_roster(n);

    /* Slide-in animation phase: no input; keep edge trackers fresh so a held
     * START button isn't treated as a press once interaction begins. */
    if (s_inner_state == 0x20) {
        for (p = 0; p < n; p++) s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        frontend_check_escape();                 /* keep the ESC latch clear during the anim */
        if (now - s_mp_simul_anim_ms >= MP_SIMUL_ANIM_MS) s_inner_state = 0x21;
        return;
    }

    /* [HOST CAR OPTIONS 2026-06-28] While the host-only modal is up, ONLY the host
     * (slot 0) drives it and every other pane is frozen (no car cycling, no ready
     * toggles, no back-out). */
    if (s_mp_host_menu_open) {
        mp_simul_host_menu_input(n, now);
        return;
    }

    for (p = 0; p < n; p++) {
        uint32_t bits = mp_simul_player_nav(p);
        uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
        int car;
        s_mp_pane_nav_prev[p] = bits;

        /* [HOST CAR OPTIONS 2026-06-28] Host (slot 0) raises the set-all-cars modal
         * with X (pad) / TAB (keyboard) — both map to bit 0x80. Not while this pane
         * is in its stats sheet. Return at once so no other pane acts on the opening
         * frame; the modal branch above freezes them from next frame on. */
        if (p == 0 && (edge & 0x80) && s_mp_pane_substate[0] == 0) {
            s_mp_host_menu_open = 1;
            s_mp_host_menu_sel  = 0;
            frontend_play_sfx(3);
            return;
        }

        if (edge & 0x20) want_back = 1;          /* any pad's B -> back to lobby */

        /* Stats spec sheet: A/B closes it. */
        if (s_mp_pane_substate[p] == 1) {
            if (edge & 0x10) { s_mp_pane_substate[p] = 0; frontend_play_sfx(5); }
            continue;
        }
        /* Already locked in: A toggles back to editing. */
        if (s_mp_player_ready[p]) {
            if (edge & 0x10) { s_mp_player_ready[p] = 0; s_mp_simul_ready_ms = 0; frontend_play_sfx(5); }
            continue;
        }

        car = s_mp_player_car[p];
        if (edge & 4) { s_mp_pane_btn[p] = (s_mp_pane_btn[p] + MP_BTN_COUNT - 1) % MP_BTN_COUNT; frontend_play_sfx(2); }
        if (edge & 8) { s_mp_pane_btn[p] = (s_mp_pane_btn[p] + 1) % MP_BTN_COUNT;                 frontend_play_sfx(2); }
        /* [round UF] RANDOM greys PAINT (no car to paint yet): the cursor steps over it */
        if (s_mp_player_car_random[p] && s_mp_pane_btn[p] == MP_BTN_PAINT)
            s_mp_pane_btn[p] = (edge & 4) ? MP_BTN_CAR : MP_BTN_OK;
        {
            int act = (edge & 0x10) != 0;
            /* [#7 2026-06-15 MP hold-to-change] CAR/PAINT ◄► auto-repeat: first fire
             * on the rising edge, then a steady repeat while the direction is HELD —
             * reusing the same mp_repeat_fire helper (320ms arm / 130ms rate) the
             * colour grid already uses, gated by the SAME TD5RE_CARSEL_HOLD knob as
             * the single-player selector. With the knob OFF this collapses to
             * edge-only (one step per press, the previous behaviour). Direction bits
             * are pre-masked to LEFT|RIGHT so vertical row nav stays strictly
             * edge-driven; on the (rare) both-held frame RIGHT wins. Only CAR/PAINT
             * repeat — TRANS/OK stay edge-only (act). */
            int on_lr  = (s_mp_pane_btn[p] == MP_BTN_CAR || s_mp_pane_btn[p] == MP_BTN_PAINT);
            int lr_fire = !on_lr ? 0
                        : frontend_carsel_hold_enabled()
                              ? mp_repeat_fire(p, bits & 3u, edge & 3u, now)  /* hold-repeat */
                              : ((edge & 3u) != 0);                            /* edge-only fallback */
            int lr_edge = (edge & 3u) != 0;   /* initial press keeps the cycle sound;
                                               * repeat fires are silent (user request) */
            int left  = lr_fire && !(bits & 2u);
            int right = lr_fire && (bits & 2u) != 0;
            switch (s_mp_pane_btn[p]) {
            case MP_BTN_CAR:
                if (left || right) {
                    /* Cop-chase grids cycle inside the pane's role roster (cop ->
                     * police, suspect -> civilian); every other mode keeps the full
                     * shared roster cycle (unchanged). */
                    const int d = right ? +1 : -1;
                    if (frontend_mp_car_random_offered()) {
                        /* [round UF] RANDOM sits LEFT of the pane's first car */
                        int first, last;
                        mp_simul_pane_ends(p, &first, &last);
                        car = frontend_car_ring_walk(&s_mp_player_car_random[p], car, d, first, last,
                                                     mp_simul_pane_step(p, car, d));
                    } else {
                        s_mp_player_car_random[p] = 0;
                        car = mp_simul_pane_step(p, car, d);
                    }
                    s_mp_player_car[p]   = car;
                    s_mp_player_paint[p] = 0;   /* reset paint on car change (matches single-player) */
                    mp_apply_profile_car_color(p);/* re-default the new car to the profile colour */
                    mp_simul_refresh_pane(p);
                    if (lr_edge) frontend_play_sfx(5);
                }
                break;
            case MP_BTN_PAINT:
                if ((left || right) && !s_mp_player_car_random[p])   /* [round UF] greyed on RANDOM */
                    mp_simul_cycle_paint(p, right ? +1 : -1, lr_edge);
                break;
            case MP_BTN_OK:
                if (act) { s_mp_player_ready[p] = 1; frontend_play_sfx(3); }
                break;
            }
            /* [#19] START (0x40) is a one-press "ready up" from any focused
             * button (mirrors the OK action) so a pad player can lock in without
             * navigating to OK first. */
            if (edge & 0x40) { s_mp_player_ready[p] = 1; frontend_play_sfx(3); }
        }
    }

    if (frontend_check_escape()) want_back = 1;  /* keyboard ESC / aggregated gamepad B */
    if (want_back) {                              /* [2026-06-20] -> position picker, keep profiles */
        /* [splitscreen back-confirm] confirm before dropping the grid in split-screen. */
        if (frontend_back_confirm_request(mp_simul_carsel_back_cb)) return;
        mp_simul_carsel_back(n); return;
    }

    for (p = 0; p < n; p++)
        if (!s_mp_player_ready[p]) { all_ready = 0; break; }

    if (all_ready) {
        if (s_mp_simul_ready_ms == 0) s_mp_simul_ready_ms = now;
        if (now - s_mp_simul_ready_ms >= 500u) {
            int q;
            for (q = 0; q < n; q++) {
                /* [MP AI TEST PLAYERS] Simulated slots have no device (sentinel -1)
                 * and read no input in-race — never bind one for them. */
                if (s_mp_slot_is_ai[q]) continue;
                /* Bind each player's own device for the race (exclusive). */
                td5_input_set_input_source(q, s_mp_join_device[q]);
                td5_save_set_player_device_index(q, (uint32_t)s_mp_join_device[q]);
            }
            mp_simul_free_all_panes(n);
            td5_plat_input_scan_join_release();
            td5_plat_input_flush_nav();
            s_selected_car          = s_mp_player_car[0];
            s_selected_paint        = s_mp_player_paint[0];
            s_selected_transmission = s_mp_player_trans[0];
            /* Keep s_mp_simul set so backing here from track select re-enters the
             * car grid (phase 1) with picks intact; the Screen_CarSelection
             * intercept clears it when the MP flow ends. */
            if (td5_roam_armed() && s_roam_postrace) {
                /* [round VE] CAR SELECTION from a city race's post-race menu: straight back into its route */
                s_roam_postrace = 0;
                TD5_LOG_I(LOG_TAG, "CarSelect grid: all %d ready -> the city race again", n);
                if (frontend_roam_launch_mp()) return;
                td5_roam_cancel();
            }
            TD5_LOG_I(LOG_TAG, "CarSelect grid: all %d ready -> track select", n);
            td5_frontend_set_screen(TD5_SCREEN_TRACK_SELECTION);
            return;
        }
    } else {
        s_mp_simul_ready_ms = 0;
    }
}

/* [NAME 30 2026-09-29] Cap on TD5_PLAYER_NAME_MAX explicitly (not on the
 * buffer size) so the typing limit stays the documented 30 chars even if the
 * backing array is ever padded. */
static void mp_setup_name_append(int p, char c) {
    int l = (int)strlen(s_mp_player_name[p]);
    if (l < TD5_PLAYER_NAME_MAX && l < (int)sizeof(s_mp_player_name[p]) - 1) {
        s_mp_player_name[p][l] = c;
        s_mp_player_name[p][l + 1] = '\0';
    }
}

static void mp_setup_name_backspace(int p) {
    int l = (int)strlen(s_mp_player_name[p]);
    if (l > 0) s_mp_player_name[p][l - 1] = '\0';
}

/* Directional auto-repeat for the colour grid: fires once on the rising edge,
 * then (after a hold delay) keeps firing at a steady moderate rate while the
 * direction stays held. Works for joystick AND keyboard (both feed level bits).
 * `held`/`edge` are the direction bits (0x0F). Returns 1 on a fire frame. */
static int mp_repeat_fire(int p, uint32_t held, uint32_t edge, uint32_t now) {
    if (!(held & 0x0Fu)) { s_mp_rep_ms[p] = 0; return 0; }
    if (edge & 0x0Fu)    { s_mp_rep_ms[p] = now + 320u; return 1; }   /* first press + arm delay */
    if (s_mp_rep_ms[p] && now >= s_mp_rep_ms[p]) { s_mp_rep_ms[p] = now + 130u; return 1; } /* repeat */
    return 0;
}

/* [#11] MP profile-management constants + per-player panel cursor state. Declared
 * here (before frontend_mp_setup_init) so init can reset them; the helper
 * functions + the panel-input handler are defined just below frontend_mp_setup_init. */
#define MP_SET_PROFILE 3                          /* button id (the header enum only goes to OK=2) */
/* [PROFILE SAVE-ON-OK 2026-10-01] The SAVE action is GONE — pressing OK on the
 * pane is now the save (see mp_profile_commit_on_ok). The action row is therefore
 * two segments wide instead of three; the row's layout is computed from
 * MP_PROF_ACT_COUNT, so it re-flows on its own and keeps the 2px inter-segment
 * gap the guide asks for. */
#define MP_PROF_ACT_COUNT 2                       /* LOAD / DELETE actions */
enum { MP_PROF_ACT_LOAD = 0, MP_PROF_ACT_DELETE };
static int s_mp_prof_focus[TD5_MAX_HUMAN_PLAYERS];   /* 0 = action row, 1 = list */
static int s_mp_prof_act[TD5_MAX_HUMAN_PLAYERS];     /* MP_PROF_ACT_* */
static int s_mp_prof_sel[TD5_MAX_HUMAN_PLAYERS];     /* selected list index */
/* [#delete-confirm 2026-06-27] DELETE no longer wipes a profile outright — it
 * arms a per-player "DELETE '<name>'? Y/N" prompt that names the SELECTED
 * profile (only that one is removed). The name is captured when the prompt is
 * armed so it can be re-found by name at confirm time (robust even if another
 * player's DELETE reindexes the store meanwhile). [0]=='\0' / 0 = disarmed. */
static int  s_mp_prof_confirm_del[TD5_MAX_HUMAN_PLAYERS];
static char s_mp_prof_confirm_name[TD5_MAX_HUMAN_PLAYERS][TD5_PLAYER_NAME_BUF];
/* [#delete-pick 2026-09-29] DELETE is a two-stage action: A on the DELETE
 * action enters PICK mode (focus moves to the list, header reads "SELECT
 * PROFILE TO DELETE", the row highlight turns red), then A on the list arms the
 * existing confirm overlay for THAT row. Before this, A on the list was
 * hard-wired to LOAD, and returning to the action row forced the selection back
 * to index 0 (mp_profile_list_nav_enabled only leaves the list at sel<=0) — so
 * DELETE could only ever target profile 0. B leaves pick mode. */
static int  s_mp_prof_del_pick[TD5_MAX_HUMAN_PLAYERS];

/* [SELECTABLE HORNS] Per-player cursor for the horn picker (pane sub-state 4).
 * The tab is the category (TD5 / TD6 / MEMES) and the selection is the row
 * inside it; the selection resets to the top on a tab change so the cursor can
 * never sit past the end of a shorter tab. */
static int s_mp_horn_tab[TD5_MAX_HUMAN_PLAYERS];
static int s_mp_horn_sel[TD5_MAX_HUMAN_PLAYERS];

/* Clamp the per-player horn cursor into [0, count) of its current tab. */
static void mp_horn_clamp(int p) {
    int cnt;
    if (s_mp_horn_tab[p] < 0) s_mp_horn_tab[p] = 0;
    if (s_mp_horn_tab[p] >= TD5_HORN_CAT_COUNT) s_mp_horn_tab[p] = TD5_HORN_CAT_COUNT - 1;
    cnt = td5_horns_count((TD5_HornCat)s_mp_horn_tab[p]);
    if (cnt <= 0) { s_mp_horn_sel[p] = 0; return; }
    if (s_mp_horn_sel[p] < 0)    s_mp_horn_sel[p] = 0;
    if (s_mp_horn_sel[p] >= cnt) s_mp_horn_sel[p] = cnt - 1;
}

/* Park the picker cursor on the player's current choice, so reopening the
 * picker shows what they already have rather than jumping back to the top. */
static void mp_horn_cursor_to_current(int p) {
    TD5_HornCat cat = TD5_HORN_CAT_TD5;
    int idx = 0;
    if (td5_horns_find(s_mp_player_horn[p], &cat, &idx) != NULL) {
        s_mp_horn_tab[p] = (int)cat;
        s_mp_horn_sel[p] = idx;
    }
    mp_horn_clamp(p);
}

/* [#3 2026-06-15] PROFILE sits BETWEEN COLOUR and OK (order NAME, COLOUR, PROFILE,
 * OK) — both in the up/down NAV sequence and in the on-screen button stack. The
 * shared header enum is fixed (NAME=0, COLOUR=1, OK=2) and MP_SET_PROFILE=3 keeps
 * the button id stable, so we drive navigation through an explicit ORDER table
 * instead of plain modulo on the id. mp_set_nav_order(profiles_on) returns the
 * visible sequence; mp_set_nav_step() advances s_mp_setup_btn within it. The same
 * order index also fixes the render slot (see frontend_mp_setup_profile_render and
 * the companion td5_frontend.c band change documented in the REPORT). */
/* [LANE ASSIST 2026-06-28] AUTO/MANUAL (TRANS) + LANE ASSIST sit between PROFILE
 * and OK, so the profile-setup screen owns the per-player transmission + steering-
 * aid choices (they used to live on the car-select pane). */
/* [SELECTABLE HORNS] HORN joins the band between LANE ASSIST and OK, and ONLY
 * with profiles on. Not because the horn needs the profile store, but because
 * the picker overlay is drawn by frontend_mp_setup_profile_render, which
 * returns early when profiles are off -- offering a row there that cannot open
 * its screen would be a dead end. TD5RE_PROFILES defaults on. */
static const int k_mp_set_order_prof[7] = { MP_SET_NAME, MP_SET_COLOUR, MP_SET_PROFILE,
                                            MP_SET_TRANS, MP_SET_LANEASSIST, MP_SET_HORN,
                                            MP_SET_OK };
static const int k_mp_set_order_noprof[5] = { MP_SET_NAME, MP_SET_COLOUR,
                                              MP_SET_TRANS, MP_SET_LANEASSIST, MP_SET_OK };
static const int *mp_set_nav_order(int profiles_on, int *count) {
    if (profiles_on) { *count = 7; return k_mp_set_order_prof; }
    *count = 5; return k_mp_set_order_noprof;
}
/* Visible-slot index (0-based, top-to-bottom) of a button id in the current order;
 * -1 if not present. Used by the render to place PROFILE between COLOUR and OK. */
static int mp_set_slot_of(int btn, int profiles_on) {
    int i, cnt; const int *ord = mp_set_nav_order(profiles_on, &cnt);
    for (i = 0; i < cnt; i++) if (ord[i] == btn) return i;
    return -1;
}
/* Step s_mp_setup_btn[p] by +/-1 through the visible order (wraps). */
static void mp_set_nav_step(int p, int dir, int profiles_on) {
    int i, cnt; const int *ord = mp_set_nav_order(profiles_on, &cnt);
    int cur = mp_set_slot_of(s_mp_setup_btn[p], profiles_on);
    if (cur < 0) cur = 0;
    i = (cur + (dir < 0 ? cnt - 1 : 1)) % cnt;
    s_mp_setup_btn[p] = ord[i];
}

/* [#11 2026-06-15] PROFILE in-use is tracked PER PLAYER (which stored profile name
 * each player currently HOLDS) rather than a write-once name set, so freeing /
 * re-loading / leaving a player releases its profile. "In use" = some CURRENT
 * holder claims that name. s_mp_prof_held[p][0]=='\0' means player p holds none.
 * mp_prof_set_held() upserts player p's holder (releasing the previous, which is
 * implicit since each slot stores exactly one name); the per-name query scans the
 * holders. (Replaces the old append-only s_prof_loaded_names[]/count.) */
static char s_mp_prof_held[TD5_MAX_HUMAN_PLAYERS][TD5_PLAYER_NAME_BUF];
/* [profile-persist 2026-06-16] Cross-phase snapshot of the per-player profile
 * holders, kept in sync by mp_prof_set_held/mp_prof_release. frontend_mp_setup_init
 * restores from this when RE-entering setup (e.g. BACK from car-select) so a loaded
 * profile is NOT lost and the player needn't reload it; frontend_mp_flow_reset
 * clears it on a fresh race. Knob TD5RE_MP_PROFILE_PERSIST (default on). */
static char s_mp_prof_held_saved[TD5_MAX_HUMAN_PLAYERS][TD5_PLAYER_NAME_BUF];
static int mp_profile_persist_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_MP_PROFILE_PERSIST");
        TD5_LOG_I(LOG_TAG, "MP profile persist across car-select back %s (TD5RE_MP_PROFILE_PERSIST)",
                  v ? "ENABLED" : "disabled");
    }
    return v;
}

static void frontend_mp_setup_init(void) {
    int p, n = s_num_human_players;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    frontend_init_return_screen(TD5_SCREEN_CAR_SELECTION);
    frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
    frontend_reset_buttons();
    frontend_set_color_panel(0);
    frontend_set_cursor_visible(0);
    for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++)
        td5_input_set_input_source(p, 0);   /* drop exclusives so scan handles poll */

    /* [#11] Fresh setup = nobody is HOLDING a profile yet (releases anything a
     * prior setup/race pinned IN USE). Holders are (re)claimed only by an explicit
     * SAVE/LOAD below; restoring a player's name/accent does NOT re-pin a profile.
     * [profile-persist 2026-06-16] EXCEPT on a BACK from car-select: the snapshot
     * still holds each player's loaded profile, so restore it (the player keeps
     * their selection and needn't reload). A fresh flow cleared the snapshot in
     * frontend_mp_flow_reset, so this restores empty there (legacy behavior). */
    for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) {
        s_mp_prof_confirm_del[p]     = 0;   /* [#delete-confirm] no stale prompt into a fresh setup */
        s_mp_prof_confirm_name[p][0] = '\0';
        s_mp_prof_del_pick[p]        = 0;   /* [#delete-pick] nor a stale pick mode */
        if (mp_profile_persist_on()) {
            strncpy(s_mp_prof_held[p], s_mp_prof_held_saved[p], sizeof(s_mp_prof_held[p]) - 1);
            s_mp_prof_held[p][sizeof(s_mp_prof_held[p]) - 1] = '\0';
        } else {
            s_mp_prof_held[p][0] = '\0';
        }
    }

    for (p = 0; p < n; p++) {
        /* [MP SESSION PERSISTENCE 2026-06] Phase-0 setup: prefer the session-saved
         * name + accent for a returning player so the NAME field and identity
         * colour come up pre-filled (the lobby START restore already mirrors them
         * into the live arrays; this keeps it correct regardless of entry order).
         * Gated by TD5RE_MP_SESSION. */
        if (!s_mp_slot_is_ai[p])   /* [MP AI TEST PLAYERS] AI keep their random identity */
            mp_session_restore_player_for_device(p);   /* [per-device 2026-06-21] */
        if (s_mp_player_accent[p] == 0)
            s_mp_player_accent[p] = (int)(k_mp_player_colors[p % TD5_MAX_HUMAN_PLAYERS] & 0x00FFFFFFu);
        s_mp_player_ready[p]  = 0;
        s_mp_setup_sub[p]     = 0;
        s_mp_setup_btn[p]     = MP_SET_NAME;
        s_mp_kbd_col[p]       = 0;
        s_mp_kbd_row[p]       = 0;
        s_mp_col_col[p]       = 0;
        s_mp_col_row[p]       = 0;
        s_mp_prof_focus[p]    = 0;   /* [#11] profile-panel cursor reset */
        s_mp_prof_act[p]      = MP_PROF_ACT_LOAD;
        s_mp_prof_sel[p]      = 0;
        s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
    }
    s_mp_simul_ready_ms = 0;
    s_mp_simul_anim_ms  = td5_plat_time_ms();
    s_anim_complete = 1;
    s_inner_state = 0x20;
    s_fe_gamepad_nav = 0;
    td5_plat_input_flush_nav();
    td5_plat_input_flush_chars();
    frontend_check_escape();
    frontend_play_sfx(4);
    TD5_LOG_I(LOG_TAG, "MP setup window for %d players", n);
}

/* ====================================================================== *
 * [#11 2026-06-15] MP PROFILE MANAGEMENT (name/colour step).
 *
 * Reachable as a 4th item (PROFILE) on each player's NAME/COLOUR/OK pane. Opens
 * a panel (s_mp_setup_sub[p] == 3) that lets the player LOAD an existing profile
 * (applies its name + accent + car + paint + colour + transmission + horn to this
 * player) or DELETE one.
 *
 * [PROFILE SAVE-ON-OK 2026-10-01] There is no SAVE action any more. Pressing OK
 * on the pane persists the player's identity as a TD5_Profile (upsert by name —
 * see mp_profile_commit_on_ok), so EDIT is just "LOAD, tweak, OK". Players kept
 * typing a name, never opening this panel, and losing the profile.
 *
 * "Load once per session": a profile already LOADED by some player this session
 * cannot be loaded again by another. Tracked by NAME (the store upserts by name,
 * so names are unique and stable across the index shuffles a DELETE causes).
 * The set is process-lifetime (session-static); cleared only by re-launch. The
 * load list greys out + skips already-loaded entries.
 * (Constants + per-player cursor statics are declared above frontend_mp_setup_init
 * so that init can reset them.)
 * ====================================================================== */

/* [#11] Is `name` currently HELD by any player OTHER than `except_p` (pass -1 to
 * mean "by anyone")? Replaces the append-only loaded-set query: scans the live
 * per-player holders so a release (load-different / clear / leave) immediately
 * frees the name. Both the LOAD gate and the list "(IN USE)" greying use it. */
static int mp_prof_name_in_use_ex(const char *name, int except_p) {
    int q;
    if (!name || !name[0]) return 0;
    for (q = 0; q < TD5_MAX_HUMAN_PLAYERS; q++) {
        if (q == except_p) continue;
        if (_stricmp(s_mp_prof_held[q], name) == 0) return 1;
    }
    return 0;
}
/* Set player p's CURRENT holder to `name` (NULL/empty releases). Implicitly drops
 * whatever p held before, so loading a different profile frees the old one. */
static void mp_prof_set_held(int p, const char *name) {
    if (p < 0 || p >= TD5_MAX_HUMAN_PLAYERS) return;
    if (!name || !name[0]) { s_mp_prof_held[p][0] = '\0'; s_mp_prof_held_saved[p][0] = '\0'; return; }
    strncpy(s_mp_prof_held[p], name, sizeof(s_mp_prof_held[p]) - 1);
    s_mp_prof_held[p][sizeof(s_mp_prof_held[p]) - 1] = '\0';
    /* [profile-persist] mirror into the cross-phase snapshot so a BACK from
     * car-select restores this holder (see frontend_mp_setup_init). */
    strncpy(s_mp_prof_held_saved[p], s_mp_prof_held[p], sizeof(s_mp_prof_held_saved[p]) - 1);
    s_mp_prof_held_saved[p][sizeof(s_mp_prof_held_saved[p]) - 1] = '\0';
}
static void mp_prof_release(int p) {                      /* p stops holding any profile */
    if (p >= 0 && p < TD5_MAX_HUMAN_PLAYERS) { s_mp_prof_held[p][0] = '\0'; s_mp_prof_held_saved[p][0] = '\0'; }
}

/* Build current player identity into a TD5_Profile for SAVE. */
static void mp_prof_fill_from_player(int p, TD5_Profile *out) {
    memset(out, 0, sizeof(*out));
    strncpy(out->name, s_mp_player_name[p], sizeof(out->name) - 1);
    out->accent = s_mp_player_accent[p];
    out->car    = s_mp_player_car[p];
    out->paint  = s_mp_player_paint[p];
    out->color  = s_mp_player_color[p];
    out->trans  = s_mp_player_trans[p];
    strncpy(out->horn, s_mp_player_horn[p], sizeof(out->horn) - 1);
}

/* Apply a loaded profile to a player's live identity (name + accent + car). */
static void mp_prof_apply_to_player(int p, const TD5_Profile *pr) {
    strncpy(s_mp_player_name[p], pr->name, sizeof(s_mp_player_name[p]) - 1);
    s_mp_player_name[p][sizeof(s_mp_player_name[p]) - 1] = '\0';
    s_mp_player_accent[p] = pr->accent;
    s_mp_player_color[p]  = pr->color;
    s_mp_player_paint[p]  = pr->paint;
    s_mp_player_trans[p]  = pr->trans;
    /* [SELECTABLE HORNS] A saved id whose sound no longer exists (a deleted
     * meme file, or a profile written on another machine) resolves to NULL and
     * is dropped here rather than carried around as a dangling choice. */
    if (td5_horns_find(pr->horn, NULL, NULL) != NULL) {
        /* The id came back from the catalogue, so it already fits the field;
         * copy the measured length rather than a padded strncpy. */
        size_t hl = strlen(pr->horn);
        if (hl > sizeof(s_mp_player_horn[p]) - 1) hl = sizeof(s_mp_player_horn[p]) - 1;
        memcpy(s_mp_player_horn[p], pr->horn, hl);
        s_mp_player_horn[p][hl] = '\0';
    } else {
        s_mp_player_horn[p][0] = '\0';
    }
    if (pr->car >= 0 && pr->car < TD5_CAR_COUNT) s_mp_player_car[p] = pr->car;
    /* [PROFILE CAR COLOUR 2026-06-30] A loaded profile's saved body colour/paint
     * is an explicit pick — keep it (suppress the accent auto-default). A profile
     * with no saved car colour (color==-1, paint==0) clears the flag so the
     * accent default applies when the car grid opens. */
    s_mp_car_color_user_set[p] = (pr->color >= 0 || pr->paint != 0) ? 1 : 0;
}

/* Clamp the per-player list cursor into [0, count). */
static void mp_prof_clamp_sel(int p) {
    int cnt = td5_save_profile_count();
    if (cnt <= 0) { s_mp_prof_sel[p] = 0; return; }
    if (s_mp_prof_sel[p] < 0)    s_mp_prof_sel[p] = 0;
    if (s_mp_prof_sel[p] >= cnt) s_mp_prof_sel[p] = cnt - 1;
}

/* [#delete-confirm 2026-06-27] Store index of the profile whose name matches
 * `name` (case-insensitive), or -1 if none. A confirmed DELETE re-finds its
 * target this way so it removes the exact named profile the prompt showed —
 * never a neighbour shifted into that slot by another player's delete. */
static int mp_prof_index_of_name(const char *name) {
    int i, cnt = td5_save_profile_count();
    if (!name || !name[0]) return -1;
    for (i = 0; i < cnt; i++) {
        TD5_Profile pr;
        if (td5_save_profile_get(i, &pr) && _stricmp(pr.name, name) == 0) return i;
    }
    return -1;
}

/* [#3 2026-06-15] Profile-LIST nav fix. The old handler jumped focus list->actions
 * on ANY up press (BEFORE the list-scroll block), so UP never decremented the
 * selection and index 0 was unreachable/unselectable. Knob TD5RE_MP_PROFILE_LIST_NAV
 * (default on; "0" restores the old "any-up-leaves-the-list" behaviour). */
static int mp_profile_list_nav_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_PROFILE_LIST_NAV");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP profile list nav (#3) %s (TD5RE_MP_PROFILE_LIST_NAV=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

/* Handle one player's input while the profile panel (sub==3) is open. Returns
 * nothing; sets s_mp_setup_sub[p]=0 to close. */
/* [SELECTABLE HORNS] Horn-picker panel input (pane sub-state 4).
 *
 * LEFT/RIGHT switch tab, UP/DOWN scroll the tab's list (auto-repeat), A commits
 * the highlighted horn AND previews it, X clears back to the car's own horn,
 * B closes.
 *
 * ANTI-SPAM: navigating never plays a horn, only the nav ping. A sample is
 * heard solely on a commit. That ordering is what makes hold-to-scroll harmless
 * -- auto-repeat fires on the list cursor, which has no sound attached to it --
 * and it is also why td5_sound_preview_horn no longer rate-limits commits: with
 * nothing repeating there was no spam to throttle, and the 1 s window it used to
 * apply silently ate every A press made less than a second after the last one
 * (see the 2026-10-01 note on horn_preview_window_ms). A 0 return now means the
 * sample genuinely failed to load, which is what the fallback blip reports.
 */
static void mp_horn_panel_input(int p, uint32_t bits, uint32_t edge, uint32_t now) {
    int cnt;

    mp_horn_clamp(p);
    cnt = td5_horns_count((TD5_HornCat)s_mp_horn_tab[p]);

    /* Tab switch. Selection restarts at the top: tabs have different lengths, and
     * carrying a row index across them would land somewhere arbitrary. */
    if (edge & 1) {
        s_mp_horn_tab[p] = (s_mp_horn_tab[p] + TD5_HORN_CAT_COUNT - 1) % TD5_HORN_CAT_COUNT;
        s_mp_horn_sel[p] = 0;
        s_mp_rep_ms[p]   = 0;
        frontend_play_sfx(2);
        return;
    }
    if (edge & 2) {
        s_mp_horn_tab[p] = (s_mp_horn_tab[p] + 1) % TD5_HORN_CAT_COUNT;
        s_mp_horn_sel[p] = 0;
        s_mp_rep_ms[p]   = 0;
        frontend_play_sfx(2);
        return;
    }

    /* List scroll, same auto-repeat helper the profile list uses. */
    if (cnt > 0 && mp_repeat_fire(p, bits & 0x0Cu, edge & 0x0Cu, now)) {
        if (bits & 4) s_mp_horn_sel[p]--;
        if (bits & 8) s_mp_horn_sel[p]++;
        mp_horn_clamp(p);
        frontend_play_sfx(2);
    }

    if (edge & 0x80) {          /* X = clear back to the car's own horn */
        s_mp_player_horn[p][0] = '\0';
        td5_sound_stop_horn_preview();
        frontend_play_sfx(3);
        TD5_LOG_I(LOG_TAG, "MP horn: P%d cleared (car default)", p);
        return;
    }

    if (edge & 0x10) {          /* A = commit + preview */
        const TD5_HornEntry *h = td5_horns_get((TD5_HornCat)s_mp_horn_tab[p], s_mp_horn_sel[p]);
        if (!h) { frontend_play_sfx(10); return; }
        {
            size_t hl = strlen(h->id);
            if (hl > sizeof(s_mp_player_horn[p]) - 1) hl = sizeof(s_mp_player_horn[p]) - 1;
            memcpy(s_mp_player_horn[p], h->id, hl);
            s_mp_player_horn[p][hl] = '\0';
        }
        /* The pick is committed whether or not the sample is audible: a failed
         * preview must not silently drop the choice.
         *
         * [MP QUIET MENUS 2026-10-01] The fallback cue is 10 (Uh-Oh, "rejected")
         * rather than 3 (the confirm ping): 3 is muted during a local MP flow,
         * which would leave a genuinely missing horn sample with NO feedback at
         * all, and "this one did not load" is a rejection anyway -- which is
         * already what the missing-entry branch above reports. */
        if (!td5_sound_preview_horn(h->wav, h->zip)) frontend_play_sfx(10);
        TD5_LOG_I(LOG_TAG, "MP horn: P%d picked '%s' (%s)", p, h->id, h->label);
        return;
    }

    if (edge & 0x20) {          /* B = close */
        s_mp_setup_sub[p] = 0;
        s_mp_rep_ms[p]    = 0;
        td5_sound_stop_horn_preview();
        frontend_play_sfx(5);
    }
}

static void mp_prof_panel_input(int p, uint32_t bits, uint32_t edge, uint32_t now) {
    int cnt = td5_save_profile_count();
    mp_prof_clamp_sel(p);

    /* [#delete-confirm 2026-06-27] A "DELETE '<name>'? Y/N" prompt is armed for
     * this player: modal. A confirms (delete ONLY the named profile), B/X cancel.
     * Swallow every other nav this frame so the keypress can't also drive the
     * panel underneath, and so the same A that armed the prompt (still held, no
     * fresh rising edge) cannot self-confirm. */
    if (s_mp_prof_confirm_del[p]) {
        if (edge & 0x10) {                          /* A = YES, delete */
            int didx = mp_prof_index_of_name(s_mp_prof_confirm_name[p]);
            TD5_Profile pr;
            if (didx >= 0 && td5_save_profile_get(didx, &pr) &&
                td5_save_profile_delete(didx)) {
                int q;
                /* A deleted profile can't be in use by anyone — release every
                 * holder of that name (the store reindexes; holders are by name). */
                for (q = 0; q < TD5_MAX_HUMAN_PLAYERS; q++)
                    if (_stricmp(s_mp_prof_held[q], pr.name) == 0) mp_prof_release(q);
                frontend_play_sfx(3);
                mp_prof_clamp_sel(p);
                TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE CONFIRMED '%s'", p, pr.name);
            } else {
                frontend_play_sfx(10);              /* gone already (a concurrent delete) */
                TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE confirm — '%s' no longer present",
                          p, s_mp_prof_confirm_name[p]);
            }
            s_mp_prof_confirm_del[p]     = 0;
            s_mp_prof_confirm_name[p][0] = '\0';
            s_mp_prof_del_pick[p]        = 0;   /* [#delete-pick] done -> leave pick mode */
        } else if (edge & (0x20u | 0x80u)) {        /* B or X = NO, cancel */
            s_mp_prof_confirm_del[p]     = 0;
            s_mp_prof_confirm_name[p][0] = '\0';
            /* Stay in PICK mode so a mis-aimed confirm can be re-aimed at
             * another row without re-entering DELETE from the action row. */
            frontend_play_sfx(5);
            TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE cancelled", p);
        }
        return;   /* modal — eat the rest of this frame's panel input */
    }

    /* [#delete-pick 2026-09-29] Pick mode is only meaningful with a focused
     * list and at least one profile; drop it if the store emptied out. */
    if (s_mp_prof_del_pick[p] && cnt <= 0) s_mp_prof_del_pick[p] = 0;

    if (mp_profile_list_nav_enabled()) {
        /* [#3] LEFT/RIGHT pick the action (SAVE/LOAD/DELETE) on the action row.
         * Vertical nav:
         *   - on the ACTION row, DOWN enters the LIST at the current selection
         *     (clamped) so index 0 stays reachable (we do NOT advance past it);
         *   - on the LIST, UP DECREMENTS the selection (auto-repeat) and only
         *     hands focus back to the action row when ALREADY at the top (sel<=0);
         *   - on the LIST, DOWN INCREMENTS the selection (auto-repeat).
         * A on the list LOADs the selected profile (handled below). */
        if (s_mp_prof_focus[p] == 0) {
            if (edge & 1) { s_mp_prof_act[p] = (s_mp_prof_act[p] + MP_PROF_ACT_COUNT - 1) % MP_PROF_ACT_COUNT; frontend_play_sfx(2); }
            if (edge & 2) { s_mp_prof_act[p] = (s_mp_prof_act[p] + 1) % MP_PROF_ACT_COUNT;                     frontend_play_sfx(2); }
            if ((edge & 8) && cnt > 0) {                 /* DOWN: actions -> list */
                s_mp_prof_focus[p] = 1;
                mp_prof_clamp_sel(p);                    /* land on current selection (e.g. index 0) */
                s_mp_rep_ms[p] = now + 320u;             /* arm so the entering press doesn't also scroll */
                frontend_play_sfx(2);
            }
        } else {
            /* On the list: UP at the top returns to actions; otherwise UP/DOWN
             * scroll the selection with auto-repeat. */
            if ((edge & 4) && s_mp_prof_sel[p] <= 0) {   /* already top -> back to actions */
                s_mp_prof_focus[p] = 0;
                s_mp_prof_del_pick[p] = 0;   /* [#delete-pick] leaving the list ends pick mode */
                s_mp_rep_ms[p] = 0;
                frontend_play_sfx(2);
            } else if (mp_repeat_fire(p, bits & 0x0Cu, edge & 0x0Cu, now)) {
                if (bits & 4) s_mp_prof_sel[p]--;
                if (bits & 8) s_mp_prof_sel[p]++;
                mp_prof_clamp_sel(p);
            }
        }
    } else {
    /* LEFT/RIGHT pick the action (SAVE/LOAD/DELETE) when focus is the action row;
     * UP/DOWN move between the action row and the list, and scroll the list. */
    if (edge & 4) {  /* UP */
        if (s_mp_prof_focus[p] == 1) {
            s_mp_prof_focus[p] = 0;                                /* list -> actions */
            s_mp_prof_del_pick[p] = 0;                             /* [#delete-pick] */
        }
        frontend_play_sfx(2);
    }
    if (edge & 8) {  /* DOWN */
        if (s_mp_prof_focus[p] == 0 && cnt > 0) s_mp_prof_focus[p] = 1; /* actions -> list */
        frontend_play_sfx(2);
    }
    if (s_mp_prof_focus[p] == 0) {
        if (edge & 1) { s_mp_prof_act[p] = (s_mp_prof_act[p] + MP_PROF_ACT_COUNT - 1) % MP_PROF_ACT_COUNT; frontend_play_sfx(2); }
        if (edge & 2) { s_mp_prof_act[p] = (s_mp_prof_act[p] + 1) % MP_PROF_ACT_COUNT;                     frontend_play_sfx(2); }
    } else {
        /* list scroll with auto-repeat */
        if (mp_repeat_fire(p, bits & 0x0Cu, edge & 0x0Cu, now)) {
            if (bits & 4) s_mp_prof_sel[p]--;
            if (bits & 8) s_mp_prof_sel[p]++;
            mp_prof_clamp_sel(p);
        }
    }
    }

    if (edge & 0x10) {  /* A = activate */
        int act = s_mp_prof_act[p];
        /* [#delete-pick 2026-09-29] A on the list means DELETE-THIS-ONE while
         * pick mode is armed, and LOAD otherwise. The old code forced LOAD
         * unconditionally, which is why DELETE could never reach a row past
         * index 0 (see s_mp_prof_del_pick's comment). */
        if (s_mp_prof_focus[p] == 1)
            act = s_mp_prof_del_pick[p] ? MP_PROF_ACT_DELETE : MP_PROF_ACT_LOAD;
        /* [PROFILE SAVE-ON-OK 2026-10-01] MP_PROF_ACT_SAVE used to live here. It is
         * gone: the panel is now LOAD / DELETE only, and persisting the identity is
         * done by mp_profile_commit_on_ok when the player presses OK on their pane.
         * Players kept typing a name, never opening this panel, and losing it. */
        if (act == MP_PROF_ACT_LOAD) {
            TD5_Profile pr;
            if (cnt > 0 && td5_save_profile_get(s_mp_prof_sel[p], &pr)) {
                /* [#11] Block only if ANOTHER player currently holds it; p re-loading
                 * its own held profile is fine. Loading releases p's previous hold. */
                if (mp_prof_name_in_use_ex(pr.name, p)) {
                    frontend_play_sfx(10);   /* in use by another player -> blocked */
                    TD5_LOG_I(LOG_TAG, "MP profile: P%d LOAD '%s' BLOCKED (in use by another)", p, pr.name);
                } else {
                    mp_prof_apply_to_player(p, &pr);
                    mp_prof_set_held(p, pr.name);   /* releases p's prior hold implicitly */
                    frontend_play_sfx(3);
                    TD5_LOG_I(LOG_TAG, "MP profile: P%d LOAD '%s' (car=%d, now held)", p, pr.name, pr.car);
                }
            } else {
                frontend_play_sfx(10);
            }
        } else if (s_mp_prof_focus[p] == 0) {   /* DELETE pressed on the ACTION row */
            /* [#delete-pick 2026-09-29] Stage 1: enter PICK mode instead of
             * acting on whatever s_mp_prof_sel[p] happened to be. Focus moves
             * into the list so UP/DOWN can reach ANY row — the reason the old
             * flow was stuck on index 0 is that the only way back to the action
             * row (to press DELETE) was UP at sel<=0, which forced the
             * selection to 0 first. */
            if (cnt > 0) {
                s_mp_prof_focus[p]    = 1;
                s_mp_prof_del_pick[p] = 1;
                mp_prof_clamp_sel(p);
                s_mp_rep_ms[p] = now + 320u;   /* the entering press must not also scroll */
                frontend_play_sfx(2);
                TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE -> pick mode (sel=%d of %d)",
                          p, s_mp_prof_sel[p], cnt);
            } else {
                frontend_play_sfx(10);   /* nothing to delete */
            }
        } else { /* DELETE confirmed target = the row the player picked */
            /* [#delete-confirm 2026-06-27] Don't wipe the profile here — arm a
             * per-player "DELETE '<name>'? Y/N" prompt naming the SELECTED
             * profile. The modal block at the top of this handler performs the
             * actual delete (of only that named profile) once the player
             * confirms with A; B/X cancels and nothing is removed. */
            TD5_Profile pr;
            if (cnt > 0 && td5_save_profile_get(s_mp_prof_sel[p], &pr)) {
                s_mp_prof_confirm_del[p] = 1;
                strncpy(s_mp_prof_confirm_name[p], pr.name,
                        sizeof(s_mp_prof_confirm_name[p]) - 1);
                s_mp_prof_confirm_name[p][sizeof(s_mp_prof_confirm_name[p]) - 1] = '\0';
                frontend_play_sfx(2);
                TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE '%s' (idx %d) -> confirm prompt",
                          p, pr.name, s_mp_prof_sel[p]);
            } else {
                frontend_play_sfx(10);   /* nothing selected to delete */
            }
        }
    }
    if (edge & 0x20) {  /* B */
        if (s_mp_prof_del_pick[p]) {
            /* [#delete-pick 2026-09-29] B in pick mode abandons the delete and
             * returns to the SAVE/LOAD/DELETE row — it does NOT close the panel,
             * so a player who entered DELETE by mistake loses nothing. */
            s_mp_prof_del_pick[p] = 0;
            s_mp_prof_focus[p]    = 0;
            s_mp_rep_ms[p] = 0;
            frontend_play_sfx(5);
            TD5_LOG_I(LOG_TAG, "MP profile: P%d DELETE pick cancelled", p);
        } else {        /* close panel (back to NAME/COLOUR/PROFILE/OK) */
            s_mp_setup_sub[p] = 0;
            s_mp_rep_ms[p] = 0;
            frontend_play_sfx(5);
        }
    }
}

/* [#4 2026-06-15] Back/cancel out of the MP NAME/COLOUR setup screen drops the
 * whole roster (names, colours, profiles, positions) back to the lobby, so a
 * stray B is costly. Guard it with a CONFIRM prompt: the first Back ARMS a
 * "LEAVE? Y/N" overlay (drawn by frontend_mp_setup_profile_render); A/confirm
 * leaves, B/ESC cancels, and it auto-disarms after a few seconds so nobody gets
 * stuck. Knob TD5RE_MP_BACK_CONFIRM (default on; "0" = old instant back). */
static int mp_back_confirm_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_BACK_CONFIRM");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP setup back-confirm (#4) %s (TD5RE_MP_BACK_CONFIRM=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}
static int      s_mp_setup_confirm_back = 0;   /* 1 = "LEAVE? Y/N" prompt is up */
static uint32_t s_mp_setup_confirm_ms   = 0;   /* arm time (for the auto-disarm timeout) */
#define MP_BACK_CONFIRM_TIMEOUT_MS 5000u

/* [PROFILE AUTOSAVE 2026-06-30] When players leave the NAME/COLOUR setup going
 * FORWARD (everyone OK'd -> position/car grid), persist any human whose typed
 * name is NOT yet a stored profile. This rescues a player who typed a NEW name
 * but forgot to open PROFILE -> SAVE: the identity (name + accent + car + paint
 * + colour + trans) is created as a reusable TD5_Profile. Names that already
 * match a stored profile are left untouched — no silent overwrite of an existing
 * profile's settings. Gated by mp_profiles_enabled() + TD5RE_MP_PROFILE_AUTOSAVE
 * (default on). No original-binary basis: the profile store is a port feature. */
static int mp_profile_autosave_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_PROFILE_AUTOSAVE");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP profile autosave-on-advance %s (TD5RE_MP_PROFILE_AUTOSAVE=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}
static void mp_autosave_unsaved_profiles(int n) {
    int p;
    if (!mp_profiles_enabled() || !mp_profile_autosave_enabled()) return;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    for (p = 0; p < n; p++) {
        TD5_Profile pr;
        int slot;
        if (s_mp_slot_is_ai[p]) continue;              /* AI keep their throwaway identity */
        if (!s_mp_player_name[p][0]) continue;         /* nothing typed */
        if (mp_prof_index_of_name(s_mp_player_name[p]) >= 0) continue; /* already a saved profile */
        mp_prof_fill_from_player(p, &pr);
        slot = td5_save_profile_save(&pr);
        if (slot >= 0) {
            mp_prof_set_held(p, pr.name);              /* mirror the manual-SAVE bookkeeping */
            TD5_LOG_I(LOG_TAG, "MP profile: P%d AUTO-SAVED new '%s' -> slot %d (forgot to save)",
                      p, pr.name, slot);
        } else {
            TD5_LOG_W(LOG_TAG, "MP profile: P%d auto-save '%s' FAILED (store full?)",
                      p, s_mp_player_name[p]);
        }
    }
}

/* [PROFILE SAVE-ON-OK 2026-10-01] Persist player p's identity the moment THEY
 * press OK on their own pane. This replaces the SAVE button, which is gone from
 * the PROFILE panel (LOAD / DELETE remain).
 *
 * Why OK and not the batch pass: mp_autosave_unsaved_profiles only ran once
 * EVERYONE had OK'd and the flow advanced to the position/car grid, so a player
 * who typed a name and then backed out — or who sat in a lobby somebody else
 * left — lost it. OK is the player's own confirmation of their own identity, so
 * it is the honest commit point, and it fires per player with no dependency on
 * the rest of the lobby. The batch pass is kept as a backstop for anything that
 * reaches the grid without an OK edge (AI auto-resolve, session restore).
 *
 * UPSERT, not create-only. With no SAVE button there is no other way to update a
 * profile, so OK must also persist edits to one the player LOADed and then
 * tweaked (colour, car, paint, transmission, horn). td5_save_profile_save is
 * already an upsert keyed on the name, so this is a single call either way.
 * The one thing it will NOT do is overwrite a stored profile that ANOTHER player
 * currently holds this session — that is the same "in use" rule the LOAD gate
 * enforces, and it stops P2 typing P1's name and silently rewriting P1's car.
 *
 * Save format is untouched (same TD5_Profile, same upsert-by-name store), so
 * progress files written by older builds load unchanged.
 * Gated by mp_profiles_enabled() + TD5RE_MP_PROFILE_AUTOSAVE (default on). */
static void mp_profile_commit_on_ok(int p) {
    TD5_Profile pr;
    int existing, slot;

    if (!mp_profiles_enabled() || !mp_profile_autosave_enabled()) return;
    if (p < 0 || p >= TD5_MAX_HUMAN_PLAYERS) return;
    if (s_mp_slot_is_ai[p]) return;              /* AI identities are throwaway */
    if (!s_mp_player_name[p][0]) return;         /* nothing typed -> nothing to save */

    /* Another player is holding a profile under this exact name: do not touch the
     * stored copy. p keeps the typed name for THIS race, it just isn't persisted. */
    if (mp_prof_name_in_use_ex(s_mp_player_name[p], p)) {
        TD5_LOG_I(LOG_TAG, "MP profile: P%d OK '%s' NOT saved (name held by another player)",
                  p, s_mp_player_name[p]);
        return;
    }

    existing = mp_prof_index_of_name(s_mp_player_name[p]);
    mp_prof_fill_from_player(p, &pr);
    slot = td5_save_profile_save(&pr);
    if (slot >= 0) {
        mp_prof_set_held(p, pr.name);            /* same bookkeeping the old SAVE did */
        TD5_LOG_I(LOG_TAG, "MP profile: P%d OK -> %s '%s' (slot %d, held)",
                  p, existing >= 0 ? "UPDATED" : "CREATED", pr.name, slot);
    } else {
        TD5_LOG_W(LOG_TAG, "MP profile: P%d OK -> save '%s' FAILED (store full?)",
                  p, s_mp_player_name[p]);
    }
}

static void frontend_mp_setup_update(void) {
    int p, n = s_num_human_players;
    int all_ready = 1, want_back = 0;
    uint32_t now = td5_plat_time_ms();
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    /* [disconnect-modal] freeze + reconnect modal if a pad dropped mid-setup. */
    if (frontend_mp_setup_disconnect_check(n)) return;

    mp_ai_autoresolve(n);   /* [MP AI TEST PLAYERS] AI keep their random name/colour, stay ready */

    /* [persist-on-edit 2026-06-21] Keep the session store in sync with the live
     * name/colour so they survive backing out (even to the main menu) pre-race. */
    mp_session_save_live_roster(n);

    if (s_inner_state == 0x20) {   /* slide-in animation */
        for (p = 0; p < n; p++) s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        frontend_check_escape();
        s_mp_setup_confirm_back = 0;   /* never carry a stale prompt into a fresh slide-in */
        if (now - s_mp_simul_anim_ms >= MP_SIMUL_ANIM_MS) s_inner_state = 0x21;
        return;
    }

    /* [#4] "LEAVE? Y/N" prompt is up: modal — A (any player) confirms the exit,
     * B/ESC cancels, and it auto-disarms after the timeout. Swallow this frame's
     * nav so the keypress doesn't also drive the panes underneath. */
    if (s_mp_setup_confirm_back) {
        int confirm = 0, cancel = 0;
        for (p = 0; p < n; p++) {
            uint32_t bits = mp_simul_player_nav(p);
            uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
            s_mp_pane_nav_prev[p] = bits;
            if (edge & 0x10) confirm = 1;   /* A = yes, leave */
            if (edge & 0x20) cancel  = 1;   /* B = no, stay   */
        }
        if (frontend_check_escape()) cancel = 1;
        if (!confirm && now - s_mp_setup_confirm_ms >= MP_BACK_CONFIRM_TIMEOUT_MS) cancel = 1;
        if (confirm) {
            s_mp_setup_confirm_back = 0;
            TD5_LOG_I(LOG_TAG, "MP setup: back CONFIRMED -> lobby");
            mp_simul_back_to_lobby(n);
            return;
        }
        if (cancel) {
            s_mp_setup_confirm_back = 0;
            frontend_play_sfx(5);
            TD5_LOG_I(LOG_TAG, "MP setup: back cancelled");
        }
        return;   /* hold here until resolved */
    }

    for (p = 0; p < n; p++) {
        uint32_t bits = mp_simul_player_nav(p);
        uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
        int isk = (s_mp_join_device[p] == 0);
        s_mp_pane_nav_prev[p] = bits;

        if (s_mp_setup_sub[p] == 1) {            /* NAME entry */
            if (isk) {
                int ch;
                while ((ch = td5_plat_input_get_char()) != 0) {
                    if (ch == '\r' || ch == '\n') { s_mp_setup_sub[p] = 0; frontend_play_sfx(3); break; }
                    else if (ch == '\b') mp_setup_name_backspace(p);
                    else if (ch >= 0x20 && ch < 0x7f) mp_setup_name_append(p, (char)ch);
                }
            } else {
                int row = s_mp_kbd_row[p], col = s_mp_kbd_col[p];
                int rowlen = (row < MP_KBD_LETTER_ROWS) ? (int)strlen(k_mp_kbd_rows[row]) : 3;
                /* [#15b] Hold-to-move: the d-pad cursor auto-repeats while a
                 * direction stays held (first step on the rising edge, then a
                 * steady rate) — same mp_repeat_fire idiom as the colour grid. */
                if (mp_repeat_fire(p, bits & 0x0Fu, edge & 0x0Fu, now)) {
                    if (bits & 1) { if (col > 0) col--; }
                    if (bits & 2) { if (col < rowlen - 1) col++; }
                    if (bits & 4) { if (row > 0) row--; }
                    if (bits & 8) { if (row < MP_KBD_ROWS - 1) row++; }
                    frontend_play_sfx(2);
                }
                rowlen = (row < MP_KBD_LETTER_ROWS) ? (int)strlen(k_mp_kbd_rows[row]) : 3;
                if (col > rowlen - 1) col = rowlen - 1;
                s_mp_kbd_row[p] = row; s_mp_kbd_col[p] = col;
                if (edge & 0x10) {
                    if (row < MP_KBD_LETTER_ROWS) { mp_setup_name_append(p, k_mp_kbd_rows[row][col]); frontend_play_sfx(2); }
                    else if (col == 0) { mp_setup_name_append(p, ' '); frontend_play_sfx(2); }
                    else if (col == 1) { mp_setup_name_backspace(p); frontend_play_sfx(2); }
                    else { s_mp_setup_sub[p] = 0; frontend_play_sfx(3); }   /* DONE */
                }
                /* [#15a] X (0x80) = delete one character (same as BACKSPACE). */
                if (edge & 0x80) { mp_setup_name_backspace(p); frontend_play_sfx(2); }
                if (edge & 0x40) { s_mp_setup_sub[p] = 0; frontend_play_sfx(3); }  /* Start = finish */
                if (edge & 0x20) { s_mp_setup_sub[p] = 0; frontend_play_sfx(5); }
            }
            all_ready = 0;
            continue;
        }

        if (s_mp_setup_sub[p] == 2) {            /* COLOUR picker (16x16 HSV grid) */
            /* Auto-repeat: hold a direction to keep scrolling at a moderate rate. */
            if (mp_repeat_fire(p, bits, edge, now)) {
                if (bits & 1) { if (s_mp_col_col[p] > 0) s_mp_col_col[p]--; }
                if (bits & 2) { if (s_mp_col_col[p] < MP_COL_COLS - 1) s_mp_col_col[p]++; }
                if (bits & 4) { if (s_mp_col_row[p] > 0) s_mp_col_row[p]--; }
                if (bits & 8) { if (s_mp_col_row[p] < MP_COL_ROWS - 1) s_mp_col_row[p]++; }
                s_mp_player_accent[p] = (int)mp_setup_grid_color(s_mp_col_col[p], s_mp_col_row[p]);
                frontend_play_sfx(2);
            }
            if (edge & 0x10) { s_mp_setup_sub[p] = 0; s_mp_rep_ms[p] = 0; frontend_play_sfx(3); }
            if (edge & 0x20) { s_mp_setup_sub[p] = 0; s_mp_rep_ms[p] = 0; frontend_play_sfx(5); }
            all_ready = 0;
            continue;
        }

        if (s_mp_setup_sub[p] == 3) {            /* [#11] PROFILE management panel */
            mp_prof_panel_input(p, bits, edge, now);
            all_ready = 0;
            continue;
        }

        if (s_mp_setup_sub[p] == 4) {            /* [SELECTABLE HORNS] horn picker */
            mp_horn_panel_input(p, bits, edge, now);
            all_ready = 0;
            continue;
        }

        if (s_mp_player_ready[p]) {
            if (edge & 0x10) { s_mp_player_ready[p] = 0; s_mp_simul_ready_ms = 0; frontend_play_sfx(5); }
            if (edge & 0x20) want_back = 1;
            continue;
        }

        /* idle: navigate NAME / COLOUR / [PROFILE] / OK. [#3] PROFILE sits BETWEEN
         * COLOUR and OK — drive the cursor through the explicit ORDER table (not
         * plain modulo on the id) so UP/DOWN visit NAME->COLOUR->PROFILE->OK. With
         * TD5RE_PROFILES off the order is NAME->COLOUR->OK (PROFILE absent). */
        {
            int pon = mp_profiles_enabled();
            if (mp_set_slot_of(s_mp_setup_btn[p], pon) < 0) s_mp_setup_btn[p] = MP_SET_NAME; /* knob toggled / stale id */
            if (edge & 4) { mp_set_nav_step(p, -1, pon); frontend_play_sfx(2); }
            if (edge & 8) { mp_set_nav_step(p, +1, pon); frontend_play_sfx(2); }
            /* [LANE ASSIST 2026-06-28] LEFT/RIGHT flips the AUTO/MANUAL + LANE ASSIST
             * on/off rows (act also flips them, below). Other rows ignore L/R here. */
            if (edge & 3) {
                if (s_mp_setup_btn[p] == MP_SET_TRANS)
                    { s_mp_player_trans[p] = !s_mp_player_trans[p]; frontend_play_sfx(3); }
                else if (s_mp_setup_btn[p] == MP_SET_LANEASSIST)
                    { s_mp_player_laneassist[p] = !s_mp_player_laneassist[p]; frontend_play_sfx(3); }
            }
        }
        if (edge & 0x10) {
            if (s_mp_setup_btn[p] == MP_SET_NAME)   { s_mp_setup_sub[p] = 1; if (isk) td5_plat_input_flush_chars(); frontend_play_sfx(3); }
            else if (s_mp_setup_btn[p] == MP_SET_COLOUR) { s_mp_setup_sub[p] = 2; frontend_play_sfx(3); }
            else if (s_mp_setup_btn[p] == MP_SET_PROFILE && mp_profiles_enabled()) {
                s_mp_setup_sub[p]        = 3;       /* open profile panel */
                s_mp_prof_focus[p]       = 0;
                s_mp_prof_act[p]         = MP_PROF_ACT_LOAD;
                s_mp_rep_ms[p]           = 0;
                s_mp_prof_confirm_del[p] = 0;       /* [#delete-confirm] never open with a stale prompt */
                mp_prof_clamp_sel(p);
                frontend_play_sfx(3);
            }
            else if (s_mp_setup_btn[p] == MP_SET_TRANS)
                { s_mp_player_trans[p] = !s_mp_player_trans[p]; frontend_play_sfx(3); }
            else if (s_mp_setup_btn[p] == MP_SET_LANEASSIST)
                { s_mp_player_laneassist[p] = !s_mp_player_laneassist[p]; frontend_play_sfx(3); }
            else if (s_mp_setup_btn[p] == MP_SET_HORN) {
                s_mp_setup_sub[p] = 4;              /* open the horn picker */
                s_mp_rep_ms[p]    = 0;
                mp_horn_cursor_to_current(p);
                frontend_play_sfx(3);
            }
            else {                                                     /* OK */
                /* [PROFILE SAVE-ON-OK 2026-10-01] OK confirms this player's name +
                 * look, so OK is the save. Done BEFORE marking ready so the stored
                 * profile reflects exactly what the pane showed at confirm time. */
                s_mp_player_ready[p] = 1;
                mp_profile_commit_on_ok(p);
                frontend_play_sfx(3);
            }
        }
        if (edge & 0x20) want_back = 1;
    }

    if (frontend_check_escape()) {
        /* A keyboard player mid name-entry OR in the profile panel: ESC just
         * leaves that sub-screen. Otherwise ESC backs the whole setup out to the
         * lobby. */
        int handled = 0;
        for (p = 0; p < n; p++)
            if (s_mp_join_device[p] == 0 &&
                (s_mp_setup_sub[p] == 1 || s_mp_setup_sub[p] == 3 ||
                 s_mp_setup_sub[p] == 4)) {
                if (s_mp_setup_sub[p] == 4) td5_sound_stop_horn_preview();
                s_mp_setup_sub[p] = 0; s_mp_rep_ms[p] = 0; handled = 1;
            }
        if (!handled) want_back = 1;
    }
    if (want_back) {
        /* [#4] Confirm before dropping everyone's setup. First Back arms the
         * "LEAVE? Y/N" overlay; the modal block above resolves it next frames.
         * Knob off -> the legacy instant back. */
        if (mp_back_confirm_enabled()) {
            s_mp_setup_confirm_back = 1;
            s_mp_setup_confirm_ms   = now;
            td5_plat_input_flush_nav();   /* don't let the same B leak into the prompt */
            frontend_play_sfx(2);
            TD5_LOG_I(LOG_TAG, "MP setup: back requested -> confirm prompt");
            return;
        }
        mp_simul_back_to_lobby(n);
        return;
    }

    for (p = 0; p < n; p++)
        if (!s_mp_player_ready[p]) { all_ready = 0; break; }

    if (all_ready) {
        if (s_mp_simul_ready_ms == 0) s_mp_simul_ready_ms = now;
        if (now - s_mp_simul_ready_ms >= 500u) {
            /* Name + colour done. [#8] Insert the split-screen POSITION picker
             * here (after lobby + colour, before the car grid) when the feature is
             * active and not already settled for this roster; otherwise jump
             * straight to the car grid (phase 1). */
            s_mp_simul_ready_ms = 0;
            mp_autosave_unsaved_profiles(n);   /* [PROFILE AUTOSAVE] rescue typed-but-unsaved names */
            frontend_mp_position_enter();
            return;
        }
    } else {
        s_mp_simul_ready_ms = 0;
    }
}

/* [hold-to-scroll 2026-06-12] Which ◄►-cycling row started the current car-
 * preview reload animation (0=CAR, 1=PAINT, 2=CONFIG; -1 = none). When the
 * slide-in completes (case 14) and the direction is STILL held on that row,
 * the next cycle fires immediately so holding the key/button keeps the
 * change animation looping. The original is strictly edge-triggered (edge
 * mask @0x00414BC4 fires once per press; presses during the anim are
 * discarded) — this is a port enhancement, no original constants exist. */
static int s_carsel_hold_btn = -1;

/* [MP DRAG LEAK FIX 2026-10-01] The player's AUTO/MANUAL pick as it was BEFORE a
 * drag race forced MANUAL on it, so car-select can hand the choice back once drag
 * is no longer armed. -1 = nothing stashed (no drag race has clobbered it yet).
 * See the restore block in Screen_CarSelection's button-creation state. */
static int s_trans_pre_drag = -1;

/* Current LEFT/RIGHT hold state for the single-player car-select FSM:
 * keyboard level (DIK arrows) OR'd with the aggregated gamepad nav bits
 * (s_fe_gamepad_nav, refreshed by frontend_poll_input every frame, including
 * during the preview animation states). Returns -1 / +1 / 0 (0 also when
 * both directions are held). */
static int carsel_held_lr(void) {
    int l = td5_plat_input_key_pressed(0xCB) || (s_fe_gamepad_nav & 1u);
    int r = td5_plat_input_key_pressed(0xCD) || (s_fe_gamepad_nav & 2u);
    if (l && !r) return -1;
    if (r && !l) return +1;
    return 0;
}

/* Apply one ◄► value-cycle on car-select row `btn` (0=CAR, 1=PAINT for TD5
 * cars, 2=CONFIG scheme). Shared by the case-7 edge path and the case-14
 * hold-to-scroll continuation. Returns 1 when the change must kick the
 * preview-reload animation (inner state 10), 0 when nothing changed. */
static int carsel_apply_cycle(int btn, int delta) {
    switch (btn) {
    case 0: /* Car: cycle index */
        if (s_selected_game_type == 5) {
            /* Masters: cycle through roster, skip AI slots */
            int attempts = 0;
            do {
                s_selected_car += delta;
                if (s_selected_car < 0) s_selected_car = 14;
                if (s_selected_car > 14) s_selected_car = 0;
                attempts++;
            } while (s_masters_roster_flags[s_selected_car] == 1 && attempts < 15);
        } else {
            /* Default/era/cop ranges. For the full single-race roster
             * this skips the locked-TD5/police gap so TD6 cars (37-75)
             * are reachable; narrower ranges wrap plainly.
             * [round UB] RANDOM sits LEFT of the first car of the roster. */
            s_car_random_outgoing = s_car_random;
            frontend_car_ring_step(delta, s_car_roster_min, s_car_roster_max);
            TD5_LOG_I(LOG_TAG, "CarSel cycle: %s",
                      s_car_random ? "RANDOM" : frontend_get_car_display_name(s_selected_car));
        }
        /* [FIXED 2026-06-01] orig (0x40E8xx) resets paint + wheel/config
         * scheme to 0 on EVERY car change. s_paint_active is NOT cleared on
         * car change: the chosen paint colour carries over to the next car
         * (and survives a race) — it's a single remembered colour for all
         * TD6 cars. */
        s_selected_paint = 0;
        s_selected_config = 0;
        return 1;

    case 1: { /* Paint: TD5 cars cycle paint 0-3 (TD6 colour panel is a PRESS,
               * never a cycle; cop cars 0x1C-0x24 have no paint). */
        int actual_car = (s_selected_game_type == 5) ?
                         s_masters_roster[s_selected_car] : s_selected_car;
        if (frontend_car_paintable(frontend_current_car_index())) return 0;
        if (actual_car >= 0x1C && actual_car <= 0x24) return 0;
        s_selected_paint += delta;
        if (s_selected_paint < 0) s_selected_paint = 3;
        if (s_selected_paint > 3) s_selected_paint = 0;
        return 1;
    }

    case 2: /* Stats row ◄►: wheel/config scheme 0..3 wrap.
             * [CONFIRMED @ 0x40DFC0 case 7 g_frontendButtonIndex==2] */
        s_selected_config += delta;
        if (s_selected_config < 0) s_selected_config = 3;
        if (s_selected_config > 3) s_selected_config = 0;
        return 1;
    }
    return 0;
}

/* [#12 2026-06-15] RE-ASK THE LAYOUT EACH RACE. The old gate (s_mp_session
 * pos_assigned, set on first commit) was "once per session" — a brand-new race
 * setup with the same player count silently reused the prior layout and never
 * offered the position screen again. We relax it WITHOUT touching the session
 * struct (owned by td5_frontend.c): a per-FLOW flag, cleared at fresh MP-flow
 * entry (Screen_CarSelection's !s_mp_simul branch -> frontend_mp_flow_reset),
 * forces the picker the first time positions are entered in each new flow. Within
 * a single setup (back out of the picker to name/colour and re-confirm) the flag
 * stays set, so mp_session_restore_positions can skip it and we don't nag.
 * Knob TD5RE_MP_POS_REASK (default on; "0" = legacy once-per-session-remembered). */
static int mp_pos_reask_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_POS_REASK");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP position re-ask each race (#12) %s (TD5RE_MP_POS_REASK=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}
/* [always-show 2026-06-21] User wants the CHOOSE YOUR SCREEN selector shown
 * EVERY time the name/colour profile step completes — even when the profiles are
 * remembered for the session and even on a within-flow re-confirm (back out of
 * the car grid and re-advance). When ON (default) the per-flow "already shown"
 * latch is ignored for the show/skip decision; the picker still PRE-SEEDS the
 * remembered cells so it is a quick re-confirm, not a redo. TD5RE_MP_POS_ALWAYS=0
 * restores the legacy show-once-per-flow behaviour (still gated by MP_POS_REASK). */
static int mp_pos_always_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_POS_ALWAYS");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP position ALWAYS-show selector %s (TD5RE_MP_POS_ALWAYS=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}
static int s_mp_pos_shown_this_flow = 0;   /* picker already offered in the current MP flow */

/* Called from Screen_CarSelection when a FRESH MP flow begins (s_mp_simul 0->1),
 * so the next position-enter re-offers the picker for the new race. */
void frontend_mp_flow_reset(void) {
    s_mp_pos_shown_this_flow = 0;
    /* [profile-persist 2026-06-16] A brand-new race starts with no held profiles,
     * so clear the cross-phase snapshot (frontend_mp_setup_init restores from it on
     * a BACK from car-select, but a fresh flow must begin clean). */
    for (int rp = 0; rp < TD5_MAX_HUMAN_PLAYERS; rp++) s_mp_prof_held_saved[rp][0] = '\0';
    /* [PROFILE CAR COLOUR 2026-06-30] Fresh race -> nobody has hand-picked a car
     * colour yet, so every paintable car re-defaults to its player's profile
     * accent until they cycle PAINT. (Persists across a BACK within a flow.) */
    for (int rp = 0; rp < TD5_MAX_HUMAN_PLAYERS; rp++) s_mp_car_color_user_set[rp] = 0;
    /* [round UF] a fresh flow starts every pane on a real car, not RANDOM */
    for (int rp = 0; rp < TD5_MAX_HUMAN_PLAYERS; rp++) s_mp_player_car_random[rp] = 0;
}

/* [#8] Decide what happens after name/colour setup completes: show the position
 * picker, or skip it. Gate "re-ask each race / re-show on new player": show when
 * positions aren't assigned for the CURRENT human count, OR (#12) this is the
 * first position-enter of a fresh race flow. When skipping we restore the stored
 * cells (count matches) or fall back to identity and go straight to the car grid. */
static void frontend_mp_position_enter(void) {
    int n = s_num_human_players;
    /* [#12] re-ask each race; [always-show 2026-06-21] when TD5RE_MP_POS_ALWAYS is
     * on (default) ignore the within-flow latch so the selector re-appears after
     * EVERY profile confirm (the user keeps profiles for the session but still
     * wants to pick the screen each time). */
    int reask = mp_pos_reask_enabled() &&
                (mp_pos_always_enabled() || !s_mp_pos_shown_this_flow);
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    if (!mp_positions_enabled()) {
        /* Feature off: identity mapping, straight to the car grid. */
        mp_positions_reset_identity();
        s_mp_phase = 1;
        s_inner_state = 0;            /* carsel_init runs next frame */
        TD5_LOG_I(LOG_TAG, "MP setup: positions disabled -> car select (%d players)", n);
        return;
    }
    /* [#12] On a fresh flow, ALWAYS offer the picker (skip the remembered-skip);
     * thereafter within the flow the remembered cells may be reused without nag. */
    if (!reask && mp_session_restore_positions(n)) {
        /* Already chosen this session for this exact count: reuse, skip picker. */
        s_mp_phase = 1;
        s_inner_state = 0;
        TD5_LOG_I(LOG_TAG, "MP setup: positions remembered -> car select (%d players)", n);
        return;
    }
    /* Show the picker. Clear ready latches, seed per-player edge trackers. Start
     * from identity, EXCEPT when re-asking with a remembered layout for this exact
     * count — then pre-seed the last cells so the player tweaks rather than redoes
     * (mp_session_restore_positions populates s_mp_player_cell[] when it returns 1). */
    {
        int p;
        if (!(reask && mp_session_restore_positions(n)))
            mp_positions_reset_identity();
        for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) {
            s_mp_player_ready[p]  = 0;
            s_mp_rep_ms[p]        = 0;
            s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        }
    }
    s_mp_pos_shown_this_flow = 1;   /* [#12] offered once this flow; don't nag on re-confirm */
    td5_frontend_set_screen(TD5_SCREEN_MP_POSITION);   /* resets s_inner_state, buttons */
    TD5_LOG_I(LOG_TAG, "MP setup: -> position picker (%d players, reask=%d)", n, reask);
}

/* [#6 2026-06-15] Grid CELL (viewport, row-major) that human player p occupies in
 * the chosen split layout. Single source of truth for "which pane is player p's",
 * shared by the MP CAR-SELECT grid render so a player assigned bottom-right in the
 * position screen ALSO sits bottom-right while picking a car (and an empty cell
 * stays empty). Returns s_mp_player_cell[p] when positions are active+committed,
 * else identity p — so AutoRace / the knob-off path are byte-identical to before.
 * Exported: frontend_mp_simul_carsel_render (td5_frontend.c) calls this instead of
 * the identity `p % cols, p / cols` (see the REPORT for the one-line change). The
 * game-side viewport map already consumes the inverse via td5_frontend_mp_view_actor_slot. */
int frontend_mp_player_pane_cell(int p) {
    if (p < 0 || p >= TD5_MAX_HUMAN_PLAYERS) return p;
    if (!mp_positions_enabled()) return p;
    {
        int cell = s_mp_player_cell[p];
        return (cell >= 0 && cell < TD5_MAX_HUMAN_PLAYERS) ? cell : p;
    }
}

/* [#6 2026-06-15 rework] Split-screen POSITION picker ("CHOOSE YOUR SCREEN").
 *
 * Per-player controls:
 *   D-PAD          move this player's cell (auto-repeat). UP/DOWN/LEFT/RIGHT are
 *                  ALL cell movement now (the old "P1 L/R changes the grid mode"
 *                  was removed — see below). Moving onto an UNREADY player's cell
 *                  SWAPS the two; moving onto a READY player's cell is BLOCKED
 *                  (a ready player cannot be displaced by anyone else).
 *   A              ready latch (toggles back off when already ready)
 *   B / ESC        back to the name/colour setup
 *   X              cycle the split-screen LAYOUT/grid mode (was LEFT/RIGHT —
 *                  now its own pad button, any player)
 *   SELECT/START   cycle WHAT fills the empty grid cells (EMPTY / MAP /
 *                  STANDINGS, s_mp_missing_content[]) — only when the current
 *                  layout actually HAS empty cells (missing > 0). [select-vs-x
 *                  2026-06-24] was on FRONT VIEW (R3, dead pre-bind) AND shared
 *                  the layout button with X; now SELECT/START is its own control.
 *                  Keyboard REAR-VIEW / R3 still reach it via the FRONT-VIEW getter.
 *
 * All ready -> commit cells to the session and advance to the car grid. */
/* [splitscreen back-confirm] Deferred back action for the CHOOSE YOUR SCREEN
 * position picker (the function-local s_pos_ready_ms timer is reset at the call
 * site since it isn't reachable here). */
static void mp_position_back_cb(void) {
    int q;
    for (q = 0; q < TD5_MAX_HUMAN_PLAYERS; q++) s_mp_player_ready[q] = 0;
    s_mp_phase = 0;
    s_inner_state = 0;
    td5_plat_input_flush_nav();
    TD5_LOG_I(LOG_TAG, "MP position: back -> name/colour setup");
    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
}

void Screen_MpPosition(void) {
    int p, n = s_num_human_players;
    int cols = 1, rows = 1, missing = 0, ncells;
    int all_ready = 1, want_back = 0;
    uint32_t now = td5_plat_time_ms();
    static uint32_t s_pos_ready_ms = 0;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    /* [disconnect-modal] freeze + reconnect modal if a pad dropped mid-pick. */
    if (frontend_mp_setup_disconnect_check(n)) return;
    mp_ai_autoresolve(n);   /* [MP AI TEST PLAYERS] AI pick a viewport cell + stay ready */
    mp_resolve_layout(n, s_mp_layout_sel, &cols, &rows, &missing);
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    ncells = cols * rows;
    if (ncells > TD5_MAX_VIEWPORTS) ncells = TD5_MAX_VIEWPORTS;

    s_anim_complete = 1;   /* no slide-in; allow normal flow (and our own ESC) */

    int sel_content = 0;   /* [select-vs-x] pad SELECT/START edge -> cycle empty-cell content (consumed below) */

    /* [#6] Split the two grid controls onto TWO DISTINCT pad buttons:
     *   X            (scan 0x80) -> cycle the split LAYOUT/grid mode
     *   SELECT/START (scan 0x40) -> cycle the empty-cell CONTENT (MAP <-> STANDINGS)
     * Any player's button acts for everyone; shrinking the grid re-packs every cell
     * so the permutation stays a valid bijection.
     *
     * [select-vs-x 2026-06-24] PREVIOUSLY the layout cycler fired on START (0x40)
     * OR X (0x80) together, so SELECT/START and X did the SAME thing (the footer
     * even read "START/X: LAYOUT"), while the empty-cell content toggle was
     * stranded on REAR VIEW (R3) — exclusive-only, hence DEAD on this pre-bind
     * couch screen. Now each action keys off its OWN per-player scan bit from
     * td5_plat_input_device_nav (the aggregated frontend scan can't attribute a
     * press to a slot): X -> layout, SELECT/START -> content. The change-camera
     * getter is intentionally DROPPED from the layout cycle here because it re-ORs
     * the aggregated 0x40 (which would put SELECT/START straight back onto the
     * layout, re-creating the bug); keyboard CHANGE-VIEW therefore no longer cycles
     * the layout on THIS screen (couch input here is pads), while keyboard
     * REAR-VIEW / R3 still reach the content toggle via the FRONT-VIEW getter below.
     *
     * [R3 2026-06-19] td5_plat_input_device_nav decodes BOTH START (0x40, btn 7)
     * and X (0x80, btn 2); the prior aggregated reader could not attribute START to
     * a slot — that history is why the per-player device reader is used here. */
    {
        int lcnt = 1, cam = 0;
        static uint8_t s_pos_cam_held[TD5_MAX_HUMAN_PLAYERS];   /* X            -> layout  */
        static uint8_t s_pos_sel_held[TD5_MAX_HUMAN_PLAYERS];   /* SELECT/START -> content */
        mp_split_layouts(n, &lcnt);
        for (p = 0; p < n; p++) {
            int dev = s_mp_join_device[p];
            uint32_t db = (dev > 0) ? td5_plat_input_device_nav(dev) : 0u;
            int x_now   = (db & 0x80u) ? 1 : 0;    /* X            -> cycle LAYOUT  */
            int sel_now = (db & 0x40u) ? 1 : 0;    /* SELECT/START -> cycle CONTENT */
            if (x_now   && !s_pos_cam_held[p]) cam = 1;
            if (sel_now && !s_pos_sel_held[p]) sel_content = 1;
            s_pos_cam_held[p] = (uint8_t)x_now;
            s_pos_sel_held[p] = (uint8_t)sel_now;
        }
        if (cam && lcnt > 1) {
            int q, nc, sel = (s_mp_layout_sel + 1) % lcnt;
            s_mp_layout_sel = sel;
            mp_resolve_layout(n, s_mp_layout_sel, &cols, &rows, &missing);
            if (cols < 1) cols = 1;
            if (rows < 1) rows = 1;
            ncells = cols * rows;
            if (ncells > TD5_MAX_VIEWPORTS) ncells = TD5_MAX_VIEWPORTS;
            /* Clamp / de-dup cells: any out-of-range or duplicate cell gets the
             * lowest free cell, so the permutation stays a valid bijection. */
            for (q = 0; q < n; q++) {
                int dup = 0, r2;
                if (s_mp_player_cell[q] < 0 || s_mp_player_cell[q] >= ncells) dup = 1;
                for (r2 = 0; r2 < q && !dup; r2++)
                    if (s_mp_player_cell[r2] == s_mp_player_cell[q]) dup = 1;
                if (dup) {
                    for (nc = 0; nc < ncells; nc++) {
                        int taken = 0, r3;
                        for (r3 = 0; r3 < n; r3++)
                            if (r3 != q && s_mp_player_cell[r3] == nc) { taken = 1; break; }
                        if (!taken) { s_mp_player_cell[q] = nc; break; }
                    }
                }
            }
            frontend_play_sfx(2);
            TD5_LOG_I(LOG_TAG, "MP position: CHANGE CAMERA -> layout %d (%dx%d, %d empty)",
                      s_mp_layout_sel, cols, rows, missing);
        }
    }

    /* [#6] SELECT/START (per-player scan, above) — or the FRONT-VIEW getter
     * (keyboard REAR VIEW / R3 once a device is bound) — cycles the empty-cell
     * content selector, but only when the current layout HAS empty cells.
     * s_mp_missing_content[] is the SAME array the Multiplayer Options screen edits
     * and the HUD reads (g_td5.split_missing_content). We advance both empty-cell
     * slots together (one button, simple couch UX). */
    if (missing > 0) {
        int fv = sel_content;   /* pad SELECT/START edge from the loop above */
        for (p = 0; p < n; p++)
            if (td5_input_frontend_front_view_pressed(p)) { fv = 1; break; }
        if (fv) {
            int k, lim = (missing < 2) ? 1 : 2;
            for (k = 0; k < lim; k++) {
                int v = s_mp_missing_content[k] + 1;
                v %= MP_MISSING_CONTENT_COUNT;
                s_mp_missing_content[k] = v;
            }
            frontend_play_sfx(2);
            TD5_LOG_I(LOG_TAG, "MP position: FRONT VIEW -> empty-cell content [%d,%d]",
                      s_mp_missing_content[0], s_mp_missing_content[1]);
        }
    }

    for (p = 0; p < n; p++) {
        uint32_t bits = mp_simul_player_nav(p);
        uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
        s_mp_pane_nav_prev[p] = bits;

        if (s_mp_player_ready[p]) {
            if (edge & 0x10) { s_mp_player_ready[p] = 0; s_pos_ready_ms = 0; frontend_play_sfx(5); }
            if (edge & 0x20) want_back = 1;
            continue;
        }
        all_ready = 0;

        /* D-pad move with auto-repeat. Compute the target cell from the current
         * (col,row); if occupied by an UNREADY player, swap; if occupied by a
         * READY player, BLOCK the move (ready players are locked in place and can
         * only be moved by themselves). LEFT/RIGHT now move the cell for EVERY
         * player (the layout cycler moved to the CHANGE CAMERA button). */
        if (mp_repeat_fire(p, bits, edge, now)) {
            int cell = s_mp_player_cell[p];
            int col = cell % cols, row = cell / cols;
            int ncol = col, nrow = row, target;
            if (bits & 1) ncol--;
            if (bits & 2) ncol++;
            if (bits & 4) nrow--;
            if (bits & 8) nrow++;
            if (ncol < 0) ncol = 0;
            if (ncol > cols - 1) ncol = cols - 1;
            if (nrow < 0) nrow = 0;
            if (nrow > rows - 1) nrow = rows - 1;
            target = nrow * cols + ncol;
            if (target >= ncells) target = ncells - 1;
            if (target != cell) {
                int q, blocked = 0, swap_q = -1;
                for (q = 0; q < n; q++) {
                    if (q != p && s_mp_player_cell[q] == target) {
                        if (s_mp_player_ready[q]) blocked = 1;  /* locked occupant */
                        else                      swap_q  = q;  /* free to swap   */
                        break;
                    }
                }
                if (blocked) {
                    frontend_play_sfx(10);   /* rejection cue: can't displace ready */
                } else {
                    if (swap_q >= 0) s_mp_player_cell[swap_q] = cell;  /* swap occupants */
                    s_mp_player_cell[p] = target;
                    frontend_play_sfx(2);
                }
            }
        }

        if (edge & 0x10) { s_mp_player_ready[p] = 1; frontend_play_sfx(3); }  /* A = ready */
        if (edge & 0x20) want_back = 1;                                       /* B = back  */
    }

    if (frontend_check_escape()) want_back = 1;

    if (want_back) {
        /* Back to the name/colour setup (phase 0). Keep s_mp_simul set so
         * CarSelection re-enters phase 0 cleanly; clear ready latches.
         * [splitscreen back-confirm] confirm first in split-screen; reset the
         * (function-local) ready timer here, the rest of the back is the cb. */
        s_pos_ready_ms = 0;
        if (frontend_back_confirm_request(mp_position_back_cb)) return;
        mp_position_back_cb();
        return;
    }

    for (p = 0; p < n; p++)
        if (!s_mp_player_ready[p]) { all_ready = 0; break; }

    if (all_ready) {
        if (s_pos_ready_ms == 0) s_pos_ready_ms = now;
        if (now - s_pos_ready_ms >= 400u) {
            /* Commit the chosen cells to the session, then advance to the car grid. */
            mp_session_commit_positions(n);
            s_pos_ready_ms = 0;
            s_mp_phase = 1;
            s_inner_state = 0;        /* CarSelection runs carsel_init next frame */
            for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) s_mp_player_ready[p] = 0;
            td5_plat_input_flush_nav();
            /* [MP GAME MODES 2026-06-22] Insert the game-mode vote (then per-mode
             * config) BETWEEN the screen picker and the car grid, per the user's
             * flow. s_mp_phase stays 1 so the eventual return lands on the car
             * grid. Knob TD5RE_MP_GAME_MODES=0 restores the direct car-select. */
            if (mp_game_modes_enabled()) {
                TD5_LOG_I(LOG_TAG, "MP position: committed -> game-mode vote (%d players)", n);
                td5_frontend_set_screen(TD5_SCREEN_MP_MODE_VOTE);
            } else {
                TD5_LOG_I(LOG_TAG, "MP position: committed -> car select (%d players)", n);
                td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
            }
            return;
        }
    } else {
        s_pos_ready_ms = 0;
    }
}

/* ========================================================================
 * MP GAME MODES (2026-06-22) — game-mode vote + per-mode config screens
 *
 * Local split-screen MP only (the network case picks the mode host-only in the
 * lobby — separate follow-up). Inserted between the screen picker
 * (Screen_MpPosition) and the car grid. Player 0 is the HOST: their highlight
 * is the binding pick (votes are advisory). Every NON-host local player browses
 * with a colour-coded arrow and presses A to CAST a vote, which replaces the
 * arrow with a profile-coloured border ring around the chosen button; several
 * voters on the same mode nest extra rings. The host has the last word — the
 * host A advances to the per-mode config screen with the host's highlighted pick.
 * ======================================================================== */

/* Knob: TD5RE_MP_GAME_MODES=0 restores the direct MpPosition->car-select flow. */
static int mp_game_modes_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = td5_env_flag_on("TD5RE_MP_GAME_MODES");   /* default ON */
    }
    return cached;
}

static const char *const k_mp_mode_names[TD5_MP_MODE_COUNT] = {
    "REGULAR RACE", "CUP", "TRAFFIC BATTLE", "COP CHASE", "DRAG RACE", "CHAOS CO-OP"
};

/* [SCREEN-ID BADGE 2026-07-27] Display name for an MP game mode, exposed so the
 * frontend core's dev screen-ID badge can label the per-mode MP MODE CONFIG
 * screen variants (36.0 REGULAR RACE .. 36.4 DRAG RACE). Returns "MODE" for an
 * out-of-range index. */
const char *frontend_mp_mode_name(int mode) {
    return (mode >= 0 && mode < TD5_MP_MODE_COUNT) ? k_mp_mode_names[mode] : "MODE";
}
static const char *const k_mp_mode_desc[TD5_MP_MODE_COUNT] = {
    "Classic race to the finish",
    "Best-of-X series, points by position",
    "Wreck the most ONCOMING traffic - placement ignored",
    "One cop hunts the rest before time runs out",
    "Lane-change drag - no AI, optional oncoming traffic",
    "Two teams, one car each - every player holds one control",
};

/* Each local player's current pick (index into TD5_MpGameMode). Player 0's pick
 * is the host highlight and the value that gets locked in.
 * [MODE PICK HOST-ONLY 2026-09-29] Only slot 0 is written now — the per-pad
 * vote (and its s_mode_vote_locked "cast" flag, which drew nesting border
 * rings) was removed, because nothing in the flow ever counted the votes: the
 * host's pick was always the binding one. */
static int s_mode_vote[TD5_MAX_HUMAN_PLAYERS];

/* ---- Shared MP setup-screen layout + helpers (standard frontend look) ----
 * The mode-vote / mode-config / cup-winners screens use REAL frontend buttons
 * (frontend_create_button) so the shared render draws the standard frame +
 * highlight and the standard nav handles keyboard + mouse + the confirm "lock"
 * sound; the MP-specific content (two-line labels, per-player choosing arrows,
 * per-voter profile-coloured border rings, host indicator, option values) is
 * drawn in the POST-button render pass so it composites on top of the frames. */
#define MV_BX   170      /* mode-button x      */
#define MV_BW   300      /* mode-button width  */
#define MV_BH   48       /* mode-button height (two lines).
                          * [CHAOS CO-OP 2026-09-29] 50 -> 48. With SIX modes the
                          * column has to fit under the host banner AND above the
                          * Y460 floor. Trimming the BUTTON by 2 (rather than the
                          * PITCH) buys the 10 px needed while GROWING the ring
                          * band: MV_GAP - MV_BH is now 16 (8 px clear each side)
                          * against 14 (7 px) before, so the per-voter border
                          * rings have MORE room, not less. The two label lines
                          * (name +5, description +29) are unchanged; the only
                          * loss is 2 px of bottom padding inside the frame. */
#define MV_Y0   88       /* [MP TIME TRIAL removal 2026-07-04] Restored to 96 (was
                          * lowered to 70 for DRAG RACE 2026-06-30 to fit SIX modes).
                          * TIME TRIAL's removal brings the list back to FIVE modes,
                          * so the extra headroom is no longer needed — and at 70 the
                          * first button overlapped the "OTHERS PRESS A / HOST" banner
                          * drawn at y=72-85. Bottom button reaches 96 + 4*64 + 50 = 402.
                          * [CHAOS CO-OP 2026-09-29] SIX modes again (CHAOS CO-OP), so
                          * the bottom button at MV_Y0=96 would reach 96 + 5*64 + 50 =
                          * 466 — past the Y460 content floor. First attempt moved the
                          * column to 76 with MV_BH=50; a framedump showed the banner
                          * text (which extends ~23 px below the y it is passed, not
                          * ~13) overlapping the first button's top border. Final
                          * geometry, all in 640x480 design px:
                          *   banner  48 .. 71   (MV_BANNER_Y + 23)
                          *   row k   88 + 64k, height 48   -> 88, 152, 216, 280, 344, 408
                          *   bottom  408 + 48 = 456          (<= 460 floor, 4 px spare)
                          *   gap banner -> first button: 88 - 71 = 17 px
                          *   ring band: (64 - 48) / 2 = 8 px each side (was 7). */
#define MV_BANNER_Y 48   /* [CHAOS CO-OP 2026-09-29] host badge + "OTHERS PRESS A" row.
                          * Was 72 for five modes, then 56 (still overlapping the first
                          * button). The title's cap ends near y=41 and the banner box
                          * runs MV_BANNER_Y..+23, so 48 clears the title by 7 px and
                          * the first button (top 88) by 17 px. */
#define MV_GAP  64       /* [2026-06-29] row pitch (was 78). Keeps the per-voter
                          * border rings clear (14px gap between 50px buttons). */
/* [MP MODE VOTE BORDERS 2026-06-27] Concentric per-voter border-ring geometry,
 * in 640x480 canvas px (scaled by sx/sy at draw time). Each cast vote adds one
 * ring just OUTSIDE the button frame, expanding outward. */
#define MV_RING_MARGIN 2.0f   /* gap from the button frame to the first ring     */
#define MV_RING_TH     2.0f   /* ring thickness                                  */
#define MV_RING_GAP    1.0f   /* gap between successive rings                     */
#define MP_TITLE_LEFT_X 126.0f
#define MP_TITLE_TOP_Y  17.0f
/* Canonical frontend title/accent gold — MUST match the standard screens
 * (SELECT CAR / PROFILE SELECTION / the global title path), which all use
 * 0xFFE3D708 at FE_TITLE_LEFT_X, y=17. See FRONTEND_SCREEN_GUIDE.md. */
#define MP_TITLE_GOLD   0xFFE3D708u

static int      s_mode_back_confirm = 0;   /* 1 = "LEAVE TO LOBBY?" modal up */
static uint32_t s_mode_host_prev    = 0;   /* host pad/keyboard edge tracker */
static int      s_cfg_btn_count     = -1;  /* option count the mode-config buttons were built for */

/* fe_race_draw_screen_title is defined lower in this file; its prototype lives in
 * td5_frontend_internal.h ([CHAOS CO-OP 2026-09-29] it was promoted so the CHAOS
 * TEAMS board in td5_fe_chaos.c draws THE standard MP-flow title, not a copy). */

/* A standard player-slot colour (opaque). */
static uint32_t mp_slot_color(int slot) {
    /* [colour propagation 2026-06-23] Reflect each player's CHOSEN identity
     * colour (picked on the profile-setup colour grid, stored in
     * s_mp_player_accent) so the SELECT GAME MODE vote arrows/squares + host
     * swatch, the cop-role rows and the cup standings use the player's pick
     * instead of the default red/blue palette. The position grid + disconnect
     * overlay already read s_mp_player_accent directly; this brings the rest of
     * the MP slot-colour UI in line. Falls back to the built-in per-slot palette
     * when a slot has not picked a colour yet (accent == 0). */
    uint32_t rgb = 0;
    if (slot >= 0 && slot < TD5_MAX_HUMAN_PLAYERS)
        rgb = (uint32_t)s_mp_player_accent[slot] & 0x00FFFFFFu;
    if (rgb == 0)
        rgb = k_mp_player_colors[slot % TD5_MAX_HUMAN_PLAYERS] & 0x00FFFFFFu;
    return rgb | 0xFF000000u;
}

/* Shared yes/no confirm modal render (drawn on top in the post-button pass). */
/* [splitscreen back-confirm 2026-06-24] Exposed (was static) so the universal
 * "GO BACK?" prompt in td5_frontend.c reuses the same dim + gold-title + footer
 * look as the per-screen MP confirms. */
void mp_confirm_modal_render(float sx, float sy, const char *prompt) {
    td5_vui_quad(0.0f, 0.0f, 640.0f * sx, 480.0f * sy, 0xC0000000u, -1, 0, 0, 1, 1);
    td5_vui_text_centered(320.0f * sx, 208.0f * sy, prompt, MP_TITLE_GOLD, sx, sy);
    mp_pos_small_centered(320.0f * sx, 244.0f * sy,
                          "A / ENTER = YES        B / ESC = NO", 0xFFFFFFFFu, sx, sy);
}

/* Host (player 0) input for the setup screens. Keyboard + mouse already flow
 * through the standard nav (s_selected_button moves on UP/DOWN, s_input_ready
 * on confirm, frontend_option_delta() on LEFT/RIGHT). This adds a GAMEPAD host
 * (pad 0) driving the same. Outputs edge events for this frame. */
static void mp_host_input(int *move, int *hdelta, int *confirm, int *back) {
    uint32_t hb = mp_simul_player_nav(0);
    uint32_t he = hb & ~s_mode_host_prev;
    s_mode_host_prev = hb;
    *move = 0; *hdelta = 0; *confirm = 0; *back = 0;
    if (s_mp_join_device[0] > 0) {              /* gamepad host */
        if (he & 4) *move   = -1;
        if (he & 8) *move   = +1;
        if (he & 1) *hdelta = -1;
        if (he & 2) *hdelta = +1;
        if (he & 0x10) *confirm = 1;
        if (he & 0x20) *back    = 1;
    }
    { int d = frontend_option_delta(); if (d) *hdelta = d; }   /* keyboard L/R */
    if (s_input_ready && s_button_index >= 0) *confirm = 1;    /* kbd/mouse confirm */
    if (frontend_check_escape()) *back = 1;                    /* ESC */
}

/* Reset the per-mode option block to sane defaults when a mode is locked. */
/* [CHUNK 6] Non-static so the AutoRace MP-mode hook (td5_frontend.c) can seed
 * the same per-mode defaults the lobby uses -- most importantly the cop-chase
 * suspect_head_start, whose absence left the AI cop spawning inside the suspect
 * stack (starts alongside + floors throttle into overlapping cars -> launch). */
void mp_mode_config_apply_defaults(int mode) {
    TD5_MpModeConfig *c = &g_td5.mp_mode_config;
    c->mode = mode;
    /* [CHAOS CO-OP 2026-09-29] Locking ANY mode invalidates a seat table that was
     * committed earlier in this session (the board is re-entered from scratch),
     * so drop the pending-chaos-race state before seeding the new defaults. */
    frontend_chaos_clear_pending();
    /* [MP DRAG LEAK FIX 2026-10-01] Common reset preamble for the DRAG flags —
     * this function previously only SET each mode's own fields (every case is a
     * pure setter, and TD5_MP_MODE_RACE writes nothing at all), so picking RACE
     * after a DRAG race left g_td5.drag_race_enabled at 1. InitRace now clears it
     * too, but doing it here as well is what makes the MENUS right immediately:
     * the SP car-select AUTO/MANUAL row greys itself out and refuses to toggle
     * while the flag is set (see Screen_CarSelection), so a player returning from
     * MP drag found the gearbox row dead before any race started. Mirrors the
     * unconditional clear at the top of ConfigureGameTypeFlags, which the MP flow
     * never reaches. DRAG re-arms the flag in InitRace, so this is safe for it. */
    if (mode != TD5_MP_MODE_DRAG_RACE) {
        if (g_td5.drag_race_enabled)
            TD5_LOG_I(LOG_TAG, "MP mode %d locked — clearing stale drag_race_enabled", mode);
        g_td5.drag_race_enabled = 0;
        if (g_td5.game_type == TD5_GAMETYPE_DRAG_RACE)
            g_td5.game_type = TD5_GAMETYPE_SINGLE_RACE;
    }
    switch (mode) {
    case TD5_MP_MODE_CUP:
        c->cup_race_count    = 3;
        c->cup_team_mode     = 0;
        c->cup_team_count    = 2;
        c->cup_points_scheme = 0;               /* classic {15,12,10,5,4,3} */
        c->cup_ai_opponents  = 3;               /* AI cars that also score points */
        /* [CUP TEAM SELECT 2026-06-25] Reset per-racer-slot team + per-opponent
         * difficulty. Teams are (re)seeded on the CHOOSE YOUR TEAM screen; -1
         * difficulty means "inherit the global setting" until the host overrides. */
        {
            int s;
            for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
                c->cup_team_of_slot[s]  = 0;
                c->cup_ai_difficulty[s] = -1;
            }
        }
        break;
    case TD5_MP_MODE_COP_CHASE:
        c->cop_slot           = 0;              /* host is the cop by default */
        c->cop_slot_mask      = 1;              /* [multi-cop] slot 0 cop until role pick */
        c->cop_pick_mode      = TD5_COP_PICK_HOST_ASSIGN;
        c->cop_is_ai          = 0;
        /* [RANDOM COP 2026-06-25] Manual role pick by default; a dev can force the
         * mode on with TD5RE_COPCHASE_RANDOM=1 so --StartScreen jumps land in it. */
        c->cop_random = td5_env_flag_off("TD5RE_COPCHASE_RANDOM");
        c->cop_ai_difficulty  = 1;
        c->cop_win_condition  = TD5_COP_WIN_BUST_ALL;
        c->suspect_head_start = 12;
        c->suspect_debuff_pct = 70;
        c->cop_infect_enabled = 0;              /* [INFECT] off by default */
        break;
    case TD5_MP_MODE_TRAFFIC_BATTLE:
        /* [TRAFFIC BATTLE 2026-06-28] Seed the spawn cadence from the knob (the
         * in-race setup re-reads battle_spawn_period if it is still 0). 30 ticks
         * @30Hz = a fresh traffic car ~every second. No UI row any more — this is
         * a fixed internal cadence tunable only via TD5RE_BATTLE_SPAWN_PERIOD. */
        c->battle_spawn_period = td5_env_int("TD5RE_BATTLE_SPAWN_PERIOD", 30, 5, 240);
        /* [TRAFFIC BATTLE 2026-07-23] Power-ups removed from this mode — no item
         * boxes / MAGNET; the ram mechanic stands on its own. */
        c->battle_powerup_density = 0;
        c->battle_win_condition = TD5_BATTLE_WIN_MOST_WRECKS;   /* default */
        /* [TRAFFIC BATTLE EVASIVE 2026-07-23] Default OFF (harder = opt-in).
         * TD5RE_BATTLE_EVASIVE forces it on/off for headless/knob testing. */
        c->battle_evasive = td5_env_flag_off("TD5RE_BATTLE_EVASIVE");
        break;
    case TD5_MP_MODE_DRAG_RACE:
        /* [DRAG RACE 2026-06-30] Default no traffic, MEDIUM distance, no extra
         * lanes (one lane per player). Seed DISTANCE from the SP drag-length INI so
         * it inherits the player's saved preference. */
        c->drag_traffic     = 0;
        c->drag_length      = (g_td5.ini.drag_length >= 0 && g_td5.ini.drag_length <= 3)
                              ? g_td5.ini.drag_length : 1;
        c->drag_extra_lanes = 0;
        break;
    case TD5_MP_MODE_CHAOS_COOP:
        /* [CHAOS CO-OP 2026-09-29] The seat table is NOT part of TD5_MpModeConfig
         * (that struct is the net wire format); the rotation trigger / period /
         * AI field size live in the frontend draft owned by td5_fe_chaos.c and are
         * committed with the board. Defaults: no AI opponents (the mode is a duel),
         * rotate at every CHECKPOINT, 25 s period for the TIME trigger. The lap
         * count is deliberately untouched — every MP mode inherits it from the
         * track-selection screen, which already carries the LAPS selector. */
        frontend_chaos_apply_defaults();
        break;
    default:                                    /* TD5_MP_MODE_RACE: no extra opts */
        break;
    }
}

void Screen_MpModeVote(void) {
    int p, m, n = s_num_human_players;
    int move, hdelta, confirm, back;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    if (s_inner_state == 0) {
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_reset_buttons();
        for (m = 0; m < TD5_MP_MODE_COUNT; m++)   /* empty labels: frame only */
            frontend_create_button("", MV_BX, MV_Y0 + m * MV_GAP, MV_BW, MV_BH);
        for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) {
            s_mode_vote[p]        = TD5_MP_MODE_RACE;
            s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        }
        s_selected_button   = 0;
        s_mode_back_confirm = 0;
        s_mode_host_prev    = mp_simul_player_nav(0);
        s_anim_complete     = 1;
        s_inner_state       = 1;
        /* [CHAOS CO-OP 2026-09-29] Coming back here un-does a committed seat
         * table, restoring the full local human count for the gate below. */
        frontend_chaos_clear_pending();
        if (s_mp_net_config &&                 /* net: focus the current pick */
            g_td5.mp_mode_config.mode >= 0 &&
            g_td5.mp_mode_config.mode < TD5_MP_MODE_COUNT) {
            s_selected_button = g_td5.mp_mode_config.mode;
            s_mode_vote[0]    = g_td5.mp_mode_config.mode;
        }
        TD5_LOG_I(LOG_TAG, "MP mode vote: enter (%d players, net=%d)", n, s_mp_net_config);
        return;
    }

    /* [NET GAME MODES 2026-07-04] Host-only mode picker over the network. Each
     * machine is one player, so there is no per-pad voting: the host navigates
     * the mode list with the standard nav, A locks the pick + opens the option
     * screen, B returns to the net lobby. The chosen mode rides DXPSTART to
     * every client at race start (td5_fe_net.c builds cfg.mode_config from
     * g_td5.mp_mode_config). The delicate local voting path below is skipped. */
    if (s_mp_net_config) {
        /* [CHAOS CO-OP 2026-09-29] The mode list is SHARED with the net flow, and
         * CHAOS CO-OP is local-only (plan section 9: its seat table never enters
         * TD5_NetRaceConfig, so a replicated mode 5 would desync every peer).
         * Disable the row: the standard nav skips disabled buttons and
         * frontend_button_is_actionable() refuses their confirm, so mode 5 can
         * never be locked, let alone replicated. */
        s_buttons[TD5_MP_MODE_CHAOS_COOP].disabled = 1;
        if (s_selected_button < 0) s_selected_button = 0;
        if (s_selected_button >= TD5_MP_MODE_COUNT) s_selected_button = TD5_MP_MODE_COUNT - 1;
        if (s_selected_button == TD5_MP_MODE_CHAOS_COOP)   /* stale focus from a local pass */
            s_selected_button = TD5_MP_MODE_CHAOS_COOP - 1;
        s_mode_vote[0] = s_selected_button;             /* highlight = host pick */
        if (frontend_check_escape()) {                  /* B -> back to net lobby */
            frontend_play_sfx(5);
            td5_plat_input_flush_nav();
            td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
            return;
        }
        if (s_input_ready && s_button_index >= 0 && s_button_index < TD5_MP_MODE_COUNT &&
            s_button_index != TD5_MP_MODE_CHAOS_COOP) {
            s_mode_vote[0]    = s_button_index;
            s_selected_button = s_button_index;
            mp_mode_config_apply_defaults(s_button_index);
            frontend_play_sfx(3);
            td5_plat_input_flush_nav();
            TD5_LOG_I(LOG_TAG, "NET mode pick: mode=%d -> config", s_button_index);
            td5_frontend_set_screen(TD5_SCREEN_MP_MODE_CONFIG);
            return;
        }
        return;
    }

    if (frontend_mp_setup_disconnect_check(n)) return;

    /* "Leave to lobby?" confirm modal — host only. */
    if (s_mode_back_confirm) {
        mp_host_input(&move, &hdelta, &confirm, &back);
        if (confirm) {
            s_mode_back_confirm = 0;
            frontend_play_sfx(3);
            td5_plat_input_flush_nav();
            mp_simul_back_to_lobby(n);          /* -> local MP lobby */
            return;
        }
        if (back) { s_mode_back_confirm = 0; frontend_play_sfx(5); td5_plat_input_flush_nav(); }
        return;
    }

    /* [MODE PICK HOST-ONLY 2026-09-29] The per-pad VOTE was removed: the host
     * (slot 0) is the only player who chooses, so only slot 0's own device
     * drives the cursor. Every other pad is inert on this screen — previously
     * they each carried their own arrow + a cast "vote ring" that decided
     * nothing, which read as if the majority mattered. Nav now WRAPS (modulo)
     * top<->bottom instead of clamping at the ends. */
    {
        int host_lock = 0, host_back = 0;
        /* [CHAOS CO-OP 2026-09-29] Live validation gate (plan section 6.2): the
         * CHAOS CO-OP row greys out unless the LOCAL joined count is 4/6/8 with
         * no AI test players. The joined count is live, so the row un-greys the
         * moment a 5th player becomes a 6th. Re-applied every frame because
         * frontend_create_button clears `disabled` on (re)creation. */
        int chaos_ok = frontend_chaos_mode_selectable(NULL);
        s_buttons[TD5_MP_MODE_CHAOS_COOP].disabled = chaos_ok ? 0 : 1;
        uint32_t bits, edge;
        (void)move; (void)hdelta; (void)confirm; (void)back;
        for (p = 1; p < n; p++)                 /* keep edge state fresh, ignore input */
            s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        bits = mp_simul_player_nav(0);
        edge = bits & ~s_mp_pane_nav_prev[0];
        s_mp_pane_nav_prev[0] = bits;
        /* No UP/DOWN sfx here — the shared standard nav already plays that cue
         * once per input. */
        if (edge & 4) s_mode_vote[0] = (s_mode_vote[0] + TD5_MP_MODE_COUNT - 1) % TD5_MP_MODE_COUNT;
        if (edge & 8) s_mode_vote[0] = (s_mode_vote[0] + 1) % TD5_MP_MODE_COUNT;
        if (edge & 0x10) host_lock = 1;         /* host: A = lock-in (advance) */
        if (edge & 0x20) host_back = 1;         /* host: B = back */
        if (s_mode_vote[0] < 0) s_mode_vote[0] = 0;
        if (s_mode_vote[0] >= TD5_MP_MODE_COUNT) s_mode_vote[0] = TD5_MP_MODE_COUNT - 1;
        s_selected_button = s_mode_vote[0];     /* host highlight = host pick */

        /* MOUSE click on a mode button = host lock (the mouse is the host's lone
         * device). Keyboard ENTER / gamepad A are deliberately NOT taken from the
         * shared nav here: frontend's td5_plat_input_frontend_nav() aggregates
         * EVERY pad's A into s_input_ready, so a NON-host player's confirm would
         * otherwise lock in the host's highlighted pick. The host's OWN
         * keyboard/pad confirm is already handled per-device in the loop above
         * (p==0, edge & 0x10), so this mouse-only gate loses nothing for the host
         * while preventing other players from triggering the selection. */
        if (s_input_ready && frontend_input_confirm_was_mouse() &&
            s_button_index >= 0 && s_button_index < TD5_MP_MODE_COUNT) {
            s_mode_vote[0] = s_button_index; s_selected_button = s_button_index; host_lock = 1;
        }
        if (frontend_check_escape()) host_back = 1;

        /* [CHAOS CO-OP 2026-09-29] Reject a lock on the greyed row with the
         * error cue instead of advancing into an unusable mode. */
        if (host_lock && s_mode_vote[0] == TD5_MP_MODE_CHAOS_COOP && !chaos_ok) {
            const char *why = NULL;
            frontend_chaos_mode_selectable(&why);
            frontend_play_sfx(10);
            TD5_LOG_I(LOG_TAG, "MP mode vote: CHAOS CO-OP rejected (%s)", why ? why : "?");
            host_lock = 0;
        }

        if (host_lock) {
            mp_mode_config_apply_defaults(s_mode_vote[0]);
            frontend_play_sfx(3);               /* "locked" cue */
            td5_plat_input_flush_nav();
            TD5_LOG_I(LOG_TAG, "MP mode vote: host locked mode=%d", s_mode_vote[0]);
            td5_frontend_set_screen(TD5_SCREEN_MP_MODE_CONFIG);
            return;
        }
        if (host_back) {
            s_mode_back_confirm = 1;
            frontend_play_sfx(2);
            td5_plat_input_flush_nav();
            for (p = 0; p < n; p++) s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        }
    }
}

/* [MP MODE VOTE BORDERS 2026-06-27] Draw one rectangular border ring `out` px
 * outside the given button rect, `th` px thick, following the button's
 * rectangular shape (four thin quads: top / bottom / left / right). All inputs
 * are 640x480 canvas px; sx/sy scale to the backbuffer. */
void mp_mode_draw_border_ring(float bx, float by, float bw, float bh,
                                     float out, float th, uint32_t color,
                                     float sx, float sy) {
    float x0 = bx - out, y0 = by - out;
    float w  = bw + 2.0f * out, h = bh + 2.0f * out;
    td5_vui_quad(x0 * sx,                y0 * sy,                w  * sx, th * sy, color, -1, 0, 0, 1, 1); /* top    */
    td5_vui_quad(x0 * sx,                (y0 + h - th) * sy,     w  * sx, th * sy, color, -1, 0, 0, 1, 1); /* bottom */
    td5_vui_quad(x0 * sx,                y0 * sy,                th * sx, h  * sy, color, -1, 0, 0, 1, 1); /* left   */
    td5_vui_quad((x0 + w - th) * sx,     y0 * sy,                th * sx, h  * sy, color, -1, 0, 0, 1, 1); /* right  */
}

void frontend_mp_mode_vote_render(float sx, float sy) {
    int p, m, n = s_num_human_players;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    if (s_mp_net_config) n = 1;   /* host-only net picker: no phantom voters */

    /* Standard top-left title (background + button frames are drawn by the
     * shared render; we only overlay content). */
    fe_race_draw_screen_title(TR("SELECT GAME MODE"), MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);

    /* Host indicator: the gold HOST pill badge + P1 colour swatch + short label, so
     * the host marker on the game-mode selector matches the badge used on the
     * profile, screen-disposition and car selectors. Badge left; swatch and label
     * shift right by the badge's measured width.
     * [2026-09-29] Badge (h=13) and swatch (h=11) are now centred on the LABEL's
     * cap band instead of sharing its cell-top y. fe_draw_text anchors y at the
     * 24px glyph CELL top and puts the visible caps on design rows 8..23, so the
     * cap band's centre is y + FE_TEXT_CAP_MID (15.5) — the old badge/swatch at
     * y=72 / y=74 sat well above that, and above each other. */
    {
        const float label_y = (float)MV_BANNER_Y;             /* text cell top (chaos layout row) */
        const float row_cy  = label_y + FE_TEXT_CAP_MID;      /* cap-band centre */
        float bw = td5_vui_host_badge((float)MV_BX, row_cy - 6.5f, 13.0f, sx, sy);
        float sw_x = (float)MV_BX + bw + 6.0f;
        td5_vui_quad(sw_x * sx, (row_cy - 5.5f) * sy, 11.0f * sx, 11.0f * sy,
                     mp_slot_color(0), -1,0,0,1,1);
        td5_vui_text((sw_x + 17.0f) * sx, label_y * sy,
                     TR("P1 (HOST) CHOOSES THE GAME MODE"), 0xFFC0C8D0u, sx, sy);
    }

    (void)p; (void)n;
    for (m = 0; m < TD5_MP_MODE_COUNT; m++) {
        float byp = (float)(MV_Y0 + m * MV_GAP);
        float cx  = (float)MV_BX + MV_BW * 0.5f;
        /* Two-line label, block-centred on the button (on top of the frame).
         * [CHAOS CO-OP 2026-09-29] A greyed row dims the name and REPLACES the
         * description with the amber reason on the SAME second line. The first
         * attempt stacked the reason under the description at +39: the small-text
         * box is ~13 design px tall, so +29 already runs to +42 and the two
         * collided (and the reason spilled past the button's bottom edge). One
         * line per row is the only thing that fits inside a 48-tall frame. */
        const char *reason = NULL;
        int greyed = (m == TD5_MP_MODE_CHAOS_COOP) && !frontend_chaos_mode_selectable(&reason);
        td5_vui_text_centered(cx * sx, (byp + 5.0f) * sy,
                              td5_tr(k_mp_mode_names[m]),
                              greyed ? 0xFF8A8A8Au : 0xFFFFFFFFu, sx, sy);
        if (greyed && reason)
            mp_pos_small_centered_fit(cx * sx, (byp + 29.0f) * sy, reason,
                                      0xFFFFC060u, sx, sy, (MV_BW - 16.0f) * sx);
        else
            mp_pos_small_centered(cx * sx, (byp + 29.0f) * sy,
                                  td5_tr(k_mp_mode_desc[m]),
                                  greyed ? 0xFF6A6A6Au : 0xFFB8C0CCu, sx, sy);

        /* [MODE PICK HOST-ONLY 2026-09-29] One cursor only: the host's. The
         * per-player cast "vote rings" and the stack of non-host arrows are
         * gone with the vote (see Screen_MpModeVote) — they suggested the other
         * players' picks counted, and they never did. */
        if (s_mode_vote[0] == m)
            td5_vui_arrow(((float)MV_BX - 18.0f) * sx,
                          (byp + MV_BH * 0.5f - 8.0f) * sy,
                          14.0f * sx, 16.0f * sy, 1, mp_slot_color(0));
    }

    if (s_mode_back_confirm)
        mp_confirm_modal_render(sx, sy, "LEAVE TO LOBBY?");
}

/* [MP GAME MODES: CONFIG SCREEN 2026-06-22] Per-mode option editor. Each option
 * points at an int32 field in g_td5.mp_mode_config; enum_labels (when set) name
 * the discrete values, otherwise the value renders as a plain number. */
typedef struct {
    const char        *label;
    int32_t           *val;
    int                min, max, step;
    const char *const *enum_labels;   /* NULL => numeric */
    int                enum_count;
} MpCfgOpt;

#define MP_CFG_MAX_OPTS 8   /* cop chase now reaches 6 rows (AI COP, RANDOM COP, WIN
                             * CONDITION, HEAD START, SUSPECT SPEED %, INFECT) — keep
                             * headroom so the opts[] stack array can't overflow. */

static const char *const k_cfg_offon[2]  = { "OFF", "ON" };
static const char *const k_cfg_wincon[3] = { "BUST ALL", "MOST BUSTS", "SUDDEN DEATH" };
/* [TRAFFIC BATTLE 2026-07-23] power-up density tiers (k_cfg_density) removed with
 * the POWER-UPS option — power-ups no longer exist in Traffic Battle. */
/* [TRAFFIC BATTLE 2026-06-28] win-condition labels (battle_win_condition). */
static const char *const k_cfg_battlewin[2] = { "MOST WRECKS", "CHECKPOINTS" };
/* [DRAG RACE 2026-06-30] distance preset labels (drag_length). */
static const char *const k_cfg_draglen[4] = { "SHORT", "MEDIUM", "LONG", "EPIC" };
/* [PHYSICS SELECTOR DEDUP 2026-06-27] k_cfg_arcsim ("ARCADE"/"SIMULATION") was
 * dropped together with the DYNAMICS row below — the ARCADE/SIM selector now
 * lives only on the track-selection screen (see mp_cfg_build). */

static int mp_cfg_build(MpCfgOpt *o) {
    TD5_MpModeConfig *c = &g_td5.mp_mode_config;
    int n = 0;
    switch (c->mode) {
    case TD5_MP_MODE_CUP:
        o[n].label="RACES";            o[n].val=&c->cup_race_count;       o[n].min=1;  o[n].max=TD5_CUP_MAX_RACES; o[n].step=1; o[n].enum_labels=NULL; o[n].enum_count=0; n++;
        o[n].label="OPPONENTS";        o[n].val=&c->cup_ai_opponents;     o[n].min=0;  o[n].max=TD5_MAX_RACER_SLOTS-1; o[n].step=1; o[n].enum_labels=NULL; o[n].enum_count=0; n++;
        o[n].label="TEAMS";            o[n].val=&c->cup_team_mode;        o[n].min=0;  o[n].max=1;  o[n].step=1; o[n].enum_labels=k_cfg_offon; o[n].enum_count=2; n++;
        if (c->cup_team_mode)   /* number-of-teams only when teams are on */
        { o[n].label="NUMBER OF TEAMS"; o[n].val=&c->cup_team_count; o[n].min=2; o[n].max=4; o[n].step=1; o[n].enum_labels=NULL; o[n].enum_count=0; n++; }
        break;
    case TD5_MP_MODE_COP_CHASE:
        /* No "cop slot" option — when AI cop is OFF, players pick cop/suspect on a
         * dedicated role screen; when ON, the AI is the cop (skip the role screen).
         * [MP AI TEST PLAYERS 2026-06-25] Hidden when simulated AI players are in the
         * lobby: cop roles are then auto-assigned from the lobby's AI-cop count (see
         * the OK handler), so this toggle would be a confusing no-op. */
        if (frontend_mp_ai_player_count() == 0 && !s_mp_net_config)   /* [round F FA] net: humans only */
        { o[n].label="AI COP";          o[n].val=&c->cop_is_ai;           o[n].min=0;  o[n].max=1;  o[n].step=1; o[n].enum_labels=k_cfg_offon; o[n].enum_count=2; n++; }
        /* [RANDOM COP 2026-06-25] Only meaningful for a HUMAN cop chase with no AI
         * test players (the AI-cop and AI-test-player paths assign roles without the
         * human role screen). ON => the role screen is skipped and the cop(s) are
         * drawn at random at race start. The row appears/disappears as AI COP toggles
         * — the config screen's dynamic button rebuild handles the count change. */
        if (frontend_mp_ai_player_count() == 0 && (!c->cop_is_ai || s_mp_net_config))
        { o[n].label="RANDOM COP";      o[n].val=&c->cop_random;          o[n].min=0;  o[n].max=1;  o[n].step=1; o[n].enum_labels=k_cfg_offon; o[n].enum_count=2; n++; }
        o[n].label="WIN CONDITION";    o[n].val=&c->cop_win_condition;   o[n].min=0;  o[n].max=2;  o[n].step=1; o[n].enum_labels=k_cfg_wincon; o[n].enum_count=3; n++;
        o[n].label="HEAD START";       o[n].val=&c->suspect_head_start;  o[n].min=0;  o[n].max=40; o[n].step=2; o[n].enum_labels=NULL; o[n].enum_count=0; n++;
        o[n].label="SUSPECT SPEED %";  o[n].val=&c->suspect_debuff_pct;  o[n].min=40; o[n].max=100;o[n].step=5; o[n].enum_labels=NULL; o[n].enum_count=0; n++;
        /* [INFECT 2026-06-25] Arrested suspects become cops (random police car)
         * instead of parking — keeps eliminated players in the chase. */
        o[n].label="INFECT";           o[n].val=&c->cop_infect_enabled;  o[n].min=0;  o[n].max=1;  o[n].step=1; o[n].enum_labels=k_cfg_offon; o[n].enum_count=2; n++;
        break;
    case TD5_MP_MODE_TRAFFIC_BATTLE:
        /* [TRAFFIC BATTLE 2026-06-28] Win condition. MOST WRECKS runs to the
         * track end; CHECKPOINTS adds a deadline that creeps up the track and
         * knocks out anyone it passes, so you must keep crashing AND keep moving.
         * [TRAFFIC BATTLE 2026-07-23] SPAWN PERIOD + POWER-UPS options removed:
         * the spawn cadence is now a fixed internal value and item-box power-ups
         * are always off in this mode. EVASIVE TRAFFIC is the new difficulty
         * option — ON makes traffic actively dodge the player (harder to ram). */
        o[n].label="WIN";              o[n].val=&c->battle_win_condition;   o[n].min=0; o[n].max=1;   o[n].step=1; o[n].enum_labels=k_cfg_battlewin; o[n].enum_count=2; n++;
        o[n].label="EVASIVE TRAFFIC";  o[n].val=&c->battle_evasive;         o[n].min=0; o[n].max=1;   o[n].step=1; o[n].enum_labels=k_cfg_offon;     o[n].enum_count=2; n++;
        break;
    case TD5_MP_MODE_DRAG_RACE:
        /* [DRAG RACE 2026-06-30] oncoming TRAFFIC on/off, DISTANCE preset, and
         * EXTRA LANES added on top of the per-player lanes (total lanes =
         * num_human_players + extra, clamped to [2,8] by td5_game_drag_field_size). */
        o[n].label="TRAFFIC";          o[n].val=&c->drag_traffic;     o[n].min=0; o[n].max=1; o[n].step=1; o[n].enum_labels=k_cfg_offon;  o[n].enum_count=2; n++;
        o[n].label="DISTANCE";         o[n].val=&c->drag_length;      o[n].min=0; o[n].max=3; o[n].step=1; o[n].enum_labels=k_cfg_draglen; o[n].enum_count=4; n++;
        o[n].label="EXTRA LANES";      o[n].val=&c->drag_extra_lanes; o[n].min=0; o[n].max=6; o[n].step=1; o[n].enum_labels=NULL;         o[n].enum_count=0; n++;
        break;
    case TD5_MP_MODE_CHAOS_COOP:
        /* [CHAOS CO-OP 2026-09-29] Rows edit the frontend DRAFT owned by
         * td5_fe_chaos.c (see the note in mp_mode_config_apply_defaults), so the
         * values are int32_t* into that module, not into TD5_MpModeConfig.
         * PERIOD only exists for the TIME trigger — the dynamic row count is
         * already handled (the CUP "TEAMS" toggle does the same thing). LAPS is
         * NOT here: the track-selection screen owns it for every MP mode. */
        o[n].label="ROTATE AT";        o[n].val=frontend_chaos_draft_trigger();      o[n].min=0;  o[n].max=TD5_CHAOS_TRIGGER_COUNT-1; o[n].step=1; o[n].enum_labels=frontend_chaos_trigger_names(); o[n].enum_count=TD5_CHAOS_TRIGGER_COUNT; n++;
        if (*frontend_chaos_draft_trigger() == TD5_CHAOS_TRIGGER_TIME)
        { o[n].label="PERIOD";         o[n].val=frontend_chaos_draft_period();       o[n].min=10; o[n].max=60; o[n].step=5; o[n].enum_labels=NULL; o[n].enum_count=0; n++; }
        o[n].label="AI OPPONENTS";     o[n].val=frontend_chaos_draft_ai_opponents(); o[n].min=0;  o[n].max=4;  o[n].step=1; o[n].enum_labels=NULL; o[n].enum_count=0; n++;
        break;
    default: /* TD5_MP_MODE_RACE — no extra options */
        break;
    }
    /* [PHYSICS SELECTOR DEDUP 2026-06-27] The DYNAMICS (ARCADE/SIMULATION) row used
     * to be appended here on EVERY multiplayer mode. It was removed because every
     * MP mode flows into the track-selection screen, which already carries the same
     * ARCADE/SIM selector (s_trksel_dyn_btn on both the regular track-select and the
     * cup track-picker) — so the control showed up twice (most obviously on the cup
     * setup). Track selection is now the single place to set physics for all MP
     * flows. (The DYNAMICS row itself was retired 2026-09-29 — arcade physics is
     * the only model.) Side effect (intended): MP RACE has no other options, so this
     * now returns 0 for it and Screen_MpModeConfig skips the config screen entirely
     * (the original count==0 fast-path). */
    return n;
}

#define CFG_BX  120      /* option-row x      */
#define CFG_BW  400      /* option-row width  */
#define CFG_BH  32       /* option-row height */
#define CFG_Y0  96       /* first option row  */
#define CFG_GAP 40       /* row pitch         */

/* (Re)build the per-option selector buttons + the OK button and return the
 * option count (OK button index == count). Must be called whenever the live
 * option count changes — the CUP "TEAMS" toggle adds/removes the NUMBER OF
 * TEAMS row at runtime, so a one-time init build would leave that row without
 * a selectable button and the OK button stranded at the old position. Resets
 * s_selected_button to 0 (via frontend_reset_buttons); callers restore focus. */
static int mp_cfg_layout_buttons(void) {
    MpCfgOpt opts[MP_CFG_MAX_OPTS];
    int count = mp_cfg_build(opts);
    int i, b;
    frontend_reset_buttons();
    for (i = 0; i < count; i++) {
        b = frontend_create_button("", CFG_BX, CFG_Y0 + i * CFG_GAP, CFG_BW, CFG_BH);
        if (b >= 0) s_buttons[b].is_selector = 1;   /* LEFT/RIGHT value widget */
    }
    frontend_create_button(SNK_OkButTxt, 320 - 60, CFG_Y0 + count * CFG_GAP + 8, 120, 28);
    return count;
}

void Screen_MpModeConfig(void) {
    MpCfgOpt opts[MP_CFG_MAX_OPTS];
    TD5_MpModeConfig *c = &g_td5.mp_mode_config;
    int n = s_num_human_players, count, d;
    if (n < 1) n = 1;

    if (s_inner_state == 0) {
#ifndef TD5RE_RELEASE
        /* Dev: jumping straight here (--StartScreen=36) with TD5RE_MP_MODE_FORCE
         * seeds the mode + defaults so the per-mode options are visible. */
        const char *mf = getenv("TD5RE_MP_MODE_FORCE");
        if (mf && mf[0] && c->mode == TD5_MP_MODE_RACE) {
            int m = atoi(mf);
            if (m > 0 && m < TD5_MP_MODE_COUNT) mp_mode_config_apply_defaults(m);
        }
#endif
        /* [CUP TRACK SELECT] Entering cup options starts a fresh cup setup, so
         * discard any prior player-chosen track list; the upcoming track-select
         * then redirects to the multi-picker (when races >= 2). */
        s_cup_user_active = 0;
        count = mp_cfg_build(opts);
        /* Regular race has no options -> skip the config screen entirely. */
        if (count == 0) {
            if (s_mp_net_config) {   /* net RACE: mode set -> back to net lobby */
                TD5_LOG_I(LOG_TAG, "NET mode config: no options (mode=%d) -> net lobby", c->mode);
                td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
                return;
            }
            TD5_LOG_I(LOG_TAG, "MP mode config: no options (mode=%d) -> car select", c->mode);
            td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
            return;
        }
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_cfg_btn_count     = mp_cfg_layout_buttons();   /* selectors + OK button */
        s_selected_button   = 0;
        s_mode_back_confirm = 0;
        s_anim_complete     = 1;
        s_inner_state       = 1;
        TD5_LOG_I(LOG_TAG, "MP mode config: enter (mode=%d count=%d)", c->mode, count);
        return;
    }

    if (!s_mp_net_config && frontend_mp_setup_disconnect_check(n)) return;

    count = mp_cfg_build(opts);

    /* The CUP "TEAMS" selector adds/removes the NUMBER OF TEAMS row at runtime,
     * so the option count can diverge from the one-time init build. Re-lay the
     * buttons whenever it does: the new row gets its own selectable button and
     * the OK button shifts down to follow it. Preserve focus across the rebuild
     * (frontend_reset_buttons zeroes s_selected_button). */
    if (count != s_cfg_btn_count) {
        int keep = s_selected_button;
        s_cfg_btn_count = mp_cfg_layout_buttons();
        if (keep < 0)     keep = 0;
        if (keep > count) keep = count;   /* count == OK button index */
        s_selected_button = keep;
        TD5_LOG_I(LOG_TAG, "MP mode config: options changed -> %d rows, buttons relaid", count);
    }

    /* "Back to mode select?" confirm modal (ENTER/A = yes, ESC/B = no). The
     * standard nav supplies s_input_ready on confirm. */
    if (s_mode_back_confirm) {
        if (s_input_ready) { s_mode_back_confirm = 0; frontend_play_sfx(3); td5_plat_input_flush_nav();
                             td5_frontend_set_screen(TD5_SCREEN_MP_MODE_VOTE); return; }
        if (frontend_check_escape()) { s_mode_back_confirm = 0; frontend_play_sfx(5); td5_plat_input_flush_nav(); }
        return;
    }

    /* Navigation (UP/DOWN) + its sound are handled by the standard nav; just keep
     * focus in range (count = the OK button). Driving it ourselves too would
     * double-step (skip a row) and double the nav sound. */
    if (s_selected_button < 0)     s_selected_button = 0;
    if (s_selected_button > count) s_selected_button = count;

    /* LEFT/RIGHT change the focused selector's value (frontend_option_delta reads
     * the standard arrow bits). Value cycles have no standard sound, so play it
     * here (the only nav sound on this path). */
    d = frontend_option_delta();
    if (d && s_selected_button >= 0 && s_selected_button < count) {
        MpCfgOpt *o = &opts[s_selected_button];
        int v = *o->val + d * o->step;
        if (v < o->min) v = o->min;
        if (v > o->max) v = o->max;
        if (v != *o->val) { *o->val = v; frontend_play_sfx(2); }
    }

    /* OK -> next step. Cop chase with a HUMAN cop goes to the role-pick screen;
     * everything else (incl. AI cop) goes straight to car selection. */
    if (s_input_ready && s_button_index == count) {
        td5_plat_input_flush_nav();
        if (s_mp_net_config && c->mode == TD5_MP_MODE_COP_CHASE && !c->cop_random) {
            /* [round F FA item 2] Net cop chase with RANDOM COP off: the host assigns
             * COP / SUSPECT to each connected player; the mask rides mode_config in
             * DXPSTART like every other option. */
            c->cop_is_ai = 0;
            TD5_LOG_I(LOG_TAG, "NET mode config: cop chase, host picks the roles");
            td5_frontend_set_screen(TD5_SCREEN_MP_COP_ROLES);
            return;
        }
        if (s_mp_net_config) {
            /* [NET GAME MODES 2026-07-04] Mode + its global options are set and
             * ride DXPSTART to every client. Per-slot role/team assignment
             * (cop chase / cup teams) is wired when those modes are enabled over
             * the net; for now confirm returns to the net lobby. */
            TD5_LOG_I(LOG_TAG, "NET mode config: confirmed mode=%d -> net lobby", c->mode);
            td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
            return;
        }
        if (c->mode == TD5_MP_MODE_COP_CHASE && frontend_mp_ai_player_count() > 0) {
            /* [MP AI TEST PLAYERS 2026-06-25] Auto-assign cop roles instead of the
             * human role-pick screen: the first s_mp_ai_cop_count AI players become
             * cops, the human (slot 0) + remaining AI are suspects. Build the per-
             * slot mask the car-grid role roster (mp_simul_pane_is_cop) and the in-
             * race cop logic (td5_game_cop_chase_is_cop) both read; keep cop_is_ai=0
             * so the masked slots take cop cars + cop behaviour. Cop chase needs at
             * least one cop, so a 0 count falls back to the first AI player. */
            int slot, want = s_mp_ai_cop_count, mask = 0, primary = -1;
            int nh = s_num_human_players;
            if (nh > TD5_MAX_HUMAN_PLAYERS) nh = TD5_MAX_HUMAN_PLAYERS;
            for (slot = 0; slot < nh && want > 0; slot++) {
                if (!frontend_mp_slot_is_ai(slot)) continue;
                mask |= (1 << slot);
                if (primary < 0) primary = slot;
                want--;
            }
            if (mask == 0) {                          /* no cops requested -> first AI is cop */
                for (slot = 0; slot < nh; slot++)
                    if (frontend_mp_slot_is_ai(slot)) { mask = (1 << slot); primary = slot; break; }
            }
            c->cop_is_ai     = 0;
            c->cop_slot_mask = mask;
            c->cop_slot      = (primary >= 0) ? primary : 0;
            TD5_LOG_I(LOG_TAG,
                      "MP mode config: AI cop-chase mask=0x%X primary=%d (req %d cops) -> car select",
                      mask, c->cop_slot, s_mp_ai_cop_count);
            td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        } else if (c->mode == TD5_MP_MODE_COP_CHASE && !c->cop_is_ai && c->cop_random) {
            /* [RANDOM COP 2026-06-25] Skip the manual role-pick screen: the cop(s)
             * are drawn at race start (td5_game_assign_random_cop). Clear any stale
             * mask from a prior manual pick so nothing leaks the role into car-select
             * (the full-roster grid below also stops keying off it). */
            c->cop_slot_mask = 0;
            c->cop_slot      = 0;
            TD5_LOG_I(LOG_TAG, "MP mode config: cop chase RANDOM COP -> car select (roles at race start)");
            td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        } else if (c->mode == TD5_MP_MODE_COP_CHASE && !c->cop_is_ai) {
            TD5_LOG_I(LOG_TAG, "MP mode config: cop chase (human cop) -> role select");
            td5_frontend_set_screen(TD5_SCREEN_MP_COP_ROLES);
        } else if (c->mode == TD5_MP_MODE_CUP && c->cup_team_mode) {
            TD5_LOG_I(LOG_TAG, "MP mode config: cup teams -> team select");
            td5_frontend_set_screen(TD5_SCREEN_MP_TEAM_SELECT);
        } else if (c->mode == TD5_MP_MODE_CHAOS_COOP) {
            /* [CHAOS CO-OP 2026-09-29] The seat/role board sits between the mode
             * options and the car grid: it commits the TD5_ChaosConfig and then
             * routes to car select with exactly two pickers (one per team). */
            TD5_LOG_I(LOG_TAG, "MP mode config: chaos co-op -> teams board");
            td5_frontend_set_screen(TD5_SCREEN_CHAOS_TEAMS);
        } else {
            TD5_LOG_I(LOG_TAG, "MP mode config: confirmed mode=%d -> car select", c->mode);
            td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        }
        return;
    }
    /* Back (ESC) -> confirm -> mode vote. */
    if (frontend_check_escape()) {
        s_mode_back_confirm = 1;
        td5_plat_input_flush_nav();
    }
}

void frontend_mp_mode_config_render(float sx, float sy) {
    MpCfgOpt opts[MP_CFG_MAX_OPTS];
    int mode = g_td5.mp_mode_config.mode, count, i;
    const char *name = (mode >= 0 && mode < TD5_MP_MODE_COUNT) ? td5_tr(k_mp_mode_names[mode]) : TR("MODE");
    char title[48], vb[40];
    /* Value column: BLUE selector arrows flank a centred value with enough
     * clearance for the widest cop-chase label ("SUDDEN DEATH"). The old single
     * valc = CFG_BW-78 with -38/+28 arrow offsets sat the arrows ON TOP of wide
     * values; widen + symmetrise so they never overlap the text. */
    const float val_l = (float)CFG_BX + 232.0f;                /* left arrow x  */
    const float val_r = (float)CFG_BX + (float)CFG_BW - 24.0f; /* right arrow x */
    const float valc  = (val_l + 12.0f + val_r) * 0.5f;        /* value centre  */

    /* Title = "<MODE> OPTIONS" (e.g. TIME TRIAL OPTIONS), top-left, #E3D708. */
    snprintf(title, sizeof title, TR("%s OPTIONS"), name);
    fe_race_draw_screen_title(title, MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);

    count = mp_cfg_build(opts);
    for (i = 0; i < count; i++) {
        MpCfgOpt *o = &opts[i];
        float byp = (float)(CFG_Y0 + i * CFG_GAP);
        float ty  = byp + 1.0f;                       /* row-top ~= vertically centred */
        float ay  = byp + CFG_BH * 0.5f - 7.0f;       /* arrow row-centre */
        int   v = *o->val;
        /* label (left) — never yellow */
        td5_vui_text(((float)CFG_BX + 16.0f) * sx, ty * sy, td5_tr(o->label), 0xFFE6ECF4u, sx, sy);
        /* value (right) — WHITE, never yellow */
        if (o->enum_labels && v >= 0 && v < o->enum_count)
            snprintf(vb, sizeof vb, "%s", td5_tr(o->enum_labels[v]));
        else
            snprintf(vb, sizeof vb, "%d", v);
        td5_vui_text_centered(valc * sx, ty * sy, vb, 0xFFFFFFFFu, sx, sy);
        /* quick-race-style BLUE selector arrows flanking the value (every row). */
        td5_vui_arrow(val_l * sx, ay * sy, 12.0f * sx, 14.0f * sy, 0, 0xFF7995FFu);
        td5_vui_arrow(val_r * sx, ay * sy, 12.0f * sx, 14.0f * sy, 1, 0xFF7995FFu);
    }
    if (count == 0)
        mp_pos_small_centered(320.0f * sx, 150.0f * sy,
                              TR("No options - select CONTINUE"), 0xFF98A0B0u, sx, sy);

    if (s_mode_back_confirm)
        mp_confirm_modal_render(sx, sy, TR("BACK TO MODE SELECT?"));
}

/* ---- Cup winners / podium (standard frontend look; moved here from
 *      td5_fe_net.c so it shares fe_race_draw_screen_title + the MP helpers). */
/* ========================================================================
 * [MP POST-RACE MENU 2026-06-25] Local split-screen post-race menu.
 *
 * Buttons-left / description-right layout copied from Screen_RaceTypeCategory
 * (the "race menu"): the highlighted button's description renders on the right
 * via frontend_render_mp_post_race_description (td5_frontend.c), keyed off
 * s_selected_button. Two layouts, auto-picked at entry from the cup state:
 *   mode 0 (standard, 6 buttons): RACE AGAIN / VIEW REPLAY / BACK TO LOBBY /
 *     BACK TO CAR SELECTION / BACK TO GAMEMODE SELECTION / BACK TO MAIN MENU.
 *   mode 1 (cup between races, 4 buttons): NEXT RACE / VIEW RESULTS /
 *     VIEW REPLAY / LEAVE CUP.
 * Reached from Screen_RaceResults state 0x0D for local MP (>=2 humans) and from
 * Screen_CupWinners after the final cup race. The button dispatches reuse the
 * exact paths from Screen_RaceResults case 0x10 (race-again / replay / etc).
 * Port-only feature — no original-binary basis. The index->button order MUST
 * match the description tables in frontend_render_mp_post_race_description.
 * ======================================================================== */
int s_mp_postrace_menu_mode = 0;          /* 0 = standard menu, 1 = cup-between menu */
static int s_mp_postrace_choice = -1;     /* button index latched in state 3        */

void Screen_MpPostRace(void) {
    switch (s_inner_state) {
    case 0: {   /* Init: pick the layout, build the left button column */
        const int cup_between = (td5_game_mp_cup_active() && td5_game_mp_cup_has_next());
        const int count = cup_between ? 4 : 6;
        const int BH = FE_MENU_BTN_H, step = 48;             /* 32px tall, 48px pitch */
        /* [LAYOUT 2026-06-25] Align the button column under the top-of-screen
         * "CUP - WHAT NEXT?" / "WHAT NEXT?" title using the SHARED left-column menu
         * geometry (FE_MENU_BTN_X / FE_MENU_BTN_W) — the same x=120 / width 0xE0
         * the race menu (Screen_RaceTypeCategory) uses, so this lines up "like every
         * other frontend screen". [ALIGN FIX 2026-06-25] The standard 6-button menu
         * previously used a wide x=32 / 0x130 column that ignored the title edge; it
         * now shares the canonical column and its long "BACK TO ..." labels are
         * shortened to their panel-title forms (the right-side description panel
         * carries the full wording) so they fit the 224px frame. y0=104 starts the
         * column just below the title for both layouts (the old 6-button centred
         * formula also evaluated to 104). */
        const int BX = FE_MENU_BTN_X;
        const int BW = FE_MENU_BTN_W;
        const int y0 = 104;

        s_mp_postrace_menu_mode = cup_between ? 1 : 0;
        /* [SUB-SCREEN PROMOTION 2026-07-27] The cup-between "what next" layout is
         * its own screen (MP_CUP_INTERMISSION); mirror the id so the badge/title
         * name it. Mirror only (no set_screen) — behavioural code maps it back to
         * MP_POST_RACE via frontend_effective_screen. */
        s_current_screen = cup_between ? TD5_SCREEN_MP_CUP_INTERMISSION
                                       : TD5_SCREEN_MP_POST_RACE;
        s_mp_postrace_choice = -1;
        frontend_init_return_screen(TD5_SCREEN_MP_POST_RACE);
        frontend_reset_buttons();
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_anim_complete = 0;

        if (cup_between) {
            frontend_create_button(TR("NEXT RACE"),    BX, y0 + 0 * step, BW, BH);
            frontend_create_button(TR("VIEW RESULTS"), BX, y0 + 1 * step, BW, BH);
            frontend_create_button(TR("VIEW REPLAY"),  BX, y0 + 2 * step, BW, BH);
            frontend_create_button(TR("LEAVE CUP"),    BX, y0 + 3 * step, BW, BH);
        } else {
            /* Labels match the description-panel titles (k_std_desc[i][0] in
             * frontend_render_mp_post_race_description) and fit the 224px column. */
            frontend_create_button(TR("RACE AGAIN"),    BX, y0 + 0 * step, BW, BH);
            frontend_create_button(TR("VIEW REPLAY"),   BX, y0 + 1 * step, BW, BH);
            frontend_create_button(TR("BACK TO LOBBY"), BX, y0 + 2 * step, BW, BH);
            frontend_create_button(TR("CAR SELECTION"), BX, y0 + 3 * step, BW, BH);
            frontend_create_button(TR("GAME MODE"),     BX, y0 + 4 * step, BW, BH);
            frontend_create_button(TR("MAIN MENU"),     BX, y0 + 5 * step, BW, BH);
            if (s_roam_postrace && !td5_replay_roam_available()) s_buttons[1].disabled = 1;   /* [round VE] no recording ([round F FB]) */
        }
        s_selected_button = 0;
        frontend_begin_timed_animation();
        TD5_LOG_I(LOG_TAG, "MP post-race menu: enter (mode=%s, %d buttons, game_type=%d)",
                  cup_between ? "cup-between" : "standard", count, s_selected_game_type);
        s_inner_state = 1;
        break;
    }

    case 1: /* Slide-in (~533 ms) */
        if (frontend_update_timed_animation(0x20, 533) >= 1.0f)
            s_inner_state = 2;
        break;

    case 2: /* Settle once the frontend tick reports ready */
        if (frontend_advance_tick()) {
            s_anim_complete = 1;
            frontend_play_sfx(4);   /* settle chime (matches every other menu) */
            s_inner_state = 3;
        }
        break;

    case 3: /* Interaction: any local player can pick (shared aggregated nav) */
        if (s_input_ready && s_button_index >= 0) {
            s_mp_postrace_choice = s_button_index;
            frontend_play_sfx(5);   /* slide-out whoosh */
            frontend_begin_timed_animation();
            s_inner_state = 4;
        }
        break;

    case 4: /* Slide-out (~267 ms), then dispatch the latched choice */
        if (frontend_update_timed_animation(16, 267) < 1.0f)
            break;
        TD5_LOG_I(LOG_TAG, "MP post-race menu: dispatch (mode=%d choice=%d)",
                  s_mp_postrace_menu_mode, s_mp_postrace_choice);

        if (s_mp_postrace_menu_mode == 1) {
            /* --- Cup, between races --- */
            switch (s_mp_postrace_choice) {
            case 0: /* NEXT RACE — advance the series (mirrors RaceResults case 0) */
                if (s_results_rerace_flag) {
                    s_selected_car          = s_snap_car;
                    s_selected_paint        = s_snap_paint;
                    s_selected_transmission = s_snap_trans;
                    s_selected_config       = s_snap_config;
                    if (s_snap_num_ai_opponents >= 0)
                        s_num_ai_opponents = s_snap_num_ai_opponents;
                }
                if (s_selected_game_type >= 1 && s_selected_game_type <= 6)
                    s_race_within_series++;
                td5_game_mp_cup_advance();
                frontend_init_race_schedule();
                break;
            case 1: /* VIEW RESULTS — re-show the results table for this race */
                s_results_view_data_request = 1;
                td5_frontend_set_screen(TD5_SCREEN_RACE_RESULTS);
                break;
            case 2: /* VIEW REPLAY — reuse RaceResults case 1 replay path */
                td5_game_set_demo_mode(0);
                td5_input_set_replay_mode(1);
                td5_input_set_playback_active(1);
                td5_game_set_replay_mode(1);
                g_td5.race_requested = 1;
                break;
            default: /* LEAVE CUP — abandon the series, back to the lobby */
                td5_game_mp_cup_end();
                td5_frontend_return_to_lobby();
                break;
            }
        } else {
            /* --- Standard MP race --- */
            switch (s_mp_postrace_choice) {
            case 0: /* RACE AGAIN — rematch with the same settings */
                if (s_roam_postrace) {
                    /* [round VE] the same city route, split screen, the lobby's cars */
                    s_roam_postrace = 0;
                    if (!frontend_roam_postrace_rearm("RACE AGAIN (split screen)") || !frontend_roam_launch_mp()) {
                        if (td5_roam_armed()) td5_roam_cancel();
                        td5_frontend_set_screen(td5_frontend_roam_origin_screen());
                    }
                    break;
                }
                if (s_results_rerace_flag) {
                    s_selected_car          = s_snap_car;
                    s_selected_paint        = s_snap_paint;
                    s_selected_transmission = s_snap_trans;
                    s_selected_config       = s_snap_config;
                    if (s_snap_num_ai_opponents >= 0)
                        s_num_ai_opponents = s_snap_num_ai_opponents;
                }
                if (s_selected_game_type >= 1 && s_selected_game_type <= 6)
                    s_race_within_series++;
                /* A finished cup that fell through to the standard menu (after the
                 * winners podium) is cleared so the rematch starts clean. */
                if (td5_game_mp_cup_active()) {
                    if (td5_game_mp_cup_has_next()) td5_game_mp_cup_advance();
                    else                            td5_game_mp_cup_end();
                }
                frontend_init_race_schedule();
                break;
            case 1: /* VIEW REPLAY — reuse RaceResults case 1 replay path */
                if (s_roam_postrace) {   /* [round F FB item 1] the city race's replay (split screen too) */
                    if (!frontend_roam_postrace_replay("VIEW REPLAY (split screen)")) s_inner_state = 0;
                    break;
                }
                td5_game_set_demo_mode(0);
                td5_input_set_replay_mode(1);
                td5_input_set_playback_active(1);
                td5_game_set_replay_mode(1);
                g_td5.race_requested = 1;
                break;
            case 2: /* BACK TO LOBBY — profile selection, keeps configs (MP-aware) */
                td5_frontend_return_to_lobby();
                break;
            case 3: /* CAR SELECTION — jump STRAIGHT to the car-select grid so players
                     * re-pick cars, keeping their existing screen positions + profiles.
                     * [WIRING FIX 2026-06-25] This used to reset s_mp_simul/s_mp_phase to
                     * 0 (mirroring RaceResults "Select New Car"), which re-ran the CHOOSE
                     * YOUR SCREEN + name/colour picker first — so the user landed on the
                     * position/"profile select" screen instead of car select. The post-race
                     * menu already has a separate BACK TO LOBBY button for re-doing
                     * profiles, so this stays on the grid: with s_mp_simul=1 + s_mp_phase=1
                     * Screen_CarSelection skips the phase-0 setup and inits the grid
                     * directly (same default mid-setup state RaceResults documents). */
                if (s_mp_flow && s_num_human_players >= 2) {
                    s_mp_simul = 1;
                    s_mp_phase = 1;
                }
                /* [round VE] a city race: the grid's READY launches the same route (the grid's BACK cancels it) */
                if (s_roam_postrace && !frontend_roam_postrace_rearm("CAR SELECTION (split screen)")) {
                    s_roam_postrace = 0;
                    td5_frontend_set_screen(td5_frontend_roam_origin_screen());
                    break;
                }
                TD5_LOG_I(LOG_TAG, "MP post-race: CAR SELECTION -> car grid (simul=%d phase=%d)",
                          s_mp_simul, s_mp_phase);
                td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                break;
            case 4: /* BACK TO GAMEMODE SELECTION — the MP game-mode vote */
                td5_frontend_set_screen(TD5_SCREEN_MP_MODE_VOTE);
                break;
            default: /* BACK TO MAIN MENU */
                td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                break;
            }
            if (s_mp_postrace_choice != 1 && s_mp_postrace_choice != 3) s_roam_postrace = 0;   /* [round VE] (1: the replay comes back here) */
        }
        break;

    default:
        break;
    }
}

void Screen_CupWinners(void) {
    int move, hdelta, confirm, back;
    if (s_inner_state == 0) {
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_reset_buttons();
        frontend_create_button(SNK_OkButTxt, 320 - 60, 380, 120, 28);
        s_selected_button = 0;
        s_mode_host_prev  = mp_simul_player_nav(0);
        s_anim_complete   = 1;
        s_inner_state     = 1;
        TD5_LOG_I(LOG_TAG, "Screen_CupWinners: enter (races=%d)", td5_game_mp_cup_race_count());
        return;
    }
    mp_host_input(&move, &hdelta, &confirm, &back);
    if (confirm || back) {
        frontend_play_sfx(3);
        td5_plat_input_flush_nav();
        td5_game_mp_cup_end();
        /* [MP POST-RACE MENU 2026-06-25] After the final cup race the winners podium
         * now leads into the standard MP post-race menu (RACE AGAIN / VIEW REPLAY /
         * BACK TO ...), per the user flow, instead of straight back to the lobby. The
         * cup has just been ended, so Screen_MpPostRace shows the standard 6-button
         * menu. Non-MP entries (shouldn't occur — this screen is MP-only) keep the
         * old return-to-lobby behaviour. */
        if (s_mp_flow && s_num_human_players >= 2) {
            td5_frontend_set_screen(TD5_SCREEN_MP_POST_RACE);
        } else {
            /* [MP 2026-06-23] Cup series done -> back to the lobby (return_to_lobby
             * picks MP/net lobby when a session is active, else MAIN_MENU). */
            td5_frontend_return_to_lobby();
        }
    }
}

void frontend_cup_winners_render(float sx, float sy) {
    int order[TD5_MAX_RACER_SLOTS], n = 0, i, j;
    char buf[64];
    float y;

    fe_race_draw_screen_title(TR("CUP WINNERS"), MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);
    snprintf(buf, sizeof buf, TR("FINAL STANDINGS  (%d RACES)"), td5_game_mp_cup_race_count());
    td5_vui_text_centered(320.0f * sx, 74.0f * sy, buf, 0xFFB0B8C0u, sx, sy);

    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++)
        if (td5_game_get_slot_state(i) != 3) order[n++] = i;
    for (i = 0; i < n; i++)
        for (j = i + 1; j < n; j++)
            if (td5_game_mp_cup_points(order[j]) > td5_game_mp_cup_points(order[i])) {
                int t = order[i]; order[i] = order[j]; order[j] = t;
            }

    {
        /* One-shot (not per-frame): record that the podium path ran and how the
         * human/CPU split is being applied to row colours, for fix verification. */
        static int s_logged_podium_colours = 0;
        if (!s_logged_podium_colours) {
            s_logged_podium_colours = 1;
            TD5_LOG_I(LOG_TAG,
                      "cup podium: %d racers, %d human -> rows coloured by profile "
                      "colour (human) / light grey (CPU)", n, s_num_human_players);
        }
    }

    y = 120.0f;
    for (i = 0; i < n && i < 6; i++) {
        int slot = order[i];
        char nm[24];
        /* [CUP STANDINGS NAMES 2026-06-25] Show each racer's PROFILE NAME instead of
         * the bare "PLAYER N" — same source the per-race results table uses.
         * [PLAYER NAME 2026-07-02] Routed through frontend_human_display_name so
         * a single-player cup (no MP profile loaded) shows the Game Options
         * PLAYER NAME. Human slots with no name anywhere fall back to
         * "PLAYER N"; AI cup opponents (slots past the human count) show "CPU". */
        if (slot < s_num_human_players) {
            const char *pn = frontend_human_display_name(slot);
            if (pn) snprintf(nm, sizeof nm, "%s", pn);
            else    snprintf(nm, sizeof nm, TR("PLAYER %d"), slot + 1);
        } else {
            snprintf(nm, sizeof nm, "%s", TR("CPU"));
        }
        if (td5_game_mp_cup_team_mode())
            snprintf(buf, sizeof buf, "%d.  %s  (TEAM %d)  -  %d PTS",
                     i + 1, nm, td5_game_mp_cup_team(slot) + 1, td5_game_mp_cup_points(slot));
        else
            snprintf(buf, sizeof buf, "%d.  %s  -  %d PTS",
                     i + 1, nm, td5_game_mp_cup_points(slot));
        /* [CUP PODIUM COLOURS 2026-06-27] Draw every standings row in the
         * racer's OWN colour: a human shows the colour they picked on their
         * multiplayer profile (mp_slot_color -> s_mp_player_accent, with the
         * built-in palette as fallback); an AI/CPU opponent (slot past the
         * human count) is drawn light grey. Previously 1st place was forced
         * white and CPU slots reused a vivid player-palette colour, so the
         * podium ignored the chosen profile colours. Same human/AI split the
         * per-race results table uses (slot < s_num_human_players). */
        {
            uint32_t row_color = (slot < s_num_human_players)
                                 ? mp_slot_color(slot)   /* human: chosen profile colour */
                                 : 0xFFE0E0E0u;          /* CPU/AI: light grey           */
            td5_vui_text_centered(320.0f * sx, y * sy, buf, row_color, sx, sy);
        }
        y += 30.0f;
    }

    if (td5_game_mp_cup_team_mode()) {
        int tot[4] = {0,0,0,0}, k;
        for (i = 0; i < n; i++) {
            int tm = td5_game_mp_cup_team(order[i]);
            if (tm >= 0 && tm < 4) tot[tm] += td5_game_mp_cup_points(order[i]);
        }
        y += 8.0f;
        td5_vui_text_centered(320.0f * sx, y * sy, TR("TEAM TOTALS"), MP_TITLE_GOLD, sx, sy);
        y += 26.0f;
        for (k = 0; k < 4; k++) {
            if (tot[k] == 0) continue;
            snprintf(buf, sizeof buf, "TEAM %d  -  %d PTS", k + 1, tot[k]);
            td5_vui_text_centered(320.0f * sx, y * sy, buf, 0xFFC0C8D0u, sx, sy);
            y += 24.0f;
        }
    }
}

/* ========================================================================
 * Cop chase ROLE pick (human cop) + Cup TEAM pick — per-player select screens.
 * Each local player adjusts only their OWN choice with their OWN device
 * (LEFT/RIGHT); the host confirms with the OK button. One OK button only, so the
 * standard nav never sounds per-player (avoids the double-sound) — our per-player
 * cue is the only one. Quick-race blue selector arrows, #E3D708 title.
 * ======================================================================== */
#define MP_ROW_VAL_CX  370.0f      /* per-player value column centre */

static int s_cop_role[TD5_MAX_HUMAN_PLAYERS];   /* 1 = cop, 0 = suspect */

/* [COP CHASE ROLES VALIDATION 2026-06-25] Frames left to flash the "need at least
 * one COP and one SUSPECT" warning after an invalid (all-cop / all-suspect) OK
 * press. Decremented each tick in Screen_MpCopRoles, read by the render below. */
static int s_cop_roles_warn_frames = 0;

static void mp_roleselect_row(float sx, float sy, int p, float y, const char *val) {
    char nb[TD5_PLAYER_NAME_BUF + 16];   /* [NAME 30] fits a 30-char name + "PLAYER N" */
    /* [CUP/COP NAMES 2026-06-25] Show the player's LOADED profile name (set on
     * profile load or name entry) instead of a hardcoded "PLAYER N". Both the
     * COP CHASE - ROLES and CHOOSE YOUR TEAM rows route through here, so this
     * single change fixes the blank/generic names the user reported on BOTH
     * screens. Empty name falls back to "PLAYER N" (mirrors the original's
     * empty-name -> default fallback at ScreenPostRaceNameEntry 0x00413BC0). */
    /* [PLAYER NAME 2026-07-02] frontend_human_display_name also covers the
     * Game Options PLAYER NAME for slot 0 when no MP profile is loaded. */
    {
        const char *pn = frontend_human_display_name(p);
        if (pn) snprintf(nb, sizeof nb, "%s", pn);
        else    snprintf(nb, sizeof nb, TR("PLAYER %d"), p + 1);
    }
    /* [MP HOST INDICATOR 2026-06-28] Slot 0 is the host (it confirms with OK).
     * Tag its row with the same gold HOST pill badge the splitscreen selectors
     * use, in the left margin ahead of the name column, so the host is obvious on
     * these lobby screens too. */
    /* [2026-09-29] Same cap-band centring as the mode selector: the badge lines
     * up with the NAME text's visible caps (y + FE_TEXT_CAP_MID), not with the
     * text's cell top. The old `y - 1.0f` put it ~10 px high. */
    if (p == 0)
        td5_vui_host_badge(108.0f, y + FE_TEXT_CAP_MID - 6.5f, 13.0f, sx, sy);
    td5_vui_text(150.0f * sx, y * sy, nb, mp_slot_color(p), sx, sy);
    td5_vui_text_centered(MP_ROW_VAL_CX * sx, y * sy, val, 0xFFFFFFFFu, sx, sy);
    td5_vui_arrow((MP_ROW_VAL_CX - 52.0f) * sx, (y - 1.0f) * sy, 12.0f * sx, 14.0f * sy, 0, 0xFF7995FFu);
    td5_vui_arrow((MP_ROW_VAL_CX + 44.0f) * sx, (y - 1.0f) * sy, 12.0f * sx, 14.0f * sy, 1, 0xFF7995FFu);
}

/* [splitscreen back-confirm] Deferred back action shared by the cop-roles and
 * team-select screens (both step back to the per-mode config screen). */
static void mp_back_to_mode_config_cb(void) {
    td5_plat_input_flush_nav();
    td5_frontend_set_screen(TD5_SCREEN_MP_MODE_CONFIG);
}

/* [round F FA item 2] COP CHASE - ROLES over the net: the HOST assigns each
 * connected player (by net slot and name) COP or SUSPECT. One selector row per
 * player (UP/DOWN to move, LEFT/RIGHT to flip), then OK. Needs at least one of
 * each. The mask goes to mode_config.cop_slot_mask (cop_random off) and reaches
 * every peer in the DXPSTART race config; InitRace checks it against the race
 * roster. Clients never see this screen: they learn their role from the HUD
 * banner at the countdown, as with RANDOM COP. */
static int s_net_role_slots[TD5_NET_MAX_PLAYERS];
static int s_net_role_count;
static int s_net_role_cop[TD5_NET_MAX_PLAYERS];
#define NET_ROLE_Y0  120
#define NET_ROLE_GAP 40

static void net_cop_roles_screen(void) {
    TD5_MpModeConfig *c = &g_td5.mp_mode_config;
    int i, d;
    if (s_inner_state == 0) {
        s_net_role_count = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
            if (td5_net_is_slot_active(i)) s_net_role_slots[s_net_role_count++] = i;
        for (i = 0; i < s_net_role_count; i++) {
            int sl = s_net_role_slots[i];
            s_net_role_cop[i] = (c->cop_slot_mask & (1 << sl)) ? 1 : 0;
        }
        {   /* keep a valid previous pick, else: host = cop, everyone else suspect */
            int cops = 0;
            for (i = 0; i < s_net_role_count; i++) cops += s_net_role_cop[i];
            if (cops == 0 || cops == s_net_role_count)
                for (i = 0; i < s_net_role_count; i++) s_net_role_cop[i] = (i == 0);
        }
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_reset_buttons();
        for (i = 0; i < s_net_role_count; i++) {
            int b = frontend_create_button("", CFG_BX, NET_ROLE_Y0 + i * NET_ROLE_GAP, CFG_BW, CFG_BH);
            if (b >= 0) s_buttons[b].is_selector = 1;
        }
        frontend_create_button(SNK_OkButTxt, 320 - 60, NET_ROLE_Y0 + s_net_role_count * NET_ROLE_GAP + 8, 120, 28);
        s_selected_button = 0;
        s_anim_complete   = 1;
        s_inner_state     = 1;
        TD5_LOG_I(LOG_TAG, "NET cop roles: enter (%d players)", s_net_role_count);
        return;
    }
    if (s_cop_roles_warn_frames > 0) s_cop_roles_warn_frames--;
    if (s_selected_button < 0) s_selected_button = 0;
    if (s_selected_button > s_net_role_count) s_selected_button = s_net_role_count;

    d = frontend_option_delta();
    if (d && s_selected_button < s_net_role_count) {
        s_net_role_cop[s_selected_button] = !s_net_role_cop[s_selected_button];
        frontend_play_sfx(2);
    }
    if (s_input_ready && s_button_index == s_net_role_count) {
        int mask = 0, cop = -1, cops = 0, sus = 0;
        for (i = 0; i < s_net_role_count; i++) {
            int sl = s_net_role_slots[i];
            if (s_net_role_cop[i]) { mask |= 1 << sl; if (cop < 0) cop = sl; cops++; }
            else sus++;
        }
        td5_plat_input_flush_nav();
        if (cops == 0 || sus == 0) {
            s_cop_roles_warn_frames = 150;
            frontend_play_sfx(10);
            TD5_LOG_W(LOG_TAG, "NET cop roles: rejected cops=%d suspects=%d", cops, sus);
            return;
        }
        c->cop_random    = 0;
        c->cop_is_ai     = 0;
        c->cop_slot      = cop;
        c->cop_slot_mask = mask;
        TD5_LOG_I(LOG_TAG, "NET cop roles: cops 0x%X primary %d (cops=%d suspects=%d) -> net lobby",
                  mask, cop, cops, sus);
        td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
        return;
    }
    if (frontend_check_escape()) {
        td5_plat_input_flush_nav();
        td5_frontend_set_screen(TD5_SCREEN_MP_MODE_CONFIG);
    }
}

static void net_cop_roles_render(float sx, float sy) {
    int i;
    fe_race_draw_screen_title(TR("COP CHASE - ROLES"), MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);
    mp_pos_small_centered(320.0f * sx, 82.0f * sy,
                          TR("HOST: LEFT/RIGHT SETS EACH PLAYER COP OR SUSPECT"), 0xFFC0C8D0u, sx, sy);
    for (i = 0; i < s_net_role_count; i++) {
        float y = (float)(NET_ROLE_Y0 + i * NET_ROLE_GAP) + 8.0f;
        const char *nm = td5_net_get_slot_name(s_net_role_slots[i]);
        char nb[48];
        if (nm && nm[0]) snprintf(nb, sizeof nb, "%s", nm);
        else snprintf(nb, sizeof nb, TR("PLAYER %d"), s_net_role_slots[i] + 1);
        if (s_net_role_slots[i] == 0)
            td5_vui_host_badge(108.0f, y + FE_TEXT_CAP_MID - 6.5f, 13.0f, sx, sy);
        td5_vui_text(150.0f * sx, y * sy, nb, mp_slot_color(s_net_role_slots[i]), sx, sy);
        td5_vui_text_centered(MP_ROW_VAL_CX * sx, y * sy,
                              s_net_role_cop[i] ? TR("COP") : TR("SUSPECT"), 0xFFFFFFFFu, sx, sy);
    }
    if (s_cop_roles_warn_frames > 0)
        mp_pos_small_centered(320.0f * sx, 380.0f * sy,
                              TR("NEED AT LEAST ONE COP AND ONE SUSPECT"), 0xFFFF5050u, sx, sy);
}

void Screen_MpCopRoles(void) {
    int p, n = s_num_human_players;
    if (s_mp_net_config) { net_cop_roles_screen(); return; }
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    if (s_inner_state == 0) {
        for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) {
            s_cop_role[p] = (p == 0) ? 1 : 0;   /* default: P1 cop, others suspects */
            s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        }
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_reset_buttons();
        frontend_create_button(SNK_OkButTxt, 320 - 60, 388, 120, 28);
        s_selected_button = 0;
        s_anim_complete   = 1;
        s_inner_state     = 1;
        TD5_LOG_I(LOG_TAG, "MP cop roles: enter (%d players)", n);
        return;
    }
    if (frontend_mp_setup_disconnect_check(n)) return;

    if (s_cop_roles_warn_frames > 0) s_cop_roles_warn_frames--;

    for (p = 0; p < n; p++) {              /* each player toggles their own role */
        uint32_t bits = mp_simul_player_nav(p);
        uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
        s_mp_pane_nav_prev[p] = bits;
        if (edge & 3) { s_cop_role[p] = !s_cop_role[p]; frontend_play_sfx(2); }
    }

    if (s_input_ready && s_button_index >= 0) {   /* host OK -> resolve cops + race */
        /* [MP COP CHASE multi-cop 2026-06-24] Each player's own COP/SUSPECT pick is
         * honoured: build the per-slot cop mask from s_cop_role[] so EVERY player who
         * chose COP is a cop (and gets cop cars + the cop role in-race), not just the
         * first one. cop_slot stays the PRIMARY (lowest) cop for single-value readers. */
        int mask = 0, cop = -1, num_cops = 0, num_suspects = 0;
        for (p = 0; p < n; p++) {
            if (s_cop_role[p]) { mask |= (1 << p); if (cop < 0) cop = p; num_cops++; }
            else               { num_suspects++; }
        }
        /* [COP CHASE ROLES VALIDATION 2026-06-25] A cop chase needs BOTH sides on the
         * grid — refuse to start an all-cop or all-suspect race (which produces a
         * no-op pursuit). Flash a warning + play the reject sfx and STAY on the screen
         * so the players fix their picks, instead of silently forcing slot 0 to cop. */
        if (num_cops == 0 || num_suspects == 0) {
            s_cop_roles_warn_frames = 150;          /* ~2.5s flash */
            frontend_play_sfx(10);                  /* error / disabled tone */
            td5_plat_input_flush_nav();             /* consume the OK press */
            TD5_LOG_W(LOG_TAG, "MP cop roles: rejected cops=%d suspects=%d (need >=1 each)",
                      num_cops, num_suspects);
            return;
        }
        g_td5.mp_mode_config.cop_slot      = cop;
        g_td5.mp_mode_config.cop_slot_mask = mask;
        td5_plat_input_flush_nav();
        TD5_LOG_I(LOG_TAG, "MP cop roles: cops mask=0x%X primary=%d (cops=%d suspects=%d) -> car select",
                  mask, cop, num_cops, num_suspects);
        td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        return;
    }
    if (frontend_check_escape()) {
        /* [splitscreen back-confirm] confirm before stepping back in split-screen. */
        if (!frontend_back_confirm_request(mp_back_to_mode_config_cb))
            mp_back_to_mode_config_cb();
    }
}

void frontend_mp_cop_roles_render(float sx, float sy) {
    int p, n = s_num_human_players;
    if (s_mp_net_config) { net_cop_roles_render(sx, sy); return; }
    float y = 112.0f;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    fe_race_draw_screen_title(TR("COP CHASE - ROLES"), MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);
    mp_pos_small_centered(320.0f * sx, 82.0f * sy,
                          "Each player: LEFT/RIGHT to pick COP or SUSPECT", 0xFFC0C8D0u, sx, sy);
    for (p = 0; p < n; p++) {
        mp_roleselect_row(sx, sy, p, y, s_cop_role[p] ? "COP" : "SUSPECT");
        y += 34.0f;
    }
    /* [COP CHASE ROLES VALIDATION 2026-06-25] Flash the requirement after a rejected
     * (all-cop / all-suspect) OK so the players know why the race didn't start. */
    if (s_cop_roles_warn_frames > 0) {
        mp_pos_small_centered(320.0f * sx, 360.0f * sy,
                              "NEED AT LEAST ONE COP AND ONE SUSPECT", 0xFFFF5050u, sx, sy);
    }
}

/* ========================================================================
 * CHOOSE YOUR TEAM — host-assignable AI opponents (cup team mode)
 * [CUP TEAM SELECT 2026-06-25] Humans pick their own team simultaneously with
 * their own device (unchanged). The HOST can additionally scroll past the human
 * rows to the AI opponents — the cup OPPONENTS count plus, in DEV builds, any
 * "ADD AI PLAYER" bot occupying a human slot — and force-set each one's TEAM and
 * per-opponent SKILL (difficulty). AI slots have no device (mp_simul_player_nav
 * returns 0 for them), so the host cursor is their only controller. The chosen
 * teams are written to the authoritative cup_team_of_slot[] (consumed by
 * td5_game_mp_cup_begin), and the per-opponent difficulty drives the in-race
 * SmartAI per-car skill (td5_ai_smart_race_init reads td5_game_mp_cup_ai_difficulty).
 * ======================================================================== */
#define TEAM_FIELD_TEAM 0
#define TEAM_FIELD_DIFF 1
typedef struct { int slot; int kind; } TeamAiField;
static int s_team_host_cursor = -1;   /* -1 = host on own row; >=0 = AI field index */

/* AI opponent count for this cup race, clamped to the free racer slots. */
static int team_select_ai_count(int humans) {
    int ai = g_td5.mp_mode_config.cup_ai_opponents;
    if (ai < 0) ai = 0;
    if (ai > TD5_MAX_RACER_SLOTS - humans) ai = TD5_MAX_RACER_SLOTS - humans;
    return ai;
}

/* 1 when racer `slot` is host-assignable AI on the team screen. */
static int team_select_slot_is_ai(int slot, int humans, int ai_count) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (slot >= humans && slot < humans + ai_count) return 1;   /* cup AI opponent */
#ifndef TD5RE_RELEASE
    if (slot > 0 && slot < humans && slot < TD5_MAX_HUMAN_PLAYERS &&
        frontend_mp_slot_is_ai(slot))
        return 1;   /* dev "ADD AI PLAYER" bot in a human slot (host stays slot 0) */
#endif
    return 0;
}

/* Authoritative per-racer-slot team. Mirrors the legacy team_of_slot[6] for
 * net-player slots so existing readers stay valid. */
static int team_select_get_team(int slot) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return g_td5.mp_mode_config.cup_team_of_slot[slot];
}
static void team_select_set_team(int slot, int t) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    g_td5.mp_mode_config.cup_team_of_slot[slot] = t;
    if (slot < TD5_NET_MAX_PLAYERS) g_td5.mp_mode_config.team_of_slot[slot] = t;
}

/* Build the ordered host-cursor field list (TEAM then SKILL per AI slot). */
static int team_select_build_fields(TeamAiField *out, int humans, int ai_count) {
    int slot, nf = 0;
    for (slot = 0; slot < TD5_MAX_RACER_SLOTS; slot++) {
        if (!team_select_slot_is_ai(slot, humans, ai_count)) continue;
        out[nf].slot = slot; out[nf].kind = TEAM_FIELD_TEAM; nf++;
        out[nf].slot = slot; out[nf].kind = TEAM_FIELD_DIFF; nf++;
    }
    return nf;
}

/* Seed teams (round-robin) + per-opponent difficulty (inherit global) for every
 * racer slot on screen entry. Human slots carry no per-opponent difficulty. */
static void team_select_seed(int humans, int ai_count, int teams) {
    int slot;
    for (slot = 0; slot < TD5_MAX_RACER_SLOTS; slot++) {
        int is_ai = team_select_slot_is_ai(slot, humans, ai_count);
        int t = team_select_get_team(slot);
        if (t < 0 || t >= teams) team_select_set_team(slot, slot % teams);
        if (is_ai) {
            int d = g_td5.mp_mode_config.cup_ai_difficulty[slot];
            if (d < 0 || d > 2)
                g_td5.mp_mode_config.cup_ai_difficulty[slot] = g_td5.ini.difficulty;
        } else {
            g_td5.mp_mode_config.cup_ai_difficulty[slot] = -1;
        }
    }
}

/* Apply a +/-1 step to the field under the host cursor. */
static void team_select_field_adjust(const TeamAiField *f, int dir, int teams) {
    if (f->kind == TEAM_FIELD_TEAM) {
        int t = ((team_select_get_team(f->slot) + dir) % teams + teams) % teams;
        team_select_set_team(f->slot, t);
    } else {
        int d = g_td5.mp_mode_config.cup_ai_difficulty[f->slot] + dir;
        if (d < 0) d = 0;
        if (d > 2) d = 2;
        g_td5.mp_mode_config.cup_ai_difficulty[f->slot] = d;
    }
}

static const char *team_select_diff_label(int d) {
    return (d <= 0) ? "EASY" : (d == 1) ? "NORMAL" : "HARD";
}

/* One AI-opponent row: name + TEAM + per-opponent SKILL slider (3 segments).
 * Highlights the field under the host cursor.
 * [CUP TEAM ROSTER 2026-07-04] Slider compacted (bx 452->436, narrower segments)
 * and the spelled-out EASY/NORMAL/HARD label shortened to its first letter so the
 * row's right edge clears x=520 -- freeing the TEAM ROSTER box (mp_team_roster_render)
 * anchored at TEAM_ROSTER_BOX_X on the screen's right edge. The slider's filled-
 * segment count still conveys the full tier; the letter is a legend, not the only cue. */
static void mp_team_ai_row(float sx, float sy, int slot, float y, const char *name,
                           int team, int diff, int hl_team, int hl_diff) {
    char tb[16], lb[2];
    int i;
    const float bx = 436.0f, bw = 11.0f, bgap = 2.0f, bh = 11.0f;
    float label_x;
    td5_vui_text(150.0f * sx, y * sy, name, mp_slot_color(slot), sx, sy);
    snprintf(tb, sizeof tb, TR("TEAM %d"), team + 1);
    td5_vui_text_centered(MP_ROW_VAL_CX * sx, y * sy, tb,
                          hl_team ? 0xFFFFE060u : 0xFFFFFFFFu, sx, sy);
    if (hl_team) {
        td5_vui_arrow((MP_ROW_VAL_CX - 52.0f) * sx, (y - 1.0f) * sy, 12.0f * sx, 14.0f * sy, 0, 0xFFFFE060u);
        td5_vui_arrow((MP_ROW_VAL_CX + 44.0f) * sx, (y - 1.0f) * sy, 12.0f * sx, 14.0f * sy, 1, 0xFFFFE060u);
    }
    /* SKILL slider: filled segments = diff+1. */
    for (i = 0; i < 3; i++) {
        uint32_t c = (i <= diff) ? (hl_diff ? 0xFF60FF60u : 0xFF8090A0u)
                                 : 0xFF303840u;
        td5_vui_quad((bx + i * (bw + bgap)) * sx, (y - bh) * sy, bw * sx, bh * sy,
                     c, -1, 0, 0, 1, 1);
    }
    label_x = bx + 3.0f * (bw + bgap) + 6.0f;
    lb[0] = team_select_diff_label(diff)[0]; lb[1] = '\0';
    td5_vui_text(label_x * sx, y * sy, lb, hl_diff ? 0xFFFFE060u : 0xFFC0C8D0u, sx, sy);
    if (hl_diff) {
        td5_vui_arrow((bx - 14.0f) * sx, (y - 1.0f) * sy, 10.0f * sx, 12.0f * sy, 0, 0xFFFFE060u);
        td5_vui_arrow((label_x + 22.0f) * sx, (y - 1.0f) * sy, 10.0f * sx, 12.0f * sy, 1, 0xFFFFE060u);
    }
}

void Screen_MpTeamSelect(void) {
    int p, n = s_num_human_players;
    int teams = g_td5.mp_mode_config.cup_team_count;
    int humans, ai_count, nfields;
    TeamAiField fields[TD5_MAX_RACER_SLOTS * 2];
    if (teams < 2) teams = 2;
    if (teams > 4) teams = 4;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    humans   = n;
    ai_count = team_select_ai_count(humans);

    if (s_inner_state == 0) {
        team_select_seed(humans, ai_count, teams);
        s_team_host_cursor = -1;
        for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++)
            s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_reset_buttons();
        frontend_create_button(SNK_OkButTxt, 320 - 60, 388, 120, 28);
        s_selected_button = 0;
        s_anim_complete   = 1;
        s_inner_state     = 1;
        TD5_LOG_I(LOG_TAG, "MP team select: enter (%d players, %d teams, %d AI)", n, teams, ai_count);
        return;
    }
    if (frontend_mp_setup_disconnect_check(n)) return;

    nfields = team_select_build_fields(fields, humans, ai_count);
    if (s_team_host_cursor >= nfields) s_team_host_cursor = nfields - 1;  /* clamp if roster shrank */

    for (p = 0; p < n && p < TD5_MAX_HUMAN_PLAYERS; p++) {
        uint32_t bits = mp_simul_player_nav(p);
        uint32_t edge = bits & ~s_mp_pane_nav_prev[p];
        s_mp_pane_nav_prev[p] = bits;

        if (p == 0 && nfields > 0) {
            /* Host cursor: UP/DOWN scroll between the host's own row (-1) and the
             * AI fields; when parked on an AI field, LEFT/RIGHT edit it. */
            if (edge & 4) { if (s_team_host_cursor > -1)          { s_team_host_cursor--; frontend_play_sfx(2); } }
            if (edge & 8) { if (s_team_host_cursor < nfields - 1) { s_team_host_cursor++; frontend_play_sfx(2); } }
            if (s_team_host_cursor >= 0) {
                if (edge & 1) { team_select_field_adjust(&fields[s_team_host_cursor], -1, teams); frontend_play_sfx(2); }
                if (edge & 2) { team_select_field_adjust(&fields[s_team_host_cursor], +1, teams); frontend_play_sfx(2); }
                continue;   /* host editing AI -> skip own-team self-pick this frame */
            }
        }

        /* Own-team self-pick (host on its own row + every real human). AI-occupied
         * slots return bits==0 here, so the host cursor is their sole controller. */
        if (p < TD5_NET_MAX_PLAYERS) {
            int t = team_select_get_team(p);
            if (edge & 1) { t = ((t - 1) % teams + teams) % teams; team_select_set_team(p, t); frontend_play_sfx(2); }
            if (edge & 2) { t = (t + 1) % teams;                   team_select_set_team(p, t); frontend_play_sfx(2); }
        }
    }

    if (s_input_ready && s_button_index >= 0) {     /* host OK -> race */
        td5_plat_input_flush_nav();
        TD5_LOG_I(LOG_TAG, "MP team select: confirmed -> car select");
        td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        return;
    }
    if (frontend_check_escape()) {
        /* [splitscreen back-confirm] confirm before stepping back in split-screen. */
        if (!frontend_back_confirm_request(mp_back_to_mode_config_cb))
            mp_back_to_mode_config_cb();
    }
}

/* ------------------------------------------------------------------------
 * [CUP TEAM ROSTER 2026-07-04] Right-side "who's on which team" panel.
 * The per-racer rows (mp_roleselect_row / mp_team_ai_row) each show only their
 * OWN team number -- with several players + AI opponents on screen at once,
 * seeing the full roster of a given team means reading every row. This panel
 * groups every racer slot by team and lists members by profile name (same name
 * resolution the rows already use), so team composition is visible at a glance.
 * TD5RE-only: the CHOOSE YOUR TEAM screen itself has no original-binary
 * counterpart (confirmed 2026-06-25 via string-table search -- see
 * project_mp_cup_team_names_ai_team_difficulty_2026-06-25 memory).
 * ------------------------------------------------------------------------ */
#define TEAM_ROSTER_BOX_X       520.0f   /* left edge; right edge = FE_MP_RIGHT_EDGE (628) */
#define TEAM_ROSTER_BOX_TOP     104.0f
#define TEAM_ROSTER_BOX_BOTTOM  372.0f   /* stays clear of the OK button at y=388 */
#define TEAM_ROSTER_LINE_H_MAX   12.0f
#define TEAM_ROSTER_LINE_H_MIN    9.0f

/* Copy `name` into `out` (>=20 bytes), trimming with a trailing ".." until it
 * fits within max_w design px at the small font. Narrow box + up to 15-char
 * profile names means overflow is the common case, not the edge case. */
static void team_roster_fit_name(const char *name, float max_w, char *out, size_t outsz) {
    size_t n = strlen(name);
    if (n >= outsz) n = outsz - 1;
    memcpy(out, name, n);
    out[n] = '\0';
    if (fe_measure_small_text(out) <= max_w) return;
    while (n > 0) {
        char tmp[24];
        n--;
        out[n] = '\0';
        snprintf(tmp, sizeof tmp, "%s..", out);
        if (fe_measure_small_text(tmp) <= max_w || n == 0) {
            snprintf(out, outsz, "%s", tmp);
            return;
        }
    }
}

static void mp_team_roster_render(float sx, float sy, int humans, int ai_count,
                                  int total, int teams) {
    const float box_x = TEAM_ROSTER_BOX_X, box_r = FE_MP_RIGHT_EDGE;
    const float box_w = box_r - box_x;
    int members[4];
    int slots_by_team[4][TD5_MAX_RACER_SLOTS];
    int k, slot, nlines = 0;

    if (teams < 2) teams = 2;
    if (teams > 4) teams = 4;
    for (k = 0; k < 4; k++) members[k] = 0;

    for (slot = 0; slot < total && slot < TD5_MAX_RACER_SLOTS; slot++) {
        int t = team_select_get_team(slot);
        if (t < 0 || t >= teams) continue;
        if (members[t] < TD5_MAX_RACER_SLOTS) slots_by_team[t][members[t]++] = slot;
    }
    for (k = 0; k < teams; k++)
        if (members[k] > 0) nlines += 1 + members[k];   /* header + one line per member */
    if (nlines < 1) return;   /* nobody assigned yet (screen just entered) -- nothing to show */

    {
        float avail   = (TEAM_ROSTER_BOX_BOTTOM - TEAM_ROSTER_BOX_TOP) - 20.0f;  /* minus "TEAMS" title */
        float line_h  = TEAM_ROSTER_LINE_H_MAX;
        float box_h;
        if (line_h * (float)nlines > avail) line_h = avail / (float)nlines;
        if (line_h < TEAM_ROSTER_LINE_H_MIN) line_h = TEAM_ROSTER_LINE_H_MIN;

        box_h = 20.0f + line_h * (float)nlines + 8.0f;
        if (box_h > TEAM_ROSTER_BOX_BOTTOM - TEAM_ROSTER_BOX_TOP)
            box_h = TEAM_ROSTER_BOX_BOTTOM - TEAM_ROSTER_BOX_TOP;

        {
            static int s_logged_once = 0;
            if (!s_logged_once) {
                s_logged_once = 1;
                TD5_LOG_I(LOG_TAG, "team roster: nlines=%d line_h=%.1f shapes_avail=%d "
                          "box_px=(%.1f,%.1f,%.1f,%.1f) sx=%.3f sy=%.3f",
                          nlines, (double)line_h, td5_vui_shapes_available(),
                          (double)(box_x * sx), (double)(TEAM_ROSTER_BOX_TOP * sy),
                          (double)(box_w * sx), (double)(box_h * sy), (double)sx, (double)sy);
            }
        }

        if (td5_vui_shapes_available()) {
            td5_vui_roundrect(box_x * sx, TEAM_ROSTER_BOX_TOP * sy, box_w * sx, box_h * sy,
                              6.0f * sy, 6.0f * sy, 1.5f * sx, 1.5f * sy,
                              0xFF4A5568u, 0xFF4A5568u, 0xFF4A5568u,
                              0xFF141820u, 0.72f);
        } else {
            td5_vui_quad(box_x * sx, TEAM_ROSTER_BOX_TOP * sy, box_w * sx, box_h * sy,
                         0xB8141820u, -1, 0, 0, 0, 0);
        }

        {
            float y = TEAM_ROSTER_BOX_TOP + 6.0f;
            float text_max_w = box_w - 20.0f;
            fe_draw_small_text((box_x + 8.0f) * sx, y * sy, TR("TEAMS"), 0xFFFFE060u, sx, sy);
            y += 16.0f;

            for (k = 0; k < teams; k++) {
                int i;
                char hdr[16];
                if (members[k] <= 0) continue;
                snprintf(hdr, sizeof hdr, TR("TEAM %d"), k + 1);
                fe_draw_small_text((box_x + 8.0f) * sx, y * sy, hdr, 0xFFC0C8D0u, sx, sy);
                y += line_h;
                for (i = 0; i < members[k]; i++) {
                    int s = slots_by_team[k][i];
                    const char *nm;
                    char pb[16], fit[24];
                    if (team_select_slot_is_ai(s, humans, ai_count)) {
                        nm = (s < TD5_MAX_HUMAN_PLAYERS && s_mp_player_name[s][0])
                             ? s_mp_player_name[s] : frontend_mp_ai_pool_name(s);
                    } else {
                        nm = frontend_human_display_name(s);
                    }
                    if (!nm || !nm[0]) { snprintf(pb, sizeof pb, TR("PLAYER %d"), s + 1); nm = pb; }
                    team_roster_fit_name(nm, text_max_w - 6.0f, fit, sizeof fit);
                    fe_draw_small_text((box_x + 14.0f) * sx, y * sy, fit, mp_slot_color(s), sx, sy);
                    y += line_h;
                }
            }
        }
    }
}

void frontend_mp_team_select_render(float sx, float sy) {
    int slot, n = s_num_human_players;
    int humans, ai_count, total, teams = g_td5.mp_mode_config.cup_team_count;
    int nfields;
    float y = 112.0f, pitch;
    TeamAiField fields[TD5_MAX_RACER_SLOTS * 2];
    if (teams < 2) teams = 2;
    if (teams > 4) teams = 4;
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    humans   = n;
    ai_count = team_select_ai_count(humans);
    total    = humans + ai_count;
    if (total > TD5_MAX_RACER_SLOTS) total = TD5_MAX_RACER_SLOTS;
    pitch    = 34.0f;
    if (total > 0 && pitch * total > 264.0f) pitch = 264.0f / total;
    if (pitch < 18.0f) pitch = 18.0f;

    nfields = team_select_build_fields(fields, humans, ai_count);

    fe_race_draw_screen_title(TR("CHOOSE YOUR TEAM"), MP_TITLE_LEFT_X * sx, MP_TITLE_TOP_Y * sy,
                              MP_TITLE_GOLD, sx, sy);
    mp_pos_small_centered(320.0f * sx, 78.0f * sy,
                          "Each player: LEFT/RIGHT to pick a team", 0xFFC0C8D0u, sx, sy);
    if (nfields > 0)
        mp_pos_small_centered(320.0f * sx, 94.0f * sy,
                              "Host: UP/DOWN select an opponent, LEFT/RIGHT set team & skill",
                              0xFFC0C8D0u, sx, sy);

    for (slot = 0; slot < total; slot++) {
        if (team_select_slot_is_ai(slot, humans, ai_count)) {
            const char *name = (slot < TD5_MAX_HUMAN_PLAYERS && s_mp_player_name[slot][0])
                               ? s_mp_player_name[slot]
                               : frontend_mp_ai_pool_name(slot);
            int team = team_select_get_team(slot);
            int diff = g_td5.mp_mode_config.cup_ai_difficulty[slot];
            int hl_team = (s_team_host_cursor >= 0 &&
                           fields[s_team_host_cursor].slot == slot &&
                           fields[s_team_host_cursor].kind == TEAM_FIELD_TEAM);
            int hl_diff = (s_team_host_cursor >= 0 &&
                           fields[s_team_host_cursor].slot == slot &&
                           fields[s_team_host_cursor].kind == TEAM_FIELD_DIFF);
            if (diff < 0) diff = g_td5.ini.difficulty;
            mp_team_ai_row(sx, sy, slot, y, name, team, diff, hl_team, hl_diff);
        } else {
            char tb[16];
            snprintf(tb, sizeof tb, TR("TEAM %d"), team_select_get_team(slot) + 1);
            mp_roleselect_row(sx, sy, slot, y, tb);
        }
        y += pitch;
    }

    mp_team_roster_render(sx, sy, humans, ai_count, total, teams);
}

/* [#6] Smooth, SUBTLE pulse in [lo,hi] driven off wall-clock `now`.
 *
 * The OLD render (frontend_mp_position_render in td5_frontend.c) used
 *   0.55 + 0.45 * ((now/60) % 16) / 15
 * which is a fast 16-step SAWTOOTH that snaps from 1.0 back to 0.55 every ~960ms
 * and swings a full 0.45 in alpha — that hard reset + wide swing is the
 * "pulsating" the user reported. This is a continuous TRIANGLE wave (no snap)
 * over a ~1.6s period with a gentle amplitude, so a player's own cell breathes
 * just enough to spot it without flickering. No <math.h> dependency. */
static float mp_pos_pulse(uint32_t now, float lo, float hi) {
    uint32_t period = 1600u;                 /* full up+down cycle (ms) */
    uint32_t t = now % period;
    float tri = (t < period / 2u)            /* 0..1 up, then 1..0 down */
                ? (float)t / (float)(period / 2u)
                : 1.0f - (float)(t - period / 2u) / (float)(period / 2u);
    return lo + (hi - lo) * tri;
}

/* [#18b] Standard frontend screen header in the Lunatica title face, drawn for
 * the fe_race screens that own their own render (so the global title-strip path
 * in td5_frontend.c — which is suppressed while s_mp_simul is set — doesn't draw
 * it). Mirrors frontend_draw_screen_title (static in td5_frontend.c) using the
 * PUBLIC title-font API + the public td5_vui_quad textured-glyph primitive; the
 * only cosmetic difference is no faux-italic shear (td5_vui_quad is axis-aligned).
 * Left-aligned with the first letter at left_x, cap tops landing near top_y. */
/* FE_MP_* layout literals: single copy now lives in td5_frontend_internal.h
 * (was a kept-in-sync duplicate of td5_frontend.c's block). */
#define FE_RACE_TITLE_CAP_PX 24.0f    /* design cap height (px at 480-tall reference) */
#define FE_RACE_TITLE_LEFT_X 126.0f   /* design x where the first letter starts (= td5_frontend FE_TITLE_LEFT_X) */
#define FE_RACE_TITLE_TRACK  (-1.5f)  /* extra letter tracking (design px; negative = tighter) */
/* [CHAOS CO-OP 2026-09-29] Condense floor for the _fit variant below; matches
 * fe_fit_text_scale's floor, under which condensed text stops being legible. */
#define FE_RACE_TITLE_MIN_HSCALE 0.55f

/* Shared body. `hscale` is the already-resolved horizontal condense factor;
 * the cap height is NEVER touched, so a condensed title still lines up with
 * every other screen's header band. */
static void fe_race_title_draw_at(const char *text, float left_x, float top_y,
                                  uint32_t color, float sy, float hscale) {
    const float cap_px   = FE_RACE_TITLE_CAP_PX * sy;
    const float baseline = top_y + cap_px;                /* cap tops land near top_y */
    const float trkn     = FE_RACE_TITLE_TRACK * sy * hscale;
    float pen = left_x;
    int i;
    for (i = 0; text[i]; i++) {                            /* pass 1: rasterise into atlas */
        td5_glyph g; td5_titlefont_get(TD5_TOUPPER(text[i]), cap_px, &g);
        (void)g;
    }
    td5_font_flush_uploads();                              /* one GPU upload for new glyphs */
    for (i = 0; text[i]; i++) {                            /* pass 2: draw (cache hits) */
        int ch = TD5_TOUPPER(text[i]);
        td5_glyph g; td5_titlefont_get(ch, cap_px, &g);
        if (g.valid && g.w > 0.0f) {
            float gx = pen + g.xoff * hscale;
            float gy = baseline + g.yoff;                 /* glyph quad top edge */
            td5_vui_quad(gx, gy, g.w * hscale, g.h, color, g.page, g.u0, g.v0, g.u1, g.v1);
        }
        pen += g.advance * hscale + trkn;
    }
}

/* [CHAOS CO-OP 2026-09-29] Laid-out title width in SCREEN px (no trailing
 * tracking). Linear in hscale, so the _fit shrink below is exact in one pass. */
static float fe_race_title_width(const char *text, float sy, float hscale) {
    const float cap_px = FE_RACE_TITLE_CAP_PX * sy;
    const float trkn   = FE_RACE_TITLE_TRACK * sy * hscale;
    float w = 0.0f;
    int i;
    for (i = 0; text[i]; i++) {
        td5_glyph g; td5_titlefont_get(TD5_TOUPPER(text[i]), cap_px, &g);
        w += g.advance * hscale + trkn;
    }
    return (w > 0.0f) ? w - trkn : 0.0f;
}

void fe_race_draw_screen_title(const char *text, float left_x, float top_y,
                               uint32_t color, float sx, float sy) {
    if (!text || !td5_titlefont_ready()) return;
    fe_race_title_draw_at(text, left_x, top_y, color, sy,
                          (sx < sy) ? (sx / sy) : 1.0f);   /* condense like fe_draw_text on narrow windows */
}

/* [CHAOS CO-OP 2026-09-29] As above, but never wider than `max_w_px` SCREEN px.
 * Needed where something else owns the right end of the header band (the CHAOS
 * TEAMS player-count badge): the title's width scales with sy while the canvas
 * scales with sx, so a header that clears at 16:9 can still run off the badge at
 * 4:3 — and a translated header is longer again. Callers pass the measured gap
 * so the guarantee holds at any resolution and in any language. */
void fe_race_draw_screen_title_fit(const char *text, float left_x, float top_y,
                                   uint32_t color, float sx, float sy, float max_w_px) {
    float hscale, w;
    if (!text || !td5_titlefont_ready()) return;
    hscale = (sx < sy) ? (sx / sy) : 1.0f;
    w = fe_race_title_width(text, sy, hscale);
    if (max_w_px > 0.0f && w > max_w_px) {
        hscale *= max_w_px / w;
        if (hscale < FE_RACE_TITLE_MIN_HSCALE) hscale = FE_RACE_TITLE_MIN_HSCALE;
    }
    fe_race_title_draw_at(text, left_x, top_y, color, sy, hscale);
}

/* [#6] Replacement renderer for the "CHOOSE YOUR SCREEN" position picker.
 * Drawn entirely with the public VectorUI primitives (td5_vui_quad / td5_vui_text)
 * so it lives in this file; repoint the TD5_SCREEN_MP_POSITION case in
 * td5_frontend.c from frontend_mp_position_render to this. Differences vs the old
 * renderer: (1) stable subtle pulse (mp_pos_pulse); (2) READY cells lock-tinted +
 * a small lock glyph hint; (3) empty cells show the SELECTED content label
 * (EMPTY/MAP/STANDINGS) not a hard-coded "EMPTY"; (4) footer documents the new
 * CHANGE CAMERA = LAYOUT and FRONT VIEW = empty-cell-content bindings. */
void frontend_mp_position_render2(float sx, float sy) {
    int p, c, n = s_num_human_players;
    int cols = 1, rows = 1, missing = 0;
    uint32_t now = td5_plat_time_ms();
    int ncells, all_ready = 1;
    int owner[TD5_MAX_VIEWPORTS];
    float pulse = mp_pos_pulse(now, 0.78f, 1.0f);   /* subtle: 0.78..1.0 */
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    mp_resolve_layout(n, s_mp_layout_sel, &cols, &rows, &missing);
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    ncells = cols * rows;
    if (ncells > TD5_MAX_VIEWPORTS) ncells = TD5_MAX_VIEWPORTS;

    /* cell -> occupying player (or -1 = empty). */
    for (c = 0; c < TD5_MAX_VIEWPORTS; c++) owner[c] = -1;
    for (p = 0; p < n; p++) {
        int cell = s_mp_player_cell[p];
        if (cell >= 0 && cell < ncells) owner[cell] = p;
        if (!s_mp_player_ready[p]) all_ready = 0;
    }

    /* [R4a 2026-06-19] The full-screen darkening overlay (0xC0 alpha) made this
     * screen read too OPAQUE — removed at user request so the MainMenu art shows
     * through like the other MP setup steps. The per-cell tints + footer band below
     * still provide enough contrast for the grid. */
    /* [#18b] Standard top header (Lunatica face) to match the other menus; fall
     * back to the old plain centred text only if the title font isn't ready. */
    if (td5_titlefont_ready())
        fe_race_draw_screen_title(TR("CHOOSE YOUR SCREEN"), FE_RACE_TITLE_LEFT_X * sx, 17.0f * sy,
                                  0xFFE3D708u, sx, sy);
    else
        td5_vui_text_centered(320.0f * sx, 10.0f * sy, TR("CHOOSE YOUR SCREEN"), 0xFFFFE060u, sx, sy);

    /* Layout grid occupies a centred area below the title, above the footer.
     * [R4 2026-06-19] Drop the grid top to the shared FE_MP_TOP_BAND (85, was 40)
     * so the cells start below the title + the background art's upper decoration
     * line, consistent with every other MP screen. The footer band starts at y420,
     * so shrink the grid height to keep the same ~8px gap above it. */
    {
        /* [layout 2026-06-19] Span the shared horizontal band (clears the art's left
         * black bar, reaches the right edge). gx is the band's left margin; gw==usable
         * width feeds the capped row helper. NOTE: unlike the profile/car-select
         * screens, THIS screen owns a fixed footer band at y420, so the grid bottom
         * stays at ~412 (8px gap above the footer) rather than FE_MP_BOTTOM_BAND. */
        const float gx = FE_MP_LEFT_MARGIN, gy = FE_MP_TOP_BAND, gw = FE_MP_USABLE_W;
        const float gh = 412.0f - FE_MP_TOP_BAND;
        /* [#3] Cap cell WIDTH at the 3x3-equivalent (gw/3) and centre the row in
         * the gw band so 1-2 cells don't stretch edge to edge. */
        float cw, ch = gh / (float)rows, row_x0 = 0.0f;
        mp_panel_capped(gw, cols, &cw, &row_x0);
        for (c = 0; c < ncells; c++) {
            int col = c % cols, row = c / cols;
            float px = gx + row_x0 + (float)col * cw, py = gy + (float)row * ch;
            float ccx = px + cw * 0.5f;
            int occ = owner[c];
            uint32_t rgb = (occ >= 0) ? ((uint32_t)s_mp_player_accent[occ] & 0x00FFFFFFu) : 0x303040u;
            int ready = (occ >= 0) && s_mp_player_ready[occ];
            char buf[40];

            /* cell fill (faint tint of the owner's colour; ready = slightly stronger). */
            td5_vui_quad((px + 3) * sx, (py + 3) * sy, (cw - 6) * sx, (ch - 6) * sy,
                         (occ >= 0) ? (rgb | (ready ? 0x60000000u : 0x40000000u)) : 0x40181820u,
                         -1, 0, 0, 1, 1);

            /* border: owned cells breathe gently (subtle pulse); READY cells are
             * SOLID + thicker (locked, no pulse); empty cells are a thin steady line. */
            {
                float bt = (occ >= 0) ? (ready ? 3.5f : 3.0f) : 1.5f;
                uint32_t a;
                if (occ < 0)        a = 0x80000000u;
                else if (ready)     a = 0xFF000000u;                 /* locked: full, steady */
                else                a = (uint32_t)(0x60 + (int)(0x9F * pulse)) << 24;
                uint32_t bc = (rgb | a);
                td5_vui_quad((px + 3) * sx, (py + 3) * sy, (cw - 6) * sx, bt * sy, bc, -1, 0, 0, 1, 1);
                td5_vui_quad((px + 3) * sx, (py + ch - 3 - bt) * sy, (cw - 6) * sx, bt * sy, bc, -1, 0, 0, 1, 1);
                td5_vui_quad((px + 3) * sx, (py + 3) * sy, bt * sx, (ch - 6) * sy, bc, -1, 0, 0, 1, 1);
                td5_vui_quad((px + cw - 3 - bt) * sx, (py + 3) * sy, bt * sx, (ch - 6) * sy, bc, -1, 0, 0, 1, 1);
            }

            /* big cell number (1-based) so players can call out "I'm on 3". */
            snprintf(buf, sizeof buf, "%d", c + 1);
            td5_vui_text_centered(ccx * sx, (py + ch * 0.30f) * sy, buf,
                                  (occ >= 0) ? 0xFFFFFFFFu : 0xFF707080u, sx, sy);

            if (occ >= 0) {
                /* [MP HOST INDICATOR 2026-06-28] Slot 0 is the host — drop the
                 * gold HOST pill badge into the top-left corner of its cell (clear
                 * of the centred cell number + name) so the host's chosen screen is
                 * obvious on the CHOOSE YOUR SCREEN picker too. */
                if (occ == 0)
                    td5_vui_host_badge(px + 6.0f, py + 6.0f, 13.0f, sx, sy);
                if (s_mp_player_name[occ][0]) snprintf(buf, sizeof buf, "%s", s_mp_player_name[occ]);
                else                          snprintf(buf, sizeof buf, TR("PLAYER %d"), occ + 1);
                mp_pos_small_centered(ccx * sx, (py + ch * 0.30f + 26.0f) * sy, buf,
                                        rgb | 0xFF000000u, sx, sy);
                mp_pos_small_centered(ccx * sx, (py + ch * 0.30f + 40.0f) * sy,
                                        ready ? "READY (LOCKED)" : "MOVE: D-PAD",
                                        ready ? 0xFF40FF40u : 0xFFB0B0B0u, sx, sy);
            } else {
                /* [#6] empty cell shows the SELECTED content (SELECT cycles it). */
                int cidx = s_mp_missing_content[0];
                if (cidx < 0 || cidx >= MP_MISSING_CONTENT_COUNT) cidx = 0;
                mp_pos_small_centered(ccx * sx, (py + ch * 0.30f + 26.0f) * sy,
                                        k_mp_missing_content[cidx], 0xFF8088A0u, sx, sy);
                mp_pos_small_centered(ccx * sx, (py + ch * 0.30f + 40.0f) * sy,
                                        "SELECT: CHANGE", 0xFF707080u, sx, sy);
            }
        }
    }

    /* Footer: controls + layout/content state + all-ready hint. */
    td5_vui_quad(0.0f, 420.0f * sy, 640.0f * sx, 60.0f * sy, 0xB0080810u, -1, 0, 0, 1, 1);
    {
        int lcnt = 1;
        const MpSplitLayout *opts = mp_split_layouts(n, &lcnt);
        char lbuf[80];
        const char *lname = (opts && s_mp_layout_sel >= 0 && s_mp_layout_sel < lcnt)
                            ? opts[s_mp_layout_sel].label : "SINGLE";
        /* [R4b 2026-06-19] ONE clean WHITE instructions line — the layout hint is
         * folded into it and the separate YELLOWISH "LAYOUT [..]" line that
         * overlapped it is removed. [select-vs-x 2026-06-24] X alone now cycles the
         * split LAYOUT (SELECT moved to the empty-cell content line below); the
         * current layout name is shown inline. */
        if (lcnt > 1)
            snprintf(lbuf, sizeof lbuf,
                     TR("D-PAD: MOVE   A: READY   B: BACK   X: LAYOUT [%s]"), lname);
        else
            snprintf(lbuf, sizeof lbuf,
                     TR("D-PAD: MOVE   A: READY   B: BACK   LAYOUT: %s"), lname);
        td5_vui_text_centered(320.0f * sx, 422.0f * sy, lbuf, 0xFFFFFFFFu, sx, sy);
        if (missing > 0) {
            int cidx = s_mp_missing_content[0];
            if (cidx < 0 || cidx >= MP_MISSING_CONTENT_COUNT) cidx = 0;
            snprintf(lbuf, sizeof lbuf, TR("SELECT: EMPTY-CELL CONTENT [%s]"),
                     k_mp_missing_content[cidx]);
            mp_pos_small_centered(320.0f * sx, 454.0f * sy, lbuf, 0xFF90C0FFu, sx, sy);
        } else if (all_ready) {
            mp_pos_small_centered(320.0f * sx, 454.0f * sy, "ALL READY - STARTING CARS...",
                                    0xFF80FF80u, sx, sy);
        }
        if (missing > 0 && all_ready)
            mp_pos_small_centered(320.0f * sx, 466.0f * sy, "ALL READY - STARTING CARS...",
                                    0xFF80FF80u, sx, sy);
    }
}

/* [disconnect-modal 2026-06-21] ============================================
 * Controller-disconnect handling for the MP simultaneous-setup flow.
 *
 * The 1999 game had no hot-plug handling, and the port only modaled a dropped
 * pad IN-RACE (td5_game_update_device_disconnect + the per-viewport HUD modal).
 * A pad yanked DURING setup just went dead — its panes stopped responding and
 * the lobby roster showed a bare "?". This mirrors the in-race treatment across
 * ALL THREE simultaneous-setup steps (name/colour, CHOOSE YOUR SCREEN picker,
 * car-select grid): freeze input + show a "RECONNECT TO CONTINUE" modal, and
 * auto-resume the instant the pad returns (td5_plat_input_device_is_lost clears
 * its latch on the next good read). ESC while frozen aborts the whole flow back
 * to the lobby so a pad that can't be replugged never hard-traps the menu.
 *
 * s_mp_disc_mask: bit p set => joined player p's pad is currently lost. Each
 * setup screen's update calls frontend_mp_setup_disconnect_check(n) at the very
 * top; a non-zero return means "frozen", so the caller returns immediately. The
 * shared overlay frontend_mp_setup_disconnect_render is drawn on top by the
 * td5_frontend.c render dispatch for those screens. */
static uint32_t s_mp_disc_mask = 0;
#ifndef TD5RE_RELEASE
static int s_mp_disc_sim = 0;          /* F9 dev toggle: simulate all joystick pads lost */
static int s_mp_disc_sim_prev_f9 = 0;
#endif

int frontend_mp_setup_disconnect_check(int n) {
    uint32_t mask = 0;
    int p;
    if (n < 1) n = 1;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

#ifndef TD5RE_RELEASE
    /* F9 rising edge toggles a simulated disconnect of every joystick player, so
     * the modal can be exercised without physically unplugging a controller. */
    {
        int f9 = td5_plat_input_key_pressed(0x43);
        if (f9 && !s_mp_disc_sim_prev_f9) s_mp_disc_sim = !s_mp_disc_sim;
        s_mp_disc_sim_prev_f9 = f9;
    }
#endif

    for (p = 0; p < n; p++) {
        int dev = s_mp_join_device[p];
        if (dev <= 0) continue;                  /* keyboard (dev 0) never disconnects */
        if (td5_plat_input_device_is_lost(dev)
#ifndef TD5RE_RELEASE
            || s_mp_disc_sim
#endif
           )
            mask |= (1u << p);
    }

    if (mask && !s_mp_disc_mask) {
        frontend_play_sfx(10);                   /* alert cue (same as a blocked move) */
        TD5_LOG_W(LOG_TAG, "MP setup: controller disconnect (player mask=0x%X) -> freeze", mask);
    } else if (!mask && s_mp_disc_mask) {
        TD5_LOG_I(LOG_TAG, "MP setup: controller reconnected -> resume");
    }
    s_mp_disc_mask = mask;

    if (!mask) return 0;

    /* Frozen. Keep every pad's edge tracker fresh so a button HELD across the
     * reconnect isn't read as a fresh press on resume (mirrors the slide-in
     * anim's tracker refresh). ESC = abort the whole MP flow to the lobby. */
    for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++)
        s_mp_pane_nav_prev[p] = mp_simul_player_nav(p);
    if (frontend_check_escape()) {
        TD5_LOG_W(LOG_TAG, "MP setup: ESC during disconnect -> abort to lobby");
        s_mp_disc_mask = 0;
#ifndef TD5RE_RELEASE
        s_mp_disc_sim = 0;
#endif
        mp_simul_back_to_lobby(n);
    }
    return 1;
}

void frontend_mp_setup_disconnect_render(float sx, float sy) {
    int p, n = s_num_human_players;
    float cy = 252.0f;
    char buf[64];
    if (!s_mp_disc_mask) return;
    if (n < 1) n = 1;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;

    /* Dim the whole 640x480 virtual canvas, then the centred reconnect message
     * + one accent-coloured "PLUG IN PLAYER n" line per affected player. */
    td5_vui_quad(0.0f, 0.0f, 640.0f * sx, 480.0f * sy, 0xB8000000u, -1, 0, 0, 1, 1);
    td5_vui_text_centered(320.0f * sx, 200.0f * sy, TR("CONTROLLER DISCONNECTED"), 0xFFFF5050u, sx, sy);
    td5_vui_text_centered(320.0f * sx, 224.0f * sy, TR("RECONNECT TO CONTINUE"),   0xFFFFFFFFu, sx, sy);
    for (p = 0; p < n; p++) {
        uint32_t rgb;
        if (!(s_mp_disc_mask & (1u << p))) continue;
        rgb = (uint32_t)s_mp_player_accent[p] & 0x00FFFFFFu;
        if (!rgb) rgb = 0xC0C0C0u;
        if (s_mp_player_name[p][0])
            snprintf(buf, sizeof buf, TR("%s - PLUG IN PLAYER %d"), s_mp_player_name[p], p + 1);
        else
            snprintf(buf, sizeof buf, TR("PLUG IN PLAYER %d"), p + 1);
        mp_pos_small_centered(320.0f * sx, cy * sy, buf, rgb | 0xFF000000u, sx, sy);
        cy += 16.0f;
    }
    mp_pos_small_centered(320.0f * sx, (cy + 6.0f) * sy, "(ESC = back to lobby)", 0xFF909090u, sx, sy);
}

/* [#11] Profile-management overlay for the MP name/colour step. Drawn ON TOP of
 * frontend_mp_setup_render (which owns the NAME/COLOUR/OK pane); td5_frontend.c
 * must call this right after it (already wired). Two parts per pane:
 *   (a) idle: the "PROFILE" button drawn BETWEEN COLOUR and OK ([#3]; slot 2 of a
 *       4-slot band, highlighted when the player's nav cursor is on MP_SET_PROFILE);
 *   (b) sub==3: a centred panel over the pane with the SAVE/LOAD/DELETE action
 *       row + the scrollable profile list (in-use entries greyed).
 * PLUS [#4]: the "LEAVE? Y/N" confirm overlay, drawn for ALL knob states (it sits
 * before the TD5RE_PROFILES early-return). Inert per-part when its knob is off. */

/* [#2 2026-06-15] The idle PROFILE chip used to draw a dark steel interior fill +
 * faint half-alpha rim when unfocused, so it READ AS DISABLED next to its enabled
 * NAME/COLOUR/OK siblings (which draw a transparent interior + full-opacity accent
 * rim, accent fill when focused). When on, the unfocused PROFILE chip drops the
 * interior fill and uses a full-opacity accent rim, matching the siblings. Knob
 * TD5RE_MP_PROFILE_BTN_STYLE (default on; "0" restores the old steel/faint look). */
static int mp_profile_btn_style_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_PROFILE_BTN_STYLE");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "MP profile button style (#2) %s (TD5RE_MP_PROFILE_BTN_STYLE=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

/* [#7 2026-06-16] Vertically centre the "LEAVE SETUP?" confirm-modal text within
 * its box rect. The title + the two sub-lines were anchored with hard-coded top
 * offsets (+12/+36/+50) that left the block sitting high in the 70px box; when ON
 * the block is centred. Knob TD5RE_LEAVE_MODAL_CENTER (default on; "0" restores
 * the old fixed offsets). */
static int leave_modal_center_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_LEAVE_MODAL_CENTER");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "LEAVE-SETUP modal text centring (#7) %s (TD5RE_LEAVE_MODAL_CENTER=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

void frontend_mp_setup_profile_render(float sx, float sy) {
    int p, n = s_num_human_players;
    int cols = 1, rows = 1, missing = 0;

    /* [#4] LEAVE? Y/N — independent of TD5RE_PROFILES; only needs the name/colour
     * step active and the prompt armed by frontend_mp_setup_update. */
    if (s_mp_simul && s_mp_phase == 0 && s_inner_state == 0x21 && s_mp_setup_confirm_back) {
        float bw = 240.0f, bh = 70.0f;
        float bx = 320.0f - bw * 0.5f, by = 200.0f;
        td5_vui_quad(0.0f, 0.0f, 640.0f * sx, 480.0f * sy, 0xA0000000u, -1, 0, 0, 1, 1); /* dim all */
        td5_vui_quad(bx * sx, by * sy, bw * sx, bh * sy, 0xF0101820u, -1, 0, 0, 1, 1);
        {
            float t = 2.0f; uint32_t bc = 0xFFFFCC33u;
            td5_vui_quad(bx * sx, by * sy, bw * sx, t * sy, bc, -1, 0, 0, 1, 1);
            td5_vui_quad(bx * sx, (by + bh - t) * sy, bw * sx, t * sy, bc, -1, 0, 0, 1, 1);
            td5_vui_quad(bx * sx, by * sy, t * sx, bh * sy, bc, -1, 0, 0, 1, 1);
            td5_vui_quad((bx + bw - t) * sx, by * sy, t * sx, bh * sy, bc, -1, 0, 0, 1, 1);
        }
        /* [#7] Vertically centre the title + the two sub-lines within the box.
         * Glyph CAP heights: the main (title) font and the small font; the gaps
         * between the three baselines preserve the original visual rhythm
         * (title, then sub, then options). The whole stack is offset so it sits
         * centred in the bh-tall box (was hard-anchored near the top at +12). */
        if (leave_modal_center_on()) {
            const float title_cap = 14.0f;       /* main-font cap (title) */
            const float small_cap = 9.0f;        /* small-font cap (sub-lines) */
            const float gap_title = 10.0f;       /* title cap bottom -> sub top */
            const float gap_sub   = 5.0f;        /* sub cap bottom  -> options top */
            float block_h = title_cap + gap_title + small_cap + gap_sub + small_cap;
            float ty0 = by + (bh - block_h) * 0.5f;            /* title top */
            float ty1 = ty0 + title_cap + gap_title;           /* sub top   */
            float ty2 = ty1 + small_cap + gap_sub;             /* options top */
            td5_vui_text_centered(320.0f * sx, ty0 * sy, TR("LEAVE SETUP?"), 0xFFFFE060u, sx, sy);
            mp_pos_small_centered(320.0f * sx, ty1 * sy,
                                  "LOSES EVERYONE'S NAMES + COLOURS", 0xFFB0B0B0u, sx, sy);
            mp_pos_small_centered(320.0f * sx, ty2 * sy,
                                  "A = YES, LEAVE     B = NO, STAY", 0xFFFFFFFFu, sx, sy);
        } else {
            td5_vui_text_centered(320.0f * sx, (by + 12.0f) * sy, TR("LEAVE SETUP?"), 0xFFFFE060u, sx, sy);
            mp_pos_small_centered(320.0f * sx, (by + 36.0f) * sy,
                                  "LOSES EVERYONE'S NAMES + COLOURS", 0xFFB0B0B0u, sx, sy);
            mp_pos_small_centered(320.0f * sx, (by + 50.0f) * sy,
                                  "A = YES, LEAVE     B = NO, STAY", 0xFFFFFFFFu, sx, sy);
        }
        return;   /* the prompt is modal; don't draw the chips/panels underneath */
    }

    if (!mp_profiles_enabled()) return;
    if (!s_mp_simul || s_mp_phase != 0) return;          /* only the name/colour step */
    if (s_inner_state != 0x21) return;                   /* skip during slide-in */
    if (n < 2) n = 2;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    mp_resolve_layout(n, s_mp_layout_sel, &cols, &rows, &missing);
    (void)missing;
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;

    {
        /* [#3] Cap pane WIDTH at the 3x3-equivalent (640/3) and centre the row so
         * 1-2 panes don't render edge to edge. MUST match the (capped) setup panes
         * in td5_frontend.c so this overlay's PROFILE chip + panel sit on top of
         * them — see mp_panel_capped's SCOPE NOTE and the REPORT.
         * [R1 2026-06-19] Mirror frontend_mp_setup_render's top title band so the
         * PROFILE chip/panel track the panes that were pushed below the title.
         * [R3-2 2026-06-19] Mirror the SHORTER pane band so the PROFILE chip stays
         * glued to the (now shorter, mid-screen) setup panes — these two constants
         * MUST equal frontend_mp_setup_render's.
         * [R4 2026-06-19] Both bands now come from the shared FE_MP_TOP_BAND (85) /
         * FE_MP_BOTTOM_BAND (44) — same literals as td5_frontend.c. */
        const float mp_title_band  = FE_MP_TOP_BAND;
        const float mp_bottom_band = FE_MP_BOTTOM_BAND;
        float pane_w, row_x0 = 0.0f;
        float pane_h = (480.0f - mp_title_band - mp_bottom_band) / (float)rows;
        /* [layout 2026-06-19] Lay panes across the shared usable band (offset by the
         * left margin) so the PROFILE chip tracks frontend_mp_setup_render's widened
         * panes. mp_panel_capped returns a band-relative row_x0 (centred in
         * FE_MP_USABLE_W); add FE_MP_LEFT_MARGIN to land it in the band. */
        mp_panel_capped(FE_MP_USABLE_W, cols, &pane_w, &row_x0);
        row_x0 += FE_MP_LEFT_MARGIN;
        for (p = 0; p < n; p++) {
            int col = p % cols, row = p / cols;
            float px = row_x0 + (float)col * pane_w, py = mp_title_band + (float)row * pane_h;
            float cx = px + pane_w * 0.5f;
            uint32_t rgb = (uint32_t)s_mp_player_accent[p] & 0x00FFFFFFu;
            int sub = s_mp_setup_sub[p];

            /* (a) [#3] idle PROFILE button — placed in the SAME band the companion
             * td5_frontend.c band draws (NAME=0, COLOUR=1, PROFILE=2, AUTO/MANUAL=3,
             * ASSIST=4, OK=5), so PROFILE sits visually between COLOUR and the
             * transmission row. Geometry MUST match frontend_mp_setup_render's idle
             * band: with the slide-in done (rise=0) ay=py+22, bsy=ay+4,
             * room=(py+pane_h-12)-bsy, bh=room/6-3 (clamp 12..26); slot i top =
             * bsy + i*(bh+3). We draw slot 2. (Overlay only runs with profiles on,
             * where the band is 6 slots — see frontend_mp_setup_render.) */
            if (!s_mp_player_ready[p] && sub == 0) {
                float ay  = py + 22.0f;
                float bsy = ay + 4.0f;
                float room = (py + pane_h - 12.0f) - bsy;
                /* [SELECTABLE HORNS] 7 slots now: NAME/COLOUR/PROFILE/TRANS/
                 * ASSIST/HORN/OK. This divisor MUST equal the `slots` count in
                 * frontend_mp_setup_render's band or the PROFILE chip drifts off
                 * the row it is supposed to sit on. */
                float bh = room / 7.0f - 3.0f;
                float bx = px + 8.0f, bw = pane_w - 16.0f;
                float yy;
                int focus = (s_mp_setup_btn[p] == MP_SET_PROFILE);
                if (bh < 12.0f) bh = 12.0f;
                if (bh > 26.0f) bh = 26.0f;
                yy = bsy + 2.0f * (bh + 3.0f);       /* slot index 2 (between COLOUR and OK) */
                if (mp_profile_btn_style_enabled()) {
                    /* [2026-06-28] Draw PROFILE with the EXACT siblings' drawer
                     * (mp_simul_draw_btn, now exposed via td5_frontend_internal.h)
                     * so it matches NAME/COLOUR/AUTO-MANUAL/ASSIST/OK pixel-for-
                     * pixel — the old mp_profile_chip_draw replica had drifted
                     * (missing the height-scaled frame + fit-scaled label). */
                    mp_simul_draw_btn(bx, yy, bw, bh, TR("PROFILE"), focus,
                                      rgb | 0xFF000000u, 0, NULL, -1, sx, sy);
                } else {
                    /* [#6 disabled] legacy steel/amber inline look. */
                    td5_vui_quad(bx * sx, yy * sy, bw * sx, bh * sy,
                                 focus ? (rgb | 0xC0000000u) : 0x70202838u, -1, 0, 0, 1, 1);
                    {
                        float t = 2.0f;
                        uint32_t bc = focus ? 0xFFFFCC33u : 0xA05A6680u;
                        td5_vui_quad(bx * sx, yy * sy, bw * sx, t * sy, bc, -1, 0, 0, 1, 1);
                        td5_vui_quad(bx * sx, (yy + bh - t) * sy, bw * sx, t * sy, bc, -1, 0, 0, 1, 1);
                        td5_vui_quad(bx * sx, yy * sy, t * sx, bh * sy, bc, -1, 0, 0, 1, 1);
                        td5_vui_quad((bx + bw - t) * sx, yy * sy, t * sx, bh * sy, bc, -1, 0, 0, 1, 1);
                    }
                    mp_pos_small_centered(cx * sx, (yy + (bh - 9.0f) * 0.5f) * sy,
                                          TR("PROFILE"), 0xFFFFFFFFu, sx, sy);
                }
            }

            /* (b) open profile panel. */
            /* [SELECTABLE HORNS] (a2) three-tab horn picker. Same panel frame,
             * header and list geometry as the PROFILE panel below, so the two
             * overlays read as the same widget with different contents. The
             * tab strip reuses the action-row look (highlighted segment). */
            if (sub == 4) {
                static const char *const k_horn_tabs[TD5_HORN_CAT_COUNT] = {
                    "TD5", "TD6", "MEMES"
                };
                float panx = px + 6.0f, pany = py + 22.0f;
                float panw = pane_w - 12.0f, panh = pane_h - 28.0f;
                int tab = s_mp_horn_tab[p];
                int cnt, i, max_rows, start, list_top;

                if (tab < 0 || tab >= TD5_HORN_CAT_COUNT) tab = 0;
                cnt = td5_horns_count((TD5_HornCat)tab);

                td5_vui_quad(panx * sx, pany * sy, panw * sx, panh * sy, 0xE00C0C16u, -1, 0, 0, 1, 1);
                td5_vui_quad(panx * sx, pany * sy, panw * sx, 2.0f * sy, rgb | 0xFF000000u, -1, 0, 0, 1, 1);
                mp_pos_small_centered(cx * sx, (pany + 3.0f) * sy, TR("HORN"), 0xFFFFE060u, sx, sy);

                /* tab strip: TD5 / TD6 / MEMES */
                {
                    float ar_y = pany + 16.0f;
                    float seg  = panw / (float)TD5_HORN_CAT_COUNT;
                    int a;
                    for (a = 0; a < TD5_HORN_CAT_COUNT; a++) {
                        float axp = panx + seg * (float)a;
                        int on = (tab == a);
                        td5_vui_quad((axp + 1) * sx, ar_y * sy, (seg - 2) * sx, 13.0f * sy,
                                     on ? 0xD0FFCC33u : 0x60303848u, -1, 0, 0, 1, 1);
                        mp_pos_small_centered((axp + seg * 0.5f) * sx, (ar_y + 2.0f) * sy,
                                              td5_tr(k_horn_tabs[a]),
                                              on ? 0xFF101010u : 0xFFD0D0D0u, sx, sy);
                    }
                }

                list_top = (int)(pany + 33.0f);
                max_rows = (int)((panh - 33.0f - 10.0f) / 11.0f);
                if (max_rows < 1) max_rows = 1;

                if (cnt <= 0) {
                    /* An empty MEMES tab is the normal first-run state, so say
                     * where the files go instead of just "none". */
                    mp_pos_small_centered(cx * sx, (float)list_top * sy,
                                          (tab == TD5_HORN_CAT_MEME)
                                              ? TR("DROP .WAV IN horns/memes")
                                              : TR("NONE"),
                                          0xFF909090u, sx, sy);
                } else {
                    start = 0;
                    if (s_mp_horn_sel[p] >= max_rows) start = s_mp_horn_sel[p] - max_rows + 1;
                    for (i = 0; i < max_rows && (start + i) < cnt; i++) {
                        const TD5_HornEntry *h = td5_horns_get((TD5_HornCat)tab, start + i);
                        float ry = (float)list_top + (float)i * 11.0f;
                        int on  = ((start + i) == s_mp_horn_sel[p]);
                        int cur = (h && strcmp(h->id, s_mp_player_horn[p]) == 0);
                        char row[48];
                        if (!h) continue;
                        if (on) {
                            td5_vui_quad((panx + 2.0f) * sx, (ry - 1.0f) * sy,
                                         (panw - 4.0f) * sx, 11.0f * sy,
                                         0x80FFCC33u, -1, 0, 0, 1, 1);
                        }
                        /* Leading mark on the player's CURRENT horn, so the
                         * committed choice stays visible while the cursor is
                         * somewhere else in the list. */
                        /* Catalogue labels are English keys; meme labels come
                         * from user filenames and simply pass through. */
                        snprintf(row, sizeof row, "%s%s", cur ? "* " : "  ",
                                 td5_tr(h->label));
                        mp_pos_small_centered(cx * sx, ry * sy, row,
                                              on ? 0xFF101010u : (cur ? 0xFFFFE060u : 0xFFD0D0D0u),
                                              sx, sy);
                    }
                }

                mp_pos_small_centered(cx * sx, (pany + panh - 10.0f) * sy,
                                      TR("A=PICK  X=DEFAULT  B=BACK"), 0xFFFFE060u, sx, sy);
            }

            if (sub == 3) {
                float panx = px + 6.0f, pany = py + 22.0f;
                float panw = pane_w - 12.0f, panh = pane_h - 28.0f;
                int cnt = td5_save_profile_count();
                int i, max_rows, list_top;
                char buf[48];
                /* dim the pane + panel frame */
                td5_vui_quad(panx * sx, pany * sy, panw * sx, panh * sy, 0xE00C0C16u, -1, 0, 0, 1, 1);
                td5_vui_quad(panx * sx, pany * sy, panw * sx, 2.0f * sy, rgb | 0xFF000000u, -1, 0, 0, 1, 1);

                /* [#delete-pick 2026-09-29] While a delete target is being
                 * picked the header names the action (red) instead of the
                 * generic gold "PROFILE", so it is obvious that A on a row
                 * DELETES it rather than loading it. */
                if (s_mp_prof_del_pick[p])
                    mp_pos_small_centered(cx * sx, (pany + 3.0f) * sy,
                                          TR("SELECT PROFILE TO DELETE"), 0xFFFF8080u, sx, sy);
                else
                    mp_pos_small_centered(cx * sx, (pany + 3.0f) * sy, TR("PROFILE"), 0xFFFFE060u, sx, sy);

                /* action row: LOAD / DELETE ([PROFILE SAVE-ON-OK 2026-10-01] SAVE
                 * removed — OK on the pane persists the identity). Two segments
                 * now, laid out from MP_PROF_ACT_COUNT so the row re-flows. */
                {
                    static const char *acts[MP_PROF_ACT_COUNT] = { "LOAD", "DELETE" };
                    /* [I18N] translated at the draw below via td5_tr(acts[..]) */
                    float ar_y = pany + 16.0f;
                    float seg = panw / (float)MP_PROF_ACT_COUNT;
                    int a;
                    for (a = 0; a < MP_PROF_ACT_COUNT; a++) {
                        float axp = panx + seg * (float)a;
                        int on = (s_mp_prof_focus[p] == 0 && s_mp_prof_act[p] == a);
                        /* [#delete-pick] In pick mode focus is on the LIST, so no
                         * action would light up — keep DELETE lit in red to show
                         * which action the list press will perform. */
                        int arm = (s_mp_prof_del_pick[p] && a == MP_PROF_ACT_DELETE);
                        td5_vui_quad((axp + 1) * sx, ar_y * sy, (seg - 2) * sx, 13.0f * sy,
                                     arm ? 0xD0FF5050u : (on ? 0xD0FFCC33u : 0x60303848u),
                                     -1, 0, 0, 1, 1);
                        mp_pos_small_centered((axp + seg * 0.5f) * sx, (ar_y + 2.0f) * sy,
                                              td5_tr(acts[a]),
                                              (on || arm) ? 0xFF101010u : 0xFFD0D0D0u, sx, sy);
                    }
                }

                /* profile list (greyed if already loaded this session). */
                list_top = (int)(pany + 33.0f);
                max_rows = (int)((panh - 33.0f - 10.0f) / 11.0f);
                if (max_rows < 1) max_rows = 1;
                if (cnt == 0) {
                    mp_pos_small_centered(cx * sx, (float)list_top * sy + 6.0f * sy,
                                          "(NO SAVED PROFILES)", 0xFF808890u, sx, sy);
                } else {
                    int start = 0;
                    if (s_mp_prof_sel[p] >= max_rows) start = s_mp_prof_sel[p] - max_rows + 1;
                    for (i = 0; i < max_rows && (start + i) < cnt; i++) {
                        TD5_Profile pr;
                        int idx = start + i;
                        float ry = (float)list_top + (float)i * 11.0f;
                        int sel = (s_mp_prof_focus[p] == 1 && s_mp_prof_sel[p] == idx);
                        int loaded;
                        if (!td5_save_profile_get(idx, &pr)) continue;
                        /* [#11] "in use" = held by ANOTHER player (mirrors the LOAD
                         * gate): this player's OWN held profile stays selectable, so
                         * a release elsewhere ungreys it immediately. */
                        loaded = mp_prof_name_in_use_ex(pr.name, p);
                        if (sel)
                            /* [#delete-pick] red row highlight while picking a
                             * delete target; the normal steel-blue otherwise. */
                            td5_vui_quad((panx + 2) * sx, ry * sy, (panw - 4) * sx, 10.0f * sy,
                                         s_mp_prof_del_pick[p] ? 0xA0702028u : 0x90303848u,
                                         -1, 0, 0, 1, 1);
                        /* name + a small swatch of the profile's accent. */
                        snprintf(buf, sizeof buf, "%s%s", pr.name, loaded ? " (IN USE)" : "");
                        fe_draw_small_text((panx + 14) * sx, ry * sy, buf,
                                           loaded ? 0xFF606870u : (sel ? 0xFFFFFFFFu : 0xFFC8C8C8u),
                                           sx, sy);
                        td5_vui_quad((panx + 3) * sx, (ry + 1.0f) * sy, 8.0f * sx, 8.0f * sy,
                                     ((uint32_t)pr.accent & 0x00FFFFFFu) | 0xFF000000u, -1, 0, 0, 1, 1);
                    }
                }

                mp_pos_small_centered(cx * sx, (pany + panh - 9.0f) * sy,
                                      s_mp_prof_del_pick[p] ? "A: DELETE   UP/DN: PICK   B: CANCEL"
                                                            : "A: DO   UP/DN: PICK   B: BACK",
                                      s_mp_prof_del_pick[p] ? 0xFFFFB0B0u : 0xFFB0B0B0u, sx, sy);

                /* [#delete-confirm 2026-06-27] "DELETE PROFILE? <name>" overlay
                 * over THIS pane while the prompt is armed: names the exact
                 * (selected) profile so it is unmistakable only that one goes,
                 * with a red frame marking the destructive action. A = YES,
                 * B = NO. (The input modal lives in mp_prof_panel_input.) */
                if (s_mp_prof_confirm_del[p]) {
                    float cbw = panw - 8.0f, cbh = 56.0f;
                    float cbx = panx + 4.0f;
                    float cby = pany + (panh - cbh) * 0.5f;
                    float t = 2.0f; uint32_t bc = 0xFFFF5050u;   /* red = destructive */
                    td5_vui_quad(panx * sx, pany * sy, panw * sx, panh * sy,
                                 0xCC000008u, -1, 0, 0, 1, 1);    /* dim the pane behind */
                    td5_vui_quad(cbx * sx, cby * sy, cbw * sx, cbh * sy,
                                 0xF0180C10u, -1, 0, 0, 1, 1);
                    td5_vui_quad(cbx * sx, cby * sy, cbw * sx, t * sy, bc, -1, 0, 0, 1, 1);
                    td5_vui_quad(cbx * sx, (cby + cbh - t) * sy, cbw * sx, t * sy, bc, -1, 0, 0, 1, 1);
                    td5_vui_quad(cbx * sx, cby * sy, t * sx, cbh * sy, bc, -1, 0, 0, 1, 1);
                    td5_vui_quad((cbx + cbw - t) * sx, cby * sy, t * sx, cbh * sy, bc, -1, 0, 0, 1, 1);
                    mp_pos_small_centered(cx * sx, (cby + 8.0f) * sy, "DELETE PROFILE?",
                                          0xFFFF8080u, sx, sy);
                    /* [NAME 30 2026-09-29] Bound the name explicitly: with the
                     * 31-byte name field the compiler's worst case for an
                     * unterminated row (9 x 31) no longer provably fits buf,
                     * and -Wformat-truncation is a ratcheted warning class. */
                    snprintf(buf, sizeof buf, "\"%.*s\"",
                             (int)sizeof(s_mp_prof_confirm_name[p]) - 1,
                             s_mp_prof_confirm_name[p]);
                    mp_pos_small_centered(cx * sx, (cby + 22.0f) * sy, buf, 0xFFFFFFFFu, sx, sy);
                    mp_pos_small_centered(cx * sx, (cby + 38.0f) * sy, "A = YES    B = NO",
                                          0xFFE0E0E0u, sx, sy);
                }
            }
        }
    }
}

/* [#2/#7 2026-06-15] Shared gate for car-select LEFT/RIGHT hold-to-cycle, used by
 * BOTH the single-player selector (frontend_carsel_hold_repeat) and the
 * simultaneous-MP grid (Task #7). Cached once, logged once.
 * Knob: TD5RE_CARSEL_HOLD (default on; "0" restores single-step-per-press). */
static int frontend_carsel_hold_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = td5_env_flag_on("TD5RE_CARSEL_HOLD");
        TD5_LOG_I(LOG_TAG, "car-select hold-to-cycle (#2/#7) %s (TD5RE_CARSEL_HOLD)",
                  enabled ? "ENABLED" : "disabled");
    }
    return enabled;
}

/* [#2 2026-06-15 hold-to-cycle] Single-player car-select LEFT/RIGHT auto-repeat.
 *
 * Root cause of the regression: keyboard menu nav is drained from the platform
 * WM_KEYDOWN FIFO, which DELIBERATELY filters OS key auto-repeat
 * (td5_platform_win32.c WM_KEYDOWN: `if (!(lParam & (1L<<30)))`), and the
 * gamepad path is pure rising-edge (`!s_prev_*_state`). So `s_arrow_input` —
 * which frontend_option_delta() reads — fires exactly ONCE per physical press,
 * and holding a direction no longer kept cycling cars. The simultaneous-MP grid
 * (Task #7) shares the same fix via mp_repeat_fire gated on the SAME knob.
 *
 * Fix, contained to this screen: read the LIVE held direction (keyboard arrows +
 * any gamepad's nav bits) and, after a short arm delay, re-synthesize the
 * s_arrow_input LEFT/RIGHT bit at a steady rate. The first press is still
 * delivered by the FIFO as before; this only adds the repeats. Returns the arrow
 * bit to OR into s_arrow_input on a fire frame (1=LEFT, 2=RIGHT), else 0.
 *
 * Knob: TD5RE_CARSEL_HOLD (default on; "0" restores single-step-per-press). */
static int frontend_carsel_hold_repeat(void) {
    static uint32_t next_ms = 0;     /* next allowed repeat fire (0 = disarmed) */
    static uint32_t prev_held = 0;   /* held bits last frame (for edge detect)  */

    if (!frontend_carsel_hold_enabled()) return 0;

    /* Live HELD direction: keyboard arrows (scancodes) + aggregate gamepad nav.
     * s_fe_gamepad_nav is the held pad snapshot frontend_poll_input already took
     * this frame (bit 0 = LEFT, bit 1 = RIGHT), so we reuse it instead of polling
     * DirectInput a second time. bit 1 = LEFT, bit 2 = RIGHT in s_arrow_input. */
    uint32_t held = 0;
    if (td5_plat_input_key_pressed(0xCB) || (s_fe_gamepad_nav & 0x01)) held |= 1; /* Left  */
    if (td5_plat_input_key_pressed(0xCD) || (s_fe_gamepad_nav & 0x02)) held |= 2; /* Right */
    /* [R2 2026-06-19] If BOTH show at once (a noisy/biased analog X axis on one
     * pad can leave the opposite bit asserted), keep the freshly-pressed direction
     * instead of zeroing the pair — the old `held == 3 -> 0` cancelled a legitimate
     * LEFT whenever a lingering RIGHT bit was present, which read as "LEFT does
     * nothing". prev_held isolates the newly-risen bit. */
    if (held == 3) { uint32_t fresh = held & ~prev_held; held = fresh ? fresh : 0; }

    uint32_t now = td5_plat_time_ms();
    uint32_t edge = held & ~prev_held;
    prev_held = held;

    if (!held) { next_ms = 0; return 0; }
    /* Rising edge: the FIFO already delivered this press as the first step, so
     * here we only ARM the repeat timer (do NOT fire, to avoid a double step). */
    if (edge) { next_ms = now + 360u; return 0; }
    /* Held past the arm delay: fire at a steady moderate rate. */
    if (next_ms && now >= next_ms) { next_ms = now + 110u; return (int)held; }
    return 0;
}

/* [#21] Track-selection LEFT/RIGHT hold-to-scroll. Same pattern + knob as the
 * car-select repeater above (own statics so the two screens don't share the
 * edge/arm latch). frontend_option_delta() already delivers the FIRST press from
 * the WM_KEYDOWN FIFO / gamepad rising edge; this ADDS the repeats while a
 * direction stays held, so holding LEFT/RIGHT on the track selector auto-cycles.
 * Returns the s_arrow_input direction bit to OR in on a fire frame (1=LEFT,
 * 2=RIGHT), else 0. Knob: TD5RE_CARSEL_HOLD (shared with car-select). */
static int frontend_trksel_hold_repeat(void) {
    static uint32_t next_ms = 0;     /* next allowed repeat fire (0 = disarmed) */
    static uint32_t prev_held = 0;   /* held bits last frame (for edge detect)  */

    if (!frontend_carsel_hold_enabled()) return 0;

    uint32_t held = 0;
    if (td5_plat_input_key_pressed(0xCB) || (s_fe_gamepad_nav & 0x01)) held |= 1; /* Left  */
    if (td5_plat_input_key_pressed(0xCD) || (s_fe_gamepad_nav & 0x02)) held |= 2; /* Right */
    /* [R2 2026-06-19] Prefer the freshly-pressed direction when both bits show at
     * once (see frontend_carsel_hold_repeat) instead of zeroing the pair, so a
     * legitimate LEFT isn't cancelled by a lingering/biased RIGHT bit. */
    if (held == 3) { uint32_t fresh = held & ~prev_held; held = fresh ? fresh : 0; }

    uint32_t now = td5_plat_time_ms();
    uint32_t edge = held & ~prev_held;
    prev_held = held;

    if (!held) { next_ms = 0; return 0; }
    if (edge) { next_ms = now + 360u; return 0; }   /* first step came via the FIFO; just arm */
    if (next_ms && now >= next_ms) { next_ms = now + 110u; return (int)held; }
    return 0;
}

void Screen_CarSelection(void) {
    /* Multiplayer simultaneous flow (2+ humans) takes over this screen with its
     * own per-pane panes + per-device input: phase 0 = name/colour setup window,
     * phase 1 = the car-select grid. Single-player / classic-2P / network fall
     * through to the original state machine below. */
    if (s_mp_flow && s_num_human_players >= 2) {
        if (!s_mp_simul) { s_mp_simul = 1; s_mp_phase = 0; s_inner_state = 0;
                           frontend_mp_flow_reset(); }   /* [#12] re-offer the position screen for this new race */
        /* 0x20 = slide-in animation, 0x21 = interactive; anything else (fresh
         * inner-state 0 on entry / phase change) (re)initialises the phase. */
        if (s_mp_phase == 0) {
            if (s_inner_state == 0x20 || s_inner_state == 0x21) frontend_mp_setup_update();
            else                                                frontend_mp_setup_init();
        } else {
            if (s_inner_state == 0x20 || s_inner_state == 0x21) frontend_mp_simul_carsel_update();
            else                                                frontend_mp_simul_carsel_init();
        }
        /* [SUB-SCREEN PROMOTION 2026-07-27] Reflect the active MP setup phase in
         * the screen id so the dev badge / titles name it (PROFILE SELECTION vs
         * CAR GRID) as its own screen. Mirror only — no set_screen, so the flow's
         * state machine is untouched; behavioural code maps these back to
         * CAR_SELECTION via frontend_effective_screen.
         * GUARD: the update calls above (frontend_mp_setup_update / carsel_update)
         * may have navigated AWAY this frame via set_screen (OK -> position picker
         * MP_POSITION, or car grid -> track select). Only mirror when we're still
         * on the car-select family, or we'd clobber that navigation and freeze the
         * flow on this screen. */
        if (frontend_effective_screen(s_current_screen) == TD5_SCREEN_CAR_SELECTION) {
            s_current_screen = (s_mp_phase == 0) ? TD5_SCREEN_MP_PROFILE_SELECT
                                                 : TD5_SCREEN_MP_CAR_GRID;
        }
        return;
    }
    s_mp_simul = 0;
    switch (s_inner_state) {
    case 0: /* Init: determine car roster, load UI assets */
        frontend_init_return_screen(TD5_SCREEN_CAR_SELECTION);
        TD5_LOG_D(LOG_TAG, "CarSelection: state 0 - init");
        s_anim_complete = 0;
        /* [round UB] RANDOM is offered per mode (not Masters / drag / network). */
        if (!frontend_car_random_offered()) s_car_random = 0;
        s_car_random_outgoing = 0;

        /* Reload MainMenu.tga background so that returning from TrackSelection
         * (which loads TrackSelect.tga) restores the correct background.
         * Original relies on preserved primary surface from RaceTypeCategory
         * (0x4168B0 loads MainMenu.tga at 0x00416940), but our clear-per-frame
         * renderer needs the background surface explicitly set.
         * [CONFIRMED @ Ghidra 0x00416940: RaceTypeCategory loads MainMenu.tga] */
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");

        /* Load overlay UI assets.
         * All three overlays use opaque blit (flag 0x10) in the original binary
         * [CONFIRMED @ Ghidra 0x0040E1CD–0x0040E20F: all loaded via FUN_00412030].
         * CarSelCurve and CarSelTopBar have black areas that are intentionally
         * opaque — they cover the background, not show through it. */
        s_carsel_bar_surface    = frontend_load_tga("Front_End/CarSelBar1.tga",   "Front_End/FrontEnd.zip");
        s_carsel_curve_surface  = frontend_load_tga("Front_End/CarSelCurve.tga",  "Front_End/FrontEnd.zip");
        s_carsel_topbar_surface = frontend_load_tga("Front_End/CarSelTopBar.tga", "Front_End/FrontEnd.zip");
        s_graphbars_surface     = frontend_load_tga("Front_End/GraphBars.tga",    "Front_End/FrontEnd.zip");

        /* Create 1x1 solid blue fill surface for the car preview background.
         * Original uses FillPrimaryFrontendRect(0x5c, ...) which fills the
         * DDraw primary surface directly. Our renderer clears each frame, so
         * we create a tiny fill texture drawn via fe_draw_surface_opaque —
         * the same proven path used by the overlay TGAs above. */
        {
            int slot = -1;
            for (int i = 0; i < FE_MAX_SURFACES; i++) {
                if (!s_surfaces[i].in_use) { slot = i; break; }
            }
            if (slot >= 0) {
                int page = FE_SURFACE_PAGE_BASE + slot;
                /* BGRA pixel: B=0x5C(92), G=0, R=0, A=0xFF */
                uint32_t blue_pixel = 0xFF00005C;
                if (td5_plat_render_upload_texture(page, &blue_pixel, 1, 1, 2)) {
                    s_surfaces[slot].in_use = 1;
                    s_surfaces[slot].tex_page = page;
                    s_surfaces[slot].width = 1;
                    s_surfaces[slot].height = 1;
                    strncpy(s_surfaces[slot].source_name, "_fill_blue", sizeof(s_surfaces[slot].source_name) - 1);
                    s_carsel_fill_surface = slot + 1;
                    TD5_LOG_I(LOG_TAG, "CarSel: blue fill surface created: slot=%d page=%d", slot, page);
                }
            }
        }

        /* Show the mouse cursor on car-select (it's a mouse-interactive screen,
         * incl. the TD6 color map). Normal flow inherits a visible cursor from the
         * prior screen, but a direct StartScreen jump (test harness) does not, so
         * set it explicitly here. */
        frontend_set_cursor_visible(1);

        /* Determine car roster range by game type */
        s_car_roster_min = 0;
        switch (s_selected_game_type) {
        case 2: /* Era: 0..15 */
            s_car_roster_max = 15;
            break;
        case 5: /* Masters: use random roster */
            s_car_roster_max = 14; /* index into s_masters_roster[] */
            break;
        case 8: /* Cop Chase: TD5 police 33-36 + TD6 cops cp1-4 (46-49).
                 * frontend_car_cycle_step skips the non-cop gap (37-45). */
            s_car_roster_min = 33;
            s_car_roster_max = TD6_COP_LAST;   /* 49 */
            break;
        default:
            /* [CONFIRMED @ 0x0040E8F8 CarSelectionScreenStateMachine case 7]
             * Original wrap-around in non-COPS mode is gated on
             * DAT_004962ac/DAT_00463e6d: when DAT_004962ac == 0 (the common
             * case — no runtime writer in the decomp) the upper bound is
             * 0x20 (32), excluding police indices 0x21..0x24. Police are
             * only reachable when DAT_004962ac is set (Cop Chase / network
             * special) or when game_type == 8 (handled above).
             *
             * Port: cap the default roster at 32 so police indices stay out
             * of normal cycling regardless of unlock state. The cheat
             * "unlock all" path still extends to 36 only when paired with
             * the network-special context (matches the original's "both
             * flags must be set" gate at 0x0042140B). */
            /* TD6 cars (37-75) are always selectable, so the cycle range runs to
             * the full roster. frontend_car_cycle_step skips the locked-TD5 /
             * police gap (cap+1 .. 36), so the visible original-car set is
             * unchanged while the TD6 cars become reachable. Drop-in custom cars
             * (td5_customcar, slots 76+) extend the upper bound so they are
             * reachable too. */
            s_car_roster_max = td5_car_total_count() - 1;
            break;
        }

        /* Handle 2P mode:
         * (two_player_mode & 3) == 1: P1 selecting
         * (two_player_mode & 3) == 2: P2 selecting */
        if ((s_two_player_mode & 3) == 2) {
            /* Create P2 label */
        }

        /* [PORT ENHANCEMENT 2026-06] Multiplayer flow: start each player at their
         * own prior pick (so Back/forward keeps each player's car). */
        if (s_mp_flow && s_mp_car_player >= 0 && s_mp_car_player < TD5_MAX_HUMAN_PLAYERS)
            s_selected_car = s_mp_player_car[s_mp_car_player];

        /* Clamp initial car to valid range; if it landed in the locked/police
         * gap (e.g. a stale default_car), step to the next selectable car. */
        if (s_selected_car < s_car_roster_min) s_selected_car = s_car_roster_min;
        if (s_selected_car > s_car_roster_max) s_selected_car = s_car_roster_max;
        if (s_car_roster_max >= TD5_BASE_CAR_COUNT && !frontend_car_selectable(s_selected_car))
            s_selected_car = frontend_car_cycle_step(s_selected_car, 1,
                                                     s_car_roster_min, s_car_roster_max);

        /* Create label surface */
        s_car_preview_overlay = 0;
        s_carsel_hold_btn = -1;   /* no hold-to-scroll chain pending on entry */
        frontend_load_selected_car_preview();
        s_inner_state = 1;
        break;

    case 1: /* Reset tick counter */
        frontend_begin_timed_animation();
        s_inner_state = 2;
        break;

    case 2: /* Sidebar slide-in: bar slides from right, curve+topbar from left */
        /* Skip if returning from network car select, 2P round 2, or drag-race 2nd pass */
        if ((s_two_player_mode & 4) != 0 || s_network_active ||
            s_drag_carselect_pass != 0) {
            s_inner_state = 3;
        } else if (frontend_update_timed_animation(75, FE_CARSEL_SLIDE_IN_MS) >= 1.0f) {
            s_inner_state = 3;
        }
        break;

    case 3: /* Present + copy primary to secondary */
        frontend_present_buffer();
        s_inner_state = 4;
        break;

    case 4: /* Button creation: 6 buttons along the left column.
             * Original layout places the button column on the left side and the
             * 408x280 car preview on the right side. */
        /* Button column. Original Ghidra layout was 169/209/249/289/329 (state 4
         * @0x40DFC0); the port pushes STATS/AUTO/OK/BACK down to open a ~52px slot
         * at y=241..293 for the at-a-glance stat-bar panel between PAINT and MORE
         * STATS. These create-time Y values MUST match closed_y in
         * frontend_apply_color_panel_layout (which re-applies them every frame and
         * shifts for the TD6 colour picker) so the column is correct on frame 0,
         * before any input arrives. */
        /* Drag race FORCES Manual transmission and renders the toggle
         * non-interactive [CONFIRMED @ 0x0040e119 cmp gameType!=7(orig drag) /
         * 0x0040e167 write g_carSelectManualTransmissionToggle = (gameType==7)].
         * Port game_type 9 == drag. Force the value here so the button shows
         * "Manual"; case 3 below refuses to toggle it back.
         *
         * [MP DRAG LEAK FIX 2026-10-01] The force is an IN-PLACE clobber of the
         * player's own preference, and nothing ever put it back: after one drag
         * race s_selected_transmission stayed 1 for the rest of the session, so
         * every later SP race started in MANUAL even though the player had picked
         * AUTOMATIC (it is only re-seeded at boot, and the "Race Again" snapshot
         * is taken AFTER this write, so it re-applies the forced value rather than
         * undoing it). Snapshot the real pick on the way in and restore it the
         * first time car-select opens without drag armed. -1 = nothing stashed. */
        if (g_td5.drag_race_enabled) {
            if (s_trans_pre_drag < 0) s_trans_pre_drag = s_selected_transmission;
            s_selected_transmission = 1;
        } else if (s_trans_pre_drag >= 0) {
            TD5_LOG_I(LOG_TAG, "CarSelect: drag over — restoring transmission pick %s",
                      s_trans_pre_drag ? "Manual" : "Automatic");
            s_selected_transmission = s_trans_pre_drag;
            s_trans_pre_drag = -1;
        }
        frontend_create_button(SNK_CarButTxt,   46, 169, 168, 32);
        frontend_create_button(SNK_PaintButTxt, 46, 205, 168, 32);
        frontend_create_button(SNK_ConfigButTxt, 46, 297, 168, 32);
        frontend_create_button(s_selected_transmission ? TR("Manual") : TR("Automatic"),
                               46, 333, 168, 32);
        frontend_create_button(SNK_OkButTxt,   46, 369,  64, 32);
        if (!s_network_active)
            frontend_create_button(SNK_BackButTxt, 118, 369, 96, 32);
        frontend_apply_color_panel_layout();   /* fix positions immediately (picker may be open) */

        /* Time Trials: grey out Manual button */
        /* Load inline string table SNK_CarSelect_MT1 */
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 5;
        break;

    case 5: /* Button slide-in: 24 frames (original 0x18) */
        if (frontend_update_timed_animation(24, 400) >= 1.0f) {
            s_inner_state = 6;
        }
        break;

    case 6: /* Tick until ready */
        if (frontend_advance_tick()) {
            s_anim_complete = 1;
            frontend_play_sfx(4); /* screen-entry slide-in settle chime — the
                                   * original CarSelection plays Play(4) on its
                                   * slide-in settle [CONFIRMED @ 0x40DFC0]. The
                                   * port only chimed on the per-CAR preview
                                   * slide-in (case 14), so ENTERING the car-select
                                   * screen had no chime. */
            s_inner_state = 7;
        }
        break;

    case 7: /* Main interaction loop: car preview + input */
        {
            /* DEV harness: TD5RE_DEMO_CARSTATS=1 jumps straight to the STATS spec sheet so it
             * can be frame-dumped (frontend nav uses DirectInput polling, which SendKeys can't
             * drive). Inert unless the env var is set. */
            static int s_demo_cs_init = 0, s_demo_cs = 0;
            if (!s_demo_cs_init) { s_demo_cs_init = 1;
                const char *e = getenv("TD5RE_DEMO_CARSTATS"); s_demo_cs = (e && e[0] && e[0] != '0'); }
            if (s_demo_cs) {
                frontend_load_car_spec_fields(frontend_current_car_index());
                s_car_preview_overlay = 1;
                s_inner_state = 15;
                return;
            }
        }
        /* [#2 hold-to-cycle] Re-synthesize LEFT/RIGHT auto-repeat while a
         * direction is HELD on the Car selector (button 0). The platform nav FIFO
         * drops OS key auto-repeat and the gamepad path is rising-edge only, so
         * without this a held arrow cycled the car exactly once. Only fires while
         * the Car row is focused and no modal (colour picker) is open; the result
         * is fed through the SAME s_arrow_input -> frontend_option_delta -> case 0
         * path as a real press, so the cycle/skip/preview-slide logic is unchanged.
         * Track-row hold-to-cycle (TrackSelection) is intentionally untouched — #2
         * is scoped to car selection. */
        if (!s_color_panel_visible && s_button_index < 0 && s_selected_button == 0) {
            int rep = frontend_carsel_hold_repeat();
            if (rep) { s_arrow_input |= rep; s_input_ready = 1; }
        }

        /* Render car preview overlay */
        /* Car-select also enters on a bare mouse CLICK while the colour panel is
         * open, so swatch/map clicks reach the panel — a click doesn't set
         * s_input_ready (only keyboard/button input does). */
        if (s_input_ready || (s_color_panel_visible && s_mouse_clicked)) {
            int delta = frontend_option_delta();
            int active_button = s_button_index;
            /* [FIXED 2026-06-01] include button 2 (Stats) — orig slot2 is also a ◄►
             * cycler (wheel/config scheme), so keyboard arrows over it must resolve. */
            if (active_button < 0 && delta != 0 &&
                (s_selected_button == 0 || s_selected_button == 1 ||
                 s_selected_button == 2 || s_selected_button == 3)) {
                active_button = s_selected_button;
            }
            /* Keep Stats/Auto/OK/Back positioned for the current panel state every
             * frame (idempotent; survives button recreation on car change). */
            frontend_apply_color_panel_layout();

            /* TD6 color panel is MODAL while open: all 4 arrows move a 2D cursor.
             * Row 0 = PATTERN (L/R cycles), row 1 = COLOR target (L=MAIN/R=2ND),
             * rows 2+ = the swatch grid then the HSV map (the colour under the
             * cursor is applied live to the ACTIVE target). The mouse sets the
             * cursor by clicking a row/swatch/map cell. A button PRESS exits the
             * picker: PAINT just closes; any other button closes AND acts. There's
             * no OK/close inside the panel — re-press PAINT (or click it) to hide. */
            if (s_color_panel_visible) {
                int moved = 0, confirm = 0;
                int row = s_color_cur_row;
                if (s_arrow_input & 1) {        /* LEFT */
                    if (row == TD6_ROW_PATTERN)
                        g_td5.ini.td6_paint_pattern =
                            (g_td5.ini.td6_paint_pattern + TD6_PAT_COUNT - 1) % TD6_PAT_COUNT;
                    else if (row == TD6_ROW_TARGET) s_paint_target = 0;
                    else s_color_cur_col = (s_color_cur_col + TD6_CP_COLS - 1) % TD6_CP_COLS;
                    moved = 1;
                }
                if (s_arrow_input & 2) {        /* RIGHT */
                    if (row == TD6_ROW_PATTERN)
                        g_td5.ini.td6_paint_pattern =
                            (g_td5.ini.td6_paint_pattern + 1) % TD6_PAT_COUNT;
                    else if (row == TD6_ROW_TARGET) s_paint_target = 1;
                    else s_color_cur_col = (s_color_cur_col + 1) % TD6_CP_COLS;
                    moved = 1;
                }
                if (s_arrow_input & 4) {         /* UP: move up, or exit the picker from the top row */
                    if (s_color_cur_row > 0) { s_color_cur_row--; moved = 1; }
                    else confirm = 1;
                }
                if (s_arrow_input & 8) { if (s_color_cur_row < TD6_CP_GRID_ROWS - 1) { s_color_cur_row++; moved = 1; } }
                if (frontend_color_panel_mouse()) moved = 1;
                if (moved) {
                    /* Live preview only. Apply the colour under the cursor to the
                     * ACTIVE target, but only on a colour row (control rows just
                     * changed the pattern / target). */
                    if (s_color_cur_row >= TD6_SWATCH_ROW0)
                        *td6_active_color_slot() =
                            (int)td6_cursor_color(s_color_cur_col, s_color_cur_row);
                    frontend_play_sfx(2);
                }
                if (s_button_index == 1) confirm = 1;   /* PAINT re-pressed -> confirm */
                if (confirm) {                   /* commit the colour: it stays on the
                                                  * preview (no animation on hide — the
                                                  * colour already changed live). */
                    s_paint_active = 1;
                    sp_mark_paint_chosen();
                    frontend_set_color_panel(0);
                    td5_ini_persist_options();
                    frontend_play_sfx(3);
                    active_button = -1;
                } else if (s_button_index >= 0) { /* other button -> keep colour, close + act */
                    s_paint_active = 1;
                    sp_mark_paint_chosen();
                    frontend_set_color_panel(0);
                    td5_ini_persist_options();
                    active_button = s_button_index;
                } else {
                    active_button = -1;          /* arrows are modal: no button action */
                }
            }
            if (active_button >= 0) switch (active_button) {
            case 0: /* Car: L/R arrows cycle car index (the color panel stays open
                     * across TD6->TD6 changes; it auto-hides after the switch if
                     * the new car is a TD5 car — see the post-switch check). */
                if (delta != 0 && carsel_apply_cycle(0, delta)) {
                    s_carsel_hold_btn = 0;  /* arm hold-to-scroll continuation */
                    s_inner_state = 10;     /* trigger new car image load */
                }
                break;

            case 1: /* Paint (TD5: ◄► cycle paint 0-3) / Color (TD6: open panel) */
                if (frontend_car_paintable(frontend_current_car_index())) {
                    /* Pressing PAINT opens the modal color panel. (Closing is
                     * handled by the modal block above when it's already open, so
                     * this branch only runs while the panel is closed.) */
                    if (s_button_index == 1) {
                        frontend_set_color_panel(1);
                        frontend_play_sfx(3);
                    }
                } else if (delta != 0 && carsel_apply_cycle(1, delta)) {
                    s_carsel_hold_btn = 1;
                    s_inner_state = 10; /* re-render */
                }
                break;

            case 2: /* Stats: ◄► cycles wheel/config scheme 0..3; press opens spec sheet.
                     * [CONFIRMED @ 0x40DFC0 case 7 g_frontendButtonIndex==2: arrow cycles
                     * g_carSelectWheelSchemeTransient 0..3 wrap; press enters state 0xf.] */
                if (delta != 0) {
                    if (carsel_apply_cycle(2, delta)) {
                        s_carsel_hold_btn = 2;
                        s_inner_state = 10; /* re-render preview with new scheme */
                    }
                } else if (s_button_index == 2) {
                    s_car_preview_overlay = 1;
                    s_inner_state = 15;
                }
                break;

            case 3: /* Auto/Manual toggle */
                /* Drag race locks the transmission to Manual [CONFIRMED @
                 * 0x0040e167 — orig makes the button a non-interactive Preview
                 * for game_type 7 (=drag there); port drag == game_type 9].
                 * [TIME TRIAL TRANS 2026-09-12] The old `s_selected_game_type != 7`
                 * guard was a stale carry-over of the ORIGINAL's numbering (7=drag).
                 * In the port game_type 7 is TIME TRIAL, so that guard silently
                 * blocked the AUTO/MANUAL toggle in time trial — the row responded
                 * but never changed s_selected_transmission (read back by
                 * td5_frontend_get_player_manual at race start), so the choice had no
                 * effect. Drag is still locked by the g_td5.drag_race_enabled guard;
                 * time trial now toggles like every other single-player mode. */
                if (!g_td5.drag_race_enabled &&
                    (s_button_index >= 0 || delta != 0)) {
                    s_selected_transmission = !s_selected_transmission;
                    strncpy(s_buttons[3].label,
                            s_selected_transmission ? TR("Manual") : TR("Automatic"),
                            sizeof(s_buttons[3].label) - 1);
                    s_buttons[3].label[sizeof(s_buttons[3].label) - 1] = '\0';
                }
                break;

            case 4: /* OK: accept car */
            {
                int actual_car = (s_selected_game_type == 5) ?
                                 s_masters_roster[s_selected_car] : s_selected_car;
                /* Lock enforcement */
                int locked = (actual_car >= 0 && actual_car < 37 &&
                             s_car_lock_table[actual_car] != 0);
                if (locked && !s_network_active &&
                    s_selected_game_type != 8 && s_selected_game_type != 5) {
                    frontend_play_sfx(10); /* rejection */
                } else {
                    /* Accept selection → forward to track selection.
                     * [S31] Net-lobby flow (host AND client): CHANGE CAR
                     * returns to the LOBBY — the track is the host's call
                     * via SELECT TRACK, and a client must never reach the
                     * track picker (it can launch a race). */
                    if (s_selected_game_type == 5) {
                        s_masters_roster_flags[s_selected_car] = 2; /* taken */
                    }
                    s_return_screen = s_network_active
                                        ? TD5_SCREEN_NETWORK_LOBBY
                                        : TD5_SCREEN_TRACK_SELECTION;
                    s_inner_state = 0x14; /* slide-out prep */
                }
            }
                break;

            case 5: /* Back */
                s_drag_carselect_pass = 0;
                /* [RUN1 2026-09-26] A cup (game types 1..6) was picked on the
                 * SELECT CUP screen, so BACK returns there, not to RACE TYPE. */
                s_return_screen = s_network_active
                                    ? TD5_SCREEN_NETWORK_LOBBY   /* [S31] */
                                    : (s_selected_game_type >= 1 && s_selected_game_type <= 6)
                                        ? TD5_SCREEN_SELECT_CUP
                                        : TD5_SCREEN_RACE_TYPE_MENU;
                /* [GEO FREE ROAM F2-A] entered from the geo selector's FREE ROAM button: BACK
                 * abandons the session and returns there */
                if (td5_roam_armed()) {
                    s_return_screen = (int)td5_frontend_roam_origin_screen();   /* [roam QA] map or FREE ROAM setup */
                    td5_roam_cancel();
                }
                s_inner_state = 0x14;
                break;
            }

            /* Auto-hide the color panel + restore PAINT arrows when the selection
             * is no longer a TD6 car (e.g. cycled back to a TD5 car while open). */
            if (s_color_panel_visible && !frontend_car_paintable(frontend_current_car_index()))
                frontend_set_color_panel(0);
        }

        /* Network: process messages, check disconnect */
        if (s_network_active) {
            if (s_kicked_flag) {
                s_network_active = 0;
                frontend_net_destroy();
                s_return_screen = -1;
                s_inner_state = 0x14;
            }
        }
        break;

    case 8: /* Blit cached rect, wait 2 frames then return to 7 */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 2) {
            s_inner_state = 7;
        }
        break;

    case 10: /* Clear car preview area, prep for new image load */
        s_car_spec_car = -1; /* invalidate spec cache on car/paint change */
        s_car_preview_change_loaded = 0; /* reset state-11 load-once guard */
        s_anim_complete = 1;
        frontend_play_sfx(5); /* car-change animation START whoosh — fires once when
                               * a car/paint/scheme change begins (case 10 is reached
                               * ONLY from the cycle cases, never the initial load).
                               * The original plays Play(5) on the change
                               * [CONFIRMED @ 0x40DFC0]; it pairs with the Play(4)
                               * settle chime at case 14 when the new preview finishes
                               * sliding in. The port had only the finish chime. */
        s_inner_state = 11;
        break;

    case 11: /* Old car slides out to the right (~433ms, 13 frames @30fps) — 0x40DFC0 state 11 */
    {
        int actual_car = frontend_current_car_index();
        if (!s_car_preview_change_loaded) {
            /* Load the new preview exactly once on entering the slide. A car with
             * no carpic (e.g. a ported TD6 car) returns <=0; guarding on the
             * surface value would re-load + reset the timer every frame and hang
             * the transition, so use a dedicated load-once flag instead. */
            s_car_preview_change_loaded = 1;
            s_car_preview_prev_surface = s_car_preview_surface;
            s_car_preview_next_surface = frontend_load_car_preview_surface(actual_car, s_selected_paint);
            frontend_begin_timed_animation();
        }
        if (frontend_update_timed_animation(13, 433) >= 1.0f) {
            if (s_car_preview_prev_surface > 0 && s_car_preview_prev_surface != s_car_preview_next_surface) {
                frontend_release_surface(s_car_preview_prev_surface);
            }
            s_car_preview_surface = s_car_preview_next_surface;
            s_car_preview_prev_surface = 0;
            s_car_preview_next_surface = 0;
            /* If the newly-displayed car is NOT paintable (a TD5 car), invalidate
             * the TD6 paint-overlay cache. A TD5 car never loads an overlay, so
             * s_paint_overlay_car would otherwise keep pointing at a PREVIOUSLY
             * viewed TD6 car — and when this TD5 car later slides OUT to a TD6 car,
             * the state-11 paint draw (whose show_paint gate keys on the INCOMING
             * TD6 car) would stamp that stale TD6 chassis paint onto the outgoing
             * TD5 body. Resetting the cache here means the slide-out paint draws
             * only when the overlay genuinely belongs to a paintable outgoing car.
             * NO RE BASIS — the TD6 colour-overlay preview is a port-only feature. */
            if (!frontend_car_paintable(actual_car))
                s_paint_overlay_car = -1;
            s_inner_state = 12;
        }
    }
        break;

    case 12: /* Reset timer so state 14 slide-in starts from t=0 */
        frontend_begin_timed_animation();
        s_inner_state = 14;
        break;

    case 14: /* Car preview slide-in from right, 25 frames (~833ms @30fps) — 0x40DFC0 state 14 */
        if (frontend_update_timed_animation(0x19, 833) >= 1.0f) {
            /* Original 0x40DFC0 case 0xE @ 0x0040EE3F plays Play(4) once when
             * frame_counter == 0x19 (slide-in complete) — fires every car cycle. */
            frontend_play_sfx(4);
            s_inner_state = 7; /* return to interaction */
            /* [hold-to-scroll 2026-06-12] If the direction that started this
             * cycle is STILL held and the highlight is still on the same row,
             * chain straight into the next change so holding the key/button
             * keeps the car-change animation looping (port enhancement; the
             * original discards presses during the anim — states 8-0x13 never
             * read nav @0x40DFC0). Releasing, swapping rows (UP/DOWN queue
             * during the anim) or the modal colour panel breaks the chain. */
            {
                int dir = carsel_held_lr();
                if (dir != 0 && s_carsel_hold_btn >= 0 &&
                    s_selected_button == s_carsel_hold_btn &&
                    !s_color_panel_visible &&
                    carsel_apply_cycle(s_carsel_hold_btn, dir)) {
                    s_inner_state = 10; /* loop the change animation */
                } else {
                    s_carsel_hold_btn = -1;
                }
            }
        }
        break;

    case 15: /* Stats sub-screen (0x40DFC0 state 0xF): real carparam physics stats.
              * [2026-06-26 PORT ENHANCEMENT] The original state 0xF read NO input and
              * auto-returned 0xF->0x10->7 within a few frames [CONFIRMED @0x0040ed3a];
              * the port already diverged by waiting for a keypress to dismiss. Extend
              * that: LEFT/RIGHT now cycle the selected car WITHOUT leaving MORE STATS
              * (the dimmed preview + at-a-glance bars + stat panel all refresh in
              * place), so cars can be compared on the stats sheet. A confirm button
              * still exits back to the main car-select interaction (state 7). */
        frontend_load_car_spec_fields(frontend_current_car_index());
        if (s_input_ready) {
            int delta = frontend_option_delta();
            if (delta != 0) {
                /* Cycle the car in place (carsel_apply_cycle(0,..) respects the
                 * roster bounds + resets paint/config like a normal cycle). */
                if (carsel_apply_cycle(0, delta)) {
                    if (s_color_panel_visible) frontend_set_color_panel(0);
                    frontend_load_selected_car_preview();
                    frontend_load_car_spec_fields(frontend_current_car_index());
                    frontend_play_sfx(5);  /* car-change whoosh, matches the state-10 cycle */
                    TD5_LOG_I(LOG_TAG, "MORE STATS car cycle: delta=%d -> car=%d",
                              delta, frontend_current_car_index());
                }
            } else if (s_button_index >= 0) {
                s_car_preview_overlay = 2;
                s_inner_state = 7;
            }
        }
        break;

    case 17: /* Info sub-screen [0x40DFC0 state 0x11]: draws 10 strings from
              * SNK_Info_Values_exref (Language.dll export, 10 × char* pointers,
              * centered via MeasureOrCenterFrontendString [CONFIRMED @ 0x0040F184]).
              * Language.dll is unavailable in the port; fall through to return. */
        s_inner_state = 18;
        break;

    case 18: /* Return from info */
        s_car_preview_overlay = 2;
        s_inner_state = 7;
        break;

    case 0x14: /* Prep slide-out */
        frontend_set_cursor_visible(1);
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 0x15;
        break;

    case 0x15: /* Cross-fade (~133ms) */
        if (frontend_update_timed_animation(8, 133) >= 1.0f) {
            s_inner_state = 0x16;
        }
        break;

    case 0x16: /* Release car surface */
    case 0x17:
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 0x18;
        break;

    case 0x18: /* Button slide-out (~400ms) */
        if (frontend_update_timed_animation(0x18, 400) >= 1.0f) {
            frontend_begin_timed_animation();
            s_inner_state = 0x19;
        }
        break;

    case 0x19: /* Screen wipe: vertical bar sweep (~267ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 0x1A;
        }
        break;

    case 0x1A: /* Exit dispatch: release all, determine next screen */
    {
        int actual_car = (s_selected_game_type == 5) ?
                         s_masters_roster[s_selected_car] : s_selected_car;

        if (s_return_screen == TD5_SCREEN_TRACK_SELECTION) s_car_chosen = 1;   /* [roam HA] OK, not BACK */

        /* [GEO FREE ROAM F2-A] BACK / ESC in the roam flow: abandon the session, return to the map */
        if (td5_roam_armed() && s_return_screen == (int)td5_frontend_roam_origin_screen()) {
            td5_roam_cancel();
            td5_frontend_set_screen(td5_frontend_roam_origin_screen());   /* [roam QA] */
            return;
        }

        /* [GEO FREE ROAM F2-A] OK in the roam flow: no track select, no race options -- launch the
         * roam race with the picked car (the host level is pinned by td5_roam_session_start). */
        if (td5_roam_armed() && s_return_screen == TD5_SCREEN_TRACK_SELECTION) {
            s_p1_car   = actual_car;
            s_p1_paint = s_selected_paint;
            s_selected_track = td5_roam_host_track();
            TD5_LOG_I(LOG_TAG, "CarSelect: FREE ROAM car=%d paint=%d -> launch (host track %d)",
                      actual_car, s_selected_paint, s_selected_track);
            frontend_init_race_schedule();
            frontend_init_display_mode_state();
            return;
        }

        /* [PORT ENHANCEMENT 2026-06] Multiplayer lobby flow: sequential per-player
         * car select. Each player picks in turn (join order); after the last,
         * proceed to the track selector. OK advances; Back steps to the previous
         * player (or back to the lobby from player 0). */
        if (s_mp_flow) {
            if (s_return_screen == TD5_SCREEN_TRACK_SELECTION) {   /* OK */
                if (s_mp_car_player >= 0 && s_mp_car_player < TD5_MAX_HUMAN_PLAYERS) {
                    s_mp_player_car[s_mp_car_player]   = actual_car;
                    s_mp_player_paint[s_mp_car_player] = s_selected_paint;
                }
                TD5_LOG_I(LOG_TAG, "CarSelect MP: player %d car=%d", s_mp_car_player + 1, actual_car);
                s_mp_car_player++;
                if (s_mp_car_player < s_num_human_players) {
                    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);   /* next player */
                    return;
                }
                s_selected_car   = s_mp_player_car[0];   /* slot 0 = player 1's car */
                s_selected_paint = s_mp_player_paint[0];
                /* [DRAG RACE 2026-06-30] No track selector — the drag strip is fixed
                 * (track 19). Pin it and launch the race directly, mirroring the SP
                 * drag-race path below (which also skips TrackSelection). */
                if (g_td5.mp_mode_config.mode == TD5_MP_MODE_DRAG_RACE) {
                    s_selected_track = FE_QUICKRACE_DRAG_STRIP_SCHEDULE_INDEX;
                    TD5_LOG_I(LOG_TAG, "CarSelect MP: DRAG RACE -> skip track select, track=%d, launch",
                              s_selected_track);
                    frontend_init_race_schedule();
                    frontend_init_display_mode_state();
                    return;
                }
                td5_frontend_set_screen(TD5_SCREEN_TRACK_SELECTION);
                return;
            } else {   /* Back */
                if (s_mp_car_player > 0) {
                    s_mp_car_player--;
                    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                    return;
                }
                /* Backing out of player 1's car select abandons the whole
                 * multiplayer setup -> return to the MAIN MENU (not the join
                 * lobby). [2026-06-07 user request] */
                s_mp_flow = 0;
                s_two_player_mode = 0;
                td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                return;
            }
        }

        /* Two-player flow dispatch [CONFIRMED @ 0x0040DFC0 case 0x1A].
         * Original gates the 2P advance on g_returnToScreenIndex == -1 (OK
         * was pressed); Back has its own arm at lines 880-887 of the archived
         * decomp. The port mirrors this by gating on s_return_screen ==
         * TRACK_SELECTION (case 4 OK sets that; case 5 Back sets
         * RACE_TYPE_MENU). Without the gate, Back from P1 falls into the
         * P1→P2 branch and re-enters CarSelection — exactly the user-reported
         * "back moves forward" loop. */
        if (s_two_player_mode != 0) {
            if (s_return_screen == TD5_SCREEN_TRACK_SELECTION) {
                /* OK */
                if ((s_two_player_mode & 3) == 1) {
                    /* P1 selected: save P1 choices, re-enter for P2 */
                    s_selected_car = actual_car; /* finalize */
                    s_two_player_mode = 6; /* set bit flags for P2 round */
                    TD5_LOG_I(LOG_TAG, "CarSelect 2P: P1 OK car=%d → re-enter for P2", actual_car);
                    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                    return;
                }
                if ((s_two_player_mode & 3) == 2) {
                    /* P2 selected: save P2 choices, proceed to track selection */
                    s_p2_car = actual_car;
                    s_p2_paint = s_selected_paint;
                    s_p2_config = s_selected_config;
                    s_p2_transmission = s_selected_transmission;
                    TD5_LOG_I(LOG_TAG, "CarSelect 2P: P2 OK car=%d → TrackSelection", actual_car);
                    td5_frontend_set_screen(TD5_SCREEN_TRACK_SELECTION);
                    return;
                }
            } else {
                /* Back [CONFIRMED @ 0x0040DFC0 lines 880-887].
                 * mode==1 (P1) → MainMenu. mode!=1 (P2 with mode=6) →
                 * sentinel mode=5, re-enter CarSelection so user can
                 * re-pick P1's car. */
                if (s_two_player_mode == 1) {
                    TD5_LOG_I(LOG_TAG, "CarSelect 2P: P1 Back → MainMenu");
                    td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                    return;
                }
                s_two_player_mode = 5;
                TD5_LOG_I(LOG_TAG, "CarSelect 2P: P2 Back → CarSelection (mode=5)");
                td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                return;
            }
        }

        /* Cup-style modes (game_type 1..6): predefined track schedule —
         * SKIP TrackSelection and launch the race directly with the cup's
         * scheduled track.
         * [CONFIRMED @ 0x0040f744 LAB_0040f78b — original CarSelectionScreen
         *  case 0x1A path for any g_selectedGameType in {1..6} calls
         *  InitializeRaceSeriesSchedule + InitializeFrontendDisplayModeState
         *  directly with no SetFrontendScreen.]
         * Without this branch the port falls through to the generic
         * td5_frontend_set_screen(s_return_screen) at the bottom (which case 4
         * OK sets to TRACK_SELECTION), forcing cup users into a track picker
         * the original game never showed. The cup schedule track index lives
         * at s_cup_schedules[game_type-1][race_within_series] (CONFIRMED @
         * 0x464098, see s_cup_schedules definition above). */
        if (s_selected_game_type >= 1 && s_selected_game_type <= 6 &&
            !s_two_player_mode &&
            s_return_screen == TD5_SCREEN_TRACK_SELECTION) {
            int sched_idx = s_selected_game_type - 1;
            s_selected_car = actual_car;

            /* [CUP TRACK SELECT 2026-06-25] When the picker is enabled, the player
             * chooses one track per race in the cup (one at a time) on the forked
             * TD5_SCREEN_CUP_TRACK_SELECT screen instead of the game auto-assigning
             * the fixed schedule. Only at the START of the cup (race 0); races 2..N
             * advance straight from the results menu and read the chosen list in
             * frontend_init_race_schedule. Knob off → faithful auto-schedule below. */
            if (frontend_cup_track_select_on() && s_race_within_series == 0) {
                int n = frontend_cup_race_count(s_selected_game_type);
                if (n < 1) n = 1;
                s_cup_user_count  = n;
                s_cup_pick_index  = 0;
                s_cup_user_active = 0;   /* set on commit, after all races picked */
                s_cup_pick_is_mp  = 0;   /* single-player cup */
                TD5_LOG_I(LOG_TAG,
                          "CarSelect: cup game_type=%d -> track picker (%d races to choose)",
                          s_selected_game_type, n);
                td5_frontend_set_screen(TD5_SCREEN_CUP_TRACK_SELECT);
                return;
            }

            /* Faithful: predefined cup schedule, skip track select. */
            if (s_race_within_series >= 0 && s_race_within_series < 13) {
                int sched_track = s_cup_schedules[sched_idx][s_race_within_series];
                if (sched_track >= 0 && sched_track != 99) {
                    s_selected_track = sched_track;
                }
            }
            TD5_LOG_I(LOG_TAG,
                      "CarSelect: cup game_type=%d race=%d track=%d -> skip track select",
                      s_selected_game_type, s_race_within_series, s_selected_track);
            /* [CONSOLIDATION 2026-07-21] The faithful cup has no track-select, so
             * insert RACE OPTIONS as the pre-launch step — but only BEFORE the
             * first race (races 2..N advance straight from the results menu and
             * must not re-prompt). OK launches; BACK returns to car-select. */
            if (s_race_within_series == 0) {
                raceopts_open(TD5_SCREEN_CAR_SELECTION, 1, RO_BACK_PARENT);
                return;
            }
            frontend_init_race_schedule();
            frontend_init_display_mode_state();
            return;
        }

        /* Single-player drag CarSelect — ONE car [DIVERGENCE FROM ORIGINAL].
         * The original ran a 2-pass CarSelect here [CONFIRMED @ 0x0040f744]:
         * game_type==7 (=drag race there) && pass_marker==0 -> re-enter CarSelect
         * with pass_marker=1, showing "CAR 2", so the user hand-picked BOTH the
         * player's and the rival's car in what is a single-player race.
         *
         * [SP DRAG ONE CAR 2026-08-19] The port drops that second pass: single
         * player means you pick YOUR car and the AI rivals are filled by the normal
         * opponent path (td5_fe_mp_setup.c no longer force-seeds slot 1 with
         * s_p2_car for game_type 9). Picking a second car is a multiplayer concern
         * — MP DRAG RACE (mode config screen 36 -> per-player car select) is where
         * more than one human car gets chosen. This also lets the SP drag field
         * scale past 2 cars via the new LANES row on RACE OPTIONS.
         *
         * Port convention: case 4 OK sets s_return_screen=TRACK_SELECTION while
         * case 5 Back sets RACE_TYPE_MENU — only fire on OK. */
        if (g_td5.drag_race_enabled &&
            s_return_screen == TD5_SCREEN_TRACK_SELECTION) {
            /* Keep s_p1_car/paint in sync for any consumer that still reads the
             * stashed player pick, and hard-clear the pass marker so a stale 1
             * (e.g. from an aborted MP/two-player flow) can't resurrect the
             * "CAR 2" caption on the next entry. */
            s_p1_car   = actual_car;
            s_p1_paint = s_selected_paint;
            s_drag_carselect_pass = 0;
            TD5_LOG_I(LOG_TAG,
                      "CarSelect: SP drag single-car PLAYER car=%d -> RACE OPTIONS "
                      "(opponent cars are AI-filled)", s_p1_car);
            /* [CONSOLIDATION 2026-07-21] SP drag has no track-select — insert
             * RACE OPTIONS as the pre-launch step. OK launches; BACK returns to
             * this car-select (RO_BACK_PARENT), which is now the only car pick. */
            raceopts_open(TD5_SCREEN_CAR_SELECTION, 1, RO_BACK_PARENT);
            return;
        }

        /* Single-player: OK → track selection, Back → return screen */
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
    }
        break;

    default:
        s_inner_state = 7;
        break;
    }
}

/* Is the menu-selected track a CIRCUIT (laps meaningful) or point-to-point (no
 * laps)? Determined WITHOUT loading the race — LEVELINF.DAT isn't read until race
 * init — so:
 *   - TD6 tracks: the registry is authoritative (finish_span>0 = P2P, ==0 =
 *     circuit), matching the same source the in-race lap counter now uses.
 *   - Native TD5 tracks: circuit tracks ship NO reverse strip (forward-only) and
 *     P2P tracks DO, so reverse-data presence is an exact proxy (consistent with
 *     the Direction-toggle model and the per-track shipped data).
 * Random / 2P "?" (slot<0) defaults to circuit so the Laps row stays available. */
static int frontend_track_is_circuit(int track_slot) {
    if (track_slot < 0) return 1;
    int td6_level = td5_asset_td6_level_for_slot(track_slot);
    if (td6_level > 0)
        return td5_asset_td6_finish_span_for_level(td6_level) > 0 ? 0 : 1;
    return td5_asset_track_has_reverse(track_slot) ? 0 : 1;
}

/* Hide/show the "Laps" selector for the currently selected track — shown on
 * circuit (lap) tracks, hidden on point-to-point ones (which finish at the line,
 * ignoring the lap count).
 * [LAPS 2026-07-04] The old has_reverse proxy (frontend_track_is_circuit) was
 * wrong for reverse-capable lap circuits like Newcastle (a circuit that also has
 * reverse data → it was mis-classified P2P and LAPS hidden). Native TD5 tracks now
 * use the authoritative LEVELINF circuit flag (td5_asset_track_is_circuit — the
 * same DWORD the race reads for g_td5.track_type), so LAPS shows on true circuits
 * and stays hidden on genuine point-to-point tracks. Migrated TD6 tracks keep the
 * reliable finish-span gating (frontend_track_is_circuit's TD6 branch). Called on
 * entry + track change; the vertical nav, ◄► arrows and value draw all skip a
 * hidden button, exactly like the Direction toggle. */
static void frontend_update_laps_button_visibility(int laps_btn_idx) {
    if (laps_btn_idx < 0 || laps_btn_idx >= s_button_count) return;
    int show;
    if (s_selected_track < 0)
        show = 1;                                             /* random/unset: keep the row */
    else if (td5_trackgen_is_geo_slot(s_selected_track))
        show = 0;   /* [F11b] the city sprint or the point-to-point strip; no level09x LEVELINF needed */
    else if (td5_asset_td6_level_for_slot(s_selected_track) > 0)
        show = frontend_track_is_circuit(s_selected_track);   /* TD6: reliable finish-span */
    else
        show = td5_asset_track_is_circuit(s_selected_track);  /* TD5: LEVELINF circuit flag */
    s_buttons[laps_btn_idx].hidden   = !show;
    s_buttons[laps_btn_idx].disabled = !show;
    TD5_LOG_I(LOG_TAG, "Laps row: track=%d show=%d", s_selected_track, show);
    /* Don't leave the highlight parked on a now-hidden row. */
    if (!show && s_selected_button == laps_btn_idx) s_selected_button = 0;
}

/* [CONSOLIDATION 2026-07-21] frontend_update_difficulty_button_visibility and
 * frontend_update_police_button_visibility were removed: their per-mode hide
 * logic (0 opponents / Quick Race / cop chase) now lives in the dynamic RACE
 * OPTIONS availability matrix (td5_raceopts_row_available, td5_frontend.c), the
 * only place that consumed them once every option row moved off track-select. */

static void frontend_update_direction_button_visibility(int dir_btn_idx, int manage_label) {
    if (dir_btn_idx < 0 || dir_btn_idx >= s_button_count) return;
    int has_reverse = (s_selected_track < 0)
                      ? 1
                      : td5_asset_track_has_reverse(s_selected_track);
    /* Diagnostic: per-track Direction-toggle decision. has_reverse is driven by
     * reverse-asset presence (STRIPB.DAT + LEFTB/RIGHTB.TRK) — TD6 tracks and TD5
     * P2P show the toggle; TD5 circuit tracks (no STRIPB) hide it. */
    TD5_LOG_I(LOG_TAG,
              "Direction toggle: track=%d level=%d has_reverse=%d -> %s",
              s_selected_track,
              (s_selected_track >= 0) ? td5_asset_level_number(s_selected_track) : -1,
              has_reverse, has_reverse ? "SHOWN" : "hidden");
    s_buttons[dir_btn_idx].hidden   = !has_reverse;
    s_buttons[dir_btn_idx].disabled = !has_reverse;
    if (!has_reverse) {
        s_track_direction = 0;
        if (manage_label) {
            strncpy(s_buttons[dir_btn_idx].label, SNK_ForwardsButTxt, sizeof(s_buttons[dir_btn_idx].label) - 1);
            s_buttons[dir_btn_idx].label[sizeof(s_buttons[dir_btn_idx].label) - 1] = '\0';
        }
        /* Don't leave the highlight focus parked on the now-hidden button. */
        if (s_selected_button == dir_btn_idx) s_selected_button = 0;
    }
}

/* [CUP TRACK SELECT 2026-06-25] Knob: route single-player cups through the forked
 * multi-track picker (choose one track per race) instead of the faithful fixed
 * schedule. Default ON; TD5RE_CUP_TRACK_SELECT=0 restores the byte-faithful
 * auto-schedule + skip-track-select behaviour. Cached so the per-OK check is cheap. */
static int frontend_cup_track_select_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_CUP_TRACK_SELECT");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "Cup track-select picker %s (TD5RE_CUP_TRACK_SELECT=%s)",
                  v ? "ENABLED" : "disabled (faithful auto-schedule)", e ? e : "default");
    }
    return v;
}

/* ===== RACE OPTIONS screen (PORT ENHANCEMENT 2026-07-04) ====================
 * The track-select column used to carry every per-race option row inline
 * (OPPONENTS / LAPS / TRAFFIC / POLICE / DIFFICULTY / DYNAMICS). They are now
 * consolidated onto a dedicated RACE OPTIONS screen opened by a "RACE OPTIONS"
 * button, which ALSO exposes four options that previously lived only on the Game
 * Options screen: CHECKPOINT TIMERS, POWER-UPS, CAR TOUGHNESS and DEFORMATION.
 * LAPS stays on the main column (track-dependent — circuit only).
 *
 * The screen is registered at TD5_SCREEN_RACE_OPTIONS (Screen_RaceOptions) and
 * REUSES the track-select backdrop: it is entered via td5_frontend_set_screen
 * (which preserves the inherited full-canvas background) and is excluded from the
 * gallery slideshow like track-select, so it reads as part of that flow. Its
 * label/value/cycle model lives in td5_frontend.c (td5_raceopts_*). No RE basis —
 * a port-only UX consolidation. ============================================ */

/* Which screen opened RACE OPTIONS (track-select 21/43, or a car-select for the
 * pre-launch-step modes), so OK / BACK / ESC return to the right one. */
static int s_raceopts_parent = TD5_SCREEN_TRACK_SELECTION;
/* [CONSOLIDATION 2026-07-21] RACE OPTIONS is also inserted as the pre-launch step
 * for modes with no track-select (SP/MP drag, faithful SP cup). launch_after=1 =>
 * OK launches the race directly instead of returning to the parent. back_mode
 * customises BACK (SP drag re-enters the opponent car-select pass).
 * s_returning_from_raceopts is a transient one-shot the MP-drag TrackSelection
 * chokepoint consumes to avoid a BACK re-entry loop. */
static int s_raceopts_launch_after   = 0;
static int s_raceopts_back_mode      = RO_BACK_PARENT;
static int s_returning_from_raceopts = 0;

static void raceopts_open(int parent_screen, int launch_after, int back_mode) {
    s_raceopts_parent         = parent_screen;
    s_raceopts_launch_after   = launch_after;
    s_raceopts_back_mode      = back_mode;
    s_returning_from_raceopts = 0;
    frontend_play_sfx(3);
    td5_frontend_set_screen(TD5_SCREEN_RACE_OPTIONS);
}

/* Build the main track-select column: TRACK / DIRECTION / LAPS / RACE OPTIONS /
 * OK / BACK. Used on screen init (case 0) and on return from RACE OPTIONS.
 * Resets the shared button set first, exactly like td5_gameopts_build_page()
 * does for its page flip.
 * [W3 2026-09-29] No randomize chip any more — randomizing is the R key / pad X
 * shortcut, advertised by the hint frontend_render_trksel_hints() draws. */
static void trksel_build_main_buttons(void) {
    frontend_reset_buttons();
    frontend_create_button(SNK_TrackButTxt,       120,  97, 224, 32); /* 0: Track (◄►)          */
    frontend_create_button(SNK_ForwardsButTxt,    120, 132, 224, 32); /* 1: Direction toggle     */
    frontend_create_button(SNK_LapsButTxt,        120, 167, 224, 32); /* 2: Laps (◄►, circuit)   */
    frontend_create_button(SNK_RaceOptionsButTxt, 120, 344, 224, 32); /* 3: RACE OPTIONS -> screen (just above OK/BACK) */
    frontend_create_button(SNK_OkButTxt,          120, 386,  96, 32); /* 4: OK                    */
    if (s_flow_context != 2)                                          /* Quick Race: no Back      */
        frontend_create_button(SNK_BackButTxt,    232, 386, 112, 32); /* 5: Back                  */
    /* [AUTOTRACK R2 item 25] AUTO TRACK OPTIONS, shown ONLY while the
     * AUTO-GENERATED slot is the current pick -- the generator knobs mean
     * nothing on a shipped track. Created AFTER the fixed rows so indices 0..5
     * stay stable for the handlers that test them by number.
     * [AUTO TRACK STUDIO TRACK-SELECT 2026-09-12] Create it UNCONDITIONALLY (like
     * the Quick Race chip) and let frontend_trksel_refresh_auto_btn() show/hide it,
     * so it appears the instant the auto slot is cycled onto -- not only after a
     * RACE OPTIONS round-trip. */
    /* [ROUND 1030 A2] Labelled SETTINGS: it only ever shows under the
     * AUTO-GENERATED TRACK entry, which already names what it configures. */
    s_trksel_auto_btn = frontend_create_button(TR("SETTINGS"),
                                               120, 306, 224, 32);
    frontend_trksel_refresh_auto_btn();

    /* [GEO GENERATOR 2026-10-07] GEOSPATIAL TRACK GENERATOR. Sits in the empty
     * band between LAPS (167..199) and the STUDIO row (306), at the standard
     * FE_MENU_BTN_X / FE_MENU_BTN_W so the column stays aligned under the
     * title. The label is long for a 224-wide frame; the shared button loop
     * condenses it (fe_fit_text_scale, floor 0.55) rather than clipping, so
     * Mariano's wording survives intact instead of being abbreviated. */
    s_trksel_geo_btn = frontend_create_button(TR("SPRINT / CIRCUIT"),
                                              120, 306, 224, 32);
    /* [ROUND 1026 L] Hidden unless the GEOSPATIAL entry is the pick (see
     * frontend_geo_entry_slot). It takes the STUDIO chip's row (306) so the two
     * selectors carry their options button in the same place. */
    frontend_trksel_refresh_geo_btn();

    s_trksel_dyn_btn = -1;   /* DYNAMICS moved onto the RACE OPTIONS screen */
    /* Track-dependent row visibility (Direction hidden on forward-only tracks,
     * Laps hidden on point-to-point tracks) — same helpers, new indices. */
    frontend_update_direction_button_visibility(1, 1);
    if (!s_buttons[1].hidden) {   /* reflect the live direction (rebuild after a toggle) */
        strncpy(s_buttons[1].label, s_track_direction ? SNK_BackwardsButTxt : SNK_ForwardsButTxt,
                sizeof(s_buttons[1].label) - 1);
        s_buttons[1].label[sizeof(s_buttons[1].label) - 1] = '\0';
    }
    frontend_update_laps_button_visibility(2);
    frontend_random_track_rows(1, 2);   /* [round UB] RANDOM: no DIRECTION row */
}

/* Commit the RACE OPTIONS the launched race reads from g_td5.ini (POWER-UPS +
 * CAR TOUGHNESS/DEFORMATION are read from g_td5.ini.* directly by td5_arcade.c /
 * td5_damage.c), keep TRAFFIC/POLICE/DYNAMICS/CHECKPOINTS in sync, and persist —
 * mirrors the Game Options OK. Per-race DIFFICULTY (s_race_difficulty) + OPPONENTS
 * stay live-only, committed at the track-select OK. */
static void raceopts_commit_persist(void) {
    g_td5.ini.checkpoint_timers    = s_game_option_checkpoint_timers;
    g_td5.ini.traffic              = s_game_option_traffic;
    if (g_td5.ini.traffic < 0) g_td5.ini.traffic = 0;
    if (g_td5.ini.traffic > TD5_TRAFFIC_VOLUME_COUNT - 1)
        g_td5.ini.traffic = TD5_TRAFFIC_VOLUME_COUNT - 1;
    g_td5.ini.cops                 = s_game_option_cops;
    g_td5.ini.car_damage_deform    = s_game_option_car_deform;
    /* [RACE OPTIONS CONSOLIDATION 2026-07-21] absorbed the remaining GAME OPTIONS
     * fields (3D collisions, DAMAGE, lane assist, tutorial overlay — preserving a
     * dev "force every race" (2)). Mirrors td5_gameopts_commit. */
    g_td5.ini.collisions           = s_game_option_collisions;
    /* [DAMAGE MERGE 2026-09-29] The one DAMAGE row (0=OFF 1=LOW 2=MEDIUM 3=HIGH)
     * writes THREE fields: the master switch, its HUD-bar/wreck mirror, and
     * CarToughness — which runs the other way round (0=Low toughness = takes the
     * most damage), so level L maps to toughness 3-L. OFF also parks toughness at
     * its own 3=Off value so either kill switch alone disables the module
     * (td5_damage_enabled ORs them). Inverse of raceopts_damage_level_from_ini. */
    {
        int lvl = s_game_option_car_damage;
        if (lvl < 0) lvl = 0;
        if (lvl > 3) lvl = 3;
        g_td5.ini.car_damage           = (lvl > 0) ? 1 : 0;
        g_td5.ini.car_damage_bar       = (lvl > 0) ? 1 : 0;
        g_td5.ini.car_damage_toughness = (lvl > 0) ? (3 - lvl) : 3;
    }
    g_td5.ini.lane_assist          = s_game_option_laneassist ? 1 : 0;
    /* [AI MODEL 2026-09-29] Commit the opponent-AI mode choice (CLASSIC/SMART).
     * The row only ever holds 0 or 1; DRIVER (2) is INI/env-only and a value of
     * 2 loaded from the INI is clamped to SMART when the row is seeded, so this
     * commit can never silently demote a deliberate --AIModel=2 mid-session
     * without the player opening RACE OPTIONS. */
    g_td5.ini.ai_model             = (s_game_option_ai_model >= 1) ? 1 : 0;
    g_td5.ini.tutorial_overlay     = s_game_option_tutorial
        ? (g_td5.ini.tutorial_overlay >= 2 ? 2 : 1) : 0;
    /* [RACE OPTIONS CONSOLIDATION 2026-07-21] RACE OPTIONS is now the ONLY
     * difficulty control: the per-race tier the row edits (s_race_difficulty)
     * becomes authoritative — mirror it into the global option (read by
     * ConfigureGameTypeFlags for single race) + persist it. The track-select OK
     * still copies s_race_difficulty into g_td5.difficulty_tier. */
    s_game_option_difficulty       = s_race_difficulty;
    g_td5.ini.difficulty           = s_race_difficulty;
    td5_ini_persist_options();
    TD5_LOG_I(LOG_TAG,
              "RaceOpts commit: opp=%d traffic=%d cops=%d diff=%d "
              "cp=%d dmg=%d(tough=%d) deform=%d coll=%d lane=%d tut=%d "
              "ai_model=%d catchup=%d",
              s_num_ai_opponents, s_game_option_traffic, s_game_option_cops,
              s_race_difficulty,
              s_game_option_checkpoint_timers,
              s_game_option_car_damage, g_td5.ini.car_damage_toughness,
              s_game_option_car_deform,
              s_game_option_collisions,
              s_game_option_laneassist, s_game_option_tutorial,
              g_td5.ini.ai_model, td5_save_get_catchup_assist());
}

/* Leave RACE OPTIONS via OK. Options are edited live (always persisted). When
 * opened as a pre-launch step (launch_after) OK launches the race directly;
 * otherwise it returns to the parent track-select screen. */
static void raceopts_ok(void) {
    raceopts_commit_persist();
    frontend_play_sfx(5);
    if (s_raceopts_launch_after) {
        s_raceopts_launch_after = 0;   /* one-shot */
        TD5_LOG_I(LOG_TAG, "RaceOpts: OK -> launch race (pre-launch step)");
        frontend_init_race_schedule();
        frontend_init_display_mode_state();
        return;
    }
    td5_frontend_set_screen((TD5_ScreenIndex)s_raceopts_parent);
}

/* Leave RACE OPTIONS via BACK / ESC. Persists (no cancel/discard), then returns
 * to the parent — except SP drag, where BACK re-enters the opponent car-select
 * pass (reseeding the cursor from the stored opponent car, like the pass-1->2
 * seed). Sets the transient s_returning_from_raceopts flag so the MP-drag
 * TrackSelection chokepoint launches instead of re-opening RACE OPTIONS. */
static void raceopts_back(void) {
    int was_launch = s_raceopts_launch_after;   /* pre-launch step? */
    raceopts_commit_persist();
    frontend_play_sfx(5);
    s_raceopts_launch_after = 0;
    /* [SP DRAG ONE CAR 2026-08-19] RO_BACK_DRAG_OPPONENT is no longer produced —
     * SP drag has a single car pick, so BACK from its pre-launch RACE OPTIONS is a
     * plain RO_BACK_PARENT return to car-select. The mode is kept as a defensive
     * alias (any stale value falls through to the parent return below). */
    if (s_raceopts_back_mode == RO_BACK_DRAG_OPPONENT)
        s_raceopts_back_mode = RO_BACK_PARENT;
    /* Arm the TrackSelection chokepoint's re-entry guard ONLY when returning from
     * a pre-launch step (MP drag) — a plain track-select overlay BACK must not
     * leave the flag set for a later drag setup to misread. */
    s_returning_from_raceopts = was_launch ? 1 : 0;
    td5_frontend_set_screen((TD5_ScreenIndex)s_raceopts_parent);
}

/* Build the RACE OPTIONS mode context from the live frontend state so the model
 * shows only the rows this mode needs. MP variant discrimination uses
 * mp_mode_config.mode (the SP menu's s_selected_game_type is not reliably stamped
 * for MP cop-chase/drag); SP uses s_selected_game_type (TD5_GameType). */
/* [MP OPPONENTS DEFAULT 0 2026-09-29] One-shot per MP session: the AI OPPONENTS
 * row defaults to 0 in multiplayer (human-vs-human unless rivals are asked for),
 * while single player keeps its 5. Latched so re-opening RACE OPTIONS inside the
 * same MP session does NOT stomp a count the player just chose; cleared whenever
 * the ctx is single-player again, so the next MP session re-seeds. */
static int s_mp_opponents_seeded = 0;

static void raceopts_build_ctx(TD5_RaceOptsCtx *ctx) {
    int any_mp = (s_mp_simul || s_network_active);
    int is_mp  = any_mp || s_mp_flow;
    int mode   = g_td5.mp_mode_config.mode;
    memset(ctx, 0, sizeof *ctx);
    if (!is_mp) {
        s_mp_opponents_seeded = 0;
    } else if (!s_mp_opponents_seeded) {
        s_mp_opponents_seeded = 1;
        s_num_ai_opponents    = 0;
        TD5_LOG_I(LOG_TAG, "RaceOpts: MP session -> AI OPPONENTS seeded to 0");
    }
    /* [SP DRAG OPPONENTS 2026-08-19] On the SP drag strip the opponent count is
     * also the lane count, so sanitize it into the drag-legal [1,7] band BEFORE
     * the row model snapshots it. Without this, a 0 carried over from a previous
     * race would ask for a 1-car field -- td5_game_drag_field_size() floors that
     * to 2 lanes while the schedule assigns no AI car to slot 1, reproducing the
     * old "fully-prepared but inert car parked at the strip start" bug. */
    if (!(is_mp || s_mp_flow) && s_selected_game_type == 9) {
        if (s_num_ai_opponents < 1) s_num_ai_opponents = 1;
        if (s_num_ai_opponents > 7) s_num_ai_opponents = 7;
    }
    ctx->game_type     = s_selected_game_type;
    ctx->opponents     = s_num_ai_opponents;
    ctx->is_mp         = is_mp ? 1 : 0;
    ctx->mp_mode       = mode;
    ctx->is_net        = s_network_active ? 1 : 0;
    ctx->is_quick_race = (s_flow_context == 2) ? 1 : 0;
    /* [QUICK RACE DEBUG 2026-07-21] END AT CHKPT is point-to-point only. Frontend
     * hint via the LEVELINF circuit flag; the race tick re-guards on g_track_is_circuit. */
    ctx->is_circuit    = td5_asset_track_is_circuit(s_selected_track) ? 1 : 0;
    if (is_mp) {
        ctx->is_cup        = (mode == TD5_MP_MODE_CUP);
        ctx->is_cop_chase  = (mode == TD5_MP_MODE_COP_CHASE);
        ctx->is_drag       = (mode == TD5_MP_MODE_DRAG_RACE);
        ctx->is_time_trial = 0;
    } else {
        ctx->is_cup        = (s_selected_game_type >= 1 && s_selected_game_type <= 6);
        ctx->is_time_trial = (s_selected_game_type == 7);
        ctx->is_cop_chase  = (s_selected_game_type == 8);
        ctx->is_drag       = (s_selected_game_type == 9);
    }
}

/* Dedicated RACE OPTIONS screen (registered at TD5_SCREEN_RACE_OPTIONS). Reuses
 * the track-select backdrop (inherited via set_screen; excluded from the gallery
 * in td5_frontend.c). The shared title path draws "RACE OPTIONS"; the per-page
 * option values + ◄► arrows are drawn by the td5_frontend.c render dispatch.
 * [CONSOLIDATION 2026-07-21] Rows + pagination are driven by the dynamic model
 * (td5_raceopts_* in td5_frontend.c): only the rows this game mode needs are
 * shown, paginated when >RO_ROWS_PER_PAGE visible. */
void Screen_RaceOptions(void) {
    switch (s_inner_state) {
    case 0: { /* init: snapshot the mode ctx, build the filtered first page */
        TD5_RaceOptsCtx ctx;
        raceopts_build_ctx(&ctx);
        td5_raceopts_set_ctx(&ctx);
        td5_raceopts_build_page();
        frontend_set_cursor_visible(1);
        s_return_screen   = s_raceopts_parent;   /* ESC / central back returns here */
        s_selected_button = 0;
        s_anim_complete   = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        TD5_LOG_I(LOG_TAG, "RaceOptions: init (parent=%d gt=%d mp=%d mode=%d opp=%d)",
                  s_raceopts_parent, ctx.game_type, ctx.is_mp, ctx.mp_mode, ctx.opponents);
        break;
    }
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3: /* slide-in */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4: case 5:
        s_inner_state = 6;
        break;
    case 6: /* interactive: cycle options / OK / BACK / PREV / NEXT */
        /* [R9] While the SPAN OFFSET numeric field is open, digits/backspace/Enter/
         * ESC drive it and ALL other RACE OPTIONS input (nav, cycle, OK/BACK) is
         * swallowed so typing isn't disrupted. */
        if (td5_raceopts_span_edit_tick())
            break;
        /* ESC / gamepad-B: persist + return. Consumed HERE (screen dispatch runs
         * before the central back handler), which would otherwise navigate without
         * persisting; frontend_check_escape() is single-consume per frame so the
         * central handler no-ops afterwards. */
        if (frontend_check_escape()) {
            raceopts_back();
            break;
        }
        if (s_input_ready) {
            int delta     = frontend_option_delta();
            int row_count = td5_raceopts_row_count();
            int active    = (s_button_index >= 0) ? s_button_index : s_selected_button;
            /* LEFT/RIGHT cycles the focused option row's value. */
            if (delta != 0 && active >= 0 && active < row_count) {
                int opt = td5_raceopts_row_option(active);
                if (opt >= 0) {
                    td5_raceopts_cycle(opt, delta);
                    frontend_play_sfx(2);
                    /* OPPONENTS gates the DIFFICULTY row live — rebuild the list.
                     * OPPONENTS is always the first row, so focus stays put. */
                    if (opt == RO_OPPONENTS) {
                        td5_raceopts_update_opponents(s_num_ai_opponents);
                        td5_raceopts_build_page();
                        s_selected_button = active;
                    }
                }
            }
            /* A/Enter activations: OK/BACK persist + exit; PREV/NEXT flip the page.
             * (prev/next ids are -1 on a single page, never matching a real index.) */
            if (s_button_index >= 0) {
                /* [R9] Enter on the SPAN OFFSET row opens the numeric text editor
                 * (type a big offset directly instead of +-1 arrow cycling). */
                if (s_button_index < row_count &&
                    td5_raceopts_row_option(s_button_index) == RO_SPAN_OFFSET) {
                    td5_raceopts_span_edit_begin();
                } else
                if (s_button_index == td5_raceopts_ok_btn()) {
                    raceopts_ok();
                } else if (s_button_index == td5_raceopts_back_btn()) {
                    raceopts_back();
                } else if (s_button_index == td5_raceopts_prev_btn()) {
                    if (td5_raceopts_page_prev()) frontend_play_sfx(2);
                } else if (s_button_index == td5_raceopts_next_btn()) {
                    if (td5_raceopts_page_next()) frontend_play_sfx(2);
                }
            }
        }
        break;
    }
}

/* ===== AUTO TRACK OPTIONS screen (PORT ENHANCEMENT, autotrack R2 item 25) ===
 * The procedural generator has ~48 TD5RE_AUTOTRACK_* knobs and every one of them
 * needed an environment variable and a relaunch. This exposes the dozen a player
 * would actually turn, and only where they mean something: the screen is reached
 * from track-select ONLY while the AUTO-GENERATED slot is the current pick.
 *
 * The knobs are ENV VARS, not INI fields, so the rows write them back with
 * _putenv_s (the same mechanism td5_rt.c uses for the RT tiers). That is enough
 * because td5_env_int/td5_env_flag_* call getenv on every read and never cache,
 * and because the generator reads them in td5_trackgen_regenerate, which runs at
 * race launch -- i.e. always after this screen has been left. Nothing here needs
 * to regenerate eagerly, and deliberately does not: rebuilding a 1800-span track
 * on every arrow press would stall the menu.
 *
 * NOT persisted to the INI on purpose. These are per-session generator settings,
 * and an INI round-trip would also have to defend against a stale env var set on
 * the command line for an A/B, which is the documented way to drive them.
 *
 * LAYOUT: 12 selector rows do not fit the standard 97/40 button grid (row 11
 * would land at 537, off a 480-line screen). Follows the LIGHTING OPTIONS
 * precedent instead, which solved the same problem with a tighter base/step. */
#define AT_BASE_Y 62
#define AT_STEP_Y 32
/* Rows shown at once. The section selector takes the top slot, so a section
 * may hold at most AT_VIS_ROWS entries; row AT_VIS_ROWS-1 lands at
 * 62 + 32*9 = 350, leaving the action row and the OK button on screen. */
#define AT_VIS_ROWS 9

/* Sections. The generator exposes ~100 knobs; these seven group the ones that
 * change how a track FEELS. The ~190 per-round R7_/R12_/R13_ toggles are
 * regression fixes, not creative settings, and are deliberately not here --
 * they stay at their defaults where the rounds that added them left them. */
typedef enum {
    AT_SECT_ROUTE = 0,
    AT_SECT_TERRAIN,
    AT_SECT_STRUCTURES,
    AT_SECT_CITY,
    AT_SECT_JUNCTIONS,
    AT_SECT_NATURE,
    AT_SECT_MOOD,
    AT_SECT_COUNT
} AT_Section;

static const char *const k_at_sect_n[AT_SECT_COUNT] = {
    "ROUTE", "TERRAIN", "STRUCTURES", "CITY", "JUNCTIONS", "NATURE", "MOOD"
};

/* Row kinds. SEED is the one free-text field; everything else cycles a fixed
 * list of values. */
typedef enum { AT_KIND_OPTION = 0, AT_KIND_SEED } AT_Kind;

/* A row is a label, an env knob, and the discrete values it cycles through.
 * Values are the literal integers written to the knob, so the option list and
 * the knob's own clamp range can never drift apart.
 *
 * `def` MUST match what the generator does when the knob is unset. Getting it
 * wrong makes the screen lie: at_row_index falls back to def, so a row whose
 * def says 0 while the generator reads the knob with td5_env_flag_on displays
 * OFF for a feature that is actually ON. GUARDRAILS and REAL TEXTURES shipped
 * with exactly that defect; every def below is checked against its call site. */
typedef struct {
    unsigned char sect;
    unsigned char kind;
    const char *label;
    const char *knob;            /* NULL = composite row, handled by index */
    const int  *values;
    const char *const *names;
    int         n;
    int         def;             /* value the generator uses when unset */
} AT_Row;

static const int  k_at_len_v[]  = { 600, 1200, 1800, 2400, 3000 };
static const char *const k_at_len_n[] = { "SHORT", "MEDIUM", "LONG",
                                          "VERY LONG", "MARATHON" };
/* [R21] How often a section changes its lane count -- replaces the old LANES
 * row, which set one count for the whole track. Values must match
 * k_tgr_lanepct_v in td5_trackgen.c; the arity check at screen entry asserts
 * the counts agree. */
static const int  k_at_lanepct_v[] = { 0, 15, 35, 60, 85 };
static const char *const k_at_lanepct_n[] = { "UNIFORM", "RARE", "SOME",
                                              "OFTEN", "CONSTANT" };
static const int  k_at_elev_v[] = { 0, 3000, 6000, 12000, 20000 };
static const char *const k_at_elev_n[] = { "FLAT", "LOW", "MEDIUM",
                                           "HIGH", "EXTREME" };
/* TWISTINESS is a composite: one pick drives the three section-mix knobs. A
 * player thinking "I want a twisty track" should not have to balance three
 * percentages by hand, and three independent rows also let them be set to a mix
 * the picker cannot honour. */
static const char *const k_at_twist_n[] = { "GENTLE", "BALANCED", "TWISTY",
                                            "EXTREME" };
static const int k_at_twist_mix[4][3] = {   /* straight, curve, acute */
    { 60, 35,  5 },
    { 35, 40, 15 },   /* the generator's shipped default */
    { 20, 45, 35 },
    { 10, 40, 50 }
};
/* [R21] The explicit third RANDOM value is GONE: every row now gets RANDOM as
 * a virtual index 0, and keeping this one would have listed it twice. The knob
 * still accepts its long-standing 2 to mean "roll it" -- the registry owns
 * that rule, which is why at_row_index asks it rather than testing values
 * here. The row's `def` stays 2 for the same reason: pre-R21, unset ALREADY
 * meant random for this one row, so there is no legacy constant to pin. */
static const int  k_at_night_v[] = { 0, 1 };
static const char *const k_at_night_n[] = { "DAY", "NIGHT" };
static const int  k_at_blend_v[] = { 0, 10, 20, 40 };
static const char *const k_at_blend_n[] = { "SHARP", "SHORT", "NORMAL", "LONG" };
static const int  k_at_off_on_v[] = { 0, 1 };
static const char *const k_at_off_on_n[] = { "OFF", "ON" };

/* [GEOMLIB] ROAD SURFACE. Must stay the same arity as k_tgr_roadset_v in
 * td5_trackgen.c -- the arity check at screen entry asserts it. PROCEDURAL is
 * what the generator has always drawn; REAL N picks the Nth curated shipped
 * road page of whichever surface class each biome asks for. */
static const int  k_at_roadset_v[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8 };
static const char *const k_at_roadset_n[] = { "PROCEDURAL",
                                              "REAL 1", "REAL 2", "REAL 3",
                                              "REAL 4", "REAL 5", "REAL 6",
                                              "REAL 7", "REAL 8" };

/* --- ROUTE ------------------------------------------------------------- */
static const int  k_at_dual_v[] = { 0, 5, 10, 20, 35 };
static const char *const k_at_dual_n[] = { "NONE", "RARE", "SOME", "OFTEN",
                                           "CONSTANT" };
static const int  k_at_safe_v[] = { 120, 150, 180, 240, 320 };
static const char *const k_at_safe_n[] = { "TIGHT", "NARROW", "STANDARD",
                                           "WIDE", "SWEEPING" };
static const int  k_at_grade_v[] = { 0, 60, 120, 160, 200 };
static const char *const k_at_grade_n[] = { "FLAT", "GENTLE", "STANDARD",
                                            "STEEP", "SEVERE" };
/* [merge 2026-09-03] Branch-gain and branch-min-length rows: the value/label
 * tables were authored but no STUDIO row was wired to them, so they are dead
 * data today. Kept rather than deleted (they are the intended rows' contents)
 * and marked with the file-local unused idiom used elsewhere in the port
 * (td5_render.c, td5_save.c), so the no-new-warnings ratchet stays clean until
 * the rows are added. */
static const int  k_at_bgain_v[] __attribute__((unused)) = { 0, 1, 2, 3, 4 };
static const char *const k_at_bgain_n[] __attribute__((unused)) = { "0", "1", "2", "3", "4" };
static const int  k_at_bmin_v[] __attribute__((unused)) = { 8, 16, 24, 60, 120 };
static const char *const k_at_bmin_n[] __attribute__((unused)) = { "TINY", "SHORT", "STANDARD",
                                           "LONG", "VERY LONG" };
static const int  k_at_runoff_v[] = { 0, 50, 100, 200, 400 };
static const char *const k_at_runoff_n[] = { "NONE", "SHORT", "STANDARD",
                                             "LONG", "VERY LONG" };
/* --- TERRAIN ----------------------------------------------------------- */
static const int  k_at_reach_v[] = { 30000, 80000, 160000, 300000 };
static const char *const k_at_reach_n[] = { "NEAR", "MEDIUM", "FAR",
                                            "VERY FAR" };
/* --- STRUCTURES -------------------------------------------------------- */
static const int  k_at_rail_v[] = { 20, 35, 50, 90, 160 };
/* "BENDS ONLY" and not "TIGHT BENDS ONLY": with the '~' marker the value
 * column fits ~12 characters before it reaches the preview panel. */
static const char *const k_at_rail_n[] = { "EVERYWHERE", "FREQUENT",
                                           "STANDARD", "SPARSE",
                                           "BENDS ONLY" };
/* --- MOOD -------------------------------------------------------------- */
static const int  k_at_sky_v[] = { -1, 12, 24, 36, 48, 60 };
static const char *const k_at_sky_n[] = { "NONE", "12", "24", "36", "48",
                                          "60" };

/* Index within k_at_rows, asserted at screen entry. [R21] 3 -> 2 when the
 * LANES row was removed: this is a raw index, so it MUST move whenever a row
 * before TWISTINESS is added or dropped. */
#define AT_ROW_TWIST 2

/* Every `def` below is the generator's own unset behaviour, verified against
 * the call site in td5_trackgen.c: td5_env_flag_on -> 1, td5_env_flag_off -> 0,
 * td5_env_int -> its stated default. */
static const AT_Row k_at_rows[] = {
    /* ---------------------------------------------------------- ROUTE --- */
    { AT_SECT_ROUTE, AT_KIND_SEED,   "SEED",         "TD5RE_AUTOTRACK_SEED",        NULL,          NULL,          0, 0    },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "LENGTH",       "TD5RE_AUTOTRACK_SPANS",       k_at_len_v,    k_at_len_n,    5, 1800 },
    /* [R21] The LANES row is GONE. It set one lane count for the whole track,
     * which is the wrong control: the generator already varies lane count per
     * SECTION ([LANES] in tg_build_centerline), and R21 makes the count each
     * section reverts toward the biome's own typical width -- narrow city
     * streets, wide highway biomes. How often that varies is the LANE VARIETY
     * row below; the base count stays a dev pin on TD5RE_AUTOTRACK_LANES,
     * which is clamped to 2..4 for reasons the apply_config comment gives.
     * Do not re-add this row without reading that. */
    { AT_SECT_ROUTE, AT_KIND_OPTION, "TWISTINESS",   NULL,                          NULL,          k_at_twist_n,  4, 1    },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "LANE VARIETY", "TD5RE_AUTOTRACK_LANE_PCT",    k_at_lanepct_v,k_at_lanepct_n,5, 35   },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "DUAL LANES",   "TD5RE_AUTOTRACK_PCT_DUAL",    k_at_dual_v,   k_at_dual_n,   5, 10   },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "CORNERS",      "TD5RE_AUTOTRACK_CURVESAFE",   k_at_safe_v,   k_at_safe_n,   5, 180  },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "GRADIENT",     "TD5RE_AUTOTRACK_GRADE",       k_at_grade_v,  k_at_grade_n,  5, 120  },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "BRANCHES",     "TD5RE_AUTOTRACK_BRANCHES",    k_at_off_on_v, k_at_off_on_n, 2, 1    },
    { AT_SECT_ROUTE, AT_KIND_OPTION, "RUN-OFF",      "TD5RE_AUTOTRACK_RUNOFF",      k_at_runoff_v, k_at_runoff_n, 5, 100  },
    /* -------------------------------------------------------- TERRAIN --- */
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "HILLS",       "TD5RE_AUTOTRACK_ELEVATION",     k_at_elev_v,   k_at_elev_n,   5, 6000  },
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "TERRAIN",     "TD5RE_AUTOTRACK_TERRAIN_HILLS", k_at_off_on_v, k_at_off_on_n, 2, 1     },
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "BACKDROP",    "TD5RE_AUTOTRACK_TERRAIN_FAR",   k_at_off_on_v, k_at_off_on_n, 2, 1     },
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "VIEW REACH",  "TD5RE_AUTOTRACK_TERRAIN_REACH", k_at_reach_v,  k_at_reach_n,  4, 30000 },
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "COASTLINE",   "TD5RE_AUTOTRACK_COASTLINE",     k_at_off_on_v, k_at_off_on_n, 2, 1     },
    { AT_SECT_TERRAIN, AT_KIND_OPTION, "TRANSITIONS", "TD5RE_AUTOTRACK_BIOME_BLEND",   k_at_blend_v,  k_at_blend_n,  4, 20    },
    /* ----------------------------------------------------- STRUCTURES --- */
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "BRIDGES",      "TD5RE_AUTOTRACK_BRIDGES",         k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "BRIDGE STYLE", "TD5RE_AUTOTRACK_BRIDGE_VARIETY",  k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "OVERHEADS",    "TD5RE_AUTOTRACK_BRIDGE_OVERHEAD", k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "TUNNELS",      "TD5RE_AUTOTRACK_TUNNELS",         k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "TUNNEL LAMPS", "TD5RE_AUTOTRACK_TUNNEL_LAMPS",    k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "MOUNTAINS",    "TD5RE_AUTOTRACK_TUNNEL_MOUNTAIN", k_at_off_on_v, k_at_off_on_n, 2, 1  },
    /* GUARDRAILS shipped with def=0 while the generator reads it flag_ON. */
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "GUARDRAILS",   "TD5RE_AUTOTRACK_GUARDRAILS",      k_at_off_on_v, k_at_off_on_n, 2, 1  },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "RAIL DENSITY", "TD5RE_AUTOTRACK_RAIL_DEG10",      k_at_rail_v,   k_at_rail_n,   5, 50 },
    { AT_SECT_STRUCTURES, AT_KIND_OPTION, "ARMCO",        "TD5RE_AUTOTRACK_ARMCO",           k_at_off_on_v, k_at_off_on_n, 2, 1  },
    /* ------------------------------------------------------------ CITY --- */
    { AT_SECT_CITY, AT_KIND_OPTION, "DISTRICTS",    "TD5RE_AUTOTRACK_DISTRICTS",      k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_CITY, AT_KIND_OPTION, "START IN TOWN","TD5RE_AUTOTRACK_START_CITY",     k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_CITY, AT_KIND_OPTION, "BUILDING MASS","TD5RE_AUTOTRACK_FACADE_MASS",    k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_CITY, AT_KIND_OPTION, "BACK ROWS",    "TD5RE_AUTOTRACK_BACKROWS",       k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_CITY, AT_KIND_OPTION, "AVENUES",      "TD5RE_AUTOTRACK_AVENUE_DIVIDER", k_at_off_on_v, k_at_off_on_n, 2, 1 },
    /* PARKS is td5_env_int(..., 0, 0, 1) -- genuinely default OFF. */
    { AT_SECT_CITY, AT_KIND_OPTION, "PARKS",        "TD5RE_AUTOTRACK_PARKS",          k_at_off_on_v, k_at_off_on_n, 2, 0 },
    { AT_SECT_CITY, AT_KIND_OPTION, "PARK HOUSES",  "TD5RE_AUTOTRACK_PARK_HOUSES",    k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_CITY, AT_KIND_OPTION, "PARK HEDGES",  "TD5RE_AUTOTRACK_PARK_HEDGE",     k_at_off_on_v, k_at_off_on_n, 2, 1 },
    /* ------------------------------------------------------- JUNCTIONS --- */
    { AT_SECT_JUNCTIONS, AT_KIND_OPTION, "CROSSINGS",    "TD5RE_AUTOTRACK_CROSSINGS",      k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_JUNCTIONS, AT_KIND_OPTION, "SIDE STREETS", "TD5RE_AUTOTRACK_CROSS_STREETS",  k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_JUNCTIONS, AT_KIND_OPTION, "ROAD MARKS",   "TD5RE_AUTOTRACK_CROSS_MARKINGS", k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_JUNCTIONS, AT_KIND_OPTION, "INTERSECTIONS","TD5RE_AUTOTRACK_INTERSECTIONS",  k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_JUNCTIONS, AT_KIND_OPTION, "SIDEWALKS",    "TD5RE_AUTOTRACK_SIDEWALKS",      k_at_off_on_v, k_at_off_on_n, 2, 1 },
    /* ---------------------------------------------------------- NATURE --- */
    { AT_SECT_NATURE, AT_KIND_OPTION, "SCENERY",      "TD5RE_AUTOTRACK_SCENERY",     k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_NATURE, AT_KIND_OPTION, "TREE LINE",    "TD5RE_AUTOTRACK_TREELINE",    k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_NATURE, AT_KIND_OPTION, "CLEAR VERGES", "TD5RE_AUTOTRACK_FLORA_CLEAR", k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_NATURE, AT_KIND_OPTION, "MIRROR TREES", "TD5RE_AUTOTRACK_TREE_MIRROR", k_at_off_on_v, k_at_off_on_n, 2, 1 },
    /* ------------------------------------------------------------ MOOD --- */
    { AT_SECT_MOOD, AT_KIND_OPTION, "TIME OF DAY",  "TD5RE_AUTOTRACK_NIGHT",          k_at_night_v,  k_at_night_n,  2, 2 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "SNOW",         "TD5RE_AUTOTRACK_SNOW",           k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "SKY",          "TD5RE_AUTOTRACK_SKY_ANIM",       k_at_sky_v,    k_at_sky_n,    6, 36 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "LAMP POSTS",   "TD5RE_AUTOTRACK_LAMP_POSTS",     k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "BANNERS",      "TD5RE_AUTOTRACK_BANNERS",        k_at_off_on_v, k_at_off_on_n, 2, 1 },
    /* REAL TEXTURES shipped with def=0 while the generator reads it flag_ON. */
    { AT_SECT_MOOD, AT_KIND_OPTION, "REAL TEXTURES","TD5RE_AUTOTRACK_REAL_TEX",       k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "REAL FURNITURE","TD5RE_AUTOTRACK_REAL_FURNITURE",k_at_off_on_v, k_at_off_on_n, 2, 1 },
    { AT_SECT_MOOD, AT_KIND_OPTION, "ROAD SURFACE", "TD5RE_AUTOTRACK_ROAD_SET",      k_at_roadset_v,k_at_roadset_n,9, 0 }
};

#define AT_ROWS ((int)(sizeof(k_at_rows) / sizeof(k_at_rows[0])))

/* ---- [R21 ROLLS] RANDOM as every row's default --------------------------
 * A row's value list gains RANDOM as a VIRTUAL index 0; the concrete choices
 * shift to 1..n. Done this way rather than by prepending -2 to a dozen value
 * tables and bumping a dozen `n` fields, which is the same change spread over
 * far more places that can go wrong independently.
 *
 * The knob's own spelling of RANDOM is ABSENCE. That is what keeps everything
 * else consistent: every td5_env_* treats unset as its default, at_fav_capture
 * omits unset knobs, and tg_env_hash skips absent names, so a row left at
 * RANDOM hashes identically to one never touched and the build cache still
 * hits.
 *
 * `def` in the row table keeps its old meaning -- the generator's PRE-R21
 * unset behaviour -- but it is no longer what the screen shows. It is now used
 * for exactly one thing: replaying a favourite saved before R21, where an
 * omitted knob meant that constant rather than "roll it". */
#define AT_RANDOM TD5_TG_ROLL_RANDOM

static void at_setenv(const char *knob, int value)
{
    char buf[24];
    if (value == AT_RANDOM) { _putenv_s(knob, ""); return; }  /* removes it */
    snprintf(buf, sizeof(buf), "%d", value);
    _putenv_s(knob, buf);
}

/* [SEED U32] The seed is a full unsigned 32-bit value. at_setenv takes an int
 * and prints %d, which would write any seed above 2^31-1 as a negative number. */
static void at_setenv_seed(unsigned int seed)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%u", seed);
    _putenv_s("TD5RE_AUTOTRACK_SEED", buf);
}

/* Which registry entry owns this row's knob, or -1. Matched by knob NAME so
 * the row table needs no parallel id column to keep in step. */
static int at_roll_id_for(int row)
{
    const AT_Row *r = &k_at_rows[row];
    int id;

    if (r->kind == AT_KIND_SEED) return -1;
    if (!r->knob) return (row == AT_ROW_TWIST) ? TD5_TG_ROLL_TWIST : -1;
    for (id = 0; id < TD5_TG_ROLL_COUNT; id++) {
        const char *k = td5_trackgen_roll_knob(id);
        if (k && !strcmp(k, r->knob)) return id;
    }
    return -1;
}

/* Number of selectable entries including the virtual RANDOM at index 0. A row
 * with no registry entry cannot be randomized, so it keeps its plain list. */
static int at_row_n(int row)
{
    const AT_Row *r = &k_at_rows[row];
    return (at_roll_id_for(row) >= 0) ? r->n + 1 : r->n;
}

static int at_row_has_random(int row) { return at_roll_id_for(row) >= 0; }

/* ---- section view -------------------------------------------------------
 * Only the active section's rows are built as buttons, so the existing
 * 62/32 grid keeps working and no scrolling-list widget is needed (the
 * frontend does not have one -- every list in it is hand-rolled). */
static int s_at_sect;                    /* current AT_Section */
static int s_at_view[AT_VIS_ROWS];       /* row indices shown, in order */
static int s_at_view_n;
/* Declared up here because the overlay renderer (above the favourites block)
 * has to know whether the picker is open. */
static int s_at_fav_mode;                /* 1 = the favourites picker is open */

static void at_rebuild_view(void)
{
    int r, want = 0;
    s_at_view_n = 0;
    for (r = 0; r < AT_ROWS; r++) {
        if (k_at_rows[r].sect != (unsigned char)s_at_sect) continue;
        want++;
        if (s_at_view_n < AT_VIS_ROWS) s_at_view[s_at_view_n++] = r;
    }
    /* A section with more rows than slots used to drop the remainder in
     * SILENCE, so a newly added row simply did not appear and nothing said
     * why. ROUTE now sits at exactly AT_VIS_ROWS, so the next row added there
     * would hit this. */
    if (want > AT_VIS_ROWS)
        TD5_LOG_E(LOG_TAG, "AutoTrackOptions: section %s has %d rows but only "
                  "%d fit -- %d row(s) are INVISIBLE; raise AT_VIS_ROWS or "
                  "split the section", k_at_sect_n[s_at_sect], want,
                  AT_VIS_ROWS, want - AT_VIS_ROWS);
}

/* Current option index for a row. Reads the LIVE env var so a knob set on the
 * command line shows up here instead of the screen silently disagreeing with
 * what the generator will do. An unrecognised value falls back to the row's
 * default rather than to index 0, so a hand-set TD5RE_AUTOTRACK_SPANS=1234 does
 * not read as "SHORT". */
static int at_row_index(int row)
{
    const AT_Row *r  = &k_at_rows[row];
    const int    id  = at_roll_id_for(row);
    const int    off = (id >= 0) ? 1 : 0;   /* RANDOM sits at index 0 */
    const char *e;
    int cur, i, best;

    if (r->kind == AT_KIND_SEED) return 0;   /* not an option list */

    /* A value the GENERATOR published for its own roll is not a player's pin.
     * Without this test the rolled value would read back as a concrete setting
     * and the row would stop saying RANDOM after a single race. */
    if (id >= 0 && td5_trackgen_roll_is_owned(id)) return 0;

    /* The registry owns every spelling of "random" -- unset, the -2 sentinel,
     * and TIME OF DAY's 2 -- so ask it instead of reimplementing those rules
     * here. Reimplementing them is what made the TIME OF DAY row list RANDOM
     * twice, which the arity check at screen entry caught. */
    if (id >= 0 && !td5_trackgen_roll_is_pinned_now(id)) return 0;

    if (row == AT_ROW_TWIST) {
        int st = td5_env_int("TD5RE_AUTOTRACK_PCT_STRAIGHT", -1, -1, 100);
        int ac = td5_env_int("TD5RE_AUTOTRACK_PCT_ACUTE",    -1, -1, 100);
        for (i = 0; i < r->n; i++)
            if (k_at_twist_mix[i][0] == st && k_at_twist_mix[i][2] == ac)
                return i + off;
        return 0;
    }

    e = getenv(r->knob);
    cur  = (e && e[0]) ? atoi(e) : r->def;
    best = off;                       /* unrecognised -> the def's own index */
    for (i = 0; i < r->n; i++) {
        if (r->values[i] == cur) return i + off;
        if (r->values[i] == r->def) best = i + off;
    }
    return best;
}

static void at_row_apply(int row, int delta)
{
    const AT_Row *r   = &k_at_rows[row];
    const int     id  = at_roll_id_for(row);
    const int     off = (id >= 0) ? 1 : 0;
    const int     n   = at_row_n(row);
    int idx, vi;

    if (r->kind == AT_KIND_SEED) return;   /* edited, not cycled */
    if (n <= 0) return;

    idx = at_row_index(row) + delta;
    while (idx < 0) idx += n;
    idx %= n;

    /* The player is choosing, so the registry must drop any claim it had on
     * this knob -- otherwise the next build's unpublish would delete their
     * choice as one of its own leftovers. Done for RANDOM too: there the knob
     * is cleared, and a stale claim would just be noise. */
    if (id >= 0) td5_trackgen_roll_disown(id);

    if (off && idx == 0) {
        if (row == AT_ROW_TWIST) {
            at_setenv("TD5RE_AUTOTRACK_PCT_STRAIGHT", AT_RANDOM);
            at_setenv("TD5RE_AUTOTRACK_PCT_CURVE",    AT_RANDOM);
            at_setenv("TD5RE_AUTOTRACK_PCT_ACUTE",    AT_RANDOM);
        } else {
            at_setenv(r->knob, AT_RANDOM);
        }
        TD5_LOG_I(LOG_TAG, "AutoTrackOptions: %s -> RANDOM", r->label);
        return;
    }

    vi = idx - off;
    if (row == AT_ROW_TWIST) {
        at_setenv("TD5RE_AUTOTRACK_PCT_STRAIGHT", k_at_twist_mix[vi][0]);
        at_setenv("TD5RE_AUTOTRACK_PCT_CURVE",    k_at_twist_mix[vi][1]);
        at_setenv("TD5RE_AUTOTRACK_PCT_ACUTE",    k_at_twist_mix[vi][2]);
    } else {
        at_setenv(r->knob, r->values[vi]);
    }
    TD5_LOG_I(LOG_TAG, "AutoTrackOptions: %s -> %s", r->label, r->names[vi]);
}

/* ---- live route preview -------------------------------------------------
 * The generator runs on a worker thread (td5_trackgen_preview.c) and publishes
 * centerline points as it walks them. This screen keeps a mirror, tops it up
 * every frame, and plots it. Nothing here ever calls into td5_trackgen.c
 * directly -- that is the worker's job alone. */
/* Layout: the rows are narrowed and pulled left so the value column and the
 * preview panel each get their own band. The stock 120/224 button column put
 * the value column (x=348) underneath the panel, which hid every value except
 * the rows that happened to fall below it. */
#define AT_BTN_X 16
#define AT_BTN_W 180
/* Centre of the value band, which sits between the buttons and the panel. The
 * widest value is a 10-digit seed, so the band needs the room. */
#define AT_VAL_X (AT_BTN_X + AT_BTN_W + 62)
/* [R21] Values are now LEFT-ALIGNED from just past the buttons instead of
 * centred on AT_VAL_X. Centring only worked while every value was a short word:
 * "RANDOM (EXTREME)" centred at 258 spans 158..358 and lands on top of the
 * button labels at one end and the preview panel at the other. Left-aligning
 * at 206 pins the collision-prone end and lets the text grow rightwards into
 * the gap instead. */
#define AT_VAL_LX (AT_BTN_X + AT_BTN_W + 10)
#define AT_PV_X  324
#define AT_PV_Y  96
#define AT_PV_W  268
#define AT_PV_H  272
/* An axis-aligned quad is the only primitive available, so the route is
 * plotted as a run of small squares rather than stroked as a polyline. At the
 * panel size that reads as a continuous line. Capped so a 3000-span marathon
 * costs the same number of draws as a short track.
 *
 * The cap is what keeps the trail continuous, not the dot size: at a 1px dot
 * (matched to the shipped previews) 600 points break into visible dashes on a
 * long route, so the budget doubled when the line got thinner. */
#define AT_PV_MAX_DOTS 1200
/* Breathing room inside the plot rect, canvas units, applied on both axes. */
#define AT_PV_MARGIN   8.0f
/* The shipped trak*.tga previews are drawn in one flat red
 * (re/tools/track_preview_render.py: RED = (255, 0, 0)). The route matches it
 * so a generated track reads the same as every other track's map. */
#define AT_PV_ROUTE_COL 0xFFFF0000u

static TD5_TrackGenPoint s_at_pts[TD5_TGPREV_MAX_POINTS];
static int   s_at_pts_n;                 /* RING points held = max node + 1   */
/* [R22 item 1 fix] The stream cursor is no longer the same thing as the number
 * of points held: the stream republishes rolled-back candidates, so it is
 * longer than the route. s_at_tail_n counts branch-corridor points, stacked
 * down from the top of the array. */
static int   s_at_fetched;               /* stream points consumed            */
static int   s_at_tail_n;                /* corridor points at the array top  */
static int   s_at_pts_gen;               /* generation the mirror belongs to */
static float s_at_min_x, s_at_max_x, s_at_min_z, s_at_max_z;
static int   s_at_dirty_ms;              /* debounce deadline, 0 = clean */
static TD5_TgPrevStatus s_at_status;

/* Rebuilding on every arrow press would restart the walk faster than it can
 * finish, so changes settle for a moment first. */
#define AT_DEBOUNCE_MS 300

/* Roll a concrete seed the same way td5_trackgen_regenerate does when the knob
 * is 0, and WRITE IT BACK. Pinning matters: with the knob left at 0 the preview
 * would walk literal seed 0 while the race rolls a clock seed, so the screen
 * would be showing a track the player is not going to get. Entering the studio
 * therefore fixes the seed; GENERATE rolls a new one on demand. */
static unsigned int at_roll_seed(void)
{
    unsigned int s = (unsigned int)(td5_plat_time_ms() * 2654435761u
                                    + 0x9E3779B9u) & 0x7FFFFFFFu;
    return s ? s : 1u;
}

/* [R22 item 3] Seed-field edit state. Declared HERE rather than beside
 * at_seed_edit_begin below, because the row renderer now draws the live buffer
 * and sits above it in the file. The editor itself is further down under
 * "seed field". */
static char s_at_seed_buf[12];
static int  s_at_seed_editing;

static void at_preview_request(void)
{
    TD5_TrackGenSpec spec;
    unsigned int seed = td5_env_u32("TD5RE_AUTOTRACK_SEED", 0u);

    if (seed == 0) {
        seed = at_roll_seed();
        at_setenv_seed(seed);
    }

    td5_trackgen_default_spec(&spec);
    td5_trackgen_apply_config(&spec);   /* reads the env knobs the rows wrote */
    /* apply_config deliberately does NOT carry the seed -- td5_trackgen_regenerate
     * owns that knob (it is also where "0 = roll from the clock" lives). The
     * preview must therefore set it itself, or every preview would walk seed 0
     * no matter what the SEED row says. */
    spec.seed = (unsigned int)seed;

    /* The scenery worker walks the SAME generator statics (the private RNG,
     * the biome grid, the node list), so a preview must never overlap one --
     * exactly the invariant that already forces the join in td5_asset_load_level.
     * Reaching the studio from a post-race menu is enough to hit this. */
    td5_tgstream_cancel_join();

    s_at_pts_n = 0;
    s_at_fetched = 0;      /* [R22 item 1 fix] cursor and count reset together */
    s_at_tail_n = 0;
    s_at_pts_gen = td5_tgprev_request(&spec);
    s_at_dirty_ms = 0;
}

static void at_mark_dirty(void)
{
    s_at_dirty_ms = (int)td5_plat_time_ms() + AT_DEBOUNCE_MS;
    if (s_at_dirty_ms == 0) s_at_dirty_ms = 1;   /* 0 is the "clean" sentinel */
}

/* Called once per frame from the screen handler. */
static void at_preview_tick(void)
{
    int got;

    if (s_at_dirty_ms != 0 &&
        (int)td5_plat_time_ms() - s_at_dirty_ms >= 0)
        at_preview_request();

    td5_tgprev_status(&s_at_status);
    if (s_at_status.generation != s_at_pts_gen) return;   /* not ours */

    /* [R22 item 1 fix] Store the stream BY NODE, not in arrival order.
     *
     * The stream is not a polyline: the walk publishes a point whenever a node
     * is appended and it simulates several candidate directions per section,
     * rolling back the losers -- 5468 points for 1801 nodes on seed 2082186171.
     * Keeping them in arrival order drew every rejected candidate as a spur off
     * the route, and left the array un-indexable by span, so the START and
     * FINISH dots (which are span indices) landed about a third of the way
     * along. Writing each node's LAST publish to its own slot fixes both: the
     * surviving route overwrites the rejects, and s_at_pts[span] is the point
     * for that span.
     *
     * Branch-corridor points carry node == -1 (they are a main node displaced
     * by the fork bow, so they own no ring slot). They are published once, after
     * the walk, and are stacked DOWN from the top of the array so they cannot
     * collide with a ring slot no matter how the ring grows. */
    do {
        TD5_TrackGenPoint tmp[128];
        int i;

        got = td5_tgprev_fetch(s_at_fetched, tmp,
                               (int)(sizeof(tmp) / sizeof(tmp[0])));
        if (got <= 0) break;
        for (i = 0; i < got; i++) {
            const TD5_TrackGenPoint *p = &tmp[i];
            if (p->node >= 0) {
                if (p->node >= TD5_TGPREV_MAX_POINTS) continue;
                s_at_pts[p->node] = *p;
                if (p->node + 1 > s_at_pts_n) s_at_pts_n = p->node + 1;
            } else {
                if (s_at_pts_n + s_at_tail_n >= TD5_TGPREV_MAX_POINTS) continue;
                s_at_pts[TD5_TGPREV_MAX_POINTS - 1 - s_at_tail_n] = *p;
                s_at_tail_n++;
            }
        }
        s_at_fetched += got;
        /* Rescan for the bounding box rather than extending it incrementally.
         * A slot can now be OVERWRITTEN by a later publish, so an incremental
         * box would keep the extent of a rolled-back candidate that is no
         * longer drawn. 8k points is nothing once per fetch. */
        {
            int k, first = 1;
            /* Ring slots 0..n-1, then the corridor tail stacked down from the
             * top. The tail must be in the box: a corridor bows up to ~25000
             * units off the main line, so leaving it out would scale the plot to
             * the ring and then draw the branches outside the panel. */
            for (k = 0; k < s_at_pts_n + s_at_tail_n; k++) {
                const TD5_TrackGenPoint *q = (k < s_at_pts_n)
                    ? &s_at_pts[k]
                    : &s_at_pts[TD5_TGPREV_MAX_POINTS - 1 - (k - s_at_pts_n)];
                if (first) {
                    s_at_min_x = s_at_max_x = q->x;
                    s_at_min_z = s_at_max_z = q->z;
                    first = 0;
                } else {
                    if (q->x < s_at_min_x) s_at_min_x = q->x;
                    if (q->x > s_at_max_x) s_at_max_x = q->x;
                    if (q->z < s_at_min_z) s_at_min_z = q->z;
                    if (q->z > s_at_max_z) s_at_max_z = q->z;
                }
            }
        }
    } while (1);
}

/* Shared with SELECT TRACK -- see the contract in td5_frontend_internal.h.
 * bx/by/bw/bh are CANVAS units (640x480); this scales by sx/sy itself, like
 * every other draw in this file. Caller owns the render preset. */
int td5_autotrack_draw_route(float bx, float by, float bw, float bh,
                             float sx, float sy)
{
    float ext_x, ext_z, sc_x, sc_z, scale, ox, oz, cx, cy, dot;
    int i, stride;

    if (s_at_pts_n < 2) return 0;

    /* Uniform scale keeps the route's real proportions -- a long thin track
     * must not be stretched to fill the panel. Fit BOTH axes and take the
     * tighter one: the studio panel is near-square, but the track-select panel
     * is 152x224 portrait, where a width-only fit would run off the top and
     * bottom. Mirrors the offline renderer's Projector
     * (re/tools/track_preview_render.py). */
    ext_x = s_at_max_x - s_at_min_x;
    ext_z = s_at_max_z - s_at_min_z;
    if (ext_x < 1.0f) ext_x = 1.0f;
    if (ext_z < 1.0f) ext_z = 1.0f;
    sc_x = (bw - AT_PV_MARGIN * 2.0f) / ext_x;
    sc_z = (bh - AT_PV_MARGIN * 2.0f) / ext_z;
    scale = (sc_x < sc_z) ? sc_x : sc_z;
    if (scale <= 0.0f) return 0;   /* rect smaller than its own margins */
    ox = (s_at_min_x + s_at_max_x) * 0.5f;
    oz = (s_at_min_z + s_at_max_z) * 0.5f;
    cx = bx + bw * 0.5f;
    cy = by + bh * 0.5f;

    stride = s_at_pts_n / AT_PV_MAX_DOTS;
    if (stride < 1) stride = 1;
    dot = 1.0f * sx;
    if (dot < 1.0f) dot = 1.0f;

    /* One flat colour for every point. Branch corridors and the still-building
     * head are deliberately NOT called out: a shipped preview draws its whole
     * route in one red, and matching that is the point. */
    for (i = 0; i < s_at_pts_n; i += stride) {
        const TD5_TrackGenPoint *p = &s_at_pts[i];
        /* +Z is into the screen in world space, so flip it for a top-down map
         * that matches the track-select previews. */
        fe_draw_quad((cx + (p->x - ox) * scale) * sx,
                     (cy - (p->z - oz) * scale) * sy,
                     dot, dot, AT_PV_ROUTE_COL, -1, 0, 0, 1, 1);
    }
    /* [R22 item 1 fix] The corridor points live at the TOP of the array, so
     * they need their own pass -- the ring loop above stops at the ring count.
     * Same colour and dot size: a shipped preview draws its whole route in one
     * red, and a branch is still route. */
    for (i = 0; i < s_at_tail_n; i += stride) {
        const TD5_TrackGenPoint *p =
            &s_at_pts[TD5_TGPREV_MAX_POINTS - 1 - i];
        fe_draw_quad((cx + (p->x - ox) * scale) * sx,
                     (cy - (p->z - oz) * scale) * sy,
                     dot, dot, AT_PV_ROUTE_COL, -1, 0, 0, 1, 1);
    }

    /* [R22 item 1] Markers sit on the spans the RACE uses, which are published
     * by the walk (grid_span / finish_span) rather than guessed here.
     *
     * What was wrong: start was drawn at point 0 and finish at `ring_len`. The
     * grid is an interior span, and the finish is placed RUN-OFF spans before
     * the end of the ring and then walked further back off any fork gore or
     * tunnel it lands in. So the finish dot sat past the end of the race by the
     * whole RUN-OFF row -- 100 spans by default, up to 400 -- which is why the
     * indicators did not follow the actual end of the track. The point list is
     * span-indexed for the main ring (branch corridors are appended after it),
     * so a span index is a point index here.
     *
     * The start still falls back to point 0 while the walk is short: the first
     * frames of a preview have fewer than grid_span points and a marker that
     * appears late reads as a missing marker. */
    {
        const TD5_TrackGenPreviewStats *st = &s_at_status.stats;
        int gi = (s_at_status.done && st->grid_span > 0) ? st->grid_span : 0;
        if (gi >= s_at_pts_n) gi = 0;
        frontend_draw_marker_dot((cx + (s_at_pts[gi].x - ox) * scale) * sx,
                                 (cy - (s_at_pts[gi].z - oz) * scale) * sy,
                                 sx, sy, 0);
        /* finish_span is -1 on a ring too short to hold a race; drawing no dot
         * is correct then, because there is no finish line in the level either. */
        if (s_at_status.done && st->finish_span > 0 &&
            st->finish_span < s_at_pts_n) {
            const int fi = st->finish_span;
            frontend_draw_marker_dot((cx + (s_at_pts[fi].x - ox) * scale) * sx,
                                     (cy - (s_at_pts[fi].z - oz) * scale) * sy,
                                     sx, sy, 1);
        }
    }
    return 1;
}

/* ---------------------------- [J8 GEO-PICK 2026-10-03] real-place preview ---
 * SELECT TRACK's panel for a real place. Deliberately NOT td5_autotrack_draw_route:
 * that one plots s_at_pts[], which only the AUTO TRACK STUDIO worker ever fills,
 * so it is blank until the studio has run this session. A real place already has
 * its route on disk, so the panel can show the true road the moment the player
 * cycles onto it -- which is the whole point of picking a place by name.
 *
 * Draws the ODbL credit under the panel itself (every surface that shows a real
 * place's geometry must carry it) and, when the route cannot be read, says why
 * instead of leaving an empty rectangle.
 *
 * Returns 1 if a route was plotted. */
/* [roam HA] The map credits (OSM / Overture / Google Open Buildings, ODbL) are no longer drawn on the
 * track-select preview or the generator screens (Mariano, 2026-10-19). They live on the CREDITS reel
 * (Extras, td5_credits.h) and in the changelog. */

/* [GEO FREE ROAM F11b] Single player races the entry in the city, so the panel shows THAT route:
 * the pins (geo map, else routes/geo_map.json) as straight legs, north up, START and FINISH marked.
 * The strip's ROUTE.JSON (below) is only what local multiplayer races. Returns 1 if plotted. */
static int geo_draw_city_route(int place_index, float bx, float by, float bw, float bh,
                               float sx, float sy)
{
    /* re-read at most twice a second (the saved route is a file read; the panel draws every frame) */
    static double ll[TD5_ROUTE_MAX_WP][2];
    static int n = 0, memo_place = -1;
    static uint32_t memo_ms;
    double min_x, max_x, min_z, max_z, k;
    float ext_x, ext_z, scale, ox, oz, cx, cy, dot;
    int i;
    if (memo_place != place_index || td5_plat_time_ms() - memo_ms > 500u) {
        n = frontend_geo_entry_route(td5_trackgen_geo_slot_for_index(place_index), ll, TD5_ROUTE_MAX_WP, NULL, 0);
        memo_place = place_index;
        memo_ms = td5_plat_time_ms();
    }
    if (n < 2) return 0;   /* [roam HA] no route yet: nothing is drawn (the old hint text is gone) */
    k = cos(ll[0][0] * 3.14159265358979323846 / 180.0);   /* metres east per degree, relative */
    min_x = max_x = ll[0][1] * k;
    min_z = max_z = ll[0][0];
    for (i = 1; i < n; i++) {
        const double x = ll[i][1] * k, z = ll[i][0];
        if (x < min_x) min_x = x;
        if (x > max_x) max_x = x;
        if (z < min_z) min_z = z;
        if (z > max_z) max_z = z;
    }
    ext_x = (float)(max_x - min_x);
    ext_z = (float)(max_z - min_z);
    if (ext_x < 1e-6f) ext_x = 1e-6f;
    if (ext_z < 1e-6f) ext_z = 1e-6f;
    scale = (bw - AT_PV_MARGIN * 2.0f) / ext_x;
    if ((bh - AT_PV_MARGIN * 2.0f) / ext_z < scale) scale = (bh - AT_PV_MARGIN * 2.0f) / ext_z;
    ox = (float)(min_x + max_x) * 0.5f;
    oz = (float)(min_z + max_z) * 0.5f;
    cx = bx + bw * 0.5f;
    cy = by + bh * 0.5f;
    dot = 1.0f * sx;
    if (dot < 1.0f) dot = 1.0f;
    for (i = 0; i + 1 < n; i++) {
        const float x0 = cx + ((float)(ll[i][1] * k) - ox) * scale, z0 = cy - ((float)ll[i][0] - oz) * scale;
        const float x1 = cx + ((float)(ll[i + 1][1] * k) - ox) * scale, z1 = cy - ((float)ll[i + 1][0] - oz) * scale;
        const float len = sqrtf((x1 - x0) * (x1 - x0) + (z1 - z0) * (z1 - z0));
        const int steps = len > 1.0f ? (int)(len * 1.5f) : 1;
        int t;
        for (t = 0; t <= steps; t++) {
            const float f = (float)t / (float)steps;
            fe_draw_quad((x0 + (x1 - x0) * f) * sx, (z0 + (z1 - z0) * f) * sy, dot, dot, AT_PV_ROUTE_COL, -1, 0, 0, 1, 1);
        }
    }
    frontend_draw_marker_dot((cx + ((float)(ll[n - 1][1] * k) - ox) * scale) * sx,
                             (cy - ((float)ll[n - 1][0] - oz) * scale) * sy, sx, sy, 1);
    frontend_draw_marker_dot((cx + ((float)(ll[0][1] * k) - ox) * scale) * sx,
                             (cy - ((float)ll[0][0] - oz) * scale) * sy, sx, sy, 0);
    return 1;
}

int td5_geo_draw_route(int place_index, float bx, float by, float bw, float bh,
                       float sx, float sy)
{
    return geo_draw_city_route(place_index, bx, by, bw, bh, sx, sy);
}

/* Reason line for the places that exist under re/assets/geo/ but could not be
 * listed, so an incomplete fetch reads as a diagnosable state rather than a
 * missing feature. Returns 0 when every place dir is raceable. */
int td5_geo_incomplete_note(char *out, size_t cap)
{
    const int bad = td5_geo_places_incomplete_count();
    if (bad <= 0 || !out || cap == 0) return 0;
    snprintf(out, cap, "%s: %s", td5_geo_places_incomplete_slug(0),
             TR(td5_geo_places_incomplete_reason(0)));
    return 1;
}

static void at_draw_preview(float sx, float sy)
{
    const float bx = AT_PV_X * sx, by = AT_PV_Y * sy;
    const float bh = AT_PV_H * sy;
    char line[80];

    /* No backing panel: the shipped previews are transparent over the menu
     * art, and this one now matches them. */
    if (!td5_autotrack_draw_route(AT_PV_X, AT_PV_Y, AT_PV_W, AT_PV_H, sx, sy)) {
        fe_draw_small_text(bx + 8 * sx, by + bh * 0.5f,
                           s_at_status.running ? "GENERATING..." : "NO ROUTE",
                           0xFF8899AA, sx, sy);
        return;
    }

    /* [roam HA] the map credits moved to the CREDITS reel (td5_credits.h) */

    /* Read-out under the panel. */
    if (s_at_status.done && s_at_status.ok) {
        const TD5_TrackGenPreviewStats *st = &s_at_status.stats;
        snprintf(line, sizeof(line), "%d SPANS  %.1f KM  %d FORKS",
                 st->span_count,
                 (double)st->span_count * (double)TD5_TG_SPAN_LENGTH
                     / 256.0 / 1000.0,
                 st->fork_count);
        fe_draw_small_text(bx, by + bh + 6 * sy, line, 0xFFFFFFFF, sx, sy);
        snprintf(line, sizeof(line), "CLIMB %d  SEED %u",
                 st->max_y - st->min_y, st->seed);
        fe_draw_small_text(bx, by + bh + 20 * sy, line, 0xFF8899AA, sx, sy);
    } else if (s_at_status.running) {
        snprintf(line, sizeof(line), "GENERATING  %d", s_at_pts_n);
        fe_draw_small_text(bx, by + bh + 6 * sy, line, 0xFF7CFF6A, sx, sy);
    }
}

/* Drawn by the td5_frontend.c render dispatch, like every other option screen. */
void frontend_render_autotrack_options_overlay(float sx, float sy)
{
    int i;
    if (!s_anim_complete) return;

    /* The favourites picker replaces the row buttons, so the row values must
     * go with them -- otherwise the old section's values hang over the list.
     * The preview panel stays: it is what the picked favourite will change. */
    if (s_at_fav_mode) {
        at_draw_preview(sx, sy);
        return;
    }

    /* Row 0 is the section selector; the section's own rows follow it.
     * Drawn in this screen's own value band (AT_VAL_X) rather than through
     * frontend_draw_value_centered, whose column is fixed at x=348 -- which is
     * underneath the preview panel. */
    fe_draw_text_centered(AT_VAL_X * sx, (AT_BASE_Y + 6) * sy,
                          k_at_sect_n[s_at_sect], 0xFFE3D708, sx, sy);

    /* [R21 ROLLS] Resolve what THIS seed will actually roll, so a RANDOM row
     * can show its outcome: forty rows all reading "RANDOM" tell the player
     * nothing. Resolved here on the main thread rather than read back from the
     * preview worker -- the resolver is pure and costs a handful of getenv
     * calls, so it needs no debounce, works before the first preview has
     * finished, and never reads a generator static while the worker writes it.
     * Recomputed every frame because a roll depends on the pins too, so
     * caching on the seed alone would go stale the moment a row is cycled. */
    {
        TD5_TgRolls rolls;
        td5_trackgen_resolve_rolls(
            td5_env_u32("TD5RE_AUTOTRACK_SEED", 0u),
            &rolls);

        for (i = 0; i < s_at_view_n; i++) {
            const int row = s_at_view[i];
            const int y = AT_BASE_Y + AT_STEP_Y * (i + 1) + 6;
            const int off = at_row_has_random(row) ? 1 : 0;
            const int idx = at_row_index(row);
            /* A rolled value is marked with a leading '~' AND tinted, rather
             * than spelled out as "RANDOM (X)": the word cost ~90px of width
             * the column does not have, while the marker costs one character
             * and the tint costs none. Two signals, so the distinction does
             * not rest on colour alone. */
            const int rolled = (off && idx == 0);
            char buf[40];

            if (k_at_rows[row].kind == AT_KIND_SEED) {
                /* [R22 item 3] "The seed should be a text input" -- it already
                 * WAS one (Enter opens at_seed_edit_begin, and keyboard Enter
                 * does reach it: td5_frontend.c TD5_NAVKEY_ENTER assigns
                 * s_button_index = s_selected_button). What was missing is the
                 * only part the player can see: this row always drew the
                 * COMMITTED env value, so pressing Enter and typing changed
                 * nothing on screen and the field read as a dead number.
                 *
                 * Draw the live buffer plus a caret while editing -- the same
                 * idiom td5_raceopts_span_edit uses for its own digit field, so
                 * the two editable fields in the frontend behave identically. */
                if (s_at_seed_editing && frontend_text_input_is_selected(s_at_seed_buf))
                    snprintf(buf, sizeof(buf), "%s", s_at_seed_buf);   /* selected, drawn highlighted */
                else if (s_at_seed_editing)
                    snprintf(buf, sizeof(buf), "%s_", s_at_seed_buf);
                else
                    snprintf(buf, sizeof(buf), "%u", td5_env_u32("TD5RE_AUTOTRACK_SEED", 0u));
            } else if (rolled) {
                const int id = at_roll_id_for(row);
                snprintf(buf, sizeof(buf), "~%s",
                         td5_trackgen_roll_choice_name(id, rolls.choice[id]));
            } else {
                snprintf(buf, sizeof(buf), "%s",
                         k_at_rows[row].names[idx - off]);
            }
            if (k_at_rows[row].kind == AT_KIND_SEED && s_at_seed_editing &&
                frontend_text_input_is_selected(s_at_seed_buf))   /* [round Z ZD item 2] */
                fe_draw_text_selection(AT_VAL_LX * sx, y * sy, buf, sx, sy);
            fe_draw_text(AT_VAL_LX * sx, y * sy, buf,
                         rolled ? 0xFF8FD8FF : 0xFFFFFFFF, sx, sy);
        }
        /* Legend sits on the header line, right of the section name: the
         * bottom of the frame is already taken by the two button rows and
         * anything below them is clipped off-screen. */
        fe_draw_text((AT_VAL_LX + 130) * sx, (AT_BASE_Y + 6) * sy,
                     "~ = ROLLED FROM THE SEED", 0xFF8FD8FF, sx, sy);
    }

    at_draw_preview(sx, sy);
}

/* Buttons the shared nav builds arrows for: the section selector plus the
 * option rows. The action buttons below them are plain presses. */
int td5_autotrack_opts_row_count(void) { return s_at_view_n + 1; }

/* ---- seed field ---------------------------------------------------------
 * Modelled on td5_raceopts_span_edit_* (td5_frontend.c): Enter opens the
 * shared single-field editor, the tick swallows all other input while it is
 * open, Enter commits and ESC cancels. */
/* State hoisted above the row renderer -- see the [R22 item 3] note there. */

static void at_seed_edit_begin(void)
{
    unsigned int cur = td5_env_u32("TD5RE_AUTOTRACK_SEED", 0u);
    snprintf(s_at_seed_buf, sizeof(s_at_seed_buf), "%u", cur);
    s_at_seed_editing = 1;
    frontend_reset_text_input();
    frontend_begin_text_input(s_at_seed_buf, (int)sizeof(s_at_seed_buf));
    frontend_text_input_select_all();   /* [round Z ZD item 2] a typed seed replaces the old */
}

/* Returns 1 while the field owns the input. */
static int at_seed_edit_tick(void)
{
    if (!s_at_seed_editing) return 0;

    if (frontend_check_escape()) {          /* cancel, keep the old seed */
        s_at_seed_editing = 0;
        frontend_reset_text_input();
        return 1;
    }
    frontend_handle_text_input_key();
    if (frontend_text_input_confirmed()) {
        /* 0 is meaningful: it is the generator's "roll one from the clock". */
        /* [SEED U32] strtoull, not strtol: long is 32-bit here, so strtol
         * clamped any typed seed above 2^31-1 to 2147483647. */
        unsigned long long v = 0;
        if (s_at_seed_buf[0] != '-') {
            v = strtoull(s_at_seed_buf, NULL, 10);
            if (v > 0xFFFFFFFFull) v = 0xFFFFFFFFull;
        }
        at_setenv_seed((unsigned int)v);
        s_at_seed_editing = 0;
        frontend_reset_text_input();
        at_preview_request();               /* a new seed is worth showing now */
        frontend_play_sfx(3);
    }
    return 1;
}

/* ---- favourites --------------------------------------------------------- */
static int  s_at_fav_n;

/* Serialise the curated rows as knob=value pairs. Storing NAMES rather than
 * row indices means reordering or inserting rows later cannot silently
 * reinterpret an already-saved favourite. */
static void at_fav_capture(TD5_FavSeed *f)
{
    int r;
    size_t used = 0;

    memset(f, 0, sizeof(*f));
    f->seed = td5_env_u32("TD5RE_AUTOTRACK_SEED", 0u);

    /* [R21] Format marker, written FIRST. Before R21 an omitted knob meant
     * "the generator's shipped constant"; now it means "roll it from the
     * seed". Without a marker, replaying an old favourite would silently
     * recall a different track -- exactly what the favourites store exists to
     * prevent. Absence of this key is what at_fav_apply keys the legacy
     * prefill off, so it must never be dropped. */
    used += (size_t)snprintf(f->params, sizeof(f->params), "R21=1;");

    for (r = 0; r < AT_ROWS; r++) {
        const AT_Row *row = &k_at_rows[r];
        const char *e;
        int n;
        if (row->kind == AT_KIND_SEED || !row->knob) continue;
        e = getenv(row->knob);
        if (!e || !e[0]) continue;          /* unset = generator default */
        n = snprintf(f->params + used, sizeof(f->params) - used,
                     "%s=%s;", row->knob, e);
        if (n < 0 || (size_t)n >= sizeof(f->params) - used) break;
        used += (size_t)n;
    }
    snprintf(f->name, sizeof(f->name), "SEED %u", f->seed);
}

static void at_fav_apply(const TD5_FavSeed *f)
{
    const char *p = f->params;
    const int   pre_r21 = (strstr(f->params, "R21=") == NULL);
    char knob[64], val[24];
    int r;

    at_setenv_seed(f->seed);

    /* [R21] A favourite saved BEFORE this round omitted unset knobs too, but
     * omission then meant the generator's shipped constant -- not "roll it".
     * Replay it as saved and every unlisted row would now be randomized, so
     * the favourite would recall a different track every time. Pin the legacy
     * constants first; the loop below then re-applies whatever the favourite
     * actually stored, so explicit choices still win. */
    if (pre_r21) {
        TD5_LOG_I(LOG_TAG, "AutoTrackStudio: favourite '%s' predates R21 -- "
                  "pinning pre-R21 defaults so it still recalls its own track",
                  f->name);
        for (r = 0; r < AT_ROWS; r++) {
            const AT_Row *row = &k_at_rows[r];
            const int id = at_roll_id_for(r);
            int m, member = 0;
            if (row->kind == AT_KIND_SEED || id < 0) continue;
            /* Skip any row whose `def` is not one of its own values: for those
             * (TIME OF DAY) unset ALREADY meant "roll it" before R21, so there
             * is no legacy constant to pin and writing def would pin a value
             * the list does not contain. */
            if (row->values) {
                for (m = 0; m < row->n; m++)
                    if (row->values[m] == row->def) { member = 1; break; }
                if (!member) continue;
            }
            if (!row->knob) {                       /* composite TWISTINESS */
                if (r == AT_ROW_TWIST) {
                    at_setenv("TD5RE_AUTOTRACK_PCT_STRAIGHT",
                              k_at_twist_mix[row->def][0]);
                    at_setenv("TD5RE_AUTOTRACK_PCT_CURVE",
                              k_at_twist_mix[row->def][1]);
                    at_setenv("TD5RE_AUTOTRACK_PCT_ACUTE",
                              k_at_twist_mix[row->def][2]);
                }
            } else {
                at_setenv(row->knob, row->def);
            }
            td5_trackgen_roll_disown(id);
        }
    }

    while (*p) {
        const char *eq = strchr(p, '=');
        const char *sc = strchr(p, ';');
        size_t kl, vl;
        if (!eq || !sc || eq > sc) break;
        kl = (size_t)(eq - p);
        vl = (size_t)(sc - eq - 1);
        if (kl < sizeof(knob) && vl < sizeof(val)) {
            memcpy(knob, p, kl); knob[kl] = 0;
            memcpy(val, eq + 1, vl); val[vl] = 0;
            /* Only ever set OUR OWN namespace. This both skips the R21=1
             * marker and stops a hand-edited td5re_progress.ini from setting
             * arbitrary environment variables for the process. */
            if (!strncmp(knob, "TD5RE_", 6)) _putenv_s(knob, val);
        }
        p = sc + 1;
    }

    /* Anything the favourite pinned is a choice, not a leftover roll. */
    for (r = 0; r < AT_ROWS; r++) {
        const int id = at_roll_id_for(r);
        const char *e;
        if (id < 0 || !k_at_rows[r].knob) continue;
        e = getenv(k_at_rows[r].knob);
        if (e && e[0]) td5_trackgen_roll_disown(id);
    }
    TD5_LOG_I(LOG_TAG, "AutoTrackStudio: applied favourite '%s' (seed %u)",
              f->name, f->seed);
}

static void at_build_buttons(void)
{
    int i;
    frontend_reset_buttons();

    if (s_at_fav_mode) {
        TD5_FavSeed f;
        s_at_fav_n = td5_save_favseed_count();
        for (i = 0; i < s_at_fav_n; i++) {
            if (td5_save_favseed_get(i, &f))
                frontend_create_button(f.name, AT_BTN_X,
                                       AT_BASE_Y + AT_STEP_Y * i, AT_BTN_W, 28);
            else
                frontend_create_button("?", AT_BTN_X,
                                       AT_BASE_Y + AT_STEP_Y * i, AT_BTN_W, 28);
        }
        frontend_create_button(TR("BACK"), AT_BTN_X,
                               AT_BASE_Y + AT_STEP_Y * (s_at_fav_n + 1),
                               AT_BTN_W, 28);
        return;
    }

    at_rebuild_view();
    frontend_create_button(TR("SECTION"), AT_BTN_X, AT_BASE_Y, AT_BTN_W, 28);
    for (i = 0; i < s_at_view_n; i++)
        frontend_create_button(TR(k_at_rows[s_at_view[i]].label), AT_BTN_X,
                               AT_BASE_Y + AT_STEP_Y * (i + 1), AT_BTN_W, 28);
    /* Actions sit below the deepest possible row so they never move as the
     * section changes -- a button that jumps under the cursor is a misclick. */
    {
        const int ya = AT_BASE_Y + AT_STEP_Y * (AT_VIS_ROWS + 1);
        const int yb = AT_BASE_Y + AT_STEP_Y * (AT_VIS_ROWS + 2);
        const int hw = (AT_BTN_W - 8) / 2;
        frontend_create_button(TR("GENERATE"),   AT_BTN_X,          ya, hw, 28);
        frontend_create_button(TR("SAVE FAV"),   AT_BTN_X + hw + 8, ya, hw, 28);
        frontend_create_button(TR("FAVOURITES"), AT_BTN_X,          yb, hw, 28);
        frontend_create_button(SNK_OkButTxt,     AT_BTN_X + hw + 8, yb, hw, 28);
    }
}

void Screen_AutoTrackOptions(void) {
    /* Button layout, non-favourite mode: 0 = section, 1..N = rows,
     * then GENERATE, SAVE FAV, FAVOURITES, OK. */
    const int b_gen  = s_at_view_n + 1;
    const int b_save = s_at_view_n + 2;
    const int b_favs = s_at_view_n + 3;
    const int b_ok   = s_at_view_n + 4;

    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_AUTOTRACK_OPTIONS);
        td5_geo_places_rescan();   /* [GEO PHASE 4] pick up places fetched while running */
        /* [R21] Self-checks that used to be claimed in a comment and never
         * actually run. AT_ROW_TWIST is a RAW INDEX into k_at_rows, so it goes
         * stale the moment a row before TWISTINESS is added or removed -- which
         * is exactly what happened when the LANES row went. And a row whose
         * choice count disagrees with its registry entry's would show the
         * player one label while the generator built another. Logged rather
         * than fatal: a mislabelled row is not worth refusing to open the
         * screen over, but it must not pass in silence. */
        {
            int r;
            if (k_at_rows[AT_ROW_TWIST].knob != NULL)
                TD5_LOG_E(LOG_TAG, "AutoTrackOptions: AT_ROW_TWIST (%d) is not "
                          "the composite TWISTINESS row -- it points at '%s'. "
                          "Update the define; row indices moved.",
                          AT_ROW_TWIST, k_at_rows[AT_ROW_TWIST].label);
            for (r = 0; r < AT_ROWS; r++) {
                const int id = at_roll_id_for(r);
                int want;
                if (id < 0) continue;
                want = td5_trackgen_roll_choice_count(id);
                if (want != k_at_rows[r].n)
                    TD5_LOG_E(LOG_TAG, "AutoTrackOptions: row '%s' has %d "
                              "choices but its roll entry '%s' has %d -- the "
                              "screen and the generator disagree",
                              k_at_rows[r].label, k_at_rows[r].n,
                              td5_trackgen_roll_name(id), want);
            }
        }
        s_at_fav_mode     = 0;
        s_at_seed_editing = 0;
        /* [ROUND 1026 L] The studio is the PROCEDURAL generator. Point the build
         * target (and the place override) at the auto slot now, so the route
         * preview this screen starts below does not inherit the place of a
         * geo race that ran earlier in the session (set_target_slot leaves the
         * override on that place until the next race entry). */
        td5_trackgen_set_target_slot(td5_trackgen_slot());
        at_build_buttons();
        frontend_set_cursor_visible(1);
        s_return_screen   = s_at_parent_screen;   /* track-select OR quick race */
        s_selected_button = 0;
        s_anim_complete   = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        at_preview_request();
        TD5_LOG_I(LOG_TAG, "AutoTrackStudio: init (seed of last build=%u)",
                  td5_trackgen_last_seed());
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        at_preview_tick();
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4: case 5:
        s_inner_state = 6;
        break;
    case 6:
        at_preview_tick();

        /* The seed field owns everything while it is open. */
        if (at_seed_edit_tick()) break;

        /* ESC consumed here for the same reason RACE OPTIONS does it: the screen
         * dispatch runs before the central back handler, which would navigate
         * without logging the exit. */
        if (frontend_check_escape()) {
            if (s_at_fav_mode) {            /* back out of the picker only */
                s_at_fav_mode = 0;
                at_build_buttons();
                s_selected_button = 0;
                break;
            }
            s_inner_state = 7;
            break;
        }
        if (!s_input_ready) break;

        if (s_at_fav_mode) {
            if (s_button_index >= 0 && s_button_index < s_at_fav_n) {
                TD5_FavSeed f;
                if (td5_save_favseed_get(s_button_index, &f)) {
                    at_fav_apply(&f);
                    at_preview_request();
                    frontend_play_sfx(3);
                }
                s_at_fav_mode = 0;
                at_build_buttons();
                s_selected_button = 0;
            } else if (s_button_index == s_at_fav_n) {
                s_at_fav_mode = 0;
                at_build_buttons();
                s_selected_button = 0;
                frontend_play_sfx(5);
            }
            break;
        }

        {
            int delta  = frontend_option_delta();
            int active = (s_button_index >= 0) ? s_button_index : s_selected_button;

            if (delta != 0 && active == 0) {            /* section selector */
                s_at_sect += delta;
                while (s_at_sect < 0) s_at_sect += AT_SECT_COUNT;
                s_at_sect %= AT_SECT_COUNT;
                at_build_buttons();
                frontend_play_sfx(2);
                break;
            }
            if (delta != 0 && active >= 1 && active <= s_at_view_n) {
                const int row = s_at_view[active - 1];
                if (k_at_rows[row].kind != AT_KIND_SEED) {
                    at_row_apply(row, delta);
                    at_mark_dirty();
                    frontend_play_sfx(2);
                }
                break;
            }
        }

        if (s_button_index >= 1 && s_button_index <= s_at_view_n &&
            k_at_rows[s_at_view[s_button_index - 1]].kind == AT_KIND_SEED) {
            at_seed_edit_begin();
            frontend_play_sfx(3);
        } else if (s_button_index == b_gen) {
            at_setenv_seed(at_roll_seed());
            at_preview_request();
            frontend_play_sfx(3);
        } else if (s_button_index == b_save) {
            TD5_FavSeed f;
            at_fav_capture(&f);
            if (td5_save_favseed_save(&f)) {
                TD5_LOG_I(LOG_TAG, "AutoTrackStudio: saved favourite '%s'",
                          f.name);
                frontend_play_sfx(3);
            } else {
                frontend_play_sfx(10);
            }
        } else if (s_button_index == b_favs) {
            if (td5_save_favseed_count() > 0) {
                s_at_fav_mode = 1;
                at_build_buttons();
                s_selected_button = 0;
                frontend_play_sfx(3);
            } else {
                frontend_play_sfx(10);
            }
        } else if (s_button_index == b_ok) {
            s_inner_state = 7;
        }
        break;
    case 7:
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8:
        if (frontend_update_timed_animation(16, 267) >= 1.0f)
            s_inner_state = 9;
        break;
    case 9:
        /* Drain whatever the worker published since the last frame BEFORE
         * killing it: track-select now draws this same mirror, so backing out
         * mid-build would otherwise carry a route truncated at the last
         * rendered frame rather than at the last generated point.
         *
         * [1008 N2 item 1] Drop any PENDING debounce first. at_preview_tick()
         * starts with "deadline reached -> at_preview_request()", and
         * at_preview_request() clears the mirror (s_at_pts_n = 0) before
         * spawning a fresh walk -- which the td5_tgprev_cancel_join() on the
         * next line then kills before it publishes a single point. Net result:
         * an empty mirror and a BLANK track-select panel for the rest of the
         * session. The window is real: AT_DEBOUNCE_MS is 300 ms and the exit
         * animation below takes ~133 ms (frontend_update_timed_animation
         * reaches 1.0 at duration/2), so an OK/ESC landing 167-300 ms after the
         * last row change hits it. We are leaving the screen, so a re-walk here
         * has no purpose anyway -- the mirror the player already saw is exactly
         * what the panel should keep. */
        s_at_dirty_ms = 0;
        at_preview_tick();
        /* Leaving the screen must not leave a worker walking the generator
         * that the race launch is about to use. */
        td5_tgprev_cancel_join();
        td5_frontend_set_screen(s_at_parent_screen);
        break;
    }
}

/* [AUTOTRACK QUICKRACE 2026-09-06] Which screen the AUTO TRACK STUDIO was opened
 * from. td5_frontend.c's parent_of() needs it for the generic BACK path, and it
 * lives here because the two entry points that set it are both in this file. */
int frontend_autotrack_parent_screen(void) { return s_at_parent_screen; }

void Screen_TrackSelection(void) {
    /* [CUP TRACK SELECT] The same body is registered at TD5_SCREEN_TRACK_SELECTION
     * (21) and the forked TD5_SCREEN_CUP_TRACK_SELECT (43). On the cup slot it runs
     * in multi-pick mode: rows 2..6 hidden, OK stores the pick and advances to the
     * next race, the last OK commits + launches, Back steps back a pick. */
    const int cup_mp = (td5_frontend_get_screen() == TD5_SCREEN_CUP_TRACK_SELECT);
    switch (s_inner_state) {
    case 0: /* Init: validate track for cup modes, create buttons, load TrackSelect.tga */
        /* [DRAG RACE 2026-06-30] The MP drag mode uses a FIXED track (the drag strip,
         * schedule index 19) — there is NO track choice. This is the single chokepoint
         * that intercepts EVERY split-screen sub-flow's entry into track-select (the
         * sequential s_mp_flow car-select AND the simultaneous s_mp_simul one — the
         * latter is what actually routed us here, mp_simul=1 in the log). Pin track 19
         * and launch directly, mirroring the SP drag path. Gated on a live MP session
         * so a stale DRAG_RACE mode flag can't hijack a later single-player track-
         * select. */
        if (!cup_mp && g_td5.mp_mode_config.mode == TD5_MP_MODE_DRAG_RACE &&
            (s_mp_simul || s_network_active || s_mp_flow)) {
            s_selected_track = FE_QUICKRACE_DRAG_STRIP_SCHEDULE_INDEX;
            /* [CONSOLIDATION 2026-07-21] No track choice in MP drag, so insert RACE
             * OPTIONS as the pre-launch step. First entry opens it (OK launches);
             * BACK returns HERE with s_returning_from_raceopts set, which we consume
             * to launch directly instead of re-opening (no re-entry loop). */
            if (s_returning_from_raceopts) {
                s_returning_from_raceopts = 0;
                TD5_LOG_I(LOG_TAG, "TrackSel: MP DRAG RACE (back from RaceOpts) -> launch, track=%d",
                          s_selected_track);
                frontend_init_race_schedule();
                frontend_init_display_mode_state();
                return;
            }
            TD5_LOG_I(LOG_TAG, "TrackSel: MP DRAG RACE -> RACE OPTIONS pre-launch step, track=%d",
                      s_selected_track);
            raceopts_open(TD5_SCREEN_TRACK_SELECTION, 1, RO_BACK_PARENT);
            return;
        }
        /* [CUP TRACK SELECT 2026-06-25] Multiplayer cup with >=2 races: the host
         * picks a track for EACH race via the forked multi-picker instead of the
         * single regular track-select. Redirect from the regular track-select
         * (screen 21) to the picker (screen 43). One hook catches every MP-flow
         * entry into track-select (local split-screen AND the network-host SELECT
         * TRACK), regardless of which navigation site sent us here. */
        if (!cup_mp) {
            TD5_LOG_I(LOG_TAG,
                      "TrackSel entry: mp_mode=%d cup_races=%d mp_simul=%d net=%d "
                      "cup_active=%d knob=%d (redirect needs MP cup + races>=2)",
                      g_td5.mp_mode_config.mode, g_td5.mp_mode_config.cup_race_count,
                      s_mp_simul, s_network_active, s_cup_user_active,
                      frontend_cup_track_select_on());
        }
        if (!cup_mp && frontend_cup_track_select_on() && !s_cup_user_active &&
            (s_mp_simul || s_network_active) &&   /* real MP session, not a stale mode flag */
            g_td5.mp_mode_config.mode == TD5_MP_MODE_CUP &&
            g_td5.mp_mode_config.cup_race_count >= 2) {
            int n = g_td5.mp_mode_config.cup_race_count;
            if (n > TD5_CUP_MAX_RACES) n = TD5_CUP_MAX_RACES;
            s_cup_user_count  = n;
            s_cup_pick_index  = 0;
            s_cup_user_active = 0;
            s_cup_pick_is_mp  = 1;
            TD5_LOG_I(LOG_TAG, "MP cup (%d races) -> multi-track picker", n);
            td5_frontend_set_screen(TD5_SCREEN_CUP_TRACK_SELECT);
            return;
        }
#ifndef TD5RE_RELEASE
        /* [CUP TRACK SELECT] Dev harness: a direct StartScreen=43 jump lands here
         * with no cup session (count<=0). Seed a test cup (defaulting to
         * Championship) so the picker + its RACE n/N header are exercisable
         * standalone. The real flow sets s_cup_user_count at the car-select
         * trigger before navigating here, so this never fires in normal play. */
        if (cup_mp && s_cup_user_count <= 0) {
            int gt = (s_selected_game_type >= 1 && s_selected_game_type <= 6)
                     ? s_selected_game_type : 1;
            s_selected_game_type = gt;
            s_cup_user_count = frontend_cup_race_count(gt);
            if (s_cup_user_count < 1) s_cup_user_count = 4;
            s_cup_pick_index = 0;
            s_cup_user_active = 0;
            s_cup_pick_is_mp = 0;
            TD5_LOG_I(LOG_TAG, "Cup track-select DEV jump: seeded gt=%d races=%d",
                      gt, s_cup_user_count);
        }
#endif
        frontend_init_return_screen(TD5_SCREEN_TRACK_SELECTION);
        TD5_LOG_D(LOG_TAG, "TrackSelection: init");
        s_anim_complete = 0;
        s_trksel_dyn_btn  = -1;   /* [ARCADE] (re)assigned with the buttons below */
        s_trksel_prev_focus = -2; /* [R3-3] treat the first interactive frame as a focus-entry (no cycle) */
        /* [round UB] RANDOM is an entry LEFT of the first track where it is offered. */
        if (!frontend_track_random_offered()) s_track_random = 0;

        /* Validate track index for cup modes: skip locked/invalid NPC groups */
        /* Determine track max for current mode. [2026-06-19] Net play can now
         * pick the migrated TD6 tracks (menu slots 26-36) too: both peers share
         * identical assets and the selected slot index propagates in the race
         * config, so it loads deterministically. Previously net was capped at 18
         * (the 19 native TD5 tracks), hiding every TD6 track from the host's
         * picker. All modes now use the full unlocked bound. */
        s_track_max = s_total_unlocked_tracks;
        /* An out-of-range / stale selection opens on track 0. [round UB] The old 2P
         * "?" (-1) list entry is gone: RANDOM is s_track_random now, every mode. */
        if (s_selected_track >= s_track_max || s_selected_track < 0)
            s_selected_track = 0;
        /* Never open parked on a selector-excluded slot — drag strip (19) or a
         * championship cup (20-25), see frontend_track_excluded_from_selector. */
        if (frontend_track_excluded_from_selector(s_selected_track)) s_selected_track = 0;

        /* [RACE OPTIONS 2026-07-04] The per-race option rows (OPPONENTS, TRAFFIC,
         * POLICE, DIFFICULTY, DYNAMICS) plus CHECKPOINT TIMERS, POWER-UPS, CAR
         * TOUGHNESS and DEFORMATION moved onto the dedicated RACE OPTIONS screen
         * (button 3 navigates there); the main column keeps only TRACK / DIRECTION
         * / LAPS / RACE OPTIONS / OK / BACK. See trksel_build_main_buttons +
         * Screen_RaceOptions above. */
        s_race_difficulty = g_td5.difficulty_tier;
        if (s_race_difficulty < 0) s_race_difficulty = 0;
        if (s_race_difficulty > 2) s_race_difficulty = 2;
        s_track_direction = 0;   /* Forwards to start (matches the original label) */
        trksel_build_main_buttons();
        /* The MP simultaneous car grid (pad-driven) hides the mouse cursor and
         * its all-ready path lands directly here — restore it so this screen's
         * mouse interaction is usable on every entry path. [cursor-fix 2026-06-12] */
        frontend_set_cursor_visible(1);

        /* Network track-pick (entered from the lobby's SELECT TRACK, flow
         * context 4): the global ESC/back handler navigates to s_return_screen,
         * which defaults to CAR_SELECTION (the parent). Point it at the lobby so
         * ESC matches the OK/Back exit dispatch in state 8. [2026-06-07] */
        if (s_flow_context == 4)
            s_return_screen = TD5_SCREEN_NETWORK_LOBBY;

        /* Create 0x128 x 0xB8 info surface */
        frontend_load_tga("Front_End/TrackSelect.tga", "Front_End/FrontEnd.zip");

        s_track_direction = 0;
        s_track_switch_tick = 16; /* holds preview settled during button slide-in (state 3); reset to 0 in state 5 */
        frontend_load_selected_track_preview();
        /* Row visibility (Direction hidden on forward-only tracks, Laps hidden on
         * point-to-point tracks) was already applied by trksel_build_main_buttons
         * for the current track; nothing track-dependent needs re-applying here. */
        /* [LAYOUT 2026-06-26 /fix] One-shot button-rect dump — verifies the
         * compressed option-row spacing + DYNAMICS-just-above-OK/BACK placement
         * and that the DYNAMICS row is active (so its new ◄► arrows render).
         * Screenshots come back black in headless sessions, so this is the
         * runtime check. Logged at state-0 init only (not per frame). */
        {
            int bi;
            TD5_LOG_I(LOG_TAG, "TrackSel layout: count=%d dyn_btn=%d auto_btn=%d cup=%d flow=%d",
                      s_button_count, s_trksel_dyn_btn, s_trksel_auto_btn, cup_mp, s_flow_context);
            for (bi = 0; bi < s_button_count; bi++)
                TD5_LOG_I(LOG_TAG, "  btn[%d] '%s' x=%d y=%d w=%d h=%d hidden=%d active=%d",
                          bi, s_buttons[bi].label, s_buttons[bi].x, s_buttons[bi].y,
                          s_buttons[bi].w, s_buttons[bi].h, s_buttons[bi].hidden,
                          s_buttons[bi].active);
        }
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;

    case 1: case 2: /* Present + tick */
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 3: /* Slide-in: 39 frames */
        /* (Direction-button visibility is set in case 0 and refreshed on each
         * track cycle in case 4 — see frontend_update_direction_button_visibility.) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            /* Original goes to state 5 (load preview) then state 8 (slide-in) on initial entry.
             * Route through state 5 so the 16-frame preview slide-in plays here too
             * [CONFIRMED @ frontend_screens_decompiled.c line 1222]. */
            TD5_LOG_I(LOG_TAG, "TrackSel: button slide-in complete, starting preview slide-in");
            s_inner_state = 5;
        }
        break;

    case 4: /* Main interaction: track preview + navigation */
#ifndef TD5RE_RELEASE
        /* [RACE OPTIONS 2026-07-04] Dev headless-verify hook: auto-navigate to the
         * RACE OPTIONS screen once so its button layout + gating land in the log
         * (frontend screenshots come back black). TD5RE_RACEOPTS_AUTOOPEN=1. */
        {
            static int s_ro_autoopened = 0;
            const char *e = getenv("TD5RE_RACEOPTS_AUTOOPEN");
            if (!s_ro_autoopened && e && e[0] == '1') {
                s_ro_autoopened = 1;
                raceopts_open((int)td5_frontend_get_screen(), 0, RO_BACK_PARENT);
                break;
            }
        }
#endif
        /* [round UB 2026-11-08] Track the focus on idle frames too. It was only
         * updated on input frames, so the FIRST arrow after the screen opened (focus
         * already on TRACK, prev still -2) counted as a focus entry and was dropped:
         * one LEFT from Moscow did nothing, the second reached RANDOM. A real focus
         * move onto TRACK still arrives on an input frame and is still caught. */
        if (!s_input_ready) s_trksel_prev_focus = s_selected_button;
        if (s_input_ready) {
            int delta = frontend_option_delta();
            int selected_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            /* [R3-3 2026-06-19] Suppress the track CYCLE on the single frame focus
             * first LANDS on the Track selector (button 0). Same class as the R6
             * randomize-on-leave fix: a focus-change event must not be read as a
             * value change. Moving focus onto button 0 (e.g. pressing UP from the
             * Direction row, or a diagonal analog stick whose horizontal bias also
             * sets the LEFT/RIGHT bit) was cycling the track immediately — both via
             * a stale s_arrow_input L/R bit AND via the hold-repeater's stale
             * static timer (frontend_trksel_hold_repeat is only CALLED while
             * selected_button==0, so its prev_held/next_ms freeze when focus is
             * elsewhere and can fire a phantom repeat the instant focus returns).
             * Tracking the previously-focused button lets us drop the delta for
             * exactly that entry frame; an EXPLICIT LEFT/RIGHT pressed on a later
             * frame (when focus is already settled on 0) still cycles normally.
             * s_trksel_prev_focus is a module static reset to -2 at screen init. */
            int focus_entered_track = (selected_button == 0 && s_trksel_prev_focus != 0);
            s_trksel_prev_focus = selected_button;
            /* [#21] Hold-to-scroll: while the TRACK selector (button 0) is focused
             * and no edge fired this frame, fold in the auto-repeat so holding
             * LEFT/RIGHT keeps cycling tracks (first press still comes from the
             * edge delta above). frontend_trksel_hold_repeat() is still CALLED on
             * the entry frame (so its prev_held/next_ms re-sync to the live held
             * state and can't fire a phantom repeat next frame), but its result is
             * discarded there. */
            if (selected_button == 0 && delta == 0) {
                int hb = frontend_trksel_hold_repeat();
                if (!focus_entered_track) {
                    if (hb == 1)      delta = -1;
                    else if (hb == 2) delta = +1;
                }
            }
            if (focus_entered_track) delta = 0;   /* landing focus here is not a track change */
            if (selected_button == 0 && delta != 0) {
                /* Cycle track index, skipping tracks whose level zips are absent */
                if (s_network_active) {
                    frontend_cycle_track(delta, 0, s_track_max + 1);
                } else {
                    /* wrap 0..track_max-1; [round UB] RANDOM sits LEFT of the
                     * first track where frontend_track_random_offered says so */
                    if (s_selected_track < 0) s_selected_track = 0;  /* drop any stale -1 */
                    frontend_track_ring_step(delta, trksel_cycle_track, s_track_max);
                }
                frontend_play_sfx(2); /* ping2.wav cycle */
                TD5_LOG_I(LOG_TAG, "TrackSel CYCLED: track=%d level=%d name=%s",
                          s_selected_track, td5_asset_level_number(s_selected_track),
                          s_track_random ? "RANDOM" : frontend_get_track_name(s_selected_track));

                /* Hide text+image immediately so render on THIS frame shows neither
                 * (old preview still loaded, new s_selected_track already set).
                 * Case 5 loads new preview next frame; case 9 runs the 16-frame slide-in. */
                s_track_switch_tick = 0;
                /* Re-evaluate the Direction toggle + Laps row for the new track
                 * (hide on forward-only/circuit tracks, restore on reverse-capable). */
                frontend_update_direction_button_visibility(1, 1);
                frontend_update_laps_button_visibility(2);
                frontend_random_track_rows(1, 2);   /* [round UB] */
                /* [AUTO TRACK STUDIO TRACK-SELECT 2026-09-12] Show/hide the AUTO
                 * TRACK STUDIO button for the newly selected track. */
                frontend_trksel_refresh_auto_btn();
                frontend_trksel_refresh_geo_btn();
                s_inner_state = 5;
            }

            /* Direction toggle: 0=Forwards, 1=Backwards. Gated on the track
             * actually having reverse data — forward-only/circuit tracks hide
             * this button (see frontend_update_direction_button_visibility), and
             * the guard here keeps the toggle inert even if reached by another
             * path. Mirrors original 0x00427630 which only flips when the track's
             * reverse flag is set. */
            if (selected_button == 1 && !s_buttons[1].hidden &&
                (delta != 0 || s_button_index == 1)) {
                s_track_direction = !s_track_direction;
                strncpy(s_buttons[1].label,
                        s_track_direction ? SNK_BackwardsButTxt : SNK_ForwardsButTxt,
                        sizeof(s_buttons[1].label) - 1);
                s_buttons[1].label[sizeof(s_buttons[1].label) - 1] = '\0';
            }

            /* [RACE OPTIONS MODAL 2026-07-04] LAPS (button 2) is the only value
             * row left on the main column; OPPONENTS / TRAFFIC / POLICE /
             * DIFFICULTY / DYNAMICS all moved into the RACE OPTIONS modal. */
            if (delta != 0 && selected_button == 2 && !s_buttons[2].hidden) {  /* laps (value+1) */
                s_game_option_laps += delta;
                if (s_game_option_laps < 0) s_game_option_laps = 0;
                if (s_game_option_laps > 9) s_game_option_laps = 9;
                frontend_play_sfx(2);
            }

            /* [RACE OPTIONS 2026-07-04] RACE OPTIONS (button 3) navigates to the
             * dedicated screen, remembering which track-select opened it so OK /
             * BACK / ESC return here. set_screen resets s_button_index to -1, so
             * the OK/Back/randomize checks below are inert on this frame. */
            if (s_button_index == 3) {
                /* Track-select RACE OPTIONS button: open as an overlay step that
                 * returns here on OK/BACK (no launch — track-select's own OK
                 * launches). */
                raceopts_open((int)td5_frontend_get_screen(), 0, RO_BACK_PARENT);
            }

            if (s_button_index == 4) { /* OK */
                if (frontend_roam_entry_selected()) {   /* [roam QA] FREE ROAM: its setup */
                    if (frontend_local_mp()) {          /* [roam RA] FREE ROAM is single player (the subline says so) */
                        frontend_play_sfx(10);
                        TD5_LOG_I(LOG_TAG, "FREE ROAM entry: refused, %d humans (free roam is single player)", s_num_human_players);
                        break;
                    }
                    frontend_roam_entry_open(TD5_SCREEN_TRACK_SELECTION);
                    break;
                }
                if (frontend_gen_ok_to_settings(TD5_SCREEN_TRACK_SELECTION)) break;   /* [roam HA] */
                /* Lock enforcement */
                int locked = (s_selected_track >= 0 && s_selected_track < 37 &&
                             s_track_lock_table[s_selected_track] != 0 &&
                             !s_network_active && !s_cheat_unlock_all);
                /* [F11b] the GEOSPATIAL entry: see frontend_geo_entry_on_ok */
                if (locked || !frontend_geo_entry_on_ok()) {
                    frontend_play_sfx(10);
                } else {
                    g_td5.reverse_direction = s_track_direction;
                    /* [S02 (c) 2026-06-04] Persist the lap choice (re-homed from
                     * Game Options, which no longer owns this setting).
                     * [dynamic-traffic] Persist the traffic volume picked on
                     * this screen too. */
                    g_td5.ini.laps    = s_game_option_laps;
                    /* [dynamic-traffic] Persist the full 0..4 volume (was & 3,
                     * which truncated VERY HIGH to OFF on save). */
                    g_td5.ini.traffic = s_game_option_traffic;
                    if (g_td5.ini.traffic < 0) g_td5.ini.traffic = 0;
                    if (g_td5.ini.traffic > TD5_TRAFFIC_VOLUME_COUNT - 1)
                        g_td5.ini.traffic = TD5_TRAFFIC_VOLUME_COUNT - 1;
                    td5_ini_persist_options();
                    /* [2026-06-12] Per-race AI difficulty: commit the row into
                     * the live tier read by InitializeRaceActorRuntime
                     * (@0x00432E60) + AdjustCheckpointTimersByDifficulty
                     * (@0x0040A530). NOT persisted to the INI — the Game
                     * Options global is untouched, and ConfigureGameTypeFlags
                     * re-derives the tier from it on the next main-menu mode
                     * selection, so Quick Race never inherits this pick. */
                    /* [RACE OPTIONS MODAL 2026-07-04] Difficulty is edited in the
                     * modal (per-race s_race_difficulty). When the modal hid that
                     * row (0 opponents / Quick Race / Cop Chase) it stays equal to
                     * the g_td5.difficulty_tier seeded at init, so this is a no-op
                     * there; otherwise commit the pick to the live tier. */
                    if (g_td5.difficulty_tier != s_race_difficulty) {
                        TD5_LOG_I(LOG_TAG, "TrackSel OK: per-race difficulty tier %d -> %d",
                                  g_td5.difficulty_tier, s_race_difficulty);
                        g_td5.difficulty_tier = s_race_difficulty;
                    }
                    s_return_screen = -1; /* launch race */
                    s_inner_state = 6;
                }
            }

            /* Back (button 5 after the RACE OPTIONS consolidation: TRACK 0 /
             * DIRECTION 1 / LAPS 2 / RACE OPTIONS 3 / OK 4 / BACK 5). The old
             * "not the RANDOMIZE chip" guard went away with the chip (W3). */
            if (s_button_index == 5) { /* Back */
                s_gen_settings_seen = -1;
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 6;
            }

            /* [AUTOTRACK R2 item 25] AUTO TRACK OPTIONS. Same focus-agreement
             * guard the randomize chip uses: this button is created past the
             * fixed rows, so in a flow with fewer buttons a stray s_button_index
             * could alias it and open the screen on a focus change. */
            if (s_trksel_auto_btn >= 0 &&
                s_button_index == s_trksel_auto_btn &&
                s_selected_button == s_trksel_auto_btn) {
                frontend_play_sfx(3);
                s_gen_settings_seen = s_selected_track;
                s_at_parent_screen = TD5_SCREEN_TRACK_SELECTION;
                td5_frontend_set_screen(TD5_SCREEN_AUTOTRACK_OPTIONS);
                break;
            }

            /* [GEO GENERATOR 2026-10-07] GEOSPATIAL TRACK GENERATOR -> the OSM
             * map screen. Same focus-agreement guard as the STUDIO chip: this
             * button is created past the fixed rows, so in a flow with fewer
             * buttons a stray s_button_index could alias it and open the map
             * on a focus change. */
            if (s_trksel_geo_btn >= 0 &&
                s_button_index == s_trksel_geo_btn &&
                s_selected_button == s_trksel_geo_btn &&
                !s_buttons[s_trksel_geo_btn].disabled) {
                frontend_play_sfx(3);
                s_gen_settings_seen = s_selected_track;
                frontend_geo_generator_set_parent(TD5_SCREEN_TRACK_SELECTION);
                td5_frontend_set_screen(TD5_SCREEN_GEO_GENERATOR);
                break;
            }

        }

        break;

    case 5: /* Track change: load new preview, start slide-in animation */
        /* Original: frame 1 clears text surface, frame 2 loads preview → state 8 (slide-in).
         * Source port: load immediately, then run slide-in via state 9.
         * Both text and preview animate together via s_track_switch_tick [CONFIRMED @ 0x427984]. */
        frontend_load_selected_track_preview();
        s_track_switch_tick = 0;
        TD5_LOG_I(LOG_TAG, "TrackSel: track change slide-in start track=%d", s_selected_track);
        s_inner_state = 9;
        break;

    case 6: /* Slide-out prep */
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 7;
        break;

    case 7: /* Slide-out animation (~1200ms) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_inner_state = 8;
        }
        break;

    case 8: /* Exit dispatch */
        /* [CUP TRACK SELECT] On the forked cup picker, OK (s_return_screen==-1)
         * stores this race's chosen track and either advances to the next race's
         * pick or, on the last race, commits the list and launches race 1. Back
         * (s_return_screen!=-1) steps back a pick, or cancels to car-select from
         * the first pick. Intercept BEFORE the normal launch/nav dispatch. */
        if (cup_mp) {
            if (s_return_screen == -1) {            /* OK: record this race's pick */
                if (s_cup_pick_index >= 0 && s_cup_pick_index <= TD5_CUP_MAX_RACES) {
                    s_cup_user_tracks[s_cup_pick_index]  = s_selected_track;
                    s_cup_user_dirs[s_cup_pick_index]    = s_track_direction;
                    s_cup_user_traffic[s_cup_pick_index] = s_game_option_traffic;
                    s_cup_user_cops[s_cup_pick_index]    = s_game_option_cops & 1;
                    s_cup_user_laps[s_cup_pick_index]    = s_game_option_laps;
                }
                TD5_LOG_I(LOG_TAG, "Cup pick %d/%d: track=%d dir=%d laps=%d traffic=%d police=%d",
                          s_cup_pick_index + 1, s_cup_user_count,
                          s_selected_track, s_track_direction, s_game_option_laps,
                          s_game_option_traffic, s_game_option_cops & 1);
                s_cup_pick_index++;
                if (s_cup_pick_index < s_cup_user_count) {
                    /* More races to pick — re-enter the picker for the next one.
                     * Keep the cursor on the just-picked track as a starting point. */
                    td5_frontend_set_screen(TD5_SCREEN_CUP_TRACK_SELECT);
                    break;
                }
                /* All races chosen — commit. */
                s_cup_user_active    = 1;
                s_selected_track     = s_cup_user_tracks[0];
                s_track_direction    = s_cup_user_dirs[0];
                g_td5.reverse_direction = s_cup_user_dirs[0];
                if (s_cup_pick_is_mp) {
                    /* Multiplayer cup: feed the chosen list into the cup machinery
                     * (mpcup_build_track_list reads cup_track_indices). End any prior
                     * series so td5_game_mp_cup_begin rebuilds from the new list. */
                    int i;
                    for (i = 0; i < s_cup_user_count && i < TD5_CUP_MAX_RACES; i++)
                        g_td5.mp_mode_config.cup_track_indices[i] = s_cup_user_tracks[i];
                    td5_game_mp_cup_end();
                    TD5_LOG_I(LOG_TAG,
                              "MP cup track-select: committed %d tracks (track[0]=%d)",
                              s_cup_user_count, s_selected_track);
                    if (s_flow_context == 4) {
                        /* Network host pre-selected the cup tracks from the lobby —
                         * return there; the host starts the race separately. */
                        td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
                        break;
                    }
                    frontend_init_race_schedule();
                    frontend_init_display_mode_state();
                    break;
                }
                /* Single-player cup: launch race 1; per-race override in
                 * frontend_init_race_schedule applies s_cup_user_tracks[r]. */
                s_race_within_series = 0;
                TD5_LOG_I(LOG_TAG,
                          "SP cup track-select: committed %d tracks, launching race 1 (track=%d)",
                          s_cup_user_count, s_selected_track);
                frontend_init_race_schedule();
                frontend_init_display_mode_state();
                break;
            } else {                                /* Back */
                if (s_cup_pick_index > 0) {
                    /* Step back to the previous race's pick and re-show it. */
                    s_cup_pick_index--;
                    s_selected_track  = s_cup_user_tracks[s_cup_pick_index];
                    s_track_direction = s_cup_user_dirs[s_cup_pick_index];
                    TD5_LOG_I(LOG_TAG, "Cup track-select: back to pick %d/%d",
                              s_cup_pick_index + 1, s_cup_user_count);
                    td5_frontend_set_screen(TD5_SCREEN_CUP_TRACK_SELECT);
                    break;
                }
                /* Cancel cup track-select from the first pick — back to the parent
                 * (network host: lobby; otherwise car-select). */
                s_cup_user_active = 0;
                TD5_LOG_I(LOG_TAG, "Cup track-select: cancelled at race 1 -> %s",
                          (s_flow_context == 4) ? "lobby" : "car select");
                td5_frontend_set_screen((s_flow_context == 4)
                                        ? TD5_SCREEN_NETWORK_LOBBY
                                        : TD5_SCREEN_CAR_SELECTION);
                break;
            }
        }
        /* Quick Race (context 2): go to screen 7 */
        /* Network (context 4): CreateFrontendNetworkSession() */
        /* Normal (return == -1): launch race */
        /* Back (return != -1): nav to screen */
        if (s_flow_context == 2) {
            td5_frontend_set_screen(TD5_SCREEN_QUICK_RACE);
        } else if (s_flow_context == 4) {
            /* Network: create session and go to lobby */
            td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
        } else if (s_return_screen == -1) {
            (void)frontend_geo_entry_launch_roam(s_num_ai_opponents);   /* [F11a] GEOSPATIAL: race in the city */
            frontend_init_race_schedule();
            frontend_init_display_mode_state();
        } else {
            td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        }
        break;

    case 9: /* Track-switch slide-in: 16 frames [CONFIRMED @ 0x427e96 original state 8].
             * Single tick counter drives both preview (slides from right) and text (slides from above).
             * Original: tick * -0x10 + 0x22e for preview x; (tick-0x10)*0x10 + base for text y. */
        s_track_switch_tick += s_fe_logic_ticks;
        if (s_track_switch_tick >= 16) {
            s_track_switch_tick = 16; /* settled: render offsets become 0 */
            TD5_LOG_I(LOG_TAG, "TrackSel: track change slide-in complete");
            frontend_play_sfx(4); /* completion chime [CONFIRMED @ 0x427e96] */
            s_inner_state = 4;
        }
        break;
    }
}

void Screen_PostRaceHighScore(void) {
    switch (s_inner_state) {
    case 0: /* Init: load BG, create surfaces, buttons */
        frontend_init_return_screen(TD5_SCREEN_HIGH_SCORE);
        TD5_LOG_D(LOG_TAG, "PostRaceHighScore: init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_anim_complete = 0;
        /* Create 0x208 x 0x90 score panel surface (black fill) */
        /* Create nav button + OK button */
        /* [FIXED 2026-06-01 v2] Nav-bar selector + OK button — FAITHFUL native positions,
         * read from the original's RESOLVED auto-layout in runtime memory (button table
         * @0x499c78, the -0x208/-0x130 auto-layout sentinels resolve to these):
         *   button 0 (nav bar): origin (0x73,0x61)=(115,97), 0x208x0x20 = 520x32
         *   button 1 (OK)     : origin (115,377),            0x60 x0x20 = 96x32
         * The prior y128 was derived from the widescreen-PATCHED exe, whose ~1.275x vertical
         * frontend stretch renders the nav text at screen-y ~140-158 (= native ~103-118); the
         * previous fix wrongly treated those stretched screen pixels as native coords. With the
         * faithful button y=97, the centered track name (drawn at ty=nav_by+6, see ~line 6175)
         * lands at native top 103 — matching the de-stretched original. OK was likewise off
         * (port 120,416 vs faithful 115,377). The track name itself is button-centered, which
         * mirrors the original: RebuildFrontendButtonSurface(0,0,SNK_TrackNames[pool]) draws
         * the label MeasureOrCenter'd across the 520px button width. */
        frontend_create_button(NULL, 115, 97, 520, 32);    /* nav bar selector */
        frontend_create_button(SNK_OkButTxt, 115, 377, 96, 32);  /* OK button */
        frontend_set_cursor_visible(0);
        frontend_play_sfx(5);
        s_score_category_index = 0;
        /* [#2b] The Records browse screen walks the 26 authored TD5 groups by L/R;
         * clear any stale TD6 post-race flag so the overlay shows the TD5 groups
         * (not a leftover TD6 record table from the last race). */
        s_postrace_td6_level = 0;
        /* [FIXED 2026-06-01] Records browsing has no "just-inserted" row, so no row
         * is highlighted here. -1 keeps the shared high-score overlay from golding a
         * stale rank (NAME_ENTRY sets s_score_insert_pos to the real inserted rank). */
        s_score_insert_pos = -1;
        /* [TD5RE HS-MP] Likewise drop any multi-row highlight left by the last MP
         * race, or browsing would gold every row that race happened to insert. */
        s_score_insert_mask = 0;
        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: case 2: /* Present, reset tick, draw score entry 0 */
        frontend_present_buffer();
        s_anim_tick = 0;
        s_inner_state++;
        break;

    case 3: /* Slide-in: 39 frames */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            frontend_set_cursor_visible(1);
            frontend_play_sfx(4);
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;

    case 4: case 5: /* Static display (2 frames) */
        s_inner_state = 6;
        break;

    case 6: /* Interactive: L/R arrows browse score categories */
        if (s_input_ready) {
            int delta = frontend_option_delta();
            if (delta != 0) {
                s_score_category_index += delta;
                /* High score screen: the 20 TD5 race tracks (0..19) PLUS the 11
                 * migrated TD6 tracks (display indices 26..36) are accessible
                 * regardless of lock state. Wrap [0..36], the overlay shows TD6
                 * placeholder records for the 26..36 slots (see
                 * frontend_render_high_score_overlay).
                 * [TD5RE] The 6 single-player CUP categories (groups 20..25) are
                 * excluded from the Records browse — skip over them in the same
                 * direction the player is cycling. */
                if (s_score_category_index > 36) s_score_category_index = 0;
                if (s_score_category_index < 0)  s_score_category_index = 36;
                while (s_score_category_index >= 20 && s_score_category_index <= 25) {
                    s_score_category_index += (delta >= 0) ? 1 : -1;
                    if (s_score_category_index > 36) s_score_category_index = 0;
                    if (s_score_category_index < 0)  s_score_category_index = 36;
                }
                /* Menu-move nav sound on track change. The original plays sound id 2
                 * (DXSound::Play(2)) centrally for arrow-capable L/R changes in the
                 * shared frontend input handler [CONFIRMED @ 0x0042687c, handler
                 * UpdateFrontendDisplayModeSelection @ 0x00426580]. The port's central
                 * keyboard handler only fires sfx(2) when a horizontal cycle moves the
                 * selected button, which the High Scores nav bar never does, so play it
                 * explicitly here like the other option-cycle screens (e.g. line 10103). */
                frontend_play_sfx(2); /* ping2.wav cycle */
                TD5_LOG_I(LOG_TAG, "PostRaceHighScore: track nav delta=%d -> category=%d (sfx 2)",
                          delta, s_score_category_index);
            }
            if (s_button_index == 1) { /* OK */
                s_inner_state = 7;
            }
        }
        break;

    case 7: /* Prep slide-out */
        frontend_set_cursor_visible(0);
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;

    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            /* Return to caller or init race.
             * When s_return_screen == -1: original calls InitializeFrontendDisplayModeState
             * which unconditionally calls WritePackedConfigTd5 to flush high-score table.
             * [CONFIRMED @ 0x00413b60 / 0x00414aa0] */
            if (s_return_screen == -1) {
                frontend_init_race_schedule();
                TD5_LOG_I(LOG_TAG, "PostRaceHighScore: writing config (high-score flush)");
                td5_save_write_config(NULL);
            } else {
                /* [MP 2026-06-23] After a multiplayer race the post-race screens
                 * should return to the LOBBY (so players can set up another),
                 * not the main menu. return_to_lobby -> MP/net lobby when a
                 * session is active, else MAIN_MENU (single-player unchanged). */
                td5_frontend_return_to_lobby();
            }
        }
        break;
    }
}

/* [item 17 2026-06-14] Race-results screen fixes: entry slide-in animation +
 * restrict car-cycling to when the selector bar is focused. Gated by
 * TD5RE_RESULTS_FIX (default on; "0" restores the old behavior). */
static int results_fix_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_RESULTS_FIX");
        TD5_LOG_I(LOG_TAG, "results-screen fix %s (TD5RE_RESULTS_FIX)",
                  v ? "ENABLED" : "disabled");
    }
    return v;
}

/* [#1 2026-06-16] Race-results ENTRY slide-in. Every other frontend screen
 * advances its slide-in state via frontend_update_timed_animation(0x27, 650)
 * (650 ms; see Screen_QuickRaceMenu/TrackSelection case 3, Screen_CarSelection
 * case 3, Screen_PostRaceHighScore case 3) — the results screen instead used a
 * bespoke tick counter, and the default all-players SUMMARY view (drawn at fixed
 * column centres) ignored the panel slide entirely, so it "popped" in with NO
 * animation. When ON, state 3 is driven by the SAME timed-animation helper and
 * the summary table slides in horizontally with the panel; "0" restores the old
 * tick-based behaviour (and the summary's static draw). */
static int results_anim_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_RESULTS_ANIM");
        TD5_LOG_I(LOG_TAG, "results-screen entry slide-in (#1) %s (TD5RE_RESULTS_ANIM)",
                  v ? "ENABLED" : "disabled");
    }
    return v;
}

/* ========================================================================
 * [#10] All-players race-end SUMMARY
 * ========================================================================
 *
 * Reworks the post-race results from the original one-car-at-a-time browse
 * (the single-slot stat sheet in frontend_render_race_results_overlay) into a
 * single TABLE that shows EVERY participating racer at once, with per-racer:
 * finishing POSITION, player/car, TOP SPEED, AVERAGE SPEED, plus the new
 * telemetry COLLISIONS / TIME ON AIR / DRIFTS (g_race_metrics, accumulated each
 * sim tick in td5_physics_accumulate_metrics).
 *
 * Knob: TD5RE_RACE_SUMMARY (default ON). When ON, Screen_RaceResults disables
 * the L/R per-car browse (state 6) so the panel stays put and this all-players
 * table is what shows; "0" restores the faithful one-at-a-time results screen.
 *
 * RENDER WIRING (the one cross-file line this needs — see report): the frontend
 * draw happens in td5_frontend.c's render switch, which clears the frame AFTER
 * the screen handler runs, so this table must be drawn from the RENDER path.
 * frontend_render_race_summary_overlay() is exported for that; td5_frontend.c
 * must call it for TD5_SCREEN_RACE_RESULTS when race_summary_on() (one line +
 * an extern decl). Until that line lands the OLD single-slot overlay renders. */
int frontend_race_summary_on(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_RACE_SUMMARY");
        TD5_LOG_I(LOG_TAG, "race-end all-players summary %s (TD5RE_RACE_SUMMARY)",
                  v ? "ENABLED" : "disabled");
    }
    return v;
}

/* Speed: raw internal units -> MPH/KPH, identical to the HUD speedometer and
 * frontend_convert_speed (kept local since that helper is file-static to
 * td5_frontend.c). */
static int frontend_summary_speed_disp(int raw, int kph) {
    if (raw < 0) raw = 0;
    return kph ? (raw * 256 + 389) / 778    /* KPH [CONFIRMED @0x438ebc] */
               : (raw * 256 + 625) / 1252;  /* MPH [CONFIRMED @0x438ed4] */
}

/* [#17 2026-06-15] Knob for the race-results AI car-name fix. Default ON =
 * proper pretty display name (the same name the High-Scores / car-select screens
 * show); TD5RE_SUMMARY_CARNAME=0 restores the legacy raw config.nfo line-1 read
 * with the "CAR %d" / underscore-style fallback. */
static int frontend_summary_carname_pretty(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_SUMMARY_CARNAME");
        TD5_LOG_I(LOG_TAG, "race-results AI car names (#17) %s (TD5RE_SUMMARY_CARNAME)",
                  v ? "PRETTY display name" : "legacy raw");
    }
    return v;
}

/* Copy `src` into dst[dst_cap], converting '_' -> ' ' and stopping at EOL/NUL
 * (and at the first whitespace when stop_at_space). Mirrors td5_frontend.c's
 * frontend_copy_pretty_text (file-static there, so it can't be shared) so summary
 * names read identically to the rest of the UI — no underscores, no raw IDs.
 * Returns 1 if it wrote a non-empty string. */
static int frontend_summary_copy_pretty(char *dst, size_t dst_cap, const char *src, int stop_at_space) {
    size_t di = 0;
    if (!dst || dst_cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    while (*src && di + 1 < dst_cap) {
        char ch = *src++;
        if (ch == '\r' || ch == '\n') break;
        if (stop_at_space && (ch == ' ' || ch == '\t')) break;
        dst[di++] = (ch == '_') ? ' ' : ch;
    }
    dst[di] = '\0';
    return dst[0] != '\0';
}

/* Read line `line_no` (0-based) of `entry` in `archive`, prettified into out.
 * first_token=1 keeps only the first whitespace token (the config.eng display-name
 * convention). Returns 1 on a non-empty result. Used to mirror the High-Scores
 * short-name and the car-select display-name readers without touching the
 * file-static helpers in td5_frontend.c. */
static int frontend_summary_read_pretty_line(const char *entry, const char *archive,
                                             int line_no, int first_token,
                                             char *out, size_t out_cap) {
    int sz = 0, ok = 0;
    char *data;
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    if (!archive) return 0;
    data = (char *)td5_asset_open_and_read(entry, archive, &sz);
    if (data && sz > 0) {
        int i = 0, ln = 0;
        while (ln < line_no && i < sz) {                 /* skip to the target line */
            while (i < sz && data[i] != '\n' && data[i] != '\r') i++;
            while (i < sz && (data[i] == '\r' || data[i] == '\n')) i++;
            ln++;
        }
        /* Copy the raw line slice into a bounded temp, then prettify into out. */
        char raw[64]; int j = 0;
        while (i < sz && j + 1 < (int)sizeof(raw) &&
               data[i] != '\r' && data[i] != '\n' && data[i] != '\0')
            raw[j++] = data[i++];
        raw[j] = '\0';
        ok = frontend_summary_copy_pretty(out, out_cap, raw, first_token);
    }
    if (data) free(data);
    return ok;
}

/* SHORT car name for a RACE SLOT, read lazily from the car's archive and cached.
 * [#17] Returns the PROPER pretty display name — the same name the High-Scores
 * table (frontend_get_car_short_name) and the car-select screens
 * (frontend_get_car_display_name) show — so AI cars no longer render the raw car
 * ID / an underscore-style name. Source order matches those readers: config.nfo
 * line 1 (short name) -> config.eng token 0 -> config.nfo line 0 -> zip basename,
 * all with '_' converted to ' '. Per-slot car index comes from
 * g_td5.ai_car_indices[] (set for every slot incl. slot 0 at schedule build).
 * Those UI readers are file-static in td5_frontend.c (not exported in any header),
 * so the pretty + fallback chain is replicated here rather than extern-called.
 * TD5RE_SUMMARY_CARNAME=0 restores the legacy raw read. */
static const char *frontend_summary_car_name(int slot) {
    static char  s_name[TD5_MAX_RACER_SLOTS][24];
    static int   s_loaded[TD5_MAX_RACER_SLOTS];
    static int   s_for_car[TD5_MAX_RACER_SLOTS];
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return "";
    int car = (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) ? g_td5.ai_car_indices[slot] : 0;
    /* [round VC 2026-11-09] A cop chase swaps slot 0's car to a police car in
     * g_td5.car_index (td5_game.c cop-car forcing loop), not in ai_car_indices[0]:
     * read the car the slot really drove, or the cop row names the menu pick. */
    if (td5_game_is_wanted_mode()) {
        int real = td5_game_get_slot_driven_car(slot);   /* [round F FB] a mid-race police-car swap counts */
        if (real >= 0) car = real;
    }
    if (s_loaded[slot] && s_for_car[slot] == car) return s_name[slot];
    s_loaded[slot]  = 1;
    s_for_car[slot] = car;
    s_name[slot][0] = '\0';

    const char *zip = (car >= 0 && car < td5_car_total_count()) ? s_car_zip_paths[car] : NULL;

    if (!frontend_summary_carname_pretty()) {
        /* Legacy path: raw config.nfo line 1, "CAR %d" fallback. */
        if (zip) {
            int sz = 0;
            char *data = (char *)td5_asset_open_and_read("config.nfo", zip, &sz);
            if (data && sz > 0) {
                int i = 0;
                while (i < sz && data[i] != '\n' && data[i] != '\r') i++;   /* skip line 0 */
                while (i < sz && (data[i] == '\r' || data[i] == '\n')) i++;
                int j = 0;
                while (i < sz && j + 1 < (int)sizeof(s_name[slot]) &&
                       data[i] != '\r' && data[i] != '\n' && data[i] != '\0')
                    s_name[slot][j++] = data[i++];
                s_name[slot][j] = '\0';
            }
            if (data) free(data);
        }
        if (!s_name[slot][0])
            snprintf(s_name[slot], sizeof(s_name[slot]), "CAR %d", car);
        return s_name[slot];
    }

    /* Pretty path (default): match the High-Scores / car-select name chain. */
    if (zip) {
        /* 1) config.nfo line 1 = the short name the High-Scores table uses. */
        if (frontend_summary_read_pretty_line("config.nfo", zip, 1, 0,
                                              s_name[slot], sizeof(s_name[slot])))
            return s_name[slot];
        /* 2) config.eng token 0 = the car-select DISPLAY name (first whitespace
         *    token, prettified) — same as frontend_get_car_display_name. */
        if (frontend_summary_read_pretty_line("config.eng", zip, 0, 1,
                                              s_name[slot], sizeof(s_name[slot])))
            return s_name[slot];
        /* 3) config.nfo line 0 = the long display line (whole line). */
        if (frontend_summary_read_pretty_line("config.nfo", zip, 0, 0,
                                              s_name[slot], sizeof(s_name[slot])))
            return s_name[slot];
        /* 4) zip basename minus extension, prettified. */
        {
            const char *base = strrchr(zip, '/');
            base = base ? base + 1 : zip;
            if (frontend_summary_copy_pretty(s_name[slot], sizeof(s_name[slot]), base, 0)) {
                char *dot = strrchr(s_name[slot], '.');
                if (dot) *dot = '\0';
                if (s_name[slot][0]) return s_name[slot];
            }
        }
    }
    /* Absolute last resort (no archive at all): a neutral label, no underscores. */
    snprintf(s_name[slot], sizeof(s_name[slot]), "CAR %d", car);
    return s_name[slot];
}

/* Build the ordered list of racer slots to show: finishers first (by finish
 * position), then any not-yet-finished/DNF racers, capped at the racer field.
 * Returns the count written to order[]. */
static int frontend_summary_build_order(int order[TD5_MAX_RACER_SLOTS]) {
    int total = td5_game_get_total_actor_count();
    int racers = total < TD5_MAX_RACER_SLOTS ? total : TD5_MAX_RACER_SLOTS;
    if (racers < 1) racers = 1;
    char seen[TD5_MAX_RACER_SLOTS]; memset(seen, 0, sizeof(seen));
    int n = 0;
    /* Finishers in race-order (position 0 = 1st). */
    for (int pos = 0; pos < racers; pos++) {
        int slot = td5_game_get_race_order(pos);
        if (slot < 0 || slot >= racers) continue;
        if (td5_game_get_slot_state(slot) == 3) continue;   /* disabled/decoration */
        if (seen[slot]) continue;
        seen[slot] = 1;
        order[n++] = slot;
    }
    /* Any remaining active racers the order table didn't list (e.g. DNF). */
    for (int slot = 0; slot < racers; slot++) {
        if (seen[slot]) continue;
        if (td5_game_get_slot_state(slot) == 3) continue;
        seen[slot] = 1;
        order[n++] = slot;
    }
    if (n < 1) { order[0] = 0; n = 1; }
    return n;
}

/* Exported render-path draw for the all-players summary. Coordinates use the
 * 640x480 virtual canvas (sx/sy = window/canvas), same convention as every
 * other frontend overlay. Text via the public td5_vui_text API (the only
 * cross-module text helper; forwards to the frontend bitmap/MSDF text path). */
/* Small-font results-table helpers shared with the High-Scores overlay
 * (defined in td5_frontend.c) so this table matches that screen's exact
 * format: same proportional small font, centred columns, MM:SS.cc times. */
void  fe_draw_small_text(float x, float y, const char *text, uint32_t color, float sx, float sy);
float fe_measure_small_text(const char *text);
void  frontend_format_score_time(char *buf, size_t cap, int raw_ticks, int type);

/* [round Z ZE item 2] A finisher's TIME cell. A drag finish carries the exe's 1/30000 s value
 * (td5_game_get_finish_time_1000), shown the way the drag results panel shows it
 * [DrawRaceDataSummaryPanel 0x00422248, unsigned]: min = v/1800000, sec = (v%1800000)/30000,
 * ms = (v%1800000%30000)/30, "%2.2d:%2.2d.%3.3d". Anything else: ticks, mm:ss.cc as before. */
/* [round I IA] the results' drag time is logged once per slot and value (results_time_1000:); the ze2-drag-finish
 * selftest row reads that line, so a row after another drag race with the same result saw none. DEV reset. */
static uint32_t s_results_time_logged[TD5_MAX_RACER_SLOTS];
void frontend_dev_results_time_log_reset(void) { memset(s_results_time_logged, 0, sizeof s_results_time_logged); }

static void results_finish_time_text(char *buf, size_t cap, int slot, int32_t ticks)
{
    uint32_t v = (uint32_t)td5_game_get_finish_time_1000(slot);
    if (v == 0) {
        frontend_format_score_time(buf, cap, ticks, 0);
        return;
    }
    uint32_t mn = v / 1800000u, r = v - mn * 1800000u;
    uint32_t sc = r / 30000u,   ms = (r - sc * 30000u) / 30u;
    snprintf(buf, cap, "%2.2u:%2.2u.%3.3u", (unsigned)mn, (unsigned)sc, (unsigned)ms);
    if (slot >= 0 && slot < TD5_MAX_RACER_SLOTS && s_results_time_logged[slot] != v) {
        s_results_time_logged[slot] = v;
        TD5_LOG_I(LOG_TAG, "results_time_1000: slot=%d value=%u text=%s ticks=%d", slot, (unsigned)v, buf, (int)ticks);
    }
}

/* [round VC] Cut `buf` until it measures <= `max_w` canvas px (small font). */
static void fe_cop_chase_fit(char *buf, float max_w) {
    size_t n = strlen(buf);
    while (n > 1 && fe_measure_small_text(buf) > max_w) buf[--n] = '\0';
}

/* [MP COP CHASE RESULTS 2026-06-25] Draw the shared right-hand columns
 * (CAR / TOP SPEED / AVG SPEED / last column) for one cop-chase results row.
 * The mode columns (ARRESTS + POINTS for cops, OUTCOME + BUSTED AT for suspects)
 * and the last column's value (HITS / RAMMED) come from the caller [round VC]; this keeps "all the other values" identical between the
 * COPS and SUSPECTS sections. Columns are centred on their canvas-x like the
 * standard MP table. */
static void fe_cop_chase_draw_common(int slot, float y, uint32_t color,
                                     float sx, float sy, float gsx, float sum_slide,
                                     int kph, const char *unit,
                                     float cx_car, float cx_top, float cx_avg,
                                     float cx_hits, int hits_value) {
    char buf[40];
    #define CC_CTR(CX, S) (((CX) + sum_slide) * sx - fe_measure_small_text(S) * 0.5f * gsx)
    snprintf(buf, sizeof(buf), "%s", frontend_summary_car_name(slot));
    fe_cop_chase_fit(buf, 88.0f);
    fe_draw_small_text(CC_CTR(cx_car, buf), y, buf, color, sx, sy);

    const TD5_RaceMetrics *m = td5_game_get_metrics(slot);
    int top_raw = (int)td5_game_get_result_top_speed(slot);
    if (top_raw == 0 && m) top_raw = m->top_speed;
    int avg_raw = (int)td5_game_get_result_avg_speed(slot);
    if (avg_raw == 0 && m && m->sample_ticks > 0) avg_raw = (int)(m->speed_sum / m->sample_ticks);
    snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(top_raw, kph), unit);
    fe_draw_small_text(CC_CTR(cx_top, buf), y, buf, color, sx, sy);
    snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(avg_raw, kph), unit);
    fe_draw_small_text(CC_CTR(cx_avg, buf), y, buf, color, sx, sy);

    /* [round VC] the last column is the caller's: HITS (all collisions) for a cop,
     * RAMMED (the cop's material rams on this suspect) for a suspect. The AIR TIME
     * column is gone from the chase table: the OUTCOME + BUSTED AT columns needed
     * the room, and air time says nothing about a chase. */
    snprintf(buf, sizeof(buf), "%d", hits_value);
    fe_draw_small_text(CC_CTR(cx_hits, buf), y, buf, color, sx, sy);
    #undef CC_CTR
}

/* [round VC 2026-11-09] What the cop-chase results table last DREW per suspect
 * (TD5_CHASE_*, 0 = not drawn), so the v6-copchase-results row can check the
 * screen against the race state instead of trusting the accessor alone. */
static int s_vc_drawn_outcome[TD5_MAX_RACER_SLOTS];
static void fe_vc_note_drawn_outcome(int slot, int oc) {
    if (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) s_vc_drawn_outcome[slot] = oc;
}
int frontend_vc_drawn_outcome(int slot) {
    return (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) ? s_vc_drawn_outcome[slot] : 0;
}
void frontend_vc_reset_drawn_outcomes(void) {
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) s_vc_drawn_outcome[i] = 0;
}

/* [r3 2026-06-15] Race-results table, reworked to the HIGH-SCORES format
 * (frontend_render_high_score_overlay): centred columns in the small
 * proportional font, two-line headers, the local player highlighted, speeds
 * carrying their KPH/MPH unit, and a TIME column. Columns:
 *   NAME | TIME | TOP SPEED | AVG SPEED | COLLISIONS | AIR TIME
 * The "#" position column and the DRIFT column were dropped per feedback. */
static int net_chase_results_on(void) {
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_CHASE_RESULTS", 1, 0, 1);
    return v;
}

void frontend_render_race_summary_overlay(float sx, float sy) {
    if (s_inner_state < 3 || s_inner_state >= 0x0C) return;
    /* [round F FA item 2] A net race does show this screen, and the code below
     * already handles net names and the local row; only the early return hid the
     * table. A net COP CHASE now gets its COPS / SUSPECTS table (identical on every
     * peer: all of it comes from lockstep sim state). Plain net races keep the old
     * screen until names land (feature 3). TD5RE_NET_CHASE_RESULTS=0 = old. */
    if (s_network_active && !(td5_game_is_wanted_mode() && net_chase_results_on()))
        return;   /* net flow skips straight to the lobby */

    int order[TD5_MAX_RACER_SLOTS];
    int n = frontend_summary_build_order(order);
    int kph = (td5_save_get_speed_units() != 0);
    const char *unit = kph ? "KPH" : "MPH";
    int humans = s_num_human_players; if (humans < 1) humans = 1;
    int my_slot = 0;                /* the local player (P1); in SP the sole human */
    /* [NET GAME MODES 2026-07-04] Over the net num_human_players is forced to 1,
     * so every remote player would fall to the "CPU" branch and the wrong row
     * (net slot 0, usually a remote player) would be highlighted as "you". Use
     * the net player count + the local net slot so all players show their names
     * and the local machine's own row is the highlighted one. */
    if (g_td5.network_active) {
        humans  = td5_net_get_player_count(); if (humans < 1) humans = 1;
        my_slot = td5_net_local_slot();       if (my_slot < 0) my_slot = 0;
    }
    /* [TRAFFIC BATTLE 2026-06-28] In battle mode the HITS column becomes WRECKS
     * (the destroyed-traffic score the sort + win are based on). */
    const int battle = td5_game_battle_mode_active();
    const char *col_hdr = battle ? TR("WRECKS") : TR("HITS");

    /* 4:3-locked glyph scale, exactly like frontend_render_high_score_overlay,
     * so centred columns stay centred at any window aspect. */
    const float gsx = sx < sy ? sx : sy;
    /* [#1] Entry slide-in: states 7-0xB drive s_results_panel_slide_x for the
     * one-car browse; state 3 now drives it too (see Screen_RaceResults), so the
     * whole table glides in/out with the panel instead of popping. The offset is
     * a CANVAS-px delta applied to every column centre. */
    const float sum_slide = results_anim_on() ? (float)s_results_panel_slide_x : 0.0f;

    /* [MP COP CHASE RESULTS 2026-06-25] A local (split-screen) COP CHASE gets its
     * own results table per the user request: all COPS in a row/rows under a
     * "COPS" title (each showing their ARREST count, NO finish time), then all
     * SUSPECTS under a "SUSPECTS" title (each showing their TIME OF ARREST, or
     * '-' if they escaped to the finish un-arrested). Every other column —
     * CAR / TOP SPEED / AVG SPEED / HITS / AIR TIME — is kept. The original has
     * no MP cop-chase results screen, so this is a port-only layout. */
    /* [round VC 2026-11-09] Mariano item 6: SINGLE-PLAYER cop chase uses this table
     * too (it fell into the plain race table: finish times, no word on who got
     * away). Each SUSPECT row now says what happened to it: OUTCOME = BUSTED (its
     * damage bar drained by the cop's rams) or ESCAPED, BUSTED AT = the time of the
     * arrest, RAMMED = the cop's material rams on it. COPS show ARRESTS + the ram
     * POINTS the HUD counted. Outcomes come from td5_game_cop_chase_outcome, frozen
     * from the mode's state when the results table was built. */
    if (td5_game_is_wanted_mode()) {
            #define CHASE_CTR(CX, S) (((CX) + sum_slide) * sx - fe_measure_small_text(S) * 0.5f * gsx)
        /* Column anchors (640x480 canvas px): NAME left-aligned at the title
         * edge; the rest centred. Columns 3 + 4 carry the mode values. */
        /* Widths measured on the 2026-11-09 frame (small font, canvas px): names
         * ~70, car names <= 88 (fitted), OUTCOME / ESCAPED ~60, a time ~55, a
         * speed ~50, RAMMED ~55. Long headers go on two lines (TOP / SPEED). */
        const float cc_name  = 120.0f;   /* left edge; names fitted to 78 px      */
        const float cc_car   = 247.0f;   /* car names fitted to 88 px             */
        const float cc_stat  = 323.0f;   /* ARRESTS (cops) / OUTCOME (suspects)   */
        const float cc_stat2 = 389.0f;   /* POINTS (cops)  / BUSTED AT (suspects) */
        const float cc_top   = 447.0f;
        const float cc_avg   = 501.0f;
        const float cc_hits  = 554.0f;   /* HITS (cops)    / RAMMED (suspects)    */
        const float cc_end   = 586.0f;   /* separator right edge                  */
        const uint32_t CC_BUSTED  = 0xFFFF6A4Au;   /* red-orange: arrested */
        const uint32_t CC_ESCAPED = 0xFF7CE07Cu;   /* green: got away      */
        const uint32_t CC_HDR   = 0xFFFFFFFFu;   /* white headers        */
        const uint32_t CC_TITLE = 0xFFFFC23Au;   /* amber section titles  */
        const uint32_t CC_SELF  = 0xFFD9C50Cu;   /* gold = local player   */
        const uint32_t CC_AI    = 0xFFE0E0E0u;   /* light grey = AI cop   */

        /* Partition the finishing order into cops + suspects, preserving the
         * race-order sort within each group. */
        int cc_cop[TD5_MAX_RACER_SLOTS], cc_sus[TD5_MAX_RACER_SLOTS];
        int n_cop = 0, n_sus = 0;
        for (int r = 0; r < n && r < TD5_MAX_RACER_SLOTS; r++) {
            int slot = order[r];
            if (td5_game_cop_chase_is_cop(slot))          cc_cop[n_cop++] = slot;
            else if (td5_game_cop_chase_is_suspect(slot)) cc_sus[n_sus++] = slot;
        }

        const float row_h = 20.0f;
        float yc = 70.0f;   /* canvas-y cursor, below the CHASE RESULTS title */

        for (int section = 0; section < 2; section++) {
            int  cnt   = section == 0 ? n_cop : n_sus;
            int *slots = section == 0 ? cc_cop : cc_sus;
            const char *title     = section == 0 ? TR("COPS") : TR("SUSPECTS");
            const char *stat_hdr  = section == 0 ? TR("ARRESTS") : TR("OUTCOME");
            const char *stat2_hdr = section == 0 ? TR("POINTS") : TR("BUSTED AT");

            /* Section title (left-aligned at the title edge). */
            fe_draw_small_text((cc_name + sum_slide) * sx, yc * sy, title, CC_TITLE, sx, sy);
            yc += 22.0f;   /* room for the two-line headers' top line (yc - 7) */

            /* Column headers: single words on the middle line (yc), two-word
             * headers stacked on yc - 7 / yc + 7 like the race results table. */
            { const char *h_name = TR("NAME"), *h_car = TR("CAR"), *h_speed = TR("SPEED");
              const char *h_top  = TR("TOP"), *h_avg = TR("AVG");
              const char *h_hit  = section == 0 ? TR("HITS") : TR("RAMMED");
              const float ht = (yc - 7.0f) * sy, hm = yc * sy, hb = (yc + 7.0f) * sy;
              fe_draw_small_text((cc_name + sum_slide) * sx, hm, h_name, CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_car,  h_car),    hm, h_car,    CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_stat, stat_hdr), hm, stat_hdr, CC_HDR, sx, sy);
              if (section == 0) {
                  fe_draw_small_text(CHASE_CTR(cc_stat2, stat2_hdr), hm, stat2_hdr, CC_HDR, sx, sy);
              } else {
                  const char *h_b = TR("BUSTED"), *h_at = TR("AT");
                  fe_draw_small_text(CHASE_CTR(cc_stat2, h_b),  ht, h_b,  CC_HDR, sx, sy);
                  fe_draw_small_text(CHASE_CTR(cc_stat2, h_at), hb, h_at, CC_HDR, sx, sy);
              }
              fe_draw_small_text(CHASE_CTR(cc_top,  h_top),   ht, h_top,   CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_top,  h_speed), hb, h_speed, CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_avg,  h_avg),   ht, h_avg,   CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_avg,  h_speed), hb, h_speed, CC_HDR, sx, sy);
              fe_draw_small_text(CHASE_CTR(cc_hits, h_hit),   hm, h_hit,   CC_HDR, sx, sy); }
            /* Header/rows separator. */
            td5_vui_quad((cc_name + sum_slide) * sx, (yc + 16.0f) * sy,
                         (cc_end - cc_name) * sx, 2.0f * sy,
                         0xFFB0B8C0u, -1, 0.0f, 0.0f, 1.0f, 1.0f);
            yc += 25.0f;

            if (cnt == 0) {
                fe_draw_small_text((cc_name + sum_slide) * sx, yc * sy,
                                   section == 0 ? TR("(none)") : TR("(none)"), CC_AI, sx, sy);
                yc += row_h;
            }
            for (int k = 0; k < cnt; k++) {
                int slot = slots[k];
                float y = yc * sy;
                int is_human = (slot < humans);
                uint32_t rc = (slot == my_slot) ? CC_SELF
                            : is_human ? k_mp_player_colors[slot < TD5_MAX_HUMAN_PLAYERS ? slot : 0]
                            : CC_AI;
                /* NAME — humans show their profile name (or, slot 0, the Game
                 * Options PLAYER NAME — [PLAYER NAME 2026-07-02]; fallback P%d);
                 * the AI cop shows "CPU". Left-aligned at the title edge. */
                char nb[40];
                if (is_human) {
                    const char *pn = frontend_human_display_name(slot);
                    if (pn) snprintf(nb, sizeof(nb), "%s", pn);
                    else    snprintf(nb, sizeof(nb), "P%d", slot + 1);
                } else if (section == 1) {
                    /* [round VC] AI speeders are numbered, not N identical "CPU"s */
                    snprintf(nb, sizeof(nb), "%s %d", TR("SPEEDER"), k + 1);
                } else {
                    snprintf(nb, sizeof(nb), "%s", TR("CPU"));
                }
                fe_cop_chase_fit(nb, 78.0f);   /* [round VC] never run into the CAR column */
                fe_draw_small_text((cc_name + sum_slide) * sx, y, nb, rc, sx, sy);

                /* Mode columns 3 + 4. Cops: ARRESTS, ram POINTS. Suspects: OUTCOME
                 * (BUSTED / ESCAPED, coloured) and BUSTED AT (time of the arrest,
                 * '-' for a suspect that got away). */
                char vb[28], vb2[28];
                uint32_t oc_col = rc;
                int hits_value;
                if (section == 0) {
                    const TD5_RaceMetrics *cm = td5_game_get_metrics(slot);
                    snprintf(vb, sizeof(vb), "%d", td5_game_get_wanted_kills(slot));
                    snprintf(vb2, sizeof(vb2), "%d", td5_game_get_wanted_score(slot));
                    hits_value = cm ? cm->collisions : 0;
                } else {
                    const int oc = td5_game_cop_chase_outcome(slot);
                    const int32_t at = td5_game_get_arrest_time(slot);
                    snprintf(vb, sizeof(vb), "%s", TR(td5_game_cop_chase_outcome_name(oc)));
                    oc_col = (oc == TD5_CHASE_BUSTED) ? CC_BUSTED
                           : (oc == TD5_CHASE_ESCAPED) ? CC_ESCAPED : rc;
                    if (oc == TD5_CHASE_BUSTED && at > 0) frontend_format_score_time(vb2, sizeof(vb2), at, 0);
                    else                                  snprintf(vb2, sizeof(vb2), "-");
                    hits_value = td5_game_get_wanted_rams(slot);
                    fe_vc_note_drawn_outcome(slot, oc);
                }
                fe_draw_small_text(CHASE_CTR(cc_stat, vb), y, vb, oc_col, sx, sy);
                fe_draw_small_text(CHASE_CTR(cc_stat2, vb2), y, vb2, rc, sx, sy);

                /* Shared CAR / speeds / last columns ("all the other values"). */
                fe_cop_chase_draw_common(slot, y, rc, sx, sy, gsx, sum_slide,
                                         kph, unit, cc_car, cc_top, cc_avg, cc_hits,
                                         hits_value);
                yc += row_h;
            }
            yc += 14.0f;   /* gap before the next section */
        }
        #undef CHASE_CTR
        return;
    }

    /* [MP HIGH SCORES 2026-06-25] Split-screen multiplayer (2+ humans) gets a
     * reworked results table: the standard screen title is re-enabled (see the
     * s_mp_simul exemption in td5_frontend.c), a header/results separator is
     * drawn, "P1".."P6" become each player's PROFILE NAME, and a dedicated CAR
     * column shows the short car name everyone drove. The per-player row colour
     * is kept exactly as the single-player table uses it. Single-player keeps
     * the original 6-column layout below untouched. Port-only feature. */
    if (s_num_human_players >= 2) {
        #define MP_CTR(CX, S) (((CX) + sum_slide) * sx - fe_measure_small_text(S) * 0.5f * gsx)
        /* [MP RESULTS LAYOUT 2026-06-25] Per user request:
         *   (1) NAME column LEFT-aligned at the RESULTS title's left edge
         *       (FE_TITLE_LEFT_X = 126; the title font draws there in td5_frontend.c)
         *       so the name column lines up under the screen title;
         *   (2) the stat columns moved CLOSER TOGETHER (tighter group on the right);
         *   (3) the header/results separator starts at the END of the decorative
         *       title strip (x~=110, measured from MainMenu.tga: the blue/white
         *       textured segment spans x37..109) instead of x=50;
         *   (4) the separator sits a few px LOWER (y 112->116) and the rows start
         *       lower (y 121->125) so the headers clear the line.
         *
         * The CUP game mode (td5_game_mp_cup_active) gets a dedicated layout with an
         * extra POINTS column showing "<this race> (<running cup total>)" and the
         * stat group squeezed to make room. NAME is left-aligned at m_name (drawn
         * directly, NOT via MP_CTR which centres). All other columns stay centred. */
        const int   mp_cup = td5_game_mp_cup_active();
        const float m_name = 126.0f;   /* NAME left edge = RESULTS title left edge */
        float m_car, m_time, m_top, m_avg, m_col, m_air, m_pts = 0.0f;
        if (mp_cup) {                  /* 8 columns: squeeze to fit POINTS */
            m_car  = 220.0f;
            m_time = 310.0f;
            m_top  = 370.0f;
            m_avg  = 424.0f;
            m_col  = 470.0f;           /* HITS  */
            m_air  = 514.0f;           /* AIR TIME */
            m_pts  = 566.0f;           /* POINTS (this race + running total) */
        } else {                       /* 7 columns: stat group tightened, right-shifted left */
            m_car  = 226.0f;
            m_time = 320.0f;
            m_top  = 384.0f;
            m_avg  = 442.0f;
            m_col  = 494.0f;           /* HITS  */
            m_air  = 544.0f;           /* AIR TIME */
        }
        const float mh_top = 88.0f, mh_mid = 95.0f, mh_bot = 102.0f;
        const float msep_y = 116.0f;            /* separator a few px below the headers */
        const float msep_x0 = 110.0f;           /* line starts at the end of the title strip */
        const float msep_x1 = 596.0f;           /* line right edge (spans all columns) */
        const float mrow0  = 125.0f, mrow_h = 22.0f;
        const uint32_t MHDR   = 0xFFFFFFFFu;  /* white headers                       */
        const uint32_t MSELF  = 0xFFD9C50Cu;  /* gold = the local player row (P1)    */
        const uint32_t MAICOL = 0xFFE0E0E0u;  /* light grey = AI (non-highlight)     */

        /* NAME header — LEFT-aligned at the title edge (not centred). */
        { const char *h_name = TR("NAME"), *h_car = TR("CAR"), *h_time = TR("TIME");
          const char *h_top = TR("TOP"), *h_speed = TR("SPEED"), *h_avg = TR("AVG");
          const char *h_air = TR("AIR"), *h_pts = TR("POINTS");
          fe_draw_small_text((m_name + sum_slide) * sx, mh_mid * sy, h_name, MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_car,  h_car),   mh_mid * sy, h_car,   MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_time, h_time),  mh_mid * sy, h_time,  MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_top,  h_top),   mh_top * sy, h_top,   MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_top,  h_speed), mh_bot * sy, h_speed, MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_avg,  h_avg),   mh_top * sy, h_avg,   MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_avg,  h_speed), mh_bot * sy, h_speed, MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_col,  col_hdr), mh_mid * sy, col_hdr, MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_air,  h_air),   mh_top * sy, h_air,   MHDR, sx, sy);
          fe_draw_small_text(MP_CTR(m_air,  h_time),  mh_bot * sy, h_time,  MHDR, sx, sy);
          if (mp_cup)
              fe_draw_small_text(MP_CTR(m_pts, h_pts), mh_mid * sy, h_pts, MHDR, sx, sy); }

        /* Separator between the column headers and the result rows — starts at the
         * end of the decorative title strip, slides in with the table. */
        td5_vui_quad((msep_x0 + sum_slide) * sx, msep_y * sy,
                     (msep_x1 - msep_x0) * sx, 2.0f * sy,
                     0xFFB0B8C0u, -1, 0.0f, 0.0f, 1.0f, 1.0f);

        int32_t mwinner = 0;
        if (n > 0 && td5_game_slot_is_finished(order[0]))
            mwinner = td5_game_get_result_primary(order[0]);
        int mspan = td5_track_get_span_count(); if (mspan <= 0) mspan = 1;
        int mlaps = (g_track_is_circuit && g_td5.circuit_lap_count > 0)
                    ? g_td5.circuit_lap_count : 1;

        for (int r = 0; r < n && r < TD5_MAX_RACER_SLOTS; r++) {
            int slot = order[r];
            float y = (mrow0 + (float)r * mrow_h) * sy;
            char buf[40];
            int is_human = (slot < humans);
            uint32_t row_color = (slot == my_slot) ? MSELF
                               : is_human ? k_mp_player_colors[slot < TD5_MAX_HUMAN_PLAYERS ? slot : 0]
                               : MAICOL;

            /* NAME — humans show their PROFILE NAME (or, slot 0, the Game
             * Options PLAYER NAME — [PLAYER NAME 2026-07-02]; fallback "P%d");
             * AI rows show "CPU" (the car moves to its own column below).
             * LEFT-aligned at the title edge (drawn directly, not via MP_CTR). */
            if (is_human) {
                const char *pn = frontend_human_display_name(slot);
                if (pn) snprintf(buf, sizeof(buf), "%s", pn);
                else    snprintf(buf, sizeof(buf), "P%d", slot + 1);
            } else {
                snprintf(buf, sizeof(buf), "%s", TR("CPU"));
            }
            fe_draw_small_text((m_name + sum_slide) * sx, y, buf, row_color, sx, sy);

            /* CAR — short car name for EVERYONE (reads g_td5.ai_car_indices). */
            {
                char cb[24];
                snprintf(cb, sizeof(cb), "%s", frontend_summary_car_name(slot));
                fe_draw_small_text(MP_CTR(m_car, cb), y, cb, row_color, sx, sy);
            }

            /* TIME — finishers show their finish time; cars still out show the
             * same "~" pace-estimate the single-player table uses. */
            {
                char tb[28];
                if (td5_game_slot_is_finished(slot)) {
                    int32_t ft = td5_game_get_result_primary(slot);
                    if (ft <= 0) ft = td5_game_get_race_timer(slot, 0);
                    results_finish_time_text(tb, sizeof(tb), slot, ft);
                } else {
                    int cur_lap = td5_game_get_player_lap(slot);
                    if (cur_lap < 0) cur_lap = 0;
                    if (cur_lap >= mlaps) cur_lap = mlaps - 1;
                    int cur_span = td5_game_get_slot_span(slot);
                    if (cur_span < 0) cur_span = 0;
                    if (cur_span > mspan) cur_span = mspan;
                    long long done  = (long long)cur_lap * mspan + cur_span;
                    long long total = (long long)mlaps * mspan;
                    if (done  < 1)    done  = 1;
                    if (total < done) total = done;
                    int32_t elapsed = td5_game_get_race_timer(slot, 0);
                    if (elapsed <= 0) elapsed = mwinner;
                    int32_t est = (int32_t)((long long)elapsed * total / done);
                    char inner[24];
                    frontend_format_score_time(inner, sizeof(inner), est, 0);
                    snprintf(tb, sizeof(tb), "~%s", inner);
                }
                fe_draw_small_text(MP_CTR(m_time, tb), y, tb, row_color, sx, sy);
            }

            const TD5_RaceMetrics *m = td5_game_get_metrics(slot);
            int top_raw = (int)td5_game_get_result_top_speed(slot);
            if (top_raw == 0 && m) top_raw = m->top_speed;
            int avg_raw = (int)td5_game_get_result_avg_speed(slot);
            if (avg_raw == 0 && m && m->sample_ticks > 0)
                avg_raw = (int)(m->speed_sum / m->sample_ticks);

            snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(top_raw, kph), unit);
            fe_draw_small_text(MP_CTR(m_top, buf), y, buf, row_color, sx, sy);
            snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(avg_raw, kph), unit);
            fe_draw_small_text(MP_CTR(m_avg, buf), y, buf, row_color, sx, sy);

            int collisions = battle ? td5_game_get_wanted_kills(slot)
                                    : (m ? m->collisions : 0);
            int air_tenths = m ? (m->air_ticks * 10 + 15) / 30 : 0;
            snprintf(buf, sizeof(buf), "%d", collisions);
            fe_draw_small_text(MP_CTR(m_col, buf), y, buf, row_color, sx, sy);
            snprintf(buf, sizeof(buf), "%d.%ds", air_tenths / 10, air_tenths % 10);
            fe_draw_small_text(MP_CTR(m_air, buf), y, buf, row_color, sx, sy);

            /* POINTS (cup only): "<points earned this race> (<running cup total>)".
             * Authentic per-position ladder {15,12,10,5,4,3} (RE @0x00463a18). */
            if (mp_cup) {
                int rp = td5_game_mp_cup_race_points(slot);
                int tp = td5_game_mp_cup_points(slot);
                snprintf(buf, sizeof(buf), "%d (%d)", rp, tp);
                fe_draw_small_text(MP_CTR(m_pts, buf), y, buf, row_color, sx, sy);
            }
        }
        #undef MP_CTR
        return;
    }

    #define SUM_CTR(CX, S) (((CX) + sum_slide) * sx - fe_measure_small_text(S) * 0.5f * gsx)

    /* Column CENTRES (640x480 canvas px). */
    const float c_name = 168.0f;
    const float c_time = 256.0f;
    const float c_top  = 336.0f;
    const float c_avg  = 410.0f;
    const float c_col  = 486.0f;
    const float c_air  = 560.0f;

    /* Two-line headers: single labels on the middle line, stacked labels on
     * top+bottom — mirrors DrawPostRaceHighScoreEntry's y0/y7/y14 rows. */
    const float h_top = 88.0f, h_mid = 95.0f, h_bot = 102.0f;
    const float row0  = 122.0f, row_h = 20.0f;

    const uint32_t HDR   = 0xFFFFFFFFu;  /* white headers (High-Scores style)  */
    const uint32_t SELF  = 0xFFD9C50Cu;  /* gold/yellow = the local player row  */
    const uint32_t AICOL = 0xFFE0E0E0u;  /* light grey = AI (HS non-highlight)  */

    { const char *hs_name = TR("NAME"), *hs_time = TR("TIME"), *hs_top = TR("TOP");
      const char *hs_speed = TR("SPEED"), *hs_avg = TR("AVG"), *hs_air = TR("AIR");
      fe_draw_small_text(SUM_CTR(c_name, hs_name),    h_mid * sy, hs_name,    HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_time, hs_time),    h_mid * sy, hs_time,    HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_top,  hs_top),     h_top * sy, hs_top,     HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_top,  hs_speed),   h_bot * sy, hs_speed,   HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_avg,  hs_avg),     h_top * sy, hs_avg,     HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_avg,  hs_speed),   h_bot * sy, hs_speed,   HDR, sx, sy);
      {
        const char *sp_col_hdr = battle ? TR("WRECKS") : TR("COLLISIONS");
        fe_draw_small_text(SUM_CTR(c_col, sp_col_hdr), h_mid * sy, sp_col_hdr, HDR, sx, sy);
      }
      fe_draw_small_text(SUM_CTR(c_air,  hs_air),     h_top * sy, hs_air,     HDR, sx, sy);
      fe_draw_small_text(SUM_CTR(c_air,  hs_time),    h_bot * sy, hs_time,    HDR, sx, sy); }

    /* Reference time for DNF pace-estimates: the winner's finish time. */
    int32_t winner_time = 0;
    if (n > 0 && td5_game_slot_is_finished(order[0]))
        winner_time = td5_game_get_result_primary(order[0]);

    int span_count = td5_track_get_span_count();
    if (span_count <= 0) span_count = 1;
    int laps_total = (g_track_is_circuit && g_td5.circuit_lap_count > 0)
                     ? g_td5.circuit_lap_count : 1;

    for (int r = 0; r < n; r++) {
        int slot = order[r];
        float y = (row0 + (float)r * row_h) * sy;
        char buf[40];

        int is_human = (slot < humans);
        uint32_t row_color = (slot == my_slot) ? SELF
                           : is_human ? k_mp_player_colors[slot < TD5_MAX_HUMAN_PLAYERS ? slot : 0]
                           : AICOL;

        /* NAME — humans show the Game Options PLAYER NAME (or MP profile name)
         * when set, else "P1".."P6"; AI the car's short name. [PLAYER NAME
         * 2026-07-02] Port-only column: the original results screen draws no
         * driver names at all (RunRaceResultsScreen @ 0x00422480 shows only
         * the car name + stat rows). */
        if (is_human) {
            const char *pn = frontend_human_display_name(slot);
            if (pn) snprintf(buf, sizeof(buf), "%s", pn);
            else    snprintf(buf, sizeof(buf), "P%d", slot + 1);
        }
        else          snprintf(buf, sizeof(buf), "%s", frontend_summary_car_name(slot));
        fe_draw_small_text(SUM_CTR(c_name, buf), y, buf, row_color, sx, sy);

        /* TIME — finishers show their finish time; cars still out show a "~"
         * estimate: elapsed scaled by (total spans / spans completed), i.e.
         * holding their average pace over the spans remaining to the end. */
        {
            char tb[28];
            if (td5_game_slot_is_finished(slot)) {
                int32_t ft = td5_game_get_result_primary(slot);
                if (ft <= 0) ft = td5_game_get_race_timer(slot, 0);
                results_finish_time_text(tb, sizeof(tb), slot, ft);
            } else {
                int cur_lap = td5_game_get_player_lap(slot);
                if (cur_lap < 0) cur_lap = 0;
                if (cur_lap >= laps_total) cur_lap = laps_total - 1;
                int cur_span = td5_game_get_slot_span(slot);
                if (cur_span < 0) cur_span = 0;
                if (cur_span > span_count) cur_span = span_count;
                long long done  = (long long)cur_lap * span_count + cur_span;
                long long total = (long long)laps_total * span_count;
                if (done  < 1)    done  = 1;
                if (total < done) total = done;
                int32_t elapsed = td5_game_get_race_timer(slot, 0);
                if (elapsed <= 0) elapsed = winner_time;
                int32_t est = (int32_t)((long long)elapsed * total / done);
                char inner[24];
                frontend_format_score_time(inner, sizeof(inner), est, 0);
                snprintf(tb, sizeof(tb), "~%s", inner);
            }
            fe_draw_small_text(SUM_CTR(c_time, tb), y, tb, row_color, sx, sy);
        }

        const TD5_RaceMetrics *m = td5_game_get_metrics(slot);
        int top_raw = (int)td5_game_get_result_top_speed(slot);
        if (top_raw == 0 && m) top_raw = m->top_speed;
        int avg_raw = (int)td5_game_get_result_avg_speed(slot);
        if (avg_raw == 0 && m && m->sample_ticks > 0)
            avg_raw = (int)(m->speed_sum / m->sample_ticks);

        snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(top_raw, kph), unit);
        fe_draw_small_text(SUM_CTR(c_top, buf), y, buf, row_color, sx, sy);
        snprintf(buf, sizeof(buf), "%d%s", frontend_summary_speed_disp(avg_raw, kph), unit);
        fe_draw_small_text(SUM_CTR(c_avg, buf), y, buf, row_color, sx, sy);

        int collisions = battle ? td5_game_get_wanted_kills(slot)
                                : (m ? m->collisions : 0);
        int air_tenths = m ? (m->air_ticks * 10 + 15) / 30 : 0;
        snprintf(buf, sizeof(buf), "%d", collisions);
        fe_draw_small_text(SUM_CTR(c_col, buf), y, buf, row_color, sx, sy);
        snprintf(buf, sizeof(buf), "%d.%ds", air_tenths / 10, air_tenths % 10);
        fe_draw_small_text(SUM_CTR(c_air, buf), y, buf, row_color, sx, sy);
    }
    if (s_roam_postrace) {   /* [round F FB item 2] a city time trial: the verdict under the table */
        char ttl[96];
        if (td5_roam_race_tt_verdict_text(ttl, sizeof ttl))
            fe_draw_small_text(SUM_CTR(364.0f, ttl), (row0 + (float)n * row_h + 16.0f) * sy, ttl, SELF, sx, sy);
    }
    #undef SUM_CTR
}

/* [TD5RE HS-MP] Register EVERY finishing human player's result into the high-score
 * records after a local split-screen multiplayer race. The SP name-entry flow
 * (Screen_PostRaceNameEntry) is bypassed for split-screen MP, so records would
 * otherwise never capture MP runs. No name prompt — each player's PROFILE name is
 * used, along with their per-slot car (s_mp_player_car[]) and per-slot metrics
 * (avg/top speed, collisions, air time). Standard TIME/LAP races only: cop-chase /
 * battle / drag / time-trial and the (now-hidden) single-player CUP groups skip.
 * Highlights the local player's inserted rank for the summary. Called once per
 * race (guarded by s_mp_hs_pending). */
static void frontend_mp_register_high_scores(void)
{
    /* Mode gate: only a standard race has a meaningful time/lap high-score table. */
    if (td5_game_battle_mode_active() ||
        td5_game_is_wanted_mode() || td5_game_mp_cop_chase_active() ||
        g_td5.drag_race_enabled || g_td5.time_trial_enabled)
        return;
    /* Cups (game types 1-6) are excluded from High Scores entirely — their groups
     * (20-25) are hidden from the Records browse, so registering would be dead data. */
    if (s_selected_game_type >= 1 && s_selected_game_type <= 6)
        return;

    /* [TD5RE HS-AUTO] Auto-generated / non-storable tracks post nothing. */
    if (!frontend_track_has_high_scores(s_selected_track)) {
        TD5_LOG_I(LOG_TAG, "MP high-score: skipped — track=%d has no high-score table",
                  s_selected_track);
        return;
    }

    /* [TD5RE HS-MP] Ownership: this path posts for MULTIPLAYER races only. A local
     * split-screen race has >= 2 humans; a NET race can have a single local human but
     * is still multiplayer, and its remote players are live slots in the lockstep sim
     * (so their metrics and roster names are readable here) — they used to be dropped
     * entirely by a flat `humans < 2` test. A true single-player race is left to
     * Screen_PostRaceNameEntry, which owns the name prompt; posting here too would
     * double-insert. */
    int humans = s_num_human_players;
    if (humans > TD5_MAX_HUMAN_PLAYERS) humans = TD5_MAX_HUMAN_PLAYERS;
    if (humans < 1) return;
    if (humans < 2 && !g_td5.network_active) return;   /* single-player: SP flow owns it */

    /* TD6 tracks keep a separate genuine-records store (no fake names); TD5 tracks
     * use the authored NPC group for the track index. Mirrors the SP routing. */
    int td6_level  = frontend_postrace_td6_level();
    int is_circuit = frontend_track_is_circuit(s_selected_track);
    int group_idx  = s_selected_track;
    /* [TD5RE HS-AUTO] Low bound only. The old `>= 26 -> 25` clamp aliased every
     * TD6 / custom / auto-generated track onto authored group 25, writing their
     * times into a real track's table. Leaving the index out of range makes
     * td5_save_get_npc_group() return NULL below, which correctly aborts. */
    if (group_idx < 0) group_idx = 0;

    int group_type;
    if (td6_level > 0) {
        const TD5_NpcGroup *td6grp = td5_save_get_td6_record_group(td6_level);
        group_type = td6grp ? (td6grp->header & 3) : (is_circuit ? 1 : 0);
    } else {
        const TD5_NpcGroup *grp = td5_save_get_npc_group(group_idx);
        if (!grp) return;
        group_type = grp->header & 3;
    }

    int registered = 0;
    /* [TD5RE HS-MP] Fresh highlight set for this race — several players can place at
     * once, so the table marks every row this race produced, not just slot 0's. */
    s_score_insert_mask = 0;
    /* Rows of interest for the single-row consumers, tracked separately so
     * "displaced off the table" is never confused with "not set yet":
     *   local_row = the LOCAL player's (slot 0) row, the summary's "my result"
     *   first_row = the first row anyone placed, used only if slot 0 didn't place
     * Both are rebased on every later insert, same as the mask bits; -1 = gone. */
    int local_row = -1, first_row = -1;
    for (int sl = 0; sl < humans; sl++) {
        /* [TD5RE HS-DNF] Genuine finish-line crossing only. slot_is_finished() is
         * also true after a P2P timeout or an aggregator pace backfill, which used
         * to let a player who never completed the race take a high-score slot. */
        if (!td5_game_slot_finished_at_line(sl)) continue;

        int32_t score;
        if (group_type == 1)      score = td5_game_get_best_lap_time(sl);
        else if (group_type == 2) score = td5_game_get_result_secondary(sl);
        else                      score = td5_game_get_result_primary(sl);
        if (score == 0) continue;           /* DNF / no time */

        const char *nm = frontend_human_display_name(sl);
        if (!nm || !nm[0]) nm = "PLAYER";
        const TD5_RaceMetrics *m = td5_game_get_metrics(sl);
        int coll = m ? m->collisions : 0;
        int air  = m ? m->air_ticks  : 0;
        int car  = (int)(uint8_t)s_mp_player_car[sl];
        int avg  = td5_game_get_result_avg_speed(sl);
        int top  = td5_game_get_result_top_speed(sl);

        int rank;
        if (td6_level > 0) {
            rank = td5_save_td6_record_insert(td6_level, group_type,
                       nm, score, car, avg, top, coll, air);
        } else {
            rank = td5_save_npc_record_insert(group_idx, nm, score,
                       car, avg, top, coll, air);
        }
        if (rank >= 0) {
            registered++;
            /* [TD5RE HS-MP] Record EVERY placed row. An insert at `rank` shifts the
             * rows at >= rank down one, so rebase the already-marked bits before
             * adding this one, or a second player's insert would leave the first
             * player's highlight pointing at the row it was pushed out of. Rows that
             * fall past 5 drop off the table and out of the mask. */
            int below = s_score_insert_mask >> rank;          /* bits at >= rank */
            int above = s_score_insert_mask & ((1 << rank) - 1);
            s_score_insert_mask = (above | (below << (rank + 1)) | (1 << rank)) & 0x1F;

            /* Same rebase for the tracked single rows: an insert at `rank` pushes
             * any row at >= rank down one, and past row 4 it leaves the table. */
            if (local_row >= rank) local_row = (local_row < 4) ? local_row + 1 : -1;
            if (first_row >= rank) first_row = (first_row < 4) ? first_row + 1 : -1;
            if (sl == 0)           local_row = rank;
            if (first_row < 0)     first_row = rank;

            /* Point the overlay at the group that received the inserts. */
            s_score_category_index = (td6_level > 0) ? s_selected_track : group_idx;
        }
        TD5_LOG_I(LOG_TAG, "MP high-score: slot=%d name='%s' score=%d -> rank=%d",
                  sl, nm, (int)score, rank);
    }
    /* Local player's row drives the summary highlight; fall back to the first row
     * placed when slot 0 didn't qualify (or was displaced off the table). */
    s_score_insert_pos = (local_row >= 0) ? local_row : first_row;
    TD5_LOG_I(LOG_TAG, "MP high-score registration: %d/%d human(s) placed "
              "(group=%d td6=%d type=%d rows=0x%02X local_row=%d)",
              registered, humans, group_idx, td6_level, group_type,
              s_score_insert_mask, s_score_insert_pos);
}

/* [round VA 2026-11-09] Where the results menu's QUIT goes, without side effects
 * (Screen_RaceResults case 4 applies them). Original dispatch [CONFIRMED @
 * 0x004233E0]: single race -> name entry (0x19); cup mid-progress -> main menu;
 * cup complete -> CUP WON / CUP FAILED by slot 0's finishing position. Port
 * branches: the MP cup (winners podium / abandon to main menu), and single-player
 * DRAG -> main menu: Mariano, "no high scores for drag strip", so drag never
 * reaches the name entry or the high-score table. */
static TD5_ScreenIndex frontend_results_quit_target(void) {
    if (td5_game_mp_cup_active())
        return td5_game_mp_cup_has_next() ? TD5_SCREEN_MAIN_MENU : TD5_SCREEN_CUP_WINNERS;
    if (s_selected_game_type == 9) return TD5_SCREEN_MAIN_MENU;
    if (s_selected_game_type < 1)  return TD5_SCREEN_NAME_ENTRY;     /* 0x19 */
    if (!s_results_cup_complete)   return TD5_SCREEN_MAIN_MENU;      /* 5 */
    return (td5_game_get_finish_position(0) == 0) ? TD5_SCREEN_CUP_WON      /* 0x1B */
                                                  : TD5_SCREEN_CUP_FAILED;  /* 0x1A */
}

/* [round VA] The post-race name entry never runs for a drag race (any route in). */
static int frontend_name_entry_skips_mode(void) {
    return s_selected_game_type == 9;
}

#ifndef TD5RE_RELEASE
/* [round VA 2026-11-09] v3-drag-no-highscore, called after a real single-player
 * drag race: the results QUIT goes to the main menu and the name entry refuses
 * the run; control: a single race still goes to the name entry. Restores the
 * game type. 0 = pass, 1 = fail. */
int frontend_v3_drag_hs_selftest(char *note, size_t cap) {
    const int sv_gt = s_selected_game_type;
    const TD5_ScreenIndex q_drag = frontend_results_quit_target();
    const int ne_drag = frontend_name_entry_skips_mode();
    TD5_ScreenIndex q_single;
    int ne_single, fail;
    s_selected_game_type = 0;
    q_single = frontend_results_quit_target();
    ne_single = frontend_name_entry_skips_mode();
    s_selected_game_type = sv_gt;
    fail = !(sv_gt == 9 && !td5_game_drag_mp_active() && !td5_game_mp_cup_active() &&
             q_drag == TD5_SCREEN_MAIN_MENU && ne_drag == 1 &&
             q_single == TD5_SCREEN_NAME_ENTRY && ne_single == 0);
    /* short: the row note shares 120 chars with the invariant summary. Screens: 5 main menu, 25 name entry. */
    snprintf(note, cap, "drag%d QUIT>%d skip%d; single QUIT>%d skip%d",
             sv_gt, (int)q_drag, ne_drag, (int)q_single, ne_single);
    return fail;
}
#endif

void Screen_RaceResults(void) {
    switch (s_inner_state) {
    case 0: /* Init & routing: sort results, create panel */
        frontend_init_return_screen(TD5_SCREEN_RACE_RESULTS);
        frontend_reset_buttons();
        TD5_LOG_I(LOG_TAG, "RaceResults: state 0 - init, game_type=%d",
                  s_selected_game_type);

        /* [TD5RE HS-MP] Latch a once-per-race high-score registration for local
         * split-screen MP. A genuine finish enters with s_results_view_data_request
         * == 0; a VIEW RESULTS re-view enters with it == 1, so re-viewing never
         * re-registers (double-inserts). Consumed at state 0x0D. */
        s_mp_hs_pending = !s_results_view_data_request;

        /* [#2a] If we land on the results screen with VALID live results (a genuine
         * finished race — incl. a replay that completed normally and re-finished),
         * the live data supersedes any pre-replay snapshot, so drop it. Only an
         * ESC-aborted replay (slot 0 left unfinished) keeps the snapshot alive for
         * the post-race name-entry fallback. */
        if (replay_quit_flow_on() && s_pr_snap_valid && td5_game_slot_is_finished(0)) {
            s_pr_snap_valid = 0;
            TD5_LOG_D(LOG_TAG, "RaceResults: live results valid — cleared pre-replay snapshot");
        }

        /* P8 — DXSound::Play(5) on screen entry.
         * [CONFIRMED @ 0x00422480 case 0] Original calls DXSound::Play(5) near
         * the end of state 0 init, before g_frontendInnerState advances. */
        frontend_play_sfx(5);

        /* P2 (plan_screen24) — MainMenu.tga backdrop. Original case 0 calls
         * LoadTgaToFrontendSurface16bpp("MainMenu.tga", "FrontEnd.zip") then
         * CopyPrimaryFrontendBufferToSecondary so the post-race UI overlays
         * the main-menu artwork. Without it the bg-gallery slideshow floats
         * on a black clear — visually empty. Every other screen handler
         * loads this same TGA as its s_background_surface (see e.g.
         * Screen_MainMenu state 0); we mirror that to give screen 24 a
         * faithful backdrop. */
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");

        /* [CONFIRMED @ 0x004224B6 RunRaceResultsScreen case 0] Early-route to
         * Screen_CupFailed (TD5_SCREEN_CUP_FAILED, 0x1a) when the player has
         * been eliminated mid-cup. The original has two parallel paths:
         *
         *   1) game_type == 4 + slot_state[0]+0x383 != 0 (game-type-4-only)
         *   2) !network && results_skip_display != 1 && 1 <= game_type < 7
         *      && (slot_state[0].companion_state_2 == 2 ||
         *          actor_state.slot[0]+0x328 == 0)
         *
         * Both jump straight to TD5_SCREEN_CUP_FAILED with return_screen = 5
         * (TD5_SCREEN_MAIN_MENU). Without this, exiting a cup mid-progression
         * skips the failure dialog entirely and dumps the player back to the
         * main menu. The port reaches TD5_SCREEN_CUP_FAILED only via the
         * explicit Quit button at case 0x10 — which doesn't fire when the
         * cup-failed condition is detected automatically. */
        if (!s_results_view_data_request &&
            !s_network_active &&
            !s_results_skip_display &&
            s_selected_game_type >= 1 && s_selected_game_type < 7 &&
            (td5_game_get_slot_companion_2(0) == 2 ||
             !td5_game_slot_is_finished(0))) {
            TD5_LOG_I(LOG_TAG, "RaceResults: cup-fail early-route "
                      "(game_type=%d companion_2=%d finished=%d) -> CUP_FAILED",
                      s_selected_game_type,
                      td5_game_get_slot_companion_2(0),
                      td5_game_slot_is_finished(0));
            s_return_screen = TD5_SCREEN_MAIN_MENU;
            td5_frontend_set_screen(TD5_SCREEN_CUP_FAILED);
            return;
        }

        /* Sort results by game type:
         * Types 1/6: by secondary metric desc (SortRaceResultsBySecondaryMetricDesc @ 0x40AB80)
         * Types 2-5: by primary metric asc    (SortRaceResultsByPrimaryMetricAsc   @ 0x40AAD0)
         * [CONFIRMED @ 0x00422480 case 0] */
        td5_game_sort_results();

        /* Save race snapshot on first entry */
        if (!s_results_rerace_flag) {
            s_snap_car = s_selected_car;
            s_snap_paint = s_selected_paint;
            s_snap_trans = s_selected_transmission;
            s_snap_config = s_selected_config;
            s_snap_num_ai_opponents = s_num_ai_opponents;  /* [FIX 2026-06-05] */
            s_results_rerace_flag = 1;
            TD5_LOG_I(LOG_TAG,
                      "RaceResults: snapshot saved car=%d opponents=%d (for Race Again)",
                      s_snap_car, s_snap_num_ai_opponents);
        }

        /* [CONFIRMED @ 0x00422480 case 0 tail] Build the click-catcher + OK
         * button pair, then advance to state 1. The original places them at
         * (-0x208, 0, 0x208, 0x20) and (-0x208, 0, 0x60, 0x20) — both off the
         * left edge of the canvas — and slides them in via MoveFrontendSpriteRect
         * during state 3 (P7 of plan_screen24, not in this slice). Until the
         * sprite-rect animation lands we plant them at their on-screen rest
         * positions: 520x32 invisible click-catcher centred at y=400 with the
         * 96x32 OK button overlaid in the centre. Both indices satisfy the
         * state-6 exit gate (s_button_index >= 0 && < 2), so clicking either
         * the OK button or anywhere along the catcher row returns to the
         * post-race menu. The state-3 gate below short-circuits to state 0xC
         * when no race data is present (fresh StartScreen=24 land on menu;
         * post-race natural flow runs the table sub-flow). */
        s_results_cup_complete = 0;
        s_results_skip_display = 0;
        s_anim_tick = 0;
        /* [VIEW RACE DATA FLASH 2026-09-12] Arm the slide-in panel OFF-SCREEN
         * before the first draw. States 0/1/2 each present a frame before case 3
         * starts the slide, and the summary render (DrawRaceDataSummaryPanel) keys
         * its column offset off s_results_panel_slide_x. On re-entry via the "View
         * Race Data" button (set_screen resets s_inner_state but NOT this module
         * static, which the interactive state left at 0 = rest), those frames drew
         * the whole table AT REST — a visible flash — before the panel jumped
         * off-right to slide in. Pre-seed the off-screen start (matches case 3's
         * +0x220 right-edge origin) so the very first rendered frame already has the
         * panel off-screen. Only when the animation is active (else sum_slide is
         * forced to 0 and there is nothing to arm). */
        if (results_anim_on())
            s_results_panel_slide_x = 0x220;
        /* [FIXED 2026-06-02] Faithful rest positions (orig RunRaceResultsScreen case 3
         * MoveFrontendSpriteRect at counter==0x27, halfW=320/halfH=240):
         *   btn0 selector nav bar (520x32) slides to (115,97) — shows the car name +
         *        ◄► arrows (browse racers); orig creates it NULL-labelled at -0x208.
         *   btn1 OK (96x32) slides to (115,377) — bottom-LEFT.
         * The prior placeholder planted BOTH at y=400, which read as a double OK. */
        /* [item #3 (a) 2026-06-15] When the all-players SUMMARY replaces the old
         * one-car-at-a-time browse, the selector nav bar at (115,97) is vestigial
         * (cycling is disabled — see case 6) and its blue 9-slice frame + centred
         * car-name/◄► overlay sit right on top of the summary's column headers
         * (hdr_y=96). Hide it: hidden=1 makes the button loop skip the 9-slice,
         * and pushing its rect off-canvas makes the car-name overlay — which is
         * NOT hidden-gated and keys off button 0's render rect — draw off-screen
         * too. Also mark it disabled so nav/mouse skip it (no invisible focus
         * target); the OK button (index 1) + ESC still exit via the state-6 gate,
         * which only ever sees a non-disabled confirm (index 1). Default focus is
         * moved to OK. Create at the normal (115,97) first so the negative-x
         * auto-layout path isn't triggered, then relocate. Knob OFF / summary OFF
         * keeps the faithful on-screen selector bar. */
        {
            int hide_selector_bar = (results_fix_on() && frontend_race_summary_on());
            int bi = frontend_create_button(NULL, 115, 97, 0x208, 0x20);
            if (bi >= 0) {
                if (hide_selector_bar) {
                    s_buttons[bi].hidden   = 1;
                    s_buttons[bi].disabled = 1;
                    s_buttons[bi].x = 4000; /* off-canvas: no 9-slice, no nav-bar overlay */
                    s_buttons[bi].y = 4000;
                } else {
                    s_buttons[bi].is_selector = 1;
                }
            }
            /* [MP HIGH SCORES 2026-06-25] In split-screen MP the OK button is
             * centred near the bottom so it reads unmistakably as the confirm,
             * clear of the wider 7-column results table. Single-player keeps the
             * faithful bottom-LEFT rest position. */
            int ok_x = 115, ok_y = 377;
            if (s_num_human_players >= 2) { ok_x = 320 - 0x60 / 2; ok_y = 400; }
            frontend_create_button(SNK_OkButTxt, ok_x, ok_y, 0x60, 0x20);
            if (hide_selector_bar || s_num_human_players >= 2)
                s_selected_button = 1;   /* focus the visible OK */
            if (s_num_human_players >= 2)
                TD5_LOG_I(LOG_TAG, "RaceResults: MP results layout (humans=%d) "
                          "profile+car columns, OK button centred at (%d,%d)",
                          s_num_human_players, ok_x, ok_y);
        }
        s_inner_state = 1;
        break;

    case 1: case 2: /* Present buffer, reset counter */
        frontend_present_buffer();
        s_anim_tick = 0;
        /* [#1] Seed the shared timed-animation clock so state 3 can drive the
         * slide-in the same way every other screen does (begin resets
         * s_anim_start_ms; matches Screen_TrackSelection state 0). */
        if (results_anim_on()) frontend_begin_timed_animation();
        s_inner_state++;
        break;

    case 3: /* Slide-in: 39 frames.
             * [CONFIRMED @ 0x004228EC case 3 head] First three statements
             * gate the slide-in itself. The original short-circuits to
             * state 0xC (cleanup -> 0xD menu) when ANY of:
             *   - g_postRaceRestartSelectedRace != 0    (s_results_skip_display)
             *   - slot[0].companion_state_2 == 2  (player disqualified)
             *   - actor.slot._808_4_ == 0         (no race finished)
             * The `slot._808_4_ == 0` clause is what makes a fresh
             * SetFrontendScreen(0x18) — i.e. --StartScreen=24 or a Frida
             * frontend_screen=24 hop — land directly on the post-race menu:
             * no actor data has been written, so the table sub-flow is
             * skipped. After a real race the finish flag is set and the
             * gate falls through, so the table animates in normally. */
        if (!s_results_view_data_request &&
            (s_results_skip_display ||
             td5_game_get_slot_companion_2(0) == 2 ||
             !td5_game_slot_is_finished(0))) {
            TD5_LOG_I(LOG_TAG,
                      "RaceResults: state 3 early-exit gate fired "
                      "(skip=%d companion_2=%d finished=%d) -> 0xC",
                      s_results_skip_display,
                      td5_game_get_slot_companion_2(0),
                      td5_game_slot_is_finished(0));
            s_results_skip_display = 0;
            s_inner_state = 0x0C;
            break;
        }
        /* [#1] Entry slide-in. When ON, drive the SAME 650 ms timed animation
         * every other screen's case-3 uses (frontend_update_timed_animation
         * sets s_anim_tick 0..0x27 and returns the 0..1 progress) and derive the
         * panel offset from it so the slide GLIDES in instead of popping — the
         * old tick path only moved s_results_panel_slide_x, which the default
         * summary view ignores. Advance when the helper reports >= 1.0f, exactly
         * like Screen_QuickRaceMenu/PostRaceHighScore. */
        int slide_done;
        if (results_anim_on()) {
            float t = frontend_update_timed_animation(0x27, 650);
            /* Enter from the right edge (+0x220) and settle to rest (0), matching
             * the L/R browse slide magnitude used by states 7-10. */
            s_results_panel_slide_x = (int)((1.0f - t) * (float)0x220 + 0.5f);
            if (s_results_panel_slide_x < 0) s_results_panel_slide_x = 0;
            slide_done = (t >= 1.0f);
        } else {
            s_anim_tick += 2 * s_fe_logic_ticks;
            if (results_fix_on()) {
                /* [item 17b legacy] panel enters from the right, settles at rest. */
                s_results_panel_slide_x = (0x12 - s_anim_tick) * 0x20;
                if (s_results_panel_slide_x < 0) s_results_panel_slide_x = 0;
            }
            slide_done = (s_anim_tick >= 0x12);
        }
        if (slide_done) {
            /* P8 — DXSound::Play(4) on slide-in completion.
             * [CONFIRMED @ 0x00422480 case 3] Original fires Play(4) inside
             * the AdvanceFrontendTickAndCheckReady ready-branch immediately
             * before g_frontendInnerState++. */
            frontend_play_sfx(4);
            /* Sentinel served its purpose — clear now that state 3's full
             * 9-tick animation has run. Clearing earlier (e.g. immediately
             * after the gate check) would let the gate fire on tick 2 since
             * !finished is still true; the flag must survive across the
             * entire state-3 anim window. */
            s_results_view_data_request = 0;
            /* Mark the intro slide complete (mirrors High Scores case 3). This both
             * enables the shared ESC handler and gates the selector nav-bar car-name +
             * ◄► render — without it the top selector bar drew empty. [FIXED 2026-06-02] */
            s_anim_complete = 1;
            s_results_panel_slide_x = 0;   /* [#1] snap to rest (clear any rounding residue) */
            s_inner_state = 4;
        }
        break;

    case 4: case 5: /* Static display (2 frames) */
        s_inner_state = 6;
        break;

    case 6: /* Interactive: L/R browse racer slots (0-5), confirm exits.
             * Original @ 0x004229DA: button_index >= 0 && < 2 -> state 0x0B.
             * [CONFIRMED @ 0x004229DA] g_postRaceRacerCardIndex cycles by g_postRaceRacerCardNavDirection (arrow delta),
             * skips slots with state == 3 (disabled). Drag: masked & 1 for 2-slot only.
             * P7 PANEL fix: arrow input now triggers state 7 (right) or 9 (left)
             * for the slide-out animation; the actual slot cycle happens
             * between out- and in-slide so the new slot's data is visible
             * only as the panel re-enters from the opposite side. */
        s_results_panel_slide_x = 0;  /* clean rest position while in interactive */
        if (s_input_ready) {
            /* [item 17a 2026-06-14] Only cycle racer cards when the SELECTOR BAR
             * (button 0, is_selector) is focused — not when the OK button is.
             * Knob-gated: TD5RE_RESULTS_FIX=0 restores cycling from any focus. */
            int car_focused = (s_selected_button >= 0 &&
                               s_selected_button < s_button_count &&
                               s_buttons[s_selected_button].is_selector);
            int allow_cycle = (!results_fix_on()) || car_focused;
            /* [#10] All-players summary shows every racer at once, so the
             * per-car L/R browse is pointless — disable cycling when the
             * summary is on (TD5RE_RACE_SUMMARY). OK/confirm still exits. */
            if (frontend_race_summary_on()) allow_cycle = 0;
            /* [FIX 2026-06-05 results-nav] Only LEFT/RIGHT browse racer slots
             * (the horizontal panel slide). s_arrow_input is a BITMASK
             * (1=LEFT,2=RIGHT,4=UP,8=DOWN), so the old `!= 0` test fired on
             * UP/DOWN too, and `> 0` is true for any non-zero mask — so every
             * arrow (incl. LEFT) slid the panel RIGHT. UP/DOWN are already
             * consumed by the shared row-nav handler (frontend_update_input
             * moves the selection between the selector bar and OK vertically),
             * so here we react to the horizontal bits only and honour their
             * direction: RIGHT -> state 7 (exit right), LEFT -> state 9. */
            if (allow_cycle && (s_arrow_input & 2)) { /* RIGHT */
                s_results_panel_slide_dir = +1;
                s_anim_tick = 0;
                s_inner_state = 7;
                TD5_LOG_D(LOG_TAG,
                          "RaceResults state 6: RIGHT -> slide-out state 7");
                break;
            }
            if (allow_cycle && (s_arrow_input & 1)) { /* LEFT */
                s_results_panel_slide_dir = -1;
                s_anim_tick = 0;
                s_inner_state = 9;
                TD5_LOG_D(LOG_TAG,
                          "RaceResults state 6: LEFT -> slide-out state 9");
                break;
            }
            /* [CONFIRMED @ 0x004229DA] Original wraps the button-press exit
             * in `if (g_postRaceRacerCardNavDirection == 0)` — i.e. only honor the confirm when
             * no arrow input is also queued. Without the gate a paired
             * arrow-and-click exits the browser before s_score_category_index
             * has updated, which the original avoids. */
            if (s_button_index >= 0 && s_button_index < 2) { /* confirm -> exit */
                TD5_LOG_I(LOG_TAG, "RaceResults: state 6 -> 0x0B (confirm, btn=%d)",
                          s_button_index);
                s_anim_tick = 0;
                s_inner_state = 0x0B;
            }
        }
        break;

    case 7: /* Right slide-OUT: panel exits right edge. 17 frames.
             * [CONFIRMED @ 0x00422480 case 7] Original formula:
             *   panel_x = g_frontendAnimFrameCounter * 0x20 + 0x2a + iVar4
             * Step +0x20 (32 px/frame), end counter == 0x11 (17). At end:
             *   DrawRaceDataSummaryPanel(g_postRaceRacerCardIndex);  // re-fill with new slot
             *   counter = 0; state++;                    // -> state 8
             * Port uses s_anim_tick stepping +2 from 0..0x11. */
        s_anim_tick += 2 * s_fe_logic_ticks;
        s_results_panel_slide_x = s_anim_tick * 0x20;  /* +0..+0x220 */
        if (s_anim_tick >= 0x11) {
            /* Cycle slot index now (mid-slide) — new data visible on slide-in.
             * [CONFIRMED @ 0x00422A22] Wrap: [0..5] with 6 -> 0 and -1 -> 5. */
            s_score_category_index += s_results_panel_slide_dir;
            if (s_selected_game_type == 7) {
                s_score_category_index &= 1;  /* drag 2-slot mask */
            } else {
                if (s_score_category_index >= 6) s_score_category_index = 0;
                if (s_score_category_index < 0)  s_score_category_index = 5;
            }
            /* Skip disabled slots */
            for (int _skip = 0;
                 _skip < 6 && td5_game_get_slot_state(s_score_category_index) == 3;
                 _skip++) {
                s_score_category_index += s_results_panel_slide_dir;
                if (s_score_category_index >= 6) s_score_category_index = 0;
                if (s_score_category_index < 0)  s_score_category_index = 5;
            }
            TD5_LOG_D(LOG_TAG, "RaceResults: slid out right, now slot=%d",
                      s_score_category_index);
            s_anim_tick = 0;
            s_inner_state = 8;
        }
        break;

    case 8: /* Left slide-IN: panel enters from left edge. 17 frames.
             * [CONFIRMED @ 0x00422480 case 8] Original formula:
             *   panel_x = counter * 0x20 + -0x1f6 + iVar4
             * At counter=0 panel is off-screen left (-0x1f6 + iVar4 ~ -382);
             * at counter=0x11 it reaches rest x. Port: offset progresses
             * from -0x220 → 0. */
        s_anim_tick += 2 * s_fe_logic_ticks;
        s_results_panel_slide_x = -((0x11 - s_anim_tick) * 0x20);  /* -0x220..0 */
        if (s_anim_tick >= 0x11) {
            s_results_panel_slide_x = 0;
            s_inner_state = 6;
        }
        break;

    case 9: /* Left slide-OUT: panel exits left edge. 17 frames.
             * [CONFIRMED @ 0x00422480 case 9] Original formula:
             *   panel_x = iVar4 + counter * -0x20 + 0x2a
             * Step -0x20 per frame; same DrawRaceDataSummaryPanel re-fill
             * trigger at counter==0x11. */
        s_anim_tick += 2 * s_fe_logic_ticks;
        s_results_panel_slide_x = -(s_anim_tick * 0x20);  /* 0..-0x220 */
        if (s_anim_tick >= 0x11) {
            s_score_category_index += s_results_panel_slide_dir;
            if (s_selected_game_type == 7) {
                s_score_category_index &= 1;
            } else {
                if (s_score_category_index >= 6) s_score_category_index = 0;
                if (s_score_category_index < 0)  s_score_category_index = 5;
            }
            for (int _skip = 0;
                 _skip < 6 && td5_game_get_slot_state(s_score_category_index) == 3;
                 _skip++) {
                s_score_category_index += s_results_panel_slide_dir;
                if (s_score_category_index >= 6) s_score_category_index = 0;
                if (s_score_category_index < 0)  s_score_category_index = 5;
            }
            TD5_LOG_D(LOG_TAG, "RaceResults: slid out left, now slot=%d",
                      s_score_category_index);
            s_anim_tick = 0;
            s_inner_state = 10;
        }
        break;

    case 10: /* Right slide-IN: panel enters from right edge. 17 frames.
              * [CONFIRMED @ 0x00422480 case 10] Original formula:
              *   panel_x = iVar4 + counter * -0x20 + 0x24a
              * At counter=0 panel is off-screen right (+0x220 from rest);
              * at counter=0x11 reaches rest. */
        s_anim_tick += 2 * s_fe_logic_ticks;
        s_results_panel_slide_x = (0x11 - s_anim_tick) * 0x20;  /* +0x220..0 */
        if (s_anim_tick >= 0x11) {
            s_results_panel_slide_x = 0;
            s_inner_state = 6;
        }
        break;

    case 0x0B: /* Exit slide-out: 17 frames.
                * [CONFIRMED @ 0x00422480 case 0xB] Original simultaneously
                * slides panel right (step +0x30) and title left (step -0x20).
                * Port animates the panel via slide_x; the title strip is
                * gated to states 3..0xB by the P1 fix and disappears at
                * state 0xC, so its X slide is approximated by the existing
                * Y-slide-out path that fires when the FSM exits the
                * table-browse window. */
        s_anim_tick += 2 * s_fe_logic_ticks;
        s_results_panel_slide_x = s_anim_tick * 0x30;  /* +0..+0x330 */
        if (s_anim_tick >= 0x11) {
            s_results_panel_slide_x = 0;
            s_anim_tick = 0;
            s_inner_state = 0x0C;
        }
        break;

    case 0x0C: /* Cleanup: release tracked surfaces + clear button table.
                * P9 — [CONFIRMED @ 0x00422CEE] original body:
                *   g_lobbyErrorDialogSurface = ReleaseTrackedFrontendSurface(g_lobbyErrorDialogSurface);
                *   DAT_00496358 = ReleaseTrackedFrontendSurface(DAT_00496358);
                *   ReleaseFrontendDisplayModeButtons();
                *   g_frontendInnerState++;
                * Port has no analog of those tracked surfaces — the panel
                * (g_lobbyErrorDialogSurface, 408×392) is rendered fresh each frame from
                * frontend_render_race_results_overlay via fe_draw_text + the
                * MainMenu.tga backdrop (P2), not allocated through
                * CreateTrackedFrontendSurface, so there is nothing to release.
                * The title (DAT_00496358) maps to the RESULTS header, which is
                * now drawn procedurally via the title.ttf face each frame
                * (frontend_draw_screen_title) — no baked surface to release.
                * So state 0xC collapses to button-table reset.
                * State 0x14 transitions to 0xD (NOT 0xC per the [Ghidra
                * 2026-05-01 RE: agent corrected the plan]) — no double-free. */
        frontend_reset_buttons();
        s_inner_state = 0x0D;
        break;

    case 0x0D: /* Post-results menu: create context-dependent buttons.
                * Button dims 0x120 x 0x20 (288x32), not port's prior 0xE0.
                * Y offsets -0x8F/-0x5F/-0x2F/+1/+0x31 from canvas center
                * (step 0x30 = 48). [CONFIRMED @ 0x004231D6-0x0042323C] */
        TD5_LOG_I(LOG_TAG, "RaceResults: state 0xD - building menu (game_type=%d)",
                  s_selected_game_type);

        if (s_network_active) {
            /* Network: skip to lobby or main menu */
            td5_frontend_set_screen(TD5_SCREEN_NETWORK_LOBBY);
            return;
        }

        /* [MP POST-RACE MENU 2026-06-25] Local split-screen multiplayer gets a
         * dedicated post-race menu (Screen_MpPostRace) with the race-type-menu's
         * buttons-left / description-right layout, replacing the SP results action
         * menu and bypassing the high-score flow entirely. Detect a local MP flow
         * with >=2 humans (same gate the Select-New-Car MP reset uses in case 3).
         *   - Active cup, more races remain -> the cup-between-races menu (NEXT
         *     RACE / VIEW RESULTS / VIEW REPLAY / LEAVE CUP), auto-picked at entry.
         *   - Active cup, final race done   -> the winners podium FIRST, which then
         *     leads into the standard menu (Screen_CupWinners routes onward).
         *   - Any standard MP race           -> the standard 6-button menu.
         * Port-only feature. */
        if (s_mp_flow && s_num_human_players >= 2) {
            /* [TD5RE HS-MP] Register every finishing human's result into the track
             * high scores before leaving for the MP post-race menu (the SP name-
             * entry flow that normally does this is bypassed for split-screen MP).
             * Once per race — the latch is cleared so re-viewing results is a no-op. */
            if (s_mp_hs_pending) {
                s_mp_hs_pending = 0;
                if (!s_roam_postrace) frontend_mp_register_high_scores();   /* [round VE] a city race keeps no records */
            }
            if (td5_game_mp_cup_active() && !td5_game_mp_cup_has_next()) {
                TD5_LOG_I(LOG_TAG, "RaceResults: local MP cup final race -> CUP_WINNERS -> MP post-race menu");
                td5_frontend_set_screen(TD5_SCREEN_CUP_WINNERS);
            } else {
                TD5_LOG_I(LOG_TAG, "RaceResults: local split-screen MP -> MP post-race menu (cup_between=%d)",
                          (td5_game_mp_cup_active() && td5_game_mp_cup_has_next()) ? 1 : 0);
                td5_frontend_set_screen(TD5_SCREEN_MP_POST_RACE);
            }
            return;
        }

        {
            /* [FIXED 2026-06-02, runtime @0x499c78] menu buttons LEFT-align at x=120 (halfW-200),
             * NOT centered (port had FE_CENTER_X-0x90=176). Y0=97 step 48 + 288-wide confirmed. */
            const int RR_BX = FE_CENTER_X - 200;      /* 120 */
            const int RR_BW = 0x120;                  /* 288 */
            const int RR_BH = 0x20;                   /* 32 */
            const int RR_Y0 = FE_CENTER_Y - 0x8F;     /* 97 */
            const int RR_Y1 = FE_CENTER_Y - 0x5F;     /* 145 */
            const int RR_Y2 = FE_CENTER_Y - 0x2F;     /* 193 */
            const int RR_Y3 = FE_CENTER_Y + 0x01;     /* 241 */
            const int RR_Y4 = FE_CENTER_Y + 0x31;     /* 289 */

            /* Cup races are game_type 1..6; types 0, 7, 9 are single-race
             * variants (Quick Race / Time Trial / Drag). Slot 1 (View Replay)
             * and slot 2 (View Race Data) are identical across both branches;
             * only slots 0/3/4 differ. ConfigureGameTypeFlags has runtime
             * side effects (mode globals) so it stays gated to cup races. */
            /* [MP CUP] The MP cup mode behaves as a cup here (Next-Cup-Race /
             * winners routing) without the SP game-type machinery. */
            const int mp_cup = td5_game_mp_cup_active();
            const int sp_cup = (s_selected_game_type >= 1 &&
                                s_selected_game_type != 7 &&
                                s_selected_game_type != 9);
            const int is_cup = mp_cup || sp_cup;
            /* [round I IB2 item 2] The original advances g_raceWithinSeriesIndex ONCE here, then asks
             * ConfigureGameTypeFlags, which reads the schedule at that NEXT index: after the cup's last race it
             * is the 99 end mark, NEXT CUP RACE is greyed and QUIT becomes OK [CONFIRMED @ 0x00422480 state 0xD:
             * g_raceWithinSeriesIndex + 1 under g_postRaceProgressionAdvanced, then ConfigureGameTypeFlags @
             * 0x00410CA0 reads g_cupDataXorKey[idx + gt*0x10 + 0x14]]. The port keeps s_race_within_series = the
             * race just run until NEXT CUP RACE is pressed (SAVE RACE STATUS and the MP code read it that way),
             * so it asks with the index + 1 and puts it back. Asking with the race just run offered a 6th race
             * on the 5-track ERA cup (the 99 entry). TD5RE_CUP_NEXT_PEEK=0 = the old question. */
            int next_valid = 1;
            if (mp_cup) {
                next_valid = td5_game_mp_cup_has_next();
            } else if (sp_cup) {
                const int peek = td5_env_int("TD5RE_CUP_NEXT_PEEK", 1, 0, 1);
                if (peek) s_race_within_series++;
                next_valid = ConfigureGameTypeFlags();
                if (peek) s_race_within_series--;
                TD5_LOG_I(LOG_TAG, "RaceResults: cup gt=%d race %d done -> %s (TD5RE_CUP_NEXT_PEEK=%d)",
                          s_selected_game_type, s_race_within_series + 1, next_valid ? "NEXT CUP RACE" : "cup over (OK)",
                          peek);
            }
            /* [FIXED 2026-06-01] byte-exact SNK_ labels (results action menu, state 0xD):
             * SNK_NextCupRace/RaceAgain/SaveRaceStatus/SelectNewCar/Quit, OK = SNK_OkButTxt. */
            const char *btn0 = is_cup ? SNK_NextCupRace    : SNK_RaceAgain;
            const char *btn3 = is_cup ? SNK_SaveRaceStatus : SNK_SelectNewCar;
            /* Cup-complete path @ 0x00422FD8: slot 4 swaps Quit→OK and the
             * Quit dispatch in state 0x10 routes to CUP_WON/CUP_FAILED. */
            const char *btn4 = (is_cup && !next_valid) ? SNK_OkButTxt : SNK_Quit;

            frontend_create_button(btn0,              RR_BX, RR_Y0, RR_BW, RR_BH);
            /* NOTE (2026-06-01): orig greys View Replay / View Race Data as disabled
             * preview buttons when g_replayFileAvailable==0 / no race-data. The port has
             * no replay subsystem, so there is no availability flag to gate on; leaving
             * them live (they no-op) rather than greying them ALWAYS (which would be the
             * literal result of "no replay ever available" and is arguably worse UX).
             * Revisit if/when a replay system is added. [fix_20.md S24] */
            frontend_create_button(SNK_ViewReplay,     RR_BX, RR_Y1, RR_BW, RR_BH);
            frontend_create_button(SNK_ViewRaceData,  RR_BX, RR_Y2, RR_BW, RR_BH);
            frontend_create_button(btn3,              RR_BX, RR_Y3, RR_BW, RR_BH);
            frontend_create_button(btn4,              RR_BX, RR_Y4, RR_BW, RR_BH);
            /* [round VE] a city race had no View Replay. [round F FB item 1] it has one when the roam recorder
             * holds the finished race (td5_replay_roam_available; TD5RE_ROAM_REPLAY=0 greys it again) */
            if (s_roam_postrace && s_button_count >= 2) {
                const int avail = td5_replay_roam_available();
                if (!avail) s_buttons[1].disabled = 1;
                TD5_LOG_I(LOG_TAG, "RaceResults: free-roam race menu: RACE AGAIN / VIEW REPLAY%s / "
                          "VIEW RACE DATA / SELECT NEW CAR / QUIT", avail ? "" : " (greyed)");
            }

            if (is_cup && !next_valid) {
                s_results_cup_complete = 1;
            }

            /* Masters (type 5): special progression (PRE-EXISTING branch
             * reused verbatim; flag inversion from original is tracked in
             * prior memory and not touched by this fix) */
            if (is_cup && s_selected_game_type == 5 && !s_results_rerace_flag &&
                s_race_within_series != 9) {
                s_inner_state = 0x15;
                return;
            }
        }

        s_anim_tick = 0;
        s_inner_state = 0x0E;
        break;

    case 0x0E: /* Menu slide-in: 5 buttons animate in, 32 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            s_inner_state = 0x0F;
        }
        break;

    case 0x0F: /* Menu interaction */
        if (s_input_ready && s_button_index >= 0) {
            s_results_button = s_button_index;
            s_anim_tick = 0;
            s_inner_state = 0x10;
        }
        break;

    case 0x10: /* Menu slide-out: 32 frames, then dispatch */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            switch (s_results_button) {
            case 0: /* Race Again / Next Cup Race */
                if (s_roam_postrace) {
                    /* [round VE] the same city route again, from the grid */
                    s_roam_postrace = 0;
                    if (!frontend_roam_postrace_rearm("RACE AGAIN")) {
                        td5_frontend_set_screen(td5_frontend_roam_origin_screen());
                        break;
                    }
                }
                if (s_results_rerace_flag) {
                    /* Restore snapshot */
                    s_selected_car = s_snap_car;
                    s_selected_paint = s_snap_paint;
                    s_selected_transmission = s_snap_trans;
                    s_selected_config = s_snap_config;
                    /* [FIX 2026-06-05 race-again-opponent-count] Restore the
                     * opponent count so the rerun keeps the same field size.
                     * frontend_init_race_schedule reads s_num_ai_opponents for
                     * the RACE_RESULTS re-race path (game_type 0); cups override
                     * the count downstream so this is a no-op for them. */
                    if (s_snap_num_ai_opponents >= 0)
                        s_num_ai_opponents = s_snap_num_ai_opponents;
                    TD5_LOG_I(LOG_TAG,
                              "RaceResults: Race Again -> restored car=%d opponents=%d "
                              "(game_type=%d)",
                              s_selected_car, s_num_ai_opponents, s_selected_game_type);
                }
                if (s_selected_game_type >= 1 && s_selected_game_type <= 6) {
                    s_race_within_series++;
                }
                if (td5_game_mp_cup_active()) {   /* [MP CUP] next race in the series */
                    td5_game_mp_cup_advance();
                }
                frontend_init_race_schedule();
                break;

            case 1: /* View Replay */
                if (s_roam_postrace) {   /* [round F FB item 1] the city race's replay; on failure stay on the menu */
                    if (replay_quit_flow_on()) frontend_postrace_snapshot_capture();
                    if (!frontend_roam_postrace_replay("VIEW REPLAY")) s_inner_state = 0x0C;
                    break;
                }
                /* [CONFIRMED @ 0x00422F2C case 1 in case 0xF]:
                 *   g_attractModeControlEnabled = 2
                 *   g_inputPlaybackActive = 1
                 *   g_frontendInnerState++ (fall into slide-out then InitializeFrontendDisplayModeState)
                 * Port: set s_replay_mode via td5_input_set_replay_mode(1),
                 *       enable playback via td5_input_set_playback_active(1),
                 *       then re-init race (replay file was saved at race start).
                 * [DA-M1 fix 2026-05-22] Also set the game-side s_replay_mode static
                 * via td5_game_set_replay_mode(1). Without this, td5_game_init_race_session
                 * at td5_game.c:1902 hits the WriteOpen branch (memsets recording buffer)
                 * → playback reads zero input forever → race appears to restart blank.
                 * Closes todo-view-replay-restarts-race-2026-05-19. */
                TD5_LOG_I(LOG_TAG, "RaceResults: View Replay selected "
                          "(reuse schedule + restore seed; track=%d reverse=%d "
                          "ai=[%d,%d,%d,%d,%d])",
                          g_td5.track_index, g_td5.reverse_direction,
                          g_td5.ai_car_indices[1], g_td5.ai_car_indices[2],
                          g_td5.ai_car_indices[3], g_td5.ai_car_indices[4],
                          g_td5.ai_car_indices[5]);
                /* [#2a] Snapshot the genuine qualifying result NOW, before the
                 * replay's td5_game_init_race_session wipes the live race results.
                 * On return from the replay, the post-race high-score NAME-ENTRY
                 * falls back to this so QUIT still leads to the name-entry / record
                 * flow instead of an empty frontend -> main menu. */
                if (replay_quit_flow_on()) frontend_postrace_snapshot_capture();
                td5_game_set_demo_mode(0);            /* a replay, not a demo */
                td5_input_set_replay_mode(1);
                td5_input_set_playback_active(1);
                td5_game_set_replay_mode(1);
                /* Determinism: re-enter the SAME race WITHOUT rebuilding the AI
                 * schedule. Keep the recorded race's track/direction/opponents
                 * (g_td5.track_index, reverse_direction, ai_car_indices[]) and let
                 * td5_game_init_race_session restore the saved RNG seed (step 0).
                 * Mirrors the original, which re-enters via the unchanged
                 * g_selectedScheduleIndex and does NOT call
                 * InitializeRaceSeriesSchedule for View Replay [CONFIRMED
                 * @0x422F2C]. Calling frontend_init_race_schedule() here (as the
                 * port previously did) re-picks AI cars from a fresh time-seed →
                 * different opponents → "not the race I just drove". Just request
                 * the race; the state machine fires init on the next tick. */
                g_td5.race_requested = 1;
                break;

            case 2: /* View Race Data — re-enter screen 24 from state 0.
                     * [CONFIRMED @ 0x00423110 case 0x10 dispatch on
                     * g_postRaceMenuButtonChoice == 2] Original simply calls
                     * SetFrontendScreen(0x18) — which IS this screen,
                     * 0x18 == 24 == TD5_SCREEN_RACE_RESULTS. Re-entry runs
                     * state 0 again: snapshot restore, sort, button rebuild,
                     * then states 1..3 take the table path because the
                     * state-3 gate above does not fire (race actor data
                     * is still populated). The previous port "invention"
                     * (manual button reset + state=1 seed) skipped the
                     * sort/snapshot and could leak stale buttons across
                     * cycles; faithful re-entry replaces all of that. */
                TD5_LOG_I(LOG_TAG,
                          "RaceResults: View Race Data button — self-jump "
                          "(companion_2[0]=%d finished[0]=%d skip=%d)",
                          td5_game_get_slot_companion_2(0),
                          td5_game_slot_is_finished(0),
                          s_results_skip_display);
                /* Bypass state 0 cup-fail and state 3 table-skip gates so the
                 * table always shows when the user explicitly asks for it
                 * (even after a DNF / early quit where slot_is_finished == 0). */
                s_results_view_data_request = 1;
                td5_frontend_set_screen(TD5_SCREEN_RACE_RESULTS);
                return;

            case 3: /* Save Race Status / Select New Car */
                if (s_roam_postrace) {
                    /* [round VE] car select, then the same city route (its OK launches the armed session,
                     * its BACK cancels it and returns to the map the race came from) */
                    s_roam_postrace = 0;
                    if (!frontend_roam_postrace_rearm("SELECT NEW CAR")) {
                        td5_frontend_set_screen(td5_frontend_roam_origin_screen());
                        break;
                    }
                    frontend_roam_prepare_car_select();
                    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                    break;
                }
                if (s_selected_game_type >= 1 && s_selected_game_type <= 6) {
                    s_inner_state = 0x11; /* save cup data */
                } else {
                    /* [#4 2026-06-15] "Select New Car" (non-cup) re-enters
                     * CAR_SELECTION, but a local simultaneous-MP flow is still mid-
                     * setup (s_mp_simul==1, s_mp_phase==1), so Screen_CarSelection's
                     * 0->1 intercept is skipped, frontend_mp_flow_reset() never runs,
                     * the s_mp_pos_shown_this_flow latch stays set, and the new race
                     * jumps STRAIGHT to the car grid (CHOOSE YOUR SCREEN + name/colour
                     * bypassed). Force the canonical fresh-flow path: clear s_mp_simul
                     * / s_mp_phase so the intercept fires, resets the flow, re-offers
                     * the position picker, and shows the picker again. Names/colours
                     * restore from the saved session. "Race Again" (case 0, identical
                     * rematch) is intentionally left untouched. Gate TD5RE_MP_POS_REASK
                     * (default on; "0" = legacy jump-straight-to-grid). */
                    if (mp_pos_reask_enabled() && s_mp_flow && s_num_human_players >= 2) {
                        s_mp_simul = 0;
                        s_mp_phase = 0;
                        TD5_LOG_I(LOG_TAG, "RaceResults: Select New Car -> reset MP "
                                  "simul flow (re-ask position screen for new race)");
                    }
                    td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
                }
                break;

            case 4: /* Quit
                     * P6 — Quit branch fidelity. [CONFIRMED @ 0x004233E0
                     * dispatch on g_postRaceMenuButtonChoice == 4] Original dispatches FOUR
                     * branches; the prior port collapsed them to TWO and got
                     * the cup-won/failed inversion wrong:
                     *
                     *   game_type < 1 (single):
                     *     AwardCupCompletionUnlocks(); SetFrontendScreen(0x19)
                     *   game_type >= 1, g_postRaceNextCupRaceAvailable == 0  (cup mid-progress):
                     *     SetFrontendScreen(5)            // back to MainMenu
                     *   cup, g_postRaceNextCupRaceAvailable != 0, g_raceResults._2_2_ == 0  (won):
                     *     g_returnToScreenIndex = 0x19;   SetFrontendScreen(0x1B)
                     *   cup, g_postRaceNextCupRaceAvailable != 0, g_raceResults._2_2_ != 0  (failed):
                     *     g_returnToScreenIndex = 0x19;   SetFrontendScreen(0x1A)
                     *
                     * g_raceResults._2_2_ is the int16 at +2 of s_results[0]
                     * — i.e. final_position. 0 = 1st place (won), nonzero =
                     * not 1st (failed). g_postRaceNextCupRaceAvailable is s_results_cup_complete,
                     * set in state 0xD when ConfigureGameTypeFlags()==0.
                     * AwardCupCompletionUnlocks @ 0x00421DA0 grants unlock flags;
                     * Screen_CupWon already invokes the port equivalent
                     * (td5_save_apply_cup_unlocks_ex) on its own entry, so the
                     * single-race quit path here only needs the screen jump.
                     * Game types 7 (Drag) and 9 (Drag Race) fall under "cup"
                     * here because the dispatch only special-cases <1, NOT 7/9. */
                    /* [round VA 2026-11-09] the target is chosen by
                     * frontend_results_quit_target() (side-effect free, so the
                     * v3-drag-no-highscore row can ask it); the side effects of
                     * two branches stay here. */
                    if (s_roam_postrace) {
                        /* [round VE] back to where the city race was started, no name entry / records */
                        s_roam_postrace = 0;
                        TD5_LOG_I(LOG_TAG, "RaceResults: free-roam QUIT -> screen %d",
                                  (int)td5_frontend_roam_origin_screen());
                        td5_frontend_set_screen(td5_frontend_roam_origin_screen());
                    } else {
                        const TD5_ScreenIndex qt = frontend_results_quit_target();
                        if (td5_game_mp_cup_active() && td5_game_mp_cup_has_next())
                            td5_game_mp_cup_end();             /* quit mid-series: abandon the MP cup */
                        if (qt == TD5_SCREEN_CUP_WON || qt == TD5_SCREEN_CUP_FAILED)
                            s_return_screen = TD5_SCREEN_NAME_ENTRY;   /* 0x19 */
                        if (s_selected_game_type == 9)
                            TD5_LOG_I(LOG_TAG, "RaceResults: drag QUIT -> main menu (no high scores for drag)");
                        td5_frontend_set_screen(qt);
                    }
                break;
            }
        }
        break;

    case 0x11: /* Save cup data */
        /* [CONFIRMED @ 0x0042332E]: WriteCupData() result picks SNK_BlockSavedOK or
         * SNK_FailedToSave string; creates 2 buttons (message + OK).
         * Port maps to localised strings via static labels. */
        {
            const char *save_msg;
            if (frontend_write_cup_data()) {
                TD5_LOG_I(LOG_TAG, "RaceResults: cup data saved (Block Saved OK)");
                save_msg = "Block Saved OK";
            } else {
                TD5_LOG_W(LOG_TAG, "RaceResults: failed to save cup data (Failed to Save)");
                save_msg = "Failed to Save";
            }
            /* Button 0: message label (288x32); Button 1: OK (96x32).
             * [CONFIRMED @ 0x00423342/0x0042335C]: offset -0x120 from canvas, width 0x120/0x60 */
            frontend_create_button(save_msg, FE_CENTER_X - 0x90, FE_CENTER_Y - 0x5F, 0x120, 0x20);
            frontend_create_button(SNK_OkButTxt,     FE_CENTER_X - 0x30, FE_CENTER_Y + 0x31, 0x60,  0x20);
        }
        s_anim_tick = 0;
        s_inner_state = 0x12;
        break;

    case 0x12: /* Save confirmation slide-in: 32 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            s_inner_state = 0x13;
        }
        break;

    case 0x13: /* Save confirmation wait */
        if (s_input_ready && s_button_index >= 0) {
            s_inner_state = 0x14;
        }
        break;

    case 0x14: /* Save confirmation slide-out: 32 frames -> back to menu */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            s_inner_state = 0x0D; /* return to post-results menu */
        }
        break;

    case 0x15: /* Masters series progression */
        TD5_LOG_D(LOG_TAG, "RaceResults: Masters progression");
        s_results_rerace_flag = 1;
        s_results_skip_display = 1;
        /* Go to car selection for next Masters race */
        td5_frontend_set_screen(TD5_SCREEN_CAR_SELECTION);
        break;
    }
}

void Screen_PostRaceNameEntry(void) {
    switch (s_inner_state) {
    case 0: /* Qualification check */
        /* [CONFIRMED @ 0x00413BC0 case 0] */
        frontend_init_return_screen(TD5_SCREEN_NAME_ENTRY);
        TD5_LOG_D(LOG_TAG, "PostRaceNameEntry: qualification check, game_type=%d",
                  s_selected_game_type);

        /* [round VA 2026-11-09] No high scores for the drag strip (Mariano). The
         * results QUIT no longer routes drag here; this guard covers any other way
         * in, so a drag run never reaches the name prompt, the record insert or the
         * table. */
        if (frontend_name_entry_skips_mode()) {
            TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: drag race -> main menu (no high scores for drag)");
            s_postrace_td6_level = 0;
            s_post_race_score = 0;
            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
            break;
        }

        /* Snapshot speeds NOW while the actor pool is still alive — by the
         * time case 4 fires (after name entry slide-in/typing/slide-out OR
         * the direct !qualifies jump) the race teardown may have invalidated
         * td5_game_get_actor(0), which would zero the avg/top columns in
         * the inserted entry (user-reported 2026-05-26). */
        s_post_race_top_speed = td5_game_get_result_top_speed(0);
        s_post_race_avg_speed = td5_game_get_result_avg_speed(0);
        /* [TD5RE HS-WIRE] Snapshot the results-parity metrics here too, so a View
         * Replay (which re-inits the race and clears g_race_metrics) can't zero the
         * COLL/AIR columns of the record inserted at case 4. */
        {
            const TD5_RaceMetrics *m_now = td5_game_get_metrics(0);
            s_post_race_collisions = m_now ? m_now->collisions : 0;
            s_post_race_air_ticks  = m_now ? m_now->air_ticks  : 0;
        }

        /* [#2b] Detect a TD6 track up front. A single race on a TD6 track has no
         * authored NPC group; the score belongs in the genuine TD6 record store,
         * and the high-score table renders that (or "NO RECORDS YET"), never fake
         * names. Only single-race types reach a TD6 track (cups are TD5-only), so
         * this is gated to the non-cup branch below. 0 = normal TD5 path. */
        s_postrace_td6_level = (s_selected_game_type < 1 || s_selected_game_type == 7)
                               ? frontend_postrace_td6_level() : 0;

        /* Compute group index for the high-score table.
         * Cup types 1-6: group = game_type + 0x13 (mirroring original case 0 at 0x413BCF).
         * Drag (type 7):  group = 0x13.
         * Others:         group = s_selected_track (direct schedule index). */
        {
            /* [#2a] Effective qualifying result. Normally the LIVE slot-0 result;
             * but if we got here AFTER a View Replay (which re-inits the race and
             * wipes slot 0's result — see frontend_postrace_snapshot_capture) and
             * the live result is now stale (slot 0 not finished), fall back to the
             * snapshot taken before the replay so QUIT still reaches the high-score
             * / name-entry flow with the GENUINE achieved time, not an empty table
             * that collapses to the main menu. Consumed here (one shot). Gated by
             * TD5RE_REPLAY_QUIT_FLOW. */
            int     eff_finished  = td5_game_slot_is_finished(0);
            /* [TD5RE HS-DNF] Stricter companion: genuine finish-line crossing only. */
            int     eff_at_line   = td5_game_slot_finished_at_line(0);
            int32_t eff_primary   = td5_game_get_result_primary(0);
            int32_t eff_secondary = td5_game_get_result_secondary(0);
            int32_t eff_best_lap  = td5_game_get_best_lap_time(0);
            if (replay_quit_flow_on() && s_pr_snap_valid && !eff_finished && s_pr_snap_finished) {
                TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: live result stale after replay — "
                          "using pre-replay snapshot (primary=%d secondary=%d best_lap=%d)",
                          (int)s_pr_snap_primary, (int)s_pr_snap_secondary, (int)s_pr_snap_best_lap);
                eff_finished  = s_pr_snap_finished;
                eff_at_line   = s_pr_snap_at_line;
                eff_primary   = s_pr_snap_primary;
                eff_secondary = s_pr_snap_secondary;
                eff_best_lap  = s_pr_snap_best_lap;
                if (s_post_race_top_speed == 0) s_post_race_top_speed = s_pr_snap_top;
                if (s_post_race_avg_speed == 0) s_post_race_avg_speed = s_pr_snap_avg;
            }
            s_pr_snap_valid = 0;   /* consumed (or not needed) — one shot per replay */

            int group_idx;
            if (s_selected_game_type == 7) {
                group_idx = 0x13;
            } else if (s_selected_game_type >= 1 && s_selected_game_type <= 6) {
                group_idx = s_selected_game_type + 0x13;
            } else {
                group_idx = s_selected_track;
            }
            /* [TD5RE HS-AUTO] Low bound only — see the MP register for why the old
             * `>= 26 -> 25` clamp was wrong. Out-of-range leaves grp == NULL below,
             * so qualifies stays 0 instead of targeting a real track's table. */
            if (group_idx < 0) group_idx = 0;

            /* [#2b] For a TD6 track, derive the score type from its genuine record
             * group (if any) instead of the clamped TD5 group: TIME for point-to-
             * point, LAP for circuit; the TD5 group_idx/grp is ignored. */
            const TD5_NpcGroup *grp;
            int group_type;
            if (s_postrace_td6_level > 0) {
                const TD5_NpcGroup *td6grp = td5_save_get_td6_record_group(s_postrace_td6_level);
                if (td6grp) group_type = td6grp->header & 3;
                else        group_type = frontend_track_is_circuit(s_selected_track) ? 1 : 0;
                s_postrace_td6_score_type = group_type;
                grp = NULL;                 /* never qualify against a TD5 group */
            } else {
                grp = td5_save_get_npc_group(group_idx);
                group_type = grp ? (grp->header & 3) : 0;
            }

            /* Derive player's score for this group type:
             * 0 = TIME  (primary metric = finish time ticks, lower is better)
             * 1 = LAP   (best lap time ticks, lower is better)
             * 2 = PTS   (secondary metric = points, higher is better)
             * [CONFIRMED @ 0x00413BCF-0x00413C5C] */
            s_post_race_score = 0;
            if (group_type == 0) {
                /* Time (primary finish metric) */
                if (s_selected_game_type >= 1 && s_selected_game_type <= 6) {
                    /* Cup: use s_results secondary lap time field
                     * [CONFIRMED @ 0x00413C0B]: g_raceFinalResultsSlot0_primaryMetric for cup types */
                    s_post_race_score = eff_secondary;
                } else {
                    s_post_race_score = eff_primary;
                }
            } else if (group_type == 1) {
                /* Lap time: best lap across all slots */
                s_post_race_score = eff_best_lap;
            } else if (group_type == 2) {
                /* Points: secondary metric */
                s_post_race_score = eff_secondary;
            }

            /* Qualification check: compare against worst entry (entries[4].score).
             * Time-based (types 0/1): score of 0 = not finished = disqualified.
             *   Qualifies if player_time < worst_time.
             * Points-based (type 2): qualifies if player_pts > worst_pts.
             * [CONFIRMED @ 0x00413C5E-0x00413C7E] */
            int qualifies = 0;
            if (s_postrace_td6_level > 0) {
                /* [#2b] TD6: qualify against the GENUINE record table — an empty/
                 * partial table always has room (so the very first run prompts for
                 * a name and becomes record #1), otherwise beat the worst of 5. No
                 * authored entries exist, so a TD6 run can never be blocked by fake
                 * names. */
                const TD5_NpcGroup *td6grp = td5_save_get_td6_record_group(s_postrace_td6_level);
                if (s_post_race_score != 0) {
                    if (!td6grp) {
                        qualifies = 1;                         /* first ever record */
                    } else if (td6grp->entries[4].name[0] == '\0') {
                        qualifies = 1;                         /* a slot is still free */
                    } else if (group_type < 2) {
                        qualifies = (s_post_race_score < td6grp->entries[4].score);
                    } else {
                        qualifies = (s_post_race_score > td6grp->entries[4].score);
                    }
                }
            } else if (s_post_race_score != 0 && grp != NULL) {
                int32_t worst = grp->entries[4].score;
                if (group_type < 2) {
                    /* time: lower is better; qualify if player < worst */
                    qualifies = (s_post_race_score < worst);
                } else {
                    /* points: higher is better; qualify if player > worst */
                    qualifies = (s_post_race_score > worst);
                }
            }

            /* 2P mode: player 2 result doesn't go into high score.
             * DQ (slot state not finished): no entry.
             * [CONFIRMED @ 0x00413C80-0x00413CA4]
             * [#2a] eff_finished is the live finish state, or the pre-replay
             * snapshot when a replay wiped the live result. */
            if (s_two_player_mode) qualifies = 0;
            if (!eff_finished) qualifies = 0;

            /* [TD5RE HS-DNF] A "finished" slot is not necessarily a slot that
             * CROSSED THE LINE: a P2P checkpoint-timer expiry and the results
             * aggregator's pace backfill both seed a nonzero finish metric so the
             * standings still sort. Those runs used to be offered a high score (and
             * a name prompt) for a race they failed or never completed. Require a
             * genuine crossing. */
            if (!eff_at_line) {
                if (qualifies)
                    TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: score rejected — race did not "
                              "end at the finish line (finished=%d at_line=%d companion_2=%d)",
                              eff_finished, eff_at_line, td5_game_get_slot_companion_2(0));
                qualifies = 0;
            }

            TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: group=%d type=%d score=%d qualifies=%d",
                      group_idx, group_type, (int)s_post_race_score, qualifies);

            /* DEV harness: force the name-prompt phase so the name-input widget
             * and the resulting high-score table can be viewed without finishing a
             * qualifying race. Two triggers:
             *   TD5RE_DEMO_NAMEENTRY=1  — frame-dump the name widget (score=1 stub).
             *   TD5RE_INJECT_POSTRACE=1 — the post-race preview harness; the result
             *     data was fabricated by td5_game_inject_demo_results, so
             *     s_post_race_score is already a realistic value (~1:00) here and the
             *     full name-entry -> table flow renders real-looking columns.
             * Inert unless one of the env vars is set. */
            {
                static int s_demo_ne_init = 0, s_demo_ne = 0;
                if (!s_demo_ne_init) { s_demo_ne_init = 1;
                    const char *e = getenv("TD5RE_DEMO_NAMEENTRY");
                    const char *p = getenv("TD5RE_INJECT_POSTRACE");
                    s_demo_ne = ((e && e[0] && e[0] != '0') || (p && p[0] && p[0] != '0')); }
                if (s_demo_ne) { qualifies = 1; if (s_post_race_score == 0) s_post_race_score = 1; }
            }

            /* [TD5RE HS-AUTO] Tracks with no legitimate high-score home never reach
             * the name prompt. Applied AFTER the dev demo override on purpose: even
             * the harness must not fabricate a record for an auto-generated track,
             * because the insert would fail and leave a typed name going nowhere. */
            if (!frontend_track_has_high_scores(s_selected_track)) {
                if (qualifies)
                    TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: high scores disabled for "
                              "track=%d (auto-generated / no record store) — skipping name entry",
                              s_selected_track);
                qualifies = 0;
                s_postrace_td6_level = 0;   /* don't render a TD6 records table either */
            }

            if (!qualifies) {
                /* Skip name entry — go straight to table insert (no name prompt) */
                s_post_race_score = 0;
                s_inner_state = 4;
                break;
            }
        }

        /* Player qualifies: prompt for name.
         * [PLAYER NAME 2026-07-02] Prefill with the Game Options PLAYER NAME
         * when set (still editable), else the legacy "PLAYER" default. The
         * original prefills NOTHING here (buffer 0x496ff8 keeps its previous
         * in-session content; only an EMPTY confirm falls back to
         * g_localComputerName, strcpy @ 0x00413F28-0x00413F46, and that global
         * is populated solely by the MP connection browser @ 0x00418DB8) — the
         * port's explicit prefill is deliberate UX, the options name playing
         * the computer-name role. */
        memset(s_post_race_name, 0, sizeof(s_post_race_name));
        /* [NAME MERGE 2026-07-21] Prefill from the single player identity — the
         * multiplayer nickname (player_name merged into net_nickname). */
        if (g_td5.ini.net_nickname[0])
            snprintf(s_post_race_name, sizeof(s_post_race_name), "%s",
                     g_td5.ini.net_nickname);
        else
            strcpy(s_post_race_name, "PLAYER");
        frontend_begin_text_input(s_post_race_name, (int)sizeof(s_post_race_name));
        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: /* Slide-in: 32 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            s_anim_tick = 0;
            s_inner_state = 2;
        }
        break;

    case 2: /* Text input active — process keys here; widget DRAWN in render path
             * (td5_frontend_render_ui_rects NAME_ENTRY dispatch). */
        frontend_handle_text_input_key();
        if (frontend_text_input_confirmed()) {
            /* [PLAYER NAME 2026-07-02] Empty-confirm fallback, mirroring the
             * original's strcpy(g_localComputerName) @ 0x00413F28: an all-
             * deleted name refills from the Game Options PLAYER NAME (or the
             * legacy "PLAYER") so an empty string never reaches the table. */
            if (!s_post_race_name[0]) {
                if (g_td5.ini.net_nickname[0])
                    snprintf(s_post_race_name, sizeof(s_post_race_name), "%s",
                             g_td5.ini.net_nickname);
                else
                    strcpy(s_post_race_name, "PLAYER");
                TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: empty confirm -> \"%s\"",
                          s_post_race_name);
            }
            frontend_play_sfx(5);
            s_inner_state = 3;
        }
        break;

    case 3: /* Slide-out of input: 32 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x10) {
            s_anim_tick = 0;
            s_inner_state = 4;
        }
        break;

    case 4: /* Insert score into table */
        /* [FIX 2026-06-07] Close the name-entry text field now that the input
         * phase (cases 1-3) is over. frontend_commit_text_input left
         * s_text_input_state = 2, and it otherwise stays non-zero until the next
         * set_screen — which suppresses the keyboard WM_KEYDOWN nav FIFO drain
         * (frontend_poll_input: `if (s_text_input_state == 0)`). With the field
         * still "open", the OK button's keyboard Enter in the table phase (case
         * 10) was flushed instead of processed, so Enter never set s_input_ready
         * and the user could not leave the screen (gamepad Enter worked because it
         * uses the un-gated edge path). Clearing it here re-enables keyboard nav
         * for cases 5-12. Harmless on the no-qualify path (already 0). */
        s_text_input_state = 0;
        /* [CONFIRMED @ 0x00413CB0 case 4] ScreenPostRaceNameEntry:
         * 1. Scan entries[0..4].score to find insert position (uVar8).
         *    - Types 0/1: find first entry where player_score <= entry.score (insert before)
         *    - Type 2:    find first entry where player_score >= entry.score (insert before)
         * 2. Shift entries[uVar8..3] down one slot (memmove-style).
         * 3. Write entry at position uVar8: name, score, car_id, avg_speed, top_speed.
         * 4. s_score_insert_pos = uVar8.
         */
        /* [TD5RE] Race-results-parity metrics for the just-raced player (slot 0):
         * COLLISIONS + AIR TIME are now stored alongside the record so the High
         * Scores table shows the same values as the race-results screen. */
        {
        /* [TD5RE HS-MP] Single-player insert highlights exactly one row; clear any
         * multi-row mask a previous multiplayer race left behind. */
        s_score_insert_mask = 0;
        /* [TD5RE HS-WIRE] Prefer the case-0 snapshot (survives a View Replay's race
         * re-init, which clears g_race_metrics); fall back to the live metrics if the
         * snapshot never ran for this flow. */
        const TD5_RaceMetrics *m0 = td5_game_get_metrics(0);
        int coll0 = (s_post_race_collisions != 0) ? (int)s_post_race_collisions
                                                  : (m0 ? m0->collisions : 0);
        int air0  = (s_post_race_air_ticks  != 0) ? (int)s_post_race_air_ticks
                                                  : (m0 ? m0->air_ticks  : 0);
        if (s_postrace_td6_level > 0 && s_post_race_score != 0) {
            /* [#2b] TD6 track: insert into the GENUINE TD6 record store (td5_save),
             * NOT a clamped TD5 NPC group — so no fake names are ever written and
             * the record persists per TD6 level. The store handles sorting +
             * qualification + persistence. The high-score overlay reads the records
             * via s_postrace_td6_level; s_score_category_index only drives the
             * nav-bar TITLE, so point it at the raced TD6 track for the right name. */
            int avg = s_post_race_avg_speed, top = s_post_race_top_speed;
            int ins_pos = td5_save_td6_record_insert(
                s_postrace_td6_level, s_postrace_td6_score_type,
                s_post_race_name, s_post_race_score,
                (int)(uint8_t)s_selected_car, avg, top, coll0, air0);
            s_score_insert_pos = ins_pos;            /* -1 if it didn't fit */
            s_score_category_index = s_selected_track;  /* nav-bar title only */
            s_anim_complete = 1;                     /* unblock the table render */
            TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: TD6 record insert '%s' score=%d "
                      "level=%d -> rank=%d", s_post_race_name, (int)s_post_race_score,
                      s_postrace_td6_level, ins_pos);
        } else if (s_post_race_score != 0) {
            /* Determine group and type — mirrors case 0 logic */
            int ins_group;
            if (s_selected_game_type == 7) {
                ins_group = 0x13;
            } else if (s_selected_game_type >= 1 && s_selected_game_type <= 6) {
                ins_group = s_selected_game_type + 0x13;
            } else {
                ins_group = s_selected_track;
            }
            /* [TD5RE HS-AUTO] Low bound only — out-of-range makes the insert helper
             * return -1 rather than overwriting authored group 25's scores. */
            if (ins_group < 0) ins_group = 0;

            /* Average and top speed.
             * Non-cup: direct from slot 0 metrics.
             * Cup: avg_speed = total / race count [CONFIRMED @ 0x00413D55-0x00413D70] */
            int avg, top;
            if (s_selected_game_type < 1 || s_selected_game_type == 7) {
                avg = s_post_race_avg_speed;
                top = s_post_race_top_speed;
            } else {
                int race_count = (s_race_within_series > 0) ? s_race_within_series : 1;
                avg = s_post_race_avg_speed / race_count;
                top = s_post_race_top_speed;
            }

            /* Sorted insert (entry + full-name/collisions/air extension) via the
             * shared helper [CONFIRMED @ 0x00413CB0 case 4]. Returns rank or -1. */
            int ins_pos = td5_save_npc_record_insert(
                ins_group, s_post_race_name, s_post_race_score,
                (int)(uint8_t)s_selected_car, avg, top, coll0, air0);
            if (ins_pos >= 0) {
                s_score_insert_pos = ins_pos;
                /* Point the shared score-overlay at the just-inserted group so the
                 * post-submit display (cases 5-12) renders the user's new entry. */
                s_score_category_index = ins_group;
                /* Unblock the overlay's `!s_anim_complete` early-return so
                 * NAME_ENTRY cases 6+ can render the high-score table. */
                s_anim_complete = 1;
                TD5_LOG_I(LOG_TAG,
                          "PostRaceNameEntry: inserted '%s' score=%d at pos=%d in group=%d",
                          s_post_race_name, (int)s_post_race_score, ins_pos, ins_group);
            } else {
                TD5_LOG_D(LOG_TAG, "PostRaceNameEntry: score=%d doesn't fit",
                          (int)s_post_race_score);
            }
        } else {
            TD5_LOG_D(LOG_TAG, "PostRaceNameEntry: case 4 skip (score=0, no qualification)");
        }
        }

        /* [#2b] TD6 tracks always render the records table (genuine records or the
         * "NO RECORDS YET" empty state), even when the player set no qualifying
         * time — so unblock the overlay and clear any stale highlight. The overlay
         * reads the records via s_postrace_td6_level; s_score_category_index only
         * drives the nav-bar title (the raced TD6 track's name). */
        if (s_postrace_td6_level > 0) {
            if (s_post_race_score == 0) s_score_insert_pos = -1;
            s_score_category_index = s_selected_track;   /* nav-bar title only */
            s_anim_complete = 1;
        }

        /* [FIX 2026-06-07] Create the table-phase buttons. The original
         * ScreenPostRaceNameEntry @0x00413BC0 case 4 creates the SAME two
         * buttons as ScreenPostRaceHighScoreTable @0x00413580 immediately after
         * inserting the score, then forces g_frontendButtonIndex =
         * g_frontendEscKeyButtonIndex = 1 [CONFIRMED @ 0x00413BC0]:
         *   CreateFrontendDisplayModeButton(NULL,         -0x208,0, 0x208,0x20, 0)  // nav bar, NO label
         *   CreateFrontendDisplayModeButton(SNK_OkButTxt, -0x130,0, 0x60, 0x20, 0)  // OK
         * The port previously created NO button in this table-display phase, so
         * the post-name-entry High Scores table rendered with no visible button
         * to leave the screen (user-reported 2026-06-07). Positions mirror the
         * resolved sentinels used by Screen_PostRaceHighScore: (115,97) 520x32
         * and (115,377) 96x32. The nav bar is a label-less empty 9-slice frame
         * (RebuildFrontendButtonSurface @0x00426120 draws NO text for a NULL
         * caption [CONFIRMED]) and this table is STATIC — unlike the Records
         * screen [23] it does NOT browse categories with L/R [CONFIRMED @
         * 0x00413BC0], so no nav-bar text/arrows are drawn (see the
         * HIGH_SCORE-gated nav-text block in the render path). Buttons survive
         * cases 5-12 (no set_screen until case 12); the list is empty here
         * (set_screen reset it on entry; text input creates no button), so the
         * nav bar lands at index 0 and OK at index 1. */
        frontend_create_button(NULL, 115, 97, 520, 32);          /* nav bar (empty frame) */
        frontend_create_button(SNK_OkButTxt, 115, 377, 96, 32);  /* OK button */
        s_selected_button = 1;   /* pre-select OK (orig forces g_frontendButtonIndex=1) */
        TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: created nav-bar + OK buttons for table phase (OK preselected)");
        s_inner_state = 5;
        break;

    case 5: case 6: /* Present, draw score table */
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 7: /* Score table slide-in: 39 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x12) {
            s_inner_state = 8;
        }
        break;

    case 8: case 9: /* Static display (2 frames) */
        s_inner_state = 10;
        break;

    case 10: /* Interactive: auto-select OK, wait for confirm */
        if (s_input_ready) {
            s_inner_state = 11;
        }
        break;

    case 11: /* Prep slide-out */
        s_anim_tick = 0;
        s_inner_state = 12;
        break;

    case 12: /* Slide-out: 16 frames */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 16) {
            /* Persist high-score table to Config.td5.
             * [CONFIRMED @ 0x413BC0 case 4]: original writes into g_npcRacerGroupTable
             * (part of the Config block serialized by WritePackedConfigTd5 @ 0x40F8D0).
             * Port's case 4 already updated the in-memory NpcGroup; we flush here so
             * the entry survives across sessions. */
            TD5_LOG_I(LOG_TAG, "PostRaceNameEntry: persisting high score to Config.td5");
            td5_save_write_config(NULL);

            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        }
        break;
    }
}

void Screen_CupFailed(void) {
    switch (s_inner_state) {
    case 0: /* Init */
        /* Only for cup types 1-6 */
        if (s_selected_game_type < 1 || s_selected_game_type > 6) {
            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
            return;
        }

        frontend_init_return_screen(TD5_SCREEN_CUP_FAILED);
        TD5_LOG_D(LOG_TAG, "CupFailed: init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* Dialog 0x198x0x70 (408x112) rendered live in
         * frontend_render_cup_failed_overlay (called from render_ui_rects).
         * Original: CreateTrackedFrontendSurface(0x198,0x70) @ g_lobbyErrorDialogSurface,
         * then DrawFrontendLocalizedStringToSurface x4 for:
         *   SNK_SorryTxt     y=0x00 ("SORRY")           [CONFIRMED Language.dll]
         *   SNK_YouFailedTxt y=0x1c ("YOU FAILED")       [CONFIRMED Language.dll]
         *   SNK_ToWinTxt     y=0x38 ("TO WIN")           [CONFIRMED Language.dll]
         *   SNK_RaceTypeText y=0x54 ([cup type name])    [CONFIRMED @ 0x4237F0]
         * [CONFIRMED @ ScreenCupFailedDialog 0x004237F0] */
        /* [FIXED 2026-06-02, decomp @0x4237F0] OK rests at (296,289) — slides via
         * MoveFrontendSpriteRect(0,(halfW-0x318)+0x20*0x18, halfH+0x31) = (296, 289). 408x112 panel @(152,97). */
        frontend_create_button(SNK_OkButTxt, 296, 289, 0x60, 0x20);
        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: case 2: case 3: /* Present (3 frames) */
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 4: /* Slide-in: 32 frames [CONFIRMED @ 0x4237F0 case 4: anim==0x20 exit] */
        s_anim_tick += s_fe_logic_ticks;
        /* Dialog slides from right (24px/frame), button from left */
        if (s_anim_tick >= 0x20) {
            s_inner_state = 5;
        }
        break;

    case 5: /* Wait for confirm */
        if (s_input_ready) {
            /* Release surfaces, go to return screen (typically main menu) */
            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        }
        break;
    }
}

void Screen_CupWon(void) {
    switch (s_inner_state) {
    case 0: /* Init */
        if (s_selected_game_type < 1 || s_selected_game_type > 6) {
            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
            return;
        }

        frontend_init_return_screen(TD5_SCREEN_CUP_WON);
        TD5_LOG_D(LOG_TAG, "CupWon: init -- deleting CupData.td5");
        frontend_delete_cup_data();

        /* Apply cup unlock progression and save to Config.td5.
         * Original AwardCupCompletionUnlocks checks companion_state_2 == 1 (player
         * finished, not DNF) before proceeding. [CONFIRMED @ 0x00421da0]
         *
         * Lifetime contract: s_cup_won_car_count / s_cup_won_track_count are
         * latched HERE in state 0 (or left at zero on DNF) and read by
         * frontend_render_cup_won_overlay during states 4-5 (slide-in + wait).
         * They persist via static-zero-init until the next Screen_CupWon
         * entry; td5_frontend_set_screen(MAIN_MENU) in state 5 leaves them
         * stale, but no other screen reads them so the staleness is inert.
         * [CONFIRMED @ 0x00423A80]: g_cupSchedule_currentCup = car count, g_cupSchedule_currentRound = track count. */
        s_cup_won_car_count   = 0;
        s_cup_won_track_count = 0;
        {
            int new_unlocks = 0;
            if (td5_game_slot_is_finished(0)) {
                new_unlocks = td5_save_apply_cup_unlocks_ex((int)s_selected_game_type,
                                                            &s_cup_won_car_count,
                                                            &s_cup_won_track_count);
            }
            TD5_LOG_I(LOG_TAG, "CupWon: game_type=%d finished=%d new_unlocks=%d cars=%d tracks=%d",
                      (int)s_selected_game_type, td5_game_slot_is_finished(0),
                      new_unlocks, s_cup_won_car_count, s_cup_won_track_count);

            /* Persist updated unlock state */
            td5_save_write_config(NULL);

            /* Refresh frontend lock tables from save system */
            td5_save_get_car_lock_table(s_car_lock_table, TD5_BASE_CAR_COUNT);
            td5_save_get_track_lock_table(s_track_lock_table, 26);
            { int td6s; for (td6s = 26; td6s <= 36; td6s++) s_track_lock_table[td6s] = 0; } /* TD6 tracks always available */
            if (td5_save_get_all_cars_unlocked()) {
                s_total_unlocked_cars = 37;
            } else {
                s_total_unlocked_cars = td5_save_get_max_unlocked_car();
                if (s_total_unlocked_cars < 21) s_total_unlocked_cars = 21;
            }
            {
                int t;
                s_total_unlocked_tracks = 20;
                for (t = 20; t < 37; t++) {
                    if (s_track_lock_table[t] == 0)
                        s_total_unlocked_tracks = t + 1;
                }
                if (td5_track_registry_slot_max() > s_total_unlocked_tracks)
                    s_total_unlocked_tracks = td5_track_registry_slot_max();  /* + custom tracks */
            }
        }

        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* Dialog 0x198×0xC4 (408×196) rendered live in frontend_render_cup_won_overlay.
         * [CONFIRMED @ 0x00423AEB/AF0]: CreateTrackedFrontendSurface(0x198, 0xC4) */
        /* [FIXED 2026-06-02, decomp @0x423A80] OK rests at (296,337) — it slides via
         * MoveFrontendSpriteRect(0,(halfW-0x318)+0x20*0x18, halfH+0x61) = (296, 337); the taller
         * 408x196 panel pushes it below the 408x112 dialogs' (296,289). Port auto-layout didn't match. */
        frontend_create_button(SNK_OkButTxt, 296, 337, 0x60, 0x20);
        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: case 2: case 3: /* Present (3 frames) */
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 4: /* Slide-in: 32 frames [CONFIRMED @ 0x00423D35: anim==0x20 exit, +1/frame] */
        s_anim_tick += s_fe_logic_ticks;
        if (s_anim_tick >= 0x20) {
            s_inner_state = 5;
        }
        break;

    case 5: /* Wait for confirm */
        if (s_input_ready) {
            td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        }
        break;
    }
}

#ifndef TD5RE_RELEASE
/* [round VE 2026-11-09] v12 rows (see td5_frontend.h) */
int frontend_ve_results_probe(int *inner_state, int *disabled_mask, char *labels, size_t cap)
{
    size_t l = 0;
    int i, mask = 0;
    if (inner_state) *inner_state = s_inner_state;
    if (labels && cap) labels[0] = 0;
    for (i = 0; i < s_button_count && i < FE_MAX_BUTTONS; i++) {
        if (s_buttons[i].disabled) mask |= 1 << i;
        if (labels && l < cap)
            l += (size_t)snprintf(labels + l, cap - l, "%s%s%s%s", i ? " / " : "", s_buttons[i].label,
                                  s_buttons[i].disabled ? "(grey)" : "", i == s_selected_button ? "*" : "");
    }
    if (disabled_mask) *disabled_mask = mask;
    return s_button_count;
}

int frontend_ve_car_locked(void)
{
    const int c = frontend_current_car_index();
    return !s_cheat_unlock_all && c >= 0 && c < 37 && s_car_lock_table[c] != 0;
}

void frontend_ve_mark_lobby_flow(void)
{
    s_mp_flow = 1;
    if (g_td5.num_human_players > s_num_human_players) s_num_human_players = g_td5.num_human_players;
    TD5_LOG_I(LOG_TAG, "v12: local-MP flow marked (humans=%d), as the lobby leaves it", s_num_human_players);
}

/* [round UE 2026-11-08] ue-hidden-rows (see td5_frontend.h). Runs from the selftest
 * verdict, off any menu: it rebuilds button sets into s_buttons, so it snapshots and
 * restores the whole button table and every selector flag it changes. */
int frontend_ue_rows_selftest(char *note, size_t cap) {
    static FE_Button sv_buttons[FE_MAX_BUTTONS];
    const int sv_count = s_button_count, sv_sel = s_selected_button;
    const int sv_gt = s_selected_game_type, sv_mpf = s_mp_flow, sv_tr = s_track_random;
    const int sv_track = s_selected_track, sv_dir = s_track_direction, sv_flow = s_flow_context;
    const int sv_rev = g_td5.reverse_direction, sv_mode = g_td5.mp_mode_config.mode;
    const int sv_auto = s_trksel_auto_btn, sv_geo = s_trksel_geo_btn, sv_dyn = s_trksel_dyn_btn;
    TD5_RaceOptsCtx c;
    int fail = 0, circ = -1, rev_track = -1, t;
    char why[160] = "";
    memcpy(sv_buttons, s_buttons, sizeof sv_buttons);

#define UE_EXPECT(cond, ...) do { if (!fail && !(cond)) { fail = 1; snprintf(why, sizeof why, __VA_ARGS__); } } while (0)
    /* 1. RACE OPTIONS rows per mode (Q2, Q4, Q5) + controls that must stay. */
    memset(&c, 0, sizeof c); c.is_mp = 1; c.mp_mode = TD5_MP_MODE_TRAFFIC_BATTLE;
    UE_EXPECT(!td5_raceopts_row_available(RO_TRAFFIC, &c), "traffic battle shows TRAFFIC");
    UE_EXPECT(!td5_raceopts_row_available(RO_POLICE, &c), "traffic battle shows POLICE");
    memset(&c, 0, sizeof c); c.game_type = 7; c.is_time_trial = 1;
    UE_EXPECT(!td5_raceopts_row_available(RO_CHECKPOINTS, &c), "time trial shows CHECKPOINT TIMERS");
    UE_EXPECT(td5_raceopts_row_available(RO_TRAFFIC, &c), "time trial lost TRAFFIC");
    memset(&c, 0, sizeof c); c.game_type = 1; c.is_cup = 1;
    UE_EXPECT(!td5_raceopts_row_available(RO_CHECKPOINTS, &c), "cup shows CHECKPOINT TIMERS");
    memset(&c, 0, sizeof c); c.game_type = 0; c.opponents = 5;
    UE_EXPECT(td5_raceopts_row_available(RO_TRAFFIC, &c) && td5_raceopts_row_available(RO_POLICE, &c) &&
              td5_raceopts_row_available(RO_CHECKPOINTS, &c), "single race lost TRAFFIC / POLICE / CP TIMERS");
    memset(&c, 0, sizeof c); c.game_type = 8; c.is_cop_chase = 1; c.opponents = 1;
    UE_EXPECT(td5_raceopts_row_available(RO_TRAFFIC, &c), "cop chase lost TRAFFIC");
    memset(&c, 0, sizeof c); c.is_mp = 1; c.mp_mode = TD5_MP_MODE_RACE;
    UE_EXPECT(td5_raceopts_row_available(RO_TRAFFIC, &c) && td5_raceopts_row_available(RO_POLICE, &c),
              "MP race lost TRAFFIC / POLICE");

    /* 2. Q6: the MP car grid's greyed MANUAL row exists only in MP drag. */
    g_td5.mp_mode_config.mode = TD5_MP_MODE_DRAG_RACE;
    UE_EXPECT(mp_carsel_drag_gear_row() == 1, "MP drag: no greyed MANUAL row");
    g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;
    UE_EXPECT(mp_carsel_drag_gear_row() == 0, "MP race shows the drag MANUAL row");

    /* 3. SELECT TRACK column: a circuit (LAPS shown) and a reversible track. */
    for (t = 0; t < 26 && (circ < 0 || rev_track < 0); t++) {
        if (t == 19 || frontend_track_excluded_from_selector(t)) continue;
        if (circ < 0 && td5_asset_track_is_circuit(t)) circ = t;
        if (rev_track < 0 && td5_asset_track_has_reverse(t) && !td5_asset_track_is_circuit(t)) rev_track = t;
    }
    UE_EXPECT(circ >= 0 && rev_track >= 0, "no circuit (%d) / reversible track (%d) found", circ, rev_track);
    s_mp_flow = 0; s_flow_context = 0;
    if (!fail) {
        /* [round VA] time trial shows LAPS on a circuit (round UE's Q3 hid it), hides it point to point. */
        s_selected_game_type = 7; s_track_random = 0; s_selected_track = circ;
        trksel_build_main_buttons();
        UE_EXPECT(!s_buttons[2].hidden, "time trial: LAPS hidden on circuit %d", circ);
        s_selected_track = rev_track;
        trksel_build_main_buttons();
        UE_EXPECT(s_buttons[2].hidden, "time trial: LAPS shown on point-to-point %d", rev_track);
        s_selected_track = circ;
        s_selected_game_type = 0;
        trksel_build_main_buttons();
        UE_EXPECT(!s_buttons[2].hidden, "single race: LAPS hidden on circuit %d", circ);
        /* RANDOM: DIRECTION hides, LAPS takes its row (no gap). */
        s_track_random = 1;
        trksel_build_main_buttons();
        UE_EXPECT(s_buttons[1].hidden && !s_buttons[2].hidden && s_buttons[2].y == TRKSEL_ROW_Y0 + TRKSEL_ROW_DY,
                  "select track RANDOM: dir hidden %d, laps hidden %d at y %d (want %d)", s_buttons[1].hidden,
                  s_buttons[2].hidden, s_buttons[2].y, TRKSEL_ROW_Y0 + TRKSEL_ROW_DY);
        /* time trial + RANDOM: same as single race since round VA (DIRECTION hides, LAPS takes its row). */
        s_selected_game_type = 7;
        trksel_build_main_buttons();
        UE_EXPECT(s_buttons[1].hidden && !s_buttons[2].hidden && s_buttons[2].y == TRKSEL_ROW_Y0 + TRKSEL_ROW_DY,
                  "time trial RANDOM: dir shown %d, laps hidden %d at y %d", !s_buttons[1].hidden,
                  s_buttons[2].hidden, s_buttons[2].y);
        /* back on a reversible track the rows return to their own slots */
        s_selected_game_type = 0; s_track_random = 0; s_selected_track = rev_track;
        trksel_build_main_buttons();
        UE_EXPECT(!s_buttons[1].hidden && s_buttons[1].y == TRKSEL_ROW_Y0 + TRKSEL_ROW_DY,
                  "select track %d: DIRECTION hidden %d y %d", rev_track, s_buttons[1].hidden, s_buttons[1].y);
    }

    /* 4. QUICK RACE column (same geometry as its case 0): RANDOM closes the
     * DIRECTION slot, LAPS takes row 2. */
    if (!fail) {
        int i;
        frontend_reset_buttons();
        for (i = 0; i <= QR_BTN_LAPS; i++) {
            static const int row[] = { 0, 1, 2, 3, 3, 4 };
            frontend_create_button("", QR_COL_X, QR_ROW_Y(row[i]), QR_BTN_W, 32);
        }
        s_buttons[QR_BTN_PLAYERS].hidden = s_buttons[QR_BTN_OPPONENTS].hidden = 1;
        s_track_random = 1; s_selected_track = circ;
        frontend_update_direction_button_visibility(QR_BTN_DIRECTION, 0);
        frontend_update_laps_button_visibility(QR_BTN_LAPS);
        frontend_random_track_rows(QR_BTN_DIRECTION, QR_BTN_LAPS);
        UE_EXPECT(s_buttons[QR_BTN_DIRECTION].hidden && !s_buttons[QR_BTN_LAPS].hidden &&
                  s_buttons[QR_BTN_LAPS].y == QR_ROW_Y(2),
                  "quick race RANDOM: dir hidden %d, laps hidden %d at y %d (want %d)",
                  s_buttons[QR_BTN_DIRECTION].hidden, s_buttons[QR_BTN_LAPS].hidden,
                  s_buttons[QR_BTN_LAPS].y, QR_ROW_Y(2));
        s_track_random = 0; s_selected_track = rev_track;
        frontend_update_direction_button_visibility(QR_BTN_DIRECTION, 0);
        frontend_update_laps_button_visibility(QR_BTN_LAPS);
        frontend_random_track_rows(QR_BTN_DIRECTION, QR_BTN_LAPS);
        UE_EXPECT(!s_buttons[QR_BTN_DIRECTION].hidden && s_buttons[QR_BTN_DIRECTION].y == QR_ROW_Y(2),
                  "quick race track %d: DIRECTION hidden %d y %d", rev_track,
                  s_buttons[QR_BTN_DIRECTION].hidden, s_buttons[QR_BTN_DIRECTION].y);
    }
#undef UE_EXPECT

    memcpy(s_buttons, sv_buttons, sizeof sv_buttons);
    s_button_count = sv_count; s_selected_button = sv_sel;
    s_selected_game_type = sv_gt; s_mp_flow = sv_mpf; s_track_random = sv_tr;
    s_selected_track = sv_track; s_track_direction = sv_dir; s_flow_context = sv_flow;
    g_td5.reverse_direction = sv_rev; g_td5.mp_mode_config.mode = sv_mode;
    s_trksel_auto_btn = sv_auto; s_trksel_geo_btn = sv_geo; s_trksel_dyn_btn = sv_dyn;
    snprintf(note, cap, "%s", fail ? why
             : "TB no TRAFFIC/POLICE, TT LAPS on circuits only + no CP, cup no CP, MP drag MANUAL greyed, no gap on RANDOM");
    return fail;
}
#endif
