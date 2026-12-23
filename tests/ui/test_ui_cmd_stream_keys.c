// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The six stream-key commands (TYT AP, Retevis AP, TYT EP, Kenwood scrambler, Anytone BP, XOR) are applied whole or
 * not at all (issue #1037). A value the decoder reads is the payload's one string, terminated exactly at its end and
 * no longer than the API's limit; anything else (empty, too long, cut short by the queue or marked so, an interior or
 * missing terminator) is refused with a toast that names the key and never the value, and the key loaded before stays
 * as it was, its lockout epoch too. A whole value the key's grammar does not take is refused the same way, naming
 * what the key takes; a Retevis AP key whose schedule cannot be allocated fails and keeps the key before it (issue
 * #1037 B1, the checked loaders). Neither a success nor a refusal touches the keyloader, the slot key IDs, the profile
 * reference, the mute settings or an active scan scope. The queue and crypt-rc2.c are compiled into this test with
 * their test hooks, as APP_COMMAND_QUEUE and RC2_ALLOC_SEAM do.
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "command_dispatch.h"
#include "commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "rc2_test_hooks.h"

enum {
    FRAME_BITS = 49,
    VALUE_MAX = 300,
};

typedef struct {
    const char* name; /* as the status line and the toasts name it */
    size_t max;       /* the longest value, in characters (docs/api.md) */
    const char* working;
    const char* other;
    int id;
    int pad_zeros; /* pad a value to length with leading zeros (the XOR length field) instead of leading spaces */
    void (*load)(dsd_state* state, const char* input); /* the key's own loader, called directly for the expectation */
    const char* bad;                                   /* a whole value the key's grammar refuses */
    const char* refusal;                               /* what the refusal says after "Refused: <name> -> " */
} StreamKeyCase;

static void
load_tyt_ap(dsd_state* state, const char* input) {
    tyt_ap_pc4_keystream_creation(state, input, 0);
}

static void
load_retevis(dsd_state* state, const char* input) {
    retevis_rc2_keystream_creation(state, input, 0);
}

static void
load_tyt_ep(dsd_state* state, const char* input) {
    tyt_ep_aes_keystream_creation(state, input, 0);
}

static void
load_kenwood(dsd_state* state, const char* input) {
    char local[128];
    DSD_SNPRINTF(local, sizeof local, "%s", input);
    ken_dmr_scrambler_keystream_creation(state, local, 0);
}

static void
load_anytone(dsd_state* state, const char* input) {
    char local[128];
    DSD_SNPRINTF(local, sizeof local, "%s", input);
    anytone_bp_keystream_creation(state, local, 0);
}

static void
load_xor(dsd_state* state, const char* input) {
    straight_mod_xor_keystream_creation(state, input, 0);
}

static const StreamKeyCase k_cases[] = {
    {"TYT AP keystream", 255U, "736B9A9C5645288B 243AD5CB8701EF8A",
     "0123456789ABCDEF FEDCBA9876543210 1111222233334444 5555666677778888", DSD_APP_CMD_KEY_TYT_AP_SET, 0, load_tyt_ap,
     "736B9A9C5645288B", "must be 32 or 64 hex digits"},
    {"Retevis AP keystream", 255U, "736B9A9C5645288B 243AD5CB8701EF8A",
     "0123456789ABCDEF FEDCBA9876543210 1111222233334444 5555666677778888", DSD_APP_CMD_KEY_RETEVIS_RC2_SET, 0,
     load_retevis, "zz", "must be 32 or 64 hex digits"},
    /* EP junk: before, any text loaded (zz as an all-zero key) and was "Applied" */
    {"TYT EP keystream", 255U, "736B9A9C5645288B 243AD5CB8701EF8A", "1111111111111111 2222222222222222",
     DSD_APP_CMD_KEY_TYT_EP_SET, 0, load_tyt_ep, "zz", "must be 32 hex digits (spaces and 0x allowed)"},
    {"Kenwood scrambler keystream", 127U, "1", "12345", DSD_APP_CMD_KEY_KEN_SCR_SET, 0, load_kenwood, "32768",
     "must be a whole number from 0 to 32767"},
    {"Anytone BP keystream", 127U, "2345", "1A2B", DSD_APP_CMD_KEY_ANYTONE_BP_SET, 0, load_anytone, "12345",
     "must be a hex value from 0 to FFFF"},
    /* 56 bits, so the last nibble is key material (a 49-bit value's last nibble is padding its parser restores). */
    {"XOR keystream", 255U, "56:123456789ABCDE", "16:A5C3", DSD_APP_CMD_KEY_XOR_SET, 1, load_xor, "49:zz",
     "invalid hex bytes for keystream"},
};

/* The TYT EP frame vector of tests/crypto/test_pc4_tyt.c for the working key above. */
static const char k_ep_working_vector[] = "1011001001101010000010100100011111101111000001100";

/* What every stream key leaves in the decoder, compared whole before and after a command. */
typedef struct {
    int tyt_ap;
    int retevis_ap;
    int tyt_ep;
    int ken_sc;
    int any_bp;
    int straight_ks;
    int straight_mod;
    int straight_frame_mode;
    int straight_frame_off;
    int straight_frame_step;
    int static_ks_counter[2];
    const void* rc2_context; /* compared only for refusals: a successful reload allocates a new context */
    char ap_frame[FRAME_BITS];
    char rc2_frame[FRAME_BITS];
    char ep_frame[FRAME_BITS];
    uint8_t static_ks_bits[2][882];
    uint64_t epoch;
} Material;

static dsd_opts* g_opts; /* on the heap, as AGENTS.md asks of dsd_opts and dsd_state */
static dsd_state* g_state;
static char g_big[DSD_APP_CMD_DISPATCH_DATA_MAX + 4096]; /* past what a command holds: the queue cuts it */

static int g_snapshots;
static int g_opts_snapshots;
static int g_redraws;
static char g_published_msg[sizeof(((dsd_state*)0)->ui_msg)];

static void
count_snapshot(const dsd_state* state) {
    g_snapshots++;
    DSD_SNPRINTF(g_published_msg, sizeof g_published_msg, "%s", state ? state->ui_msg : "");
}

static void
count_opts_snapshot(const dsd_opts* opts) {
    (void)opts;
    g_opts_snapshots++;
}

static void
count_redraw(void) {
    g_redraws++;
}

static int
expect_true(const char* label, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* label, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: got \"%s\", want \"%s\"\n", label, got, want);
        return 1;
    }
    return 0;
}

static void
load_voice_frame(char frame[FRAME_BITS]) {
    for (int i = 0; i < FRAME_BITS; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
}

static void
take_material(Material* m) {
    DSD_MEMSET(m, 0, sizeof *m);
    m->tyt_ap = g_state->tyt_ap;
    m->retevis_ap = g_state->retevis_ap;
    m->tyt_ep = g_state->tyt_ep;
    m->ken_sc = g_state->ken_sc;
    m->any_bp = g_state->any_bp;
    m->straight_ks = g_state->straight_ks;
    m->straight_mod = g_state->straight_mod;
    m->straight_frame_mode = g_state->straight_frame_mode;
    m->straight_frame_off = g_state->straight_frame_off;
    m->straight_frame_step = g_state->straight_frame_step;
    DSD_MEMCPY(m->static_ks_counter, g_state->static_ks_counter, sizeof m->static_ks_counter);
    m->rc2_context = g_state->rc2_context;
    /* EP first: an AP frame runs through the PC4 context that holds the EP keystream. Each case starts from a fresh
       state, so only its own key is loaded. */
    load_voice_frame(m->ep_frame);
    (void)tyt_ep_aes_apply_frame49(g_state, m->ep_frame);
    load_voice_frame(m->ap_frame);
    (void)tyt_ap_pc4_apply_frame49(g_state, m->ap_frame);
    load_voice_frame(m->rc2_frame);
    (void)retevis_rc2_apply_frame49(g_state, m->rc2_frame);
    DSD_MEMCPY(m->static_ks_bits, g_state->static_ks_bits, sizeof m->static_ks_bits);
    m->epoch = g_state->enc_lockout_key_epoch;
}

static int
material_same_key(const Material* a, const Material* b) {
    return a->tyt_ap == b->tyt_ap && a->retevis_ap == b->retevis_ap && a->tyt_ep == b->tyt_ep && a->ken_sc == b->ken_sc
           && a->any_bp == b->any_bp && a->straight_ks == b->straight_ks && a->straight_mod == b->straight_mod
           && a->straight_frame_mode == b->straight_frame_mode && a->straight_frame_off == b->straight_frame_off
           && a->straight_frame_step == b->straight_frame_step
           && memcmp(a->static_ks_counter, b->static_ks_counter, sizeof a->static_ks_counter) == 0
           && memcmp(a->ap_frame, b->ap_frame, sizeof a->ap_frame) == 0
           && memcmp(a->rc2_frame, b->rc2_frame, sizeof a->rc2_frame) == 0
           && memcmp(a->ep_frame, b->ep_frame, sizeof a->ep_frame) == 0
           && memcmp(a->static_ks_bits, b->static_ks_bits, sizeof a->static_ks_bits) == 0;
}

static int
ep_frame_is(const Material* m, const char* bits) {
    for (int i = 0; i < FRAME_BITS; i++) {
        if (m->ep_frame[i] != (char)(bits[i] - '0')) {
            return 0;
        }
    }
    return 1;
}

/* @p key padded at the front to exactly @p len characters, in @p out (VALUE_MAX + 1 bytes): its last character stays
   last, so a value that lost its final character would load another key. */
static void
padded_value(const StreamKeyCase* c, const char* key, size_t len, char* out) {
    const size_t key_len = strlen(key);
    const size_t pad = len > key_len ? len - key_len : 0U;
    DSD_MEMSET(out, c->pad_zeros ? '0' : ' ', pad);
    DSD_MEMCPY(out + pad, key, key_len);
    out[pad + key_len] = '\0';
}

static void
fresh_state(void) {
    freeState(g_state);
    initState(g_state);
    g_opts->show_keys = 0;
}

/* Drain the one queued command, with the toast line and the publication counters cleared first. */
static int
drain_one(void) {
    g_state->ui_msg[0] = '\0';
    g_snapshots = 0;
    g_opts_snapshots = 0;
    g_redraws = 0;
    g_published_msg[0] = '\0';
    return dsd_app_drain_cmds(g_opts, g_state) == 1;
}

static int
send_bytes(int id, const void* bytes, size_t n) {
    return dsd_app_command_submit(id, bytes, n) == DSD_APP_COMMAND_SUBMIT_QUEUED && drain_one();
}

static int
send_string(int id, const char* value) {
    return send_bytes(id, value, strlen(value) + 1U);
}

/* A refused command: invalid payload, the toast @p toast, the key and its epoch as @p before has them. */
static int
expect_refused(const char* label, const char* toast, const Material* before) {
    char row[160];
    Material after;
    take_material(&after);
    int rc = 0;
    DSD_SNPRINTF(row, sizeof row, "%s: result is an invalid payload", label);
    rc |= expect_true(row, dsd_app_command_test_last_invalid_payload());
    DSD_SNPRINTF(row, sizeof row, "%s: toast", label);
    rc |= expect_str(row, g_state->ui_msg, toast);
    DSD_SNPRINTF(row, sizeof row, "%s: key unchanged", label);
    rc |= expect_true(row, material_same_key(before, &after) && after.rc2_context == before->rc2_context);
    DSD_SNPRINTF(row, sizeof row, "%s: epoch unchanged", label);
    rc |= expect_true(row, after.epoch == before->epoch);
    DSD_SNPRINTF(row, sizeof row, "%s: published with its toast", label);
    rc |= expect_true(row, g_snapshots > 0 && strcmp(g_published_msg, toast) == 0 && g_redraws > 0);
    return rc;
}

/* An applied command: completed, the epoch bumped, and its own outcome message @p toast published (it replaces an
   earlier refusal on every frontend). */
static int
expect_applied_toast(const char* label, const char* toast, const Material* before) {
    char row[160];
    Material after;
    take_material(&after);
    int rc = 0;
    DSD_SNPRINTF(row, sizeof row, "%s: completed", label);
    rc |= expect_true(row, dsd_app_command_test_last_completed());
    DSD_SNPRINTF(row, sizeof row, "%s: epoch bumped", label);
    rc |= expect_true(row, after.epoch == before->epoch + 1U);
    DSD_SNPRINTF(row, sizeof row, "%s: outcome", label);
    rc |= expect_str(row, g_state->ui_msg, toast);
    DSD_SNPRINTF(row, sizeof row, "%s: outcome published", label);
    rc |= expect_str(row, g_published_msg, toast);
    return rc;
}

static int
expect_applied(const char* label, const char* name, const Material* before) {
    char toast[160];
    DSD_SNPRINTF(toast, sizeof toast, "Applied: %s loaded", name);
    return expect_applied_toast(label, toast, before);
}

static int
run_case(const StreamKeyCase* c) {
    char value[VALUE_MAX + 1];
    char toast_empty[192];
    char toast_long[192];
    char toast_malformed[192];
    char label[96];
    Material before;
    Material now;
    int rc = 0;

    DSD_SNPRINTF(toast_empty, sizeof toast_empty, "Refused: %s -> empty value; key unchanged", c->name);
    DSD_SNPRINTF(toast_long, sizeof toast_long, "Refused: %s -> longer than %zu characters; key unchanged", c->name,
                 c->max);
    DSD_SNPRINTF(toast_malformed, sizeof toast_malformed, "Refused: %s -> malformed request; key unchanged", c->name);

    /* The working key's material from its own loader, called directly on a fresh state: what the command must give. */
    Material expected;
    fresh_state();
    c->load(g_state, c->working);
    take_material(&expected);
    fresh_state();

    take_material(&before);
    DSD_SNPRINTF(label, sizeof label, "%s working key", c->name);
    rc |= expect_true(label, send_string(c->id, c->working));
    rc |= expect_applied(label, c->name, &before);
    take_material(&before);
    take_material(&now);
    DSD_SNPRINTF(label, sizeof label, "%s material reads the same twice", c->name);
    rc |= expect_true(label, material_same_key(&before, &now));
    DSD_SNPRINTF(label, sizeof label, "%s working key reaches its own loader", c->name);
    rc |= expect_true(label, material_same_key(&expected, &now));
    if (c->id == DSD_APP_CMD_KEY_TYT_EP_SET) {
        rc |= expect_true("TYT EP working key gives its frame vector", ep_frame_is(&before, k_ep_working_vector));
    }

    /* Exactly the limit, after another key: the whole value (the working key, padded at the front) reaches the loader
       and loads the working key again; a lost final character, or no load at all, leaves other material. */
    rc |= expect_true("other key before the limit", send_string(c->id, c->other));
    take_material(&before);
    DSD_SNPRINTF(label, sizeof label, "%s other key differs from the working one", c->name);
    rc |= expect_true(label, !material_same_key(&expected, &before));
    padded_value(c, c->working, c->max, value);
    DSD_SNPRINTF(label, sizeof label, "%s at its limit", c->name);
    rc |= expect_true(label, send_string(c->id, value));
    rc |= expect_applied(label, c->name, &before);
    take_material(&now);
    DSD_SNPRINTF(label, sizeof label, "%s at its limit loads the whole value", c->name);
    rc |= expect_true(label, material_same_key(&expected, &now));
    take_material(&before);

    /* One past it: refused, never cut to a prefix (the other key, padded, would load if it were). */
    padded_value(c, c->other, c->max + 1U, value);
    DSD_SNPRINTF(label, sizeof label, "%s one past its limit", c->name);
    rc |= expect_true(label, send_string(c->id, value));
    rc |= expect_refused(label, toast_long, &before);

    /* Zero bytes after a success: the result, the toast and a publication, as an applied command has. */
    rc |= expect_true("success before zero bytes", send_string(c->id, c->working));
    take_material(&before);
    DSD_SNPRINTF(label, sizeof label, "%s zero bytes", c->name);
    rc |= expect_true(label, send_bytes(c->id, NULL, 0U));
    rc |= expect_refused(label, toast_empty, &before);
    rc |= expect_true("zero bytes publishes the options too", g_opts_snapshots > 0);

    /* The terminator alone ({"value":""} through the API). */
    DSD_SNPRINTF(label, sizeof label, "%s terminator only", c->name);
    rc |= expect_true(label, send_bytes(c->id, "", 1U));
    rc |= expect_refused(label, toast_empty, &before);
    if (c->id == DSD_APP_CMD_KEY_TYT_EP_SET) {
        take_material(&now);
        rc |= expect_true("TYT EP keeps its frame vector after an empty value", ep_frame_is(&now, k_ep_working_vector));
    }

    /* Blanks alone ({"value":"\t"} through the API, or a prompt holding only a tab): empty, refused. */
    DSD_SNPRINTF(label, sizeof label, "%s blanks only", c->name);
    rc |= expect_true(label, send_string(c->id, "\t"));
    rc |= expect_refused(label, toast_empty, &before);
    rc |= expect_true(label, send_string(c->id, " \t\v\f\r\n "));
    rc |= expect_refused(label, toast_empty, &before);

    /* One character and no terminator: malformed, not empty. */
    DSD_SNPRINTF(label, sizeof label, "%s one byte", c->name);
    rc |= expect_true(label, send_bytes(c->id, "1", 1U));
    rc |= expect_refused(label, toast_malformed, &before);

    /* No terminator at all. */
    DSD_SNPRINTF(label, sizeof label, "%s missing terminator", c->name);
    rc |= expect_true(label, send_bytes(c->id, c->other, strlen(c->other)));
    rc |= expect_refused(label, toast_malformed, &before);

    /* A terminator inside, with more bytes and a terminator after it. */
    const size_t other_len = strlen(c->other);
    DSD_MEMCPY(value, c->other, other_len + 1U);
    DSD_MEMCPY(value + other_len + 1U, "7777", 5U);
    DSD_SNPRINTF(label, sizeof label, "%s interior terminator", c->name);
    rc |= expect_true(label, send_bytes(c->id, value, other_len + 6U));
    rc |= expect_refused(label, toast_malformed, &before);

    /* A short whole string the queue marked cut. */
    DSD_SNPRINTF(label, sizeof label, "%s marked cut", c->name);
    rc |= expect_true(label, dsd_app_command_test_queue_marked_cut(c->id, c->other, other_len + 1U) && drain_one());
    rc |= expect_refused(label, toast_malformed, &before);

    /* A payload the queue really cut: the other key, padded past the queue's capacity. */
    DSD_MEMSET(g_big, ' ', sizeof g_big);
    DSD_MEMCPY(g_big, c->other, other_len);
    g_big[sizeof g_big - 1U] = '\0';
    DSD_SNPRINTF(label, sizeof label, "%s cut by the queue", c->name);
    rc |= expect_true(label, send_bytes(c->id, g_big, sizeof g_big));
    rc |= expect_refused(label, toast_malformed, &before);

    /* A whole value the key's grammar refuses: refused by what the key takes, never its value; the key and its epoch
       stay (before, the loader ran: a value it rejected disabled the key and bumped the epoch, and EP took any text). */
    char toast_grammar[192];
    DSD_SNPRINTF(toast_grammar, sizeof toast_grammar, "Refused: %s -> %s; key unchanged", c->name, c->refusal);
    DSD_SNPRINTF(label, sizeof label, "%s grammar refusal", c->name);
    rc |= expect_true(label, send_string(c->id, c->bad));
    rc |= expect_refused(label, toast_grammar, &before);

    /* And a valid value still loads. */
    DSD_SNPRINTF(label, sizeof label, "%s other key", c->name);
    rc |= expect_true(label, send_string(c->id, c->other));
    rc |= expect_applied(label, c->name, &before);
    take_material(&now);
    DSD_SNPRINTF(label, sizeof label, "%s other key replaces the working one", c->name);
    rc |= expect_true(label, !material_same_key(&before, &now));
    return rc;
}

/* The outcome message follows every whole value: a refusal then a value that loads (queued and drained together, the
   message not cleared between them) leaves the applied message, not the refusal; a value today's loader rejects says
   so. */
static int
test_outcome_follows_the_value(void) {
    int rc = 0;
    fresh_state();
    g_state->ui_msg[0] = '\0';
    rc |= expect_true("empty kenwood queued",
                      dsd_app_command_submit(DSD_APP_CMD_KEY_KEN_SCR_SET, "", 1U) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_true("valid kenwood queued", dsd_app_command_submit(DSD_APP_CMD_KEY_KEN_SCR_SET, "12345", 6U)
                                                  == DSD_APP_COMMAND_SUBMIT_QUEUED);
    g_published_msg[0] = '\0';
    rc |= expect_true("both drained", dsd_app_drain_cmds(g_opts, g_state) == 2);
    rc |= expect_true("kenwood took the retry", g_state->ken_sc == 1);
    rc |= expect_str("refusal replaced", g_state->ui_msg, "Applied: Kenwood scrambler keystream loaded");
    rc |= expect_str("published replaced", g_published_msg, "Applied: Kenwood scrambler keystream loaded");

    rc |= expect_true("kenwood refused by its grammar", send_string(DSD_APP_CMD_KEY_KEN_SCR_SET, "zz"));
    rc |= expect_true("grammar refusal is an invalid payload", dsd_app_command_test_last_invalid_payload());
    rc |= expect_true("kenwood kept after the refusal", g_state->ken_sc == 1);
    rc |= expect_str("grammar refusal says what the key takes", g_state->ui_msg,
                     "Refused: Kenwood scrambler keystream -> must be a whole number from 0 to 32767; key unchanged");
    rc |= expect_true("XOR refused by its grammar", send_string(DSD_APP_CMD_KEY_XOR_SET, "Hello World"));
    rc |= expect_str("XOR refusal gives its parser's reason", g_state->ui_msg,
                     "Refused: XOR keystream -> expected bits:hex[:offset[:step]]; key unchanged");
    return rc;
}

/* A Retevis AP key whose schedule cannot be allocated: the command fails, says so, and the key before it stays, its
   context and epoch too. The next value loads. */
static int
test_rc2_allocation_failure(void) {
    const StreamKeyCase* rc2 = &k_cases[1];
    int rc = 0;
    fresh_state();
    rc |= expect_true("RC2 working key", send_string(rc2->id, rc2->working));
    Material before;
    take_material(&before);
    dsd_rc2_test_alloc_fail_after(0);
    rc |= expect_true("RC2 other key under the seam", send_string(rc2->id, rc2->other));
    dsd_rc2_test_alloc_fail_after(-1);
    Material after;
    take_material(&after);
    rc |= expect_true("allocation failure is a failure", dsd_app_command_test_last_failed());
    rc |= expect_str("allocation failure says so", g_state->ui_msg,
                     "Failed: Retevis AP keystream not loaded (out of memory); key unchanged");
    rc |= expect_true("the earlier RC2 key stays",
                      material_same_key(&before, &after) && after.rc2_context == before.rc2_context);
    rc |= expect_true("the epoch stays", after.epoch == before.epoch);
    rc |= expect_true("the next value loads", send_string(rc2->id, rc2->other));
    rc |= expect_applied("RC2 after the failure", rc2->name, &before);
    return rc;
}

/* Plan D7: a stream key's success and its refusal touch nothing but that key and, on success, the lockout epoch: not
   the keyloader, the slot key IDs, the profile reference, the mute settings or an active scan scope (the other key
   commands reset those through ui_cmd_reset_key_mute_state()). */
static int
test_stream_keys_leave_the_rest(void) {
    int rc = 0;
    fresh_state();
    g_opts->trunk_scan_enabled = 1;
    rc |= expect_true("a DMR scan scope", dsd_scan_mode_enter(g_opts, g_state, DSD_SCAN_MODE_DMR) == 0);
    g_state->keyloader = 1;
    g_state->payload_keyid = 0x11;
    g_state->payload_keyidR = 0x22;
    DSD_SNPRINTF(g_state->key_profile_ref, sizeof g_state->key_profile_ref, "%s", "profile-7");
    g_opts->dmr_mute_encL = 0;
    g_opts->dmr_mute_encR = 1;
    g_opts->unmute_encrypted_p25 = 1;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        const char* values[2] = {k_cases[i].working, k_cases[i].bad};
        for (int v = 0; v < 2; v++) {
            char label[128];
            DSD_SNPRINTF(label, sizeof label, "%s %s leaves the rest", k_cases[i].name, v ? "refusal" : "success");
            rc |= expect_true(
                label, send_string(k_cases[i].id, values[v]) && g_state->keyloader == 1
                           && g_state->payload_keyid == 0x11 && g_state->payload_keyidR == 0x22
                           && strcmp(g_state->key_profile_ref, "profile-7") == 0 && g_opts->dmr_mute_encL == 0
                           && g_opts->dmr_mute_encR == 1 && g_opts->unmute_encrypted_p25 == 1
                           && dsd_scan_mode_active(g_state) == DSD_SCAN_MODE_DMR && !dsd_scan_mode_updating(g_state));
        }
    }
    dsd_scan_mode_leave(g_opts, g_state);
    g_opts->trunk_scan_enabled = 0;
    return rc;
}

/* Issue #991: the Kenwood, Anytone and XOR keys share one keystream, so a live load of one turns another off, leaves
   what it leaves on a fresh state, and its toast names the key it replaced. Refused over each key in force, with frame
   settings and counters that are not zero, it changes none of them. A stream key with a keystream of its own replaces
   nothing. */
static int
test_live_replacement(void) {
    enum { FIRST = 3, KEYS = 3 };

    static const char* const spec[KEYS] = {"12345", "1A2B", "16:A5C3:5:3"};
    int rc = 0;
    for (int from = 0; from < KEYS; from++) {
        for (int to = 0; to < KEYS; to++) {
            const StreamKeyCase* was = &k_cases[FIRST + from];
            const StreamKeyCase* now = &k_cases[FIRST + to];
            char label[128];
            char toast[192];
            Material want;
            Material before;
            Material after;
            fresh_state();
            now->load(g_state, spec[to]);
            take_material(&want);
            fresh_state();
            DSD_SNPRINTF(label, sizeof label, "%s over %s", now->name, was->name);
            rc |= expect_true(label, send_string(was->id, spec[from]));
            g_state->static_ks_counter[0] = 147;
            g_state->static_ks_counter[1] = 294;
            take_material(&before);
            rc |= expect_true(label, send_string(now->id, now->bad));
            DSD_SNPRINTF(toast, sizeof toast, "Refused: %s -> %s; key unchanged", now->name, now->refusal);
            rc |= expect_refused(label, toast, &before);
            rc |= expect_true(label, send_string(now->id, spec[to]));
            if (from == to) {
                rc |= expect_applied(label, now->name, &before);
            } else {
                DSD_SNPRINTF(toast, sizeof toast, "Applied: %s loaded, replacing the %s", now->name, was->name);
                rc |= expect_applied_toast(label, toast, &before);
            }
            take_material(&after);
            rc |= expect_true(label, material_same_key(&want, &after));
        }
    }
    Material before;
    take_material(&before);
    rc |= expect_true("TYT AP beside the XOR keystream", send_string(k_cases[0].id, k_cases[0].working));
    rc |= expect_applied("TYT AP beside the XOR keystream", k_cases[0].name, &before);
    rc |= expect_true("the XOR keystream stays", g_state->straight_ks == 1 && g_state->straight_frame_off == 5);
    return rc;
}

int
main(void) {
    g_opts = (dsd_opts*)calloc(1, sizeof *g_opts);
    g_state = (dsd_state*)calloc(1, sizeof *g_state);
    if (!g_opts || !g_state) {
        DSD_FPRINTF(stderr, "FAIL: out of memory\n");
        free(g_opts);
        free(g_state);
        return 1;
    }
    initOpts(g_opts);
    initState(g_state);
    dsd_telemetry_hooks hooks = {count_snapshot, count_opts_snapshot, count_redraw};
    dsd_telemetry_hooks_set(hooks);
    dsd_app_command_session_set_open(1);

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        rc |= run_case(&k_cases[i]);
    }
    rc |= test_outcome_follows_the_value();
    rc |= test_rc2_allocation_failure();
    rc |= test_stream_keys_leave_the_rest();
    rc |= test_live_replacement();

    dsd_app_command_session_set_open(0);
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){NULL, NULL, NULL});
    freeState(g_state);
    free(g_state);
    free(g_opts);
    if (rc == 0) {
        printf("UI_CMD_STREAM_KEYS: OK\n");
    }
    return rc ? 1 : 0;
}
