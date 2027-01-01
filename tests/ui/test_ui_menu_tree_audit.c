// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(misc-use-internal-linkage)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Structural audit of the terminal menu tree (the real menu_items.c and
 * menu_defs.c, linked against stubs so no handler runs):
 *
 *  - every row has an id; every action row has help and something to do;
 *    status rows and separators are inert
 *  - no submenu has fewer than two selectable rows or more than fifteen rows
 *  - nothing nests deeper than three submenus
 *  - no two rows run the same handler or open the same submenu
 *  - static labels follow the grammar: no "Toggle " prefix, no Active/Inactive,
 *    no "Current " or "Set " prefix
 *  - every row that shows a hotkey shows the key keymap.h binds to that action,
 *    and every bound key has a row (aliases and visualizer modifiers excepted)
 *  - the channel width rows sit in Input right after Squelch, in every build,
 *    and no other row edits a width (issue #621)
 *  - the rigctl rows follow them in Input, and Trunking ends at twelve rows
 *    with Scan lists... after its Avoids submenu (issue #697)
 *  - Reload group list follows Import group list CSV... in Channels & groups,
 *    with its own predicate and no hotkey (discussion #748)
 *
 * Predicates are never evaluated: the audit covers the whole tree as written,
 * including rows a particular session would hide. UI_MENU_TREE_AUDIT audits the
 * tree a radio build compiles (USE_RADIO); UI_MENU_TREE_AUDIT_NO_RADIO the one a
 * build without the radio pipeline compiles.
 */

#include <dsd-neo/ui/keymap.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/menu_defs.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "dsd-neo/core/safe_api.h"
#include "menu_actions.h"
#include "menu_items.h"
#include "menu_labels.h"  // IWYU pragma: keep (prototypes for the label and predicate stubs)
#include "systems_menu.h" // IWYU pragma: keep (prototypes for its stubs)
#include "test_ui_menu_tree_audit_stubs.h"
#include "ui_mouse.h" // IWYU pragma: keep (prototype for the wheel predicate stub)

#ifdef USE_RADIO
#define AUDIT_NAME "UI_MENU_TREE_AUDIT"
#else
#define AUDIT_NAME "UI_MENU_TREE_AUDIT_NO_RADIO"
#endif

#define DEFINE_ACTION_STUB(name)                                                                                       \
    void name(void* v) { (void)v; }
AUDIT_ACTIONS(DEFINE_ACTION_STUB)
#ifdef USE_RADIO
AUDIT_ACTIONS_RADIO(DEFINE_ACTION_STUB)
#endif
#undef DEFINE_ACTION_STUB

#define DEFINE_LABEL_STUB(name)                                                                                        \
    const char* name(const void* v, char* b, size_t n) {                                                               \
        (void)v;                                                                                                       \
        if (n > 0) {                                                                                                   \
            b[0] = '\0';                                                                                               \
        }                                                                                                              \
        return b;                                                                                                      \
    }
AUDIT_LABELS(DEFINE_LABEL_STUB)
#ifdef USE_RADIO
AUDIT_LABELS_RADIO(DEFINE_LABEL_STUB)
#endif
#undef DEFINE_LABEL_STUB

#define DEFINE_PREDICATE_STUB(name)                                                                                    \
    bool name(const void* ctx) {                                                                                       \
        (void)ctx;                                                                                                     \
        return true;                                                                                                   \
    }
AUDIT_PREDICATES(DEFINE_PREDICATE_STUB)
AUDIT_PREDICATES_WHEEL(DEFINE_PREDICATE_STUB)
#ifdef USE_RADIO
AUDIT_PREDICATES_RADIO(DEFINE_PREDICATE_STUB)
#endif
#undef DEFINE_PREDICATE_STUB

/* Referenced by menu_defs.c rather than menu_items.c. */
void
act_exit(void* v) {
    (void)v;
}

/* ---- Hotkey contract: row id -> the key(s) keymap.h binds to that action ---- */

typedef struct {
    const char* id;
    char hotkey[8];
} HotkeyRow;

/* Which keys a hotkey cell actually names. A two-key cell is "<key><sep><key>", so
   the separator at index 1 is not itself a binding -- and ' ' and '/' ARE bound keys
   (replay, analog gain down), so scanning the raw cell reported them covered by rows
   that do not bind them, and deleting the row that did left this audit green. */
static int
hotkey_cell_binds(const HotkeyRow* row, int key) {
    if (strcmp(row->hotkey, "Space") == 0) {
        return key == ' ';
    }
    const size_t len = strlen(row->hotkey);
    if (len == 3) {
        return row->hotkey[0] == (char)key || row->hotkey[2] == (char)key;
    }
    return len == 1 && row->hotkey[0] == (char)key;
}

static const HotkeyRow k_hotkeys[] = {
    {"exit", {DSD_KEY_QUIT, 0}},
    {"input.freq", {DSD_KEY_TUNE, 0}},
    {"input.volume", {DSD_KEY_RTL_VOL_CYCLE, 0}},
    {"input.invert", {DSD_KEY_INVERT, 0}},
    {"input.rigctl", {DSD_KEY_RIGCTL_CONN, 0}},
    {"src.tcp", {DSD_KEY_TCP_AUDIO, 0}},
#ifdef USE_RADIO
    {"rtl.ppm", {DSD_KEY_PPM_DOWN, ' ', DSD_KEY_PPM_UP, 0}},
    {"rtl.vol", {DSD_KEY_RTL_VOL_CYCLE, 0}},
#endif
    {"dec.mod", {DSD_KEY_MOD_TOGGLE, 0}},
    {"dec.p2lock", {DSD_KEY_MOD_P2, 0}},
    {"dec.crc", {DSD_KEY_AGGR_SYNC, 0}},
    {"dec.pv_esk", {DSD_KEY_PROVOICE_ESK, 0}},
    {"dec.pv_mode", {DSD_KEY_PROVOICE_MODE, 0}},
    {"flt.lpf", {DSD_KEY_LPF_TOGGLE, 0}},
    {"flt.hpf", {DSD_KEY_HPF_TOGGLE, 0}},
    {"flt.pbf", {DSD_KEY_PBF_TOGGLE, 0}},
    {"flt.hpfd", {DSD_KEY_HPF_DIG_TOGGLE, 0}},
    {"tdma.slot1", {DSD_KEY_SLOT1_TOGGLE, 0}},
    {"tdma.slot2", {DSD_KEY_SLOT2_TOGGLE, 0}},
    {"tdma.pref", {DSD_KEY_SLOT_PREF, 0}},
    {"tdma.reset", {DSD_KEY_DMR_RESET, 0}},
    {"trunk.on", {DSD_KEY_TRUNK_TOGGLE, 0}},
    {"trunk.scan", {DSD_KEY_SCANNER_TOGGLE, 0}},
    {"trunk.return_cc", {DSD_KEY_RETURN_CC, 0}},
    {"trunk.cycle", {DSD_KEY_CHANNEL_CYCLE, 0}},
    {"trunk.cycle_prev", {DSD_KEY_CHANNEL_PREV, 0}},
    {"trunk.hold", {DSD_KEY_SCAN_HOLD, 0}},
    {"trunk.avoid", {DSD_KEY_SCAN_AVOID, 0}},
    {"trunk.scan_lists", {DSD_KEY_SCAN_LISTS, 0}},
    {"follow.group", {DSD_KEY_TRUNK_GROUP, 0}},
    {"follow.priv", {DSD_KEY_TRUNK_PRIV, 0}},
    {"follow.data", {DSD_KEY_TRUNK_DATA, 0}},
    {"follow.allow", {DSD_KEY_TRUNK_WLIST, 0}},
    {"follow.tg_hold", {DSD_KEY_TG_HOLD1, '/', DSD_KEY_TG_HOLD2, 0}},
    {"follow.lock1", {DSD_KEY_LOCKOUT_SLOT1, 0}},
    {"follow.lock2", {DSD_KEY_LOCKOUT_SLOT2, 0}},
    {"enc.lockout", {DSD_KEY_TRUNK_ENC, 0}},
    {"key.force_bp", {DSD_KEY_FORCE_PRIV, 0}},
    {"key.force_rc4", {DSD_KEY_FORCE_RC4, 0}},
    {"audio.mute", {DSD_KEY_MUTE_LOWER, 0}},
    {"audio.gain_d", {DSD_KEY_GAIN_PLUS, ' ', DSD_KEY_GAIN_MINUS, 0}},
    {"audio.gain_a", {DSD_KEY_AGAIN_PLUS, ' ', DSD_KEY_AGAIN_MINUS, 0}},
    {"audio.alert", {DSD_KEY_CALL_ALERT, 0}},
    {"symcap.save", {DSD_KEY_SYMCAP_SAVE, 0}},
    {"symcap.stop", {DSD_KEY_SYMCAP_STOP, 0}},
    {"symcap.last", "Space"},
    {"symcap.stop_play", {DSD_KEY_STOP_PLAYBACK, 0}},
    {"wav.percall", {DSD_KEY_WAV_START, '/', DSD_KEY_WAV_STOP, 0}},
    {"ev.payload", {DSD_KEY_PAYLOAD_TOGGLE, 0}},
    {"disp.compact", {DSD_KEY_COMPACT, 0}},
    {"sec.p25ga", {DSD_KEY_TOGGLE_P25GA, 0}},
    {"vis.const", {DSD_KEY_CONST_VIEW_LOWER, 0}},
    {"vis.const_norm", {DSD_KEY_CONST_NORM, 0}},
    {"vis.eye", {DSD_KEY_EYE_VIEW, 0}},
    {"vis.eye_unicode", {DSD_KEY_EYE_UNICODE, 0}},
    {"vis.eye_color", {DSD_KEY_EYE_COLOR, 0}},
    {"vis.fsk", {DSD_KEY_FSK_HIST, 0}},
    {"vis.spectrum", {DSD_KEY_SPECTRUM, 0}},
    {"hist.mode", {DSD_KEY_HISTORY, 0}},
    {"hist.slot", {DSD_KEY_EH_TOGGLE, 0}},
    {"hist.prev", {DSD_KEY_EH_PREV, 0}},
    {"hist.next", {DSD_KEY_EH_NEXT, 0}},
    {"adv.sim_nocar", {DSD_KEY_SIM_NOCAR, 0}},
};

/* Every key keymap.h binds to a command. A key missing from k_hotkeys above
   must be listed in k_keys_without_rows with its reason. */
static const int k_command_keys[] = {
    DSD_KEY_QUIT,           DSD_KEY_CONST_VIEW_LOWER, DSD_KEY_CONST_VIEW_UPPER, DSD_KEY_CONST_NORM,
    DSD_KEY_CONST_GATE_DEC, DSD_KEY_CONST_GATE_INC,   DSD_KEY_EYE_VIEW,         DSD_KEY_EYE_UNICODE,
    DSD_KEY_EYE_COLOR,      DSD_KEY_FSK_HIST,         DSD_KEY_SPECTRUM,         DSD_KEY_SPEC_DEC,
    DSD_KEY_SPEC_INC,       DSD_KEY_HISTORY,          DSD_KEY_STOP_PLAYBACK,    DSD_KEY_COMPACT,
    DSD_KEY_TOGGLE_P25GA,   DSD_KEY_MUTE_LOWER,       DSD_KEY_MUTE_UPPER,       DSD_KEY_TRUNK_TOGGLE,
    DSD_KEY_SCANNER_TOGGLE, DSD_KEY_CALL_ALERT,       DSD_KEY_RETURN_CC,        DSD_KEY_CHANNEL_CYCLE,
    DSD_KEY_CHANNEL_PREV,   DSD_KEY_TRUNK_WLIST,      DSD_KEY_TRUNK_GROUP,      DSD_KEY_TRUNK_PRIV,
    DSD_KEY_TRUNK_DATA,     DSD_KEY_TRUNK_ENC,        DSD_KEY_LOCKOUT_SLOT1,    DSD_KEY_LOCKOUT_SLOT2,
    DSD_KEY_PROVOICE_ESK,   DSD_KEY_PROVOICE_MODE,    DSD_KEY_SLOT1_TOGGLE,     DSD_KEY_SLOT2_TOGGLE,
    DSD_KEY_SLOT_PREF,      DSD_KEY_TG_HOLD1,         DSD_KEY_TG_HOLD2,         DSD_KEY_FORCE_PRIV,
    DSD_KEY_FORCE_RC4,      DSD_KEY_GAIN_PLUS,        DSD_KEY_GAIN_MINUS,       DSD_KEY_AGAIN_PLUS,
    DSD_KEY_AGAIN_MINUS,    DSD_KEY_PAYLOAD_TOGGLE,   DSD_KEY_INVERT,           DSD_KEY_MOD_TOGGLE,
    DSD_KEY_MOD_P2,         DSD_KEY_SYMCAP_SAVE,      DSD_KEY_SYMCAP_STOP,      DSD_KEY_REPLAY_LAST,
    DSD_KEY_WAV_START,      DSD_KEY_WAV_STOP,         DSD_KEY_AGGR_SYNC,        DSD_KEY_DMR_RESET,
    DSD_KEY_SIM_NOCAR,      DSD_KEY_EH_NEXT,          DSD_KEY_EH_PREV,          DSD_KEY_EH_TOGGLE,
    DSD_KEY_TCP_AUDIO,      DSD_KEY_RIGCTL_CONN,      DSD_KEY_LPF_TOGGLE,       DSD_KEY_HPF_TOGGLE,
    DSD_KEY_PBF_TOGGLE,     DSD_KEY_HPF_DIG_TOGGLE,   DSD_KEY_RTL_VOL_CYCLE,    DSD_KEY_PPM_UP,
    DSD_KEY_PPM_DOWN,       DSD_KEY_SCAN_HOLD,        DSD_KEY_SCAN_AVOID,       DSD_KEY_TUNE,
    DSD_KEY_SCAN_LISTS,
};

typedef struct {
    int key;
    const char* why;
} KeyWithoutRow;

static const KeyWithoutRow k_keys_without_rows[] = {
    {DSD_KEY_MUTE_UPPER, "alias of x"},
    {DSD_KEY_CONST_VIEW_UPPER, "alias of o"},
    {DSD_KEY_CONST_GATE_DEC, "modifier named in the Constellation row's help"},
    {DSD_KEY_CONST_GATE_INC, "modifier named in the Constellation row's help"},
    {DSD_KEY_SPEC_DEC, "modifier named in the Spectrum analyzer row's help"},
    {DSD_KEY_SPEC_INC, "modifier named in the Spectrum analyzer row's help"},
#ifndef USE_RADIO
    {DSD_KEY_PPM_DOWN, "the RTL-SDR rows exist only in radio builds"},
    {DSD_KEY_PPM_UP, "the RTL-SDR rows exist only in radio builds"},
#endif
};

/* ---- Audit state ---- */

#define AUDIT_MAX_ROWS 512

static int g_rc;
static nc_action_fn g_actions[AUDIT_MAX_ROWS];
static int g_action_count;
static const NcMenuItem* g_submenus[AUDIT_MAX_ROWS];
static int g_submenu_count;
static const char* g_hotkey_ids[AUDIT_MAX_ROWS];
static const char* g_hotkeys[AUDIT_MAX_ROWS];
static int g_hotkey_count;

static void
fail(const char* path, const char* id, const char* what) {
    DSD_FPRINTF(stderr, "FAIL: %s/%s: %s\n", path, id ? id : "(no id)", what);
    g_rc = 1;
}

static int
label_breaks_grammar(const char* label) {
    if (!label) {
        return 0;
    }
    return strstr(label, "Toggle ") != NULL || strstr(label, "Active") != NULL || strstr(label, "Inactive") != NULL
           || strncmp(label, "Current ", 8) == 0 || strncmp(label, "Set ", 4) == 0;
}

static void
audit_array(const NcMenuItem* items, size_t n, int depth, const char* path) {
    if (depth > 3) {
        fail(path, NULL, "nested deeper than three submenus");
    }
    if (n > 15) {
        fail(path, NULL, "more than fifteen rows (what a 24-row terminal shows)");
    }
    int selectable = 0;
    for (size_t i = 0; i < n; i++) {
        const NcMenuItem* it = &items[i];
        if (!it->id || !*it->id) {
            fail(path, NULL, "row without an id");
            continue;
        }
        const int has_submenu = it->submenu != NULL && it->submenu_len > 0;
        switch (it->kind) {
            case NC_ITEM_SEPARATOR:
                if (it->label || it->label_fn || it->on_select || has_submenu || it->hotkey) {
                    fail(path, it->id, "separator carries a label, action, submenu or hotkey");
                }
                break;
            case NC_ITEM_STATUS:
                if (!it->label && !it->label_fn) {
                    fail(path, it->id, "status row without a label");
                }
                if (it->on_select || has_submenu || it->hotkey) {
                    fail(path, it->id, "status row carries an action, submenu or hotkey");
                }
                break;
            case NC_ITEM_ACTION:
            default:
                selectable++;
                if (!it->label && !it->label_fn) {
                    fail(path, it->id, "action row without a label");
                }
                if (!it->help || !*it->help) {
                    fail(path, it->id, "action row without help");
                }
                if (!it->on_select && !has_submenu) {
                    fail(path, it->id, "action row with nothing to do");
                }
                if (it->on_select && has_submenu) {
                    fail(path, it->id, "row both runs an action and opens a submenu");
                }
                if (label_breaks_grammar(it->label)) {
                    fail(path, it->id, "label breaks the grammar (Toggle/Active/Inactive/Current/Set)");
                }
                if (has_submenu && it->label && strstr(it->label, "...") != NULL) {
                    fail(path, it->id, "submenu rows get \" >\" from the renderer; \"...\" means a prompt");
                }
                if (!has_submenu && it->label && !it->label_fn && strstr(it->label, "...") != NULL
                    && it->on_select == NULL) {
                    fail(path, it->id, "\"...\" promises a prompt but the row has no action");
                }
                if (it->on_select) {
                    for (int k = 0; k < g_action_count; k++) {
                        if (g_actions[k] == it->on_select) {
                            fail(path, it->id, "handler already used by another row");
                        }
                    }
                    if (g_action_count < AUDIT_MAX_ROWS) {
                        g_actions[g_action_count++] = it->on_select;
                    }
                }
                if (has_submenu) {
                    for (int k = 0; k < g_submenu_count; k++) {
                        if (g_submenus[k] == it->submenu) {
                            fail(path, it->id, "submenu already opened by another row");
                        }
                    }
                    if (g_submenu_count < AUDIT_MAX_ROWS) {
                        g_submenus[g_submenu_count++] = it->submenu;
                    }
                }
                if (it->hotkey) {
                    const size_t len = strlen(it->hotkey);
                    if (len == 0 || len > 5 || it->hotkey[0] == ' ' || it->hotkey[len - 1] == ' ') {
                        fail(path, it->id, "hotkey is empty, too wide, or padded");
                    }
                    if (g_hotkey_count < AUDIT_MAX_ROWS) {
                        g_hotkey_ids[g_hotkey_count] = it->id;
                        g_hotkeys[g_hotkey_count] = it->hotkey;
                        g_hotkey_count++;
                    }
                }
                break;
        }
        if (has_submenu) {
            char sub_path[256];
            DSD_SNPRINTF(sub_path, sizeof sub_path, "%s/%s", path, it->id);
            audit_array(it->submenu, it->submenu_len, depth + 1, sub_path);
        }
    }
    if (selectable < 2) {
        fail(path, NULL, "fewer than two selectable rows");
    }
}

static void
audit_hotkeys(void) {
    const size_t table_n = sizeof k_hotkeys / sizeof k_hotkeys[0];
    /* Every row with a hotkey shows the key keymap.h binds to it. */
    for (int i = 0; i < g_hotkey_count; i++) {
        const HotkeyRow* row = NULL;
        for (size_t t = 0; t < table_n; t++) {
            if (strcmp(k_hotkeys[t].id, g_hotkey_ids[i]) == 0) {
                row = &k_hotkeys[t];
                break;
            }
        }
        if (!row) {
            fail("hotkeys", g_hotkey_ids[i], "row shows a hotkey but has no entry in k_hotkeys");
        } else if (strcmp(row->hotkey, g_hotkeys[i]) != 0) {
            DSD_FPRINTF(stderr, "FAIL: hotkeys/%s: row shows '%s', keymap.h binds '%s'\n", g_hotkey_ids[i],
                        g_hotkeys[i], row->hotkey);
            g_rc = 1;
        }
    }
    /* Every table entry names a row that exists. */
    for (size_t t = 0; t < table_n; t++) {
        int found = 0;
        for (int i = 0; i < g_hotkey_count; i++) {
            if (strcmp(k_hotkeys[t].id, g_hotkey_ids[i]) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            fail("hotkeys", k_hotkeys[t].id, "k_hotkeys names a row the tree does not have");
        }
    }
    /* Every bound key has a row, unless it is listed as deliberately without one. */
    if (DSD_KEY_REPLAY_LAST != ' ') {
        fail("hotkeys", "symcap.last", "the replay key is no longer Space; update the row's hotkey text");
    }
    for (size_t k = 0; k < sizeof k_command_keys / sizeof k_command_keys[0]; k++) {
        const int key = k_command_keys[k];
        int covered = 0;
        for (size_t t = 0; t < table_n && !covered; t++) {
            covered = hotkey_cell_binds(&k_hotkeys[t], key);
        }
        for (size_t e = 0; e < sizeof k_keys_without_rows / sizeof k_keys_without_rows[0] && !covered; e++) {
            covered = (k_keys_without_rows[e].key == key);
        }
        if (!covered) {
            DSD_FPRINTF(stderr, "FAIL: hotkeys: key '%c' is bound in keymap.h but no menu row shows it\n", key);
            g_rc = 1;
        }
    }
}

/* ---- Channel width rows (issue #621) ---- */

static int
is_width_row(const NcMenuItem* it) {
    return it->on_select == act_set_nfm_bw || it->on_select == act_set_am_bw || it->label_fn == lbl_input_nfm_bw
           || it->label_fn == lbl_input_am_bw || it->is_enabled == is_nfm_width_editable
           || it->is_enabled == is_am_width_editable
           || (it->id && (strstr(it->id, ".nfm_bw") != NULL || strstr(it->id, ".am_bw") != NULL));
}

static void
count_width_rows(const NcMenuItem* items, size_t n, const char* path, int* count) {
    for (size_t i = 0; i < n; i++) {
        const NcMenuItem* it = &items[i];
        if (is_width_row(it)) {
            (*count)++;
            if (items != INPUT_MENU_ITEMS) {
                fail(path, it->id, "a channel width row outside the Input menu");
            }
        }
        if (it->submenu != NULL && it->submenu_len > 0) {
            char sub_path[256];
            DSD_SNPRINTF(sub_path, sizeof sub_path, "%s/%s", path, it->id ? it->id : "(no id)");
            count_width_rows(it->submenu, it->submenu_len, sub_path, count);
        }
    }
}

static void
expect_width_row(const NcMenuItem* it, const char* id, nc_action_fn on_select, nc_label_fn label_fn,
                 nc_enabled_fn is_enabled) {
    if (!it->id || strcmp(it->id, id) != 0) {
        DSD_FPRINTF(stderr, "FAIL: root/input: %s does not follow Squelch (found %s)\n", id,
                    it->id ? it->id : "(no id)");
        g_rc = 1;
        return;
    }
    if (it->on_select != on_select || it->label_fn != label_fn || it->is_enabled != is_enabled) {
        fail("root/input", id, "the width row runs another handler, label or predicate");
    }
}

/* The NFM and AM width rows sit in Input right after Squelch, as Squelch moved there from the RTL-SDR submenu for
   audio input (issue #628): on audio input with a rigctl peer they edit the passband the peer is asked for (issue
   #621), and Input > RTL-SDR is hidden there. In every build, the radio pipeline or not. No other row edits a width. */
static void
audit_width_rows(const NcMenuItem* root, size_t n) {
    size_t sql = INPUT_MENU_ITEMS_LEN;
    for (size_t i = 0; i < INPUT_MENU_ITEMS_LEN; i++) {
        if (INPUT_MENU_ITEMS[i].id && strcmp(INPUT_MENU_ITEMS[i].id, "input.sql") == 0) {
            sql = i;
        }
    }
    if (sql + 2 >= INPUT_MENU_ITEMS_LEN) {
        fail("root/input", "input.sql", "no Squelch row with the two width rows after it");
    } else {
        expect_width_row(&INPUT_MENU_ITEMS[sql + 1], "input.nfm_bw", act_set_nfm_bw, lbl_input_nfm_bw,
                         is_nfm_width_editable);
        expect_width_row(&INPUT_MENU_ITEMS[sql + 2], "input.am_bw", act_set_am_bw, lbl_input_am_bw,
                         is_am_width_editable);
    }
    int count = 0;
    count_width_rows(root, n, "root", &count);
    if (count != 2) {
        DSD_FPRINTF(stderr, "FAIL: root: %d channel width rows, want Input's two\n", count);
        g_rc = 1;
    }
}

static void
count_freq_rows(const NcMenuItem* items, size_t n, int* count) {
    for (size_t i = 0; i < n; i++) {
        const NcMenuItem* it = &items[i];
        if (it->on_select == act_set_freq || it->label_fn == lbl_input_freq) {
            (*count)++;
        }
        if (it->submenu && it->submenu_len > 0) {
            count_freq_rows(it->submenu, it->submenu_len, count);
        }
    }
}

/* The frequency row sits in Input right after Switch source (issue #671), in every build: it tunes a radio input or,
   on any input, a rigctl peer, and Input > RTL-SDR is hidden on audio input. It is the one frequency row. */
static void
audit_freq_row(const NcMenuItem* root, size_t n) {
    size_t sw = INPUT_MENU_ITEMS_LEN;
    for (size_t i = 0; i < INPUT_MENU_ITEMS_LEN; i++) {
        if (INPUT_MENU_ITEMS[i].id && strcmp(INPUT_MENU_ITEMS[i].id, "input.switch") == 0) {
            sw = i;
        }
    }
    if (sw + 1 >= INPUT_MENU_ITEMS_LEN) {
        fail("root/input", "input.switch", "no Switch source row with the frequency row after it");
    } else {
        const NcMenuItem* it = &INPUT_MENU_ITEMS[sw + 1];
        if (!it->id || strcmp(it->id, "input.freq") != 0) {
            fail("root/input", it->id, "the frequency row does not follow Switch source");
        } else if (it->on_select != act_set_freq || it->label_fn != lbl_input_freq
                   || it->is_enabled != input_freq_offered) {
            fail("root/input", it->id, "the frequency row runs another handler, label or predicate");
        } else if (!it->help || !strstr(it->help, "y resumes") || !strstr(it->help, "y continues")) {
            /* A frequency entry either pauses a running scan or, on a frequency in its list, holds it (issue #644):
               the help names the key that ends each. */
            fail("root/input", it->id,
                 "the frequency row's help does not say how a pause resumes and a hold continues");
        }
    }
    int count = 0;
    count_freq_rows(root, n, &count);
    if (count != 1) {
        DSD_FPRINTF(stderr, "FAIL: root: %d frequency rows, want Input's one\n", count);
        g_rc = 1;
    }
}

/* The first row of the Advanced submenu the root menu opens, or NULL when the root has no Advanced or it is empty. */
static const NcMenuItem*
advanced_first_row(const NcMenuItem* root, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (root[i].id && strcmp(root[i].id, "main.advanced") == 0) {
            return root[i].submenu && root[i].submenu_len > 0 ? &root[i].submenu[0] : NULL;
        }
    }
    return NULL;
}

/* FTZ/DAZ is a start-time setting (issue #672 B12): its Advanced row, first there, only reports the mode in force and
   runs nothing. */
static void
audit_ftz_row(const NcMenuItem* root, size_t n) {
    const NcMenuItem* it = advanced_first_row(root, n);
    if (!it || !it->id || strcmp(it->id, "adv.ftz") != 0) {
        fail("root/advanced", it ? it->id : NULL, "the FTZ/DAZ status row is not Advanced's first row");
    } else if (it->kind != NC_ITEM_STATUS || it->on_select || it->submenu || it->label_fn != lbl_ftz_daz) {
        fail("root/advanced", it->id, "the FTZ/DAZ row is not a read-only status row of lbl_ftz_daz");
    }
}

static void
expect_avoid_row(const NcMenuItem* it, const char* id, nc_action_fn on_select, nc_label_fn label_fn,
                 nc_enabled_fn is_enabled) {
    if (!it->id || strcmp(it->id, id) != 0) {
        DSD_FPRINTF(stderr, "FAIL: root/trunk/trunk.avoids: want %s, found %s\n", id, it->id ? it->id : "(no id)");
        g_rc = 1;
    } else if (it->on_select != on_select || it->label_fn != label_fn || it->is_enabled != is_enabled) {
        fail("root/trunk/trunk.avoids", id, "the avoid row runs another handler, label or predicate");
    }
}

/* Trunking > Avoids (issue #672 D1): right after Scan hold, it holds Avoid current channel (`b`, a running rotation),
   Avoided channels... and, last after a separator, Clear avoids (both whenever avoids exist). Trunking is twelve rows
   since the rigctl rows went to Input (issue #697). */
static void
audit_avoid_rows(void) {
    if (TRUNK_MENU_ITEMS_LEN != 12) {
        DSD_FPRINTF(stderr, "FAIL: root/trunk: %zu rows, want 12\n", TRUNK_MENU_ITEMS_LEN);
        g_rc = 1;
    }
    size_t hold = TRUNK_MENU_ITEMS_LEN;
    for (size_t i = 0; i < TRUNK_MENU_ITEMS_LEN; i++) {
        if (TRUNK_MENU_ITEMS[i].id && strcmp(TRUNK_MENU_ITEMS[i].id, "trunk.hold") == 0) {
            hold = i;
        }
    }
    const NcMenuItem* avoids = hold + 1 < TRUNK_MENU_ITEMS_LEN ? &TRUNK_MENU_ITEMS[hold + 1] : NULL;
    if (!avoids || !avoids->id || strcmp(avoids->id, "trunk.avoids") != 0 || avoids->label == NULL
        || strcmp(avoids->label, "Avoids") != 0) {
        fail("root/trunk", avoids ? avoids->id : NULL, "no Avoids submenu right after Scan hold");
        return;
    }
    if (avoids->submenu_len != 4) {
        fail("root/trunk", avoids->id, "the Avoids submenu does not hold its four rows");
        return;
    }
    const NcMenuItem* sub = avoids->submenu;
    expect_avoid_row(&sub[0], "trunk.avoid", act_scan_avoid, NULL, scan_rotation_active);
    if (!sub[0].hotkey || strcmp(sub[0].hotkey, "b") != 0) {
        fail("root/trunk/trunk.avoids", sub[0].id, "Avoid current channel lost its b");
    }
    expect_avoid_row(&sub[1], "trunk.avoid_list", act_scan_avoid_list, lbl_scan_avoid_list, scan_avoids_manageable);
    if (sub[2].kind != NC_ITEM_SEPARATOR) {
        fail("root/trunk/trunk.avoids", sub[2].id, "no separator before Clear avoids");
    }
    expect_avoid_row(&sub[3], "trunk.avoid_clear", act_scan_avoid_clear, lbl_scan_avoid_clear, scan_avoids_manageable);
}

static size_t
input_row_index(const char* id) {
    for (size_t i = 0; i < INPUT_MENU_ITEMS_LEN; i++) {
        if (INPUT_MENU_ITEMS[i].id && strcmp(INPUT_MENU_ITEMS[i].id, id) == 0) {
            return i;
        }
    }
    return INPUT_MENU_ITEMS_LEN;
}

static size_t
count_rows_running(const NcMenuItem* items, size_t n, nc_action_fn on_select) {
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        count += items[i].on_select == on_select ? 1U : 0U;
        if (items[i].submenu && items[i].submenu_len > 0) {
            count += count_rows_running(items[i].submenu, items[i].submenu_len, on_select);
        }
    }
    return count;
}

/* Issue #697: the rigctl peer is a receiver, so Rigctl (`9`) and Rigctl setmod bandwidth... sit in Input right after
   the width rows it is asked for, in every build, and nowhere else; Trunking keeps no separator or rigctl row for
   them. Issue #743: the connect row is hidden on any input with fixed tuning, setmod only on an I/Q stream. */
static void
audit_rigctl_rows(const NcMenuItem* root, size_t n) {
    const size_t am = input_row_index("input.am_bw");
    if (am + 2 >= INPUT_MENU_ITEMS_LEN) {
        fail("root/input", "input.am_bw", "no AM width row with the two rigctl rows after it");
        return;
    }
    const NcMenuItem* rig = &INPUT_MENU_ITEMS[am + 1];
    const NcMenuItem* setmod = &INPUT_MENU_ITEMS[am + 2];
    if (!rig->id || strcmp(rig->id, "input.rigctl") != 0 || rig->on_select != io_rigctl_config
        || rig->label_fn != lbl_rigctl || !rig->hotkey || strcmp(rig->hotkey, "9") != 0) {
        fail("root/input", rig->id, "Rigctl (9) does not follow the AM width row");
    } else if (rig->is_enabled != rigctl_connect_offered) {
        fail("root/input", rig->id, "Rigctl is not hidden on an input with fixed tuning");
    }
    if (!setmod->id || strcmp(setmod->id, "input.setmod") != 0 || setmod->on_select != act_setmod_bw) {
        fail("root/input", setmod->id, "Rigctl setmod bandwidth... does not follow Rigctl");
    } else if (setmod->is_enabled != rigctl_setmod_offered) {
        fail("root/input", setmod->id, "Rigctl setmod bandwidth... is not hidden on an I/Q stream");
    }
    if (count_rows_running(root, n, io_rigctl_config) != 1 || count_rows_running(root, n, act_setmod_bw) != 1) {
        fail("root", "rigctl", "a rigctl row outside Input");
    }
    for (size_t i = 0; i < TRUNK_MENU_ITEMS_LEN; i++) {
        if (TRUNK_MENU_ITEMS[i].id && strcmp(TRUNK_MENU_ITEMS[i].id, "trunk.sep2") == 0) {
            fail("root/trunk", "trunk.sep2", "the separator the rigctl rows had is still there");
        }
    }
}

/* Issue #697: Scan lists... right after the Avoids submenu, before Trunking's first separator: the lists modal
   (`#`), offered only while a running trunk scan has two or more lists. */
static void
audit_scan_lists_row(void) {
    size_t avoids = TRUNK_MENU_ITEMS_LEN;
    for (size_t i = 0; i < TRUNK_MENU_ITEMS_LEN; i++) {
        if (TRUNK_MENU_ITEMS[i].id && strcmp(TRUNK_MENU_ITEMS[i].id, "trunk.avoids") == 0) {
            avoids = i;
        }
    }
    if (avoids + 2 >= TRUNK_MENU_ITEMS_LEN) {
        fail("root/trunk", "trunk.avoids", "no Scan lists row and separator after Avoids");
        return;
    }
    const NcMenuItem* it = &TRUNK_MENU_ITEMS[avoids + 1];
    if (!it->id || strcmp(it->id, "trunk.scan_lists") != 0) {
        fail("root/trunk", it->id, "Scan lists... does not follow Avoids");
        return;
    }
    if (it->on_select != act_scan_lists || it->label_fn != lbl_scan_lists || it->is_enabled != scan_lists_offered
        || !it->hotkey || strcmp(it->hotkey, "#") != 0) {
        fail("root/trunk", it->id, "Scan lists... runs another handler, label, predicate or key");
    }
    if (TRUNK_MENU_ITEMS[avoids + 2].kind != NC_ITEM_SEPARATOR) {
        fail("root/trunk", TRUNK_MENU_ITEMS[avoids + 2].id, "no separator after Scan lists...");
    }
}

/* Discussion #748: Reload group list sits in Trunking > Channels & groups right after Import group list CSV..., shown
   only while a group list file is configured, with no hotkey (a stray key would clear temporary TG avoids and call
   skips). */
static void
audit_group_reload_row(void) {
    const NcMenuItem* lists = NULL;
    for (size_t i = 0; i < TRUNK_MENU_ITEMS_LEN; i++) {
        if (TRUNK_MENU_ITEMS[i].id && strcmp(TRUNK_MENU_ITEMS[i].id, "trunk.lists") == 0) {
            lists = &TRUNK_MENU_ITEMS[i];
        }
    }
    if (!lists || !lists->submenu) {
        fail("root/trunk", "trunk.lists", "no Channels & groups submenu");
        return;
    }
    size_t group = lists->submenu_len;
    for (size_t i = 0; i < lists->submenu_len; i++) {
        if (lists->submenu[i].on_select == act_import_group) {
            group = i;
        }
    }
    if (group + 1 >= lists->submenu_len) {
        fail("root/trunk/trunk.lists", "lists.group", "no row after Import group list CSV...");
        return;
    }
    const NcMenuItem* it = &lists->submenu[group + 1];
    if (!it->id || strcmp(it->id, "lists.group_reload") != 0 || it->on_select != act_group_list_reload
        || it->label_fn != lbl_group_list_reload || it->is_enabled != group_list_reload_offered || it->hotkey) {
        fail("root/trunk/trunk.lists", it->id, "Reload group list does not follow Import group list CSV... as itself");
    }
}

/* The row with @p id anywhere below @p items, or NULL. */
static const NcMenuItem*
find_row(const NcMenuItem* items, size_t n, const char* id) {
    for (size_t i = 0; i < n; i++) {
        if (items[i].id && strcmp(items[i].id, id) == 0) {
            return &items[i];
        }
        const NcMenuItem* found = items[i].submenu ? find_row(items[i].submenu, items[i].submenu_len, id) : NULL;
        if (found) {
            return found;
        }
    }
    return NULL;
}

/* Issue #834: the Silent channel skip row's help names what the Scan Timing row reads while a channel is checked and
   where it cannot be, the phrases app-control's scan timing view sets. */
static void
audit_skip_silent_help(const NcMenuItem* root, size_t n) {
    const NcMenuItem* it = find_row(root, n, "follow.skip_silent");
    if (!it) {
        fail("root/trunk", "follow.skip_silent", "no Silent channel skip row");
    } else if (!it->help || !strstr(it->help, "Scan Timing") || !strstr(it->help, "\"Quiet check\"")
               || !strstr(it->help, "\"No check: input\"")) {
        fail("root/trunk", it->id, "the help does not say what the Scan Timing row reads");
    }
}

/* Issue #1036: the source list row's help names the rules a list with policy columns applies, never that the list is
   labels only. */
static void
audit_source_list_help(const NcMenuItem* root, size_t n) {
    const NcMenuItem* it = find_row(root, n, "lists.src");
    if (!it) {
        fail("root/trunk", "lists.src", "no Import source ID list CSV... row");
    } else if (!it->help || strstr(it->help, "labels only")
               || !strstr(it->help, "block, mute, recording and export rules")) {
        fail("root/trunk", it->id, "the help does not name the rules a list with policy columns applies");
    }
}

/* Issue #1037 D12: P25 > Timing offers only the rows whose edits take effect in a running session: VC grace and the
   Phase 1 error hold, which the decoder reads at each use. The CC hunt grace and grant timeout are copied only when the
   P25 state machine initialises, and the minimum follow dwell and the two safety-net settings are read by nothing, so
   those five rows are gone (here and anywhere else in the tree). */
static void
audit_p25_timing_rows(const NcMenuItem* root, size_t n) {
    static const char* const removed[] = {"p25t.min_follow", "p25t.grant_voice", "p25t.cc_grace", "p25t.force_extra",
                                          "p25t.force_margin"};
    for (size_t i = 0; i < sizeof removed / sizeof removed[0]; i++) {
        if (find_row(root, n, removed[i]) != NULL) {
            fail("root/trunk/p25", removed[i], "a timing row whose edit cannot take effect is still offered");
        }
    }
    static const char* const kept[] = {"p25t.vc_grace", "p25t.p1_err_pct", "p25t.p1_err_s"};
    const NcMenuItem* timing = find_row(root, n, "p25.timing");
    if (!timing || !timing->submenu) {
        fail("root/trunk/p25", "p25.timing", "no Timing submenu");
        return;
    }
    if (timing->submenu_len != sizeof kept / sizeof kept[0]) {
        fail("root/trunk/p25", "p25.timing", "Timing holds rows other than VC grace and the Phase 1 error hold");
        return;
    }
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        if (!timing->submenu[i].id || strcmp(timing->submenu[i].id, kept[i]) != 0) {
            fail("root/trunk/p25/p25.timing", kept[i], "missing or out of place");
        }
    }
}

/* Issue #1194: the zero-lock PPM and Hz rows changed nothing, so they are gone from the whole tree; the auto-PPM rows that
   act stay, the switch first. */
static void
audit_auto_ppm_rows(const NcMenuItem* root, size_t n) {
    static const char* const removed[] = {"rtl.adv.ap_zero_ppm", "rtl.adv.ap_zero_hz"};
    for (size_t i = 0; i < sizeof removed / sizeof removed[0]; i++) {
        if (find_row(root, n, removed[i]) != NULL) {
            fail("root/input", removed[i], "an auto-PPM row that changes nothing is still offered");
        }
    }
#ifdef USE_RADIO
    static const char* const kept[] = {"rtl.auto_ppm", "rtl.adv.ap_snr", "rtl.adv.ap_pwr", "rtl.adv.ap_freeze"};
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        if (find_row(root, n, kept[i]) == NULL) {
            fail("root/input", kept[i], "missing auto-PPM row");
        }
    }
#endif
}

int
main(void) {
    const NcMenuItem* root = NULL;
    size_t n = 0;
    ui_menu_get_main_items(&root, &n, NULL);
    if (!root || n == 0) {
        DSD_FPRINTF(stderr, "FAIL: no root menu\n");
        return 1;
    }
    audit_array(root, n, 0, "root");
    audit_hotkeys();
    audit_width_rows(root, n);
    audit_freq_row(root, n);
    audit_ftz_row(root, n);
    audit_avoid_rows();
    audit_rigctl_rows(root, n);
    audit_scan_lists_row();
    audit_group_reload_row();
    audit_skip_silent_help(root, n);
    audit_source_list_help(root, n);
    audit_p25_timing_rows(root, n);
    audit_auto_ppm_rows(root, n);
    if (g_rc == 0) {
        printf(AUDIT_NAME ": OK (%d handlers, %d submenus, %d hotkey rows)\n", g_action_count, g_submenu_count,
               g_hotkey_count);
    }
    return g_rc;
}

// NOLINTEND(misc-use-internal-linkage)
