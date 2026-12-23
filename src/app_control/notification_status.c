// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/notification_status.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <string.h>
#include "call_view_internal.h"

/* lead_slot starts at, and is reset to, the -1 "no slot" sentinel rather than the zero a
   plain static initializer or a memset would leave: 0 names slot 0. The two halves of the
   record are published separately, so an opts-only publish flips g_have with the slot
   fields still untouched, and a reader that trusts the header's "or -1 for none" would
   headline slot 0 on a session with nothing on the air. */
static dsd_app_notification_status g_status = {.lead_slot = -1};
static int g_have = 0;
static dsd_mutex_t g_mu;
static atomic_int g_mu_state = 0; /* 0=uninit, 1=initing, 2=init */

/* Armed by the first read; see dsd_app_notification_get(). The publishers hang off the
   telemetry hook, which runs on the decode thread at protocol frame rate -- unthrottled
   at the DMR/P25p2/D-STAR/M17/EDACS sites, so tens of times a second -- and deriving the
   record is not cheap: dsd_app_vc_freq() alone copies the whole recent-activity snapshot
   under the canonical call-state lock whenever no voice frequency is cached, which is
   every publish of a conventional or not-yet-tuned session. Two readers arm it: the
   Android JNI accessor, through dsd_app_notification_encode() (the service's 1 Hz poll
   and ScreenSupport's synchronous samples), and the JSON API feed's status and system
   topics (src/api/api_feed.c), which call get() only while an API client is connected.
   A run with neither, such as a desktop or CLI session with no API client, must not pay
   for any of it. */
static atomic_int g_wanted = 0;

/* When each cached slot line stops being shown (call_view_internal.h). A stalled input publishes nothing, so a line the
   view would have let go stays in the record until a reader applies its deadline (dsd_app_notification_get_at()).
   Replaced whole by every state publish, cleared by a reset, guarded by g_mu with the record. Kept beside the record
   rather than in it: dsd_app_notification_status is public, and the deadlines are this cache's own. */
static dsd_app_slot_call_expiry g_expiry[DSD_CALL_STATE_SLOT_COUNT];

/* The sync hold, sharing dsd_app_shown_sync_update() and the real-time clock with the Qt panel
   so the two surfaces cannot come to disagree about when a session stops reading as locked.
   It only smooths what a display shows, so it is real time even though the record beside it
   ages decoded calls on the decode clock. Guarded by g_mu with the record itself, because
   dsd_app_notification_reset() clears them together and can be called from a thread other
   than the publisher's. */
static dsd_app_shown_sync g_sync = {DSD_SYNC_NONE, 0.0};
/* From the options half, which every publish of both halves writes first: the state half has no options of its own. */
static int g_plays_files = 0;

/* Same lazy-init shape as ui_snapshot.c's and ui_opts_snapshot.c's ensure_mu_init():
   the publisher can be reached before any explicit setup, and app-control has no start
   hook that is guaranteed to run first. The loser of the first-call race must wait --
   taking a mutex another thread has not finished initializing is undefined behavior. */
static void
ensure_mu_init(void) {
    if (atomic_load(&g_mu_state) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_mu_state, &expected, 1)) {
        (void)dsd_mutex_init(&g_mu);
        atomic_store(&g_mu_state, 2);
        return;
    }
    while (atomic_load(&g_mu_state) != 2) {
        dsd_thread_yield();
    }
}

void
dsd_app_notification_publish_state(const dsd_state* state) {
    if (state == NULL || atomic_load(&g_wanted) == 0) {
        return;
    }

    /* Everything below reads the live state, so do it before taking the lock: the
       decode thread must never wait on a JNI poll, and a poll must never see a
       half-written record. */
    dsd_app_slot_call slots[DSD_CALL_STATE_SLOT_COUNT];
    dsd_app_slot_call_expiry expiry[DSD_CALL_STATE_SLOT_COUNT];
    int line_states[DSD_CALL_STATE_SLOT_COUNT];
    double started[DSD_CALL_STATE_SLOT_COUNT];
    uint8_t identityless[DSD_CALL_STATE_SLOT_COUNT];
    const double now_m = dsd_decode_now_mono_s();
    const double hold_now_m = dsd_realtime_mono_s();
    /* int, not uint8_t: DSD_CALL_STATE_SLOT_COUNT is an int-typed enum constant, and
       comparing a narrower loop variable against it is what
       bugprone-too-small-loop-variable flags -- matches the loop shape already used
       for this same constant in call_view.c's app_canonical_active_p25_freq(). */
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        app_slot_call_view_expiry(state, (uint8_t)slot, now_m, &slots[slot], &expiry[slot]);
        line_states[slot] = slots[slot].state;
        started[slot] = slots[slot].started_m;
        identityless[slot] = slots[slot].identityless;
    }
    const int8_t lead =
        (int8_t)dsd_app_lead_slot(line_states, started, identityless, (unsigned)DSD_CALL_STATE_SLOT_COUNT);

    const long int vc = dsd_app_vc_freq(state);
    const long int cc = dsd_app_cc_freq(state);

    const int synctype = state->synctype;

    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    /* Held rather than sampled, the same way the Qt panel holds it and for the same
       reason: getFrameSync() re-stamps state->synctype every engine iteration and answers
       NONE whenever the current search window found nothing, which on a control channel
       is most of them. Published raw, the label blinks on and off between polls -- and
       because that changes the encoded record, the service re-posts the notification at
       the full poll rate on a channel carrying no traffic at all. Real time, as in the Qt
       panel: the hold is display smoothing, not a decode decision. MBE playback holds nothing. */
    dsd_app_shown_sync_update(&g_sync, synctype, g_plays_files, hold_now_m);

    /* Zeroed rather than just NUL-terminated at [0]: the whole buffer is copied into
       the published record below, and a partial DSD_SNPRINTF() only overwrites the
       label plus its NUL, leaving stack garbage past it otherwise. */
    char protocol[DSD_APP_NOTIFICATION_PROTOCOL_SIZE];
    DSD_MEMSET(protocol, 0, sizeof(protocol));
    /* Not synced is asked of the sync id, not of its rendered label: round-tripping the
       question through display text would couple this filter to the wording of the table
       in synctype.c, where renaming a label is a display-only change nobody would expect
       to reach app-control. UNKNOWN has no sentinel of its own -- it is what the table
       returns for an id it does not map -- so that half still has to be a string test. */
    const char* label = (g_sync.type != DSD_SYNC_NONE) ? dsd_synctype_to_string(g_sync.type) : NULL;
    if (label != NULL && strcmp(label, "UNKNOWN") != 0) {
        DSD_SNPRINTF(protocol, sizeof(protocol), "%s", label);
    }

    /* Nothing is held, skipped or locked out of a file, as in the Qt metrics. */
    for (int slot = 0; g_plays_files && slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_app_slot_call_from_file(&slots[slot]);
    }
    DSD_MEMCPY(g_status.slots, slots, sizeof(slots));
    DSD_MEMCPY(g_expiry, expiry, sizeof(expiry));
    DSD_MEMCPY(g_status.protocol, protocol, sizeof(protocol));
    g_status.lead_slot = lead;
    /* A file is heard on no frequency, though the state may still hold a session's before it. */
    g_status.vc_freq_hz = g_plays_files ? 0 : (int64_t)vc;
    g_status.cc_freq_hz = g_plays_files ? 0 : (int64_t)cc;
    g_status.revision++;
    g_have = 1;
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_notification_publish_opts(const dsd_opts* opts) {
    if (opts == NULL || atomic_load(&g_wanted) == 0) {
        return;
    }

    /* Gated on RTL-family input for the same reason the Qt metrics are: on a WAV, UDP,
       TCP or symbol-file session the tuner readings are options the front end never
       applied, and publishing them would put a plausible frequency on a run with no
       tuner. Frontends omit the row rather than render a zero. Through the shared
       predicate so this and dsd_app_frontend_get_metrics() cannot come to disagree about
       whether a session has a tuner behind it. MBE playback has none, whatever input the
       options name. */
    const int radio = dsd_app_input_is_radio(opts);

    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    g_status.radio_input = radio ? 1U : 0U;
    /* The predicate every refusal of a tuner command reads (issue #743): a frontend that greys its tuner views while
       radio_input is set and this is not never offers a command the decoder then turns down. Audio input reads 0
       here too, though a rigctl peer beside it still takes a frequency. */
    g_status.tunable = dsd_app_input_radio_can_tune(opts) ? 1U : 0U;
    /* Neither trunks nor follows anything while MBE files play, whatever the options configure. */
    g_status.trunking = dsd_app_input_trunking(opts) ? 1U : 0U;
    g_status.trunk_tuned = (opts->trunk_is_tuned == 1 && !dsd_app_input_plays_files(opts)) ? 1U : 0U;
    g_plays_files = dsd_app_input_plays_files(opts);
    /* The tuned frequency, which follows an I/Q replay's recorded retunes (issue #575); 0 off a radio input and in
       MBE playback. */
    g_status.center_freq_hz = (int64_t)dsd_app_input_tuned_freq_hz(opts);
    g_status.revision++;
    g_have = 1;
    dsd_mutex_unlock(&g_mu);
}

/* Applies the cached lines' deadlines at @p now_m, under g_mu: a line past its deadline reads idle, as the view would
   have published it, whatever the receiver follows. During a stall on a followed voice channel that leaves Android
   reading the control channel once the last call goes, though the receiver is still on the voice channel: the same
   decided limit as a publish during DMR hangtime (docs/code_map.md). When any went, the lead is chosen again among the
   rest, each remaining ACTIVE line's elapsed time is brought up to @p now_m (an ENDED line's stays frozen), and the
   revision advances once. Applied to the cache itself, so every later reader sees the same record. */
static void
apply_expiry_locked(double now_m) {
    int expired = 0;
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (!app_slot_call_expired(&g_expiry[slot], now_m)) {
            continue;
        }
        DSD_MEMSET(&g_status.slots[slot], 0, sizeof(g_status.slots[slot]));
        g_status.slots[slot].state = DSD_APP_CALL_LINE_IDLE;
        g_expiry[slot].deadline_m = 0.0;
        g_expiry[slot].inclusive = 0U;
        expired = 1;
    }
    if (!expired) {
        return;
    }
    int line_states[DSD_CALL_STATE_SLOT_COUNT];
    double started[DSD_CALL_STATE_SLOT_COUNT];
    uint8_t identityless[DSD_CALL_STATE_SLOT_COUNT];
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_app_slot_call* call = &g_status.slots[slot];
        if (call->state == DSD_APP_CALL_LINE_ACTIVE) {
            call->elapsed_ms = app_slot_call_elapsed_ms(call->started_m, now_m);
        }
        line_states[slot] = call->state;
        started[slot] = call->started_m;
        identityless[slot] = call->identityless;
    }
    g_status.lead_slot =
        (int8_t)dsd_app_lead_slot(line_states, started, identityless, (unsigned)DSD_CALL_STATE_SLOT_COUNT);
    g_status.revision++;
}

/* The copy every reader makes, at @p now_m, or (@p sample set) at a decode-clock reading taken under the lock and
   reported in @p sampled: a reading taken there is no earlier than any reader's that expired the cache before it, so
   the copy is the record as it stands at that instant. */
static int
notification_copy(dsd_app_notification_status* out, double now_m, int sample, double* sampled) {
    /* Arms the publishers; see g_wanted. Sticky for the life of the process rather than
       per session, so a host that has polled once keeps a live record across restarts. */
    atomic_store(&g_wanted, 1);
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    if (sample) {
        now_m = dsd_decode_now_mono_s();
    }
    const int have = g_have;
    if (have) {
        apply_expiry_locked(now_m);
        DSD_MEMCPY(out, &g_status, sizeof(*out));
        /* An active line's elapsed time as a publish at now_m would give it, in the copy only (no revision): another
           reader that applied a deadline brought the cache's up to its own, earlier read, and a renderer that sets its
           chronometer from this copy must not count from that. Never back from what the record holds. */
        for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
            dsd_app_slot_call* call = &out->slots[slot];
            if (call->state == DSD_APP_CALL_LINE_ACTIVE) {
                const uint32_t elapsed = app_slot_call_elapsed_ms(call->started_m, now_m);
                if (elapsed > call->elapsed_ms) {
                    call->elapsed_ms = elapsed;
                }
            }
        }
    } else {
        DSD_MEMSET(out, 0, sizeof(*out));
        /* Not left at the zero the memset wrote: 0 is a valid slot index, so a caller
           rendering straight from the struct would headline slot 0 on a session that has
           published nothing at all. -1 is the "no slot" sentinel. */
        out->lead_slot = -1;
    }
    dsd_mutex_unlock(&g_mu);
    if (sampled != NULL) {
        *sampled = now_m;
    }
    /* Not from g_status: the stamp has its own atomic word, written per audio block on the decode thread, and copying
       it into the record there would put a lock on that path. One read fills both fields, so the age is the age of
       the stamp beside it. */
    dsd_audio_activity_read(&out->audible_stamp, &out->audible_age_ms);
    return have;
}

int
dsd_app_notification_get(dsd_app_notification_status* out) {
    if (out == NULL) {
        return 0;
    }
    return notification_copy(out, 0.0, 1, NULL);
}

int
dsd_app_notification_get_at(dsd_app_notification_status* out, double now_m) {
    if (out == NULL) {
        return 0;
    }
    return notification_copy(out, now_m, 0, NULL);
}

int
dsd_app_notification_get_sampled(dsd_app_notification_status* out, double* now_m) {
    if (out == NULL || now_m == NULL) {
        return 0;
    }
    return notification_copy(out, 0.0, 1, now_m);
}

void
dsd_app_notification_reset(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    DSD_MEMSET(&g_status, 0, sizeof(g_status));
    /* Back to the sentinel the memset just overwrote; see the declaration. */
    g_status.lead_slot = -1;
    DSD_MEMSET(g_expiry, 0, sizeof(g_expiry));
    /* The sync hold goes with the record: carried across, it would let the next session's
       first frames publish the previous one's protocol label. */
    dsd_app_shown_sync_reset(&g_sync);
    g_plays_files = 0;
    g_have = 0;
    dsd_mutex_unlock(&g_mu);
    /* The audible-audio stamp goes with the session as well: left set, the next session's first records would report
       the last one's audio as recent. Its own atomic store, so this stays safe from any thread. It stays armed. */
    dsd_audio_activity_reset();
}

/**
 * @brief Split a UTF-8 lead byte into its continuation count and leading bits.
 *
 * @param cp Receives the code-point bits the lead byte carries. Untouched on failure.
 * @return How many continuation bytes must follow (0 for ASCII), or -1 when @p lead
 *         cannot begin a sequence at all: 0x80..0xBF is a continuation byte with
 *         nothing leading it, and 0xF8..0xFF leads a length UTF-8 has not had since it
 *         was capped at four bytes.
 */
static int
utf8_lead_bits(unsigned char lead, uint32_t* cp) {
    if (lead < 0x80U) {
        *cp = lead;
        return 0;
    }
    if ((lead & 0xE0U) == 0xC0U) {
        *cp = (uint32_t)(lead & 0x1FU);
        return 1;
    }
    if ((lead & 0xF0U) == 0xE0U) {
        *cp = (uint32_t)(lead & 0x0FU);
        return 2;
    }
    if ((lead & 0xF8U) == 0xF0U) {
        *cp = (uint32_t)(lead & 0x07U);
        return 3;
    }
    return -1;
}

/** @brief Lowest code point encodable with @p trailing continuation bytes. */
static uint32_t
utf8_min_code_point(int trailing) {
    if (trailing == 1) {
        return 0x80U;
    }
    if (trailing == 2) {
        return 0x800U;
    }
    return 0x10000U;
}

/**
 * @brief Whether @p cp is a code point UTF-8 may encode with @p trailing bytes.
 *
 * Rejects surrogates and anything past U+10FFFF, plus overlong forms -- a code point
 * that fits in fewer bytes must use them.
 */
static int
utf8_code_point_is_valid(uint32_t cp, int trailing) {
    if (cp > 0x10FFFFU) {
        return 0;
    }
    if (cp >= 0xD800U && cp <= 0xDFFFU) {
        return 0;
    }
    return cp >= utf8_min_code_point(trailing);
}

/**
 * @brief Classify the UTF-8 sequence starting at @p in.
 *
 * Stricter than the modified-UTF-8 decoder on the other side of JNI: overlong forms,
 * surrogate code points and anything past U+10FFFF are rejected here even though ART's
 * CheckJNI would let them by. An overlong is the classic way to smuggle a tab or a NUL
 * past a byte-wise filter, and rejecting more than the consumer does can only ever
 * produce input it still accepts.
 *
 * @return The sequence length in bytes (1..4) when @p in starts a complete, well-formed,
 *         minimally-encoded sequence; 0 when the byte at @p in cannot be part of one;
 *         -1 when a well-formed sequence starts but the string ends inside it.
 */
static int
utf8_sequence_len(const unsigned char* in) {
    uint32_t cp = 0U;
    const int trailing = utf8_lead_bits(in[0], &cp);
    if (trailing < 0) {
        return 0;
    }
    if (trailing == 0) {
        return 1;
    }

    for (int k = 1; k <= trailing; k++) {
        const unsigned char c = in[k];
        if (c == '\0') {
            return -1; /* The field ends inside the sequence. */
        }
        if ((c & 0xC0U) != 0x80U) {
            return 0;
        }
        cp = (cp << 6) | (uint32_t)(c & 0x3FU);
    }

    return utf8_code_point_is_valid(cp, trailing) ? trailing + 1 : 0;
}

/**
 * @brief Copy @p in into @p out, folded to control-free, well-formed UTF-8.
 *
 * Tabs separate fields and a newline would end the record, so neither may survive from
 * text the app did not author; C0 controls and DEL become spaces.
 *
 * The charset half matters just as much, and for a different consumer: this record is
 * handed to JNI's NewStringUTF(), which requires modified UTF-8 and aborts the process
 * under CheckJNI when it does not get it. Nothing upstream filters for charset --
 * D-STAR and YSF callsigns are raw decoded octets off the air, and CSV names are
 * imported unvalidated -- so every byte that is not part of a well-formed sequence
 * becomes a '?' here. A sequence the field ends part-way through is dropped rather than
 * emitted, which is also what keeps a byte-count truncation upstream from leaving a
 * split sequence behind.
 *
 * A multi-byte sequence is written whole or not at all, so the output can be shorter
 * than @p out_size - 1 even with input left over.
 */
static void
sanitize_field(char* out, size_t out_size, const char* in) {
    if (out_size == 0) {
        return;
    }

    size_t used = 0;
    size_t i = 0;
    while (in[i] != '\0' && used + 1U < out_size) {
        const int len = utf8_sequence_len((const unsigned char*)in + i);
        if (len < 0) {
            break; /* Trailing incomplete sequence: drop it. */
        }
        if (len == 0) {
            out[used++] = '?';
            i++;
            continue;
        }
        if (len == 1) {
            const unsigned char c = (unsigned char)in[i];
            out[used++] = (c < 0x20U || c == 0x7FU) ? ' ' : in[i];
            i++;
            continue;
        }
        if (used + (size_t)len + 1U > out_size) {
            break; /* Splitting it here would emit the truncation this guards against. */
        }
        for (int k = 0; k < len; k++) {
            out[used++] = in[i + (size_t)k];
        }
        i += (size_t)len;
    }
    out[used] = '\0';
}

size_t
dsd_app_notification_encode(char* out, size_t out_size) {
    if (out == NULL || out_size == 0) {
        return 0;
    }

    /* The Android JNI accessor nativeNotificationStatus() is the only caller (from the service's status poll and from
       ScreenSupport's synchronous samples), and the only reader of the audible-audio stamp, so this is where the stamp
       turns on -- on the first poll, which comes before the engine has published anything. Not in get(): the
       JSON API feed reads through get() and never looks at the stamp, and a session nobody reads it from must
       keep every audio writer at its unarmed cost of one load. */
    dsd_audio_activity_arm();

    dsd_app_notification_status status;
    if (!dsd_app_notification_get(&status)) {
        return 0;
    }

    char protocol[DSD_APP_NOTIFICATION_PROTOCOL_SIZE];
    sanitize_field(protocol, sizeof(protocol), status.protocol);

    /* scratch is built up front and only copied into *out once it is known to hold the
       whole record: a reader must never be handed a prefix it could parse as a complete,
       shorter record. */
    char scratch[DSD_APP_NOTIFICATION_RECORD_SIZE];
    /* v4: version, protocol, radio, trunking, tuned, cc, vc, centre, lead slot, audible stamp, audible age (11 header
       fields), then 14 per slot. The stamp is unsigned and the age signed (-1 for none), each in decimal. */
    int used =
        DSD_SNPRINTF(scratch, sizeof(scratch), "v4\t%s\t%u\t%u\t%u\t%lld\t%lld\t%lld\t%d\t%llu\t%ld", protocol,
                     (unsigned)status.radio_input, (unsigned)status.trunking, (unsigned)status.trunk_tuned,
                     (long long)status.cc_freq_hz, (long long)status.vc_freq_hz, (long long)status.center_freq_hz,
                     (int)status.lead_slot, (unsigned long long)status.audible_stamp, (long)status.audible_age_ms);
    /* DSD_SNPRINTF forwards to vsnprintf: a negative return is an encoding error, and a
       return >= the buffer size means the formatted record was truncated. Either way,
       there is no whole record to hand back. */
    if (used < 0 || (size_t)used >= sizeof(scratch)) {
        return 0;
    }

    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        const dsd_app_slot_call* call = &status.slots[slot];
        char name[DSD_APP_CALL_NAME_SIZE];
        char tg[DSD_CALL_IDENTITY_TEXT_SIZE];
        char src[DSD_APP_CALL_SOURCE_SIZE];
        char tg_label[DSD_APP_CALL_NAME_SIZE];
        char protocol_label[DSD_APP_CALL_PROTOCOL_SIZE];
        sanitize_field(name, sizeof(name), call->name);
        sanitize_field(tg, sizeof(tg), call->tg_text);
        sanitize_field(src, sizeof(src), call->src_text);
        sanitize_field(tg_label, sizeof(tg_label), call->tg_label);
        sanitize_field(protocol_label, sizeof(protocol_label), call->protocol_label);

        /* v4 (issue #773) added kind, tg_label and protocol_label after priority: the notification words a private
           call by its other party and a call no party named by its protocol, as the Qt hero does. */
        /* The algorithm and key ID as a display may show them (issues #995, #1063): on an encrypted line, algid 0 where
           it names no algorithm, else the one the message naming the key ID named or the algorithm in use, and kid -1
           where no message of the call named a key ID (a genuinely named 0 stays 0); other lines carry 0 and 0, as
           before. The raw working values stay in the record for the API. */
        unsigned alg = 0U;
        long kid = 0L;
        if (call->enc != 0U) {
            alg = call->alg_known != 0U ? (unsigned)call->shown_alg : 0U;
            kid = call->kid_known != 0U ? (long)call->shown_kid : -1L;
        }
        const int added = DSD_SNPRINTF(scratch + used, sizeof(scratch) - (size_t)used,
                                       "\t%d\t%s\t%s\t%s\t%llu\t%u\t%u\t%ld\t%u\t%u\t%u\t%u\t%s\t%s", call->state, name,
                                       tg, src, (unsigned long long)call->tg_id, (unsigned)call->enc, alg, kid,
                                       (unsigned)call->elapsed_ms, (unsigned)call->emergency, (unsigned)call->priority,
                                       (unsigned)call->kind, tg_label, protocol_label);
        if (added < 0 || (size_t)added >= sizeof(scratch) - (size_t)used) {
            return 0;
        }
        used += added;
    }

    if ((size_t)used + 1U > out_size) {
        return 0;
    }
    DSD_MEMCPY(out, scratch, (size_t)used + 1U);
    return (size_t)used;
}
