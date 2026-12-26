// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression coverage for ncurses hotkeys:
 *  - 'h' (event history cycle) must work without queue drain latency.
 *  - 'k'/'l' (TG hold) must capture slot TG deterministically at keypress time.
 *  - ','/'.' (spectrum FFT size) must work in a radio build without librtlsdr
 *    (SoapySDR or Airspy only), so the handler is compiled with USE_RADIO alone.
 *  - Enter and keypad Enter (PDCurses PADENTER) open the menu unless the M17
 *    encoder is active.
 *  - '=' opens the frequency entry alone over the main screen, and so do PDCurses
 *    Shift+Enter and Shift+keypad Enter (issue #671).
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/ui/keymap.h>
#include <dsd-neo/ui/menu_core.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../test_support/shown_action_stub.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "menu_actions.h"
#include "ui_keys.h"
#include "ui_shown.h"

#ifdef USE_RTLSDR
#error "This test must compile the hotkey handler with USE_RADIO only."
#endif
#ifndef USE_RADIO
#error "This test must compile the hotkey handler with USE_RADIO."
#endif

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

/* Function under test (compiled from src/ui/terminal/dsd_ncurses_handler.c). */
uint8_t dsd_terminal_handle_input(const dsd_opts* opts, const dsd_state* state, int c);

/* --- Stubs for external dependencies referenced by dsd_ncurses_handler.c --- */
typedef struct {
    int id;
    size_t n;
    uint8_t data[sizeof(dsd_app_call_action_payload)];
    int calls;
} UiPostCapture;

static void
seed_voice_call_ids(dsd_state* state, uint8_t slot, int protocol, uint64_t target, uint64_t source) {
    dsd_call_observation observation = {0};
    observation.protocol = protocol;
    observation.slot = slot;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = target;
    observation.policy_target_id = target;
    observation.ota_source_id = source;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

static void
seed_voice_call(dsd_state* state, uint8_t slot, int protocol, uint64_t target) {
    seed_voice_call_ids(state, slot, protocol, target, 0U);
}

static UiPostCapture g_cap;
static int g_redraw_calls = 0;
static int g_history_mode = 1;
static int g_history_cycle_calls = 0;
static int g_menu_open = 0;
static int g_menu_handle_key_calls = 0;
static int g_menu_last_key = ERR;
static int g_menu_open_async_calls = 0;
static int g_modal_open_calls = 0;
static nc_action_fn g_modal_opener = NULL;
static unsigned long g_key_modifiers = 0UL;

static int
capture_command(int cmd_id, const void* payload, size_t payload_sz) { // NOLINT(misc-use-internal-linkage)
    g_cap.id = cmd_id;
    g_cap.n = payload_sz;
    if (payload_sz > sizeof(g_cap.data)) {
        payload_sz = sizeof(g_cap.data);
    }
    if (payload && payload_sz > 0) {
        DSD_MEMCPY(g_cap.data, payload, payload_sz);
    } else {
        DSD_MEMSET(g_cap.data, 0, sizeof(g_cap.data));
    }
    g_cap.calls++;
    return 0;
}

int
dsd_app_command_action(int cmd_id) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, NULL, 0U);
}

int
dsd_app_command_call_action(int cmd_id, const dsd_app_call_action_payload* shown) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, shown, sizeof *shown);
}

int
dsd_app_command_scan_action(int cmd_id, const dsd_app_scan_action_payload* shown) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, shown, sizeof *shown);
}

int
dsd_app_command_set_i32(int cmd_id, int32_t value) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_u8(int cmd_id, uint8_t value) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_u32(int cmd_id, uint32_t value) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_float(int cmd_id, float value) { // NOLINT(misc-use-internal-linkage)
    return capture_command(cmd_id, &value, sizeof value);
}

/* The spectrum keys read the receiver's metrics from the frame's pair (issue #672, B9); no snapshot is acquired. */
static const dsd_opts* g_metrics_opts;
static const dsd_state* g_metrics_state;

int
dsd_app_frontend_get_metrics_for_snapshot(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                          unsigned int snr_fallbacks) { // NOLINT(misc-use-internal-linkage)
    g_metrics_opts = opts;
    g_metrics_state = state;
    (void)snr_fallbacks;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->spectrum_size = 256;
    return 0;
}

void
dsd_telemetry_request_redraw(void) { // NOLINT(misc-use-internal-linkage)
    g_redraw_calls++;
}

int
dsd_app_frontend_history_get_mode(void) { // NOLINT(misc-use-internal-linkage)
    return g_history_mode;
}

void
dsd_app_frontend_history_set_mode(int mode) { // NOLINT(misc-use-internal-linkage)
    g_history_mode = mode % 3;
    if (g_history_mode < 0) {
        g_history_mode += 3;
    }
}

int
dsd_app_frontend_history_cycle_mode(void) { // NOLINT(misc-use-internal-linkage)
    g_history_cycle_calls++;
    dsd_app_frontend_history_set_mode(g_history_mode + 1);
    return g_history_mode;
}

int
ui_menu_is_open(void) { // NOLINT(misc-use-internal-linkage)
    return g_menu_open;
}

int
ui_menu_handle_key(int ch, const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    g_menu_handle_key_calls++;
    g_menu_last_key = ch;
    return 0;
}

void
ui_menu_open_async(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    g_menu_open_async_calls++;
}

void
ui_menu_open_modal_async(const dsd_opts* opts, const dsd_state* state,
                         nc_action_fn open_modal) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    g_modal_open_calls++;
    g_modal_opener = open_modal;
}

/* The frequency entry's opener: the handler only hands it to the prompt-only overlay. */
void
act_freq_key(void* v) { // NOLINT(misc-use-internal-linkage)
    (void)v;
}

/* The Scan lists modal's opener (issue #697): the handler only hands it to the modal-only overlay. */
void
act_scan_lists(void* v) { // NOLINT(misc-use-internal-linkage)
    (void)v;
}

/* PDCurses reports the modifiers held with the key getch() returned last (tests/ui/curses.h). */
unsigned long
PDC_get_key_modifiers(void) { // NOLINT(misc-use-internal-linkage)
    return g_key_modifiers;
}

WINDOW* stdscr = NULL;

/* The handler drains an escape sequence through the terminal's key read; no key is waiting here. */
int
ui_read_key(void) {
    return ERR;
}

static void
cap_reset(void) {
    DSD_MEMSET(&g_cap, 0, sizeof(g_cap));
    g_redraw_calls = 0;
    g_history_cycle_calls = 0;
    g_history_mode = 1;
    g_menu_open = 0;
    g_menu_handle_key_calls = 0;
    g_menu_last_key = ERR;
    g_menu_open_async_calls = 0;
    g_modal_open_calls = 0;
    g_modal_opener = NULL;
    g_key_modifiers = 0UL;
}

static uint32_t
cap_u32(void) {
    uint32_t v = 0;
    DSD_MEMCPY(&v, g_cap.data, sizeof(v));
    return v;
}

static int32_t
cap_i32(void) {
    int32_t v = 0;
    DSD_MEMCPY(&v, g_cap.data, sizeof(v));
    return v;
}

static float
cap_f32(void) {
    float v = 0.0f;
    DSD_MEMCPY(&v, g_cap.data, sizeof(v));
    return v;
}

int
main(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        free(state);
        free(opts);
        return 1;
    }

    /* Null inputs are treated as consumed and do not enqueue commands. */
    cap_reset();
    assert(dsd_terminal_handle_input(NULL, state, DSD_KEY_MUTE_LOWER) == 1);
    assert(g_cap.calls == 0);
    assert(dsd_terminal_handle_input(opts, NULL, DSD_KEY_MUTE_LOWER) == 1);
    assert(g_cap.calls == 0);

    /* Issue #672 (B9): before the first publication (no state snapshot) the keys read no decoder struct, and Quit is
       the one key that still works: Enter opens no menu, '=' no frequency entry, the TG hold keys hold nothing. */
    cap_reset();
    g_menu_open = 0;
    g_menu_open_async_calls = 0;
    g_modal_open_calls = 0;
    assert(dsd_terminal_handle_input(opts, NULL, DSD_KEY_QUIT) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_QUIT);
    cap_reset();
    assert(dsd_terminal_handle_input(NULL, NULL, DSD_KEY_QUIT) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_QUIT);
    cap_reset();
    assert(dsd_terminal_handle_input(opts, NULL, DSD_KEY_ENTER) == 1);
    assert(dsd_terminal_handle_input(opts, NULL, DSD_KEY_TUNE) == 1);
    assert(dsd_terminal_handle_input(opts, NULL, DSD_KEY_TG_HOLD1) == 1);
    assert(g_menu_open_async_calls == 0);
    assert(g_modal_open_calls == 0);
    assert(g_cap.calls == 0);

    /* Open menu overlay should receive keys before hotkeys and keep input consumed. */
    cap_reset();
    g_menu_open = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_HISTORY) == 1);
    assert(g_menu_handle_key_calls == 1);
    assert(g_menu_last_key == DSD_KEY_HISTORY);
    assert(g_history_cycle_calls == 0);
    assert(g_cap.calls == 0);

    /* Open menu overlay should ignore no-key polls without dispatching. */
    cap_reset();
    g_menu_open = 1;
    assert(dsd_terminal_handle_input(opts, state, -1) == 1);
    assert(g_menu_handle_key_calls == 0);
    assert(g_cap.calls == 0);

    /* Escape drains pending bytes and consumes the key without queueing. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_ESC) == 1);
    assert(g_cap.calls == 0);
    assert(g_history_cycle_calls == 0);

    /* 'h' must cycle immediately in UI thread (no command queue dependency). */
    cap_reset();
    opts->frontend_terminal_display.terminal_history = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_HISTORY) == 1);
    assert(dsd_app_frontend_history_get_mode() == 2);
    assert(g_cap.calls == 0);
    assert(g_history_cycle_calls == 1);
    assert(g_redraw_calls == 1);
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_HISTORY) == 1);
    assert(dsd_app_frontend_history_get_mode() == 0);
    assert(g_cap.calls == 0);
    assert(g_history_cycle_calls == 2);
    assert(g_redraw_calls == 2);

    /* Delta hotkeys should post signed/floating payloads immediately. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_GAIN_PLUS) == 1);
    assert(g_cap.id == DSD_APP_CMD_GAIN_DELTA);
    assert(g_cap.n == sizeof(int32_t));
    assert(cap_i32() == 1);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_AGAIN_MINUS) == 1);
    assert(g_cap.id == DSD_APP_CMD_AGAIN_DELTA);
    assert(cap_i32() == -1);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_CONST_GATE_DEC) == 1);
    assert(g_cap.id == DSD_APP_CMD_CONST_GATE_DELTA);
    assert(g_cap.n == sizeof(float));
    assert(cap_f32() < -0.019f && cap_f32() > -0.021f);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_PPM_DOWN) == 1);
    assert(g_cap.id == DSD_APP_CMD_PPM_DELTA);
    assert(cap_i32() == -1);

    /* 'k' should set hold from slot-1 TG when no hold is active. */
    cap_reset();
    state->tg_hold = 0;
    seed_voice_call(state, 0, DSD_SYNC_DMR_BS_VOICE_POS, 1001);
    opts->frame_nxdn48 = 0;
    opts->frame_nxdn96 = 0;
    opts->frame_provoice = 0;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD1) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_TG_HOLD_SET);
    assert(g_cap.n == sizeof(uint32_t));
    assert(cap_u32() == 1001U);

    /* 'k' should clear hold (post 0) when hold is already active. */
    cap_reset();
    state->tg_hold = 4242;
    seed_voice_call(state, 0, DSD_SYNC_DMR_BS_VOICE_POS, 9999);
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD1) == 1);
    assert(g_cap.id == DSD_APP_CMD_TG_HOLD_SET);
    assert(cap_u32() == 0U);

    /* 'k' holds only an ID a hold can name, the choice TG_HOLD_TOGGLE makes: an M17 destination is a callsign address,
       however small its encoding (1 is a one-letter callsign), so it holds nothing, and with no hold shown it sends
       nothing: a release there could clear a hold another frontend has queued. */
    cap_reset();
    state->tg_hold = 0;
    seed_voice_call(state, 0, DSD_SYNC_M17_STR_POS, 1U);
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD1) == 1);
    assert(g_cap.calls == 0);

    /* A private call whose callee is not known yet is held by its caller, as the policy holds it by either party. */
    cap_reset();
    state->tg_hold = 0;
    {
        dsd_call_observation observation = {0};
        observation.protocol = DSD_SYNC_NXDN_POS;
        observation.slot = 0;
        observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
        observation.ota_source_id = 4242U;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    }
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD1) == 1);
    assert(g_cap.id == DSD_APP_CMD_TG_HOLD_SET);
    assert(cap_u32() == 4242U);

    /* 'l' should set hold from slot-2 TG when no hold is active. */
    cap_reset();
    state->tg_hold = 0;
    seed_voice_call(state, 1, DSD_SYNC_DMR_BS_VOICE_POS, 2002);
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD2) == 1);
    assert(g_cap.id == DSD_APP_CMD_TG_HOLD_SET);
    assert(cap_u32() == 2002U);

    /* NXDN fallback path for slot-1 hold when DMR/P25 TG is absent. */
    cap_reset();
    state->tg_hold = 0;
    seed_voice_call(state, 0, DSD_SYNC_NXDN_POS, 3003);
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 0;
    opts->frame_provoice = 0;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD1) == 1);
    assert(g_cap.id == DSD_APP_CMD_TG_HOLD_SET);
    assert(cap_u32() == 3003U);

    /* A standard-addressing ProVoice group call with no target is not held by its source LID: the audio gate judges a
       group call by its target, so that hold muted the very call. With nothing to hold, the key sends nothing. */
    cap_reset();
    state->tg_hold = 0;
    seed_voice_call_ids(state, 1, DSD_SYNC_PROVOICE_POS, 0U, 4004U);
    state->ea_mode = 0;
    opts->frame_nxdn48 = 0;
    opts->frame_nxdn96 = 0;
    opts->frame_provoice = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TG_HOLD2) == 1);
    assert(g_cap.calls == 0);

    /* Crypto-affecting hotkeys should post the expected command intents. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_FORCE_PRIV) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_FORCE_PRIV_TOGGLE);
    assert(g_cap.n == 0);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, '6') == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_FORCE_RC4_TOGGLE);
    assert(g_cap.n == 0);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TRUNK_ENC) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_TRUNK_ENC_TOGGLE);
    assert(g_cap.n == 0);

    /* Next and Previous channel: L steps forward, J back. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_CHANNEL_CYCLE) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_CHANNEL_CYCLE);
    assert(g_cap.n == 0);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_CHANNEL_PREV) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_CHANNEL_CYCLE_PREV);
    assert(g_cap.n == 0);

    /* On-the-fly scan controls: hold and avoid the channel/target last drawn on air (issue #1086). */
    const int roll_before = state->lcn_freq_roll;
    state->lcn_freq_roll = 3;
    ui_shown_note_screen(opts, state);
    ui_shown_key_typed_at(NULL);
    state->lcn_freq_roll = 4;
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SCAN_HOLD) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_SCAN_HOLD_TOGGLE);
    assert(shown_action_stub_scan(g_cap.data, g_cap.n).on_air.row == 3);
    assert(shown_action_stub_scan(g_cap.data, g_cap.n).hold == 1U);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SCAN_AVOID) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_SCAN_AVOID);
    assert(shown_action_stub_scan(g_cap.data, g_cap.n).on_air.row == 3);
    state->lcn_freq_roll = roll_before;
    ui_shown_forget();

    /* Enter opens the menu only when the M17 encoder is not active. */
    cap_reset();
    opts->m17encoder = 0;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_ENTER) == 1);
    assert(g_menu_open_async_calls == 1);
    assert(g_cap.calls == 0);

    cap_reset();
    opts->m17encoder = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_ENTER) == 1);
    assert(g_menu_open_async_calls == 0);
    assert(g_cap.calls == 0);

    /* Keypad Enter on Windows (PDCurses PADENTER) is Enter too, inert the same way under the M17 encoder (B13). */
    cap_reset();
    opts->m17encoder = 0;
    assert(dsd_terminal_handle_input(opts, state, PADENTER) == 1);
    assert(g_menu_open_async_calls == 1);
    assert(g_cap.calls == 0);

    cap_reset();
    opts->m17encoder = 1;
    assert(dsd_terminal_handle_input(opts, state, PADENTER) == 1);
    assert(g_menu_open_async_calls == 0);
    assert(g_cap.calls == 0);

    /* '=' opens the frequency entry over the main screen, prompt only, and posts nothing itself (issue #671). The M17
       encoder does not gate it: Enter is inert there only because the encoder's own keys take it. */
    for (int encoder = 0; encoder <= 1; encoder++) {
        cap_reset();
        opts->m17encoder = encoder;
        assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TUNE) == 1);
        assert(g_modal_open_calls == 1);
        assert(g_modal_opener == act_freq_key);
        assert(g_menu_open_async_calls == 0);
        assert(g_cap.calls == 0);
    }
    opts->m17encoder = 0;

    /* '#' opens the Scan lists modal over the main screen and posts nothing itself (issue #697); the opener decides from
       the snapshots whether there are lists to switch. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SCAN_LISTS) == 1);
    assert(g_modal_open_calls == 1);
    assert(g_modal_opener == act_scan_lists);
    assert(g_menu_open_async_calls == 0);
    assert(g_cap.calls == 0);
    cap_reset();
    g_menu_open = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SCAN_LISTS) == 1);
    assert(g_menu_handle_key_calls == 1 && g_menu_last_key == DSD_KEY_SCAN_LISTS);
    assert(g_modal_open_calls == 0);
    g_menu_open = 0;

    /* With the overlay open, '=' is the overlay's key (a prompt types it), never a second entry. */
    cap_reset();
    g_menu_open = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TUNE) == 1);
    assert(g_menu_handle_key_calls == 1);
    assert(g_menu_last_key == DSD_KEY_TUNE);
    assert(g_modal_open_calls == 0);

    /* Windows (PDCurses): Shift+Enter arrives as Enter with the Shift modifier, and opens the entry as '=' does; plain
       Enter still opens the menu. */
    cap_reset();
    g_key_modifiers = PDC_KEY_MODIFIER_SHIFT;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_ENTER) == 1);
    assert(g_modal_open_calls == 1);
    assert(g_modal_opener == act_freq_key);
    assert(g_menu_open_async_calls == 0);
    assert(g_cap.calls == 0);

    cap_reset();
    g_key_modifiers = PDC_KEY_MODIFIER_SHIFT;
    assert(dsd_terminal_handle_input(opts, state, '\r') == 1);
    assert(g_modal_open_calls == 1);
    assert(g_menu_open_async_calls == 0);

    /* Shift+keypad Enter has its own code; plain keypad Enter is Enter. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, SHF_PADENTER) == 1);
    assert(g_modal_open_calls == 1);
    assert(g_modal_opener == act_freq_key);
    assert(g_menu_open_async_calls == 0);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, PADENTER) == 1);
    assert(g_modal_open_calls == 0);
    assert(g_menu_open_async_calls == 1);

    /* Shift held with another key is that key: only Enter takes the alias. */
    cap_reset();
    g_key_modifiers = PDC_KEY_MODIFIER_SHIFT;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_MUTE_LOWER) == 1);
    assert(g_modal_open_calls == 0);
    assert(g_cap.id == DSD_APP_CMD_TOGGLE_MUTE);

    /* Under the M17 encoder Shift+Enter still opens the entry: plain Enter is the only key the encoder leaves inert. */
    cap_reset();
    opts->m17encoder = 1;
    g_key_modifiers = PDC_KEY_MODIFIER_SHIFT;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_ENTER) == 1);
    assert(g_modal_open_calls == 1);
    assert(g_menu_open_async_calls == 0);
    opts->m17encoder = 0;

    /* Event-history toggle key is repurposed for M17 TX while encoder mode is active. */
    cap_reset();
    opts->m17encoder = 0;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_EH_TOGGLE) == 1);
    assert(g_cap.id == DSD_APP_CMD_EH_TOGGLE_SLOT);
    assert(g_cap.n == 0);

    cap_reset();
    opts->m17encoder = 1;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_EH_TOGGLE) == 1);
    assert(g_cap.id == DSD_APP_CMD_M17_TX_TOGGLE);
    assert(g_cap.n == 0);

    /* The lockout keys name their slot and the call last drawn, not the one the frame's snapshot has moved on to (issue
       #1086); before anything is drawn they name no call. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_LOCKOUT_SLOT2) == 1);
    assert(g_cap.id == DSD_APP_CMD_LOCKOUT_SLOT);
    assert(g_cap.n == sizeof(dsd_app_call_action_payload));
    assert(shown_action_stub_call(g_cap.data, g_cap.n).slot == 1U);
    assert(shown_action_stub_call(g_cap.data, g_cap.n).target == 0U);

    const uint32_t hold_before = state->tg_hold;
    state->tg_hold = 100U;
    ui_shown_note_screen(opts, state);
    ui_shown_key_typed_at(NULL);
    state->tg_hold = 200U;
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_LOCKOUT_SLOT1) == 1);
    assert(g_cap.id == DSD_APP_CMD_LOCKOUT_SLOT);
    assert(shown_action_stub_call(g_cap.data, g_cap.n).slot == 0U);
    assert(shown_action_stub_call(g_cap.data, g_cap.n).target == 100U);
    state->tg_hold = hold_before;

    /* Every main-screen key is named in keymap.h; these three used to be literals in the handler. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_TRUNK_GROUP) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_TRUNK_GROUP_TOGGLE);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_PROVOICE_ESK) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_PROVOICE_ESK_TOGGLE);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_PROVOICE_MODE) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_PROVOICE_MODE_TOGGLE);

    /* The spectrum FFT size keys halve and double the running size on every radio backend. */
    cap_reset();
    g_metrics_opts = NULL;
    g_metrics_state = NULL;
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SPEC_DEC) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_SPEC_SIZE_DELTA);
    assert(cap_i32() == -128);
    assert(g_metrics_opts == opts && g_metrics_state == state);

    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, DSD_KEY_SPEC_INC) == 1);
    assert(g_cap.calls == 1);
    assert(g_cap.id == DSD_APP_CMD_SPEC_SIZE_DELTA);
    assert(cap_i32() == 256);

    /* Unknown keys are still consumed but do not enqueue command work. */
    cap_reset();
    assert(dsd_terminal_handle_input(opts, state, '~') == 1);
    assert(g_cap.calls == 0);

    printf("UI_HOTKEYS_REGRESSION: OK\n");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
