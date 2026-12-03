/**
 * td5_fe_mods.c -- frontend screen: MODS (OPTIONS > MODS) (PORT-ONLY, round F FF).
 *
 * One row per mod found under mods/, in the NEXT load order (top loads first, the
 * bottom one wins a shared file). A / ENTER toggles a mod ON / OFF, LEFT / RIGHT moves
 * it earlier / later. Every edit is written to mods/modlist.ini at once and applies on
 * the next start (the footer says so). The panel under the list shows the selected
 * mod's id, version, author, what it provides, its conflicts and, for a broken mod, why
 * it was disabled. Data: td5_mods.h. Layout follows FRONTEND_SCREEN_GUIDE.md.
 */
#include "td5_frontend.h"
#include "td5_asset.h"      /* TD5_ColorKeyMode for td5_frontend_internal.h */
#include "td5_platform.h"
#include "td5_i18n.h"
#include "td5_mods.h"
#include "td5_snk_strings.h"

#include <stdio.h>
#include <string.h>

#include "td5_frontend_internal.h"

#define LOG_TAG "frontend"

#define MODS_ROWS      6          /* mod rows per page */
#define MODS_ROW_Y0    97
#define MODS_ROW_PITCH 38         /* 32-tall rows, 6 px gap */
#define MODS_INFO_Y    330        /* detail panel, small text */
#define MODS_NAV_Y     404        /* PREV / NEXT / OK row */

static int s_mods_page = 0;       /* first visible position = page * MODS_ROWS */
static int s_mods_rows = 0;       /* rows on this page */
static int s_mods_btn_prev = -1, s_mods_btn_next = -1, s_mods_btn_ok = -1;

static int mods_pages(void)
{
    int n = td5_mods_count();
    return n <= 0 ? 1 : (n + MODS_ROWS - 1) / MODS_ROWS;
}

static void mods_create_buttons(int select_row)
{
    int k, n = td5_mods_count();
    frontend_reset_buttons();
    s_mods_rows = 0;
    for (k = 0; k < MODS_ROWS; k++) {
        int pos = s_mods_page * MODS_ROWS + k;
        const TD5_ModInfo *m = td5_mods_get(td5_mods_ui_at(pos));
        char label[64];
        int b;
        if (pos >= n || !m) break;
        snprintf(label, sizeof label, "%s", m->name[0] ? m->name : m->folder);
        b = frontend_create_button(label, FE_MENU_BTN_X, MODS_ROW_Y0 + k * MODS_ROW_PITCH,
                                   FE_MENU_BTN_W, FE_MENU_BTN_H);
        (void)b;   /* LEFT / RIGHT = move in the order: the overlay draws the arrows, which marks
                    * the row nav_selector (is_selector would hide the caption) */
        s_mods_rows++;
    }
    s_mods_btn_prev = s_mods_btn_next = -1;
    if (mods_pages() > 1) {
        s_mods_btn_prev = frontend_create_button(TR("PREV"), FE_MENU_BTN_X, MODS_NAV_Y, 0x60, 0x20);
        s_mods_btn_next = frontend_create_button(TR("NEXT"), FE_MENU_BTN_X + 0x60 + 6, MODS_NAV_Y, 0x60, 0x20);
        if (s_mods_btn_prev >= 0 && s_mods_page == 0) s_buttons[s_mods_btn_prev].disabled = 1;
        if (s_mods_btn_next >= 0 && s_mods_page >= mods_pages() - 1) s_buttons[s_mods_btn_next].disabled = 1;
    }
    s_mods_btn_ok = frontend_create_button(SNK_OkButTxt, 376, MODS_NAV_Y, 0x60, 0x20);
    if (select_row >= 0 && select_row < s_mods_rows) s_selected_button = select_row;
    else if (s_mods_rows == 0) s_selected_button = s_mods_btn_ok;
}

/* Post-button pass: per-row status, the detail panel, the footer. */
void frontend_render_mods_overlay(float sx, float sy)
{
    int k, n = td5_mods_count();
    char line[200];
    if (!s_anim_complete) return;

    if (n == 0) {
        fe_draw_text(FE_MENU_BTN_X * sx, MODS_ROW_Y0 * sy, TR("NO MODS FOUND"), 0xFFFFFFFFu, sx, sy);
        snprintf(line, sizeof line, "%s %s", TR("PUT EACH MOD FOLDER IN"), td5_mods_root());
        fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_ROW_Y0 + 40) * sy, line, 0xFFC0C0C0u, sx, sy);
        return;
    }

    for (k = 0; k < s_mods_rows; k++) {
        const TD5_ModInfo *m = td5_mods_get(td5_mods_ui_at(s_mods_page * MODS_ROWS + k));
        const char *st;
        uint32_t col;
        if (!m) continue;
        fe_draw_option_arrows(k, sx, sy);
        if (m->state == TD5_MOD_ERROR)  { st = TR("ERROR"); col = 0xFFFF5050u; }
        else if (m->next_enabled)       { st = TR("ON");    col = 0xFF60E060u; }
        else                            { st = TR("OFF");   col = 0xFFA0A0A0u; }
        fe_draw_text(348.0f * sx, (float)(MODS_ROW_Y0 + k * MODS_ROW_PITCH) * sy, st, col, sx, sy);
    }

    if (s_selected_button >= 0 && s_selected_button < s_mods_rows) {
        const TD5_ModInfo *m = td5_mods_get(td5_mods_ui_at(s_mods_page * MODS_ROWS + s_selected_button));
        if (m) {
            snprintf(line, sizeof line, "%s  V%s  %s", m->id[0] ? m->id : m->folder, m->version, m->author);
            fe_draw_small_text(FE_MENU_BTN_X * sx, MODS_INFO_Y * sy, line, 0xFFFFFFFFu, sx, sy);
            if (m->state == TD5_MOD_ERROR) {
                snprintf(line, sizeof line, "%s", m->error);
                fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_INFO_Y + 16) * sy, line, 0xFFFF7070u, sx, sy);
            } else {
                snprintf(line, sizeof line, "%s: %s  %s: %d", TR("PROVIDES"),
                         m->provides[0] ? m->provides : "-", TR("FILES"), m->file_count);
                fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_INFO_Y + 16) * sy, line, 0xFFC0C0C0u, sx, sy);
                uint32_t col3 = 0xFFC0C0C0u;
                if (m->script_error[0]) {          /* [round F FF item 2] script switched off */
                    snprintf(line, sizeof line, "%s: %s", TR("SCRIPT OFF"), m->script_error);
                    col3 = 0xFFFF7070u;
                } else if (m->files_lost > 0) {
                    snprintf(line, sizeof line, "%s %d: %s", TR("OVERRIDDEN BY A LATER MOD"),
                             m->files_lost, m->first_conflict);
                    col3 = 0xFFFFD060u;
                } else {
                    snprintf(line, sizeof line, "%s", m->description);
                }
                fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_INFO_Y + 32) * sy, line, col3, sx, sy);
            }
        }
    }

    {   /* [round F FF] the mod's own load_after rule beats the order set here: say which one */
        char dep[64];
        int sel = (s_selected_button >= 0 && s_selected_button < s_mods_rows)
                  ? td5_mods_ui_at(s_mods_page * MODS_ROWS + s_selected_button) : -1;
        if (sel >= 0 && td5_mods_ui_load_after_conflict(sel, dep, sizeof dep)) {
            snprintf(line, sizeof line, "%s %s", TR("STILL LOADS AFTER (ITS LOAD_AFTER RULE):"), dep);
            fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_INFO_Y + 52) * sy, line, 0xFFFFD060u, sx, sy);
        } else {
            fe_draw_small_text(FE_MENU_BTN_X * sx, (MODS_INFO_Y + 52) * sy,
                               TR("ENTER: ON/OFF   LEFT/RIGHT: LOAD ORDER (LOWER WINS)"), 0xFFC0C0C0u, sx, sy);
        }
    }
    if (td5_mods_ui_dirty())
        fe_draw_small_text(FE_MENU_BTN_X * sx, 444.0f * sy, TR("CHANGES APPLY ON THE NEXT START"),
                           0xFFE3D708u, sx, sy);
}

void Screen_ModsOptions(void)
{
    switch (s_inner_state) {
    case 0:
        frontend_init_return_screen(TD5_SCREEN_MODS);
        TD5_LOG_D(LOG_TAG, "ModsOptions: init (%d mods)", td5_mods_count());
        frontend_load_tga("Front_End/MainMenu.tga", "Front_End/FrontEnd.zip");
        s_mods_page = 0;
        mods_create_buttons(0);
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
            int active = (s_button_index >= 0) ? s_button_index : s_selected_button;
            int delta = frontend_option_delta();
            if (active >= 0 && active < s_mods_rows && delta != 0) {
                int pos = s_mods_page * MODS_ROWS + active;
                int np = td5_mods_ui_move(pos, delta > 0 ? 1 : -1);
                if (np != pos) {
                    td5_mods_ui_save();
                    s_mods_page = np / MODS_ROWS;
                    mods_create_buttons(np % MODS_ROWS);
                    frontend_play_sfx(2);
                } else {
                    frontend_play_sfx(10);
                }
                s_inner_state = 4;
            } else if (s_button_index >= 0 && s_button_index < s_mods_rows) {
                int mi = td5_mods_ui_at(s_mods_page * MODS_ROWS + s_button_index);
                const TD5_ModInfo *m = td5_mods_get(mi);
                if (m && m->state != TD5_MOD_ERROR) {
                    td5_mods_ui_set_enabled(mi, !m->next_enabled);
                    td5_mods_ui_save();
                    frontend_play_sfx(3);
                } else {
                    frontend_play_sfx(10);              /* a broken mod cannot be enabled */
                }
                mods_create_buttons(s_button_index);
                s_inner_state = 4;
            } else if (s_button_index >= 0 && s_button_index == s_mods_btn_prev && s_mods_page > 0) {
                s_mods_page--;
                mods_create_buttons(0);
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index >= 0 && s_button_index == s_mods_btn_next &&
                       s_mods_page < mods_pages() - 1) {
                s_mods_page++;
                mods_create_buttons(0);
                frontend_play_sfx(2);
                s_inner_state = 4;
            } else if (s_button_index >= 0 && s_button_index == s_mods_btn_ok) {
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
