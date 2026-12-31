// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Core menu overlay driver and public API.
 *
 * This file contains only the overlay state management and the main event loop.
 * All callbacks, actions, labels, and menu items have been extracted to:
 *   - menu_callbacks.c / menu_callbacks.h
 *   - menu_actions.c / menu_actions.h
 *   - menu_labels.c / menu_labels.h
 *   - menu_items.c / menu_items.h
 *   - menu_prompts.c / menu_prompts.h
 *   - menu_render.c
 *   - menu_env.c / menu_env.h
 */

#include <curses.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/curses_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/ui/keymap.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/menu_defs.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "menu_internal.h"
#include "menu_prompts.h"
#include "rr_panel.h"
#include "scan_list_modal.h"
#include "ui_job.h"
#include "ui_keys.h"
#include "ui_text.h"

static int g_overlay_open = 0;
static UiMenuFrame g_stack[8];
static int g_depth = 0;
static UiCtx g_ctx;
/* 1 while the overlay was opened for one modal alone (ui_menu_open_modal_async()): its frame is empty, and the overlay
   goes when the last modal does. */
static int g_modal_only = 0;

static UiCtx*
ui_menu_stable_ctx(const dsd_opts* opts, const dsd_state* state) {
    g_ctx.opts = opts;
    g_ctx.state = state;
    return &g_ctx;
}

static int
ui_frame_items_rows(const UiMenuFrame* f) {
    int rows = 1;
    if (f && f->h > 7) {
        rows = f->h - 7;
    }
    if (rows < 1) {
        rows = 1;
    }
    return rows;
}

/* The highlight only ever rests on selectable rows (enabled actions); status rows
   and separators are drawn but stepped over.

   A jump target is narrower still: it is where the highlight may arrive without the
   operator having stepped onto the row -- Home, End, and the row a frame opens on. A
   `no_jump` row is left out of that set, so no single keystroke can park Enter on it.
   The two helpers below answer "where may the highlight land", which is why the flag
   belongs in them and not in the arrow and paging walks -- those are how you
   deliberately reach such a row. */
static int
ui_is_jump_target(const NcMenuItem* it, const UiCtx* ctx) {
    return (it && !it->no_jump && ui_is_selectable(it, ctx)) ? 1 : 0;
}

static int
ui_first_selectable_idx(const NcMenuItem* items, size_t n, const UiCtx* ctx) {
    if (!items || n == 0) {
        return 0;
    }
    int fallback = -1;
    for (size_t i = 0; i < n; i++) {
        if (ui_is_jump_target(&items[i], ctx)) {
            return (int)i;
        }
        if (fallback < 0 && ui_is_selectable(&items[i], ctx)) {
            fallback = (int)i;
        }
    }
    /* Every selectable row opted out, so the guard has nothing left to protect:
       land on a real row rather than on a rule the highlight cannot show. */
    return (fallback >= 0) ? fallback : 0;
}

static int
ui_last_selectable_idx(const NcMenuItem* items, size_t n, const UiCtx* ctx) {
    if (!items || n == 0) {
        return 0;
    }
    int fallback = -1;
    for (size_t i = n; i > 0; i--) {
        if (ui_is_jump_target(&items[i - 1], ctx)) {
            return (int)(i - 1);
        }
        if (fallback < 0 && ui_is_selectable(&items[i - 1], ctx)) {
            fallback = (int)(i - 1);
        }
    }
    return (fallback >= 0) ? fallback : 0;
}

static int
ui_step_selectable(const NcMenuItem* items, size_t n, const UiCtx* ctx, int from, int dir, int steps) {
    if (!items || n == 0) {
        return 0;
    }
    if (steps < 1) {
        steps = 1;
    }
    const int delta = (dir < 0) ? -1 : 1;
    int idx = from;
    for (int i = 0; i < steps; i++) {
        int next = idx;
        while (1) {
            next += delta;
            if (next < 0 || next >= (int)n) {
                next = idx;
                break;
            }
            if (ui_is_selectable(&items[next], ctx)) {
                break;
            }
        }
        if (next == idx) {
            break;
        }
        idx = next;
    }
    return idx;
}

static void
ui_frame_keep_highlight_visible(UiMenuFrame* f, const UiCtx* ctx) {
    if (!f || !f->items || f->n == 0) {
        return;
    }
    int page_rows = ui_frame_items_rows(f);
    int vis_total = ui_visible_count_and_maxlab(f->items, f->n, ctx, NULL);
    int hi_pos = ui_visible_index_for_item(f->items, f->n, ctx, f->hi);
    f->top = ui_scroll_follow_selection(vis_total, page_rows, f->top, hi_pos);
}

static void
ui_overlay_breadcrumb(char* buf, size_t n) {
    if (!buf || n == 0) {
        return;
    }
    buf[0] = '\0';
    size_t off = 0;
    for (int i = 0; i < g_depth; i++) {
        const char* t = g_stack[i].title;
        if (!t || !*t) {
            continue;
        }
        int wrote = DSD_SNPRINTF(buf + off, n - off, "%s%s", (off > 0) ? " > " : "", t);
        if (wrote < 0) {
            break;
        }
        size_t w = (size_t)wrote;
        if (w >= (n - off)) {
            buf[n - 1] = '\0';
            break;
        }
        off += w;
    }
}

static void
ui_overlay_close_all(void) {
    rr_panel_close();
    scan_list_modal_close();
    for (int i = 0; i < g_depth; i++) {
        if (g_stack[i].win) {
            delwin(g_stack[i].win);
            g_stack[i].win = NULL;
        }
    }
    g_depth = 0;
    g_overlay_open = 0;
    g_modal_only = 0;
}

/* A prompt-only overlay has nothing under its modal: once no prompt, help, chooser, RadioReference panel or Scan lists
   modal is open and no job runs, it closes rather than leaving an empty frame on screen. */
static void
ui_menu_close_if_modal_done(void) {
    if (!g_modal_only || !g_overlay_open) {
        return;
    }
    if (ui_prompt_active() || ui_help_active() || ui_chooser_active() || rr_panel_active() || scan_list_modal_active()
        || ui_job_active()) {
        return;
    }
    ui_overlay_close_all();
}

static void
ui_overlay_pop_one(void) {
    if (g_depth <= 0) {
        return;
    }
    UiMenuFrame* cur = &g_stack[g_depth - 1];
    if (cur->win) {
        delwin(cur->win);
        cur->win = NULL;
    }
    g_depth--;
    if (g_depth <= 0) {
        g_depth = 0;
        g_overlay_open = 0;
    }
}

/* A submenu whose every row went away while it was open (Clear avoids empties Trunking > Avoids outside a running scan,
   issue #672) closes back to its parent, whose row for it the same rule now hides; the root keeps its rows. */
static void
ui_menu_pop_emptied_frames(const UiCtx* ctx) {
    while (g_depth > 1 && !ui_submenu_has_visible(g_stack[g_depth - 1].items, g_stack[g_depth - 1].n, ctx)) {
        ui_overlay_pop_one();
    }
}

static int
ui_menu_modal_handle_key(int ch) {
    if (ui_job_active() && ch != KEY_RESIZE) {
        return 1; /* what it comes to is about what is on the screen now */
    }
    if (ui_prompt_active()) {
        return ui_prompt_handle_key(ch);
    }
    if (ui_help_active()) {
        return ui_help_handle_key(ch);
    }
    if (ui_chooser_active()) {
        return ui_chooser_handle_key(ch);
    }
    if (rr_panel_active()) {
        return rr_panel_handle_key(ch);
    }
    if (scan_list_modal_active()) {
        return scan_list_modal_handle_key(ch);
    }
    return -1;
}

/* A frame's title is the label of the row that opened it. A row that renders its label names its frame the same way
   (Input > I/Q stream), never by its id, and again at every draw: an input switched while the submenu is open (from
   Qt or the API) renames it. */
static void
ui_frame_title_refresh(UiMenuFrame* f, const UiCtx* ctx) {
    const NcMenuItem* it = f->owner;
    if (!it) {
        return;
    }
    f->title = it->label ? it->label : it->id;
    if (it->label_fn) {
        const char* got = it->label_fn(ctx, f->title_buf, sizeof f->title_buf);
        if (got && *got) {
            f->title = got;
        }
    }
}

static void
ui_menu_refresh_titles(const UiCtx* ctx) {
    for (int i = 1; i < g_depth; i++) {
        ui_frame_title_refresh(&g_stack[i], ctx);
    }
}

static void
ui_menu_push_submenu(const NcMenuItem* it, const UiCtx* ctx) {
    if (!it || !it->submenu || it->submenu_len == 0) {
        return;
    }
    if (g_depth >= (int)(sizeof g_stack / sizeof g_stack[0])) {
        return;
    }
    UiMenuFrame* nf = &g_stack[g_depth++];
    DSD_MEMSET(nf, 0, sizeof(*nf));
    nf->items = it->submenu;
    nf->n = it->submenu_len;
    nf->hi = ui_first_selectable_idx(nf->items, nf->n, ctx);
    nf->top = 0;
    nf->owner = it;
    ui_frame_title_refresh(nf, ctx);
    ui_overlay_layout(nf, ctx);
}

static void
ui_menu_refresh_current_frame(const UiCtx* ctx) {
    if (!g_overlay_open || g_depth <= 0) {
        return;
    }
    UiMenuFrame* cf = &g_stack[g_depth - 1];
    if (!cf->items || cf->n == 0) {
        return;
    }
    if (!ui_is_selectable(&cf->items[cf->hi], ctx)) {
        cf->hi = ui_next_selectable(cf->items, cf->n, ctx, cf->hi, +1);
    }
    ui_overlay_layout(cf, ctx);
    ui_frame_keep_highlight_visible(cf, ctx);
    ui_overlay_recreate_if_needed(cf);
}

static void
ui_menu_open_help_if_leaf(const NcMenuItem* it) {
    if (!it || it->on_select) {
        return;
    }
    if ((it->submenu && it->submenu_len > 0) || !it->help || !*it->help) {
        return;
    }
    ui_help_open(it->help);
}

static int
ui_menu_activate_current(UiCtx* ctx) {
    if (!g_overlay_open || g_depth <= 0) {
        return 0;
    }
    UiMenuFrame* f = &g_stack[g_depth - 1];
    const NcMenuItem* it = &f->items[f->hi];
    if (!ui_is_selectable(it, ctx)) {
        return 1;
    }
    ui_menu_push_submenu(it, ctx);
    if (it->on_select) {
        it->on_select(ctx);
        if (dsd_exitflag_load()) {
            ui_overlay_close_all();
            return 1;
        }
        ui_menu_refresh_current_frame(ctx);
    }
    ui_menu_open_help_if_leaf(it);
    return 1;
}

static int
ui_menu_handle_resize(UiMenuFrame* f, const UiCtx* ctx, int ch) {
    if (ch != KEY_RESIZE) {
        return 0;
    }
#if DSD_CURSES_NEEDS_EXPLICIT_RESIZE
    // PDCurses doesn't auto-update dimensions on resize;
    // resize_term(0,0) queries actual console size.
    resize_term(0, 0);
#endif
    // Recompute layout and recreate window on next tick
    if (f->win) {
        delwin(f->win);
        f->win = NULL;
    }
    ui_overlay_layout(f, ctx);
    ui_frame_keep_highlight_visible(f, ctx);
    return 1;
}

static int
ui_menu_handle_arrow_keys(UiMenuFrame* f, const UiCtx* ctx, int ch) {
    if (ch == KEY_UP) {
        f->hi = ui_next_selectable(f->items, f->n, ctx, f->hi, -1);
        ui_frame_keep_highlight_visible(f, ctx);
        return 1;
    }
    if (ch == KEY_DOWN) {
        f->hi = ui_next_selectable(f->items, f->n, ctx, f->hi, +1);
        ui_frame_keep_highlight_visible(f, ctx);
        return 1;
    }
    return 0;
}

static int
ui_menu_handle_edge_keys(UiMenuFrame* f, const UiCtx* ctx, int ch) {
    if (ch == KEY_HOME) {
        f->hi = ui_first_selectable_idx(f->items, f->n, ctx);
        f->top = 0;
        return 1;
    }
    if (ch == KEY_END) {
        f->hi = ui_last_selectable_idx(f->items, f->n, ctx);
        f->top =
            ui_scroll_last_page_top(ui_visible_count_and_maxlab(f->items, f->n, ctx, NULL), ui_frame_items_rows(f));
        return 1;
    }
    return 0;
}

static int
ui_menu_handle_page_keys(UiMenuFrame* f, const UiCtx* ctx, int ch) {
    int dir = 0;
    if (ch == KEY_PPAGE) {
        dir = -1;
    } else if (ch == KEY_NPAGE) {
        dir = +1;
    } else {
        return 0;
    }
    int page = ui_scroll_page_step_from_rows(ui_frame_items_rows(f));
    f->hi = ui_step_selectable(f->items, f->n, ctx, f->hi, dir, page);
    f->top += (dir < 0) ? -page : page;
    ui_frame_keep_highlight_visible(f, ctx);
    return 1;
}

static int
ui_menu_handle_help_key(UiMenuFrame* f, const UiCtx* ctx, int ch) {
    if (ch != 'h' && ch != 'H') {
        return 0;
    }
    const NcMenuItem* it = &f->items[f->hi];
    if (ui_is_enabled(it, ctx) && it->help && *it->help) {
        ui_help_open(it->help);
    }
    return 1;
}

/* Esc and Left only. 'q' quits the program from the main screen, so letting it
   also mean "back" here made one keypress too many after the menu closed exit
   the decoder. */
static int
ui_menu_handle_back_key(int ch) {
    if (ch != KEY_LEFT && ch != DSD_KEY_ESC) {
        return 0;
    }
    if (g_depth > 1) {
        ui_overlay_pop_one();
    } else {
        ui_overlay_close_all();
    }
    return 1;
}

static int
ui_menu_is_activate_key(int ch) {
    return ch == KEY_RIGHT || ui_key_is_enter(ch);
}

/*
 * The decoder's toast (dsd_state::ui_msg) is the outcome of most commands a row posts -- an import or a reload says what
 * it loaded or why it refused -- and the main screen shows it on a line an open menu can cover (on an 80x24 terminal
 * the Channels & groups overlay does). Each new toast in the frame's snapshot goes to the menu's status line too: new by
 * its sequence (a command run twice within a second sets the same text and expiry), or by its text or expiry for a
 * toast set without one. It is sanitized as the text model draws (a path can carry any byte), and held no longer than
 * the decoder holds it. A toast already live when the menu opens is the main screen's, not an answer to the menu.
 */
static struct {
    char text[sizeof(((dsd_state*)0)->ui_msg)];
    time_t expire;
    uint32_t seq;
} g_toast_seen;

static int
ui_menu_toast_is_new(const dsd_state* state) {
    return state->ui_msg_seq != g_toast_seen.seq || state->ui_msg_expire != g_toast_seen.expire
           || strncmp(state->ui_msg, g_toast_seen.text, sizeof g_toast_seen.text) != 0;
}

static void
ui_menu_toast_mark_seen(const dsd_state* state) {
    DSD_MEMCPY(g_toast_seen.text, state->ui_msg, sizeof g_toast_seen.text);
    g_toast_seen.text[sizeof g_toast_seen.text - 1U] = '\0';
    g_toast_seen.expire = state->ui_msg_expire;
    g_toast_seen.seq = state->ui_msg_seq;
}

static void
ui_menu_follow_decoder_toast(const dsd_state* state) {
    if (!state || state->ui_msg[0] == '\0' || state->ui_msg_expire <= dsd_realtime_time()
        || !ui_menu_toast_is_new(state)) {
        return;
    }
    ui_menu_toast_mark_seen(state);
    char shown[sizeof g_toast_seen.text];
    (void)ui_text_sanitize(ui_text_unicode_output(), g_toast_seen.text, strlen(g_toast_seen.text), shown, sizeof shown);
    ui_statusf("%s", shown);
    ui_status_expire_by(state->ui_msg_expire);
    ui_job_decoder_spoke();
}

void
ui_menu_open_async(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return; /* nothing published yet: the menu reads only the frame's snapshot pair */
    }
    UiCtx* ctx = ui_menu_stable_ctx(opts, state);
    const NcMenuItem* items = NULL;
    size_t n = 0;
    ui_menu_get_main_items(&items, &n, ctx);
    if (!items || n == 0) {
        return;
    }
    // If no default config exists yet, provide a small hint so users starting
    // from CLI arguments discover the Config menu for saving defaults. The
    // config service looks at the file; the menu does no I/O (issue #672). A session
    // that nobody typed makes no default config.
    char cfg_path[1024];
    if (state->config_start_kind == (int)DSD_START_TYPED && dsd_app_config_default_missing(cfg_path, sizeof cfg_path)) {
        ui_statusf("No default config; use Config menu to save to %s", cfg_path);
    }
    ui_menu_toast_mark_seen(state);
    g_overlay_open = 1;
    g_depth = 1;
    g_modal_only = 0;
    DSD_MEMSET(g_stack, 0, sizeof(g_stack));
    g_stack[0].items = items;
    g_stack[0].n = n;
    g_stack[0].hi = ui_first_selectable_idx(items, n, ctx);
    g_stack[0].top = 0;
    g_stack[0].title = "Main Menu";
    ui_overlay_layout(&g_stack[0], ctx);
}

/* No "No default config" hint: nothing shows a menu toast here, and the entry is not the menu. */
void
ui_menu_open_modal_async(const dsd_opts* opts, const dsd_state* state, nc_action_fn open_modal) {
    if (!open_modal || !opts || !state) {
        return;
    }
    UiCtx* ctx = ui_menu_stable_ctx(opts, state);
    ui_menu_toast_mark_seen(state);
    g_overlay_open = 1;
    g_depth = 1;
    g_modal_only = 1;
    DSD_MEMSET(g_stack, 0, sizeof(g_stack));
    open_modal(ctx);
    ui_menu_close_if_modal_done();
}

int
ui_menu_is_open(void) {
    return g_overlay_open;
}

enum {
    /* A prompt's cancel can open another prompt or chooser; a few passes close what that opens too. */
    UI_OVERLAY_SHUTDOWN_PASSES = 4,
};

void
ui_overlays_shutdown(void) {
    ui_job_shutdown();
    ui_help_close();
    for (int pass = 0; pass < UI_OVERLAY_SHUTDOWN_PASSES && (ui_prompt_active() || ui_chooser_active()); pass++) {
        ui_prompt_close_all();
        ui_chooser_close();
    }
    ui_overlay_close_all();
    DSD_MEMSET(g_stack, 0, sizeof(g_stack));
    g_ctx.opts = NULL;
    g_ctx.state = NULL;
}

int
ui_menu_handle_key(int ch, const dsd_opts* opts, const dsd_state* state) {
    UiCtx* ctx = ui_menu_stable_ctx(opts, state);
    if (!g_overlay_open || g_depth <= 0) {
        return 0;
    }
    int modal_rc = ui_menu_modal_handle_key(ch);
    if (modal_rc >= 0) {
        ui_menu_close_if_modal_done();
        return modal_rc;
    }
    UiMenuFrame* f = &g_stack[g_depth - 1];
    if (!f->items || f->n == 0) {
        ui_overlay_close_all();
        return 1;
    }
    if (ui_menu_handle_resize(f, ctx, ch)) {
        return 1;
    }
    if (ch == ERR) {
        return 0;
    }
    if (ui_menu_handle_arrow_keys(f, ctx, ch)) {
        return 1;
    }
    if (ui_menu_handle_edge_keys(f, ctx, ch)) {
        return 1;
    }
    if (ui_menu_handle_page_keys(f, ctx, ch)) {
        return 1;
    }
    if (ui_menu_handle_help_key(f, ctx, ch)) {
        return 1;
    }
    if (ui_menu_handle_back_key(ch)) {
        return 1;
    }
    if (ui_menu_is_activate_key(ch)) {
        return ui_menu_activate_current(ctx);
    }
    return 0;
}

void
ui_menu_tick(const dsd_opts* opts, const dsd_state* state) {
    const UiCtx* ctx = ui_menu_stable_ctx(opts, state);
    /* A modal closed outside the key handling never leaves a prompt-only overlay's empty frame to draw. */
    ui_menu_close_if_modal_done();
    if (!g_overlay_open || g_depth <= 0) {
        return;
    }
    /* First: what the ticks below say, the answer to a deletion for one, is about what the user is doing here. */
    ui_menu_follow_decoder_toast(state);
    ui_job_tick();
    rr_panel_tick(opts, state);
    scan_list_modal_tick(opts, state);
    /* The RR panel's tick can end it, and the Scan lists modal's closes it with the session it was opened on: a
       modal-only overlay that held nothing else closes now, not after an empty frame. */
    ui_menu_close_if_modal_done();
    ui_menu_pop_emptied_frames(ctx);
    if (!g_overlay_open || g_depth <= 0) {
        return;
    }
    // Render Prompt overlay (highest priority) - delegate to menu_prompts.c
    if (ui_prompt_active()) {
        ui_prompt_render();
        return;
    }
    // Render Help overlay if active - delegate to menu_prompts.c
    if (ui_help_active()) {
        ui_help_render();
        return;
    }
    // Render chooser if active - delegate to menu_prompts.c
    if (ui_chooser_active()) {
        ui_chooser_render();
        return;
    }
    if (rr_panel_active()) {
        rr_panel_render();
        return;
    }
    if (scan_list_modal_active()) {
        scan_list_modal_render();
        return;
    }
    ui_menu_refresh_titles(ctx);
    UiMenuFrame* f = &g_stack[g_depth - 1];
    if (f->items && f->n > 0 && !ui_is_selectable(&f->items[f->hi], ctx)) {
        f->hi = ui_next_selectable(f->items, f->n, ctx, f->hi, +1);
    }
    // Ensure window exists with up-to-date geometry
    ui_overlay_layout(f, ctx);
    ui_frame_keep_highlight_visible(f, ctx);
    ui_overlay_recreate_if_needed(f);
    ui_overlay_ensure_window(f);
    if (!f->win) {
        return;
    }
    char breadcrumb[256];
    ui_overlay_breadcrumb(breadcrumb, sizeof breadcrumb);
    ui_draw_menu(f->win, f->items, f->n, f->hi, &f->top, breadcrumb, ctx);
}
