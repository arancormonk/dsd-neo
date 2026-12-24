// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Compact decoder status for surfaces outside the single-consumer snapshot.
 *
 * The snapshot accessors in @ref snapshot.h are single-consumer: exactly one thread may
 * call them, and on Android that thread is Qt's. The foreground service needs the same
 * facts with no Qt in the picture -- Android can destroy the Activity while the engine
 * keeps decoding, which is precisely when the notification is the only visible surface.
 *
 * So this is a second, far smaller publication: a fixed-size POD copied out under a short
 * mutex, safe to read from any thread and any number of them. It is fed by the telemetry
 * hooks, which run on the decode thread for the whole session (see
 * dsd_app_frontend_runtime_start()), so it keeps updating with no frontend attached.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_NOTIFICATION_STATUS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_NOTIFICATION_STATUS_H_

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    /** Longest label dsd_synctype_to_string() returns, plus room and a NUL. */
    DSD_APP_NOTIFICATION_PROTOCOL_SIZE = 24,
};

typedef struct {
    uint64_t revision; /**< Advances on every publish; 0 before the first. */
    /** dsd_synctype_to_string() for the current sync, or "" when NONE/UNKNOWN. */
    char protocol[DSD_APP_NOTIFICATION_PROTOCOL_SIZE];
    /**
     * Voice channel; 0 when none resolves (dsd_app_vc_freq(): a granted or tuned channel, else a recent-activity row's).
     * It is no proof of a follow. Decided limit: parked on a Hytera XPT rest channel (an XPT site status raises
     * @c trunk_tuned there) after a grant decoded for display only or within a recent-activity row's life, it can name
     * a channel the receiver never followed, and a reader taking its frequency line from the lead (DecoderService.kt)
     * shows it. That already held for a named lead; a DMR call no identity names, which can now lead, shows it too. No
     * follow detection is added on the notification side (tracked as a follow-up).
     */
    int64_t vc_freq_hz;
    int64_t cc_freq_hz;     /**< Control channel; 0 when none is known. */
    int64_t center_freq_hz; /**< Tuner centre; 0 unless the input is a radio, and while MBE files play. */
    uint8_t radio_input;    /**< Non-zero for RTL-family input only; 0 while MBE files play. */
    /**
     * Non-zero while DSD-neo can tune the radio feeding it (dsd_app_input_radio_can_tune(), issue #743): a live
     * RTL-SDR, rtl_tcp, SoapySDR or Airspy input. 0 on an I/Q replay or I/Q stream (radio input with fixed tuning), on
     * audio input and while MBE files play. Only @c radio_input set with this clear means the tuner commands are refused:
     * audio input still tunes a rigctl peer. Published through the status JSON only; the v4 record does not carry it.
     */
    uint8_t tunable;
    uint8_t trunking;    /**< opts->trunk_enable; 0 while MBE files play. */
    uint8_t trunk_tuned; /**< opts->trunk_is_tuned; 0 while MBE files play. */
    dsd_app_slot_call slots[DSD_CALL_STATE_SLOT_COUNT];
    /**
     * @brief Index into @c slots of the call that should headline, or -1 for none.
     *
     * Carried rather than left to the reader: the notification has room for one call and
     * so does the Qt hero panel, and a reader deciding for itself is how the two came to
     * name different units at the same instant. See dsd_app_lead_slot().
     */
    int8_t lead_slot;
    /**
     * @brief The audible-audio stamp: when the decoder last emitted audio the app plays, in real-time monotonic
     * milliseconds, or 0 for none (see <dsd-neo/core/audio_activity.h>). The value is its own identity, so a reader
     * that sees it change knows new audio was heard.
     *
     * Not stored by the publishers: dsd_app_notification_publish_state() and dsd_app_notification_publish_opts() never
     * write it, and the published snapshot they fill leaves it 0. dsd_app_notification_get() reads it on every call,
     * whether anything has been published or not, together with @c audible_age_ms from one dsd_audio_activity_read(),
     * so the two always describe the same stamp; dsd_app_notification_encode() writes both into the record it encodes.
     * It stays 0 unless dsd_app_notification_encode() has armed the stamp.
     */
    uint64_t audible_stamp;
    /** Milliseconds since @c audible_stamp; -1 when there is none or it is older than DSD_AUDIO_ACTIVITY_MAX_AGE_MS. */
    int32_t audible_age_ms;
} dsd_app_notification_status;

/**
 * @brief Publish the state-derived half. Called on the decode thread.
 *
 * A no-op until something has called dsd_app_notification_get() at least once. Deriving
 * the record is not free -- the voice-channel chain copies the recent-activity snapshot
 * under the canonical call-state lock -- and these publishers hang off the telemetry
 * hook, which fires at protocol frame rate on the decode thread of every frontend. The
 * record's readers are the Android service and, while a client is connected, the JSON
 * API feed, so a run with no reader pays one atomic load.
 */
void dsd_app_notification_publish_state(const dsd_state* state);

/** @brief Publish the options-derived half. Called on the decode thread. Same gate. */
void dsd_app_notification_publish_opts(const dsd_opts* opts);

/**
 * @brief Copy the latest status out.
 *
 * Safe from any thread, and from any number of them concurrently -- unlike the snapshot
 * accessors. Zeroes @p out when nothing has been published yet, except for @c lead_slot,
 * which is left at its -1 "no slot" sentinel rather than at a zero that names slot 0, and
 * the audible-audio pair, which every call reads afresh (0 and -1 when there is none).
 *
 * Also arms the publishers, which stay dormant until a reader has asked once. The first
 * call therefore reports nothing on a session that is already decoding; the next one, a
 * poll interval later, has a record. It does not arm the audible-audio stamp; only
 * dsd_app_notification_encode() does.
 *
 * @return 1 when @p out holds a published status, 0 otherwise.
 */
int dsd_app_notification_get(dsd_app_notification_status* out);

/**
 * @brief dsd_app_notification_get() at decode-clock time @p now_m: the one get() reads with dsd_decode_now_mono_s().
 *
 * A record is published only when the decoder runs, so a stalled input would leave a line in it that the slot view
 * would no longer show. Before copying, each cached line past its deadline at @p now_m reads idle, as a publish at
 * @p now_m would have it: an ended call at the end of its DSD_APP_CALL_LINE_ENDED_HOLD_S hold (gone at it), and a DMR
 * call no identity names once its last voice frame is more than DSD_CALL_ANONYMOUS_VOICE_FRESH_S old (gone strictly
 * after it), whatever the receiver follows. Decided limit: during an input stall on a followed voice channel, once the
 * last call goes a reader taking its frequency line from the lead (DecoderService.kt) reads the control channel though
 * the receiver is still on the voice channel, as it does after a publish during DMR hangtime. The next state
 * publication applies the view's own rules again. When a line goes, the lead is chosen again and the revision advances
 * once. The record keeps the change, so every later reader sees the same record, and an earlier @p now_m restores
 * nothing. Each copy's active lines carry their elapsed time up to @p now_m (never back from the record's).
 *
 * get() reads the decode clock under the record's lock, so its copy is the record as it stands at that reading.
 */
int dsd_app_notification_get_at(dsd_app_notification_status* out, double now_m);

/**
 * @brief dsd_app_notification_get(), also reporting in @p now_m the decode-clock reading the copy was taken at.
 *
 * The reading is taken under the record's lock, so no other reader can have expired the record at a later instant
 * before the copy: a caller that derives other records from the live state in the same update (the API feed) builds
 * them at @p now_m and gets records that agree with this copy at one instant. 0 with a NULL argument.
 */
int dsd_app_notification_get_sampled(dsd_app_notification_status* out, double* now_m);

/**
 * @brief Forget everything published, so the next get() reports nothing again.
 *
 * The published record is a module static and outlives the session that filled it. The
 * Android service starts its status poll before the engine reaches
 * dsd_app_frontend_runtime_start(), so without this a second session's first poll would
 * render the previous session's last call for as long as a poll interval.
 *
 * Clears the audible-audio stamp too (dsd_audio_activity_reset()), for the same reason;
 * it stays armed.
 *
 * Called from dsd_app_frontend_runtime_stop(). Safe from any thread.
 */
void dsd_app_notification_reset(void);

enum {
    /**
     * @brief Comfortably larger than any record the encoder produces.
     *
     * The worst case is less than 1800 bytes: the fixed header, its audible stamp up to
     * 20 digits, plus two slots each carrying a full-length @c name and @c tg_label
     * (@ref DSD_APP_CALL_NAME_SIZE), @c tg_text, @c src_text and @c protocol_label alongside
     * their numeric fields. Rounded well past that, because a record that outgrows this buffer is not
     * truncated -- it is dropped, and the notification would silently stop updating.
     */
    DSD_APP_NOTIFICATION_RECORD_SIZE = 2048,
};

/**
 * @brief Encode the latest status as one versioned, tab-separated record.
 *
 * Version "v4", 39 fields: an 11-field header -- version, protocol, radio_input, trunking,
 * trunk_tuned, cc_freq_hz, vc_freq_hz, center_freq_hz, lead_slot, audible_stamp (unsigned
 * decimal), audible_age_ms (signed decimal, -1 for none) -- then 14 fields per slot:
 * state, name, tg_text, src_text, tg_id, enc, algid, kid, elapsed_ms, emergency, priority,
 * kind (dsd_call_kind), tg_label, protocol_label. On an encrypted line algid and kid are what
 * a display may show (issues #995, #1063): algid the shown algorithm (dsd_app_slot_call::alg_known,
 * @c shown_alg: the one the message naming the key ID named, else the algorithm in use), 0 where
 * none is; kid the key ID the call's own messages named (@c shown_kid), a named 0 included, or
 * -1 where none did. Every other line carries algid 0 and kid 0. The record's raw
 * @c algid / @c kid stay for the API.
 * android/.../DecoderStatus.kt reads it; change both together, version included.
 *
 * One record per call so a reader cannot tear its view across fields. Text fields have
 * control characters replaced with spaces: they arrive from CSV imports and off the air,
 * and an embedded tab would invent a field and desynchronise everything after it.
 *
 * Arms the audible-audio stamp (dsd_audio_activity_arm()) whenever it is given a buffer,
 * even before anything has been published. Its one caller is the Android JNI accessor
 * nativeNotificationStatus(), from the decoder service's status poll and ScreenSupport's
 * synchronous samples, which makes it the stamp's one reader: desktop, CLI and API-only
 * sessions never turn the stamp on.
 *
 * @return Characters written excluding the NUL, or 0 when nothing is published, @p out is
 *         NULL, or @p out_size cannot hold the whole record. Never truncates -- a partial
 *         record is one a reader would happily parse as a shorter one.
 */
size_t dsd_app_notification_encode(char* out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_NOTIFICATION_STATUS_H_ */
