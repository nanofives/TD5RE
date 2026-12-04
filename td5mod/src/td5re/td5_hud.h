/**
 * td5_hud.h -- Race HUD, minimap, text rendering, pause menu overlay
 *
 * Original functions:
 *   0x4377B0  InitializeRaceOverlayResources
 *   0x437BA0  InitializeRaceHudLayout
 *   0x4388A0  RenderRaceHudOverlays (master per-frame)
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

#ifndef TD5_HUD_H
#define TD5_HUD_H

#include "td5_types.h"
#include <stdarg.h>

/* ========================================================================
 * HUD visibility bitmask flags
 * ======================================================================== */

#define TD5_HUD_POSITION_LABEL   0x001   /* bit 0:  Race position "1ST".."6TH" */
#define TD5_HUD_LAP_TIMERS       0x002   /* bit 1:  Per-racer lap timers */
#define TD5_HUD_SPEEDOMETER      0x004   /* bit 2:  Analog speedometer + digits */
#define TD5_HUD_RESERVED_3       0x008   /* bit 3:  Reserved (always set) */
#define TD5_HUD_UTURN_WARNING    0x010   /* bit 4:  U-turn warning icon */
#define TD5_HUD_RESERVED_5       0x020   /* bit 5:  Reserved (always set) */
#define TD5_HUD_METRIC_DIGITS    0x040   /* bit 6:  Metric digit readout */
#define TD5_HUD_TOTAL_TIMER      0x080   /* bit 7:  Total race timer "%s %d" */
#define TD5_HUD_LAP_COUNTER      0x100   /* bit 8:  Lap/checkpoint counter */
#define TD5_HUD_CIRCUIT_LAPS     0x200   /* bit 9:  Circuit lap count */
#define TD5_HUD_REPLAY_BANNER    0x80000000u /* bit 31: "REPLAY" banner */

/* ========================================================================
 * HUD Metric display modes
 * ======================================================================== */

#define TD5_METRIC_FINISH_TIMER  0
#define TD5_METRIC_FPS           1
#define TD5_METRIC_ODOMETER      2
#define TD5_METRIC_BYTE_METRIC   3

/* ========================================================================
 * Constants
 * ======================================================================== */

#define TD5_HUD_VIRTUAL_WIDTH    640
#define TD5_HUD_VIRTUAL_HEIGHT   480

#define TD5_HUD_MAX_VIEWS        2
#define TD5_HUD_VIEW_STRIDE      0x1148  /* bytes per view HUD primitive storage */

/* Increased 256→512 (2026-05-21): debug overlay flickers when speedometer
 * text + race UI text + debug lines together exceed 256 glyphs in one frame,
 * causing the late-queued WHEELS/SURF/SLIP/SPAN debug lines to be dropped
 * by td5_hud_queue_text's overflow guard at td5_hud.c:1051. 512 gives the
 * debug overlay room to coexist with full HUD without re-budgeting per-line
 * widths. Trace runs with DebugOverlay=0 are unaffected (and unchanged). */
#define TD5_HUD_MAX_TEXT_GLYPHS  512
#define TD5_HUD_GLYPH_QUAD_SIZE  0xB8    /* bytes per glyph quad */
#define TD5_HUD_TEXT_BUF_SIZE    0x17000 /* 512 * 0xB8 */
#define TD5_HUD_GLYPH_TABLE_SIZE 0x404   /* 64 glyphs * 16 bytes + 4 bytes tex page */
/* The texture-page slot sits at BYTE offset 0x400, right after the 64 glyph
 * records, and is 4 bytes wide -- the original's `glyph_table_ptr[0x100]` on a
 * 4-byte-pointer build. Index it by BYTE offset (hud_glyph_table_set_page /
 * hud_glyph_table_get_page in td5_hud.c): `((void **)table)[0x100]` is byte 0x800
 * on x86_64, which is 0x404 bytes past the end of this block. */
#define TD5_HUD_GLYPH_TEXPAGE_OFS 0x400
/* Only font 0 has a table (the original allocated one per race too). */
#define TD5_HUD_FONT_TABLES       1

#define TD5_HUD_FONT_GRID_COLS   16
#define TD5_HUD_FONT_GRID_ROWS   4
#define TD5_HUD_FONT_GLYPH_COUNT 64

#define TD5_HUD_MINIMAP_BUF_SIZE 0x5C00

#define TD5_HUD_PAUSE_MAX_PAGES  8
#define TD5_HUD_PAUSE_MAX_QUADS  256

/* ========================================================================
 * Sprite quad template (0xB8 bytes, matches original layout)
 * ======================================================================== */

typedef struct TD5_SpriteQuad {
    uint8_t  data[0xB8];
} TD5_SpriteQuad;

/* ========================================================================
 * Atlas entry (returned by archive lookup)
 * ======================================================================== */

typedef struct TD5_AtlasEntry {
    int32_t  atlas_x;       /* +0x2C: atlas X origin */
    int32_t  atlas_y;       /* +0x30: atlas Y origin */
    int32_t  width;         /* +0x34: atlas width */
    int32_t  height;        /* +0x38: atlas height */
    int32_t  texture_page;  /* +0x3C: texture page index */
} TD5_AtlasEntry;

/* ========================================================================
 * Per-font glyph record
 * ======================================================================== */

typedef struct TD5_GlyphRecord {
    float atlas_u;
    float atlas_v;
    float width;
    float height;
} TD5_GlyphRecord;

/* ========================================================================
 * Per-view HUD scale / layout
 * ======================================================================== */

typedef struct TD5_HudViewLayout {
    float scale_x;          /* [0] renderWidth / 640 */
    float scale_y;          /* [1] renderHeight / 480 */
    float center_x;         /* [2] viewport horizontal center */
    float center_y;         /* [3] viewport vertical center */
    float vp_left;          /* [4] viewport left edge */
    float vp_top;           /* [5] viewport top edge */
    float vp_right;         /* [6] viewport right edge */
    float vp_bottom;        /* [7] viewport bottom edge */
    float half_width;       /* [8] (vp_right + vp_left) / 2 */
    float half_height;      /* [9] (vp_bottom + vp_top) / 2 */
    float vp_int_left;      /* [10] integer left */
    float vp_int_top;       /* [11] integer top */
    float vp_int_right;     /* [12] integer right */
    float vp_int_bottom;    /* [13] integer bottom */
} TD5_HudViewLayout;

/* ========================================================================
 * Minimap state
 * ======================================================================== */

typedef struct TD5_MinimapState {
    float  map_x;
    float  map_y;
    float  map_width;
    float  map_height;
    float  world_scale_x;
    float  world_scale_y;
    float  dot_size;
    int    segment_count;
    int    branch_count;
    /* Route segment ranges */
    int16_t seg_start[32];  /* route segment start span */
    int16_t seg_end[32];    /* route segment end span */
    int16_t seg_branch[32]; /* branch link (-1 = none) */
} TD5_MinimapState;

/* ========================================================================
 * Module lifecycle
 * ======================================================================== */

int  td5_hud_init(void);
void td5_hud_shutdown(void);
void td5_hud_render(void);

/* --- Initialization chain --- */
void td5_hud_init_overlay_resources(int race_mode, int string_table_offset);
void td5_hud_init_layout(void);
void td5_hud_init_minimap_layout(void);
void td5_hud_init_pause_menu(int page_index);
void td5_hud_init_font_atlas(void);

/* --- Radial pulse state accessors (orig [0x004B0FA0] g_hudRadialPulsePhase) ---
 * [DA-T5 audit 2026-05-22] td5_render_radial_pulse uses these to read/update
 * the HUD-side phase counter without exposing the static. */
float td5_hud_radial_pulse_get(void);
void  td5_hud_radial_pulse_set(float value);

/* Resets phase to 0 so the next render triggers a fresh pulse animation.
 * Mirrors orig ResetHudRadialPulseOverlay @ 0x0043a210 (Tier 4 port). */
void  td5_hud_reset_radial_pulse(void);

/* --- Per-frame rendering --- */
void td5_hud_render_overlays(float dt);
int  td5_hud_build_metric_digits(void);
void td5_hud_draw_status_text(int player_slot, int view_index);
/* [round H HH] pane geometry for other modules' per-pane overlays (td5_police_draw_hud) */
int  td5_hud_pane_count(void);
int  td5_hud_pane_rect(int v, float *x0, float *y0, float *w, float *h);
void td5_hud_render_minimap(int view_index);
/* [roam HB] one UTF-8 line in the HUD face (baseline y, cap height px); draw=0 only measures. Returns the width. */
float td5_hud_utf8_line(float x, float baseline, float cap, const char *s, uint32_t color, int draw);
/* [roam F5-A] untextured pre-transformed screen triangles in ONE draw (the route map / minimap batcher) */
struct TD5_D3DVertex;
void td5_hud_prim_tris(const struct TD5_D3DVertex *v, int nv, const uint16_t *idx, int ni);
/* [round TB item 4] police marks the race minimap drew since the last reset: [0] pursuing, red phase, [1] pursuing,
 * blue phase, [2] patrol / roadblock (dark blue). Read by the t4-minimap-cops self-test row. */
void td5_hud_police_marks(long out[3]);
void td5_hud_police_marks_reset(void);
void td5_hud_draw_pause_overlay(void);
/* [S27] Per-viewport "controller disconnected — reconnect" modal. No-op unless a
 * required player's controller is currently missing. */
void td5_hud_draw_disconnect_overlays(void);
void td5_hud_draw_net_pause_overlay(void);
/* [round F FA] Net race: a lockstep round has waited past TD5RE_NET_WAIT_SHOW_MS
 * -> "WAITING FOR <name>" + "ESC TO LEAVE"; a slot dropped from the race -> a
 * short "<name> LEFT THE RACE" line. No-op outside net races. */
void td5_hud_draw_net_wait_overlay(void);
/* [round F FA item 3] Net race positions list (names + car colours). */
void td5_hud_draw_net_standings(void);
/* [PAUSED-BY INDICATOR 2026-08-05] "PLAYER N PAUSED" label above the shared
 * split-screen pause panel. No-op outside local >1-human pause. PORT-ONLY. */
void td5_hud_draw_pause_paused_by(void);
/* [END RACE NOW 2026-06-30] Pause-menu force-finish confirmation modal. No-op
 * unless td5_game has armed the prompt (any player selecting END RACE NOW). */
void td5_hud_draw_endrace_confirm(void);
/* [PAUSE CONFIRM 2026-07-02] Pause-menu RESTART RACE / QUIT TO MENU / EXIT
 * GAME confirmation modal (local split-screen MP only). No-op unless td5_game
 * has armed one of the three prompts. */
void td5_hud_draw_pause_action_confirm(void);
/* [PORT 2026-06-08] Per-viewport player identity: coloured frame + name plate
 * under the car. Set by the multiplayer frontend at race start. */
void td5_hud_draw_player_id_overlays(void);
void td5_hud_set_player_identity(int slot, const char *name, uint32_t rgb);
/* [TUTORIAL NAMES 2026-10-01] Read-only accessor for the name above. Returns NULL
 * when that racer slot has no identity set, so the caller can fall back. */
const char *td5_hud_get_player_identity_name(int slot);
/* [TRAFFIC BATTLE 2026-06-28] Per-viewport "WRECKS N" indicator. No-op outside
 * the Traffic Destruction battle mode. */
void td5_hud_draw_battle_wrecks(void);
/* [CAR BROKE DOWN 2026-07-10] Centred "CAR BROKE DOWN / PRESS <key> TO CONTINUE"
 * prompt on any human pane whose car is knocked out. No-op otherwise. */
void td5_hud_draw_brokedown_prompt(void);
/* [LANE ASSIST] Per-viewport "LANE ASSIST" on/off indicator (+ steering arrow).
 * No-op unless the optional aid is enabled for the pane's player. */
void td5_hud_draw_laneassist_indicator(void);
/* [CAR DAMAGE 2026-06-29] Per-viewport car-health bar, drawn in the FULL-SCREEN
 * HUD overlay pass (must run after the per-viewport viewport+clip reset). No-op
 * when the DAMAGE BAR toggle is off. Replaces the old per-pane status-text draw
 * that was clipped to one viewport and invisible in split-screen. */
void td5_hud_draw_damage_bars(void);

void td5_hud_clear_player_identities(void);
void td5_hud_update_pause_overlay(int cursor, float view_dist_frac, float music_frac, float sfx_frac);
void td5_hud_draw_race_fade(float progress, int direction);

/* --- State control --- */
void td5_hud_set_indicator_state(int view_index, int value);

/* [REMOVED 2026-06-05] td5_hud_set_td6_checkpoint_flash — the on-screen
 * "CHECKPOINT n/N" indicator was removed per user request. */

/* Finishing-position center-screen digit (race-end victory overlay).
 * position is 1-based (1 = 1st). See td5_hud.c. */
void td5_hud_draw_finish_position(int position);
unsigned td5_hud_finish_position_draws(void);   /* [round VC] monotonic draw count (tests) */

/* --- Wanted-mode damage indicator overlay (cop chase) ---
 *
 * Port of UpdateWantedDamageIndicator @ 0x0043d4e0 (420B). Called once per
 * actor slot in the render path (mirrors orig RenderRaceActorForView site
 * @ 0x0040c7a4). Emits two translucent quads:
 *   1. outer frame (fixed size, fully opaque white)
 *   2. inner damage bar (height scales with remaining
 *      gWantedDamageStateTable[slot] in [0, 0x1000]).
 *
 * Anchored at model-space (0,120,0) projected through the current render
 * transform — billboard floats above the cop's roof. No-op outside wanted
 * mode and when the slot does not match the active HUD-overlay index. */
void td5_hud_update_wanted_damage_indicator(int actor_slot);

/* --- Text pipeline --- */
void td5_hud_queue_text(int font_index, int x, int y, int centered,
                         const char *fmt, ...);
void td5_hud_flush_text(void);

/* [PENDING TO TEST 2026-06-25] In-race overlay: right-justified list of features
 * still awaiting manual testing, drawn in the SAME font/size as the debug-stats
 * overlay (no background). Self-skips unless toggled on (F11 / the menu). */
void td5_hud_draw_pending_overlay(void);

/* --- HUD-owned globals (defined in td5_hud.c) --- */
/* Pause-menu font glyph widths — extracted from original binary at 0x4660C8 */
extern const int8_t g_pause_glyph_widths[256];

/* Cop-chase wanted-message banner state (owned by td5_hud.c). td5_ai.c's
 * wanted-mode logic arms these to flash HUD messages on chase events. */
extern int g_wanted_msg_timer;
extern int g_wanted_msg_index;

#endif /* TD5_HUD_H */
