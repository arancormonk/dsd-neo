// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Internal shared structures and helpers for menu subsystem.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_MENU_INTERNAL_H_
#define DSD_NEO_SRC_UI_TERMINAL_MENU_INTERNAL_H_

#include <curses.h>
#include <stddef.h>

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include "dsd-neo/ui/menu_core.h"
#include "dsd-neo/ui/ui_prims.h"

// Shared UI context passed to callbacks (full definition; forward-declared in menu_defs.h): the current frame's
// published snapshot pair, read-only (issue #672, B9). menu_core.c keeps one, updated at every entry point, so a
// callback answered frames later reads the frame it runs in.
typedef struct UiCtx {
    const dsd_opts* opts;
    const dsd_state* state;
} UiCtx;

// Menu frame in overlay stack (owned/managed by menu_core.c)
typedef struct {
    const NcMenuItem* items;
    size_t n;
    int hi;
    int top;
    const char* title;
    /* The row that opened this frame (NULL for the root), and the title its label_fn rendered (the radio submenu names
       its input), which @c title points into; rendered again at each draw, so it follows an input switch. */
    const NcMenuItem* owner;
    char title_buf[96];
    WINDOW* win;
    int w, h;
    int y, x;
} UiMenuFrame;

// ---- Context structures shared between actions and callbacks ----
// These are allocated by act_* functions and consumed by cb_* functions

typedef struct {
    UiCtx* c;
    char host[256];
    int port;
} UdpOutCtx;

typedef struct {
    UiCtx* c;
    char host[256];
    int port;
} TcpLinkCtx;

typedef struct {
    UiCtx* c;
} TcpWavSymCtx;

typedef struct {
    UiCtx* c;
    char addr[128];
    int port;
} UdpInCtx;

typedef struct {
    UiCtx* c;
    char host[256];
    int port;
} RigCtx;

typedef struct {
    UiCtx* c;
    int step;
    unsigned long long w, s, n;
} P2Ctx;

typedef struct {
    UiCtx* c;
    const char* name;
} P25NumCtx;

typedef struct {
    UiCtx* c;
    int step;
    unsigned long long H, K1, K2, K3, K4;
} HyCtx;

typedef struct {
    UiCtx* c;
    int step;
    unsigned long long K1, K2, K3, K4;
} AesCtx;

typedef struct {
    UiCtx* c;
    char name[64];
} EnvEditCtx;

typedef struct {
    UiCtx* c;
} M17Ctx;

// Pulse device selection context
typedef struct {
    UiCtx* c;
    const char** labels;
    const char** names;
    char** bufs;
    /* Per entry, 1 when its device's own name is too long to open it by (dsd_audio_device::name_too_long): it is
       listed, never picked. NULL for none. A NULL name with no mark is a copy that failed. */
    unsigned char* too_long;
    int n;
} PulseSelCtx;

/* A config path prompt holds a whole config path, as long as the session's autosave keeps (issue #1024): a cut path
   names another file. A status line that names one cuts it to UI_CONFIG_STATUS_PATH_MAX bytes, so what follows it
   shows. */
enum { UI_CONFIG_PATH_PROMPT_CAP = 1024, UI_CONFIG_STATUS_PATH_MAX = 120 };

/* The status line after a Save as or Save as default (dsd_app_config_save() result @p rc for @p path). */
static inline void
ui_config_say_saved(const char* path, int rc) {
    if (rc == 0) {
        ui_statusf("Config saved to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    } else if (rc > 0) {
        /* Written, but the session's autosave does not name it: a held exit autosave stays held (issue #1024). */
        ui_statusf("Config saved to %.*s; autosave target not changed", UI_CONFIG_STATUS_PATH_MAX, path);
    } else {
        ui_statusf("Failed to save config to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    }
}

// Config profile selection context
typedef struct {
    char path[1024];
    const char** labels;
    const char** names;
    int n;
} ProfileSelCtx;

static inline int
ui_scroll_page_step_from_rows(int page_rows) {
    if (page_rows <= 1) {
        return 1;
    }
    return page_rows - 1;
}

static inline int
ui_scroll_clamp_top(int total, int page_rows, int top) {
    if (total <= 0 || page_rows <= 0 || total <= page_rows) {
        return 0;
    }
    if (top < 0) {
        top = 0;
    }
    if (top > total - page_rows) {
        top = total - page_rows;
    }
    return top;
}

static inline int
ui_scroll_last_page_top(int total, int page_rows) {
    return ui_scroll_clamp_top(total, page_rows, total - page_rows);
}

static inline int
ui_scroll_follow_selection(int total, int page_rows, int top, int sel_pos) {
    if (total <= 0 || page_rows <= 0) {
        return 0;
    }
    if (sel_pos < 0) {
        sel_pos = 0;
    }
    if (sel_pos >= total) {
        sel_pos = total - 1;
    }
    top = ui_scroll_clamp_top(total, page_rows, top);
    if (sel_pos < top) {
        top = sel_pos;
    } else if (sel_pos >= top + page_rows) {
        top = sel_pos - page_rows + 1;
    }
    return ui_scroll_clamp_top(total, page_rows, top);
}

// ---- Visibility helpers (from menu_render.c) ----
// "Enabled" rows are drawn (actions, status rows, separators); "selectable" rows are
// the enabled action rows, the only ones the highlight can rest on.
int ui_is_enabled(const NcMenuItem* it, const void* ctx);
int ui_is_selectable(const NcMenuItem* it, const void* ctx);
int ui_submenu_has_visible(const NcMenuItem* items, size_t n, const void* ctx);
int ui_next_selectable(const NcMenuItem* items, size_t n, const void* ctx, int from, int dir);
int ui_visible_index_for_item(const NcMenuItem* items, size_t n, const void* ctx, int idx);

// ---- Render helpers (from menu_render.c) ----
/**
 * @brief Format one row exactly as it is drawn: label left, hotkey right-aligned.
 *
 * Pure (no curses). With a hotkey the row is exactly @p width columns and the
 * label is truncated before the hotkey or its two-column gap ever is; without
 * one it is the bare label, truncated to @p width. A separator formats as "".
 *
 * @return Characters written to @p out.
 */
int ui_menu_format_row(const NcMenuItem* it, const void* ctx, int width, char* out, size_t out_size);
void ui_draw_menu(WINDOW* win, const NcMenuItem* items, size_t n, int hi, int* top_io, const char* title,
                  const void* ctx);
void ui_overlay_layout(UiMenuFrame* f, const void* ctx);
void ui_overlay_ensure_window(UiMenuFrame* f);
void ui_overlay_recreate_if_needed(UiMenuFrame* f);
int ui_visible_count_and_maxlab(const NcMenuItem* items, size_t n, const void* ctx, int* out_maxlab);

#ifdef DSD_NEO_TEST_HOOKS
const char* ui_menu_item_label_for_test(const NcMenuItem* it, const void* ctx, char* out, size_t out_size);
int ui_overlay_cap_then_floor_for_test(int value, int max_value, int min_value);
int ui_overlay_center_axis_for_test(int outer, int inner);
int ui_overlay_compute_width_for_test(const UiMenuFrame* f, int maxlab);
int ui_overlay_compute_height_for_test(int visible_items);
void ui_overlay_layout_for_test(UiMenuFrame* f, const void* ctx, int term_h, int term_w);
#endif

// Chooser helpers are declared in menu_prompts.h

#endif /* DSD_NEO_SRC_UI_TERMINAL_MENU_INTERNAL_H_ */
