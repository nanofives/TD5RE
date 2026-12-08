/*
 * td5_fe_menu.c -- frontend screens: boot flow + main menu + options.
 *
 * Split out of td5_frontend.c (2026-06). Handlers: LocalizationInit[0],
 * AttractModeDemo[2] (UiGuide[1] is in td5_fe_devscreens.c; 3/4 + 13 retired),
 * MainMenu[5], RaceTypeCategory[6], OptionsHub[12] (GameOptions[13] retired
 * 2026-07-21 -> RACE OPTIONS), ControlOptions[14], SoundOptions[15], DisplayOptions[16],
 * TwoPlayerOptions[17], ControllerBinding[18], MusicTestExtras[19],
 * ExtrasGallery[22], StartupInit[28]. Shared frontend state comes from
 * td5_frontend_internal.h; original binary addresses are noted per screen.
 */

#include "td5_frontend.h"
#include "td5_math_util.h"
#include "td5_asset.h"
#include "td5_game.h"
#include "td5_input.h"
#include "td5_net.h"
#include "td5_platform.h"
#include "td5_render.h"
#include "td5_save.h"
#include "td5_sound.h"
#include "td5_hud.h"
#include "td5_track_registry.h"  /* custom-track registry: selector bound */
#include "td5re.h"
#include "td5_snk_strings.h"
#include "td5_credits.h"
#include "td5_vectorui.h"
#include "td5_font.h"
#include "td5_i18n.h"   /* [I18N] TR() + language switch (Screen_LanguageOptions) */
#include "td5_rt.h"     /* [RT] LIGHTING QUALITY row: available/set_quality */
#include "td5_light.h"  /* [GFXOPT] CAR LIGHTS row: td5_light_set_car_lights */
#include "td5_light2.h" /* [LOW-END PERF] PERFORMANCE rows: sun-shadow/SSR/wet setters */
#include "td5_rt_bench.h" /* [round F FC item 4] AUTO-SELECT measures the LIGHTING tier */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "../../ddraw_wrapper/src/shaders/ps_msdf_bytes.h"       /* g_ps_msdf bytecode */
#include "../../ddraw_wrapper/src/shaders/ps_roundrect_bytes.h"  /* g_ps_roundrect bytecode */
#include "../../ddraw_wrapper/src/shaders/ps_arrow_bytes.h"       /* g_ps_arrow bytecode */
#include "../../ddraw_wrapper/src/shaders/ps_cursor_bytes.h"      /* g_ps_cursor bytecode */
#include "../../ddraw_wrapper/src/shaders/ps_gauge_bytes.h"       /* g_ps_gauge bytecode */
/* [SM5 GAME SHADERS 2026-09-29] The D3D12 backend is fed the SM 5.0 build of
 * these shaders (g_*_50, same HLSL, compile_shaders.bat). The ps_4_0 arrays were
 * the retired D3D11 backend's; D3D12 had to convert them DXBC->DXIL in
 * dxilconv.dll, which crashed (+0xB20DA, main thread) on a cold shader cache --
 * crash.log pso_in_flight named ps=13 = the ps_4_0 FX decal (FNV 887F0C15).
 * TD5RE_SHADER_SM4=1 restores the ps_4_0 arrays for A/B. */
#include "../../ddraw_wrapper/src/shaders/ps_msdf_bytes_50.h"
#include "../../ddraw_wrapper/src/shaders/ps_roundrect_bytes_50.h"
#include "../../ddraw_wrapper/src/shaders/ps_arrow_bytes_50.h"
#include "../../ddraw_wrapper/src/shaders/ps_cursor_bytes_50.h"
#include "../../ddraw_wrapper/src/shaders/ps_gauge_bytes_50.h"
#include "../../ddraw_wrapper/src/shaders/ps_msdf_bytes_60.h"      /* [DXIL 2026-09-29] */
#include "../../ddraw_wrapper/src/shaders/ps_roundrect_bytes_60.h"
#include "../../ddraw_wrapper/src/shaders/ps_arrow_bytes_60.h"
#include "../../ddraw_wrapper/src/shaders/ps_cursor_bytes_60.h"
#include "../../ddraw_wrapper/src/shaders/ps_gauge_bytes_60.h"
#include "td5_config.h"   /* td5_env_int */
/* The backend's shader set decides: DXIL (default) needs the _60 build, since
 * a PSO must not mix DXBC and DXIL stages. */
#define FE_PS(n) (Backend_ShaderDXIL() ? (const void *)g_##n##_60 :                   s_fe_sm4 ? (const void *)g_##n : (const void *)g_##n##_50)
#define FE_PS_LEN(n) (Backend_ShaderDXIL() ? sizeof(g_##n##_60) :                       s_fe_sm4 ? sizeof(g_##n) : sizeof(g_##n##_50))

#define LOG_TAG "frontend"
#include "td5_color.h"
#include "td5_frontend_internal.h"


/* ---- file-local forward declarations (definitions in source order) ---- */
static int frontend_create_preview_button(const char *label, int x, int y, int w, int h);
static void frontend_release_button(int handle);
static void frontend_cd_play(int track);
static void frontend_init_fade(int color);
static int frontend_render_fade(void);
static void frontend_set_button_label(int idx, const char *text);
static void frontend_refresh_display_option_labels(void);
static int frontend_load_continue_cup_data(void);
static int frontend_validate_cup_checksum(void);
static void frontend_load_bg_gallery(void);
static void frontend_music_test_update_track_label(void);
static void frontend_music_test_update_now_playing(int idx);
static float frontend_credits_total_height(void);
static void ctrl_opts_refresh_devices(void);
static void ctrl_opts_cycle_device(int delta);
static void mp_build_buttons(void);
static int ctrl_bind_row_count(void);
static const char *ctrl_bind_row_label(int row);
static void ctrl_begin_capture(void);
static void ctrl_capture_advance(void);
/* -----------------------------------------------------------------------
 * Screen [19] MusicTestExtras — state shared between state machine + render
 * ----------------------------------------------------------------------- */
static int s_music_test_track_idx;      /* 0..11; mirrors g_selectedCdTrackIndex @ 0x465e14 */

/* Band names and song titles for tracks 0..11.
 * [CONFIRMED @ Ghidra 0x418460]: PTR_s_GRAVITY_KILLS_00465e1c (band) and
 * PTR_s_FALLING_00465e58 (title) pointer tables, decoded from binary data. */
static const char * const k_music_test_band[12] = {
    "GRAVITY KILLS", "KMFDM",        "PITCHSHIFTER", "PITCHSHIFTER",
    "JUNKIE XL",     "FEAR FACTORY", "FEAR FACTORY", "GRAVITY KILLS",
    "KMFDM",         "PITCHSHIFTER", "PITCHSHIFTER", "PITCHSHIFTER"
};

static const char * const k_music_test_title[12] = {
    "FALLING",           "ANARCHY",     "GENIUS",            "WYSIWYG",
    "DEF BEAT",          "21ST CENTURY","GENETIC BLUEPRINT",  "FALLING (DUB)",
    "MEGALOMANIAC (DUB)","GENIUS (DUB)","MICROWAVED (DUB)",   "WYSIWYG (DUB)"
};

static int  s_mp_btn_ok        = -1;

/* Main-menu EXIT confirm dialog: button-pool indices of the YES / NO! buttons,
 * recorded when the dialog is built (state 5) so the handler (state 6) dispatches
 * by index instead of by label text — the SNK labels are "YES"/"NO!", which never
 * matched the old strcmp(..,"Yes")/strcmp(..,"No") so EXIT did nothing. */
static int  s_exit_confirm_yes_idx = -1;

static int  s_exit_confirm_no_idx  = -1;

/* [CHUNK 5] True while the main-menu EXIT YES/NO confirm dialog is up. Read by
 * frontend_nav_vertical (td5_frontend.c) to make the confirm MODAL — vertical
 * focus moves are suppressed so focus can't escape to the menu column. */
int frontend_exit_confirm_active(void)
{
    return s_exit_confirm_yes_idx >= 0;
}

/*
 * Fade overlay color (RGB only, alpha is driven by s_fade_progress).
 * [CONFIRMED @ 0x411750 InitFrontendFadeColor]: original stores
 *   g_frontendFadeChannelR = param_1 >> 3 & 0x1f1f1f  (packed B/G/R channel levels)
 * We store the raw ARGB word and extract RGB in the renderer.
 */
static uint32_t s_fade_color;        /* packed 0x00RRGGBB from caller */

static int  s_split_screen_surface = 0;     /* SplitScreen.tga (Two Player layout preview)    */

static int      s_ctrl_opts_max_players = 1;

/* [PORT ENHANCEMENT 2026-06] "REMAP ALL" sequential mode: capture every action
 * one by one (the original's sequential flow, re-added as an option). */
static int      s_ctrl_remap_all     = 0;

/* [PORT ENHANCEMENT 2026-06] keyboard state snapshot at capture-begin, so a key
 * already held when remap starts (e.g. the Enter that confirmed the row) is
 * ignored — only a fresh rising-edge press is accepted. */
static uint8_t  s_ctrl_capture_kb_snapshot[256];

static int frontend_create_preview_button(const char *label, int x, int y, int w, int h) {
    int idx = frontend_create_button(label, x, y, w, h);
    if (idx >= 0) s_buttons[idx].disabled = 1;
    return idx;
}

static void frontend_release_button(int handle) {
    if (handle >= 0 && handle < FE_MAX_BUTTONS)
        s_buttons[handle].active = 0;
}

static void frontend_cd_play(int track) {
    /* Music Test jukebox. Route through the music seam (td5_sound_cd_play ->
     * td5_music_play) so a registered third-party backend also drives the
     * jukebox; default backend keeps the legacy CDPlay(idx + 2) behavior. */
    td5_sound_cd_play(track + 2);
}

static void frontend_init_fade(int color) {
    s_fade_active = 1;
    s_fade_progress = 0;
    s_fade_direction = 1;
    /*
     * [CONFIRMED @ 0x411750 InitFrontendFadeColor]: color is a packed ARGB/RGB
     * word whose B/G/R channels are stored as luma multipliers after >> 3 & 0x1f.
     * Port: store raw 0x00RRGGBB for use in frontend_render_fade.
     */
    s_fade_color = (uint32_t)color & 0x00FFFFFFu;
}

static int frontend_render_fade(void) {
    if (!s_fade_active) return 1;
    s_fade_progress += 16 * s_fe_logic_ticks;
    if (s_fade_progress >= 256) {
        s_fade_active = 0;
        return 1;
    }
    /* Draw semi-transparent black overlay */
    if (s_draw_queue_count < FE_MAX_DRAW_CMDS) {
        int screen_w = 0, screen_h = 0;
        td5_plat_get_render_size(&screen_w, &screen_h);
        uint32_t alpha = (uint32_t)(s_fade_progress < 256 ? s_fade_progress : 255);
        FE_DrawCmd *cmd = &s_draw_queue[s_draw_queue_count++];
        cmd->type = FE_CMD_RECT;
        cmd->x = 0; cmd->y = 0; cmd->w = screen_w; cmd->h = screen_h;
        /* Use s_fade_color (set by frontend_init_fade) for the overlay RGB.
         * Alpha is driven by fade progress [CONFIRMED @ 0x411750 / 0x411780]. */
        cmd->color = (alpha << 24) | (s_fade_color & 0x00FFFFFFu);
        cmd->tex_page = -1;
    }
    return 0;
}

static void frontend_set_button_label(int idx, const char *text) {
    if (idx < 0 || idx >= s_button_count) return;
    strncpy(s_buttons[idx].label, text, sizeof(s_buttons[idx].label) - 1);
    s_buttons[idx].label[sizeof(s_buttons[idx].label) - 1] = '\0';
}

/* [S01 Display options 2026-06-04] 6 option rows + OK (Resolution row removed —
 * the window is freely resizable). Row order:
 *   0 Display Mode  1 VSync  2 Fogging
 *   3 Speed Readout 4 Show FPS  5 Camera Damping  6 OK */
static void frontend_refresh_display_option_labels(void) {
    frontend_set_button_label(0, "Display Mode");
    frontend_set_button_label(1, "VSync");
    frontend_set_button_label(2, "Fogging");
    frontend_set_button_label(3, "Speed Readout");
    frontend_set_button_label(4, "Show FPS");
    frontend_set_button_label(5, "Camera Damping");
    /* [round UA 2026-11-08] LIGHTING OPTIONS moved under PERFORMANCE (Mariano:
     * "put lighting options under performance"): row 6 is the PERFORMANCE nav
     * row again and OK is row 7. [RUN1 2026-09-26] keep this list in step with
     * the buttons created in Screen_DisplayOptions, or a nav row reads "OK". */
    frontend_set_button_label(6, "PERFORMANCE");
    frontend_set_button_label(7, "OK");
}

/* Load continue cup data: read + decrypt + restore game state. */
static int frontend_load_continue_cup_data(void) {
    int ok = td5_save_load_cup_data(NULL);
    if (ok) {
        int restored_race = 0;
        int game_type = td5_save_sync_cup_to_game(&restored_race);
        s_selected_game_type = game_type;
        s_race_within_series = restored_race;
        TD5_LOG_I(LOG_TAG, "LoadContinueCupData: type=%d race=%d", game_type, restored_race);
    } else {
        TD5_LOG_W(LOG_TAG, "LoadContinueCupData: failed");
    }
    return ok;
}

/* Validate CupData.td5 checksum without restoring state. */
static int frontend_validate_cup_checksum(void) {
    return td5_save_is_cup_valid(NULL);
}

/* [DEVICE-LOST 2026-07-20] The VectorUI procedural shaders + their constant
 * buffers are frontend-module statics, NOT part of the wrapper's
 * Backend_InitDeviceResources, so a device-lost recovery (Backend_RecreateDevice
 * bumps g_backend.device_generation) does not rebuild them. Left stale, the
 * cached pointers belong to the freed device and bind as no-ops — selector
 * arrows / round-rect buttons then draw as blank white quads (the default
 * textured shader sampling the white page). Rebuild them whenever the device
 * generation changes. Called from td5_frontend_init_resources (initial build)
 * AND every frontend UI frame (td5_frontend_render_ui_rects), so a TDR while the
 * menu is on screen self-heals on the next frame. Idempotent: a no-op once the
 * shaders exist for the current generation. */
void frontend_ensure_vui_shaders(void) {
    static unsigned s_fe_vui_gen = 0;   /* device generation the shaders were built for (0 = none yet) */

    if (!g_td5.ini.vector_ui || !Backend_HasDevice()) return;

    static int s_fe_sm4 = -1;
    if (s_fe_sm4 < 0) s_fe_sm4 = td5_env_int("TD5RE_SHADER_SM4", 0, 0, 1);

    if (s_fe_vui_gen != g_backend.device_generation) {
        int had = (s_ps_msdf || s_ps_roundrect || s_ps_arrow || s_ps_cursor ||
                   s_ps_gauge || s_rr_cb || s_gauge_cb);
        /* Releasing a dead device's child objects is CPU-side only (drops the
         * process refcount); it never touches the GPU. */
        Backend_ReleasePixelShader(s_ps_msdf);      s_ps_msdf = NULL;
        Backend_ReleasePixelShader(s_ps_roundrect); s_ps_roundrect = NULL;
        Backend_ReleasePixelShader(s_ps_arrow);     s_ps_arrow = NULL;
        Backend_ReleasePixelShader(s_ps_cursor);    s_ps_cursor = NULL;
        Backend_ReleasePixelShader(s_ps_gauge);     s_ps_gauge = NULL;
        Backend_ReleaseConstBuffer(s_rr_cb);        s_rr_cb = NULL;
        Backend_ReleaseConstBuffer(s_gauge_cb);     s_gauge_cb = NULL;
        s_fe_vui_gen = g_backend.device_generation;
        if (had)
            TD5_LOG_I(LOG_TAG, "VectorUI shaders: rebuilding for device generation %u",
                      g_backend.device_generation);
    }

    /* ---- MSDF text pixel shader (shared by HUD/pause/SmallText SDF atlases) ---- */
    if (!s_ps_msdf) {
        s_ps_msdf = Backend_CreatePixelShader(FE_PS(ps_msdf), FE_PS_LEN(ps_msdf));
        if (!s_ps_msdf)
            TD5_LOG_W(LOG_TAG, "MSDF pixel shader create failed");
    }

    /* ---- Procedural rounded-rect button shader + constant buffer ---- */
    if (!s_ps_roundrect) {
        s_ps_roundrect = Backend_CreatePixelShader(FE_PS(ps_roundrect), FE_PS_LEN(ps_roundrect));
        if (!s_ps_roundrect)
            TD5_LOG_W(LOG_TAG, "roundrect shader create failed");
    }
    if (s_ps_roundrect && !s_rr_cb) {
        s_rr_cb = Backend_CreateConstBuffer(sizeof(FE_RoundRectParams));   /* 96, 16-aligned */
        if (!s_rr_cb)
            TD5_LOG_W(LOG_TAG, "roundrect cbuffer create failed");
        else
            TD5_LOG_I(LOG_TAG, "Procedural roundrect button shader ready (VectorUI)");
    }

    /* ---- Selector ◄► arrow shader ---- */
    if (!s_ps_arrow) {
        s_ps_arrow = Backend_CreatePixelShader(FE_PS(ps_arrow), FE_PS_LEN(ps_arrow));
        if (!s_ps_arrow)
            TD5_LOG_W(LOG_TAG, "arrow shader create failed");
    }

    /* ---- Mouse cursor shader ---- */
    if (!s_ps_cursor) {
        s_ps_cursor = Backend_CreatePixelShader(FE_PS(ps_cursor), FE_PS_LEN(ps_cursor));
        if (!s_ps_cursor)
            TD5_LOG_W(LOG_TAG, "cursor shader create failed");
    }

    /* ---- Analog gauge dial shader + constant buffer (in-race HUD) ---- */
    if (!s_ps_gauge) {
        s_ps_gauge = Backend_CreatePixelShader(FE_PS(ps_gauge), FE_PS_LEN(ps_gauge));
        if (!s_ps_gauge)
            TD5_LOG_W(LOG_TAG, "gauge shader create failed");
    }
    if (s_ps_gauge && !s_gauge_cb) {
        s_gauge_cb = Backend_CreateConstBuffer(sizeof(FE_GaugeParams));   /* 144, 16-aligned */
        if (!s_gauge_cb)
            TD5_LOG_W(LOG_TAG, "gauge cbuffer create failed");
        else
            TD5_LOG_I(LOG_TAG, "Procedural gauge dial shader ready (VectorUI)");
    }
}

int td5_frontend_init_resources(void) {
    TD5_LOG_I(LOG_TAG, "InitializeFrontendResourcesAndState");
    frontend_init_font_metrics_default();

    /* [S31] A net race aborted via the auto quit-to-menu (peer vanished ->
     * dead lockstep) re-enters the frontend HERE, bypassing the lobby's
     * connection-lost cleanup -- tear the dead session down so NET PLAY can
     * start fresh instead of inheriting a zombie session. */
    if (s_network_active && td5_net_is_connection_lost()) {
        TD5_LOG_I(LOG_TAG, "frontend re-entry: dead net session, destroying");
        frontend_net_destroy();
        s_network_active = 0;
    }

    /* Create 1x1 white fallback texture for untextured draws */
    if (s_white_tex_page < 0) {
        s_white_tex_page = SHARED_PAGE_WHITE;
        uint32_t white = 0xFFFFFFFF;
        if (td5_plat_render_upload_texture(s_white_tex_page, &white, 1, 1, 2)) {
            TD5_LOG_I(LOG_TAG, "Fallback background texture loaded: white page=%d",
                      s_white_tex_page);
        } else {
            TD5_LOG_W(LOG_TAG, "Fallback background texture upload failed: page=%d",
                      s_white_tex_page);
        }
    }

    /* ---- MSDF text pixel shader (resolution-independent SDF rendering) ----
     * The shader is shared by the HUD/pause-menu SDF atlases (hudfont_sdf /
     * pausefont_sdf, loaded below) and the SmallText SDF atlas, so it is still
     * created here. On failure s_ps_msdf stays NULL and every SDF consumer falls
     * back to its bitmap path -- a missing shader never breaks the menu.
     *
     * [2026-06-16] The frontend BODY-TEXT MSDF atlas (BodyText_msdf.png/.json)
     * load is RETIRED: fe_draw_text rasterises the always-shipping menu TTF and
     * returns before any MSDF/bitmap path, so the body-text SDF atlas was never
     * sampled. s_msdf_font_page is left at -1 (the TTF is the sole vector path);
     * BodyText_msdf.png + BodyText_msdf.json are deletable. */
    /* [DEVICE-LOST 2026-07-20] VectorUI procedural shaders + constant buffers,
     * extracted so a device-lost recovery can rebuild them on a generation bump
     * (see frontend_ensure_vui_shaders). Also called per-frame from
     * td5_frontend_render_ui_rects so a TDR while the menu is up self-heals. */
    frontend_ensure_vui_shaders();

    /* SDF texture atlases below are page-registry textures — device-lost recovery
     * rebuilds them from sys_buffer, so they only load once here. */
    if (g_td5.ini.vector_ui && Backend_HasDevice()) {
        if (s_ps_cursor && s_cursor_msdf_page < 0) {
            void *pixels = NULL;
            int mw = 0, mh = 0;
            if (td5_asset_load_png_to_buffer("re/assets/frontend/snkmouse_msdf.png",
                                              TD5_COLORKEY_NONE, &pixels, &mw, &mh)) {
                if (td5_plat_render_upload_texture(SHARED_PAGE_CURSOR_MSDF, pixels, mw, mh, 2))
                    s_cursor_msdf_page = SHARED_PAGE_CURSOR_MSDF;
                free(pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "snkmouse_msdf.png not found -- cursor falls back to bitmap");
            }
        }

        /* ---- In-race HUD font SDF (VectorUI) ----
         * Distance-field version of the original tpage5 HUD font; rendered via
         * ps_msdf so the HUD text keeps its typeface but stays crisp. On any
         * failure s_hudfont_sdf_page stays -1 and the HUD uses the bitmap font. */
        if (s_ps_msdf && s_hudfont_sdf_page < 0) {
            void *pixels = NULL;
            int mw = 0, mh = 0;
            if (td5_asset_load_png_to_buffer("re/assets/static/hudfont_sdf.png",
                                              TD5_COLORKEY_NONE, &pixels, &mw, &mh)) {
                if (td5_plat_render_upload_texture(SHARED_PAGE_HUDFONT_SDF, pixels, mw, mh, 2)) {
                    s_hudfont_sdf_page = SHARED_PAGE_HUDFONT_SDF;
                    TD5_LOG_I(LOG_TAG, "HUD font SDF atlas loaded: page=%d %dx%d (VectorUI on)",
                              s_hudfont_sdf_page, mw, mh);
                }
                free(pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "hudfont_sdf.png not found -- HUD text falls back to bitmap font");
            }
        }

        /* ---- Pause-menu font SDF (VectorUI) ---- */
        if (s_ps_msdf && s_pausefont_sdf_page < 0) {
            void *pixels = NULL;
            int mw = 0, mh = 0;
            if (td5_asset_load_png_to_buffer("re/assets/static/pausefont_sdf.png",
                                              TD5_COLORKEY_NONE, &pixels, &mw, &mh)) {
                if (td5_plat_render_upload_texture(SHARED_PAGE_PAUSEFONT_SDF, pixels, mw, mh, 2)) {
                    s_pausefont_sdf_page = SHARED_PAGE_PAUSEFONT_SDF;
                    TD5_LOG_I(LOG_TAG, "Pause font SDF atlas loaded: page=%d %dx%d (VectorUI on)",
                              s_pausefont_sdf_page, mw, mh);
                }
                free(pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "pausefont_sdf.png not found -- pause menu falls back to bitmap font");
            }
        }
    }

    /* ---- Font atlas (BodyText.tga) — BITMAP/GDI FALLBACK ONLY ----
     * The ACTUAL game font is BodyText.tga (240x552, 8bpp palette TGA with
     * red color key). 10 chars/row, 24px cells. DAT_0049626c in original.
     * Loaded to dedicated page 898 with red color key transparency; falls back
     * to a GDI-generated font if the TGA is missing.
     * [2026-06-16] Under the always-shipping menu TTF (td5_font_ready()), every
     * text path (fe_draw_text / fe_draw_small_text / the value wrappers) renders
     * via the TTF and returns before this bitmap page is ever sampled, so skip the
     * whole load + GDI build entirely — no wasted bitmap/GDI font under TTF, and
     * BodyText.png becomes deletable. s_font_glyph_advance is already seeded with
     * defaults (frontend_init_font_metrics_default at init) for the rare TTF-off,
     * bitmap path. */
    if (!td5_font_ready() && s_font_page < 0) {
        int font_w = 0, font_h = 0;
        if (frontend_load_tga_colorkey("BodyText.tga", "Front End/frontend.zip",
                                        SHARED_PAGE_FONT, &font_w, &font_h,
                                        TD5_COLORKEY_BLACK)) {
            s_font_page = SHARED_PAGE_FONT;
            TD5_LOG_I(LOG_TAG, "Font atlas loaded: BodyText.tga page=%d %dx%d",
                      s_font_page, font_w, font_h);
        } else {
            /* FALLBACK: generate font with GDI if BodyText.tga is unavailable.
             * Uses 240x240 (only 10 rows needed for ASCII 32-127). The UV math
             * in fe_draw_text still works because row/col calculations produce
             * coords within the 240px region; the atlas is just smaller. */
            TD5_LOG_W(LOG_TAG, "BodyText.tga not found, falling back to GDI font");
            int fw = FONT_TEX_W, fh = 240; /* 10 rows * 24px for GDI fallback */
            uint32_t *pixels = (uint32_t *)calloc((size_t)(fw * fh), 4);
            if (pixels) {
                HDC hdc = CreateCompatibleDC(NULL);
                BITMAPINFO bmi;
                memset(&bmi, 0, sizeof(bmi));
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = fw;
                bmi.bmiHeader.biHeight = -fh;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                void *bits = NULL;
                HBITMAP hbm = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
                if (hbm && bits) {
                    HGDIOBJ old_bm = SelectObject(hdc, hbm);
                    AddFontResourceExA("../FunctionX Bold.ttf", FR_PRIVATE, NULL);
                    HFONT hfont = CreateFontA(20, 0, 0, 0, FW_BOLD, 0, 0, 0,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "FunctionX");
                    HGDIOBJ old_font = SelectObject(hdc, hfont);
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, RGB(255, 255, 255));
                    for (int ch = 32; ch < 128; ch++) {
                        int col = (ch - 32) % FONT_COLS;
                        int row = (ch - 32) / FONT_COLS;
                        char c = (char)ch;
                        RECT rc = { col * FONT_CELL + 2, row * FONT_CELL + 2,
                                    (col + 1) * FONT_CELL, (row + 1) * FONT_CELL };
                        DrawTextA(hdc, &c, 1, &rc, DT_LEFT | DT_TOP | DT_NOCLIP);
                    }
                    GdiFlush();
                    memcpy(pixels, bits, (size_t)(fw * fh * 4));
                    for (int i = 0; i < fw * fh; i++) {
                        uint32_t p = pixels[i];
                        uint8_t b = (uint8_t)(p & 0xFF);
                        uint8_t g = (uint8_t)((p >> 8) & 0xFF);
                        uint8_t r = (uint8_t)((p >> 16) & 0xFF);
                        uint8_t a = (uint8_t)((r + g + b) / 3);
                        pixels[i] = td5_argb8(a, r, g, b);
                    }
                    SelectObject(hdc, old_font);
                    DeleteObject(hfont);
                    SelectObject(hdc, old_bm);
                    DeleteObject(hbm);
                }
                DeleteDC(hdc);
                s_font_page = SHARED_PAGE_FONT;
                frontend_init_font_metrics_from_pixels((const uint8_t *)pixels, fw, fh);
                if (td5_plat_render_upload_texture(s_font_page, pixels, fw, fh, 2)) {
                    TD5_LOG_I(LOG_TAG, "GDI font atlas loaded: page=%d %dx%d",
                              s_font_page, fw, fh);
                } else {
                    TD5_LOG_W(LOG_TAG, "GDI font atlas upload failed: page=%d %dx%d",
                              s_font_page, fw, fh);
                    s_font_page = -1;
                }
                free(pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "GDI font atlas allocation failed");
            }
        }
    }

    /* ---- Small font (smalltext) — high-score / results table font ----
     * 252x132, 12x12 cells. NOTE: the extracted "smalltext.png" is BLACK-on-WHITE
     * (inverted), which would render opaque boxes; the "_white_on_black" variant is the
     * correctly-oriented atlas (black bg → keyed transparent, white glyphs → tintable).
     * Used by frontend_render_high_score_overlay (true lowercase + descenders).
     * [2026-06-16] BITMAP FALLBACK ONLY: fe_draw_small_text rasterises the menu
     * TTF (always-shipping) and returns before this page is touched. The SmallText
     * SDF atlas has been retired (see below), so this bitmap atlas is now the sole
     * non-TTF fallback. Skip the load when VectorUI is on — the smalltext*.png
     * atlases are deletable. (VectorUI-off + no-TTF still needs the bitmap.) */
    if (!g_td5.ini.vector_ui && s_smallfont_page < 0) {
        int sfw = 0, sfh = 0;
        if (frontend_load_tga_colorkey("smalltext_white_on_black.tga", "Front End/frontend.zip",
                                        SMALLFONT_PAGE, &sfw, &sfh, TD5_COLORKEY_BLACK)) {
            s_smallfont_page = SMALLFONT_PAGE;
            TD5_LOG_I(LOG_TAG, "Small font loaded: smalltext.tga page=%d %dx%d",
                      s_smallfont_page, sfw, sfh);
        } else {
            TD5_LOG_W(LOG_TAG, "smalltext.tga not found — high-score table will fall back to BodyText");
        }
    }

    /* ---- Vector (SDF) SmallText atlas ----
     * [2026-06-16] RETIRED: fe_draw_small_text rasterises the always-shipping menu
     * TTF and returns before any SDF/bitmap path, so the SmallText SDF atlas was
     * never sampled. The load is removed; s_smallfont_msdf_page stays -1 and the
     * small-text TTF path is authoritative. smalltext_msdf.png + smalltext_msdf.json
     * are deletable. */

    /* ---- ButtonBits (gradient source for button backgrounds) ----
     * [2026-06-16] RETIRED under VectorUI (the shipped default): every button
     * frame is drawn procedurally via the ps_roundrect path (fe_draw_button_frame
     * -> fe_draw_roundrect). The 56x100 ButtonBits 9-slice bitmap was only the
     * VectorUI-OFF fallback (fe_draw_button_9slice) and the now-removed CPU button
     * cache; under the default config it was loaded but NEVER blitted. The load is
     * removed so ButtonBits.png is deletable; s_buttonbits_tex_page stays -1 and the
     * residual 9-slice fallback code self-skips on (page < 0). */

    /* ---- ArrowButtonz (left/right scroll arrows on selector buttons) ----
     * [2026-06-16] RETIRED: the selector ◄► arrows are now always drawn
     * procedurally via ps_arrow (fe_draw_arrow_proc / fe_draw_option_arrows).
     * The 12x36 ArrowButtonz.tga sprite-sheet bitmap fallback and its load were
     * removed; the asset is deletable. */

    /* ---- ButtonLights (selection indicator dot) ----
     * 16x32 texture. Two 16x16 frames stacked vertically.
     * Black colorkey. */
    if (s_buttonlights_tex_page < 0) {
        s_buttonlights_tex_page = SHARED_PAGE_BTNLIGHTS;
        {
            void *pixels = NULL;
            int lw = 0, lh = 0;
            if (td5_asset_load_png_to_buffer("re/assets/frontend/ButtonLights.png",
                                              TD5_COLORKEY_BLACK, &pixels, &lw, &lh)) {
                if (td5_plat_render_upload_texture(s_buttonlights_tex_page, pixels, lw, lh, 2)) {
                    s_buttonlights_w = lw;
                    s_buttonlights_h = lh;
                    TD5_LOG_I(LOG_TAG, "ButtonLights loaded (PNG): page=%d %dx%d",
                              s_buttonlights_tex_page, lw, lh);
                } else {
                    s_buttonlights_tex_page = -1;
                }
                free(pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "ButtonLights.png not found (optional)");
                s_buttonlights_tex_page = -1;
            }
        }
    }

    /* ---- SnkMouse.TGA (cursor) ----
     * [2026-06-16] BITMAP FALLBACK ONLY: under VectorUI (default) the cursor is
     * drawn procedurally via ps_cursor + snkmouse_msdf.png (SDF) by
     * fe_draw_cursor_proc, and frontend_render_cursor returns before the bitmap
     * path, so the SnkMouse.png bitmap was retired. Skip the load entirely when
     * VectorUI is on (same pattern as the ArrowButtonz load above). The
     * VectorUI-off bitmap fallback (frontend_render_cursor) then uses the 22x30
     * default in fe_draw_cursor_proc, which equals SnkMouse.png's native size. */
    if (!g_td5.ini.vector_ui && s_cursor_tex_page < 0) {
        s_cursor_tex_page = SHARED_PAGE_CURSOR;
        /* SnkMouse.png has a red background → use red colorkey. */
        if (!frontend_load_tga_colorkey("snkmouse.tga", "Front End/frontend.zip",
                                         s_cursor_tex_page, &s_cursor_w, &s_cursor_h,
                                         TD5_COLORKEY_RED)) {
            TD5_LOG_W(LOG_TAG, "Failed to load snkmouse.tga cursor texture");
            s_cursor_tex_page = -1;
        } else {
            TD5_LOG_I(LOG_TAG, "Cursor texture loaded: page=%d %dx%d",
                      s_cursor_tex_page, s_cursor_w, s_cursor_h);
        }
    }

    /* Per-screen backgrounds are loaded on demand by each screen function.
     * No need to preload them here -- they go into the recyclable surface pool. */

    /* Create work surfaces for UI rendering */
    /* (Real implementation allocates DirectDraw surfaces) */

    /* Load frontend fonts (from Language.dll string table) */
    /* (Real implementation loads SNK_* string exports) */

    /* Initialize music volume from saved settings (routed through the music seam).
     * [W6 item 1 2026-09-29] This said "from saved settings" but passed a hard 80,
     * so the frontend overrode whatever the player had configured (including 0).
     * Read the real value; it is loaded from td5re.ini / the save before this
     * runs and is the same field the pause SOUND row writes back. */
    td5_sound_set_music_volume(g_td5.ini.music_volume);
    td5_sound_load_frontend_sfx();

    /* Car lock table: g_savedCarLockTable (original binary).
     * Selector shows 23 cars (positions 0-22) in regular mode; g_savedMaxUnlockedCar = 23.
     * Positions 0-20: unlocked (21 cars visible + selectable).
     *   Note: atp(16), ss1(17), 128(18), gtr(19), jag(20) are UNLOCKED in original.
     * Positions 21-22: visible but locked (cat=SUPER7, sp4=R390).
     * Positions 23-36: invisible in regular mode (cop-chase / cup unlock only). */
    /* Populate lock tables from save system (Config.td5 loaded by td5_save_init). */
    td5_save_get_car_lock_table(s_car_lock_table, TD5_BASE_CAR_COUNT);
    td5_save_get_track_lock_table(s_track_lock_table, 26);
    { int td6s; for (td6s = 26; td6s <= 36; td6s++) s_track_lock_table[td6s] = 0; } /* TD6 tracks always available */

    /* Compute total unlocked car count (visible + selectable in roster).
     * s_total_unlocked_cars = max visible car index (exclusive).
     * The original uses g_savedMaxUnlockedCar which counts contiguous visible slots. */
    if (td5_save_get_all_cars_unlocked()) {
        s_total_unlocked_cars = 37;
    } else {
        s_total_unlocked_cars = td5_save_get_max_unlocked_car();
        if (s_total_unlocked_cars < 21) s_total_unlocked_cars = 21; /* minimum visible roster */
    }

    /* Compute total navigable track count. Race tracks (0-19) are always
     * navigable in the selector (locked ones show "LOCKED" but are visible).
     * Cup tracks (20-25) become navigable when unlocked via cup wins.
     * s_total_unlocked_tracks = exclusive upper bound for track cycling. */
    {
        int t;
        s_total_unlocked_tracks = 20; /* race tracks 0-19 always navigable */
        for (t = 20; t < 37; t++) {
            if (s_track_lock_table[t] == 0) /* 0 = unlocked in frontend table */
                s_total_unlocked_tracks = t + 1; /* extend range to include this cup track */
        }
        if (td5_track_registry_slot_max() > s_total_unlocked_tracks)
            s_total_unlocked_tracks = td5_track_registry_slot_max(); /* + custom registry tracks (>=37) */
    }
    TD5_LOG_I(LOG_TAG, "Progression: unlocked_cars=%d unlocked_tracks=%d cup_tier=0x%02X cheat_unlock=%d",
              s_total_unlocked_cars, s_total_unlocked_tracks, td5_save_get_cup_tier(), s_cheat_unlock_all);

    /* Background gallery slideshow (LoadExtrasGalleryImageSurfaces 0x40D590) */
    frontend_load_bg_gallery();

    return 1;
}

static void frontend_load_bg_gallery(void) {
    static const char * const png_names[5] = {
        "re/assets/extras/pic1.png",
        "re/assets/extras/pic2.png",
        "re/assets/extras/pic3.png",
        "re/assets/extras/pic4.png",
        "re/assets/extras/pic5.png"
    };
    if (s_bg_gal_loaded) return;
    for (int i = 0; i < 5; i++) {
        int page = SHARED_PAGE_BG_GALLERY + i;
        void *pixels = NULL; int w = 0, h = 0;

        /* Try PNG first */
        if (!td5_asset_load_png_to_buffer(png_names[i], TD5_COLORKEY_BLACK, &pixels, &w, &h)) {
            TD5_LOG_W(LOG_TAG, "BgGallery: failed to load %s", png_names[i]);
            continue;
        }

        if (td5_plat_render_upload_texture(page, pixels, w, h, 2)) {
            s_bg_gallery[i].width  = w;
            s_bg_gallery[i].height = h;
            TD5_LOG_I(LOG_TAG, "BgGallery[%d]: %dx%d page=%d", i, w, h, page);
        }
        free(pixels);
    }
    s_bg_gal_current = 0;
    s_bg_gal_blend   = 0x100;
    s_bg_gal_x       = 140.0f;
    s_bg_gal_y       = 84.0f;
    s_bg_gal_loaded  = 1;
}

static void frontend_music_test_update_track_label(void) {
    int idx = s_music_test_track_idx;
    if (idx < 0)  idx = 0;
    if (idx > 11) idx = 11;
    /* format: "%d. %s" [CONFIRMED @ 0x465f74: "%d. %s"] */
    snprintf(s_music_test_track_label, sizeof(s_music_test_track_label),
             "%d. %s", idx + 1, k_music_test_band[idx]);
}

static void frontend_music_test_update_now_playing(int idx) {
    if (idx < 0)  idx = 0;
    if (idx > 11) idx = 11;
    snprintf(s_music_test_now_band,  sizeof(s_music_test_now_band),
             "%s", k_music_test_band[idx]);
    snprintf(s_music_test_now_title, sizeof(s_music_test_now_title),
             "%s", k_music_test_title[idx]);
    s_music_test_playing_set = 1;
}

/* total scroll-column height of all credit rows (used by the handler to know when done) */
static float frontend_credits_total_height(void) {
    float cy = 0.0f;
    for (int i = 0; i < K_CREDITS_COUNT; i++)
        cy += (k_credits[i][0] == '#') ? FE_CREDITS_PHOTO_H : FE_CREDITS_ROW_H;
    return cy;
}

void Screen_LocalizationInit(void) {
    /* [CONFIRMED @ 0x4269D0] g_attractModeControlEnabled three-state gate:
     *   0 = first entry: run full init, set ctrl=1, route to MAIN_MENU (screen 5)
     *   1 = normal re-entry: skip init, route to MAIN_MENU (screen 5)
     *   2 = resume-cup re-entry: set results_skip_display=1, route to RACE_RESULTS (screen 0x18=24) */
    if (s_attract_mode_ctrl == 2) {
        /* [CONFIRMED @ 0x42718A-0x4271A2]: g_replayFileAvailable=1 then SetFrontendScreen(0x18) */
        TD5_LOG_I(LOG_TAG, "ScreenLocalizationInit: resume-cup path -> RACE_RESULTS (skip_display=1)");
        s_results_skip_display = 1;
        s_attract_mode_ctrl = 1;
        td5_frontend_set_screen(TD5_SCREEN_RACE_RESULTS);
        return;
    }

    if (s_attract_mode_ctrl == 1) {
        /* [CONFIRMED @ 0x427182-0x427188]: re-entry shortcut straight to MAIN_MENU */
        TD5_LOG_I(LOG_TAG, "ScreenLocalizationInit: re-entry shortcut -> MAIN_MENU");
        td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        return;
    }

    /* First entry (s_attract_mode_ctrl == 0) [CONFIRMED @ 0x4269D0 case 0]: */
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_LOCALIZATION_INIT);
        TD5_LOG_I(LOG_TAG, "ScreenLocalizationInit: first entry, loading resources");

        /* [CONFIRMED @ 0x4269D0 / 0x4267A8] LANGUAGE.DLL is a static PE import.
         * [CORRECTED 2026-06-01 — byte-verified from the English Language.dll export
         * SNK_LangDLL = "LANGDLL 0 : ENGLISH/US"]: byte[8] is the digit '0' = 0x30 for
         * English (the prior comment's "0x31" was WRONG). The font/text gate compares
         * byte[8] against 0x30 (CMP byte[reg+8],0x30 @0x00424568 / @0x004242b8 /
         * CreateMenuStringLabelSurface 0x00412e30); the ==0x30 (JZ-taken) branch is the
         * English/localized-blit path. (Other locales use different digits, but the
         * shipped English DLL is '0'.)
         * English entry name = "config.eng" [CONFIRMED @ 0x4667A8].
         * The original reads "config.eng" per car ZIP, sscanf's 17 tokens into
         * DAT_0049b90c (stride 0x330, 17 rows × 0x30 bytes each).
         * Port: re/assets/cars/<car>/config.nfo has the same 17-token layout (extracted
         * from the original ZIPs). frontend_load_car_spec_fields() reads all 17 tokens;
         * frontend_render_car_stats_overlay() displays them on the Stats sub-screen
         * (car-select state 15, button 2 "Stats"). */
        /* [CONFIRMED @ 0x4269D0] Car ZIP path table: handled in td5_asset.c */
        /* [CONFIRMED @ 0x426F80]: LoadPackedConfigTd5() reads config.td5 settings */
        /* [INFERRED] Enumerate display modes (handled in td5_render.c) */
        /* [CONFIRMED @ 0x427081]: Seed controller/input state from DXInput joystick exports
         *   g_player1InputSource=0, g_player2InputSource=7 if no saved controller match.
         *   Port omits: DXInput (M2DX) exports not available; td5_input.c handles this. */

        td5_frontend_init_resources();

        /* Mark init done so re-entry skips straight to menu [CONFIRMED @ 0x427060] */
        s_attract_mode_ctrl = 1;

        /* [CONFIRMED @ 0x427182]: SetFrontendScreen(5) = TD5_SCREEN_MAIN_MENU */
        td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        break;

    default:
        td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
        break;
    }
}

void Screen_AttractModeDemo(void) {
    switch (s_inner_state) {
    case 0: /* Set attract mode flag */
        frontend_init_return_screen(TD5_SCREEN_ATTRACT_MODE);
        /* [CONFIRMED @ 0x4275B1] g_attractModeDemoActive = 1 */
        s_attract_demo_active = 1;
        frontend_present_buffer();
        frontend_set_cursor_visible(0);
        s_inner_state = 1;
        break;

    case 1: /* Release frontend buttons from main menu */
        /* [CONFIRMED @ 0x4275B7] ReleaseFrontendDisplayModeButtons() */
        frontend_reset_buttons();
        s_inner_state = 2;
        break;

    case 2: /* Present primary buffer */
        frontend_present_buffer();
        s_inner_state = 3;
        break;

    case 3: /* Present (2 frames of setup) */
        frontend_present_buffer();
        s_inner_state = 4;
        break;

    case 4: /* Init fade-to-black */
        frontend_init_fade(0);
        s_inner_state = 5;
        break;

    case 5: /* Execute fade, then launch demo race */
        if (frontend_render_fade()) {
            /* Fade complete -- launch attract-demo race. The original demo is
             * AI-driven (no input playback) and shows the "DEMO MODE" status
             * text; set the demo flag AFTER frontend_init_race_schedule (which
             * clears it). Distinct from View Replay, which plays back input and
             * shows the REPLAY banner. [orig g_attractModeDemoActive path.] */
            frontend_init_race_schedule();
            td5_game_set_demo_mode(1);
            frontend_init_display_mode_state();
        }
        break;
    }
}

void Screen_MainMenu(void) {
    switch (s_inner_state) {
    case 0: /* Init: configure controller bindings, apply options, create 7 buttons, load MainMenu.tga */
        frontend_init_return_screen(TD5_SCREEN_MAIN_MENU);
        TD5_LOG_D(LOG_TAG, "MainMenu: state 0 - init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_anim_complete = 0;

        /* [ATTRACT DEMO 2026-06-25] Re-arm the attract idle timer on every main-menu
         * (re-)entry. Without this, returning from a demo (or any race) leaves a stale
         * timestamp from minutes ago, so the idle check would fire again immediately and
         * the menu would bounce straight back into another demo. A fresh entry = a fresh
         * full idle window. (Input also re-arms it in case 4 below.) */
        s_attract_idle_timestamp = td5_plat_time_ms();

        /* [CONFIRMED @ 0x004155DE ScreenMainMenuAnd1PRaceFlow case 0] Original
         * copies the GameOptions shadow (gCircuitLapsConfigShadow, range 0..3) into the
         * live runtime lap count: gCircuitLapCount = gCircuitLapsConfigShadow + 1.
         * Without this seed, a fresh boot leaves circuit_lap_count=0 and the
         * HUD's "%d/%d" lap label renders as "1/0". The original re-applies
         * this on every main-menu entry; ConfigureGameTypeFlags later may
         * overwrite it for cup tiers (case 2 hard-sets to 4), but the
         * baseline must be primed here so single races and quickrace work. */
        g_td5.circuit_lap_count = s_game_option_laps + 1;
        TD5_LOG_I(LOG_TAG, "MainMenu: seeded circuit_lap_count=%d (laps_option=%d)",
                  g_td5.circuit_lap_count, s_game_option_laps);

        /* [MP leak fix 2026-06-13] Clear any leftover multiplayer session state
         * on main-menu entry. After a local split-screen MP race, s_mp_flow +
         * s_two_player_mode + s_num_human_players stayed set, so the next Quick
         * Race (or any race-menu mode) reused the MP grid — e.g. a 3-player MP
         * race then launched a single Quick Race with 3 split-screen viewports
         * (frontend_init_race_schedule gates >1 human on these flags). Every
         * MP/2P flow re-arms these from its own lobby/menu, so main-menu
         * entry always means "no active session": reset the flags + player count
         * and drop the per-player EXCLUSIVE device bindings so all pads feed the
         * shared menu polling again. The single-player race path rebinds slot 0
         * to whichever controller navigated. */
        if (s_mp_flow || s_two_player_mode || s_num_human_players > 1) {
            int p;
            TD5_LOG_I(LOG_TAG,
                      "MainMenu: clearing stale MP session (mp_flow=%d 2p=%d humans=%d)",
                      s_mp_flow, s_two_player_mode, s_num_human_players);
            s_mp_flow           = 0;
            s_mp_simul          = 0;
            s_two_player_mode   = 0;
            s_num_human_players = 1;
            g_td5.split_screen_mode = 0;
            for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++)
                td5_input_set_input_source(p, 0);
        }

        /* Apply saved options from config shadow into live globals */
        /* Configure controller bindings for both player slots */

        /* Create 7 main menu buttons:
         * 0: SNK_RaceMenuButTxt
         * 1: SNK_QuickRaceButTxt
         * 2: SNK_TwoPlayerButTxt (or "Time Demo" in dev build)
         * 3: SNK_NetPlayButTxt
         * 4: SNK_OptionsButTxt
         * 5: SNK_HiScoreButTxt
         * 6: SNK_ExitButTxt
         */
        frontend_create_button(SNK_RaceMenuButTxt,   -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_QuickRaceButTxt,  -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_TwoPlayerButTxt,  -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_NetPlayButTxt,    -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_OptionsButTxt,     -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_HiScoreButTxt, -0xE0, 0, 0xE0, 0x20);
        frontend_create_button(SNK_ExitButTxt,        -0xE0, 0, 0xE0, 0x20);

        /* [CHANGELOG 2026-06-25] One extra button placed with EXPLICIT positive
         * coordinates so it does NOT consume an auto-layout slot (the auto-layout
         * branch only fires for x<0). Present in dev AND release.
         *   index 7: CHANGELOG — beside EXIT, to its right. EXIT renders at
         *            x=FE_CENTER_X-0xC2 (126), width 0xE0 (224); sit just past it.
         * (The PENDING TO TEST screen is reached from within the CHANGELOG screen.) */
        {
            int exit_right = (FE_CENTER_X - 0xC2) + s_buttons[6].w;   /* 126 + 224 = 350 */
            frontend_create_button("CHANGELOG", exit_right + 12, s_buttons[6].y, 160, s_buttons[6].h);
        }

        /* [2026-06-16] The per-button CPU surface cache (Phase 6) is retired:
         * under VectorUI every button frame is drawn procedurally per frame via
         * the ps_roundrect path, so no per-screen bake is needed. */

        frontend_set_cursor_visible(0);
        frontend_play_sfx(5); /* menu ready */
        s_inner_state = 1;
        break;

    case 1: /* Present buffer */
        frontend_present_buffer();
        s_inner_state = 2;
        break;

    case 2: /* Reset tick counter, rebuild button surfaces */
        frontend_begin_timed_animation();
        frontend_present_buffer();
        s_inner_state = 3;
        break;

    case 3: /* Slide-in animation: 7 buttons alternating L/R, title descends. 39 frames. */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            frontend_set_cursor_visible(1);
            frontend_play_sfx(4); /* ready chime */
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;

    case 4: /* Main interaction loop: wait for button press */
        /* Reset attract idle on any input */
        if (s_input_ready) {
            s_attract_idle_timestamp = td5_plat_time_ms();
        }

        if (s_input_ready && s_button_index >= 0) {
            switch (s_button_index) {
            case 0: /* Race Menu */
                s_flow_context = 1;
                s_return_screen = TD5_SCREEN_RACE_TYPE_MENU;
                s_inner_state = 8; /* slide-out prep */
                break;

            case 1: /* Quick Race */
                /* Main Menu "Quick Race" is a single-race flow: stamp
                 * game_type=0 and run ConfigureGameTypeFlags so it copies
                 * s_game_option_traffic / s_game_option_cops into
                 * g_td5.traffic_enabled / g_td5.special_encounter_enabled.
                 * Without this, traffic stays at whatever the zero-init
                 * default is and AI traffic + cops never spawn on the track.
                 * Mirrors ConfigureGameTypeFlags @ 0x00410CA0 case 0. */
                s_selected_game_type = 0;
                ConfigureGameTypeFlags();
                s_flow_context = 2;
                s_return_screen = TD5_SCREEN_QUICK_RACE;
                s_inner_state = 8;
                TD5_LOG_I(LOG_TAG,
                          "MainMenu Quick Race: game_type=0 traffic=%d cops=%d",
                          g_td5.traffic_enabled, g_td5.special_encounter_enabled);
                break;

            case 2: /* Two Player / Time Demo
                     *
                     * Original ScreenMainMenuAnd1PRaceFlow @ 0x415BFC:
                     *   if (*(int*)(g_appExref+0x170) != 0) {
                     *       g_benchmarkModeActive = 1;
                     *       InitializeRaceSeriesSchedule();
                     *       return;
                     *   } else {
                     *       g_twoPlayerModeEnabled = 1;
                     *       g_selectedGameType = 0;
                     *   }
                     *
                     * `app+0x170` is never written anywhere in TD5_d3d.exe
                     * (zero write xrefs), so button 2 is always 2-Player in
                     * the shipped binary. The port exposes the benchmark
                     * path via the td5re.ini [Debug] EnableBenchmark=1
                     * option so that the existing TD5_GAMESTATE_BENCHMARK
                     * code path is reachable for testing.
                     * [RE basis: research agent xref scan of app+0x170] */
                if (g_td5.ini.enable_benchmark) {
                    TD5_LOG_I(LOG_TAG, "MainMenu: button 2 → benchmark mode (INI override)");
                    g_td5.benchmark_active = 1;
                    s_flow_context = 3;
                    s_return_screen = TD5_SCREEN_CAR_SELECTION;
                    s_inner_state = 8;
                } else {
                    /* [PORT ENHANCEMENT 2026-06] MULTIPLAYER → press-to-join lobby
                     * (which assigns players/devices then runs per-player car select).
                     * s_two_player_mode is engaged by the lobby's START, not here. */
                    s_flow_context = 3;
                    s_selected_game_type = 0;
                    s_return_screen = TD5_SCREEN_MP_LOBBY;
                    s_inner_state = 8;
                }
                break;

            case 3: /* Net Play */
                s_flow_context = 4;
                s_return_screen = TD5_SCREEN_CONNECTION_BROWSER;
                s_inner_state = 8;
                break;

            case 4: /* Options */
                s_flow_context = 5;
                s_return_screen = TD5_SCREEN_OPTIONS_HUB;
                s_inner_state = 8;
                break;

            case 5: /* Hi-Score */
                s_flow_context = 6;
                s_return_screen = TD5_SCREEN_HIGH_SCORE;
                s_inner_state = 8;
                break;

            case 6: /* Exit -> Yes/No confirm dialog */
                TD5_LOG_I(LOG_TAG, "MainMenu: Exit pressed, showing confirm dialog");
                s_inner_state = 5;
                break;

            case 7: /* Changelog (button beside EXIT; PENDING TO TEST lives inside it) */
                s_return_screen = TD5_SCREEN_CHANGELOG;
                s_inner_state = 8;
                break;
            }
        }
        break;

    case 5: { /* Exit confirm dialog: create YES / NO! buttons */
        int exit_x = s_buttons[6].x;
        int exit_y = s_buttons[6].y;
        int exit_w = s_buttons[6].w;
        int exit_h = s_buttons[6].h;
        /* Split the EXIT button's footprint into two equal buttons with a clear
         * gap so YES and NO! read as two distinct, easy-to-hit targets (the old
         * layout left only a 4px gap between two 96px buttons). The pair is
         * centered under EXIT by construction. */
        const int yn_gap = 24;
        int yn_w = (exit_w - yn_gap) / 2;
        if (yn_w < 80) yn_w = 80;                 /* floor for unusually narrow EXIT */
        int yn_y = exit_y + exit_h + 10;
        int yes_idx = frontend_create_button(SNK_YesButTxt, exit_x,                  yn_y, yn_w, 32);
        int no_idx  = frontend_create_button(SNK_NoxButTxt,  exit_x + yn_w + yn_gap, yn_y, yn_w, 32);
        s_exit_confirm_yes_idx = yes_idx;
        s_exit_confirm_no_idx  = no_idx;
        if (yes_idx >= 0) s_selected_button = yes_idx;
        TD5_LOG_I(LOG_TAG, "MainMenu: exit confirm dialog created yes=%d no=%d", yes_idx, no_idx);
        s_inner_state = 6;
        break;
    }

    case 6: /* Exit confirm: wait for YES / NO! */
        if (s_input_ready && s_button_index >= 0) {
            /* Dispatch by the indices recorded in state 5, NOT by label text.
             * The SNK labels are "YES" / "NO!" (td5_snk_strings.h), so the old
             * strcmp(label,"Yes")/strcmp(label,"No") never matched and EXIT did
             * nothing. Index compare also tolerates the button-pool slot the
             * dialog happens to land in. (yes/no idx are -1 if creation failed,
             * and s_button_index is >= 0 here, so a failed button can't match.) */
            if (s_button_index == s_exit_confirm_yes_idx) {
                TD5_LOG_I(LOG_TAG, "MainMenu: exit YES selected, quitting");
                s_inner_state = 7;
            } else if (s_button_index == s_exit_confirm_no_idx) {
                /* Drop the YES / NO! buttons (release by index so the render loop,
                 * which gates on .active, actually stops drawing them) and return
                 * to the menu. */
                frontend_release_button(s_exit_confirm_yes_idx);
                frontend_release_button(s_exit_confirm_no_idx);
                s_exit_confirm_yes_idx = -1;
                s_exit_confirm_no_idx  = -1;
                /* Drop the YES/NO dialog buttons but KEEP the 8 menu buttons
                 * (0..6 column + 7 CHANGELOG). [2026-06-25] */
                if (s_button_count > 8) s_button_count = 8;
                s_selected_button = 6; /* re-focus on Exit */
                TD5_LOG_I(LOG_TAG, "MainMenu: exit NO selected, returning to menu");
                s_inner_state = 4;
            }
        }
        break;

    case 7: /* Confirm exit -- navigate to credits then quit */
        TD5_LOG_I(LOG_TAG, "MainMenu: exit confirmed, going to credits");
        td5_frontend_set_screen(TD5_SCREEN_EXTRAS_GALLERY);
        break;

    case 8: /* Slide-out prep: keep the software cursor visible for the next frontend screen */
        frontend_set_cursor_visible(1);
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 9;
        break;

    case 9: /* Slide-out animation: buttons scatter, ~500ms.
             *
             * [ARCH-DIVERGENCE] Orig 0x004155DE checks the per-player input
             * source (joystick index 7 = none) before navigating, and routes
             * to states 0x14-0x17 (controller-required dialog → ControlOptions)
             * when a joystick is configured but missing. The port is
             * keyboard-first — `td5_plat_input_get_keyboard()` is always
             * available — so a missing joystick can never block navigation.
             * The validation gate and its dialog states are intentionally
             * dropped; replace with a direct screen transition. */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        }
        break;

    case 10: /* Post-Yes exit: release buttons */
    case 11:
        frontend_post_quit();
        break;

    case 12: /* Scatter buttons for exit transition (~500ms) */
        if (s_anim_start_ms == 0) frontend_begin_timed_animation();
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            frontend_post_quit();
        }
        break;
    }
}

/* [stale-race-state fix 2026-06-27] Clear cross-race carryover when the player
 * STARTS a fresh single-player race (Single Race / Time Trial) from the race-type
 * menu. The original re-establishes all race parameters per launch and has NO
 * cross-race latches; the port accumulates frontend state that, left over from a
 * prior CUP or local-multiplayer session, contaminated the next single-player
 * race (the user's report: a Time Trial played right after a cup ended right after
 * the countdown, restarted with the prior race's car, and spawned opponents onto
 * the player's lane). The mechanisms, all confirmed in code + runtime logs:
 *   - leftover s_mp_flow / s_two_player_mode / split_screen_mode / num_human_players
 *     defeat solo_mode_synth (its slot-disable is gated on split==0, td5_ai.c:2326)
 *     and skew the all-humans-finished completion scan (check_race_completion,
 *     td5_game.c:6822) -> AI opponents spawn LIVE and the race can end instantly;
 *   - the leftover mp-cup latch (s_mpcup_active) makes the post-race menu behave
 *     like a cup (NEXT-CUP-RACE / cup advance) for a plain time trial;
 *   - the once-only Race-Again snapshot gate (s_results_rerace_flag) is never
 *     re-armed after the first race, so "Race Again" restores the PRIOR race's
 *     car (td5_fe_race.c:7360 capture / 7833 restore).
 * Resetting to a clean single-player baseline here makes each fresh SP race start
 * from the same state as a cold boot, matching the original's per-race re-read.
 * Gated to non-network so an active netplay session's state machine is untouched
 * (these RaceTypeCategory entries are the single-player flow; MP uses MP_LOBBY). */
static void frontend_reset_sp_race_carryover(const char *mode_name) {
    if (s_network_active) return;

    /* Re-arm the Race-Again snapshot so the next results screen captures THIS
     * race's car/opponents instead of restoring a prior race's snapshot. */
    s_results_rerace_flag = 0;

    /* Cup / series progression latches (SP championship + port MP cup). */
    s_cup_user_active    = 0;
    s_race_within_series = 0;
    td5_game_mp_cup_end();              /* clears the mp-cup latch (s_mpcup_active) */

    /* Multiplayer / split-screen flow -> single-player baseline. */
    s_mp_flow                 = 0;
    s_two_player_mode         = 0;
    s_mp_simul                = 0;
    s_num_human_players       = 1;
    g_td5.num_human_players   = 1;
    g_td5.split_screen_mode   = 0;
    g_td5.mp_ai_player_mask   = 0;
    g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;

    TD5_LOG_I(LOG_TAG, "%s entry: cleared cross-race carryover "
              "(rerace/cup/mp-cup/mp-flow/split/humans=1) -> clean SP baseline",
              mode_name);
}

void Screen_RaceTypeCategory(void) {
    /* [SELECT CUP PROMOTION 2026-07-27] The championship cup-tier chooser is its
     * own screen (TD5_SCREEN_SELECT_CUP), sharing this handler body the way
     * TD5_SCREEN_CUP_TRACK_SELECT (43) shares Screen_TrackSelection. When entered
     * as SELECT CUP (via the RACE TYPE list's CUP RACE button, or StartScreen=47),
     * set_screen has already reset s_inner_state to 0 — load the shared MainMenu
     * backdrop and jump straight into the cup sub-menu init (state 6). The
     * top-level race-type list (screen 6) never enters states 6..12 anymore. */
    if (s_current_screen == TD5_SCREEN_SELECT_CUP && s_inner_state == 0) {
        frontend_init_return_screen(TD5_SCREEN_SELECT_CUP);
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_anim_complete = 0;
        s_inner_state = 6;   /* fall into the cup sub-menu init below */
    }
    switch (s_inner_state) {
    case 0: /* Init: load MainMenu.tga, create 7 race-type buttons */
        frontend_init_return_screen(TD5_SCREEN_RACE_TYPE_MENU);
        TD5_LOG_D(LOG_TAG, "RaceTypeCategory: state 0 - init");
        /* [DA-T4 fix 2026-05-22] Clear wanted-mode flag — orig 0x004168D7 sets
         * g_wantedModeEnabled = 0 here. If user backs out of cop-chase race
         * without this, the wanted-HUD overlay can persist into the race-type
         * menu on the next entry. */
        g_td5.wanted_mode_enabled = 0;
        frontend_reset_buttons();
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip"); /* original 0x4168B0: loads MainMenu.tga, not RaceMenu.tga */
        s_anim_complete = 0;

        /* [ARCH-DIVERGENCE] Orig allocated a 0x110x0xB4 DDraw surface here for
         * the description preview (`g_lobbyErrorDialogSurface` @ 0x004168D7) and
         * blitted text into it from state 4 on hover. Port renders the preview
         * directly per-frame via `frontend_render_race_type_description`
         * (td5_frontend.c:4021, dispatched at :5362), so no intermediate
         * surface is needed and the old state-4 update step is unreachable. */
        /* Create 7 buttons for race types.
         * [FIXED 2026-06-01, runtime @0x499c78] rows 0-5 at x=120, y=97 step40 (224-wide);
         * BACK bottom-center (176,377), half-width 0x70 (112). Port auto-layout gave 110/93 +
         * BACK stacked in-column at full width. Slide-in still animates X to rest. */
        frontend_create_button(SNK_SingleRaceButTxt, 120,  97, 0xE0, 0x20);
        frontend_create_button(SNK_CupRaceButTxt,    120, 137, 0xE0, 0x20);
        /* Continue Cup: greyed if no valid CupData.td5 */
        if (frontend_validate_cup_checksum())
            frontend_create_button(SNK_ContCupButTxt, 120, 177, 0xE0, 0x20);
        else
            frontend_create_preview_button(SNK_ContCupButTxt, 120, 177, 0xE0, 0x20);
        frontend_create_button(SNK_TimeTrialsButTxt, 120, 217, 0xE0, 0x20);
        frontend_create_button(SNK_DragRaceButTxt,   120, 257, 0xE0, 0x20);
        frontend_create_button(SNK_CopChaseButTxt,   120, 297, 0xE0, 0x20);
        frontend_create_button(SNK_BackButTxt,       176, 377, 0x70, 0x20);

        s_selected_game_type = -1;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;

    case 1: /* Slide-in: 32 frames */
        if (frontend_update_timed_animation(0x20, 533) >= 1.0f) {
            s_inner_state = 2;
        }
        break;

    case 2: /* Tick until AdvanceFrontendTickAndCheckReady */
        if (frontend_advance_tick()) {
            s_anim_complete = 1;
            frontend_play_sfx(4); /* slide-in settle chime — the original
                                   * RaceTypeCategory plays Play(4) when the
                                   * slide-in completes [CONFIRMED @ 0x4168B0];
                                   * the port was missing it, so the race menu
                                   * appeared without the settle chime that every
                                   * other screen has. */
            s_inner_state = 3;
        }
        break;

    case 3: /* Main interaction loop */
        /* Buttons render via the standard frontend pass; description preview
         * is driven by s_selected_button (hover index) per-frame — no explicit
         * "preview update" state needed (see ARCH-DIVERGENCE note in state 0). */
        if (s_input_ready && s_button_index >= 0) {
            switch (s_button_index) {
            case 0: /* Single Race */
                frontend_reset_sp_race_carryover("Single Race");
                s_selected_game_type = 0;
                ConfigureGameTypeFlags();
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 5;
                break;

            case 1: /* Cup Race -> the cup-tier chooser is now its own screen */
                td5_frontend_set_screen(TD5_SCREEN_SELECT_CUP);
                break;

            case 2: /* Continue Cup */
                if (frontend_validate_cup_checksum()) {
                    frontend_load_continue_cup_data();
                    s_return_screen = TD5_SCREEN_RACE_RESULTS;
                    s_inner_state = 5;
                } else {
                    frontend_play_sfx(10); /* rejection */
                }
                break;

            case 3: /* Time Trials */
                frontend_reset_sp_race_carryover("Time Trial");
                s_selected_game_type = 7;
                ConfigureGameTypeFlags();
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 5;
                break;

            case 4: /* Drag Race */
                s_selected_game_type = 9;
                s_drag_carselect_pass = 0;
                ConfigureGameTypeFlags();
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 5;
                break;

            case 5: /* Cop Chase */
                s_selected_game_type = 8;
                ConfigureGameTypeFlags();
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 5;
                break;

            case 6: /* Back */
                s_return_screen = (s_network_active) ? TD5_SCREEN_CREATE_SESSION : TD5_SCREEN_MAIN_MENU;
                s_inner_state = 5;
                break;
            }
        }
        break;

    case 5: /* Slide-out prep: buttons scatter */
        frontend_play_sfx(5); /* slide-out whoosh — was missing here, so leaving
                               * the race menu to another screen was silent. Every
                               * other slide-out prep plays it (cf. Screen_MainMenu
                               * case 8). Placed at prep (not the 0x14 animation),
                               * matching the one-whoosh-per-transition pattern. */
        frontend_begin_timed_animation();
        s_inner_state = 0x14;
        break;

    /* --- Cup sub-menu (states 6-12) --- */

    case 6: /* Cup sub-menu: release top buttons, create cup tier buttons */
        TD5_LOG_D(LOG_TAG, "RaceTypeCategory: entering cup sub-menu");
        frontend_reset_buttons();
        /* Create 7 cup tier buttons */
        frontend_create_button(SNK_ChampionshipButTxt, -0xE0, 0, 0xE0, 0x20); /* always available */
        frontend_create_button(SNK_EraButTxt,          -0xE0, 0, 0xE0, 0x20); /* always available */

        /* Challenge: locked if s_cup_unlock_tier == 0 */
        if (s_cup_unlock_tier >= 1)
            frontend_create_button(SNK_ChallengeButTxt, -0xE0, 0, 0xE0, 0x20);
        else
            frontend_create_preview_button(SNK_ChallengeButTxt, -0xE0, 0, 0xE0, 0x20);

        /* Pitbull: locked if s_cup_unlock_tier < 1 */
        if (s_cup_unlock_tier >= 1)
            frontend_create_button(SNK_PitbullButTxt, -0xE0, 0, 0xE0, 0x20);
        else
            frontend_create_preview_button(SNK_PitbullButTxt, -0xE0, 0, 0xE0, 0x20);

        /* Masters: locked if s_cup_unlock_tier < 2 */
        if (s_cup_unlock_tier >= 2)
            frontend_create_button(SNK_MastersButTxt, -0xE0, 0, 0xE0, 0x20);
        else
            frontend_create_preview_button(SNK_MastersButTxt, -0xE0, 0, 0xE0, 0x20);

        /* Ultimate: locked if s_cup_unlock_tier < 2 */
        if (s_cup_unlock_tier >= 2)
            frontend_create_button(SNK_UltimateButTxt, -0xE0, 0, 0xE0, 0x20);
        else
            frontend_create_preview_button(SNK_UltimateButTxt, -0xE0, 0, 0xE0, 0x20);

        frontend_create_button(SNK_BackButTxt, -0xE0, 0, 0xE0, 0x20);

        frontend_begin_timed_animation();
        s_inner_state = 7;
        break;

    case 7: /* Cup sub-menu slide-in: ~1000ms */
        if (frontend_update_timed_animation(0x20, 533) >= 1.0f) {
            s_inner_state = 8;
        }
        break;

    case 8: /* Cup sub-menu tick */
        if (frontend_advance_tick()) {
            /* [SELECT CUP ANIM 2026-09-12] The cup sub-menu never raised
             * s_anim_complete, so the SELECT CUP screen (47) stayed "not settled":
             * the button-slide guard, the post-button overlays, and
             * td5_frontend_harness_ready() (StartScreen walk / self-test) all key
             * off it — with it stuck at 0 the screen looked frozen / never-ready
             * (the reported "hang"). Raise it here, mirroring the top-level state 2,
             * and play the same slide-in settle chime every other screen has. */
            s_anim_complete = 1;
            frontend_play_sfx(4);
            s_inner_state = 9;
        }
        break;

    case 9: /* Cup sub-menu interaction */
        if (s_input_ready && s_button_index >= 0) {
            int cup_type = -1;
            switch (s_button_index) {
            case 0: cup_type = 1; break; /* Championship */
            case 1: cup_type = 2; break; /* Era */
            case 2: /* Challenge */
                if (s_cup_unlock_tier >= 1) cup_type = 3;
                else frontend_play_sfx(10);
                break;
            case 3: /* Pitbull */
                if (s_cup_unlock_tier >= 1) cup_type = 4;
                else frontend_play_sfx(10);
                break;
            case 4: /* Masters */
                if (s_cup_unlock_tier >= 2) cup_type = 5;
                else frontend_play_sfx(10);
                break;
            case 5: /* Ultimate */
                if (s_cup_unlock_tier >= 2) cup_type = 6;
                else frontend_play_sfx(10);
                break;
            case 6: /* Back -> the RACE TYPE list is now a separate screen */
                td5_frontend_set_screen(TD5_SCREEN_RACE_TYPE_MENU);
                break;
            }
            if (cup_type >= 0) {
                s_selected_game_type = cup_type;
                s_race_within_series = 0;
                /* [CUP TRACK SELECT 2026-06-25] New cup → discard any prior
                 * player-chosen track list so the forked picker re-triggers at
                 * car-select (and the faithful schedule path stays the fallback). */
                s_cup_user_active = 0;
                /* [DA-T4 D.3 fix 2026-05-22] orig 0x004171F0 region:
                 *   g_selectedScheduleIndex = g_attractModeTrackIndex;
                 * Seeds the race's schedule index from the attract-mode
                 * preview track. Port previously skipped this — cup races
                 * could start on stale/wrong track. */
                s_selected_track = s_attract_track;
                ConfigureGameTypeFlags();
                s_return_screen = TD5_SCREEN_CAR_SELECTION;
                s_inner_state = 10;
            }
        }
        break;

    case 10: /* Cup sub-menu slide-out -> Car Selection */
        /* [SELECT CUP ANIM 2026-09-12] Arm the timed animation so the shared
         * state-0x14 slide-out actually animates for SELECT CUP. Without this the
         * OUT step reuses the stale slide-in start time, so t is already >=1 and it
         * navigates instantly (no slide-out). Mirrors the top-level state 5. */
        frontend_begin_timed_animation();
        s_anim_tick = 0;
        s_inner_state = 0x14;
        break;

    case 11: /* [DEAD since SELECT CUP promotion 2026-07-27] was the in-screen
              * "back to race-type list" rebuild; BACK now set_screen()s to the
              * RACE TYPE screen. Kept as a defensive no-op rebuild. */
        frontend_reset_buttons();
        s_inner_state = 0;
        break;

    /* --- Return transition --- */
    case 0x14: /* Slide-out animation (~500ms), then navigate */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        }
        break;

    default:
        break;
    }
}

void Screen_OptionsHub(void) {
    switch (s_inner_state) {
    case 0: /* Init */
        frontend_init_return_screen(TD5_SCREEN_OPTIONS_HUB);
        TD5_LOG_D(LOG_TAG, "OptionsHub: init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_anim_complete = 0;

        /* [FIXED 2026-06-01, runtime @0x499c78] rows x=120 y=97 step40 (304-wide); OK (216,377) 96-wide.
         * [NAME MERGE 2026-07-21] PLAYER NAME removed from this hub — the single
         * player identity is the multiplayer NICKNAME, edited on the Multiplayer
         * Options screen. GAME OPTIONS was retired earlier (2026-07-21) into RACE
         * OPTIONS. */
        frontend_create_button(SNK_ControlOptionsButTxt,   120,  97, 0x130, 0x20); /* 0 */
        frontend_create_button(SNK_SoundOptionsButTxt,     120, 137, 0x130, 0x20); /* 1 */
        frontend_create_button(SNK_GraphicsOptionsButTxt,  120, 177, 0x130, 0x20); /* 2 */
        frontend_create_button(SNK_TwoPlayerOptionsButTxt, 120, 217, 0x130, 0x20); /* 3 */
        /* [I18N 2026-07-21] UI-language selector sub-screen. */
        frontend_create_button(TR("LANGUAGE"),             120, 257, 0x130, 0x20); /* 4 */
        /* [round F FF] the MODS list (td5_fe_mods.c). */
        frontend_create_button(TR("MODS"),                 120, 297, 0x130, 0x20); /* 5 */
        frontend_create_button(SNK_OkButTxt,               216, 377, 0x60,  0x20); /* 6 */

        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;

    case 1: /* Present */
    case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 3: /* Slide-in: 39 frames */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;

    case 4: /* Animation stabilize */
    case 5:
        s_inner_state++;
        break;

    case 6: /* Interaction */
        if (s_input_ready && s_button_index >= 0) {
            switch (s_button_index) {
            case 0: s_return_screen = TD5_SCREEN_CONTROL_OPTIONS;    s_inner_state = 7; break;
            case 1: s_return_screen = TD5_SCREEN_SOUND_OPTIONS;      s_inner_state = 7; break;
            case 2: s_return_screen = TD5_SCREEN_DISPLAY_OPTIONS;    s_inner_state = 7; break;
            case 3: s_return_screen = TD5_SCREEN_TWO_PLAYER_OPTIONS; s_inner_state = 7; break;
            case 4: s_return_screen = TD5_SCREEN_LANGUAGE_OPTIONS;   s_inner_state = 7; break;
            case 5: s_return_screen = TD5_SCREEN_MODS;               s_inner_state = 7; break;
            case 6: /* OK -> return to main menu.
                     * PARITY NOTE (audit 2026-05-30): the original 0x0041D890 OK case
                     * commits the option shadows to live globals here (camera =
                     * collisions^1 @0x41dc8e, dynamics @0x41dc82, traffic/cops, and
                     * gRaceDifficultyTier @0x41dc9f). The port uses an equivalent but
                     * DEFERRED model: the option screens edit s_game_option_* directly
                     * and ConfigureGameTypeFlags applies them at race launch (see
                     * td5_frontend.c case 0 of the game-type switch: difficulty->tier,
                     * traffic, cops, collisions, dynamics, checkpoint timers). Race
                     * launch is the sole consumer path, so the user's choices still take
                     * effect without an explicit shadow->live commit here. Adding one
                     * would risk double-application. Left as-is intentionally. */
                s_return_screen = TD5_SCREEN_MAIN_MENU;
                s_inner_state = 7;
                break;
            }
        }
        break;

    case 7: /* Slide-out prep */
        frontend_set_cursor_visible(0);
        frontend_play_sfx(5);
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;

    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;

    case 9: /* Exit */
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

/* [RACE OPTIONS CONSOLIDATION 2026-07-21] Screen_GameOptions was removed — the
 * dynamic RACE OPTIONS screen (Screen_RaceOptions, td5_fe_race.c) is the single
 * game-behaviour surface for every mode, and PLAYER NAME moved to the OPTIONS hub
 * row. Screen table slot [13] is NULL; set_screen redirects stale jumps to the
 * OPTIONS hub. */

/* Recompute the player range from the live CONNECTED-device count ("hot-swap")
 * and re-seed each player's source from the persisted device index, dropping any
 * index that now points at an unplugged device. */
static void ctrl_opts_refresh_devices(void)
{
    int dev_count = td5_input_enumerate_devices();
    int connected, d, n, p;
    if (dev_count < 1) dev_count = 1;
    /* [CONNECTED-ONLY 2026-08-19] The PLAYER selector only reaches players that
     * can actually own an input device, so you can't configure a PLAYER 5 that
     * has nothing plugged in.
     *
     * The cap is the CONNECTED DEVICE count, not the joystick count. An earlier
     * fix removed a cap at `joys` because with N pads you could only reach
     * PLAYER N, which broke "keyboard + pads" setups. Counting the keyboard as
     * the device it is fixes that: 1 keyboard (player 1 only) + one exclusive
     * pad each => N pads reach PLAYER N+1. Unplugged-but-still-enumerated pads
     * are excluded via td5_plat_input_device_is_lost (1-based enum index, same
     * predicate the MP lobby panes use).
     *
     * s_num_human_players is kept as a FLOOR: a player already in the race
     * stays configurable even if their pad dropped out, so a mid-session unplug
     * can't strand them behind an unreachable selector. */
    connected = 1;                       /* device 0 = keyboard, always present */
    for (d = 1; d < dev_count; d++)
        if (!td5_plat_input_device_is_lost(d)) connected++;
    n = connected;
    if (n < s_num_human_players) n = s_num_human_players;
    if (n < 1) n = 1;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    s_ctrl_opts_max_players = n;
    if (s_ctrl_opts_player >= n) s_ctrl_opts_player = n - 1;
    if (s_ctrl_opts_player < 0)  s_ctrl_opts_player = 0;

    for (p = 0; p < TD5_MAX_HUMAN_PLAYERS; p++) {
        int idx = (int)td5_save_get_player_device_index(p);
        if (idx < 0 || idx >= dev_count) idx = 0;   /* unplugged → keyboard */
        td5_input_set_input_source(p, idx);
    }
    TD5_LOG_I(LOG_TAG, "ControlOptions: devices=%d connected=%d humans=%d range=1..%d player=%d",
              dev_count, connected, s_num_human_players,
              s_ctrl_opts_max_players, s_ctrl_opts_player + 1);
}

/* Cycle the selected player's input device by delta. Keyboard (0) is always
 * available + shareable; joysticks (>=1) are exclusive (skip any already taken
 * by another player). */
static void ctrl_opts_cycle_device(int delta)
{
    int dev_count = td5_input_enumerate_devices();
    int src, guard = 0;
    if (dev_count < 1) dev_count = 1;
    src = td5_input_get_input_source(s_ctrl_opts_player);
    do {
        int taken = 0, p;
        src += delta;
        if (src < 0) src = dev_count - 1;
        if (src >= dev_count) src = 0;
        if (src == 0) {
            /* [CHUNK 5] Split-keyboard MP retired: only ONE keyboard, on
             * player 1. Players >=2 must use a controller, so skip past the
             * keyboard entry when they cycle devices. */
            if (s_ctrl_opts_player == 0) break;    /* keyboard: player 1 only */
            continue;                              /* P2+: keep cycling to a controller */
        }
        for (p = 0; p < s_ctrl_opts_max_players; p++) {
            if (p == s_ctrl_opts_player) continue;
            if (td5_input_get_input_source(p) == src) { taken = 1; break; }
        }
        if (!taken) break;
    } while (++guard < dev_count * 2);
    td5_input_set_input_source(s_ctrl_opts_player, src);
    td5_save_set_player_device_index(s_ctrl_opts_player, (uint32_t)src);
    TD5_LOG_I(LOG_TAG, "ControlOptions: player %d device -> %d",
              s_ctrl_opts_player + 1, src);
}

void Screen_ControlOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_CONTROL_OPTIONS);
        TD5_LOG_D(LOG_TAG, "ControlOptions: init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* Controllers.tga icon must be BLACK-color-keyed (orig DDCKEY_SRCBLT @0x412030). */
        s_control_options_surface = frontend_load_tga_ck("Controllers.TGA", "Front End/frontend.zip", TD5_COLORKEY_BLACK);
        /* Hot-swap: re-enumerate devices + refresh range/sources on every entry. */
        ctrl_opts_refresh_devices();
        /* Non-selector rows (labels bake); ◄► arrows drawn by the per-screen
         * dispatch, values by the overlay. PLAYER(0) + CONTROLLER SELECTION(1)
         * cycle on ◄►; CONFIGURE(2) + OK(3) are plain buttons. */
        frontend_reset_buttons();
        /* [SPACING 2026-08-19] Rows were on an 80px pitch, double every other
         * options screen. Use the standard base y=97 / step 40 (OPTIONS hub,
         * GRAPHICS OPTIONS, SOUND OPTIONS, RACE MENU) so this screen matches;
         * OK stays on the shared y=377 footer row. */
        frontend_create_button(SNK_PlayerSelectButTxt,     120,  97, 0x100, 0x20);  /* 0 */
        frontend_create_button(SNK_ControllerSelectButTxt, 120, 137, 0x100, 0x20);  /* 1 */
        frontend_create_button(SNK_ConfigureButTxt,        120, 177, 0x100, 0x20);  /* 2 */
        frontend_create_button(SNK_OkButTxt,               200, 377, 0x60,  0x20);  /* 3 */
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
        s_inner_state = 5;
        break;
    case 5:
        s_inner_state = 6;
        break;
    case 6:
        if (s_input_ready) {
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (active_button == 0 && delta != 0) {
                /* PLAYER selector (wrap within the live range). */
                int n = s_ctrl_opts_player + delta;
                int range = (s_ctrl_opts_max_players > 0) ? s_ctrl_opts_max_players : 1;
                while (n < 0) n += range;
                n %= range;
                s_ctrl_opts_player = n;
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (active_button == 1 && delta != 0) {
                /* CONTROLLER SELECTION device cycle. */
                ctrl_opts_cycle_device(delta);
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == 2) {
                /* CONFIGURE → per-button remap for the selected player. */
                s_ctrl_player = s_ctrl_opts_player;
                s_return_screen = TD5_SCREEN_CONTROLLER_BINDING;
                s_inner_state = 7;
            } else if (s_button_index == 3) {
                /* OK → persist device assignments + return to hub. */
                td5_save_write_config(NULL);
                s_return_screen = TD5_SCREEN_OPTIONS_HUB;
                s_inner_state = 7;
            }
        }
        break;
    case 7: /* Prep slide-out */
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

/* [I18N 2026-07-21] LANGUAGE options sub-screen: one ◄► selector row cycling
 * the UI language (ENGLISH / ESPAÑOL (AR), td5_i18n.c) + OK. The switch applies
 * live: the catalog reloads and this screen's own buttons rebuild in place so
 * the labels refresh; every other screen re-TR()s its labels on next entry. */
static void lang_opts_create_buttons(void)
{
    frontend_reset_buttons();
    frontend_create_button(TR("LANGUAGE"), 120,  97, 0x100, 0x20);  /* 0: ◄► selector */
    frontend_create_button(SNK_OkButTxt,   200, 377, 0x60,  0x20);  /* 1 */
}

void frontend_render_language_options_overlay(float sx, float sy)
{
    if (!s_anim_complete) return;
    frontend_draw_value_centered(sx, sy, 97 + 6,
                                 td5_i18n_language_name(td5_i18n_language()),
                                 0xFFFFFFFF);
}

void Screen_LanguageOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_LANGUAGE_OPTIONS);
        TD5_LOG_D(LOG_TAG, "LanguageOptions: init (lang=%d)", td5_i18n_language());
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        lang_opts_create_buttons();
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
    case 5:
        s_inner_state++;
        break;
    case 6:
        if (s_input_ready) {
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (active_button == 0 && delta != 0) {
                int lang = td5_i18n_language() + delta;
                while (lang < 0) lang += TD5_LANG_COUNT;
                lang %= TD5_LANG_COUNT;
                /* A missing/bad catalog falls back to English inside set_language;
                 * mirror whatever actually stuck into the persisted knob. */
                td5_i18n_set_language(lang);
                g_td5.ini.language = td5_i18n_language();
                td5_ini_persist_options();
                /* Rebuild this screen's buttons in place so the row caption
                 * switches language immediately (labels are copied at create). */
                lang_opts_create_buttons();
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == 1) {
                /* OK → back to the options hub. */
                s_return_screen = TD5_SCREEN_OPTIONS_HUB;
                s_inner_state = 7;
            }
        }
        break;
    case 7:
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8:
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

/* ========================================================================
 * [RT2 P8] LIGHTING OPTIONS sub-screen — per-feature RT tiers (see
 * docs/plans/RT_LIGHTING2_PLAN.md Phase 8). Reached from PERFORMANCE's
 * "LIGHTING OPTIONS" nav row (round UA; it was a GRAPHICS OPTIONS row before);
 * OK and BACK return to PERFORMANCE. 10 ◄► selector rows + OK.
 * Since round UA every row applies LIVE (next rendered frame): see the
 * td5_rt_opt_* getters in td5_rt.c.
 * Row 0 (LIGHTING QUALITY) is the master and is live even at LOW (greyed only
 * when no DXR device); rows 1..7 are HIGH-only features, greyed/inert at LOW.
 * L/R writes g_td5.ini.rt_* + persists; the tier->env-knob mapping is applied
 * by td5_rt_apply_lighting_options() (env-cached knobs take effect next race).
 *
 * [GFXOPT] Rows 8..9 (CAR LIGHTS, LEGACY SHADOWS) are quality-STRIPPING toggles
 * and are deliberately live at LOW as well as HIGH -- they exist to shed cost on
 * a weak machine, which is exactly the LOW case, so they must NOT inherit the
 * rows-1..7 "greyed unless RT" rule. See lo_row_active().
 * ==================================================================== */
#define LO_BASE_Y 74
#define LO_STEP_Y 36
#define LO_ROWS   10

static const char *const k_lo_labels[LO_ROWS] = {
    "LIGHTING QUALITY", "SHADOW QUALITY", "SHADOW DETAIL", "REFLECTIONS",
    "REFLECTION RANGE", "GLOBAL ILLUM.",  "SUN & SKY",     "LIGHTS",
    "CAR LIGHTS",       "LEGACY SHADOWS"
};
static const char *const k_lo_lowhigh[] = { "LOW", "HIGH" };
static const char *const k_lo_shadowq[] = { "LOW", "MEDIUM", "HIGH" };
static const int         k_lo_shadow_rays[] = { 1, 4, 8 };
static const char *const k_lo_halffull[] = { "HALF", "FULL" };
static const char *const k_lo_refl[]    = { "OFF", "HALF", "FULL" };
static const char *const k_lo_range[]   = { "NEAR", "FAR", "UNLIMITED" };
static const char *const k_lo_gi[]      = { "OFF", "LOW", "HIGH" };
static const char *const k_lo_sun[]     = { "CLASSIC", "AUTO" };
static const char *const k_lo_lights[]  = { "BASIC", "REALISTIC" };
static const char *const k_lo_offon[]   = { "OFF", "ON" };   /* [GFXOPT] rows 8..9 */

static const char *const *lo_row_opts(int row, int *count)
{
    switch (row) {
    case 0: *count = 2; return k_lo_lowhigh;
    case 1: *count = 3; return k_lo_shadowq;
    case 2: *count = 2; return k_lo_halffull;
    case 3: *count = 3; return k_lo_refl;
    case 4: *count = 3; return k_lo_range;
    case 5: *count = 3; return k_lo_gi;
    case 6: *count = 2; return k_lo_sun;
    case 7: *count = 2; return k_lo_lights;
    case 8: *count = 2; return k_lo_offon;   /* [GFXOPT] CAR LIGHTS     */
    case 9: *count = 2; return k_lo_offon;   /* [GFXOPT] LEGACY SHADOWS */
    }
    *count = 0; return NULL;
}

static int lo_row_index(int row)
{
    switch (row) {
    case 0: return g_td5.ini.lighting_quality ? 1 : 0;
    case 1: { int r = g_td5.ini.rt_shadow_rays; return r <= 1 ? 0 : (r <= 4 ? 1 : 2); }
    case 2: return g_td5.ini.rt_shadow_res ? 1 : 0;
    case 3: return g_td5.ini.rt_reflection_q;
    case 4: return g_td5.ini.rt_reflection_rng;
    case 5: return g_td5.ini.rt_gi_quality;
    case 6: return g_td5.ini.rt_sun_probe ? 1 : 0;
    case 7: return g_td5.ini.rt_light_quality ? 1 : 0;
    /* [GFXOPT] Both read as plain ON/OFF. Note LEGACY SHADOWS is shown in its
     * OWN sense (ON = legacy quad), NOT inverted into the TD5RE_SHADOW_RAYCAST
     * sense the renderer uses -- the inversion lives in shadow_raycast_enabled(). */
    case 8: return g_td5.ini.car_lights     ? 1 : 0;
    case 9: return g_td5.ini.legacy_shadows ? 1 : 0;
    }
    return 0;
}

/* Row 0 is the LIGHTING QUALITY master (live whenever a DXR device exists);
 * rows 1..7 are HIGH-only features, inert (greyed) unless RT is actually
 * running; rows 8..9 ([GFXOPT] CAR LIGHTS / LEGACY SHADOWS) gate code paths that
 * exist in BOTH tiers, so they are always live -- greying them at LOW would hide
 * them exactly where a user needs to strip cost. */
static int lo_row_active(int row)
{
    if (row == 0) return td5_rt_available();
    if (row >= 8) return 1;
    return td5_rt_active();
}

static void lo_row_apply(int row, int delta)
{
    int cnt; lo_row_opts(row, &cnt);
    if (cnt <= 0) return;
    int idx = lo_row_index(row) + delta;
    while (idx < 0) idx += cnt;
    idx %= cnt;
    switch (row) {
    case 0: g_td5.ini.lighting_quality = idx; td5_rt_set_quality(idx); break;
    case 1: g_td5.ini.rt_shadow_rays   = k_lo_shadow_rays[idx];        break;
    case 2: g_td5.ini.rt_shadow_res    = idx;                          break;
    case 3: g_td5.ini.rt_reflection_q  = idx;                          break;
    case 4: g_td5.ini.rt_reflection_rng= idx;                          break;
    case 5: g_td5.ini.rt_gi_quality    = idx;                          break;
    case 6: g_td5.ini.rt_sun_probe     = idx;                          break;
    case 7: g_td5.ini.rt_light_quality = idx;                          break;
    /* [GFXOPT] Both apply LIVE (no restart, unlike the env-cached rt_* tiers).
     * Car lights latch through the light-registry setter because td5_light.c
     * owns that flag and never reads g_td5.ini; legacy shadows needs no setter
     * because shadow_raycast_enabled() loads the INI field on every call. */
    case 8: g_td5.ini.car_lights     = idx; td5_light_set_car_lights(idx); break;
    case 9: g_td5.ini.legacy_shadows = idx;                                break;
    }
}

static void lighting_opts_create_buttons(void)
{
    frontend_reset_buttons();
    for (int r = 0; r < LO_ROWS; r++)
        frontend_create_button(k_lo_labels[r], 120, LO_BASE_Y + LO_STEP_Y * r, 0x130, 0x20);
    frontend_create_button(SNK_OkButTxt, 200, LO_BASE_Y + LO_STEP_Y * LO_ROWS, 0x60, 0x20); /* row 8 = OK */
}

void frontend_render_lighting_options_overlay(float sx, float sy)
{
    if (!s_anim_complete) return;
    for (int r = 0; r < LO_ROWS; r++) {
        int cnt; const char *const *opts = lo_row_opts(r, &cnt);
        if (!opts) continue;
        unsigned col = lo_row_active(r) ? 0xFFFFFFFF : 0xFF6A6A6A;  /* grey = inert (LOW / no DXR) */
        frontend_draw_value_centered(sx, sy, LO_BASE_Y + LO_STEP_Y * r + 6,
                                     opts[lo_row_index(r)], col);
    }
}

void Screen_LightingOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_LIGHTING_OPTIONS);
        TD5_LOG_D(LOG_TAG, "LightingOptions: init (quality=%d dxr=%d)",
                  g_td5.ini.lighting_quality, td5_rt_available());
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        lighting_opts_create_buttons();
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
    case 5:
        s_inner_state++;
        break;
    case 6:
        if (s_input_ready) {
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (active_button >= 0 && active_button < LO_ROWS && delta != 0) {
                if (active_button == 0 && !td5_rt_available()) {
                    frontend_play_sfx(10);          /* locked: no DXR device */
                } else if (lo_row_active(active_button)) {
                    lo_row_apply(active_button, delta);
                    td5_ini_persist_options();
                    /* [round UA] every row is live (td5_rt_opt_* getters);
                     * this only logs the new state. */
                    td5_rt_apply_lighting_options();
                    frontend_play_sfx(2);
                    s_inner_state = 4;
                } else {
                    frontend_play_sfx(10);          /* HIGH-only row inert at LOW */
                }
            } else if (s_button_index == LO_ROWS) {
                /* OK -> persist + back to PERFORMANCE (round UA: its parent). */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_PERFORMANCE_OPTIONS;
                s_inner_state = 7;
            }
        }
        break;
    case 7:
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8:
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

/* ====================================================================
 * [LOW-END PERF 2026-09-12, split 2026-09-29] CUSTOM PERFORMANCE sub-screen.
 *
 * This is the original PERFORMANCE screen's per-knob list. Since the
 * 2026-09-29 preset rework it lives one level deeper: PERFORMANCE (screen 53)
 * is the short preset page and its "CUSTOM ->" row lands here (screen 54);
 * BACK/OK return to PERFORMANCE.
 *
 * Row 0 is the LOW-END PRESET action (Enter sets every row to its cheapest
 * choice); rows 1..9 are ◄► selectors; row PC_ROWS is OK.
 *
 * Every row is wired to a real render gate that genuinely skips work (see the
 * per-row notes). Most apply LIVE (read g_td5.ini each frame / have a live
 * setter); RENDER SCALE and FOLIAGE AA are read by the D3D12 backend at device
 * create, so they take effect on the next launch (persisted immediately).
 * Defaults reproduce today's look, so shipping this screen changes nothing until
 * the user opts in.
 *
 * [LAYOUT 2026-09-29] Buttons are FE_MENU_BTN_X / FE_MENU_BTN_W (120 / 0xE0)
 * per FRONTEND_SCREEN_GUIDE.md, and the value text is LEFT-justified at x=348
 * (the guide's selector-row rule) instead of centred in the old floating
 * 224px value panel at 506 — with 0x130-wide buttons the frame ran to x=424
 * and overlapped that column. Labels were shortened to fit 224px rather than
 * widening the column, which the guide forbids.
 * ==================================================================== */
#define PO_BASE_Y 74
#define PO_STEP_Y 36
#define PC_ROWS   10   /* rows 0..9 (0 = LOW-END PRESET action); OK is row PC_ROWS */
#define PO_ROWS   PC_ROWS
/* Selector-row value column, shared by both performance screens. Matches the
 * RACE OPTIONS overlay (td5_frontend.c) so the two read identically. */
#define PERF_VALUE_X     348.0f
#define PERF_VALUE_SCALE 0.8f

static const char *const k_po_labels[PC_ROWS] = {
    "LOW-END PRESET", "RENDER SCALE", "DRAW DISTANCE", "DYNAMIC LIGHTS",
    "CAR SHADOWS",    "SUN SHADOWS",  "REFLECTIONS",   "PARTICLES",
    "BILLBOARDS",     "FOLIAGE AA"
};
static const char *const k_po_scale[]   = { "50%", "75%", "100%" };   /* -> render_scale */
static const char *const k_po_drawdist[] = { "LOW", "MEDIUM", "HIGH", "FULL" }; /* 25/50/75/100 */
static const char *const k_po_offon[]   = { "OFF", "ON" };
static const char *const k_po_carshadow[] = { "OFF", "QUAD", "CONFORMING" };

/* Draw-distance percentage for each DRAW DISTANCE index (LOW..FULL). */
static const int k_po_drawdist_pct[] = { 25, 50, 75, 100 };

static const char *const *po_row_opts(int row, int *count)
{
    switch (row) {
    case 1: *count = 3; return k_po_scale;      /* RENDER SCALE */
    case 2: *count = 4; return k_po_drawdist;   /* DRAW DISTANCE */
    case 3: *count = 2; return k_po_offon;      /* DYNAMIC LIGHTS */
    case 4: *count = 3; return k_po_carshadow;  /* CAR SHADOWS */
    case 5: *count = 2; return k_po_offon;      /* SUN SHADOWS */
    case 6: *count = 2; return k_po_offon;      /* REFLECTIONS */
    case 7: *count = 2; return k_po_offon;      /* PARTICLES & WEATHER */
    case 8: *count = 2; return k_po_offon;      /* WORLD BILLBOARDS */
    case 9: *count = 2; return k_po_offon;      /* FOLIAGE AA */
    }
    *count = 0; return NULL;                     /* row 0 = action, no options */
}

/* Map the persisted view-distance fraction (0..1) onto the nearest DRAW DISTANCE
 * index (0=LOW .. 3=FULL). */
static int po_drawdist_index(void)
{
    int pct = (int)(td5_save_get_view_distance() * 100.0f + 0.5f);
    int best = 3, bestd = 1000, i;
    for (i = 0; i < 4; i++) {
        int d = pct - k_po_drawdist_pct[i]; if (d < 0) d = -d;
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

static int po_row_index(int row)
{
    switch (row) {
    case 1: return (g_td5.ini.render_scale >= 100) ? 2 : (g_td5.ini.render_scale >= 75 ? 1 : 0);
    case 2: return po_drawdist_index();
    case 3: return g_td5.ini.lighting_enabled ? 1 : 0;
    case 4: return (g_td5.ini.car_shadows < 0 || g_td5.ini.car_shadows > 2) ? 2 : g_td5.ini.car_shadows;
    case 5: return g_td5.ini.sun_shadows ? 1 : 0;
    case 6: return g_td5.ini.reflections ? 1 : 0;
    case 7: return g_td5.ini.vfx_enabled ? 1 : 0;
    case 8: return g_td5.ini.world_billboards ? 1 : 0;
    case 9: return g_td5.ini.foliage_aa ? 1 : 0;
    }
    return 0;
}

static void po_row_apply(int row, int delta)
{
    int cnt; po_row_opts(row, &cnt);
    if (cnt <= 0) return;
    {
        int idx = po_row_index(row) + delta;
        while (idx < 0) idx += cnt;
        idx %= cnt;
        switch (row) {
        case 1: /* RENDER SCALE: idx 0/1/2 -> 50/75/100 (applies next launch) */
            g_td5.ini.render_scale = (idx == 0) ? 50 : (idx == 1 ? 75 : 100);
            break;
        case 2: /* DRAW DISTANCE (live; persisted as [Display] ViewDistance by
                 * td5_ini_persist_options, called right after this apply) */
            td5_save_set_view_distance((float)k_po_drawdist_pct[idx] / 100.0f);
            break;
        case 3: /* DYNAMIC LIGHTS (live) */
            g_td5.ini.lighting_enabled = idx; td5_light_set_enabled(idx);
            break;
        case 4: /* CAR SHADOWS: 0 off / 1 quad / 2 conforming (live). Keep
                 * legacy_shadows in sync so shadow_raycast_enabled() picks the
                 * quad vs blob without a second knob. */
            g_td5.ini.car_shadows = idx;
            g_td5.ini.legacy_shadows = (idx == 1) ? 1 : 0;
            break;
        case 5: /* SUN SHADOWS (live setter; full effect next race) */
            g_td5.ini.sun_shadows = idx; td5_light2_set_sun_shadows(idx);
            break;
        case 6: /* REFLECTIONS / SSR (live setter; full effect next race) */
            g_td5.ini.reflections = idx; td5_light2_set_reflections(idx);
            break;
        case 7: g_td5.ini.vfx_enabled = idx; break;      /* live gate */
        case 8: g_td5.ini.world_billboards = idx; break; /* live gate */
        case 9: g_td5.ini.foliage_aa = idx; break;       /* applies next launch */
        }
    }
}

/* LOW-END PRESET: set every row to its cheapest choice. Live knobs apply now;
 * RENDER SCALE + FOLIAGE AA are picked up by the backend on the next launch. */
static void performance_apply_low_end_preset(void)
{
    g_td5.ini.render_scale     = 50;
    td5_save_set_view_distance(0.25f);
    g_td5.ini.lighting_enabled = 0; td5_light_set_enabled(0);
    g_td5.ini.car_shadows      = 0;
    g_td5.ini.legacy_shadows   = 0;
    g_td5.ini.sun_shadows      = 0; td5_light2_set_sun_shadows(0);
    g_td5.ini.reflections      = 0; td5_light2_set_reflections(0);
    g_td5.ini.wet_roads        = 0; td5_light2_set_wet_roads(0);
    g_td5.ini.vfx_enabled      = 0;
    g_td5.ini.world_billboards = 0;
    g_td5.ini.foliage_aa       = 0;
    TD5_LOG_I(LOG_TAG, "LOW-END PRESET applied (scale=50 viewdist=25 lights/shadows/"
              "refl/vfx/billboards/foliageAA off)");
}

int td5_performance_custom_row_count(void) { return PC_ROWS; }

static void performance_custom_create_buttons(void)
{
    frontend_reset_buttons();
    for (int r = 0; r < PC_ROWS; r++)
        frontend_create_button(k_po_labels[r], FE_MENU_BTN_X, PO_BASE_Y + PO_STEP_Y * r,
                               FE_MENU_BTN_W, FE_MENU_BTN_H);
    frontend_create_button(SNK_OkButTxt, 200, PO_BASE_Y + PO_STEP_Y * PC_ROWS, 0x60, 0x20);
}

void frontend_render_performance_custom_overlay(float sx, float sy)
{
    if (!s_anim_complete) return;
    /* Row 0 (LOW-END PRESET) is an action; rows 1..9 show their current value,
     * LEFT-justified at x=348 per FRONTEND_SCREEN_GUIDE.md's selector-row rule. */
    for (int r = 1; r < PC_ROWS; r++) {
        int cnt; const char *const *opts = po_row_opts(r, &cnt);
        if (!opts) continue;
        fe_draw_text(PERF_VALUE_X * sx, (float)(PO_BASE_Y + PO_STEP_Y * r + 6) * sy,
                     td5_tr(opts[po_row_index(r)]), 0xFFFFFFFFu,
                     sx * PERF_VALUE_SCALE, sy * PERF_VALUE_SCALE);
    }
}

void Screen_PerformanceCustom(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_PERFORMANCE_CUSTOM);
        TD5_LOG_D(LOG_TAG, "PerformanceCustom: init (scale=%d viewdist=%.2f)",
                  g_td5.ini.render_scale, td5_save_get_view_distance());
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        performance_custom_create_buttons();
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
    case 5:
        s_inner_state++;
        break;
    case 6:
        if (s_input_ready) {
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (s_button_index == 0) {
                /* LOW-END PRESET action row: Enter applies the whole preset. */
                performance_apply_low_end_preset();
                td5_ini_persist_options();
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (active_button >= 1 && active_button < PC_ROWS && delta != 0) {
                po_row_apply(active_button, delta);
                td5_ini_persist_options();
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == PC_ROWS) {
                /* OK -> persist + back up to PERFORMANCE (not GRAPHICS OPTIONS:
                 * this screen is now one level deeper). */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_PERFORMANCE_OPTIONS;
                s_inner_state = 7;
            }
        }
        break;
    case 7:
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8:
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

/* ====================================================================
 * [PERF PRESETS 2026-09-29] PERFORMANCE screen (the short preset page).
 *
 * Reached from GRAPHICS OPTIONS via the "PERFORMANCE ->" nav row; BACK/OK
 * return there. Five rows:
 *   0 AUTO-SELECT      action  — probe the GPU/CPU and pick both tiers
 *   1 GRAPHICS QUALITY ◄►      — LOW / MEDIUM / HIGH / ULTRA (raster knobs)
 *   2 LIGHTING         ◄►      — LOW / MEDIUM / HIGH / ULTRA (the RT stack)
 *   3 LIGHTING OPTIONS nav     — per-feature RT rows (screen 51) [round UA,
 *                                moved here from GRAPHICS OPTIONS]
 *   4 CUSTOM ->        nav     — the per-knob list (screen 54)
 *   5 OK
 *
 * The two tier rows read back from the live g_td5.ini state, so a player who
 * changes one knob in CUSTOM sees the row fall to "CUSTOM" — the preset is a
 * shortcut, not a separate mode with its own stored value.
 *
 * WHY LIGHTING gets its own row: measured on an RTX 5070 Ti (Moscow, 5
 * opponents, dev build, [Logging] Profile=1, MinLevel=0), dropping LIGHTING
 * HIGH -> LOW moved the frame from 14.12 ms to 9.81 ms (71 -> 102 fps) with the
 * "present" zone going 7.98 -> 4.64 ms. It is the single biggest GPU lever in
 * the build and it shipped defaulted to HIGH.
 *
 * Layout per FRONTEND_SCREEN_GUIDE.md: x=FE_MENU_BTN_X, w=FE_MENU_BTN_W,
 * base y 97 pitch 40 (same as the GRAPHICS OPTIONS column above it), value
 * text LEFT-justified at x=348, ◄► from the shared post-button pass.
 * ==================================================================== */
#define PP_BASE_Y 97
#define PP_STEP_Y 40
enum { PP_ROW_AUTO = 0, PP_ROW_GFX, PP_ROW_LIGHT, PP_ROW_LIGHT_OPTS, PP_ROW_CUSTOM, PP_ROWS };

/* [LAYOUT] "GRAPHICS QUALITY" overflowed the 224px frame into the ◄► arrow
 * zone (verified by framedump 2026-09-30). FRONTEND_SCREEN_GUIDE.md: shorten
 * the label, never widen the column -- and "GRAPHICS" reads fine as the pair
 * to "LIGHTING". */
static const char *const k_pp_labels[PP_ROWS] = {
    "AUTO-SELECT", "GRAPHICS", "LIGHTING", "LIGHTING OPTIONS", "CUSTOM"
};

int td5_performance_first_selector_row(void) { return PP_ROW_GFX; }
int td5_performance_last_selector_row(void)  { return PP_ROW_LIGHT; }

/* Cycle one tier row. A row currently reading CUSTOM snaps to the tier it is
 * closest to in spirit -- LOW when stepping down, HIGH when stepping up -- so a
 * player who wandered into CUSTOM can always get back onto the ladder. */
static void pp_row_apply(int row, int delta)
{
    int cur = (row == PP_ROW_GFX) ? td5_perf_graphics_tier() : td5_perf_lighting_tier();
    int next;
    if (cur < 0) next = (delta > 0) ? TD5_QTIER_HIGH : TD5_QTIER_LOW;
    else {
        next = cur + delta;
        while (next < 0) next += TD5_QTIER_COUNT;
        next %= TD5_QTIER_COUNT;
    }
    if (row == PP_ROW_GFX) td5_perf_apply_graphics_tier(next, 1);
    else                   td5_perf_apply_lighting_tier(next, 1);
    TD5_LOG_I(LOG_TAG, "PERFORMANCE: %s -> %s",
              k_pp_labels[row], td5_perf_tier_name(next));
}

static void performance_opts_create_buttons(void)
{
    frontend_reset_buttons();
    for (int r = 0; r < PP_ROWS; r++)
        frontend_create_button(TR(k_pp_labels[r]), FE_MENU_BTN_X, PP_BASE_Y + PP_STEP_Y * r,
                               FE_MENU_BTN_W, FE_MENU_BTN_H);
    frontend_create_button(SNK_OkButTxt, 200, PP_BASE_Y + PP_STEP_Y * PP_ROWS, 0x60, 0x20);
}

void frontend_render_performance_options_overlay(float sx, float sy)
{
    if (!s_anim_complete) return;
    /* Rows 1..2 show their tier; row 3 (CUSTOM) shows the nav arrow marker so it
     * reads as "goes somewhere" rather than "has a value". */
    for (int r = PP_ROW_GFX; r <= PP_ROW_LIGHT; r++) {
        int tier = (r == PP_ROW_GFX) ? td5_perf_graphics_tier() : td5_perf_lighting_tier();
        fe_draw_text(PERF_VALUE_X * sx, (float)(PP_BASE_Y + PP_STEP_Y * r + 6) * sy,
                     td5_tr(td5_perf_tier_name(tier)), 0xFFFFFFFFu,
                     sx * PERF_VALUE_SCALE, sy * PERF_VALUE_SCALE);
    }
    fe_draw_text(PERF_VALUE_X * sx, (float)(PP_BASE_Y + PP_STEP_Y * PP_ROW_LIGHT_OPTS + 6) * sy,
                 ">", 0xFF8890A0u, sx * PERF_VALUE_SCALE, sy * PERF_VALUE_SCALE);
    fe_draw_text(PERF_VALUE_X * sx, (float)(PP_BASE_Y + PP_STEP_Y * PP_ROW_CUSTOM + 6) * sy,
                 ">", 0xFF8890A0u, sx * PERF_VALUE_SCALE, sy * PERF_VALUE_SCALE);
    {   /* [round F FC item 4] the stored lighting benchmark: what it measured and picked */
        int bt = -1; float bm = -1.0f, bh = -1.0f;
        if (td5_rt_bench_last(&bt, &bm, &bh) && bt >= 0) {
            char line[96];
            /* [round H HD] + the frame rate it aimed at (the monitor's refresh, td5_rt_bench_target_hz) */
            snprintf(line, sizeof line, "%s: %s  %s %d FPS  (%.1f / %.1f MS)", td5_tr("LIGHTING MEASURED"),
                     td5_tr(td5_perf_tier_name(bt)), td5_tr("FOR"), td5_rt_bench_target_hz(), (double)bm, (double)bh);
            fe_draw_text((float)FE_MENU_BTN_X * sx, (float)(PP_BASE_Y + PP_STEP_Y * (PP_ROWS + 1) + 6) * sy,
                         line, 0xFF8890A0u, sx * PERF_VALUE_SCALE, sy * PERF_VALUE_SCALE);
        }
    }
}

void Screen_PerformanceOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_PERFORMANCE_OPTIONS);
        TD5_LOG_D(LOG_TAG, "PerformanceOptions: init (gfx tier=%d lighting tier=%d)",
                  td5_perf_graphics_tier(), td5_perf_lighting_tier());
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        performance_opts_create_buttons();
        s_anim_complete = 0;
        frontend_begin_timed_animation();
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3:
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
    case 5:
        s_inner_state++;
        break;
    case 6:
        if (s_input_ready) {
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (s_button_index == PP_ROW_AUTO) {
                /* AUTO-SELECT: re-probe and apply both tiers live. [round F FC item 4] On a ray-tracing GPU
                 * the LIGHTING tier is then MEASURED: a ~10 s benchmark race (td5_rt_bench.c) that lands back
                 * here with the tier that fits (TD5RE_RT_BENCH_BUTTON=0 = the name-based tier only). */
                td5_perf_auto_select(1);
                td5_ini_persist_options();
                frontend_play_sfx(3);
                if (td5_rt_available() && td5_env_int("TD5RE_RT_BENCH_BUTTON", 1, 0, 1))
                    td5_rt_bench_request(TD5_SCREEN_PERFORMANCE_OPTIONS);
                s_inner_state = 4;
            } else if ((active_button == PP_ROW_GFX || active_button == PP_ROW_LIGHT) && delta != 0) {
                pp_row_apply(active_button, delta);
                td5_ini_persist_options();
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == PP_ROW_LIGHT_OPTS) {
                /* [round UA] LIGHTING OPTIONS -> per-feature RT rows; its OK
                 * and BACK come back here. */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_LIGHTING_OPTIONS;
                frontend_play_sfx(3);
                s_inner_state = 7;
            } else if (s_button_index == PP_ROW_CUSTOM) {
                /* CUSTOM -> the per-knob list; its OK comes back here. */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_PERFORMANCE_CUSTOM;
                frontend_play_sfx(3);
                s_inner_state = 7;
            } else if (s_button_index == PP_ROWS) {
                /* OK -> persist + back to GRAPHICS OPTIONS. */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_DISPLAY_OPTIONS;
                s_inner_state = 7;
            }
        }
        break;
    case 7:
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8:
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    }
}

void Screen_SoundOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_SOUND_OPTIONS);
        TD5_LOG_D(LOG_TAG, "SoundOptions: init");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* [CONFIRMED @ 0x0041EA90] SFX-mode icon source is Controllers.tga (64x224 =
         * 7 rows of 64x32), blitted at row (sfx_mode+4): modes 0/1/2 -> rows 4/5/6.
         * Replaces the prior 2-state Stereo.tga/Mono.tga pair, which could not render
         * a distinct icon for the 3rd (surround) mode. */
        /* [FIXED 2026-06-01] black-color-keyed like the Control Options icon (was opaque
         * black box). Controllers.tga background is black; key it transparent. */
        s_sound_volumebox_surface  = frontend_load_tga("VolumeBox.tga", "Front End/frontend.zip");
        s_sound_volumefill_surface = frontend_load_tga("VolumeFill.tga","Front End/frontend.zip");
        /* [PORT REWORK 2026-06-05 / S15] SFX Mode row (was 120,97 + the
         * Controllers.tga icon load) removed. Remaining rows reflowed up one
         * slot, keeping their original 40/80/80 spacing:
         *   SFX Volume 97, Music Volume 137, Music Test 217, OK 297.
         * [SOUND OPTIONS RADIO / 2026-09-08] MUSIC VOLUME row removed at the
         * user's request; the screen now carries SFX VOLUME (97), RADIO VOLUME
         * (137) and RADIO STATION (177) on the standard 40px step. OK sits at
         * 303 to clear the three-line radio details block at 215/239/263:
         * MEASURED from a framedump, the menu font's line height is ~24px, so
         * an earlier attempt at 14px spacing overlapped both itself and OK.
         * RADIO VOLUME/STATION are port-only rows (the internet radio has no
         * original counterpart) so they use TR() rather than a baked SNK_
         * label. Indices come from the shared SND_BTN_* enum. */
        frontend_create_button(SNK_SfxVolumeButTxt,     120,  97, 0x100, 0x20); /* SND_BTN_SFX */
        frontend_create_button(TR("RADIO VOLUME"),      120, 137, 0x100, 0x20); /* SND_BTN_RADIO */
        frontend_create_button(TR("RADIO STATION"),     120, 177, 0x100, 0x20); /* SND_BTN_STATION */
        /* [CHUNK 5] MUSIC TEST screen removed (no use). */
        frontend_create_button(SNK_OkButTxt,            200, 303, 0x60,  0x20); /* SND_BTN_OK */
        s_anim_tick = 0;
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3: /* Slide-in (~1200ms) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4: case 5:
        /* Render volume bars */
        s_inner_state = 6;
        break;
    case 6:
        if (s_input_ready) {
            int delta = frontend_option_delta();
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            /* [PORT REWORK 2026-06-05 / S15] SFX Mode row removed.
             * [SOUND OPTIONS RADIO / 2026-09-08] MUSIC VOLUME row removed too;
             * the sliders are now button 0 (SFX) and button 1 (Radio). */
            if (delta != 0 && active_button >= SND_BTN_SFX &&
                active_button <= SND_BTN_LAST_SELECTOR) {
                if (active_button == SND_BTN_SFX) {
                    /* SFX volume. REG-2 fix 2026-05-22: orig step is delta * 10. */
                    s_sound_option_sfx_volume += delta * 10;
                    if (s_sound_option_sfx_volume < 0) s_sound_option_sfx_volume = 0;
                    if (s_sound_option_sfx_volume > 100) s_sound_option_sfx_volume = 100;
                    td5_save_set_sfx_volume(s_sound_option_sfx_volume);
                    td5_sound_set_sfx_volume(s_sound_option_sfx_volume);
                } else { /* SND_BTN_RADIO: internet-radio output volume */
                    /* Same 10% step as the other two rows. Applied live so the
                     * player hears the change while the stream is running.
                     * Goes through the sound seam (not td5_radio_* directly)
                     * to match the pause-menu RADIO slider. */
                    s_sound_option_radio_volume += delta * 10;
                    if (s_sound_option_radio_volume < 0) s_sound_option_radio_volume = 0;
                    if (s_sound_option_radio_volume > 100) s_sound_option_radio_volume = 100;
                    td5_sound_set_radio_volume(s_sound_option_radio_volume);
                }
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == SND_BTN_STATION) {
                /* [SOUND OPTIONS RADIO] Enter opens the station-URL editor
                 * (drawn in the value overlay with the format hint; state 10
                 * ticks it to confirm/cancel). */
                td5_radio_url_edit_begin();
                s_inner_state = 10;
            } else if (s_button_index == SND_BTN_OK) { /* OK */
                /* Persist sound options to td5re.ini so they survive a relaunch
                 * (see PART B note in Screen_GameOptions). Volume changes already
                 * applied live via td5_save_set_*; sync the committed values into
                 * g_td5.ini and write them back. [PART B 2026-06-02]
                 * sfx_mode is no longer user-editable here (row removed) but is
                 * still written so its loaded value is preserved across the save.
                 * [2026-09-08] music_volume is now in that same category: its
                 * row was removed, but it is still seeded from the INI and
                 * written back here, so removing the row does NOT reset the
                 * player's music level (and the pause-menu slider still
                 * edits it). Dropping this line would zero it on first OK. */
                g_td5.ini.sfx_mode     = s_sound_option_sfx_mode;
                g_td5.ini.sfx_volume   = s_sound_option_sfx_volume;
                g_td5.ini.music_volume = s_sound_option_music_volume;
                /* [SOUND OPTIONS RADIO] RadioVolume commits with the rest.
                 * RadioURL is NOT written here -- the station editor persists
                 * it on its own confirm (it has to, to reconnect the worker),
                 * so re-writing it on OK would only risk clobbering it. */
                g_td5.ini.radio_volume = s_sound_option_radio_volume;
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_OPTIONS_HUB;
                s_inner_state = 7;
            }
        }
        break;
    case 7: /* Prep slide-out */
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            s_inner_state = 9;
        }
        break;
    case 9:
        td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        break;
    case 10: /* [SOUND OPTIONS RADIO] station-URL editor active -- tick to
              * confirm (validate + persist [Audio]RadioURL + reconnect the
              * worker) or cancel. Stays in 10 while a rejected URL is on
              * screen so the player can correct it. */
        if (td5_radio_url_edit_tick())
            s_inner_state = 4;   /* redraw values */
        break;
    }
}

void Screen_DisplayOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_DISPLAY_OPTIONS);
        TD5_LOG_D(LOG_TAG, "DisplayOptions: init (display_mode_index=%d, count=%d)",
                  s_display_mode_index, s_display_mode_count);
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* [S01 Display options 2026-06-04] 6 option rows + OK. The discrete
         * Resolution row was removed — the window is now freely resizable
         * (drag the border / maximize, or pick Borderless/Fullscreen via Display
         * Mode), so a fixed resolution list is redundant. Labels are overridden
         * by frontend_refresh_display_option_labels (the SNK arg is a placeholder).
         * Rows top-to-bottom:
         *   0 Display Mode  1 VSync  2 Fogging
         *   3 Speed Readout 4 Show FPS  5 Camera Damping  6 OK
         * PARITY NOTE (audit 2026-05-30): orig 0x00420484 makes Fogging a DISABLED
         * preview button when DXD3D::CanFog()!=1; the D3D11 backend always supports
         * fog so the faithful result is an always-live Fogging row. */
        frontend_create_button(SNK_ResolutionButTxt,    120,  97, 0x120, 0x20); /* Display Mode */
        frontend_create_button(SNK_FoggingButTxt,       120, 137, 0x120, 0x20); /* VSync */
        frontend_create_button(SNK_FoggingButTxt,       120, 177, 0x120, 0x20); /* Fogging */
        frontend_create_button(SNK_SpeedReadoutButTxt,  120, 217, 0x120, 0x20); /* Speed Readout */
        frontend_create_button(SNK_SpeedReadoutButTxt,  120, 257, 0x120, 0x20); /* Show FPS */
        frontend_create_button(SNK_CameraDampingButTxt, 120, 297, 0x120, 0x20); /* Camera Damping */
        /* [LOW-END PERF 2026-09-12] PERFORMANCE OPTIONS -> nav row. [round UA]
         * row 6 now (the LIGHTING OPTIONS row moved under PERFORMANCE). */
        frontend_create_button(TR("PERFORMANCE"),       120, 337, 0x120, 0x20); /* PERFORMANCE -> (row 6 nav) */
        frontend_create_button(SNK_OkButTxt,            200, 377, 0x60,  0x20); /* OK (row 7) */
        frontend_refresh_display_option_labels();
        s_anim_tick = 0;
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3: /* Slide-in (~1200ms) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4:
        frontend_refresh_display_option_labels();
        s_inner_state = 5;
        break;
    case 5:
        s_inner_state = 6;
        break;
    case 6:
        if (s_input_ready) {
            int delta = frontend_option_delta();
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int changed = 0;

            if (active_button == 0 && delta != 0) {
                /* Row 0 — Display Mode: Fullscreen(0) -> Windowed(1) -> Borderless(2) */
                s_display_window_mode += delta;
                if (s_display_window_mode < 0) s_display_window_mode = 2;
                if (s_display_window_mode > 2) s_display_window_mode = 0;
                g_td5.ini.window_mode = s_display_window_mode;
                td5_plat_set_window_mode(s_display_window_mode);
                changed = 1;
            } else if (active_button == 1 && delta != 0) {
                /* Row 1 — VSync on/off (applied live) */
                s_display_vsync = !s_display_vsync;
                g_td5.ini.vsync = s_display_vsync;
                td5_plat_set_vsync(s_display_vsync);
                changed = 1;
            } else if (active_button == 2 && delta != 0) {
                /* Row 2 — Fogging on/off */
                s_display_fog_enabled = !s_display_fog_enabled;
                g_td5.ini.fog_enabled = s_display_fog_enabled;
                changed = 1;
            } else if (active_button == 3 && delta != 0) {
                /* Row 3 — Speed Readout MPH/KPH (applied live to the HUD) */
                s_display_speed_units = !s_display_speed_units;
                g_td5.ini.speed_units = s_display_speed_units;
                g_td5.ini.speed_units_chosen = 1;   /* round UB: a real choice */
                td5_save_set_speed_units(s_display_speed_units);
                changed = 1;
            } else if (active_button == 4 && delta != 0) {
                /* Row 4 — Show FPS overlay on/off */
                s_display_show_fps = !s_display_show_fps;
                g_td5.ini.show_fps = s_display_show_fps;
                changed = 1;
            } else if (active_button == 5 && delta != 0) {
                /* Row 5 — Camera Damping 0..9 (clamp, no wrap) */
                s_display_camera_damping += delta;
                if (s_display_camera_damping < 0) s_display_camera_damping = 0;
                if (s_display_camera_damping > 9) s_display_camera_damping = 9;
                changed = 1;
            } else if (s_button_index == 6) {
                /* [LOW-END PERF 2026-09-12] Row 6 — PERFORMANCE OPTIONS: nav row
                 * (row 7 before round UA moved LIGHTING OPTIONS under it). */
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_PERFORMANCE_OPTIONS;
                s_inner_state = 7;
                break;
            } else if (s_button_index == 7) {
                /* OK — persist every display option to td5re.ini. Resolution +
                 * window-mode/vsync already applied live; this writes them (plus
                 * fog / units / damping / lighting quality / W,H) so they survive a
                 * relaunch. */
                g_td5.ini.window_mode      = s_display_window_mode;
                g_td5.ini.vsync            = s_display_vsync;
                g_td5.ini.show_fps         = s_display_show_fps;
                g_td5.ini.fog_enabled      = s_display_fog_enabled;
                g_td5.ini.speed_units      = s_display_speed_units;
                g_td5.ini.camera_damping   = s_display_camera_damping;
                /* [RT2 P8] LIGHTING QUALITY lives in the LIGHTING OPTIONS
                 * sub-screen (under PERFORMANCE since round UA). */
                td5_save_set_speed_units(s_display_speed_units);
                td5_ini_persist_options();
                s_return_screen = TD5_SCREEN_OPTIONS_HUB;
                s_inner_state = 7;
                break;
            }

            if (changed) {
                /* Nav beep on any selector-row change (rows 0..5), matching the
                 * original's central arrow handler (DXSound::Play(2) @ 0x0042687c)
                 * and the other Options screens. OK (row 6) breaks out above and
                 * is not arrow-capable, so it stays silent on L/R. */
                frontend_play_sfx(2);
                s_inner_state = 4;
            }
        }
        break;
    case 7: /* Prep slide-out */
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            /* [RT2 P8] honor s_return_screen so the LIGHTING OPTIONS row (6)
             * can hop to its sub-screen; OK (row 7) sets it to OPTIONS_HUB. */
            td5_frontend_set_screen((TD5_ScreenIndex)s_return_screen);
        }
        break;
    }
}

/* [#9 2026-06-16] Knob: TD5RE_MP_OPT_NO_SPLIT (default ON). The split-screen
 * layout is now chosen in the multiplayer "choose your screen" position screen
 * (TD5_SCREEN_MP_POSITION), so the Multiplayer Options screen no longer owns it.
 * Default ON drops the SPLIT LAYOUT selector row AND the dependent empty-cell
 * (DISPLAY k) rows, re-flowing the remaining rows. Set TD5RE_MP_OPT_NO_SPLIT=0
 * to restore the old rows. The underlying state (s_mp_layout_sel /
 * s_mp_missing_content, defined in td5_frontend.c and still consumed by the
 * race-init layout resolve + the position screen) is left untouched. */
static int mp_opt_no_split(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_MP_OPT_NO_SPLIT");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG,
                  "MP Options SPLIT LAYOUT row (#9) %s (TD5RE_MP_OPT_NO_SPLIT=%s)",
                  v ? "REMOVED" : "shown", e ? e : "default");
    }
    return v;
}

/* (Re)build the Multiplayer Options row buttons for the current player count. */
static void mp_build_buttons(void)
{
    int n = s_num_human_players;
    int cols = 0, rows = 0, missing = 0;
    int y;
    if (n < 1) n = 1;
    if (n > TD5_MAX_HUMAN_PLAYERS) n = TD5_MAX_HUMAN_PLAYERS;
    s_num_human_players = n;

    mp_split_layouts(n, &s_mp_layout_optcount);
    if (s_mp_layout_sel < 0 || s_mp_layout_sel >= s_mp_layout_optcount)
        s_mp_layout_sel = 0;
    mp_resolve_layout(n, s_mp_layout_sel, &cols, &rows, &missing);
    /* [#9] When the SPLIT LAYOUT row is removed, the dependent empty-cell rows go
     * with it: zero the missing count so neither the rows below nor the td5_frontend.c
     * value/arrow render paths (which gate on s_mp_missing_count) appear. */
    if (mp_opt_no_split())
        missing = 0;
    s_mp_missing_count = missing;

    frontend_reset_buttons();
    s_mp_btn_layout = s_mp_btn_ok = -1;
    s_mp_btn_missing[0] = s_mp_btn_missing[1] = -1;
    s_mp_btn_nickname = -1;
    s_mp_btn_port = s_mp_btn_upnp = -1;

    /* Rows are NON-selector buttons: the button renderer bakes their label (the
     * ◄► arrows are drawn by the per-screen dispatch, the value by the overlay).
     * This matches the Game/Sound/Display Options pattern; a real selector button
     * suppresses its label, which would leave the row blank.
     * [2026-07-21] The PLAYERS row was removed (the human count is set by the
     * press-to-join lobby / CHOOSE YOUR SCREEN flow); CATCHUP moved to RACE
     * OPTIONS; NET MODE removed (the Connection Browser remembers LAN/DIRECT). */
    y = 77;
    /* [#9] SPLIT LAYOUT selector + its empty-cell (DISPLAY k) rows are owned by
     * the MP "choose your screen" position screen now; default-on knob skips both
     * (s_mp_btn_layout / s_mp_btn_missing[] stay -1, missing is forced 0 above) so
     * the rows below re-flow up with no gap. TD5RE_MP_OPT_NO_SPLIT=0 restores them. */
    if (!mp_opt_no_split()) {
        s_mp_btn_layout = frontend_create_button(SNK_MpLayoutButTxt, 120, y, 0x100, 0x20);
        y += 44;
    }
    for (int k = 0; k < missing && k < 2; k++) {
        char lbl[24];
        snprintf(lbl, sizeof lbl, "%s %d", SNK_MpDisplayButTxt, k + 1);
        s_mp_btn_missing[k] = frontend_create_button(lbl, 120, y, 0x100, 0x20);
        y += 44;
    }

    /* S10: NICKNAME row sits dynamically BELOW the split-layout + missing-cell
     * rows (whose count varies with player count / layout). Pressing it opens
     * the nickname-entry screen; the current nickname is shown as its value. */
    s_mp_btn_nickname = frontend_create_button("NICKNAME", 120, y, 0x100, 0x20);
    y += 44;
    /* [NET OPTIONS 2026-07-21] Net-play defaults surfaced here (were reachable only
     * on the Create-Session host screen): GAME PORT (Enter-to-edit numeric) and
     * UPNP port-forward toggle. Back g_td5.ini.net_game_port / net_enable_upnp —
     * the Create-Session host rows seed from these. */
    s_mp_btn_port = frontend_create_button("GAME PORT", 120, y, 0x100, 0x20);
    y += 44;
    s_mp_btn_upnp = frontend_create_button("UPNP", 120, y, 0x100, 0x20);
    y += 44;

    /* OK sits at the faithful 377, but drops below the rows when the full
     * split-screen config (SPLIT LAYOUT + up to 2 DISPLAY cells) pushes the net
     * rows down past it. */
    s_mp_btn_ok = frontend_create_button(SNK_OkButTxt, 200, (y > 345) ? y : 377, 0x60, 0x20);

    TD5_LOG_I(LOG_TAG,
              "MultiplayerOptions buttons: n=%d optcount=%d missing=%d grid=%dx%d",
              n, s_mp_layout_optcount, missing, cols, rows);
}

void Screen_TwoPlayerOptions(void) {
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_TWO_PLAYER_OPTIONS);
        TD5_LOG_D(LOG_TAG, "MultiplayerOptions: init players=%d layout_sel=%d",
                  s_num_human_players, s_mp_layout_sel);
        /* SplitScreen.tga (split-layout preview icon) — drawn OPAQUE, no colorkey. */
        s_split_screen_surface = frontend_load_tga("SplitScreen.tga", "Front End/frontend.zip");
        mp_build_buttons();
        s_anim_tick = 0;
        s_inner_state = 1;
        break;
    case 1: case 2:
        frontend_present_buffer();
        s_inner_state++;
        break;
    case 3: /* Slide-in (~1200ms) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;
    case 4: case 5:
        s_inner_state = 6;
        break;
    case 6:
        if (s_input_ready) {
            int delta = frontend_option_delta();
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;

            if (active_button == s_mp_btn_layout && delta != 0 &&
                       s_mp_layout_optcount > 1) {
                int sel = s_mp_layout_sel + delta;
                while (sel < 0) sel += s_mp_layout_optcount;
                sel %= s_mp_layout_optcount;
                if (sel != s_mp_layout_sel) {
                    s_mp_layout_sel = sel;
                    mp_build_buttons();      /* missing-cell count may change → rebuild */
                    s_selected_button = (s_mp_btn_layout >= 0) ? s_mp_btn_layout : 0;
                    frontend_play_sfx(2);
                }
                s_inner_state = 4;
            } else if (delta != 0 &&
                       (active_button == s_mp_btn_missing[0] ||
                        active_button == s_mp_btn_missing[1])) {
                int k = (active_button == s_mp_btn_missing[1]) ? 1 : 0;
                int v = s_mp_missing_content[k] + delta;
                while (v < 0) v += MP_MISSING_CONTENT_COUNT;
                v %= MP_MISSING_CONTENT_COUNT;
                s_mp_missing_content[k] = v;
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (active_button == s_mp_btn_upnp && delta != 0) {
                /* [NET OPTIONS 2026-07-21] UPNP port-forward on/off (either arrow
                 * flips it); persisted to [Network]EnableUPnP, seeds the
                 * Create-Session host row. */
                g_td5.ini.net_enable_upnp = g_td5.ini.net_enable_upnp ? 0 : 1;
                td5_ini_write_str("Network", "EnableUPnP",
                                  g_td5.ini.net_enable_upnp ? "1" : "0");
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index == s_mp_btn_nickname) {
                /* Open the nickname-entry screen; return here on confirm. */
                s_nickname_from_mpopts = 1;
                td5_frontend_set_screen(TD5_SCREEN_NET_NICKNAME);
                return;
            } else if (s_button_index == s_mp_btn_port) {
                /* [NET OPTIONS 2026-07-21] Enter opens the GAME PORT numeric editor
                 * (drawn in the value overlay; state 9 ticks it to confirm/cancel). */
                td5_mp_port_edit_begin();
                s_inner_state = 9;
            } else if (s_button_index == s_mp_btn_ok) {
                s_inner_state = 7;
            }
        }
        break;
    case 7: /* Prep slide-out */
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;
    case 8: /* Slide-out (~500ms) */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            td5_frontend_set_screen(TD5_SCREEN_OPTIONS_HUB);
        }
        break;
    case 9: /* [NET OPTIONS 2026-07-21] GAME PORT editor active — tick to
             * confirm (clamp + persist [Network]GamePort) / cancel. */
        if (td5_mp_port_edit_tick())
            s_inner_state = 4;   /* redraw values */
        break;
    }
}

/* [FIX 2026-07-04] Track whether THIS visit's joystick per-action row was
 * auto-seeded from the live built-in default (because the saved row was
 * unconfigured) and whether the player actually captured any binding since.
 * Only an edited row gets persisted as an explicit override on OK; an
 * unedited seed is display-only, so a player who merely opens Controller
 * Setup and presses OK keeps tracking future changes to the built-in default
 * table instead of freezing today's snapshot forever. Without this, the
 * first player to ever visit this screen for a given joystick permanently
 * pins that joystick to whichever default happened to be live that day —
 * e.g. the 2026-06-27 CHANGE VIEW -> Y swap silently never applied to them,
 * while every joystick nobody had visited kept tracking the live default.
 * That is exactly the "joystick 1 has a different camera button than the
 * others" bug: whichever joystick was configured-and-OK'd earliest is the
 * odd one out. See the OK-save block in Screen_ControllerBinding (state 10)
 * and the seed block in state 0 below. */
static int s_ctrl_action_seeded_from_default = 0;
static int s_ctrl_action_edited              = 0;

/* [PORT ENHANCEMENT 2026-06] Per-button remap row helpers. Both keyboard and
 * joystick players configure all 10 actions (LEFT/RIGHT/ACCELERATE/BRAKE +
 * HANDBRAKE..REAR VIEW). For joysticks each action maps to a button or an
 * axis/trigger direction (steer/accel/brake become analog when bound to axes). */
static int ctrl_bind_row_count(void)
{
    return TD5_JSBIND_ACTIONS;   /* 10 */
}

static const char *ctrl_bind_row_label(int row)
{
    return (row >= 0 && row < 10) ? td5_tr(k_ctrl_action_labels[row]) : "?";
}

/* Begin capturing input for the currently-selected action. Capture is two-phase:
 * first we WAIT for the device to return to neutral (armed=0) so the confirm
 * press — or a previous bind's still-held key/stick — isn't re-captured; once
 * neutral we snapshot the rest state and arm (armed=1) to listen for ONE input.
 * Shared by the single-action remap and the REMAP ALL sequential pass.
 * [PORT 2026-06] "listen once, wait for release before the next" */
static void ctrl_begin_capture(void)
{
    s_ctrl_capturing     = 1;
    s_ctrl_capture_armed = 0;   /* wait for neutral; baseline snapshot happens then */
    if (s_ctrl_input_source != 0)
        td5_plat_input_joystick_neutral_reset();   /* fresh settle timer per action */
    TD5_LOG_I(LOG_TAG, "CtrlBind: capturing action %d (%s) player %d%s (waiting for neutral)",
              s_ctrl_sel_action, ctrl_bind_row_label(s_ctrl_sel_action),
              s_ctrl_player, s_ctrl_remap_all ? " [remap-all]" : "");
}

/* After a capture completes, advance the REMAP ALL sequence (or finish it). */
static void ctrl_capture_advance(void)
{
    s_ctrl_capturing = 0;
    s_ctrl_action_edited = 1;   /* [FIX 2026-07-04] a real capture happened this visit */
    if (s_ctrl_remap_all) {
        s_ctrl_sel_action++;
        if (s_ctrl_sel_action < TD5_JSBIND_ACTIONS) {
            s_selected_button = s_ctrl_sel_action;   /* keep the cursor on it */
            ctrl_begin_capture();
        } else {
            s_ctrl_remap_all = 0;
            s_ctrl_sel_action = 0;
        }
    }
}

void Screen_ControllerBinding(void) {
    switch (s_inner_state) {

    /* ------------------------------------------------------------------
     * State 0: Init — detect the configured player's device type, seed the
     * binding state, build the per-action row buttons, → slide-in (state 9).
     * ------------------------------------------------------------------ */
    case 0:
        frontend_init_return_screen(TD5_SCREEN_CONTROLLER_BINDING);
        TD5_LOG_I(LOG_TAG, "ControllerBinding: init player=%d", s_ctrl_player);
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* [2026-06-16] Joypad/Joystick/KeyboardIcon.tga retired: the binding
         * screen device label is drawn entirely in the menu TTF
         * (frontend_render_controller_binding_overlay / _labels via fe_draw_text).
         * The three device-icon bitmaps were loaded but NEVER blitted in the port,
         * so the loads + their now-unused surface handles are removed and the three
         * PNGs (JoypadIcon/JoystickIcon/KeyboardIcon.png) are deletable. */
        /* [2026-06-16] NoControllerText.tga retired: the binding screen draws its
         * header, hints and the per-action "NO CONTROLLER → keyboard" fallback
         * entirely in the menu TTF (frontend_render_controller_binding_overlay /
         * _labels via fe_draw_text). The legacy warning bitmap was never blitted
         * in the port, so the load is removed and the asset is deletable. */
        {
            /* s_ctrl_player was set by Control Options (the player whose CONFIGURE
             * was pressed). Pick the row model from its device type. */
            int dev_type = td5_input_get_device_type(s_ctrl_player);
            int j;
            if (dev_type < 0 || dev_type > 2) dev_type = 0;   /* no controller → keyboard list */
            s_ctrl_input_source = dev_type;
            /* [FIX 2026-07-04] Reset the seed/edit tracking for this visit; the
             * joystick branch below sets s_ctrl_action_seeded_from_default. */
            s_ctrl_action_seeded_from_default = 0;
            s_ctrl_action_edited              = 0;

            if (dev_type == 0) {
                /* Seed the scancode buffer from this player's saved keyboard set
                 * (players 0/1 have their own; 2+ share player-1's set). */
                const uint8_t *src = (const uint8_t *)((s_ctrl_player == 0)
                    ? td5_save_get_p1_custom_bindings_mutable()
                    : td5_save_get_p2_custom_bindings_mutable());
                memcpy(s_ctrl_kb_scancodes, src, 16);
                /* PAUSE (index 10) isn't in the legacy 10-key buffer; default it
                 * to P (0x19) for display unless an in-session rebind set it. */
                if (s_ctrl_kb_scancodes[10] == 0 || s_ctrl_kb_scancodes[10] > 0xED)
                    s_ctrl_kb_scancodes[10] = 0x19;
            } else {
                /* Seed the per-action joystick bindings from the saved set. */
                const uint32_t *ab = td5_save_get_action_bindings_mutable();
                if (ab)
                    memcpy(s_ctrl_action_bind[s_ctrl_player],
                           ab + (size_t)s_ctrl_player * TD5_JSBIND_ACTIONS,
                           TD5_JSBIND_ACTIONS * sizeof(uint32_t));
                /* If this player has no per-action config yet (all zero), seed the
                 * edit copy with the built-in Xbox-style defaults so the screen
                 * SHOWS them (matching the in-race fallback) and a per-action remap
                 * keeps the rest of the map instead of unbinding it. Display/edit
                 * only — nothing persists unless the user presses OK. */
                {
                    int any = 0;
                    for (int a = 0; a < TD5_JSBIND_ACTIONS; a++)
                        if (s_ctrl_action_bind[s_ctrl_player][a]) { any = 1; break; }
                    if (!any) {
                        const uint32_t *def = td5_plat_input_default_action_bindings();
                        if (def)
                            memcpy(s_ctrl_action_bind[s_ctrl_player], def,
                                   TD5_JSBIND_ACTIONS * sizeof(uint32_t));
                        /* [FIX 2026-07-04] Remember this row is a display-only
                         * seed of the LIVE default, not a saved config — see
                         * the OK-save guard in state 10. */
                        s_ctrl_action_seeded_from_default = 1;
                    }
                }
            }

            s_ctrl_sel_action = 0;
            s_ctrl_capturing  = 0;
            s_ctrl_remap_all  = 0;
            s_ctrl_capture_armed = 0;

            /* Build the action buttons in TWO narrow columns (is_selector → the
             * renderer skips their label; the overlay draws a small label+value
             * inside each). Layout (PORT ENHANCEMENT 2026-06):
             *   TOP     REMAP ALL — centred, just under the CONTROLLER SETUP header
             *   GRID    10 driving actions (two columns of 5), pushed below it
             *   BOTTOM  "?" (= PAUSE mapping) / OK stacked at lower-left
             * Buttons are created actions-first so the handler's fixed indices
             * stay valid: 0..9 actions, 10 = "?"/PAUSE, 11 = REMAP ALL, 12 = OK. */
            {
                int colx[2] = { 130, 360 };  /* two aligned columns, shifted right off the
                                              * dark left edge of the background */
                int b;
                frontend_reset_buttons();
                for (j = 0; j < 10; j++) {                 /* 0..9 driving actions */
                    int c = j / 5, r = j % 5;
                    b = frontend_create_button("", colx[c], 156 + r * 32, 135, 26);
                    if (b >= 0) s_buttons[b].is_selector = 1;
                }
                /* Command buttons. Creation order is fixed (10=PAUSE, 11=REMAP ALL,
                 * 12=OK) so the handler's indices stay valid; only the on-screen
                 * positions changed. REMAP ALL now sits at the TOP (centred, just
                 * below the header), ahead of the action grid; PAUSE MENU + OK
                 * stack at the bottom-left below the grid, OK last. */
                b = frontend_create_button("", 130, 322, 135, 26);            /* 10 = PAUSE MENU */
                if (b >= 0) s_buttons[b].is_selector = 1;
                b = frontend_create_button("REMAP ALL", 240, 110, 160, 28);  /* 11 = REMAP ALL (top, centred) */
                if (b >= 0) s_buttons[b].is_selector = 1;
                b = frontend_create_button(SNK_OkButTxt, 130, 354, 135, 26); /* 12 = OK (bottom) */
                if (b >= 0) s_buttons[b].is_selector = 1;
            }
        }
        s_anim_tick = 0;
        s_anim_complete = 0;
        s_inner_state = 9;
        break;

    /* ------------------------------------------------------------------
     * State 9: Joystick slide-in animation
     * [CONFIRMED @ 0x40FE00] Counts g_frontendAnimFrameCounter to 0x1C,
     * then advances to state 10 and deactivates cursor overlay.
     * Port: uses s_anim_tick.
     * ------------------------------------------------------------------ */
    case 9:
        s_anim_tick += s_fe_logic_ticks;
        if (s_anim_tick >= 0x1C) {
            s_anim_tick = 0;
            s_anim_complete = 1;
            s_inner_state = 10;
        }
        break;

    /* ------------------------------------------------------------------
     * State 10: interactive list + per-action capture (PORT ENHANCEMENT).
     * Browse the action rows (generic button nav / mouse), confirm one to
     * (re)bind ONLY that action — keyboard captures a scancode, joystick captures
     * a button OR an axis/trigger direction. OK saves + slides out (state 11).
     * ------------------------------------------------------------------ */
    case 10: {
        /* Two-column per-action remap. Browse the action buttons (0..10 incl the
         * PAUSE "?" at 10), confirm one to (re)bind just it; REMAP ALL (11) runs
         * the sequential one-by-one pass; OK (12) saves + exits. [PORT 2026-06] */
        int rows         = ctrl_bind_row_count();   /* 11 actions (0..10) */
        int remapall_btn = rows;                     /* 11 */
        int ok_btn       = rows + 1;                 /* 12 */

        if (!s_ctrl_capturing) {
            /* While idle, continuously learn this joystick's REST positions so the
             * wait-for-release gate can tell a held trigger from a released one. */
            if (s_ctrl_input_source != 0)
                td5_plat_input_joystick_learn_rest(s_ctrl_player);
            if (s_input_ready) {
                if (s_button_index == ok_btn) {
                    /* Save this player's bindings (joystick per-action codes +
                     * keyboard set) and return to Control Options. */
                    {
                        /* [FIX 2026-07-04] A joystick row that was unconfigured on
                         * entry and merely SHOWED the live default (never actually
                         * captured a binding this visit) must NOT be written back
                         * as an explicit per-player override — that would freeze
                         * this player onto today's default forever, deaf to any
                         * later change to k_default_js_action_bind. Keyboard rows
                         * are unaffected (they don't have this live-default
                         * fallback concept). */
                        int persist_joystick = (s_ctrl_input_source == 0) ||
                                                !s_ctrl_action_seeded_from_default ||
                                                s_ctrl_action_edited;
                        uint32_t *ab = td5_save_get_action_bindings_mutable();
                        if (persist_joystick) {
                            if (ab)
                                memcpy(ab + (size_t)s_ctrl_player * TD5_JSBIND_ACTIONS,
                                       s_ctrl_action_bind[s_ctrl_player],
                                       TD5_JSBIND_ACTIONS * sizeof(uint32_t));
                            td5_input_set_action_bindings(s_ctrl_player,
                                s_ctrl_action_bind[s_ctrl_player], TD5_JSBIND_ACTIONS);
                        } else {
                            TD5_LOG_I(LOG_TAG,
                                "CtrlBind: player %d joystick row left unconfigured "
                                "(only viewed the live default, no edits) — keeps "
                                "tracking the built-in default table", s_ctrl_player);
                        }
                    }
                    {
                        /* Keyboard set: players 0/1 own a set; 2+ share player-1's. */
                        int kb_set = (s_ctrl_player == 0) ? 0 : 1;
                        uint8_t *dst = (uint8_t *)((kb_set == 0)
                            ? td5_save_get_p1_custom_bindings_mutable()
                            : td5_save_get_p2_custom_bindings_mutable());
                        memcpy(dst, s_ctrl_kb_scancodes, 16);
                        td5_plat_input_set_keyboard_bindings(kb_set, s_ctrl_kb_scancodes,
                                                             TD5_JSBIND_ACTIONS);
                    }
                    td5_save_write_config(NULL);
                    TD5_LOG_I(LOG_TAG, "CtrlBind: saved bindings for player %d", s_ctrl_player);
                    s_anim_tick = 0;
                    s_inner_state = 11;
                } else if (s_button_index == remapall_btn) {
                    /* REMAP ALL: configure every action one by one, from action 0. */
                    s_ctrl_remap_all  = 1;
                    s_ctrl_sel_action = 0;
                    s_selected_button = 0;
                    ctrl_begin_capture();
                    frontend_play_sfx(2);
                } else if (s_button_index >= 0 && s_button_index < rows) {
                    /* Begin capturing just the selected action. */
                    s_ctrl_remap_all  = 0;
                    s_ctrl_sel_action = s_button_index;
                    ctrl_begin_capture();
                    frontend_play_sfx(2);
                }
            }
        } else {
            /* --- Capture mode (ESC cancels; in REMAP ALL it cancels the run) --- */
            const uint8_t *kb = td5_plat_input_get_keyboard();
            if (kb[0x01]) {
                /* ESC always cancels (checked before the neutral gate so a held
                 * ESC can't wedge the wait). */
                s_ctrl_capturing = 0;
                s_ctrl_remap_all = 0;
                s_ctrl_capture_armed = 0;
                TD5_LOG_I(LOG_TAG, "CtrlBind: capture cancelled");
                break;
            }

            /* Phase 1: wait for the device to go neutral, THEN snapshot + arm.
             * This makes the remap "listen once" — a held stick/key from the
             * confirm press (or the previous bind) must be released before the
             * next input is captured. [PORT 2026-06] */
            if (!s_ctrl_capture_armed) {
                int neutral;
                if (s_ctrl_input_source == 0) {
                    int sc; neutral = 1;
                    for (sc = 1; sc < 256; sc++) if (kb[sc]) { neutral = 0; break; }
                } else {
                    neutral = td5_plat_input_joystick_neutral(s_ctrl_player);
                }
                if (neutral) {
                    s_ctrl_capture_armed = 1;
                    memcpy(s_ctrl_capture_kb_snapshot, kb, 256);
                    if (s_ctrl_input_source != 0)
                        td5_plat_input_joystick_capture_begin(s_ctrl_player);
                    TD5_LOG_D(LOG_TAG, "CtrlBind: armed for action %d", s_ctrl_sel_action);
                }
                break;   /* still releasing / just armed — don't capture this frame */
            }

            if (s_ctrl_input_source == 0) {
                /* Keyboard: first freshly-pressed key (rising edge vs snapshot). */
                int sc, found = -1;
                for (sc = 1; sc < 256 && found < 0; sc++)
                    if (kb[sc] && !s_ctrl_capture_kb_snapshot[sc] && sc != 0x01)
                        found = sc;
                if (found >= 0) {
                    if (s_ctrl_sel_action >= 0 && s_ctrl_sel_action < TD5_JSBIND_ACTIONS)
                        s_ctrl_kb_scancodes[s_ctrl_sel_action] = (uint8_t)found;
                    TD5_LOG_I(LOG_TAG, "CtrlBind: action %d -> scancode 0x%02X",
                              s_ctrl_sel_action, (unsigned)found);
                    frontend_play_sfx(3);
                    ctrl_capture_advance();
                }
            } else {
                /* Joystick: first fresh button press OR axis/trigger movement. */
                uint32_t code = 0;
                if (td5_plat_input_joystick_capture_poll(s_ctrl_player, &code)) {
                    if (s_ctrl_sel_action >= 0 && s_ctrl_sel_action < TD5_JSBIND_ACTIONS)
                        s_ctrl_action_bind[s_ctrl_player][s_ctrl_sel_action] = code;
                    TD5_LOG_I(LOG_TAG, "CtrlBind: action %d -> joystick code 0x%X",
                              s_ctrl_sel_action, (unsigned)code);
                    frontend_play_sfx(2);
                    ctrl_capture_advance();
                }
            }
        }
        break;
    }

    /* ------------------------------------------------------------------
     * State 11: Joystick slide-out animation (0x1C frames)
     * [CONFIRMED @ 0x40FE00] After animation, releases surfaces and
     * calls SetFrontendScreen(0xe) = TD5_SCREEN_CONTROL_OPTIONS.
     * ------------------------------------------------------------------ */
    case 11:
        s_anim_tick += s_fe_logic_ticks;
        if (s_anim_tick >= 0x1C) {
            s_anim_tick = 0;
            TD5_LOG_D(LOG_TAG, "CtrlBind: joystick slide-out done → ControlOptions");
            td5_frontend_set_screen(TD5_SCREEN_CONTROL_OPTIONS);
        }
        break;

    /* [PORT ENHANCEMENT 2026-06] The original's sequential keyboard-capture
     * states (19/20/25/26/27) and joystick-cycle state are gone — the unified
     * per-button-remap list in state 10 handles both device types. */
    default:
        td5_frontend_set_screen(TD5_SCREEN_CONTROL_OPTIONS);
        break;
    }
}

void Screen_MusicTestExtras(void) {
    switch (s_inner_state) {
    case 0: /* Fade transition + init */
        frontend_init_return_screen(TD5_SCREEN_MUSIC_TEST);
        TD5_LOG_D(LOG_TAG, "MusicTestExtras: init");
        /* [CONFIRMED @ 0x418460 case 0]:
         *   ReleaseExtrasGalleryImageSurfaces() + LoadExtrasBandGalleryImages()
         *   CreateMenuStringLabelSurface(6) → DAT_00496358 (title surface)
         *   CreateTrackedFrontendSurface(0x170,0x28) → g_lobbyErrorDialogSurface (track-name)
         *   CreateTrackedFrontendSurface(0x170,0x78) → g_musicTestSelectedTrackId (now-playing)
         *   Initial draw: sprintf "%d. %s" + NowPlayingTxt + band + title into surfaces
         * Port: no offscreen surfaces — strings are rendered live every frame via
         * frontend_render_music_test_overlay. Initialise them here.
         * Tier 4 port 2026-05-24 added the [ARCH-DIVERGENCE] footer entries
         * for ReleaseExtrasGalleryImageSurfaces / LoadExtrasBandGalleryImages /
         * CreateMenuStringLabelSurface — see end of file. */
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        /* [CONFIRMED @ 0x418460] CreateFrontendDisplayModeButton(SNK_SelectTrackButTxt, -0x120, 0, 0xA0, 0x20, 0)
         *                          CreateFrontendDisplayModeButton(SNK_OkButTxt, -0x120, 0, 0x60, 0x20, 0) */
        /* SNK_SelectTrackButTxt = "TRACK" (Language.dll, byte-faithful — port's prior
         * "Select Track" was a wrong guess). Buttons placed at their EXACT settled rest
         * positions (the orig auto-creates then MoveFrontendSpriteRects them; slide-in
         * settles at counter 0x27): [CONFIRMED @0x418460] TRACK (120,97) 160x32 top-left;
         * OK (216,377) 96x32 at the BOTTOM (below the 160x160 cover), NOT auto-stacked. */
        frontend_create_button(SNK_SelectTrackButTxt, 120, 97,  0xA0, 0x20);
        frontend_create_button(SNK_OkButTxt,    216, 377, 0x60, 0x20);
        /* Load the 5 band cover-art images (Extras.zip -> re/assets/extras).
         * Idempotent (frontend_load_tga returns the existing handle if reloaded). */
        {
            static const char *covers[5] = {
                "Fear Factory.tga", "Gravity Kills.tga", "Junkie XL.tga",
                "KMFDM.tga", "PitchShifter.tga"
            };
            int ci;
            for (ci = 0; ci < 5; ci++)
                s_band_cover_surface[ci] =
                    frontend_load_tga(covers[ci], "Front End/Extras/Extras.zip");
        }
        s_music_test_track_idx = 0;
        s_music_attract_track = 0;   /* cover/now-playing reflect the PLAYED track */
        s_music_test_playing_set = 0;
        s_music_test_now_band[0]  = '\0';
        s_music_test_now_title[0] = '\0';
        frontend_music_test_update_track_label();   /* "1. GRAVITY KILLS" */
        TD5_LOG_D(LOG_TAG, "MusicTestExtras: track_label='%s'", s_music_test_track_label);
        s_anim_tick = 0;
        s_inner_state = 1;
        break;

    case 1: case 2: /* Present, reset counter */
        frontend_present_buffer();
        s_anim_tick = 0;
        s_inner_state++;
        break;

    case 3: /* Slide-in (~1200ms) */
        if (frontend_update_timed_animation(0x27, 650) >= 1.0f) {
            s_anim_complete = 1;
            s_inner_state = 4;
        }
        break;

    case 4: case 5: /* Static display */
        s_inner_state = 6;
        break;

    case 6: /* Interactive: cycle tracks, play, OK */
        if (s_input_ready) {
            int delta = frontend_option_delta();
            /* Use the same selected-button fallback as every other option screen
             * (e.g. Game Options :7662). s_button_index is the CLICKED button and is
             * -1 when the user only presses LEFT/RIGHT arrow keys — so gating the
             * cycle on `s_button_index == 0` meant keyboard arrows never changed the
             * track (the reported bug). active_button resolves to the highlighted
             * selector (button 0) for keyboard arrow input. */
            int active_button = (s_button_index >= 0) ? s_button_index : s_selected_button;
            if (active_button == 0 && delta != 0) {
                /* Cycle track index 0..11.
                 * [CONFIRMED @ 0x4186A8]: g_selectedCdTrackIndex += g_postRaceRacerCardNavDirection (arrow dir),
                 *   clamped 0..11; then BltColorFillToSurface + sprintf "%d. %s" redrawn
                 *   into g_lobbyErrorDialogSurface (track-name surface). Port: update label string. */
                s_music_test_track_idx += delta;
                /* [CONFIRMED @ 0x00418460 case6/idx0, re-decompiled 2026-05-30 by two
                 * independent agents] original WRAPS 0<->0xB: LEFT underflow -> 0xB,
                 * RIGHT overflow -> 0. It does NOT clamp. The prior comment here (citing
                 * a 0x4186A8 clamp) was incorrect. Table length 12 (PTR_s_GRAVITY_KILLS /
                 * PTR_s_FALLING) matches the 0..11 wrap range. */
                if (s_music_test_track_idx < 0)  s_music_test_track_idx = 11;
                if (s_music_test_track_idx > 11) s_music_test_track_idx = 0;
                frontend_music_test_update_track_label();
                TD5_LOG_D(LOG_TAG, "MusicTestExtras: cycle -> '%s'", s_music_test_track_label);
            }
            if (s_button_index == 0 && s_arrow_input == 0) {
                /* Confirm "Select Track" -> play CD audio.
                 * [CONFIRMED @ 0x41864E]: DXSound::CDPlay(g_selectedCdTrackIndex+2, 1)
                 *   then redraw g_musicTestSelectedTrackId (now-playing surface):
                 *   row y=0:    "NOW PLAYING" text (SNK_NowPlayingTxt_exref)
                 *   row y=0x28: band name  (PTR_s_GRAVITY_KILLS_00465e1c[idx])
                 *   row y=0x50: song title (PTR_s_FALLING_00465e58[idx])
                 * Port: record now-playing strings; render overlay draws them live. */
                frontend_cd_play(s_music_test_track_idx);
                frontend_music_test_update_now_playing(s_music_test_track_idx);
                /* [FIXED 2026-06-01] orig sets g_attractCdTrackCandidate here on SELECT;
                 * the cover art + now-playing panel follow the PLAYED track, not the
                 * one being previewed with ◄►. */
                s_music_attract_track = s_music_test_track_idx;
                TD5_LOG_D(LOG_TAG, "MusicTestExtras: now playing '%s' / '%s'",
                          s_music_test_now_band, s_music_test_now_title);
            }
            if (s_button_index == 1) { /* OK */
                /* Set fade value for transition, exit to Sound Options */
                s_inner_state = 7;
            }
        }
        break;

    case 7: /* Prep slide-out */
        frontend_begin_timed_animation();
        s_inner_state = 8;
        break;

    case 8: /* Slide-out (~500ms). Restore gallery images. */
        if (frontend_update_timed_animation(16, 267) >= 1.0f) {
            /* [CONFIRMED @ 0x00418bd2..0x00418bdc]:
             *   ReleaseExtrasGalleryImageSurfaces(); LoadExtrasGalleryImageSurfaces();
             * Port has no band-photo surface pool (case 0 documents the fold), so
             * release/reload is a no-op. The mugshot gallery (Screen_ExtrasGallery
             * at TD5_SCREEN_EXTRAS_GALLERY) maintains its own s_gallery_pic_surface
             * independently and is not coupled to this screen's transition. */
            td5_frontend_set_screen(TD5_SCREEN_SOUND_OPTIONS);
        }
        break;
    }
}

void Screen_ExtrasGallery(void) {
    switch (s_inner_state) {
    case 0: /* Init: load the dev mugshots, start the scroll reel */
        frontend_init_return_screen(TD5_SCREEN_EXTRAS_GALLERY);
        for (int i = 0; i < K_CREDIT_MUGSHOT_COUNT; i++) {
            if (s_credit_mugshot_surf[i] <= 0)
                s_credit_mugshot_surf[i] = frontend_load_tga(k_credit_mugshots[i], GALLERY_ZIP);
        }
        s_anim_tick = 0;
        TD5_LOG_I(LOG_TAG, "ExtrasGallery: credits scroll init (%d rows, %d photos)",
                  K_CREDITS_COUNT, K_CREDIT_MUGSHOT_COUNT);
        s_inner_state = 1;
        break;

    case 1: /* Brief delay to prevent input bleed from menu (~39 ticks) */
        s_anim_tick += 2 * s_fe_logic_ticks;
        if (s_anim_tick >= 0x27) {
            s_credits_start_ms = td5_plat_time_ms();
            s_inner_state = 2;
        }
        break;

    case 2: /* Scroll the credit reel; quit once it fully passes (orig exits after credits).
             * ESC/click also exits via the global escape handler. [FAITHFUL 2026-06-02 — replaces
             * the prior photo slideshow with the original's vertical scroll of SNK_CreditsText.] */
        {
            float scroll = (float)(td5_plat_time_ms() - s_credits_start_ms) * FE_CREDITS_SPEED;
            if (scroll > 480.0f + frontend_credits_total_height()) {
                TD5_LOG_I(LOG_TAG, "ExtrasGallery: credits complete, quitting");
                frontend_post_quit();
            }
        }
        break;
    }
}

void Screen_StartupInit(void) {
    switch (s_inner_state) {
    case 0: /* Create small surface, show OK button */
        frontend_init_return_screen(TD5_SCREEN_STARTUP_INIT);
        TD5_LOG_D(LOG_TAG, "StartupInit: state 0");
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        frontend_create_button(SNK_OkButTxt, -100, 0, 100, 0x20);
        s_inner_state = 1;
        break;

    case 1: case 2: case 3: /* Present blank (3 frames) */
        frontend_present_buffer();
        s_inner_state++;
        break;

    case 4: /* Release surface, redirect to ScreenLocalizationInit */
        TD5_LOG_I(LOG_TAG, "StartupInit: redirecting to ScreenLocalizationInit");
        td5_frontend_set_screen(TD5_SCREEN_LOCALIZATION_INIT);
        break;
    }
}
