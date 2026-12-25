// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
* dsd_events.c
* DSD-FME event history init, watchdog, push, and related functions
*
*
* LWVMOBILE
* 2025-05 DSD-FME Florida Man Edition
*-----------------------------------------------------------------------------*/

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/analog_mode.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/heard_talkgroup.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/received_identity_site.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/protocol/edacs/edacs_afs.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../audio/dsd_audio_gate_internal.h"
#include "../file/staged_text_internal.h"
#include "../file/wav_journal.h"
#include "call_state_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/core/sync_patterns.h"
#include "dsd-neo/runtime/call_alert.h"
#include "dsd_event_staging.h"

/* A row stays comparable byte for byte (watchdog_event_commit_candidate()): its position has no padding. */
_Static_assert(sizeof(dsd_event_pos) == 64U, "dsd_event_pos must stay free of padding");
_Static_assert(sizeof(dsd_event_rx_scope) == 40U, "dsd_event_rx_scope must stay free of padding");

enum {
    DSD_EVENT_SUBTYPE_DMR_DATA_BURST = 6,
    DSD_EVENT_SUBTYPE_EXPLICIT_DATA = INT8_MAX,
};

// Safe bounded copy helper that tolerates potential overlap
static inline void
copy_str_field(char* dst, const char* src, size_t cap) {
    if (dst == NULL || src == NULL || cap == 0) {
        return;
    }
    size_t n = strnlen(src, cap - 1);
    DSD_MEMMOVE(dst, src, n);
    dst[n] = '\0';
}

//init each event history struct passed into here
void
init_event_history(Event_History_I* event_struct, uint8_t start, uint8_t stop) {
    if (event_struct == NULL || start >= stop) {
        return;
    }

    for (uint8_t i = start; i < stop; i++) {
        event_struct->Event_History_Items[i].write = 0;
        event_struct->Event_History_Items[i].color_pair = 4;
        event_struct->Event_History_Items[i].severity = DSD_EVENT_SEVERITY_UNKNOWN;
        event_struct->Event_History_Items[i].category = DSD_EVENT_CATEGORY_UNKNOWN;
        event_struct->Event_History_Items[i].crc_invalid = 0U;
        event_struct->Event_History_Items[i].systype = -1;
        event_struct->Event_History_Items[i].subtype = -1;
        event_struct->Event_History_Items[i].sys_id1 = 0;
        event_struct->Event_History_Items[i].sys_id2 = 0;
        event_struct->Event_History_Items[i].sys_id3 = 0;
        event_struct->Event_History_Items[i].sys_id4 = 0;
        event_struct->Event_History_Items[i].sys_id5 = 0;
        /* No site received: zero bytes, family NONE. */
        DSD_MEMSET(&event_struct->Event_History_Items[i].site_id, 0,
                   sizeof(event_struct->Event_History_Items[i].site_id));
        event_struct->Event_History_Items[i].gi = 0;
        event_struct->Event_History_Items[i].emergency = 0;
        event_struct->Event_History_Items[i].priority = 0;
        event_struct->Event_History_Items[i].enc = 0;
        event_struct->Event_History_Items[i].enc_alg = 0;
        event_struct->Event_History_Items[i].enc_key = 0;
        event_struct->Event_History_Items[i].mi = 0;
        event_struct->Event_History_Items[i].svc = 0;
        event_struct->Event_History_Items[i].source_id = 0;
        event_struct->Event_History_Items[i].target_id = 0;
        event_struct->Event_History_Items[i].policy_target_id = 0;
        event_struct->Event_History_Items[i].src_str[0] = '\0';
        event_struct->Event_History_Items[i].src_home[0] = '\0';
        event_struct->Event_History_Items[i].src_home_key = 0U;
        event_struct->Event_History_Items[i].src_home_withdrawn = 0U;
        event_struct->Event_History_Items[i].tgt_str[0] = '\0';
        event_struct->Event_History_Items[i].t_name[0] = '\0';
        event_struct->Event_History_Items[i].s_name[0] = '\0';
        event_struct->Event_History_Items[i].t_mode[0] = '\0';
        event_struct->Event_History_Items[i].s_mode[0] = '\0';
        event_struct->Event_History_Items[i].channel_label[0] = '\0';
        event_struct->Event_History_Items[i].service_label[0] = '\0';
        DSD_MEMSET(&event_struct->Event_History_Items[i].receive_identity, 0,
                   sizeof(event_struct->Event_History_Items[i].receive_identity));
        /* No identity is kind "none", never kind 0 (slot), for every reader of a row no reception named. */
        event_struct->Event_History_Items[i].receive_identity.kind = (uint8_t)DSD_RECEIVE_NONE;
        event_struct->Event_History_Items[i].channel_label_resolved = 0;
        /* Never judged: exports as before (issue #773 D7). */
        event_struct->Event_History_Items[i].stream_blocked = 0U;
        event_struct->Event_History_Items[i].fallback_blocked = 0U;
        event_struct->Event_History_Items[i].source_zero_checked = 0U;
        event_struct->Event_History_Items[i].replay = 0U;
        event_struct->Event_History_Items[i].operator_tuned = 0;
        event_struct->Event_History_Items[i].scan_member = 0;
        event_struct->Event_History_Items[i].tuning_moved = 0U;
        event_struct->Event_History_Items[i].scan_list_row = 0U;
        event_struct->Event_History_Items[i].scan_list_rev = 0U;
        /* No verified talkgroup proof, and not known to be live input (issue #903). */
        event_struct->Event_History_Items[i].heard_variant = (uint8_t)DSD_HEARD_TG_NONE;
        event_struct->Event_History_Items[i].heard_id = 0U;
        event_struct->Event_History_Items[i].live_input = 0U;
        event_struct->Event_History_Items[i].channel = 0;
        event_struct->Event_History_Items[i].call_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
        event_struct->Event_History_Items[i].analog_mode = (uint8_t)DSD_ANALOG_MODE_UNKNOWN;
        event_struct->Event_History_Items[i].freq_hz = 0;
        event_struct->Event_History_Items[i].access_code_kind = (uint8_t)DSD_ACCESS_CODE_NONE;
        event_struct->Event_History_Items[i].access_code = 0;
        event_struct->Event_History_Items[i].event_time = 0;
        event_struct->Event_History_Items[i].event_start_time = 0;

        DSD_MEMSET(event_struct->Event_History_Items[i].pdu, 0, sizeof(event_struct->Event_History_Items[0].pdu));
        event_struct->Event_History_Items[i].sysid_string[0] = '\0';
        event_struct->Event_History_Items[i].alias[0] = '\0';
        event_struct->Event_History_Items[i].gps_s[0] = '\0';
        event_struct->Event_History_Items[i].text_message[0] = '\0';
        event_struct->Event_History_Items[i].event_string[0] = '\0';
        event_struct->Event_History_Items[i].internal_str[0] = '\0';
        DSD_MEMSET(&event_struct->Event_History_Items[i].pos, 0, sizeof(event_struct->Event_History_Items[i].pos));
        DSD_MEMSET(&event_struct->Event_History_Items[i].rx_scope, 0,
                   sizeof(event_struct->Event_History_Items[i].rx_scope));
    }
    if (stop > 1U) {
        // The reset reached committed rows, not just the staged one.
        event_struct->commit_rev++;
    }
    dsd_event_history_mark_dirty(event_struct);
}

// The row's verified talkgroup proof and live-input stamp (issue #903), copied whole as a row moves.
static void
watchdog_event_copy_proof(Event_History* dst, const Event_History* src) {
    dst->heard_variant = src->heard_variant;
    dst->heard_id = src->heard_id;
    dst->live_input = src->live_input;
}

// Who held the tuner and the -Y scan-list row the row's call was heard on (issue #671, #903), copied whole as a row
// moves.
static void
watchdog_event_copy_tuner_stamps(Event_History* dst, const Event_History* src) {
    dst->operator_tuned = src->operator_tuned;
    dst->scan_member = src->scan_member;
    dst->tuning_moved = src->tuning_moved;
    dst->scan_list_row = src->scan_list_row;
    dst->scan_list_rev = src->scan_list_rev;
}

/* One history row moved down a place by push_event_history(): every field of @p src into @p dst, the strings
   through copy_str_field(). */
static void
event_history_copy_row(Event_History* dst, const Event_History* src) {
    dst->write = src->write;
    dst->color_pair = src->color_pair;
    dst->severity = src->severity;
    dst->category = src->category;
    dst->crc_invalid = src->crc_invalid;
    copy_str_field(dst->service_label, src->service_label, sizeof dst->service_label);
    dst->receive_identity = src->receive_identity;
    dst->systype = src->systype;
    dst->subtype = src->subtype;
    dst->sys_id1 = src->sys_id1;
    dst->sys_id2 = src->sys_id2;
    dst->sys_id3 = src->sys_id3;
    dst->sys_id4 = src->sys_id4;
    dst->sys_id5 = src->sys_id5;
    DSD_MEMCPY(&dst->site_id, &src->site_id, sizeof(dst->site_id));
    dst->gi = src->gi;
    dst->emergency = src->emergency;
    dst->priority = src->priority;
    dst->enc = src->enc;
    dst->enc_alg = src->enc_alg;
    dst->enc_key = src->enc_key;
    dst->mi = src->mi;
    dst->svc = src->svc;
    dst->source_id = src->source_id;
    dst->target_id = src->target_id;
    dst->policy_target_id = src->policy_target_id;
    copy_str_field(dst->src_str, src->src_str, sizeof dst->src_str);
    copy_str_field(dst->src_home, src->src_home, sizeof dst->src_home);
    dst->src_home_key = src->src_home_key;
    dst->src_home_withdrawn = src->src_home_withdrawn;
    copy_str_field(dst->tgt_str, src->tgt_str, sizeof dst->tgt_str);
    copy_str_field(dst->t_name, src->t_name, sizeof dst->t_name);
    copy_str_field(dst->s_name, src->s_name, sizeof dst->s_name);
    copy_str_field(dst->t_mode, src->t_mode, sizeof dst->t_mode);
    copy_str_field(dst->s_mode, src->s_mode, sizeof dst->s_mode);
    copy_str_field(dst->channel_label, src->channel_label, sizeof dst->channel_label);
    dst->channel_label_resolved = src->channel_label_resolved;
    dst->stream_blocked = src->stream_blocked;
    dst->fallback_blocked = src->fallback_blocked;
    dst->source_zero_checked = src->source_zero_checked;
    dst->replay = src->replay;
    watchdog_event_copy_tuner_stamps(dst, src);
    watchdog_event_copy_proof(dst, src);
    dst->channel = src->channel;
    dst->call_channel_kind = src->call_channel_kind;
    dst->analog_mode = src->analog_mode;
    dst->freq_hz = src->freq_hz;
    dst->access_code_kind = src->access_code_kind;
    dst->access_code = src->access_code;
    dst->event_time = src->event_time;
    dst->event_start_time = src->event_start_time;

    DSD_MEMCPY(dst->pdu, src->pdu, sizeof(dst->pdu));
    copy_str_field(dst->sysid_string, src->sysid_string, sizeof dst->sysid_string);
    copy_str_field(dst->alias, src->alias, sizeof dst->alias);
    copy_str_field(dst->gps_s, src->gps_s, sizeof dst->gps_s);
    copy_str_field(dst->text_message, src->text_message, sizeof dst->text_message);
    copy_str_field(dst->event_string, src->event_string, sizeof dst->event_string);
    copy_str_field(dst->internal_str, src->internal_str, sizeof dst->internal_str);
    dst->pos = src->pos;
    dst->rx_scope = src->rx_scope;
}

void
push_event_history(Event_History_I* event_struct) {
    if (event_struct == NULL) {
        return;
    }

    //Fixed, had it going in the wrong direction first time
    for (uint8_t i = DSD_EVENT_HISTORY_LEN - 1; i >= 1; i--) {
        event_history_copy_row(&event_struct->Event_History_Items[i], &event_struct->Event_History_Items[i - 1]);
    }
    event_struct->push_seq++;
    event_struct->commit_rev++;
    dsd_event_history_mark_dirty(event_struct);
}

// Optional per-row detail written as its own event-log line. Tracked across a merge so a
// continuation can report exactly what the reacquired segment contributed.
typedef struct {
    uint8_t alias;
    uint8_t gps;
    uint8_t text_message;
    uint8_t internal;
} watchdog_event_merge_added;

static int
watchdog_event_char_is_digit(char c) {
    return c >= '0' && c <= '9';
}

// Width of the "YYYY-MM-DD HH:MM:SS" prefix every builder emits, without the space that follows it.
enum { k_watchdog_event_stamp_len = 19 };

// Parse the "YYYY-MM-DD HH:MM:SS" prefix at the head of `s` (at most `cap` readable bytes) into
// datestr (11 bytes) and timestr (9 bytes). Returns non-zero when the prefix is present and
// well-formed. Every builder emits it, so this is the one place its shape is known: the log
// writer and the merge re-render both recover a row's stamp through it.
static int
watchdog_event_parse_datetime_prefix(const char* s, size_t cap, char* datestr, char* timestr) {
    // Separators at offsets 4, 7, 10, 13, 16; digits everywhere else.
    static const char k_separators[k_watchdog_event_stamp_len] = {0,   0, 0, 0,   '-', 0, 0,   '-', 0, 0,
                                                                  ' ', 0, 0, ':', 0,   0, ':', 0,   0};
    if (s == NULL || strnlen(s, cap) < (size_t)k_watchdog_event_stamp_len) {
        return 0;
    }
    for (size_t i = 0; i < (size_t)k_watchdog_event_stamp_len; i++) {
        if (k_separators[i] != 0 ? s[i] != k_separators[i] : !watchdog_event_char_is_digit(s[i])) {
            return 0;
        }
    }
    DSD_SNPRINTF(datestr, 11U, "%s", s);
    DSD_SNPRINTF(timestr, 9U, "%s", s + 11);
    return 1;
}

static int watchdog_event_row_datetime(const Event_History* item, char* datestr, size_t datestr_size, char* timestr,
                                       size_t timestr_size);

/* An event-log entry rendered in memory before it is written, so an entry with its detail lines is one record. Like
   snprintf, len keeps counting past cap, so the caller learns the size an entry needs. */
typedef struct {
    char* buf;
    size_t cap;
    size_t len;
} watchdog_event_log_text;

static void
watchdog_event_log_put(watchdog_event_log_text* text, const char* s) {
    const size_t n = strlen(s);
    if (text->len < text->cap) {
        const size_t room = text->cap - text->len;
        DSD_MEMCPY(text->buf + text->len, s, n < room ? n : room);
    }
    text->len += n;
}

static void
watchdog_event_write_log_detail(watchdog_event_log_text* text, const char* stamp, const char* label, const char* value,
                                uint8_t wanted, uint8_t crc_invalid) {
    if (wanted == 0U) {
        return;
    }
    // Unstamped, the line keeps its leading space so it still reads as a continuation.
    watchdog_event_log_put(text, stamp);
    watchdog_event_log_put(text, " ");
    watchdog_event_log_put(text, dsd_crc_marker(crc_invalid));
    watchdog_event_log_put(text, label);
    watchdog_event_log_put(text, value);
    watchdog_event_log_put(text, " \n");
}

// Which detail lines this entry writes: the caller's selection, else every non-empty field.
static watchdog_event_merge_added
watchdog_event_log_details_wanted(const Event_History* row, const watchdog_event_merge_added* selection) {
    if (selection != NULL) {
        return *selection;
    }
    watchdog_event_merge_added wanted;
    wanted.alias = row->alias[0] != '\0' ? 1U : 0U;
    wanted.gps = row->gps_s[0] != '\0' ? 1U : 0U;
    wanted.text_message = row->text_message[0] != '\0' ? 1U : 0U;
    wanted.internal = row->internal_str[0] != '\0' ? 1U : 0U;
    return wanted;
}

// The stamp every line of the entry carries. Returns 2 when it came from the rendered line, 1
// when it came from the row, 0 when neither offers one (stamp is then empty).
static int
watchdog_event_log_entry_stamp(const char* event_string, const Event_History* row, char* stamp, size_t stamp_size) {
    char datestr[11];
    char timestr[9];
    stamp[0] = '\0';
    if (event_string != NULL
        && watchdog_event_parse_datetime_prefix(event_string, strlen(event_string), datestr, timestr)) {
        DSD_SNPRINTF(stamp, stamp_size, "%s %s", datestr, timestr);
        return 2;
    }
    if (watchdog_event_row_datetime(row, datestr, sizeof datestr, timestr, sizeof timestr)) {
        DSD_SNPRINTF(stamp, stamp_size, "%s %s", datestr, timestr);
        return 1;
    }
    return 0;
}

/* The slot a row's log line names: the over-the-air slot its received identity proved, else the decoder lane @p slot
   (0/1). They differ only on the single-slot DMR decoder, which carries both slots on lane 0 (issue #637). */
static int
watchdog_event_log_slot_number(const Event_History* row, uint8_t slot) {
    if (row != NULL && (row->receive_identity.slot == 1U || row->receive_identity.slot == 2U)) {
        return row->receive_identity.slot;
    }
    return slot + 1;
}

static void
watchdog_event_write_log_rendered_line(watchdog_event_log_text* text, const char* stamp, int stamped_from_line,
                                       const char* prefix, const char* event_string, int slot_number, uint8_t swrite) {
    if (stamped_from_line && prefix != NULL) {
        // The marker follows the stamp so the continuation line filters and sorts with the row
        // it extends.
        const char* rest = event_string + k_watchdog_event_stamp_len;
        if (*rest == ' ') {
            rest++;
        }
        watchdog_event_log_put(text, stamp);
        watchdog_event_log_put(text, " ");
        watchdog_event_log_put(text, prefix);
        watchdog_event_log_put(text, rest);
    } else if (prefix != NULL) {
        watchdog_event_log_put(text, " ");
        watchdog_event_log_put(text, prefix);
        watchdog_event_log_put(text, event_string);
    } else {
        watchdog_event_log_put(text, event_string);
    }
    watchdog_event_log_put(text, " ");
    if (swrite == 1) {
        char slot_text[32];
        DSD_SNPRINTF(slot_text, sizeof slot_text, "Slot %d; ", slot_number);
        watchdog_event_log_put(text, slot_text);
    }
    watchdog_event_log_put(text, "\n");
}

static void
watchdog_event_render_log_entry(watchdog_event_log_text* text, uint8_t slot, uint8_t swrite, const char* prefix,
                                const char* event_string, const Event_History* row,
                                const watchdog_event_merge_added* selection) {
    char stamp[k_watchdog_event_stamp_len + 1];
    const int stamp_source = watchdog_event_log_entry_stamp(event_string, row, stamp, sizeof stamp);
    const watchdog_event_merge_added wanted = watchdog_event_log_details_wanted(row, selection);

    if (event_string != NULL) {
        watchdog_event_write_log_rendered_line(text, stamp, stamp_source == 2, prefix, event_string,
                                               watchdog_event_log_slot_number(row, slot), swrite);
    }
    watchdog_event_write_log_detail(text, stamp, "Text: ", row->text_message, wanted.text_message, row->crc_invalid);
    watchdog_event_write_log_detail(text, stamp, "Talker Alias: ", row->alias, wanted.alias, row->crc_invalid);
    watchdog_event_write_log_detail(text, stamp, dsd_event_gps_detail_label(row->gps_s), row->gps_s, wanted.gps,
                                    row->crc_invalid);
    watchdog_event_write_log_detail(text, stamp, "DSD-neo: ", row->internal_str, wanted.internal, row->crc_invalid);
}

/* The event log destinations this session found it cannot open (issue #1023): each is said once a session, so a run
   that logs hundreds of events to a folder that is a file says it once, however many destinations it moves between.
   The list grows as destinations fail and is freed when a session starts. A short lock, since a write can come from
   another thread than the one that starts the session. */
typedef struct {
    char* path;
    int pending; /* found while a call-state lock was held, not said yet */
} event_log_failed_destination;

static event_log_failed_destination* s_event_log_failed;
static size_t s_event_log_failed_count;
static size_t s_event_log_failed_cap;
static atomic_int s_event_log_said_lock;
/* How many entries are pending: read without the lock on every release of a call-state lock below. */
static atomic_int s_event_log_pending;

#if defined(_MSC_VER)
#define DSD_EVENTS_THREAD_LOCAL __declspec(thread)
#else
#define DSD_EVENTS_THREAD_LOCAL _Thread_local
#endif

/* How many call-state locks this file holds on this thread: its event-history transactions and its direct locks of the
   call-state mutex. The event log is written inside them, and a log tap may read call state, which takes the same
   mutex: an open failure found while one is held is said once the last one is released. */
static DSD_EVENTS_THREAD_LOCAL unsigned s_call_locks_held;

static void
event_log_said_lock(void) {
    while (atomic_exchange(&s_event_log_said_lock, 1) != 0) {
        dsd_thread_yield();
    }
}

static void
event_log_said_unlock(void) {
    atomic_store(&s_event_log_said_lock, 0);
}

static void
event_log_say_open_failure(const char* path) {
    LOG_ERROR("Error - could not open event log file %s; events are not saved to it\n", path);
}

void
dsd_event_log_session_reset(void) {
    event_log_said_lock();
    for (size_t i = 0U; i < s_event_log_failed_count; i++) {
        free(s_event_log_failed[i].path);
    }
    free(s_event_log_failed);
    s_event_log_failed = NULL;
    s_event_log_failed_count = 0U;
    s_event_log_failed_cap = 0U;
    atomic_store(&s_event_log_pending, 0);
    event_log_said_unlock();
}

/* Adds @p path to the session's list, pending when @p pending. Returns 0, or -1 when it cannot be remembered (out of
   memory). The said lock is held. */
static int
event_log_failed_add_locked(const char* path, int pending) {
    if (s_event_log_failed_count == s_event_log_failed_cap) {
        const size_t cap = s_event_log_failed_cap == 0U ? 8U : s_event_log_failed_cap * 2U;
        event_log_failed_destination* grown =
            (event_log_failed_destination*)realloc(s_event_log_failed, cap * sizeof *grown);
        if (grown == NULL) {
            return -1;
        }
        s_event_log_failed = grown;
        s_event_log_failed_cap = cap;
    }
    const size_t len = strlen(path);
    char* copy = (char*)malloc(len + 1U);
    if (copy == NULL) {
        return -1;
    }
    DSD_MEMCPY(copy, path, len + 1U);
    s_event_log_failed[s_event_log_failed_count].path = copy;
    s_event_log_failed[s_event_log_failed_count].pending = pending;
    s_event_log_failed_count++;
    if (pending) {
        atomic_fetch_add(&s_event_log_pending, 1);
    }
    return 0;
}

/* An event log that cannot open drops the record, as it always has, and now says so once for @p path this session. The
   line goes to the log only: it never becomes an event, so it cannot re-enter this writer. Said at once when this
   thread holds no call-state lock, else when it releases the last one (event_log_report_pending()). A path that cannot
   be remembered is said at once if it can be, and found again by the next write. */
static void
event_log_report_open_failure(const char* path) {
    const int locked = s_call_locks_held > 0U;
    event_log_said_lock();
    for (size_t i = 0U; i < s_event_log_failed_count; i++) {
        if (strcmp(s_event_log_failed[i].path, path) == 0) {
            event_log_said_unlock();
            return;
        }
    }
    (void)event_log_failed_add_locked(path, locked);
    event_log_said_unlock();
    if (!locked) {
        event_log_say_open_failure(path);
    }
}

/* Says the failures found while a call-state lock was held, one at a time, each outside the said lock. */
static void
event_log_report_pending(void) {
    while (atomic_load(&s_event_log_pending) > 0) {
        char path[sizeof(((dsd_opts*)0)->event_out_file)];
        int found = 0;
        event_log_said_lock();
        for (size_t i = 0U; i < s_event_log_failed_count; i++) {
            if (s_event_log_failed[i].pending) {
                s_event_log_failed[i].pending = 0;
                atomic_fetch_sub(&s_event_log_pending, 1);
                DSD_SNPRINTF(path, sizeof path, "%s", s_event_log_failed[i].path);
                found = 1;
                break;
            }
        }
        event_log_said_unlock();
        if (!found) {
            return;
        }
        event_log_say_open_failure(path);
    }
}

/* This file's call-state locks: counted, and the last release says what was found while they were held. */
static void
events_call_lock_released(void) {
    if (s_call_locks_held == 0U) {
        return;
    }
    s_call_locks_held--;
    if (s_call_locks_held == 0U) {
        event_log_report_pending();
    }
}

static void
events_transaction_begin(dsd_state* state, dsd_event_history_transaction* transaction) {
    s_call_locks_held++;
    dsd_event_history_transaction_begin(state, transaction);
}

static void
events_transaction_end(dsd_event_history_transaction* transaction) {
    dsd_event_history_transaction_end(transaction);
    events_call_lock_released();
}

static void
events_ext_lock(const dsd_call_state_ext* ext) {
    s_call_locks_held++;
    dsd_call_state_ext_lock(ext);
}

static void
events_ext_unlock(const dsd_call_state_ext* ext) {
    dsd_call_state_ext_unlock(ext);
    events_call_lock_released();
}

void
dsd_event_log_write_record(const dsd_opts* opts, const char* record, size_t len) {
    if (opts == NULL || record == NULL || opts->event_out_file[0] == '\0') {
        return;
    }
    FILE* event_log_file = dsd_fopen_private(opts->event_out_file, "a");
    if (event_log_file == NULL) {
        event_log_report_open_failure(opts->event_out_file);
        return;
    }
    (void)fwrite(record, 1, len, event_log_file);
    (void)fflush(event_log_file);
    (void)fclose(event_log_file);
}

/* Hands one finished entry to the staging queue while it holds the logs, else writes it. */
static void
watchdog_event_log_emit(const dsd_opts* opts, const char* record, size_t len) {
    if (dsd_staged_text_is_staging()) {
        dsd_staged_text_append(DSD_STAGED_TEXT_EVENT_LOG, record, len);
        return;
    }
    dsd_event_log_write_record(opts, record, len);
}

/* A line in the shape of a notice's rendered line: the decode clock's stamp, the text, a space. */
void
dsd_event_log_write_notice(const dsd_opts* opts, const char* text) {
    if (opts == NULL || text == NULL || opts->event_out_file[0] == '\0') {
        return;
    }
    time_t now = dsd_decode_time();
    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    char line[512];
    DSD_SNPRINTF(line, sizeof line, "%s %s %s \n", datestr, timestr, text);
    watchdog_event_log_emit(opts, line, strlen(line));
}

// One event-log entry: the rendered line, then whichever optional detail lines apply. A row's
// first commit and a reacquired segment's continuation are the same entry shape, so they share
// one writer and the log format keeps a single source of truth.
//
// Every line the writer emits starts with the row's "YYYY-MM-DD HH:MM:SS " stamp, so the log stays
// line-oriented: a date filter, a sort, or an awk field split treats a text message or a talker
// alias exactly like the event it belongs to (#469). The stamp is the one on the rendered line when
// there is one -- the detail lines describe that line, so they carry its clock rather than a fresh
// read -- and otherwise the row's own, recovered the way a merge re-render recovers it. A row with
// no recoverable stamp writes its lines unstamped rather than inventing a time.
//
// `event_string` NULL suppresses the rendered line, for a continuation that only has new detail
// to report. `prefix` marks the entry as a continuation and sits between the stamp and the rest of
// the rendered line. `selection` limits the detail lines to what the caller just learned; NULL
// writes every non-empty one.
//
// The entry is rendered whole first and written as one record, so the staging queue keeps or drops it
// with its detail lines. Every field fits the stack buffer; a longer caller string takes the heap.
static void
watchdog_event_write_log_entry(const dsd_opts* opts, uint8_t slot, uint8_t swrite, const char* prefix,
                               const char* event_string, const Event_History* row,
                               const watchdog_event_merge_added* selection) {
    if (opts->event_out_file[0] == '\0') {
        return;
    }
    char local[12288];
    watchdog_event_log_text text = {local, sizeof local, 0};
    watchdog_event_render_log_entry(&text, slot, swrite, prefix, event_string, row, selection);
    if (text.len <= sizeof local) {
        watchdog_event_log_emit(opts, local, text.len);
        return;
    }
    char* heap = (char*)malloc(text.len);
    if (heap == NULL) {
        dsd_staged_text_note_lost(DSD_STAGED_TEXT_EVENT_LOG);
        return;
    }
    text.buf = heap;
    text.cap = text.len;
    text.len = 0;
    watchdog_event_render_log_entry(&text, slot, swrite, prefix, event_string, row, selection);
    watchdog_event_log_emit(opts, heap, text.len);
    free(heap);
}

void
write_event_to_log_file(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t swrite,
                        const char* event_string) //pass completed event string here that is in the struct
{
    // The rendered line comes from the caller while the optional detail lines come from the
    // slot's staged row. The two are usually the same row and occasionally are not; preserved as
    // it stands rather than unified, since callers rely on passing a line for an already-pushed
    // row.
    watchdog_event_write_log_entry(opts, slot, swrite, NULL, event_string,
                                   &state->event_history_s[slot].Event_History_Items[0], NULL);
}

static uint8_t
watchdog_event_should_write_slot(const dsd_state* state) {
    return dsd_event_systype_has_slots(state->lastsynctype);
}

// Decoded per-transmission detail beyond identity: an alias, a position, a text message, or a
// notice. One list, shared by watchdog_event_item_has_content() and the identity-less drop check
// below -- a second private copy of these fields would let a future field pass one check and
// fail the other, and a row whose only content is that field would then be staged but silently
// dropped.
static int
watchdog_event_row_has_decoded_detail(const Event_History* item) {
    return item->alias[0] != '\0' || item->gps_s[0] != '\0' || item->text_message[0] != '\0'
           || item->internal_str[0] != '\0';
}

static int
watchdog_event_item_has_content(const Event_History* item) {
    if (item == NULL) {
        return 0;
    }
    return item->event_string[0] != '\0' || watchdog_event_row_has_decoded_detail(item);
}

// Crypto knowledge is decoded detail: a row whose epoch only ever learned "encrypted, this
// alg, this key" still records that an encrypted transmission occurred.
static int
watchdog_event_row_records_crypto(const Event_History* item) {
    return item->enc != 0U || item->enc_alg != 0U || item->enc_key != 0U || item->mi != 0U;
}

// Numeric or textual call identity carried by the row itself. System identifiers alone (a color
// code, a NAC) do not name a call, matching dsd_call_state_snapshot_has_identity(). This is a
// rescue check only -- it can keep a row, never doom one: renderer-built rows copy these fields
// from the canonical snapshot, whose named_call verdict is the authoritative gate, so a field
// this list misses costs nothing as long as the canonical helper counts it.
// Deliberately not extended with channel_label: the label says where the receiver was pointing,
// never who the call was. Counting it would rescue every stray-sync noise epoch a scanning
// receiver opens, which is exactly what the identity gate below exists to drop.
// Its twin is wav_close_allows_fallback() (dsd_file.c), which gives an early-closed recording the rdio-scanner fallback
// talkgroup only for a row this would keep (issue #888 D7): the two must agree on what names a call. One difference:
// an EDACS row's strings hold placeholders for unknown parties ("LID_UNK", "000_AFS_00_000" with standard addressing),
// which keep the row here, for history, while an early export counts an EDACS row's decoded IDs and grant only.
static int
watchdog_event_row_names_call(const Event_History* item) {
    return item->target_id != 0U || item->source_id != 0U || item->src_str[0] != '\0' || item->tgt_str[0] != '\0';
}

// A voice row that never learned who the call was: no numeric or textual call
// identity and no decoded detail. These render from the provisional epoch a
// stray voice sync opens before any header decodes, and a committed
// "TGT: 00000000; SRC: 00000000" row tells the operator nothing. Data and
// control rows are exempt: repeated LRRP, short data, and response notices are
// real traffic even when source-less.
static int
watchdog_event_voice_row_is_identityless(const Event_History* item) {
    if (item == NULL || item->category != DSD_EVENT_CATEGORY_VOICE) {
        return 0;
    }
    // A played ProVoice or YSF call that names no one is kept by its reader's word alone that a frame of it played
    // (watchdog_event_staged_epoch_vouches()), whatever its protocol does on air or its file says of encryption.
    if (item->replay != 0U) {
        return !watchdog_event_row_names_call(item);
    }
    // Protocols whose voice traffic never carries identity keep their all-zero rows; the
    // capability list lives in the canonical layer beside the identity notion it qualifies.
    if (dsd_call_state_protocol_voice_is_anonymous(item->systype)) {
        return 0;
    }
    if (watchdog_event_row_records_crypto(item) || watchdog_event_row_names_call(item)) {
        return 0;
    }
    return !watchdog_event_row_has_decoded_detail(item);
}

// The staged epoch's render-time verdicts vouch for a row the field checks above cannot: it
// named a call in ways the row strings never carry (route text), or it was a real transmission
// on the air even though nothing named it -- decoded voice media ran and a terminator ended it --
// or a played file's reader vouches for its voice (DSD_CALL_REPLAY_VOICE), a file having no end to show.
// The media-plus-terminator arm is what keeps audible traffic on systems where link control
// rarely verifies (a RAS DMR kerchunk whose embedded LC never reassembled) from vanishing
// without a row, a log line, or an end alert, while a stray-sync noise epoch -- media but no
// terminator, ended by sync loss or by the engine retuning away -- still drops.
static int
watchdog_event_staged_epoch_vouches(const dsd_call_event_render_env* env) {
    return env->named_call != 0U || (env->saw_media != 0U && env->ended_positively != 0U)
           || (env->replay & DSD_CALL_REPLAY_VOICE) != 0U;
}

static int
watchdog_event_is_dmr_data_sync(int systype) {
    return systype == DSD_SYNC_DMR_BS_DATA_POS || systype == DSD_SYNC_DMR_BS_DATA_NEG || systype == DSD_SYNC_DMR_MS_DATA
           || systype == DSD_SYNC_DMR_RC_DATA;
}

static int
watchdog_event_is_explicit_data_event(const Event_History* item) {
    return item != NULL && item->subtype == DSD_EVENT_SUBTYPE_EXPLICIT_DATA;
}

static int
watchdog_event_is_data_event(const Event_History* item) {
    return watchdog_event_is_explicit_data_event(item)
           || (item != NULL && watchdog_event_is_dmr_data_sync(item->systype)
               && item->subtype == DSD_EVENT_SUBTYPE_DMR_DATA_BURST);
}

/* Close slot @p slot's per-call file, publish it as @p owner's recording (exported as @p export_mode, a
   dsd_wav_export_mode), and open the next one. A slot whose last open failed (a full disk) opens again here, so the
   next call records when it can, and a failed open marks the slot for the next one (issue #708). */
static void
watchdog_event_rotate_slot_wav(dsd_opts* opts, const Event_History_I* event_struct, uint8_t slot, int export_mode,
                               const dsd_wav_owner* owner) {
    if (slot == 0 && (opts->wav_out_f != NULL || (opts->wav_out_reopen & 1))) {
        if (opts->wav_out_f != NULL) {
            opts->wav_out_f = close_and_rename_wav_file_ex(opts->wav_out_f, opts, opts->wav_out_file, opts->wav_out_dir,
                                                           event_struct, opts->wav_out_open_time, export_mode, owner);
        }
        opts->wav_out_f = open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, 8000, 0);
        opts->wav_out_open_time = dsd_decode_time();
        opts->wav_out_reopen = opts->wav_out_f != NULL ? (opts->wav_out_reopen & ~1) : (opts->wav_out_reopen | 1);
        return;
    }

    if (slot == 1 && (opts->wav_out_fR != NULL || (opts->wav_out_reopen & 2))) {
        if (opts->wav_out_fR != NULL) {
            opts->wav_out_fR =
                close_and_rename_wav_file_ex(opts->wav_out_fR, opts, opts->wav_out_fileR, opts->wav_out_dir,
                                             event_struct, opts->wav_out_open_timeR, export_mode, owner);
        }
        opts->wav_out_fR = open_wav_file(opts->wav_out_dir, opts->wav_out_fileR, sizeof opts->wav_out_fileR, 8000, 0);
        opts->wav_out_open_timeR = dsd_decode_time();
        opts->wav_out_reopen = opts->wav_out_fR != NULL ? (opts->wav_out_reopen & ~2) : (opts->wav_out_reopen | 2);
    }
}

static void
watchdog_event_rotate_wav_if_needed(dsd_opts* opts, const Event_History_I* event_struct, uint8_t slot, int export_mode,
                                    const dsd_wav_owner* owner) {
    if (opts->static_wav_file != 0) {
        return;
    }

    /* An NFM call's audio goes to its own recording (engine/analog_call.c), never to a slot file, so its end leaves the
       slot files alone: rotating them would close, discard and reopen an empty file per call (issue #668). */
    if (event_struct->Event_History_Items[0].systype == DSD_SYNC_ANALOG) {
        return;
    }
    watchdog_event_rotate_slot_wav(opts, event_struct, slot, export_mode, owner);
}

/* Under the call-state lock: whether slot @p slot's canonical call is active. */
static int
watchdog_event_slot_call_active_locked(const dsd_call_state_ext* ext, uint8_t slot) {
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    return call->epoch != 0U && call->phase == DSD_CALL_PHASE_ACTIVE;
}

void
dsd_event_flush_orphan_recordings(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->static_wav_file != 0) {
        return;
    }
    /* Under the call-state lock, which every commit holds while it rotates a slot. A running decoder flushes and commits
       on its own thread only (the P25 watchdog's ticks, whose control-channel returns flush, run there too), so the two
       never overlap in it; the lock keeps judging the file no call's and closing it one step for a caller that runs a
       tick on a thread of its own (the engine tests' in-flight ticks), so the two never close the same file. */
    const dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 1);
    events_ext_lock(ext);
    for (uint8_t slot = 0; slot < 2U; slot++) {
        /* An active call's file is its own and closes at its commit; a call that goes on across the move (a TETRA
           reallocation) stays one recording. */
        if (dsd_wav_segment_frames(slot == 0U ? opts->wav_out_f : opts->wav_out_fR) <= 0
            || (ext != NULL && watchdog_event_slot_call_active_locked(ext, slot))) {
            continue;
        }
        /* No active call owns the audio. An ended epoch whose row has yet to commit (a held drop verdict) claims it as
           pending, as close_and_publish_call_wav() does, so the row's commit links it and a drop unlinks it; otherwise
           no row does. Neither is exported, as on the drop path. */
        const uint64_t epoch = dsd_call_state_pending_row_epoch_locked(ext, slot);
        const dsd_wav_owner owner = {epoch != 0U ? DSD_WAV_OWNER_PENDING : DSD_WAV_OWNER_NONE, slot, 0U, epoch};
        const Event_History_I* event_struct = state->event_history_s ? &state->event_history_s[slot] : NULL;
        watchdog_event_rotate_slot_wav(opts, event_struct, slot, DSD_WAV_EXPORT_NONE, &owner);
    }
    events_ext_unlock(ext);
}

static void
watchdog_event_reset_post_push(dsd_state* state) {
    DSD_MEMSET(state->ysf_txt, 0, sizeof(state->ysf_txt));
    DSD_MEMSET(state->dstar_gps, 0, sizeof(state->dstar_gps));
    DSD_MEMSET(state->dstar_txt, 0, sizeof(state->dstar_txt));
}

// An analog row sounds no call alert, START or END (issue #667 A1): on -o - the 8 kHz alert blocks would be spliced into
// the 48 kHz monitor stream (on UDP they go to the digital port, never the analog one at base port + 2). Decided from
// the row of the epoch the alert is for, never from the call that takes the slot next, so a digital END still pending
// when an analog call begins still sounds.
static int
watchdog_event_row_is_analog(const Event_History* row) {
    return row->systype == DSD_SYNC_ANALOG;
}

static void
watchdog_event_maybe_beep_call_end(dsd_opts* opts, dsd_state* state, uint8_t slot, int last_event_is_data) {
    if (!last_event_is_data
        && dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_VOICE_END)) {
        beeper(opts, state, slot, 40, 3);
    }
}

/** How a commit should treat the end-of-call side effects. */
typedef enum {
    /** Not an end-of-call commit: no WAV rotation, no VOICE_END alert. */
    DSD_EVENT_END_NONE = 0,
    /** The transmission is over: rotate the WAV and alert now. */
    DSD_EVENT_END_FINAL,
    /**
     * Sync was lost and the transmission may still resume. Rotate the WAV -- each segment keeps
     * its own recording -- but hold the VOICE_END alert until the reacquisition window closes,
     * so a flapping call does not announce its end partway through.
     */
    DSD_EVENT_END_DEFERRED,
} dsd_event_end_disposition;

// Retire the staged row: rotate the WAV when the transmission is over, clear the row and the
// per-transmission scratch that fed it, then sound the end-of-call alert when a FINAL end asked
// for one. Every path that is done with the staged row -- commit, merge, or drop -- ends in this
// sequence; keeping the alert inside it means the end-of-call side effects cannot drift apart
// across call sites. The rotation must precede the clear: close_and_rename_wav_file_ex() reads its
// rename metadata from Items[0]. `alert_on_final` is zero only on the drop path, whose rule is
// that nothing the operator saw is ending -- and for the same reason its rotation skips the
// rdio-scanner export: the recording of an epoch with no history row or log line would upload
// under all-zero metadata the operator has nothing local to correlate against. The file itself
// still rotates so the noise segment's audio cannot lead the next transmission's recording.
// `owner` is the row the rotated recording belongs to, for the recording journal: the pushed
// row, the row a merge folded into, or none on the drop path.
static void
watchdog_event_retire_staged_row(dsd_opts* opts, dsd_state* state, Event_History_I* event_struct, uint8_t slot,
                                 dsd_event_end_disposition end_disposition, int alert_on_final, int last_event_is_data,
                                 const dsd_wav_owner* owner) {
    if (end_disposition != DSD_EVENT_END_NONE) {
        /* A kept row's rotation is a commit (issue #888 D7); the drop path's exports nothing. */
        watchdog_event_rotate_wav_if_needed(opts, event_struct, slot,
                                            alert_on_final ? DSD_WAV_EXPORT_COMMITTED : DSD_WAV_EXPORT_NONE, owner);
    }
    // Read before the clear below: the alert is the outgoing row's.
    const int analog = watchdog_event_row_is_analog(&event_struct->Event_History_Items[0]);
    init_event_history(event_struct, 0, 1);
    watchdog_event_reset_post_push(state);
    if (alert_on_final && end_disposition == DSD_EVENT_END_FINAL && !analog) {
        watchdog_event_maybe_beep_call_end(opts, state, slot, last_event_is_data);
    }
}

static void
watchdog_event_handle_source_transition_ex(dsd_opts* opts, dsd_state* state, Event_History_I* event_struct,
                                           uint8_t slot, uint8_t swrite, int last_event_is_data,
                                           int reset_slot_identity, dsd_event_end_disposition end_disposition) {
    write_event_to_log_file(opts, state, slot, swrite, event_struct->Event_History_Items[0].event_string);

    event_struct->Event_History_Items[0].write = 1;
    push_event_history(event_struct);
    (void)reset_slot_identity;
    // The pushed row's stamp is the ring's push count right after the push.
    const dsd_wav_owner owner = {DSD_WAV_OWNER_ROW, slot, event_struct->push_seq, 0U};
    watchdog_event_retire_staged_row(opts, state, event_struct, slot, end_disposition, 1, last_event_is_data, &owner);
}

static void
watchdog_event_handle_source_transition(dsd_opts* opts, dsd_state* state, Event_History_I* event_struct, uint8_t slot,
                                        uint8_t swrite, int last_event_is_data, int reset_slot_identity) {
    watchdog_event_handle_source_transition_ex(opts, state, event_struct, slot, swrite, last_event_is_data,
                                               reset_slot_identity, DSD_EVENT_END_FINAL);
}

// True when the epoch this slot holds a VOICE_END for has since had its recoverable end
// tightened to a final reason: a terminator, EOT, or teardown decoded after the fade. The
// reacquisition window is what the alert was waiting on, and that permission is now retracted,
// so there is nothing left to wait for.
static int
watchdog_event_end_is_positively_terminated(const dsd_call_snapshot* call, const dsd_call_event_lifecycle* lifecycle) {
    if (call == NULL || lifecycle == NULL || !lifecycle->end_alert_pending) {
        return 0;
    }
    return call->phase == DSD_CALL_PHASE_ENDED && call->epoch != 0U && call->epoch == lifecycle->epoch
           && !dsd_call_state_end_reason_is_recoverable(call->end_reason);
}

// Emit a VOICE_END alert that was held open across a possible reacquisition. `force` retires it
// immediately -- used when a genuinely new call is about to start on the slot, so the previous
// transmission's END is heard before the new one's START rather than interrupting it.
static void
watchdog_event_flush_pending_end_alert(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                       dsd_call_event_lifecycle* lifecycle, int force) {
    if (lifecycle == NULL || !lifecycle->end_alert_pending) {
        return;
    }
    if (!force && dsd_decode_now_mono_s() < lifecycle->end_alert_due_m) {
        return;
    }
    lifecycle->end_alert_pending = 0U;
    lifecycle->end_alert_due_m = 0.0;
    watchdog_event_maybe_beep_call_end(opts, state, slot, 0);
}

// Snapshot the live decoder inputs the per-protocol builders read directly. Taken once per render
// -- with the row's content, not when that row is eventually pushed -- so a row can later be
// rebuilt against the same values, rather than against a decoder that has retuned, changed
// manufacturer feature id, or been reconfigured since. A staged row is sometimes committed only
// after the canonical layer has opened the next call, by which point the live values describe
// that call rather than the one the row is about.
static void
watchdog_event_capture_render_env(const dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                  dsd_call_event_render_env* env) {
    env->mfid = slot == 0U ? state->dmr_fid : state->dmr_fidR;
    env->ea_mode = state->ea_mode;
    env->edacs_a_bits = state->edacs_a_bits;
    env->edacs_f_bits = state->edacs_f_bits;
    env->edacs_s_bits = state->edacs_s_bits;
    env->edacs_a_shift = state->edacs_a_shift;
    env->edacs_f_shift = state->edacs_f_shift;
    env->edacs_a_mask = state->edacs_a_mask;
    env->edacs_f_mask = state->edacs_f_mask;
    env->edacs_s_mask = state->edacs_s_mask;
    // The epoch verdicts the keep-or-drop decision reads at commit time, captured with the env
    // so they describe the same render. Identity accrues within an epoch, so plain assignment
    // is sticky for named_call; media_active is cleared when the call ends, so saw_media must
    // remember earlier renders itself; the end verdict only exists once the phase is ENDED, and
    // the epoch-boundary memset of the whole env resets all three.
    env->named_call = (uint8_t)(dsd_call_state_snapshot_has_identity(call) != 0);
    env->replay = call != NULL ? call->replay : 0U;
    env->saw_media = (uint8_t)(env->saw_media != 0U || (call != NULL && call->media_active != 0U));
    // Only the terminator reasons are positive over-the-air evidence a transmission ended.
    // EXPLICIT is deliberately excluded: the engine ends epochs EXPLICIT on every retune and
    // teardown, so counting it would commit the identity-less noise row this verdict exists to
    // drop whenever the trunker returns to the control channel instead of letting the signal
    // fade. For protocols whose end marker cannot be relied on -- D-STAR has none, and M17, YSF
    // and NXDN each send one un-repeated gated burst -- a sync-loss end is the closest thing to
    // positive end evidence the mode can produce; demanding a terminator there would delete
    // audible identity-less receptions as a matter of course rather than exceptionally.
    env->ended_positively = (uint8_t)(call != NULL && call->phase == DSD_CALL_PHASE_ENDED
                                      && (dsd_call_state_end_reason_is_terminator(call->end_reason)
                                          || (!dsd_call_state_protocol_voice_has_terminator(call->protocol)
                                              && call->end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS)));
}

// The sys id slot that carries an access code: DMR's colour code and NXDN's RAN. A slot reads its "nothing decoded"
// sentinel -- DMR 16, NXDN (unsigned)-1, which every carrier boundary leaves (issue #575) -- until the protocol decodes
// one. Zero is a code for both, so it is never taken for a missing one.
static int
watchdog_event_dmr_cc_known(uint32_t cc) {
    return cc <= 15U;
}

// The sys id slot holding a protocol's access code, or -1 when its system identity carries none.
static int
watchdog_event_code_sys_id_index(int systype) {
    if (DSD_SYNC_IS_DMR(systype)) {
        return 1;
    }
    if (DSD_SYNC_IS_NXDN(systype)) {
        return 2;
    }
    return -1;
}

// Whether a value in that slot is the sentinel rather than a value. An NXDN stand-in (an IDAS area bit, or DCR's fixed
// 7) is a value here, kept for the structured consumers; the text prints the row's access code, which a
// stand-in never is.
static int
watchdog_event_code_sys_id_is_sentinel(int systype, uint32_t value) {
    if (DSD_SYNC_IS_DMR(systype)) {
        return !watchdog_event_dmr_cc_known(value);
    }
    if (DSD_SYNC_IS_NXDN(systype)) {
        return value > 63U;
    }
    return 0;
}

// The code as a system identity string or an event line prints it: decimal, two digits wide when `two_digits`, or
// "--" when unknown, as the terminal prints it.
static const char*
watchdog_event_code_text(char* buf, size_t cap, int known, uint32_t value, int two_digits) {
    if (!known) {
        return "--";
    }
    if (two_digits) {
        DSD_SNPRINTF(buf, cap, "%02u", (unsigned)value);
    } else {
        DSD_SNPRINTF(buf, cap, "%u", (unsigned)value);
    }
    return buf;
}

// The system identity strings of the protocols whose identity names an access code, built from a row's own values, so
// the live render and a merge spell them alike.
// DMR's colour code is the row's access code, as the event line prints it: --playfiles takes none, whatever value the
// file reader wrote into dmr_color_code.
static void
watchdog_event_format_dmr_sysid(char* out, size_t cap, uint32_t syscode, uint8_t access_code_kind,
                                uint16_t access_code) {
    char cc_buf[12];
    const char* cc_text = watchdog_event_code_text(
        cc_buf, sizeof cc_buf, access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, access_code, 0);
    if (syscode != 0U) {
        DSD_SNPRINTF(out, cap, "DMR_%X_CC_%s", (unsigned)syscode, cc_text);
    } else {
        DSD_SNPRINTF(out, cap, "DMR_CC_%s", cc_text);
    }
}

// NXDN's RAN is the row's access code too, which an IDAS or DCR stand-in never is (dsd_access_code_current()).
static void
watchdog_event_format_nxdn_sysid(char* out, size_t cap, uint32_t site_code, uint32_t sys_code, uint8_t access_code_kind,
                                 uint16_t access_code) {
    char ran_buf[12];
    const char* ran_text = watchdog_event_code_text(ran_buf, sizeof ran_buf,
                                                    access_code_kind == (uint8_t)DSD_ACCESS_CODE_RAN, access_code, 0);
    if (site_code != 0U) {
        DSD_SNPRINTF(out, cap, "NXDN_%u_%u_RAN_%s", (unsigned)sys_code, (unsigned)site_code, ran_text);
    } else {
        DSD_SNPRINTF(out, cap, "NXDN_RAN_%s", ran_text);
    }
}

// dPMR's identity is its colour code alone, the row's access code: the event line prints the same code.
static void
watchdog_event_format_dpmr_sysid(char* out, size_t cap, uint8_t access_code_kind, uint16_t access_code) {
    char cc_buf[12];
    DSD_SNPRINTF(out, cap, "DPMR_CC_%s",
                 watchdog_event_code_text(cc_buf, sizeof cc_buf,
                                          access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, access_code, 0));
}

// A P25 NAC as the system identity and the event line print it, from the row's access code: three hex digits, or
// "---" when the row has none. Three wide either way, so the long identity form keeps its field positions. The NAC
// sys id (sys_id3) holds the same code (watchdog_event_current_apply_code_identity()).
static const char*
watchdog_event_nac_text(char* buf, size_t cap, uint8_t access_code_kind, uint16_t access_code) {
    if (access_code_kind != (uint8_t)DSD_ACCESS_CODE_NAC) {
        return "---";
    }
    DSD_SNPRINTF(buf, cap, "%03X", (unsigned)access_code);
    return buf;
}

static void
watchdog_event_format_p25_sysid(char* out, size_t cap, const uint32_t sys_id[5], uint8_t access_code_kind,
                                uint16_t access_code) {
    char nac_buf[8];
    const char* nac = watchdog_event_nac_text(nac_buf, sizeof nac_buf, access_code_kind, access_code);
    if (sys_id[0] != 0U) {
        DSD_SNPRINTF(out, cap, "P25_%05X%03X%s_%u_%u", (unsigned)sys_id[0], (unsigned)sys_id[1], nac,
                     (unsigned)sys_id[3], (unsigned)sys_id[4]);
    } else {
        DSD_SNPRINTF(out, cap, "P25_%s", nac);
    }
}

// TETRA's trunked mode identity is the network the BSCH names (MCC in sys_id1, MNC in sys_id2) and the cell's colour
// code, the row's access code; a direct mode call (sys_id3 1) belongs to no network the decoder knows.
static void
watchdog_event_format_tetra_sysid(char* out, size_t cap, const uint32_t sys_id[3], uint8_t access_code_kind,
                                  uint16_t access_code) {
    if (sys_id[2] == 1U) {
        DSD_SNPRINTF(out, cap, "%s", "TETRA_DMO");
        return;
    }
    char cc_buf[12];
    const char* cc_text = watchdog_event_code_text(
        cc_buf, sizeof cc_buf, access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, access_code, 0);
    if (sys_id[0] != 0U || sys_id[1] != 0U) {
        DSD_SNPRINTF(out, cap, "TETRA_%u_%u_CC_%s", (unsigned)sys_id[0], (unsigned)sys_id[1], cc_text);
    } else {
        DSD_SNPRINTF(out, cap, "TETRA_CC_%s", cc_text);
    }
}

// M17's CAN rides in the call's service options, which the row's access code holds once they were observed.
static void
watchdog_event_format_m17_sysid(char* out, size_t cap, uint8_t access_code_kind, uint16_t access_code) {
    char can_buf[12];
    DSD_SNPRINTF(out, cap, "M17_CAN_%s",
                 watchdog_event_code_text(can_buf, sizeof can_buf, access_code_kind == (uint8_t)DSD_ACCESS_CODE_CAN,
                                          access_code, 0));
}

// Depth of the row this slot last committed, or 0 when it can no longer be located
// (dsd_call_event_committed_row_index()).
static uint8_t
watchdog_event_committed_row_index(const Event_History_I* event_struct, const dsd_call_event_lifecycle* lifecycle) {
    return dsd_call_event_committed_row_index(event_struct, lifecycle);
}

static int
watchdog_event_text_is_empty(const char* text) {
    return text == NULL || text[0] == '\0';
}

// Identity and label fields: a later segment only fills a blank. These describe who the call is,
// and the first segment that decoded them is as authoritative as any later one.
static void
watchdog_event_merge_text(char* retained, const char* staged, size_t cap) {
    if (watchdog_event_text_is_empty(retained) && !watchdog_event_text_is_empty(staged)) {
        DSD_SNPRINTF(retained, cap, "%s", staged);
    }
}

// Progressive fields: the newest decode supersedes. A talker alias arrives over several blocks and
// each one extends it, a later LRRP report is a fresher position, and the newest notice detail is
// the one that just fired. Returns non-zero when the retained value actually changed, so the
// caller can log what the merge added. Keeping the longer alias covers the case where a segment
// re-starts the alias from scratch and only decodes a prefix before sync drops again.
static int
watchdog_event_merge_text_progressive(char* retained, const char* staged, size_t cap, int keep_longer) {
    if (watchdog_event_text_is_empty(staged) || strncmp(retained, staged, cap) == 0) {
        return 0;
    }
    if (keep_longer && strnlen(staged, cap) <= strnlen(retained, cap)) {
        return 0;
    }
    DSD_SNPRINTF(retained, cap, "%s", staged);
    return 1;
}

// Rank crypto knowledge so a later segment can upgrade the retained row but never
// downgrade it: a segment that decoded the PI/ESS header knows more than the late-entry
// segment that had to assume clear.
static int
watchdog_event_crypto_rank(const Event_History* item) {
    if (item->enc == 0U) {
        return item->enc_alg != 0U ? 1 : 0;
    }
    return item->enc_alg != 0U ? 3 : 2;
}

// Rebuilds the system identity string of a row whose identity names its access code -- dPMR and M17 from its merged
// access code, DMR, NXDN, P25 and TETRA from that and its merged ids -- and returns 1; 0 for any other protocol.
static int
watchdog_event_rebuild_code_sysid(Event_History* row) {
    if (DSD_SYNC_IS_P25(row->systype)) {
        const uint32_t sys_id[5] = {row->sys_id1, row->sys_id2, row->sys_id3, row->sys_id4, row->sys_id5};
        watchdog_event_format_p25_sysid(row->sysid_string, sizeof(row->sysid_string), sys_id, row->access_code_kind,
                                        row->access_code);
        return 1;
    }
    if (DSD_SYNC_IS_M17(row->systype)) {
        watchdog_event_format_m17_sysid(row->sysid_string, sizeof(row->sysid_string), row->access_code_kind,
                                        row->access_code);
        return 1;
    }
    if (DSD_SYNC_IS_DMR(row->systype)) {
        watchdog_event_format_dmr_sysid(row->sysid_string, sizeof(row->sysid_string), row->sys_id1,
                                        row->access_code_kind, row->access_code);
        return 1;
    }
    if (DSD_SYNC_IS_NXDN(row->systype)) {
        watchdog_event_format_nxdn_sysid(row->sysid_string, sizeof(row->sysid_string), row->sys_id1, row->sys_id2,
                                         row->access_code_kind, row->access_code);
        return 1;
    }
    if (DSD_SYNC_IS_DPMR(row->systype)) {
        watchdog_event_format_dpmr_sysid(row->sysid_string, sizeof(row->sysid_string), row->access_code_kind,
                                         row->access_code);
        return 1;
    }
    if (DSD_SYNC_IS_TETRA(row->systype)) {
        const uint32_t sys_id[3] = {row->sys_id1, row->sys_id2, row->sys_id3};
        watchdog_event_format_tetra_sysid(row->sysid_string, sizeof(row->sysid_string), sys_id, row->access_code_kind,
                                          row->access_code);
        return 1;
    }
    return 0;
}

// System identity: the numeric ids drive both the rendered string and every structured consumer,
// so they have to come across. A late-entry first segment renders a placeholder ("P25_000" from
// all-zero ids, "DMR_CC_--" from a colour code still at its sentinel), which is non-empty and would
// otherwise block the string forever -- so the string follows whenever the ids themselves were upgraded.
//
// The access code's slot (DMR sys_id2, NXDN sys_id3) differs (issue #575). Its "nothing decoded" sentinel, not 0, is
// the missing value there: 0 is a code. A segment that decoded a code fills a sentinel, with 0 too; a code the row
// already has is never replaced, 0 included, just as the row's access code never is; and a segment that decoded none
// never replaces anything. For these protocols, and dPMR, whose identity is the access code the identity-field merge
// has already filled, the string is rebuilt from the merged row rather than taken from either segment: one segment may
// have decoded the code and the other a system code or site.
static void
watchdog_event_merge_system_identity(Event_History* retained, const Event_History* staged) {
    int sys_ids_upgraded = 0;
    uint32_t* retained_sys[5] = {&retained->sys_id1, &retained->sys_id2, &retained->sys_id3, &retained->sys_id4,
                                 &retained->sys_id5};
    const uint32_t staged_sys[5] = {staged->sys_id1, staged->sys_id2, staged->sys_id3, staged->sys_id4,
                                    staged->sys_id5};
    const int code_index = watchdog_event_code_sys_id_index(retained->systype);
    for (size_t i = 0; i < 5U; i++) {
        if (code_index >= 0 && (size_t)code_index == i) {
            if (watchdog_event_code_sys_id_is_sentinel(retained->systype, staged_sys[i])) {
                continue;
            }
            if (!watchdog_event_code_sys_id_is_sentinel(retained->systype, *retained_sys[i])) {
                continue;
            }
            *retained_sys[i] = staged_sys[i];
            sys_ids_upgraded = 1;
            continue;
        }
        if (*retained_sys[i] == 0U && staged_sys[i] != 0U) {
            *retained_sys[i] = staged_sys[i];
            sys_ids_upgraded = 1;
        }
    }
    if (watchdog_event_rebuild_code_sysid(retained)) {
        return;
    }
    if (sys_ids_upgraded) {
        (void)watchdog_event_merge_text_progressive(retained->sysid_string, staged->sysid_string,
                                                    sizeof(retained->sysid_string), 0);
        return;
    }
    watchdog_event_merge_text(retained->sysid_string, staged->sysid_string, sizeof(retained->sysid_string));
}

// The channel label merges on the resolved verdict, not on emptiness. A reacquired segment is the
// same transmission on the same channel, so the first segment's answer is the one of record --
// including "no name here", since the scanner may well have rolled on to a named channel by the
// time the segment merges. Only a row that never answered the question -- one a protocol staged
// directly rather than rendering -- takes the segment's.
static void
watchdog_event_merge_channel_label(Event_History* retained, const Event_History* staged) {
    if (retained->channel_label_resolved != 0U || staged->channel_label_resolved == 0U) {
        /* Both segments' input must have been live for the row to be (issue #903): an AND, never an OR. */
        retained->live_input = (uint8_t)(retained->live_input != 0U && staged->live_input != 0U);
        return;
    }
    DSD_SNPRINTF(retained->channel_label, sizeof(retained->channel_label), "%s", staged->channel_label);
    retained->channel_label_resolved = 1U;
    retained->operator_tuned = staged->operator_tuned;
    retained->scan_member = staged->scan_member;
    retained->tuning_moved = staged->tuning_moved;
    retained->scan_list_row = staged->scan_list_row;
    retained->scan_list_rev = staged->scan_list_rev;
    /* A row that never resolved its stamps (staged directly) takes the segment's, as it takes its tuner owner. */
    retained->live_input = staged->live_input;
}

// The frequency and access code the transmission was heard with fill in only when the first
// segment never learned them: by the time a reacquired segment merges, the receiver may have
// moved on, and the segment's own readings may describe the next carrier. Kind and code move
// together, since a code means nothing without its kind.
static void
watchdog_event_merge_tuning(Event_History* retained, const Event_History* staged) {
    if (retained->freq_hz == 0 && staged->freq_hz != 0) {
        retained->freq_hz = staged->freq_hz;
    }
    if (retained->access_code_kind == (uint8_t)DSD_ACCESS_CODE_NONE
        && staged->access_code_kind != (uint8_t)DSD_ACCESS_CODE_NONE) {
        retained->access_code_kind = staged->access_code_kind;
        retained->access_code = staged->access_code;
    }
}

static void
watchdog_event_merge_stamps(Event_History* retained, const Event_History* staged) {
    // The committed row's start is its stamp of record: frontends key their own
    // mirrors on it, so a reacquired segment may fill a missing start but never
    // move one — not forward (its epoch began later than the transmission), and
    // not backward either (two independent derivations of the same instant can
    // disagree by a second, and a moving stamp reads as a brand-new row).
    if (retained->event_start_time == 0 && staged->event_start_time != 0) {
        retained->event_start_time = staged->event_start_time;
    }
    // And symmetrically, the latest known end: event_time is restamped as
    // last-activity per render, so the reacquired segment's stamp is the merged
    // transmission's true end. Without this the row's span (event_time -
    // event_start_time) stays truncated at the first fragment's end. This is the
    // segment's own observation, never the merge instant — the no-restamp rule for
    // the re-render still holds.
    if (staged->event_time > retained->event_time) {
        retained->event_time = staged->event_time;
    }
}

/* Whether a row names its source (issue #800): a source ID, or a source text that is identity. EDACS writes its numeric
 * source, or its absence, as a LID_ label: a rendering, not a name. */
static int
dsd_event_row_names_source(const Event_History* item) {
    if (item->source_id != 0U) {
        return 1;
    }
    if (DSD_SYNC_IS_EDACS(item->systype)) {
        return 0;
    }
    for (size_t i = 0U; i < sizeof(item->src_str) && item->src_str[i] != '\0'; i++) {
        if (!dsd_ascii_isspace((unsigned char)item->src_str[i])) {
            return 1;
        }
    }
    return 0;
}

/* A row's position was admitted against the source the row named then (dsd_event_pos_source_compatible()), and a known
 * source never changes within a call (another source opens another epoch): only a fill can follow. An anonymous report
 * qualifies only while the row names no source, so once the row names one (a voice-user LC after the report, a
 * reacquired segment's source) the report and its GPS text go. Returns 1 when dropped. */
static int
dsd_event_pos_requalify_row(Event_History* item) {
    if (item->pos.valid == 0U || item->pos.anonymous == 0U || !dsd_event_row_names_source(item)) {
        return 0;
    }
    item->gps_s[0] = '\0';
    dsd_event_pos_drop_position(&item->pos);
    return 1;
}

// The source a later segment may fill in, as the identity below. A row whose call checked its source as 0 (issue #1036)
// names that source: another is no fill but another talker, so it keeps 0 and takes no source name.
static void
watchdog_event_merge_source_fields(Event_History* retained, const Event_History* staged) {
    if (retained->source_zero_checked != 0U) {
        return;
    }
    if (retained->source_id == 0U && staged->source_id != 0U) {
        retained->source_id = staged->source_id;
        if (DSD_SYNC_IS_EDACS(retained->systype)) {
            /* An EDACS row's source text renders its number, or that it is not known ("LID_UNK"): it follows the number. */
            DSD_SNPRINTF(retained->src_str, sizeof(retained->src_str), "%s", staged->src_str);
        }
    }
    watchdog_event_merge_text(retained->src_str, staged->src_str, sizeof(retained->src_str));
    watchdog_event_merge_text(retained->s_name, staged->s_name, sizeof(retained->s_name));
    watchdog_event_merge_text(retained->s_mode, staged->s_mode, sizeof(retained->s_mode));
    if (retained->source_id == 0U && staged->source_zero_checked != 0U) {
        retained->source_zero_checked = 1U;
    }
}

// Scalar identity a later segment may only fill in, never overwrite: the first segment that
// decoded a value is as authoritative as any later one.
static void
watchdog_event_merge_identity_fields(Event_History* retained, const Event_History* staged) {
    watchdog_event_merge_source_fields(retained, staged);
    if (retained->target_id == 0U && staged->target_id != 0U) {
        retained->target_id = staged->target_id;
    }
    if (retained->channel == 0U && staged->channel != 0U) {
        retained->channel = staged->channel; /* with its numbering: a known channel never changes */
        retained->call_channel_kind = staged->call_channel_kind;
    }
    watchdog_event_merge_tuning(retained, staged);
    if (retained->analog_mode == (uint8_t)DSD_ANALOG_MODE_UNKNOWN) {
        retained->analog_mode = staged->analog_mode;
    }
    if (retained->gi < 0 && staged->gi >= 0) {
        retained->gi = staged->gi;
    }
    if (retained->svc == 0U && staged->svc != 0U) {
        retained->svc = staged->svc;
    }
    watchdog_event_merge_stamps(retained, staged);
    watchdog_event_merge_text(retained->tgt_str, staged->tgt_str, sizeof(retained->tgt_str));
    watchdog_event_merge_text(retained->t_name, staged->t_name, sizeof(retained->t_name));
    watchdog_event_merge_text(retained->t_mode, staged->t_mode, sizeof(retained->t_mode));
    watchdog_event_merge_channel_label(retained, staged);
    (void)dsd_event_pos_requalify_row(retained);
}

// The channel kind a row's site check reads: a row's kind means something only beside its channel.
static uint8_t
watchdog_event_row_channel_kind(const Event_History* row) {
    return row->channel != 0U ? row->call_channel_kind : (uint8_t)DSD_CALL_CHANNEL_NONE;
}

// Whether two rows can be one call heard on one site: their site identities agree on every part both know, and their
// channel kinds agree with each other and with a known DMR trunking system (dsd_call_site_compatible()). A row with no
// site is compatible with any.
static int
watchdog_event_rows_same_site(const Event_History* retained, const Event_History* staged) {
    return dsd_call_site_compatible(&retained->site_id, watchdog_event_row_channel_kind(retained), &staged->site_id,
                                    watchdog_event_row_channel_kind(staged));
}

// The merged row's site: the union of both segments' parts. Only rows that passed watchdog_event_rows_same_site() merge;
// should two conflicting ones ever reach here, the row keeps its own site and the segment's is discarded whole, never
// a part-wise mix of two sites.
static void
watchdog_event_merge_site(Event_History* retained, const Event_History* staged) {
    if (!dsd_rxid_site_compatible(&retained->site_id, &staged->site_id)) {
        return;
    }
    dsd_rxid_site_union(&retained->site_id, &staged->site_id, &retained->site_id);
}

/* A row's reception as the reception rule reads it (dsd_position_same_reception()): its scope and carrier once
 * resolved, else unknown, the generation it was read under when known, and the protocol class of the row's protocol
 * @p systype (P25 Phase 1 and Phase 2 apart; none for a row of no protocol). */
static void
watchdog_event_row_reception(const dsd_event_rx_scope* rx, int systype, dsd_position_reception* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    if (rx->resolved) {
        out->scope.kind = rx->scope.kind;
        out->scope.a = rx->scope.a;
        out->scope.b = rx->scope.b;
        out->identity_freq_hz = rx->identity_freq_hz;
        out->tuned_hz = rx->tuned_hz;
    }
    out->rx_gen = rx->rx_gen;
    out->epoch_known = rx->epoch_known;
    out->protocol_class = systype >= 0 ? dsd_position_attribution_class(systype) : 0; /* DSD_SYNC_NONE is -1 */
}

/* Whether the segment's GPS (its position, or GPS text without one) may land on the row it merges into (issue #800,
 * fail closed): it was heard on the reception the row was, by the reception rule every position writer applies
 * (dsd_position_same_reception()), once the row has taken what the segment learned
 * (watchdog_event_rx_scope_learns()). A side whose reception is unknown is not the row's: the call rows still merge, the
 * GPS stays where it was heard. */
static int
watchdog_event_rx_scope_admits_position(const Event_History* row, const Event_History* segment) {
    dsd_position_reception r;
    dsd_position_reception s;
    watchdog_event_row_reception(&row->rx_scope, row->systype, &r);
    watchdog_event_row_reception(&segment->rx_scope, segment->systype, &s);
    return dsd_position_same_reception(&r, &s);
}

// GPS text and position come from one side, so they never disagree (issue #800). Nothing of the segment's GPS lands on
// a row heard on another or an unknown reception (watchdog_event_rx_scope_admits_position()). With a position on either
// side the newer report (greater rev: process-wide and monotonic, so a wall clock step cannot keep an older fix)
// supplies both; a side without one never displaces a position. With none on either side the text merges as other
// progressive detail, and a sender identity the row lacks is filled in. Returns 1 when the row's GPS text changed.
static uint8_t
watchdog_event_merge_gps(Event_History* retained, const Event_History* staged) {
    const uint64_t retained_rev = retained->pos.valid ? retained->pos.rev : 0U;
    const uint64_t staged_rev = staged->pos.valid ? staged->pos.rev : 0U;
    if (!watchdog_event_rx_scope_admits_position(retained, staged)) {
        return 0U;
    }
    if (retained_rev == 0U && staged_rev == 0U) {
        if (retained->pos.scope.kind == (uint8_t)DSD_POS_SCOPE_NONE) {
            retained->pos.scope = staged->pos.scope;
            retained->pos.identity_freq_hz = staged->pos.identity_freq_hz;
        }
        return (uint8_t)watchdog_event_merge_text_progressive(retained->gps_s, staged->gps_s, sizeof(retained->gps_s),
                                                              0);
    }
    if (staged_rev <= retained_rev) {
        return 0U;
    }
    const int changed = strncmp(retained->gps_s, staged->gps_s, sizeof(retained->gps_s)) != 0;
    copy_str_field(retained->gps_s, staged->gps_s, sizeof(retained->gps_s));
    retained->pos = staged->pos;
    return changed ? 1U : 0U;
}

/* How strongly a reception identity names a system (issue #800, B5; the rule History's merge applies too): 0 none; 1 a
 * feed-only fallback (the control channel's or the tuned frequency); 2 a scope that is not unique (a conventional P25
 * NAC with its tuned frequency, a Capacity Plus site and colour code, an EDACS site or system); 3 a full system scope
 * (P25 WACN and SYSID, a Tier III or Connect Plus network, NXDN, TETRA). */
static int
watchdog_event_rx_scope_strength(const dsd_event_rx_scope* rx) {
    switch (rx->scope.kind) {
        case DSD_POS_SCOPE_NONE: return 0;
        case DSD_POS_SCOPE_FEED_CC_FREQ:
        case DSD_POS_SCOPE_FEED_TUNED_FREQ: return 1;
        case DSD_POS_SCOPE_P25_NAC:
        case DSD_POS_SCOPE_FEED_EDACS: return 2;
        case DSD_POS_SCOPE_DMR:
            /* a = (dsd_rxid_dmr_trunk << 8) | Tier III model (<dsd-neo/core/alias_learn.h>). */
            return (rx->scope.a >> 8) == (uint32_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS ? 2 : 3;
        default: return 3;
    }
}

/* The system family of a reception identity: P25 for both P25 kinds; 0 for a feed-only fallback, which any family can
 * have. */
static int
watchdog_event_rx_scope_family(const dsd_event_rx_scope* rx) {
    if (watchdog_event_rx_scope_strength(rx) <= 1) {
        return 0;
    }
    return rx->scope.kind == (uint8_t)DSD_POS_SCOPE_P25_NAC ? (int)DSD_POS_SCOPE_P25 : (int)rx->scope.kind;
}

/* Whether identity @p y names everything @p x names: the same kind, and each part @p x knows with the value @p x gives
 * it (an EDACS scope knows its site and its system apart, each 0 until known; a P25 NAC scope its tuned frequency, 0
 * when none was known). Every other kind is known whole or not at all. */
static int
watchdog_event_rx_scope_covers(const dsd_event_rx_scope* x, const dsd_event_rx_scope* y) {
    if (x->scope.kind != y->scope.kind) {
        return 0;
    }
    if (x->scope.kind == (uint8_t)DSD_POS_SCOPE_FEED_EDACS) {
        return (x->scope.a == 0U || x->scope.a == y->scope.a) && (x->scope.b == 0U || x->scope.b == y->scope.b)
               && x->identity_freq_hz == y->identity_freq_hz;
    }
    if (x->scope.kind == (uint8_t)DSD_POS_SCOPE_P25_NAC) {
        return x->scope.a == y->scope.a && x->scope.b == y->scope.b
               && (x->identity_freq_hz == 0 || x->identity_freq_hz == y->identity_freq_hz);
    }
    return x->scope.a == y->scope.a && x->scope.b == y->scope.b && x->identity_freq_hz == y->identity_freq_hz;
}

/* Whether a row heard under @p held learns more of where it was heard from a reacquired segment's @p seen. Only on the
 * reception the row was heard on, by the one reception rule (dsd_position_same_reception()) read on the two as they
 * were, before anything is adopted: another tuned frequency or NAC discriminator, another system, or a side whose
 * reception is unknown in another or an unknown generation is another reception, and a stronger identity never
 * overrides it (issue #800, fail closed). On it, the row learns when it has read none yet, when @p seen is a stronger
 * identity of the same family (a NAC, then the WACN and SYSID learned after the sync loss), or when it is as strong and
 * names everything @p held does and more. Another system's identity, or a weaker one, leaves the row's. */
static int
watchdog_event_rx_scope_learns(const Event_History* held_row, const Event_History* seen_row) {
    const dsd_event_rx_scope* held = &held_row->rx_scope;
    const dsd_event_rx_scope* seen = &seen_row->rx_scope;
    if (!seen->resolved || !watchdog_event_rx_scope_admits_position(held_row, seen_row)) {
        return 0;
    }
    if (!held->resolved) {
        return 1;
    }
    const int sh = watchdog_event_rx_scope_strength(held);
    const int ss = watchdog_event_rx_scope_strength(seen);
    if (ss != sh) {
        const int fh = watchdog_event_rx_scope_family(held);
        const int fs = watchdog_event_rx_scope_family(seen);
        return ss > sh && (fh == 0 || fh == fs);
    }
    return ss != 0 && watchdog_event_rx_scope_covers(held, seen) && !watchdog_event_rx_scope_covers(seen, held);
}

/* The merged row's roaming home and alias; returns whether the alias the row logs changed. Another radio's home
   (a different full SUID) named inside the reacquired segment (two roamers, no end decoded between them) is the row's
   talker now: its home and its alias replace the first's, an empty alias included (the replacement dropped the first
   radio's). So is another radio's working address that withdrew the home (src_home_withdrawn): the row's home goes, and
   its alias gives way to the segment's, empty or not. Otherwise the home fills a row without one and the alias merges
   progressively. */
static int
watchdog_event_merge_home_and_alias(Event_History* retained, const Event_History* staged) {
    const int home_withdrawn = staged->src_home_key == 0U && staged->src_home_withdrawn != 0U;
    const int home_replaced =
        (staged->src_home_key != 0U && retained->src_home_key != 0U && staged->src_home_key != retained->src_home_key)
        || (home_withdrawn && retained->src_home_key != 0U);
    if (home_withdrawn) {
        retained->src_home_key = 0U;
        retained->src_home[0] = '\0';
        retained->src_home_withdrawn = 1U;
    } else if (staged->src_home_key != 0U && staged->src_home_key != retained->src_home_key) {
        retained->src_home_key = staged->src_home_key;
        copy_str_field(retained->src_home, staged->src_home, sizeof retained->src_home);
    } else if (retained->src_home[0] == '\0') {
        copy_str_field(retained->src_home, staged->src_home, sizeof retained->src_home);
    }
    if (!home_replaced) {
        return watchdog_event_merge_text_progressive(retained->alias, staged->alias, sizeof(retained->alias), 1);
    }
    const int changed = staged->alias[0] != '\0' && strcmp(retained->alias, staged->alias) != 0;
    copy_str_field(retained->alias, staged->alias, sizeof retained->alias);
    return changed;
}

// Fold the staged row into the row already in history: this is the same transmission, and
// everything the reacquired segment learned -- a late-decoded SRC, the system identifiers, an
// alias, GPS, a text message, the crypto header that finally arrived -- has to survive.
// Identity is fill-if-blank; progressive detail is superseded by the newer decode.
static void
watchdog_event_merge_staged_into(Event_History* retained, const Event_History* staged,
                                 watchdog_event_merge_added* added) {
    DSD_MEMSET(added, 0, sizeof(*added));
    retained->emergency |= staged->emergency;
    if (staged->priority > retained->priority) {
        retained->priority = staged->priority;
    }
    retained->crc_invalid |= staged->crc_invalid;
    if (dsd_crc_is_failed(retained->crc_invalid)) {
        dsd_event_history_item_set_metadata(retained, DSD_EVENT_SEVERITY_WARNING,
                                            (dsd_event_category)retained->category);
    }
    /* The row keeps the proof a segment of this transmission already gave it; a row with none takes the reacquired
       segment's own (issue #903). live_input is ANDed in watchdog_event_merge_channel_label(). */
    if (retained->heard_variant == (uint8_t)DSD_HEARD_TG_NONE && staged->heard_variant != (uint8_t)DSD_HEARD_TG_NONE) {
        retained->heard_variant = staged->heard_variant;
        retained->heard_id = staged->heard_id;
    }
    watchdog_event_merge_identity_fields(retained, staged);
    watchdog_event_merge_system_identity(retained, staged);
    watchdog_event_merge_site(retained, staged);
    if (watchdog_event_rx_scope_learns(retained, staged)) {
        retained->rx_scope = staged->rx_scope; /* where the transmission was heard, as fully as it is known */
    }
    /* A segment that confirmed the service the interrupted one never did names the row; one that confirmed nothing
       only fills a name the row lacks (issue #637). The access code and the over-the-air slot are proven apart (the
       single-slot DMR decoder can confirm the code first), so each is folded in on its own; a slot name only fills a
       row with none, since a code's name outranks it. A changed service never merges
       (watchdog_event_staged_row_merges()). */
    const int code_confirmed = !retained->receive_identity.known && staged->receive_identity.known;
    dsd_receive_identity_merge(&retained->receive_identity, &staged->receive_identity);
    if (code_confirmed || (retained->service_label[0] == '\0' && staged->service_label[0] != '\0')) {
        copy_str_field(retained->service_label, staged->service_label, sizeof retained->service_label);
    }

    added->alias = (uint8_t)watchdog_event_merge_home_and_alias(retained, staged);
    added->gps = watchdog_event_merge_gps(retained, staged);
    added->text_message = (uint8_t)watchdog_event_merge_text_progressive(retained->text_message, staged->text_message,
                                                                         sizeof(retained->text_message), 0);
    added->internal = (uint8_t)watchdog_event_merge_text_progressive(retained->internal_str, staged->internal_str,
                                                                     sizeof(retained->internal_str), 0);
    if (watchdog_event_crypto_rank(staged) > watchdog_event_crypto_rank(retained)) {
        retained->enc = staged->enc;
        retained->enc_alg = staged->enc_alg;
        retained->enc_key = staged->enc_key;
        retained->mi = staged->mi;
    }
    // event_string is left alone here. The caller re-renders it from the merged fields, and that
    // render needs the existing string: it is the fallback source for the row's date/time prefix
    // when no stamped event_time is available. A failed render therefore keeps what was displayed
    // rather than blanking a committed row.
}

// The first segment already logged its line, so a merge appends a continuation rather than a new
// entry. Same writer as a normal commit, so it carries the same slot annotation and the same
// optional-detail lines: nothing a reacquired segment decoded is visible in the UI but missing
// from the log. Only what this segment actually contributed is reported.
static void
watchdog_event_log_merge_continuation(const dsd_opts* opts, uint8_t slot, uint8_t swrite, const Event_History* retained,
                                      const watchdog_event_merge_added* added, int rendered_changed) {
    if (!rendered_changed && !added->alias && !added->gps && !added->text_message && !added->internal) {
        return;
    }
    // A re-render that produced no string, or one identical to what the row already showed, has
    // nothing new to say; the detail lines below may still.
    const char* rendered = (rendered_changed && retained->event_string[0] != '\0') ? retained->event_string : NULL;
    watchdog_event_write_log_entry(opts, slot, swrite, "Reacquired: ", rendered, retained, added);
}

// True when the staged row may be folded into the row already committed for this slot: the
// canonical layer flagged this epoch as one sync-loss-interrupted transmission being
// reacquired, that row is the one the interrupted epoch itself committed, both rows are
// voice, and both were heard on one site (watchdog_event_rows_same_site(): a radio that roamed
// to another site inside the reacquire window is two calls). A data staged row never merges
// into a voice row.
static int
watchdog_event_staged_row_merges(const Event_History_I* event_struct, const dsd_call_event_lifecycle* lifecycle,
                                 const Event_History* staged, uint8_t retained_index) {
    if (lifecycle == NULL || lifecycle->epoch == 0U || lifecycle->reacquired_epoch != lifecycle->epoch) {
        return 0;
    }
    // Two rows are legitimate targets. The row the interrupted epoch committed is the one this
    // segment is resuming. This epoch's own row is the second: once a commit lands -- a merge, or a
    // push because the interrupted epoch never got a row of its own -- every later commit in the
    // same epoch is still the same transmission and belongs in it. Without that case an epoch that
    // commits twice, as a mid-segment call notice followed by its end does, would push a duplicate.
    //
    // The reopened epoch may have ended without ever pushing a row -- it staged nothing, or a
    // reset intervened -- in which case committed_epoch names something older than either. Folding
    // into that would put this transmission inside an unrelated call's row, so commit a new one.
    if (!lifecycle->committed_valid
        || (lifecycle->committed_epoch != lifecycle->reacquired_from_epoch
            && lifecycle->committed_epoch != lifecycle->epoch)) {
        return 0;
    }
    if (retained_index == 0U || staged->category != DSD_EVENT_CATEGORY_VOICE) {
        return 0;
    }
    const Event_History* retained = &event_struct->Event_History_Items[retained_index];
    return retained->category == DSD_EVENT_CATEGORY_VOICE
           && !dsd_receive_identity_changed(&retained->receive_identity, &staged->receive_identity)
           && watchdog_event_rows_same_site(retained, staged);
}

// Rebuild the merged row's user-legible string from its now-complete fields. Returns non-zero
// when a string could be produced, and sets *changed when that string differs from the one the
// row already carried. Defined below, beside the per-protocol builders it reuses.
static int watchdog_event_rerender_row(const dsd_call_event_render_env* env, Event_History* item, int* changed);

// Commit the staged row, or merge it into the row this slot already committed when the
// canonical layer says the two are the same transmission. Returns non-zero when the staged
// row's information reached history -- pushed as a new row or folded into the committed one --
// and zero when nothing did.
static int
watchdog_event_commit_staged_row(dsd_opts* opts, dsd_state* state, Event_History_I* event_struct, uint8_t slot,
                                 dsd_call_event_lifecycle* lifecycle, int last_event_is_data, int reset_slot_identity,
                                 dsd_event_end_disposition end_disposition) {
    /* The live-input latch closes at the commit too (issue #903): a commit with no render since an input switch (the
       epoch-change path commits the staged row as it stands) still reads the input in force. */
    if (!dsd_opts_input_is_live(opts)) {
        event_struct->Event_History_Items[0].live_input = 0U;
    }
    const Event_History* staged = &event_struct->Event_History_Items[0];
    // A voice row whose epoch was never anything the operator could name or hear end is dropped
    // rather than committed as "TGT: 00000000; SRC: 00000000". The staged verdicts -- recorded
    // at render time, so every commit path gets the same answer, including the epoch-change
    // path where the staged row's canonical snapshot is already gone -- vouch for what the row
    // fields cannot: route-text-only identity, or audible media that a terminator positively
    // ended. Without a lifecycle there are no verdicts to consult, so the row is kept: the
    // paths that commit without one (a notice for a non-canonical call) stage real traffic,
    // and a duplicate row is recoverable where a deleted transmission is not. The WAV still
    // rotates on a drop -- voice frames may have run for the epoch, and leaving the file open
    // would let the noise segment's audio lead the next transmission's recording -- but it is
    // not exported: an upload with all-zero metadata and no local row to correlate against is
    // an orphan. No end alert either -- like the empty-staged-row case, nothing the operator
    // saw is ending.
    if (watchdog_event_voice_row_is_identityless(staged) && lifecycle != NULL
        && !watchdog_event_staged_epoch_vouches(&lifecycle->staged_env)) {
        const dsd_wav_owner none = {DSD_WAV_OWNER_NONE, slot, 0U, 0U};
        watchdog_event_retire_staged_row(opts, state, event_struct, slot, end_disposition, 0, last_event_is_data,
                                         &none);
        // The row the epoch's earlier recordings waited for will never exist.
        wav_journal_unlink_pending_epoch(slot, lifecycle->epoch);
        return 0;
    }
    const uint8_t retained_index = watchdog_event_committed_row_index(event_struct, lifecycle);
    if (watchdog_event_staged_row_merges(event_struct, lifecycle, staged, retained_index)) {
        Event_History* retained = &event_struct->Event_History_Items[retained_index];
        watchdog_event_merge_added added;
        watchdog_event_merge_staged_into(retained, staged, &added);
        // Re-render against the environment the row was committed under, not the live decoder.
        // A protocol with no builder, or a row with no recoverable timestamp, keeps its string.
        int rendered_changed = 0;
        (void)watchdog_event_rerender_row(&lifecycle->committed_env, retained, &rendered_changed);
        // Annotation taken from the row, not from the live decoder: by the time a reacquired
        // segment merges, lastsynctype may name a system the decoder moved on to, or have been
        // cleared entirely by no_carrier_reset_decode_state(). The row's own systype is what its
        // first commit was annotated from, so both halves of one transmission agree in the log.
        watchdog_event_log_merge_continuation(opts, slot, dsd_event_systype_has_slots(retained->systype), retained,
                                              &added, rendered_changed);
        event_struct->commit_rev++;
        dsd_event_history_mark_dirty(event_struct);
        // The merged row is now this epoch's row too, so late enrichment for the reacquired
        // epoch resolves to it and the next segment in the chain has a valid merge target.
        lifecycle->committed_epoch = lifecycle->epoch;
        // Each segment keeps its own recording; leaving the WAV open would let it absorb the
        // next transmission's audio and be exported under that call's metadata instead. It, and
        // the epoch's recordings closed before this commit, belong to the retained row.
        const uint64_t retained_stamp = event_struct->push_seq - (uint64_t)(retained_index - 1U);
        const dsd_wav_owner owner = {DSD_WAV_OWNER_ROW, slot, retained_stamp, 0U};
        watchdog_event_retire_staged_row(opts, state, event_struct, slot, end_disposition, 1, last_event_is_data,
                                         &owner);
        wav_journal_link_pending(slot, lifecycle->epoch, event_struct->instance, retained_stamp);
        return 1;
    }
    watchdog_event_handle_source_transition_ex(opts, state, event_struct, slot, watchdog_event_should_write_slot(state),
                                               last_event_is_data, reset_slot_identity, end_disposition);
    if (lifecycle != NULL) {
        // The epoch's recordings closed before this commit belong to the row just pushed.
        wav_journal_link_pending(slot, lifecycle->epoch, event_struct->instance, event_struct->push_seq);
        lifecycle->committed_seq = event_struct->push_seq;
        lifecycle->committed_epoch = lifecycle->epoch;
        lifecycle->committed_valid = 1U;
        // Promoted from the render, not re-read from the decoder: this commit may be running
        // because the epoch changed, in which case the live values already describe the incoming
        // call rather than the row being pushed.
        lifecycle->committed_env = lifecycle->staged_env;
    }
    return 1;
}

static int
watchdog_event_call_is_authoritative(const dsd_call_snapshot* call, const dsd_call_event_lifecycle* lifecycle) {
    if (call == NULL || call->epoch == 0U) {
        return 0;
    }
    if (lifecycle == NULL || call->phase == DSD_CALL_PHASE_ACTIVE) {
        return 1;
    }
    return call->phase == DSD_CALL_PHASE_ENDED && (lifecycle->epoch != call->epoch || !lifecycle->ended_committed);
}

static uint32_t
watchdog_event_call_target_id(const dsd_call_snapshot* call) {
    if (call->ota_target_id != 0U && call->ota_target_id <= UINT32_MAX) {
        return (uint32_t)call->ota_target_id;
    }
    if (call->policy_target_id != 0U && call->policy_target_id <= UINT32_MAX) {
        return (uint32_t)call->policy_target_id;
    }
    return 0U;
}

static int
watchdog_event_history_matches_call(const Event_History* item, const dsd_call_snapshot* call) {
    if (item == NULL || call == NULL || item->category != DSD_EVENT_CATEGORY_VOICE || item->systype != call->protocol) {
        return 0;
    }

    const int expected_gi = call->kind == DSD_CALL_KIND_GROUP_VOICE     ? 0
                            : call->kind == DSD_CALL_KIND_PRIVATE_VOICE ? 1
                                                                        : -1;
    if (expected_gi < 0 || item->gi != expected_gi) {
        return 0;
    }

    const uint32_t target_id = watchdog_event_call_target_id(call);
    if (item->target_id != 0U && item->target_id != target_id) {
        return 0;
    }
    return item->source_id == 0U || (call->ota_source_id <= UINT32_MAX && item->source_id == call->ota_source_id);
}

/* The VOICE_START a call's receive check withheld sounds once the call is admitted; a rejected or ended call drops it. */
static void
watchdog_event_admitted_start_alert(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                    dsd_call_event_lifecycle* lifecycle) {
    if (!lifecycle->start_alert_pending || call->receive_verdict == DSD_RECEIVE_CHECKING) {
        return;
    }
    lifecycle->start_alert_pending = 0U;
    if (call->phase == DSD_CALL_PHASE_ACTIVE && call->receive_verdict != DSD_RECEIVE_REJECTED
        && dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_VOICE_START)) {
        beeper(opts, state, slot, 40, 3);
    }
}

static void
watchdog_event_history_authoritative(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                     dsd_call_event_lifecycle* lifecycle) {
    Event_History_I* event_struct = &state->event_history_s[slot];
    const int epoch_changed = lifecycle->epoch != call->epoch;
    if (!epoch_changed) {
        watchdog_event_admitted_start_alert(opts, state, slot, call, lifecycle);
        return;
    }

    const Event_History* current = &event_struct->Event_History_Items[0];
    const int has_content = watchdog_event_item_has_content(current);
    const int promotes_current = lifecycle->epoch == 0U && watchdog_event_history_matches_call(current, call);
    if (has_content && !promotes_current) {
        // The staged row belongs to the outgoing epoch; the staged verdicts still describe it,
        // so the incoming call's identity cannot vouch for the leftover row.
        (void)watchdog_event_commit_staged_row(opts, state, event_struct, slot, lifecycle,
                                               watchdog_event_is_data_event(current), 0, DSD_EVENT_END_FINAL);
    } else if (has_content) {
        init_event_history(event_struct, 0, 1);
    }

    lifecycle->epoch = call->epoch;
    lifecycle->ended_committed = 0U;
    // The outgoing epoch either committed above, which linked its recordings, or never will:
    // a recording still waiting for another epoch's row has lost it.
    wav_journal_unlink_pending_except(slot, call->epoch);
    // The commit above resolved the outgoing epoch's staged row -- committed or dropped -- so a
    // hold it left pending is spent, and a stale deadline must not make the incoming epoch's
    // own keep-or-drop verdict skip its arming step.
    lifecycle->drop_hold_pending = 0U;
    lifecycle->drop_hold_due_m = 0.0;
    // Set after the commit above, which belongs to the outgoing epoch. Rows staged directly by a
    // protocol never pass through the renderer, so without this they would inherit whichever
    // environment -- and epoch verdicts -- the previous epoch's last render left behind.
    DSD_MEMSET(&lifecycle->staged_env, 0, sizeof(lifecycle->staged_env));
    lifecycle->notice_epoch = 0U;
    lifecycle->notice_target_id = 0U;
    lifecycle->notice_kind = DSD_CALL_KIND_UNKNOWN;
    lifecycle->notice_handled = 0U;
    // A reacquired segment is the same transmission resuming, not a new one: beeping START
    // again would leave a flapping call with several STARTs against its single END. It also
    // means the previous segment's held VOICE_END was premature, so it is simply dropped.
    const int reacquired = lifecycle->reacquired_epoch == call->epoch;
    if (reacquired) {
        lifecycle->end_alert_pending = 0U;
        lifecycle->end_alert_due_m = 0.0;
    } else {
        // A different call is taking the slot. Retire any held END now so the operator hears it
        // before this call's START rather than partway into it.
        watchdog_event_flush_pending_end_alert(opts, state, slot, lifecycle, 1);
    }
    lifecycle->start_alert_pending = 0U;
    // An analog call neither sounds a START nor withholds one for later (watchdog_event_row_is_analog()).
    if (call->phase == DSD_CALL_PHASE_ACTIVE && call->kind != DSD_CALL_KIND_DATA && call->protocol != DSD_SYNC_ANALOG
        && !reacquired
        && dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_VOICE_START)) {
        if (call->receive_verdict == DSD_RECEIVE_CHECKING) {
            lifecycle->start_alert_pending = 1U;
        } else if (call->receive_verdict != DSD_RECEIVE_REJECTED) {
            beeper(opts, state, slot, 40, 3);
        }
    }
}

static void
watchdog_event_history_impl(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                            dsd_call_event_lifecycle* lifecycle) {
    if (!opts || !state || !state->event_history_s || slot > 1U) {
        return;
    }

    Event_History_I* event_struct = &state->event_history_s[slot];
    const Event_History* last_event = &event_struct->Event_History_Items[0];
    const uint8_t swrite = watchdog_event_should_write_slot(state);
    const int last_event_forces_history = watchdog_event_is_explicit_data_event(last_event);
    const int last_event_is_data = watchdog_event_is_data_event(last_event);
    const int last_event_has_content = watchdog_event_item_has_content(last_event);
    if (last_event_forces_history && last_event_has_content) {
        watchdog_event_handle_source_transition(opts, state, event_struct, slot, swrite, last_event_is_data, 1);
        return;
    }
    if (lifecycle != NULL && watchdog_event_call_is_authoritative(call, lifecycle)) {
        watchdog_event_history_authoritative(opts, state, slot, call, lifecycle);
        return;
    }
}

// run once per loop to check for and push and update event history
void
watchdog_event_history(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    if (!opts || !state || !state->event_history_s || slot > 1U) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    events_ext_lock(ext);
    watchdog_event_history_impl(opts, state, slot, &ext->calls.slots[slot], &ext->events[slot]);
    events_ext_unlock(ext);
}

//similar to above, but constantly testing and checking the most recent event only
//this will hopefully be more useful when dealing with an ongoing event with
//features that update over time with embedded signalling, etc
typedef struct {
    dsd_event_severity severity;
    dsd_event_category category;
    int protocol;
    dsd_call_kind kind;
    dsd_call_crypto_state crypto;
    uint32_t source_id;
    uint32_t target_id;
    char src_str[200];
    char src_home[24];      /* a roaming P25 radio's display-only home identity (dsd_call_state_format_home_source()) */
    uint64_t src_home_key;  /* the talker's full home SUID when one was named (any working address), 0 otherwise */
    uint64_t scan_list_rev; /* Event_History::scan_list_rev, and scan_list_row below */
    uint8_t src_home_withdrawn; /* the call withdrew a home an earlier talker named (dsd_call_source_home::withdrawn) */
    char tgt_str[200];
    char t_name[200];
    char s_name[200];
    char t_mode[200];
    char s_mode[200];
    char channel_label[DSD_CHANNEL_LABEL_SIZE];
    char service_label[DSD_SERVICE_LABEL_SIZE];
    /* The call's received identity beside its service label: an analog row prints its confirmed tone from it. */
    dsd_receive_identity receive_identity;
    uint8_t analog_mode; /* dsd_analog_mode of an analog call; unknown otherwise */
    uint8_t channel_label_resolved;
    uint8_t operator_tuned;
    uint8_t scan_member;
    uint8_t tuning_moved;
    /* The verified talkgroup proof of the call the row is this epoch's own (issue #903), and whether the input was
       live when the row began; see watchdog_event_current_load_heard() and load_channel_label(). */
    uint8_t heard_variant;
    uint32_t heard_id;
    uint8_t live_input;
    uint16_t svc_opts;
    uint8_t subtype;
    uint8_t crc_invalid;
    /* Live decoder inputs the builders below still need. Captured alongside the committed row
     * so a re-render reproduces the context the row was built under. */
    dsd_call_event_render_env env;
    uint32_t sys_id1;
    uint32_t sys_id2;
    uint32_t sys_id3;
    uint32_t sys_id4;
    uint32_t sys_id5;
    /* The row's site identity (Event_History::site_id), loaded with the sys ids; the builders print from its valid
     * bits. */
    dsd_received_identity site_id;
    uint32_t channel;
    uint8_t channel_kind; /* dsd_call_channel_kind of channel; NONE without one */
    uint32_t policy_target_id;
    /* The frequency the call was heard on and its access code, as the row records them; see
     * watchdog_event_current_load_tuning() for the rules. */
    int64_t freq_hz;
    uint8_t access_code_kind;
    uint16_t access_code;
    uint8_t enc;
    uint8_t emergency;
    uint8_t priority;
    uint8_t alg_id;
    uint16_t key_id;
    uint32_t scan_list_row;
    unsigned long long int mi;
    char sysid_string[200];
    uint8_t t_name_loaded;
    uint8_t s_name_loaded;
    /* The rdio-scanner export verdict (issue #773 D7) and, beside the system IDs above, the talkgroup it was judged
     * on (policy_target_id); see watchdog_event_current_load_stream_export(). */
    uint8_t stream_blocked;
    /* Whether the row may not take rdio's fallback talkgroup (Event_History::fallback_blocked). */
    uint8_t fallback_blocked;
    /* Whether the call's source 0 is checked (Event_History::source_zero_checked). */
    uint8_t source_zero_checked;
    /* Seconds the call has run on the canonical epoch's own timeline — through its
     * last observation while active, through its end once ended. Anchors the row's
     * stamps: the first render subtracts it from the wall clock to fix
     * event_start_time, and every render derives event_time as start + elapsed so
     * the pair's difference is exactly the epoch's elapsed. */
    double call_elapsed_s;
    uint8_t call_elapsed_valid;
    /* The call's first sample in decode-clock wall seconds (dsd_call_snapshot::start_wall), or 0: anchors an analog
     * row's stamps in place of the render's clock (issue #667). */
    double start_wall;
} watchdog_event_current_ctx;

typedef struct {
    uint16_t bit;
    const char* token_underscore;
    const char* token_space;
} watchdog_event_edacs_flag;

static const watchdog_event_edacs_flag k_watchdog_event_edacs_flags[] = {
    {0x04, "Emergency_", "Emergency "},
    {0x08, "Group_", "Group "},
    {0x10, "I_", "I "},
    {0x20, "ALL_", "ALL "},
    {0x40, "INTER_", "INTER "},
    {0x80, "TEST_", "TEST "},
    {0x100, "AGENCY_", "AGENCY "},
    {0x200, "FLEET_", "FLEET "},
    {0x01, "Voice_", "Voice "},
};

static void
watchdog_event_str_append(char* dst, size_t dst_sz, const char* src) {
    if (dst == NULL || src == NULL || dst_sz == 0) {
        return;
    }

    size_t dst_len = strnlen(dst, dst_sz);
    if (dst_len >= dst_sz) {
        return;
    }

    size_t rem = dst_sz - dst_len - 1U;
    if (rem > 0) {
        dsd_strncat_s(dst, dst_sz, src, rem);
    }
}

static void
watchdog_event_build_edacs_sup_str(uint16_t svc_opts, int use_underscore, char* out, size_t out_sz) {
    if (out == NULL || out_sz == 0) {
        return;
    }

    DSD_MEMSET(out, 0, out_sz);
    if (use_underscore) {
        watchdog_event_str_append(out, out_sz, "_");
    }

    if (svc_opts & 0x02) {
        watchdog_event_str_append(out, out_sz, use_underscore ? "Digital_" : "Digital ");
    } else {
        watchdog_event_str_append(out, out_sz, use_underscore ? "Analog_" : "Analog ");
    }

    size_t count = sizeof(k_watchdog_event_edacs_flags) / sizeof(k_watchdog_event_edacs_flags[0]);
    for (size_t i = 0; i < count; i++) {
        if (svc_opts & k_watchdog_event_edacs_flags[i].bit) {
            watchdog_event_str_append(out, out_sz,
                                      use_underscore ? k_watchdog_event_edacs_flags[i].token_underscore
                                                     : k_watchdog_event_edacs_flags[i].token_space);
        }
    }

    watchdog_event_str_append(out, out_sz, "Call");
}

static void
watchdog_event_set_ysf_text_message(dsd_state* state, Event_History* item) {
    char ysf_emp[21][21];
    DSD_MEMSET(ysf_emp, 0, sizeof(ysf_emp));

    if (memcmp(ysf_emp, state->ysf_txt, sizeof(state->ysf_txt)) != 0) {
        uint8_t k = 0;
        for (uint8_t i = 4; i < 8; i++) {
            for (uint8_t j = 0; j < 20; j++) {
                if (state->ysf_txt[i][j] != 0x2A) {
                    item->text_message[k++] = state->ysf_txt[i][j];
                } else {
                    item->text_message[k++] = 0x20;
                }
            }
            item->text_message[k] = 0;
        }
    } else {
        item->text_message[0] = '\0';
    }
}

/* Whether @p call's row may not take rdio's fallback talkgroup (Event_History::fallback_blocked, issue #888): it named
   a party its decoder could not read as an ID, or it is a YSF call that has not ended on its own terminator, decoded by
   YSF (dsd_call_snapshot::own_terminator). A YSF call that ended any other way (a sync loss, a change of call mode or
   callsign in band, a teardown, another protocol's terminator on the slot) may hold the start of what came next: a
   voice frame's callsigns are read after its voice. */
static uint8_t
watchdog_event_call_blocks_fallback(const dsd_call_snapshot* call) {
    if (call->identity_unread != 0U) {
        return 1U;
    }
    const int terminated = call->phase == DSD_CALL_PHASE_ENDED && call->end_reason == (uint8_t)DSD_CALL_END_TERMINATOR
                           && call->own_terminator != 0U;
    return DSD_SYNC_IS_YSF(call->protocol) && !terminated ? 1U : 0U;
}

static void
watchdog_event_current_init_base(const dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                 watchdog_event_current_ctx* ctx) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->severity = DSD_EVENT_SEVERITY_INFO;
    ctx->category = DSD_EVENT_CATEGORY_VOICE;
    ctx->protocol = DSD_SYNC_NONE;
    ctx->kind = DSD_CALL_KIND_UNKNOWN;
    ctx->subtype = slot == 0U ? state->dmrburstL : state->dmrburstR;
    watchdog_event_capture_render_env(state, slot, call, &ctx->env);

    if (!call || call->epoch == 0U) {
        return;
    }
    ctx->protocol = call->protocol;
    ctx->crc_invalid = call->crc_invalid;
    DSD_SNPRINTF(ctx->service_label, sizeof(ctx->service_label), "%s", call->service_label);
    ctx->receive_identity = call->receive_identity;
    ctx->analog_mode = call->analog_mode;
    ctx->kind = call->kind;
    ctx->category = call->kind == DSD_CALL_KIND_DATA ? DSD_EVENT_CATEGORY_DATA : DSD_EVENT_CATEGORY_VOICE;
    ctx->crypto = call->crypto;
    ctx->source_id = call->ota_source_id <= UINT32_MAX ? (uint32_t)call->ota_source_id : 0U;
    ctx->target_id = watchdog_event_call_target_id(call);
    ctx->svc_opts = call->service_options;
    ctx->emergency = call->emergency;
    ctx->priority = call->priority;
    ctx->enc = call->crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING || call->crypto == DSD_CALL_CRYPTO_ENCRYPTED
               || call->crypto == DSD_CALL_CRYPTO_DECRYPTABLE;
    ctx->alg_id = call->algid;
    ctx->key_id = call->kid;
    ctx->mi = call->mi;
    ctx->channel = call->channel;
    ctx->channel_kind = call->channel != 0U ? call->channel_kind : (uint8_t)DSD_CALL_CHANNEL_NONE;
    if (call->started_m > 0.0) {
        const double ref_m = (call->phase == DSD_CALL_PHASE_ENDED) ? call->ended_m : call->updated_m;
        if (ref_m >= call->started_m) {
            ctx->call_elapsed_s = ref_m - call->started_m;
            ctx->call_elapsed_valid = 1U;
        }
    }
    ctx->start_wall = call->start_wall;
    ctx->fallback_blocked = watchdog_event_call_blocks_fallback(call);
    ctx->source_zero_checked = (uint8_t)dsd_call_snapshot_source_zero_checked(call);
    DSD_SNPRINTF(ctx->src_str, sizeof ctx->src_str, "%s", call->source_text);
    (void)dsd_call_state_format_home_source(call, ctx->src_home, sizeof ctx->src_home);
    ctx->src_home_key = call->source_home.valid != 0U ? (((uint64_t)call->source_home.wacn & 0xFFFFFU) << 36)
                                                            | (((uint64_t)call->source_home.sysid & 0xFFFU) << 24)
                                                            | (call->source_home.unit & 0xFFFFFFU)
                                                      : 0U;
    ctx->src_home_withdrawn = (uint8_t)(call->source_home.valid == 0U && call->source_home.withdrawn != 0U);
    DSD_SNPRINTF(ctx->tgt_str, sizeof ctx->tgt_str, "%s", call->target_text);

    if (call->protocol == DSD_SYNC_ANALOG) {
        /* NFM or AM as the demodulator ran; ANALOG on audio input, where the mode is not known (issue #667). */
        DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "%s", dsd_analog_mode_name(call->analog_mode));
    }
    // The system and site ids are loaded from the received identity record
    // (watchdog_event_current_load_system()) and the access code's slot with the row's code
    // (watchdog_event_current_apply_code_identity()); the P25 string is set after the tuning load too.
}

// The system and site parts a row records, by sys id slot (the access code's slot is the row's code, set apart):
// P25 WACN, SYSID, -, RFSS, SITE; DMR Tier III system code; NXDN site and system (a Type-C location ID, else the IDAS
// site code and Type-D system ID); EDACS site, area and system; TETRA MCC, MNC and, in sys_id3, the direct mode mark.
// 0 is "not received", as before any was decoded.
//
// They come from the received identity record of the call's protocol family, never from decoder state a seed, a
// preset, a control-channel anchor or another carrier writes. The row takes them whole from the record of the reception
// the call began on (its generation is the call's dsd_call_snapshot::rx_gen): the record keeps them one
// consistent observation, a part it does not hold being one this carrier has not sent, or one a newer part invalidated
// (an IDAS site ID that disagreed with the Type-D system ID, another EDACS or P25 system), so the row drops it too.
// While the call is active it takes the live record; once it has ended, the record the canonical layer captured at the
// end transition (dsd_call_snapshot::ended_rx_id), so a part received after the last active render and before the end
// (a Phase 2 MAC_IDLE handles its broadcast before the call ends) counts. A record of another reception (reset since
// the call began: a boundary, a trunk-scan switch, another protocol; or kept across a retune or a change of P25 phase,
// issue #800), or no capture, leaves the row what it took last: a held drop-verdict or the finalize pass may run after
// a retune, a -Y hop or a trunk-scan switch, when the record already describes the next carrier.
//
// The row's site identity (Event_History::site_id: the site parts of the same record, which the event line prints
// from) is taken, frozen and left alone by exactly the same rule, beside the sys ids.
static void
watchdog_event_system_take_p25(const dsd_received_identity* id, uint32_t sys[5]) {
    const uint32_t valid = id->valid;
    sys[0] = (valid & DSD_RXID_P25_WACN) != 0U ? id->p25_wacn : 0U;
    sys[1] = (valid & DSD_RXID_P25_SYSID) != 0U ? id->p25_sysid : 0U;
    const int site = (valid & DSD_RXID_P25_SITE) != 0U;
    sys[3] = site ? id->p25_rfss : 0U;
    sys[4] = site ? id->p25_site : 0U;
}

static void
watchdog_event_system_take_nxdn(const dsd_received_identity* id, uint32_t sys[5]) {
    const uint32_t valid = id->valid;
    sys[0] = 0U;
    sys[1] = 0U;
    if ((valid & DSD_RXID_NXDN_LOCATION) != 0U) {
        sys[0] = id->nxdn_site;
        sys[1] = id->nxdn_sys;
        return;
    }
    if ((valid & DSD_RXID_NXDN_IDAS_SITE) != 0U) {
        sys[0] = id->nxdn_idas_site_code;
    } else if ((valid & DSD_RXID_NXDN_TYPED_SYSTEM) != 0U) {
        sys[0] = id->nxdn_typed_site;
    }
    if ((valid & DSD_RXID_NXDN_TYPED_SYSTEM) != 0U) {
        sys[1] = id->nxdn_typed_sys;
    }
}

static void
watchdog_event_system_take_edacs(const dsd_received_identity* id, uint32_t sys[5]) {
    const uint32_t valid = id->valid;
    sys[0] = (valid & DSD_RXID_EDACS_SITE) != 0U ? id->edacs_site : 0U;
    sys[1] = (valid & DSD_RXID_EDACS_AREA) != 0U ? id->edacs_area : 0U;
    sys[2] = (valid & DSD_RXID_EDACS_SYSTEM) != 0U ? id->edacs_system : 0U;
}

/* The system and site slots of @p family, taken whole from @p id when it is a record of @p family; the access code's
   slot and the TETRA direct mode mark are not system parts. */
static void
watchdog_event_system_take(const dsd_received_identity* id, dsd_rxid_family family, uint32_t sys[5]) {
    if (id->family != (uint8_t)family) {
        return;
    }
    const uint32_t valid = id->valid;
    switch (family) {
        case DSD_RXID_FAMILY_P25: watchdog_event_system_take_p25(id, sys); break;
        case DSD_RXID_FAMILY_NXDN: watchdog_event_system_take_nxdn(id, sys); break;
        case DSD_RXID_FAMILY_EDACS: watchdog_event_system_take_edacs(id, sys); break;
        case DSD_RXID_FAMILY_DMR: sys[0] = (valid & DSD_RXID_DMR_T3_SYSCODE) != 0U ? id->dmr_t3_syscode : 0U; break;
        case DSD_RXID_FAMILY_TETRA:
            sys[0] = (valid & DSD_RXID_TETRA_NET) != 0U ? id->tetra_mcc : 0U;
            sys[1] = (valid & DSD_RXID_TETRA_NET) != 0U ? id->tetra_mnc : 0U;
            break;
        default: break;
    }
}

/* The site identity (Event_History::site_id) beside the sys ids, by the same rule: the site parts of @p id
   (dsd_rxid_site_snapshot(), which leaves out what changes with the moment or the carrier and normalises the bytes, so
   identical renders leave identical rows) when it is a record of @p family. */
static void
watchdog_event_site_take(const dsd_received_identity* id, dsd_rxid_family family, dsd_received_identity* site) {
    if (id->family == (uint8_t)family) {
        dsd_rxid_site_snapshot(id, site);
    }
}

/* A direct mode carrier belongs to no network: no system parts, no site, the direct mode mark. */
static void
watchdog_event_system_direct_mode(uint32_t sys[5], dsd_received_identity* site) {
    sys[0] = 0U;
    sys[1] = 0U;
    sys[2] = 1U;
    DSD_MEMSET(site, 0, sizeof(*site));
}

/* A TETRA direct mode carrier (mobile to mobile, through a DM-REP or a DM-GATE): no network, no site. */
static int
watchdog_event_tetra_direct_mode(const dsd_state* state, int protocol) {
    const uint8_t mode = state->tetra_pub.mode;
    return DSD_SYNC_IS_TETRA(protocol) && mode >= DSD_TETRA_MODE_DMO_DIRECT
           && mode <= DSD_TETRA_MODE_DMO_REPEATER_GATEWAY;
}

static void
watchdog_event_system_from_record(const dsd_state* state, const dsd_call_snapshot* call, dsd_rxid_family family,
                                  uint32_t sys[5], dsd_received_identity* site) {
    if (DSD_SYNC_IS_TETRA(call->protocol)) {
        if (watchdog_event_tetra_direct_mode(state, call->protocol)) {
            watchdog_event_system_direct_mode(sys, site);
            return;
        }
        sys[2] = 0U;
    }
    /* The live record only while the reception is the one the call began on (its generation): a retune or a change of
       P25 phase keeps the record's epoch, and the system it then holds is another reception's. */
    if (dsd_state_reception_generation(state) == call->rx_gen) {
        watchdog_event_system_take(&state->rx_id, family, sys);
        watchdog_event_site_take(&state->rx_id, family, site);
    }
}

/* What a row this epoch staged already took, as a render starts from it. */
static void
watchdog_event_system_from_staged(const Event_History* staged, int staged_is_own, dsd_rxid_family family,
                                  uint32_t sys[5], dsd_received_identity* site) {
    if (!staged_is_own || staged == NULL || dsd_rxid_family_for_sync((int)staged->systype) != family) {
        return;
    }
    sys[0] = staged->sys_id1;
    sys[1] = staged->sys_id2;
    sys[2] = staged->sys_id3;
    sys[3] = staged->sys_id4;
    sys[4] = staged->sys_id5;
    DSD_MEMCPY(site, &staged->site_id, sizeof(*site));
}

static void
watchdog_event_current_load_system(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                   const Event_History* staged, int staged_is_own, watchdog_event_current_ctx* ctx) {
    if (call == NULL || call->epoch == 0U) {
        return;
    }
    const dsd_rxid_family family = dsd_rxid_family_for_sync(call->protocol);
    if (family == DSD_RXID_FAMILY_NONE || family == DSD_RXID_FAMILY_OTHER || DSD_SYNC_IS_M17(call->protocol)
        || DSD_SYNC_IS_DPMR(call->protocol)) {
        return; /* no system or site beyond the access code */
    }
    uint32_t sys[5] = {0U, 0U, 0U, 0U, 0U};
    dsd_received_identity* const site = &ctx->site_id; /* zeroed with the ctx */
    watchdog_event_system_from_staged(staged, staged_is_own, family, sys, site);
    if (call->phase == DSD_CALL_PHASE_ACTIVE && opts->playfiles == 0) {
        watchdog_event_system_from_record(state, call, family, sys, site);
    } else if (call->phase == DSD_CALL_PHASE_ENDED && opts->playfiles == 0) {
        if (call->ended_tetra_direct != 0U) {
            /* direct mode leaves the record empty: the mark is the call's own */
            watchdog_event_system_direct_mode(sys, site);
        } else {
            watchdog_event_system_take(&call->ended_rx_id, family, sys); /* the record when it ended */
            watchdog_event_site_take(&call->ended_rx_id, family, site);
        }
    }
    ctx->sys_id1 = sys[0];
    ctx->sys_id2 = sys[1];
    ctx->sys_id3 = sys[2];
    ctx->sys_id4 = sys[3];
    ctx->sys_id5 = sys[4];
}

/* The reception identity of a row (dsd_event_rx_scope) from @p rx, with @p tuned_hz as the carrier, for a scope of the
 * tuned frequency and the P25 NAC discriminator, and the reception generation @p rx was read under (@p gen); no scope
 * for the callsign protocols (M17, D-STAR), whose positions carry none either. */
static void
watchdog_event_rx_scope_take(dsd_event_rx_scope* out, int protocol, const dsd_received_identity* rx, uint32_t tuned_hz,
                             uint64_t gen) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->resolved = 1U;
    out->rx_gen = gen;
    out->epoch_known = 1U;
    out->tuned_hz = (int64_t)tuned_hz;
    if (DSD_SYNC_IS_M17(protocol) || DSD_SYNC_IS_DSTAR(protocol)) {
        return;
    }
    (void)dsd_position_scope_from_rxid(rx, tuned_hz, &out->scope);
    out->identity_freq_hz = out->scope.kind == (uint8_t)DSD_POS_SCOPE_P25_NAC ? (int64_t)tuned_hz : 0;
}

/* The row's reception identity, by the rule its site follows (watchdog_event_current_load_system()). While the call is
 * active on the reception it began on (its generation, dsd_state_reception_generation()), the live record (with the
 * tuned frequency) is read again on every render: the record fills in without moving its epoch, so a scope learned
 * mid-call (a network after the NAC, an EDACS system after the site) replaces a weaker one. Otherwise this epoch's row
 * keeps what it read; a row that never read one takes the record as the call ended, with the frequency this render
 * gives the row (@p row_hz). Playing back files no scope is read: the row has only the generation its call began on. */
static void
watchdog_event_current_load_rx_scope(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                     Event_History* item, int staged_is_own, int64_t row_hz) {
    if (call == NULL || call->epoch == 0U || opts->playfiles != 0) {
        DSD_MEMSET(&item->rx_scope, 0, sizeof(item->rx_scope));
        if (call != NULL && call->epoch != 0U) {
            item->rx_scope.rx_gen = call->rx_gen;
            item->rx_scope.epoch_known = 1U;
        }
        return;
    }
    /* The live record only while the reception is still the one the call began on: the same generation, so a scope a
       retune or a change of P25 phase brought (the record keeps its epoch across both) is never the row's. */
    const uint64_t gen = dsd_state_reception_generation(state);
    if (call->phase == DSD_CALL_PHASE_ACTIVE && gen == call->rx_gen) {
        watchdog_event_rx_scope_take(&item->rx_scope, call->protocol, &state->rx_id, dsd_opts_tuned_freq_hz(opts), gen);
        return;
    }
    if (staged_is_own && item->rx_scope.resolved) {
        return;
    }
    DSD_MEMSET(&item->rx_scope, 0, sizeof(item->rx_scope));
    if (call->phase == DSD_CALL_PHASE_ENDED) {
        const uint32_t hz = (row_hz > 0 && row_hz <= (int64_t)UINT32_MAX) ? (uint32_t)row_hz : 0U;
        watchdog_event_rx_scope_take(&item->rx_scope, call->protocol, &call->ended_rx_id, hz, call->rx_gen);
    }
}

static void
watchdog_event_current_apply_ysf(dsd_state* state, Event_History* item, watchdog_event_current_ctx* ctx) {
    watchdog_event_set_ysf_text_message(state, item);

    DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "%s", "YSF");
}

// The system identity string is set after the tuning load (watchdog_event_current_apply_code_identity()).
static void
watchdog_event_current_apply_m17(const dsd_state* state, watchdog_event_current_ctx* ctx) {
    ctx->sys_id1 = ctx->svc_opts & 0xFU;
    (void)state;
}

static void
watchdog_event_current_apply_dstar(const dsd_state* state, watchdog_event_current_ctx* ctx) {
    DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "%s", "DSTAR");
    (void)state;
}

// Run after watchdog_event_current_load_tuning(): the DMR, NXDN, P25, M17, dPMR and TETRA identities name the row's
// access code, so the string a merge rebuilds from the merged row (watchdog_event_rebuild_code_sysid()) and the event
// line agree with it. The access code's sys id slot (DMR sys_id2, P25 and NXDN sys_id3) holds the row's code too --
// the code the call was heard with, never a Phase 2 seed, a stand-in or a code decoded after the call -- or its "not
// decoded" value (DMR 16, P25 0, NXDN (unsigned)-1): 0 is a DMR and NXDN code.
static void
watchdog_event_current_apply_code_identity(watchdog_event_current_ctx* ctx) {
    if (DSD_SYNC_IS_DMR(ctx->protocol)) {
        ctx->sys_id2 = ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE ? (uint32_t)ctx->access_code : 16U;
    } else if (DSD_SYNC_IS_NXDN(ctx->protocol)) {
        ctx->sys_id3 = ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_RAN ? (uint32_t)ctx->access_code : 0xFFFFFFFFU;
    } else if (DSD_SYNC_IS_P25(ctx->protocol)) {
        ctx->sys_id3 = ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_NAC ? (uint32_t)ctx->access_code : 0U;
    }
    if (DSD_SYNC_IS_DMR(ctx->protocol)) {
        watchdog_event_format_dmr_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), ctx->sys_id1,
                                        ctx->access_code_kind, ctx->access_code);
    } else if (DSD_SYNC_IS_NXDN(ctx->protocol)) {
        watchdog_event_format_nxdn_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), ctx->sys_id1, ctx->sys_id2,
                                         ctx->access_code_kind, ctx->access_code);
    } else if (DSD_SYNC_IS_P25(ctx->protocol)) {
        const uint32_t sys_id[5] = {ctx->sys_id1, ctx->sys_id2, ctx->sys_id3, ctx->sys_id4, ctx->sys_id5};
        watchdog_event_format_p25_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), sys_id, ctx->access_code_kind,
                                        ctx->access_code);
    } else if (DSD_SYNC_IS_M17(ctx->protocol)) {
        watchdog_event_format_m17_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), ctx->access_code_kind,
                                        ctx->access_code);
    } else if (DSD_SYNC_IS_DPMR(ctx->protocol)) {
        watchdog_event_format_dpmr_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), ctx->access_code_kind,
                                         ctx->access_code);
    } else if (DSD_SYNC_IS_TETRA(ctx->protocol)) {
        const uint32_t sys_id[3] = {ctx->sys_id1, ctx->sys_id2, ctx->sys_id3};
        watchdog_event_format_tetra_sysid(ctx->sysid_string, sizeof(ctx->sysid_string), sys_id, ctx->access_code_kind,
                                          ctx->access_code);
    }
}

// Whether the row is an EDACS all-call's, by the text its call published: a row rebuilt from the ring knows it too.
static int
watchdog_event_is_edacs_all_call(const watchdog_event_current_ctx* ctx) {
    return dsd_call_text_is_edacs_all_call(ctx->protocol, ctx->target_id, ctx->tgt_str);
}

// A radio ID under standard addressing, a private call's callee or any call's caller: "LID_1234", "LID_UNK" when unknown.
static void
watchdog_event_edacs_lid_label(uint32_t lid, char* out, size_t out_size) {
    if (lid != 0U) {
        DSD_SNPRINTF(out, out_size, "LID_%u", lid);
    } else {
        DSD_SNPRINTF(out, out_size, "LID_UNK");
    }
}

// The options the row's text names. A played file's call has no grant to state its type: its kind, the file's
// "call_type", says group or individual.
static uint16_t
watchdog_event_edacs_options(const watchdog_event_current_ctx* ctx) {
    if ((ctx->env.replay & DSD_CALL_REPLAY_PLAYED) == 0U) {
        return ctx->svc_opts;
    }
    const uint16_t type = ctx->kind == DSD_CALL_KIND_GROUP_VOICE     ? EDACS_IS_GROUP
                          : ctx->kind == DSD_CALL_KIND_PRIVATE_VOICE ? EDACS_IS_INDIVIDUAL
                                                                     : 0U;
    return (uint16_t)(ctx->svc_opts | type);
}

// An ID of a played file's call, or "__UNK" for one the file leaves out: never group 0, which it does not say.
static void
watchdog_event_edacs_played_id(uint32_t id, char* out, size_t out_size) {
    if (id != 0U) {
        DSD_SNPRINTF(out, out_size, "%07u", id);
    } else {
        DSD_SNPRINTF(out, out_size, "__UNK");
    }
}

// Run after watchdog_event_current_load_system(): the string names the site that loaded. A played file names no site
// and no addressing mode, so its row has neither, and keeps its IDs as the numbers the file gave.
static void
watchdog_event_current_apply_edacs(const dsd_state* state, watchdog_event_current_ctx* ctx) {
    char sup_str[200];
    watchdog_event_build_edacs_sup_str(watchdog_event_edacs_options(ctx), 1, sup_str, sizeof(sup_str));
    if ((ctx->env.replay & DSD_CALL_REPLAY_PLAYED) != 0U) {
        DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "EDACS%s", sup_str);
        return;
    }

    DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "EDACS_SITE_%03u", (unsigned)ctx->sys_id1);
    watchdog_event_str_append(ctx->sysid_string, sizeof(ctx->sysid_string), sup_str);

    if (state->ea_mode == 0) {
        /* Only a group number has an agency, fleet and subfleet: an all-call keeps its own text, and a private call is
           to a radio (issue #1009). */
        if (ctx->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
            watchdog_event_edacs_lid_label(ctx->target_id, ctx->tgt_str, sizeof(ctx->tgt_str));
        } else if (!watchdog_event_is_edacs_all_call(ctx)) {
            int afs = (int)ctx->target_id;
            int a = (afs >> state->edacs_a_shift) & state->edacs_a_mask;
            int f = (afs >> state->edacs_f_shift) & state->edacs_f_mask;
            int s = afs & state->edacs_s_mask;
            DSD_SNPRINTF(ctx->tgt_str, sizeof(ctx->tgt_str), "%03d_AFS_%02d_%02d%01d", afs, a, f, s);
        }
        watchdog_event_edacs_lid_label(ctx->source_id, ctx->src_str, sizeof(ctx->src_str));
    }
}

static void
watchdog_event_current_apply_protocol_metadata(dsd_state* state, Event_History* item, watchdog_event_current_ctx* ctx) {
    if (DSD_SYNC_IS_YSF(ctx->protocol)) {
        watchdog_event_current_apply_ysf(state, item, ctx);
    }

    if (DSD_SYNC_IS_M17(ctx->protocol)) {
        watchdog_event_current_apply_m17(state, ctx);
    }

    if (DSD_SYNC_IS_DSTAR(ctx->protocol)) {
        watchdog_event_current_apply_dstar(state, ctx);
    }

    if (DSD_SYNC_IS_EDACS(ctx->protocol)) {
        watchdog_event_current_apply_edacs(state, ctx);
    }
}

// Whether the call's recording may be exported to rdio-scanner (issue #773 D7), judged with the labels as the media
// gates judge the call: its policy target, the over-the-air target's final blocks, then the radio part (see
// dsd_audio_stream_export_allowed()). The verdict is recording-owned: it rides the staged row into the WAV close
// (close_and_rename_wav_file_ex(), reached by every close path), so the recording a close publishes is exported only
// when the row it is named from allows it; recordings already exported are not recalled.
//
// Re-judged on every render, so a source learned mid-call or a policy edit counts at the close. A patched P25 call is
// judged on its member talkgroup only while it is active (patch membership is read from the live call); once it has
// ended, the staged row's own talkgroup -- this epoch's, when staged_is_own -- is kept, so the finalize pass does not
// re-judge it on the supergroup.
static void
watchdog_event_judge_stream_export(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                   const Event_History* staged, int staged_is_own, uint8_t* blocked,
                                   uint32_t* policy_target_id) {
    *blocked = 0U;
    *policy_target_id = 0U;
    if (call == NULL || call->epoch == 0U) {
        return;
    }
    const uint32_t pinned =
        (call->phase != DSD_CALL_PHASE_ACTIVE && staged_is_own && staged != NULL) ? staged->policy_target_id : 0U;
    uint32_t judged = 0U;
    *blocked = dsd_audio_stream_export_allowed(opts, state, call, pinned, &judged) ? 0U : 1U;
    *policy_target_id = judged;
}

static void
watchdog_event_current_load_stream_export(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                          const Event_History* staged, int staged_is_own,
                                          watchdog_event_current_ctx* ctx) {
    watchdog_event_judge_stream_export(opts, state, call, staged, staged_is_own, &ctx->stream_blocked,
                                       &ctx->policy_target_id);
}

static void
watchdog_event_current_load_labels(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                   const Event_History* staged, int staged_is_own, watchdog_event_current_ctx* ctx) {
    ctx->t_name_loaded = 0;
    ctx->s_name_loaded = 0;

    if (ctx->target_id != 0
        && dsd_call_target_label_lookup(state, ctx->kind, ctx->target_id, ctx->t_mode, sizeof(ctx->t_mode), ctx->t_name,
                                        sizeof(ctx->t_name))) {
        ctx->t_name_loaded = 1;
    }

    if (ctx->source_id != 0
        && dsd_source_label_lookup(state, ctx->source_id, ctx->s_mode, sizeof(ctx->s_mode), ctx->s_name,
                                   sizeof(ctx->s_name))) {
        ctx->s_name_loaded = 1;
    }
    watchdog_event_current_load_stream_export(opts, state, call, staged, staged_is_own, ctx);
}

// The scan channel this epoch is being heard on, asked exactly once: the epoch's first render
// resolves it and every later render of that epoch copies the staged row's answer back. Under -Y
// the scanner advances lcn_freq_roll before the call ends and the row is rendered once more on the
// finalize pass, so asking again would relabel a finished transmission with a channel it was never
// heard on.
//
// The staged row holds this epoch's answer only when the slot's lifecycle has opened the rendered
// call's epoch (staged_is_own). On that canonical path the row is cleared between epochs --
// retire_staged_row(), history_authoritative() and finalize_ended() all init it -- and every
// canonical render opens the epoch before it renders: dsd_event_sync_slot(),
// watchdog_event_current(), dsd_event_note_current_call() and a canonical call notice. A notice for
// a call that is not the slot's canonical one -- the P25 encryption lockout's synthetic snapshot for
// a grant -- renders with no lifecycle, into a blank row
// (watchdog_event_emit_noncanonical_notice()). The flag keeps any render whose lifecycle does not
// own the row from reusing another call's answer; such a render resolves the label live, as a data
// notice does.
//
// Who held the tuner right now: the operator (state->operator_tuned) and whether a scan was
// running (-Y on, or a trunk scan that owns the tuner), and whether the tuning moved since the run
// began (dsd_state_tuning_moved(), issue #903). Read once, with the label, so the stamps describe
// the call's first render and not whichever session ends it.
static void
watchdog_event_stamp_tuner_owner(const dsd_opts* opts, const dsd_state* state, uint8_t* operator_tuned,
                                 uint8_t* scan_member, uint8_t* tuning_moved) {
    *operator_tuned = (state != NULL && state->operator_tuned != 0U) ? 1U : 0U;
    *scan_member = (opts != NULL && (opts->scanner_mode == 1 || dsd_trunk_scan_owns_tuner(opts, state))) ? 1U : 0U;
    *tuning_moved = (state != NULL && dsd_state_tuning_moved(state)) ? 1U : 0U;
}

// The -Y scan-list row a call heard now is heard on (issue #903; Event_History::scan_list_row, scan_list_rev): the row
// the channel label is taken from, by its index and its list's identity. Read with the label, as the tuner owner is.
static void
watchdog_event_stamp_scan_list_row(const dsd_opts* opts, const dsd_state* state, uint32_t* row, uint64_t* rev) {
    const int heard = dsd_channel_label_scan_list_row(opts, state);
    *row = heard >= 0 ? (uint32_t)heard + 1U : 0U;
    *rev = heard >= 0 ? state->lcn_list_rev : 0U;
}

// The verdict is carried by its own flag rather than inferred from a non-empty label, because an
// unnamed scan-list row resolves to an empty label and that is an answer too: a -Y list with only
// some rows named is the ordinary case, and keying on emptiness would leave those epochs asking
// again on every render. It is not inferred from event_start_time either -- that is stamped only
// when opts->playfiles == 0 and the call's elapsed is valid, so it is absent on exactly the paths
// that would then silently re-resolve.
static void
watchdog_event_current_load_channel_label(const dsd_opts* opts, const dsd_state* state, const Event_History* staged,
                                          int staged_is_own, watchdog_event_current_ctx* ctx) {
    if (staged_is_own && staged != NULL && staged->channel_label_resolved != 0U) {
        DSD_SNPRINTF(ctx->channel_label, sizeof(ctx->channel_label), "%s", staged->channel_label);
        ctx->channel_label_resolved = 1U;
        ctx->operator_tuned = staged->operator_tuned;
        ctx->scan_member = staged->scan_member;
        ctx->tuning_moved = staged->tuning_moved;
        ctx->scan_list_row = staged->scan_list_row;
        ctx->scan_list_rev = staged->scan_list_rev;
        /* A latch (issue #903): live only while the input was live when the row began and at every render since. */
        ctx->live_input = (uint8_t)(staged->live_input != 0U && dsd_opts_input_is_live(opts));
        return;
    }
    (void)dsd_channel_label_current(opts, state, ctx->channel_label, sizeof(ctx->channel_label));
    ctx->channel_label_resolved = 1U;
    watchdog_event_stamp_tuner_owner(opts, state, &ctx->operator_tuned, &ctx->scan_member, &ctx->tuning_moved);
    watchdog_event_stamp_scan_list_row(opts, state, &ctx->scan_list_row, &ctx->scan_list_rev);
    /* Whether the input is live as the row begins (issue #903); later renders and the commit only clear it. */
    ctx->live_input = (uint8_t)dsd_opts_input_is_live(opts);
}

// The verified talkgroup proof the row carries (issue #903): the call's frozen one
// (dsd_call_state_note_verified_target()) when the staged row is this epoch's own, else none. A notice for a call
// that is not the slot's canonical one (a grant's synthetic snapshot) renders with no lifecycle, so it never carries
// a proof, nor does any render over another epoch's row. Classified once, at the note: a render only copies.
static void
watchdog_event_current_load_heard(const dsd_call_snapshot* call, int staged_is_own, watchdog_event_current_ctx* ctx) {
    if (!staged_is_own || call == NULL) {
        ctx->heard_variant = (uint8_t)DSD_HEARD_TG_NONE;
        ctx->heard_id = 0U;
        return;
    }
    ctx->heard_variant = call->heard_variant;
    ctx->heard_id = call->heard_variant != (uint8_t)DSD_HEARD_TG_NONE ? call->heard_id : 0U;
    /* A proof noted while the input was not live leaves the row that carries it not live (loaded after the label). */
    if (call->heard_variant != (uint8_t)DSD_HEARD_TG_NONE && call->heard_live_input == 0U) {
        ctx->live_input = 0U;
    }
}

// The frequency the call was heard on and the access code it was heard with, resolved per render
// against the staged row, which holds what earlier renders of this epoch decided -- when it is this
// epoch's own (staged_is_own; see load_channel_label() above). Otherwise its frequency and code
// describe another call, so neither is reused, and the render reads only the call's own frequency
// and the live receiver, as a data notice does.
//
// Frequency. The call's own frequency -- one its message carried, or the voice channel a trunking
// receiver followed -- names the carrier exactly and is taken on every render, in any phase. Without
// one, the receiver's tuned frequency is asked exactly once, on the epoch's first render while the
// call is active, and later renders copy the staged answer back, as the channel label is pinned.
// Asking again while the call is still live would label it with the next channel, in two windows:
// a typed -Y row's queued tune writes rtlsdr_center_freq (rtl_sdr_fm.cpp) before
// channel_scan_commit() ends the outgoing calls, and app-control command handlers render the
// still-live call in between; and trunk_scan_switch_to() restores the next target's decoder state
// before it retunes. An epoch first rendered after its end takes no tuner reading at all: by then
// the receiver may be on the next channel, and unknown is safer than wrong. Playing back files
// (--playfiles), the tuner is not what the recording was heard on, so it is never asked.
//
// Access code. While the call is active, a valid live code replaces the staged one, so a colour
// code that locks after the call opened still lands; a sentinel (DMR 16, a P25 nac cleared by a
// no-carrier pass, an NXDN RAN of (unsigned)-1) means "nothing decoded now" and never erases a
// known code. Once the call has ended the code is frozen, known or unknown: a held drop-verdict or
// finalize pass can run after a -Y hop or a trunk-scan snapshot restore, and must not label the
// call with the next carrier's code. A staged code is reused only when its kind is the one the
// call's protocol carries. Under --playfiles no code is taken: the SDRTrunk JSON reader writes
// dmr_color_code = 0 for every file, which describes no carrier.
static void
watchdog_event_current_load_tuning(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                                   const Event_History* staged, int staged_is_own, watchdog_event_current_ctx* ctx) {
    ctx->freq_hz = 0;
    ctx->access_code_kind = (uint8_t)DSD_ACCESS_CODE_NONE;
    ctx->access_code = 0U;
    if (call == NULL || call->epoch == 0U) {
        return;
    }
    if (!staged_is_own) {
        staged = NULL;
    }
    const int live = call->phase == DSD_CALL_PHASE_ACTIVE && opts->playfiles == 0;

    if (call->frequency_hz > 0) {
        ctx->freq_hz = call->frequency_hz;
    } else if (staged != NULL && staged->freq_hz != 0) {
        ctx->freq_hz = staged->freq_hz;
    } else if (live) {
        ctx->freq_hz = (int64_t)dsd_opts_tuned_freq_hz(opts);
    }

    const uint8_t protocol_kind = (uint8_t)dsd_access_code_kind_for_protocol(call->protocol);
    if (staged != NULL && protocol_kind != (uint8_t)DSD_ACCESS_CODE_NONE && staged->access_code_kind == protocol_kind) {
        ctx->access_code_kind = staged->access_code_kind;
        ctx->access_code = staged->access_code;
    }
    uint8_t live_kind = (uint8_t)DSD_ACCESS_CODE_NONE;
    uint16_t live_code = 0U;
    if (live
        && dsd_access_code_current(state, call->protocol, call->service_options, call->has_service_metadata, &live_kind,
                                   &live_code)) {
        ctx->access_code_kind = live_kind;
        ctx->access_code = live_code;
    }
}

// Whether @p ctx stamps its row from the call's own first-sample wall anchor: an analog row whose call was begun with
// one (issue #667). Every other row, and an analog one begun without it, is stamped from the render's clock.
static int
watchdog_event_ctx_wall_anchored(const watchdog_event_current_ctx* ctx) {
    return ctx->protocol == DSD_SYNC_ANALOG && ctx->start_wall > 0.0;
}

// The whole second a row is stamped and prefixed with: the decode clock's wall reading, floored. Every row builder
// reads this one clock, so a status or notice row stamped just after a voice row never carries an earlier second (the
// terminal History orders rows by their prefix, ui_history.c). dsd_decode_time() would not do: live it is time(), the
// coarse clock, which can read a second behind at a boundary.
static time_t
watchdog_event_decode_second(void) {
    return (time_t)floor(dsd_decode_now_realtime_s());
}

// The row's start and end stamps, outside --playfiles (which keeps the stamp the file reader gave the row), from the
// render's one decode-clock reading @p now_wall.
static void
watchdog_event_current_stamp_item(Event_History* item, const watchdog_event_current_ctx* ctx, double now_wall) {
    item->event_time = (time_t)floor(now_wall);
    if (watchdog_event_ctx_wall_anchored(ctx)) {
        // Both from the fractional anchor, the end from the full sum before it is truncated: a call that began at
        // x.9 and ran 0.6 s ends in the next second, which start + (time_t)elapsed would put a second early.
        item->event_start_time = (time_t)floor(ctx->start_wall);
        if (ctx->call_elapsed_valid) {
            item->event_time = (time_t)floor(ctx->start_wall + ctx->call_elapsed_s);
        }
        return;
    }
    if (ctx->call_elapsed_valid) {
        // The second the call began: the render's reading less the elapsed time, floored once. Flooring the two apart
        // (floor(now) - floor(elapsed)) files a call that began at 99.95 s and was first rendered at 100.02 s in
        // second 100. Stamped once, on the epoch's first render: the elapsed time runs to the call's last update, not
        // to the render, so a later render would file it later, and the committed value is whatever the last render
        // happened to say. The retire/commit paths clear the staged row between epochs and the caller drops another
        // epoch's, so a nonzero stamp here is always this epoch's own.
        if (item->event_start_time == 0) {
            item->event_start_time = (time_t)floor(now_wall - ctx->call_elapsed_s);
        }
        // Anchored to the fixed start plus the canonical epoch's own elapsed, so
        // event_time - event_start_time is exactly the epoch's elapsed on every
        // render — including under Android doze and NTP steps, which move the
        // wall clock without moving the call's monotonic timeline.
        item->event_time = item->event_start_time + (time_t)ctx->call_elapsed_s;
    }
}

static void
watchdog_event_current_update_item(const dsd_opts* opts, dsd_state* state, uint8_t slot, Event_History* item,
                                   const watchdog_event_current_ctx* ctx, double now_wall, int staged_is_own) {
    item->write = 0;
    item->crc_invalid = ctx->crc_invalid;
    dsd_event_history_item_set_metadata(
        item, dsd_crc_is_failed(ctx->crc_invalid) ? DSD_EVENT_SEVERITY_WARNING : ctx->severity, ctx->category);
    if (ctx->protocol != DSD_SYNC_NONE) {
        item->systype = ctx->protocol;
    } else {
        item->systype = 39;
    }
    item->subtype = ctx->subtype;
    item->gi = ctx->kind == DSD_CALL_KIND_GROUP_VOICE ? 0 : ctx->kind == DSD_CALL_KIND_PRIVATE_VOICE ? 1 : -1;
    item->sys_id1 = ctx->sys_id1;
    item->sys_id2 = ctx->sys_id2;
    item->sys_id3 = ctx->sys_id3;
    item->sys_id4 = ctx->sys_id4;
    item->sys_id5 = ctx->sys_id5;
    DSD_MEMCPY(&item->site_id, &ctx->site_id, sizeof(item->site_id));
    item->enc = ctx->enc;
    item->emergency = ctx->emergency;
    item->priority = ctx->priority;
    item->enc_alg = ctx->alg_id;
    item->enc_key = ctx->key_id;
    item->mi = ctx->mi;
    item->svc = ctx->svc_opts;
    item->source_id = ctx->source_id;
    item->target_id = ctx->target_id;
    item->policy_target_id = ctx->policy_target_id;
    item->stream_blocked = ctx->stream_blocked;
    item->fallback_blocked = ctx->fallback_blocked;
    item->source_zero_checked = ctx->source_zero_checked;
    item->replay = ctx->env.replay;
    item->channel = ctx->channel;
    item->call_channel_kind = ctx->channel_kind;
    item->analog_mode = ctx->analog_mode;
    item->freq_hz = ctx->freq_hz;
    item->access_code_kind = ctx->access_code_kind;
    item->access_code = ctx->access_code;
    // Of what this function writes, the start stamp is the one value a render reuses from the staged
    // row (event_time is re-derived below, or under --playfiles left as the file reader stamped the
    // row for the recording), and that row is this epoch's only when staged_is_own (see
    // load_channel_label()). A notice for a call that is not the slot's canonical one renders over
    // another epoch's staged row, whose stamp is when that other call started: the notice starts from
    // its own call instead, or not at all when that call has no start of its own.
    if (!staged_is_own) {
        item->event_start_time = 0;
    }
    if (opts->playfiles == 0) {
        watchdog_event_current_stamp_item(item, ctx, now_wall);
    }

    DSD_SNPRINTF(item->sysid_string, sizeof(item->sysid_string), "%s", ctx->sysid_string);
    DSD_SNPRINTF(item->src_str, sizeof(item->src_str), "%s", ctx->src_str);
    DSD_SNPRINTF(item->src_home, sizeof(item->src_home), "%s", ctx->src_home);
    item->src_home_key = ctx->src_home_key;
    item->src_home_withdrawn = ctx->src_home_withdrawn;
    DSD_SNPRINTF(item->tgt_str, sizeof(item->tgt_str), "%s", ctx->tgt_str);
    DSD_SNPRINTF(item->t_name, sizeof(item->t_name), "%s", ctx->t_name);
    DSD_SNPRINTF(item->s_name, sizeof(item->s_name), "%s", ctx->s_name);
    DSD_SNPRINTF(item->t_mode, sizeof(item->t_mode), "%s", ctx->t_mode);
    DSD_SNPRINTF(item->s_mode, sizeof(item->s_mode), "%s", ctx->s_mode);
    DSD_SNPRINTF(item->channel_label, sizeof(item->channel_label), "%s", ctx->channel_label);
    item->channel_label_resolved = ctx->channel_label_resolved;
    item->operator_tuned = ctx->operator_tuned;
    item->scan_member = ctx->scan_member;
    item->tuning_moved = ctx->tuning_moved;
    item->scan_list_row = ctx->scan_list_row;
    item->scan_list_rev = ctx->scan_list_rev;
    item->heard_variant = ctx->heard_variant;
    item->heard_id = ctx->heard_id;
    item->live_input = ctx->live_input;
    (void)dsd_event_pos_requalify_row(item);
    (void)state;
    (void)slot;
}

static void
watchdog_event_current_build_event_text_ids(const watchdog_event_current_ctx* ctx, const char* datestr,
                                            const char* timestr, const char* sys_string, char* event_string,
                                            size_t event_size) {
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %s SRC: %s ", datestr, timestr, sys_string, ctx->tgt_str,
                 ctx->src_str);
    if (ctx->enc) {
        /* Neither protocol has encryption on air: a played YSF file that says its call is, and is muted for it. */
        watchdog_event_str_append(event_string, event_size, "ENC; ");
    }
}

static void
watchdog_event_current_build_event_m17(const watchdog_event_current_ctx* ctx, const char* datestr, const char* timestr,
                                       const char* sys_string, char* event_string, size_t event_size) {
    char can_buf[12];
    const char* can = watchdog_event_code_text(
        can_buf, sizeof can_buf, ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_CAN, ctx->access_code, 1);
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %s SRC: %s CAN: %s;", datestr, timestr, sys_string,
                 ctx->tgt_str, ctx->src_str, can);
}

static void
watchdog_event_current_build_event_dpmr(const watchdog_event_current_ctx* ctx, const char* datestr, const char* timestr,
                                        const char* sys_string, char* event_string, size_t event_size) {
    // The row's decoded colour code (issue #575): dPMR names no channel, so the call's channel is 0.
    char cc_buf[12];
    const char* cc = watchdog_event_code_text(
        cc_buf, sizeof cc_buf, ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, ctx->access_code, 1);
    DSD_SNPRINTF(event_string, event_size, "%s %s %s CC: %s; TGT: %s; SRC: %s; ", datestr, timestr, sys_string, cc,
                 ctx->tgt_str, ctx->src_str);
    if (ctx->enc) {
        watchdog_event_str_append(event_string, event_size, "Scrambler Enc; ");
    }
}

// Whether the row's site identity holds @p part (a DSD_RXID_* bit; the site keeps only its own family's).
static int
watchdog_event_site_has(const watchdog_event_current_ctx* ctx, uint32_t part) {
    return (ctx->site_id.valid & part) != 0U;
}

// The EDACS site parts of the row, each from its valid bit, in @p ea (extended addressing) form: "SITE: s[:a][.SYS]; "
// with the site, else "[AREA: a; ][SYS: SYS; ]"; standard: "Site: s; ". A part not received is left out.
static void
watchdog_event_edacs_site_text(const watchdog_event_current_ctx* ctx, int ea, char* out, size_t out_size) {
    const dsd_received_identity* id = &ctx->site_id;
    char area[16] = "";
    char sys[16] = "";
    out[0] = '\0';
    if (!ea) {
        if (watchdog_event_site_has(ctx, DSD_RXID_EDACS_SITE)) {
            DSD_SNPRINTF(out, out_size, "Site: %u; ", (unsigned)id->edacs_site);
        }
        return;
    }
    const int site = watchdog_event_site_has(ctx, DSD_RXID_EDACS_SITE);
    if (watchdog_event_site_has(ctx, DSD_RXID_EDACS_AREA)) {
        DSD_SNPRINTF(area, sizeof area, site ? ":%u" : "AREA: %u; ", (unsigned)id->edacs_area);
    }
    if (watchdog_event_site_has(ctx, DSD_RXID_EDACS_SYSTEM)) {
        DSD_SNPRINTF(sys, sizeof sys, site ? ".%04X" : "SYS: %04X; ", (unsigned)id->edacs_system);
    }
    if (site) {
        DSD_SNPRINTF(out, out_size, "SITE: %u%s%s; ", (unsigned)id->edacs_site, area, sys);
    } else {
        DSD_SNPRINTF(out, out_size, "%s%s", area, sys);
    }
}

// Whom the row's call is to: "TGT: All call", the number in extended addressing, and in standard the radio of a private
// call or the AFS of a group.
static void
watchdog_event_edacs_target_text(const watchdog_event_current_ctx* ctx, int ea, char* out, size_t out_size) {
    if (watchdog_event_is_edacs_all_call(ctx)) {
        DSD_SNPRINTF(out, out_size, "TGT: %s", ctx->tgt_str);
        return;
    }
    if (ea) {
        DSD_SNPRINTF(out, out_size, "TGT: %07u", (unsigned)ctx->target_id);
        return;
    }
    if (ctx->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        DSD_SNPRINTF(out, out_size, "TGT: %05u", (unsigned)ctx->target_id);
        return;
    }
    int afs = (int)ctx->target_id;
    int a = (afs >> ctx->env.edacs_a_shift) & ctx->env.edacs_a_mask;
    int f = (afs >> ctx->env.edacs_f_shift) & ctx->env.edacs_f_mask;
    int s = afs & ctx->env.edacs_s_mask;
    char afs_str[DSD_EDACS_AFS_TEXT_SIZE];
    getAfsStringFromBits(ctx->env.edacs_a_bits, ctx->env.edacs_f_bits, ctx->env.edacs_s_bits, afs_str, a, f, s);
    DSD_SNPRINTF(out, out_size, "AFS: %s (%04d)", afs_str, afs);
}

static void
watchdog_event_current_build_event_edacs(const watchdog_event_current_ctx* ctx, const char* datestr,
                                         const char* timestr, const char* sys_string, char* event_string,
                                         size_t event_size) {
    char sup_str[200];
    watchdog_event_build_edacs_sup_str(watchdog_event_edacs_options(ctx), 0, sup_str, sizeof(sup_str));
    if ((ctx->env.replay & DSD_CALL_REPLAY_PLAYED) != 0U) {
        /* A played file's call: no channel, site or AFS to name (watchdog_event_current_apply_edacs()). */
        char target_str[16];
        char source_str[16];
        watchdog_event_edacs_played_id(ctx->target_id, target_str, sizeof target_str);
        watchdog_event_edacs_played_id(ctx->source_id, source_str, sizeof source_str);
        DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %s; SRC: %s; %s; %s", datestr, timestr, sys_string,
                     target_str, source_str, sup_str, ctx->enc ? "ENC; " : "");
        return;
    }

    /* The addressing mode the site parts were read under, else the decoder's (the record drops its parts when it
       changes). */
    const int ea = watchdog_event_site_has(ctx, DSD_RXID_EDACS_SITE | DSD_RXID_EDACS_AREA | DSD_RXID_EDACS_SYSTEM)
                       ? ctx->site_id.edacs_ea_mode == 1
                       : ctx->env.ea_mode == 1;
    char site_str[64];
    watchdog_event_edacs_site_text(ctx, ea, site_str, sizeof(site_str));
    char target_str[48];
    watchdog_event_edacs_target_text(ctx, ea, target_str, sizeof(target_str));
    if (ea) {
        DSD_SNPRINTF(event_string, event_size, "%s %s %s %s; SRC: %07u; LCN: %02d; %s%s;", datestr, timestr, sys_string,
                     target_str, (unsigned)ctx->source_id, ctx->channel, site_str, sup_str);
        return;
    }

    char lid_str[20];
    DSD_MEMSET(lid_str, 0, sizeof(lid_str));
    if (ctx->source_id != 0U) {
        DSD_SNPRINTF(lid_str, sizeof(lid_str), "LID: %05u;", ctx->source_id);
    } else {
        DSD_SNPRINTF(lid_str, sizeof(lid_str), "LID: __UNK;");
    }

    DSD_SNPRINTF(event_string, event_size, "%s %s %s %s; %s LCN: %02d; %s%s; ", datestr, timestr, sys_string,
                 target_str, lid_str, ctx->channel, site_str, sup_str);
}

// The Group/Private annotation, shared by every builder that renders one. Kept in one place so a
// new dsd_call_kind, or a change to either token, cannot be applied to some protocols and missed on
// others.
static void
watchdog_event_append_call_kind(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    if (ctx->kind == DSD_CALL_KIND_GROUP_VOICE) {
        watchdog_event_str_append(event_string, event_size, "Group; ");
    } else if (ctx->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        watchdog_event_str_append(event_string, event_size, "Private; ");
    }
}

// Whether a part of a DMR site text (one between its " · " separators, trimmed) is its network, its site, or the
// Capacity Max part that says the numbers are raw.
static int
watchdog_event_dmr_site_part_wanted(const char* part, size_t len) {
    static const char capmax[] = DSD_RXID_T3_CAPMAX_TOKEN;
    return (len > 4U && strncmp(part, "Net ", 4U) == 0) || (len > 5U && strncmp(part, "Site ", 5U) == 0)
           || (len == sizeof capmax - 1U && memcmp(part, capmax, len) == 0);
}

// Appends text[from, to) to out (holding *used bytes), printable ASCII only, after a space when out is not empty.
static void
watchdog_event_append_ascii(char* out, size_t out_size, size_t* used, const char* text, size_t from, size_t to) {
    if (*used != 0U && *used + 1U < out_size) {
        out[(*used)++] = ' ';
    }
    for (size_t i = from; i < to && *used + 1U < out_size; i++) {
        if (text[i] >= 0x20 && text[i] < 0x7F) {
            out[(*used)++] = text[i];
        }
    }
    out[*used] = '\0';
}

// The network and site parts of a DMR site text (dsd_received_identity::dmr_site_text, its parts joined by " · "),
// joined by a space, e.g. "Net 13 Site 28" from "TIII Small · Net 13 · Site 28 · SYS 119B": the numbers as the text
// shows them (Tier III raw on a recognised Capacity Max network, else one-based with any -D split), with the
// "Capacity Max" part kept in its place so the line says which. ASCII only, so the separator never reaches the line.
static void
watchdog_event_dmr_site_parts(const char* text, size_t text_size, char* out, size_t out_size) {
    const size_t len = strnlen(text, text_size);
    size_t used = 0U;
    out[0] = '\0';
    for (size_t start = 0U; start < len;) {
        size_t stop = start;
        while (stop < len && (unsigned char)text[stop] != 0xC2U) { /* the separator's first byte */
            stop++;
        }
        size_t from = start;
        size_t to = stop;
        while (from < to && text[from] == ' ') {
            from++;
        }
        while (to > from && text[to - 1U] == ' ') {
            to--;
        }
        if (watchdog_event_dmr_site_part_wanted(text + from, to - from)) {
            watchdog_event_append_ascii(out, out_size, &used, text, from, to);
        }
        start = stop + 2U; /* past U+00B7 */
    }
}

// The DMR row's Tier III system code, its site and the call's own channel by the numbering it was named in (decimal).
static void
watchdog_event_append_dmr_site(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    char token[96];
    if (watchdog_event_site_has(ctx, DSD_RXID_DMR_T3_SYSCODE)) {
        DSD_SNPRINTF(token, sizeof token, "SYS: %04X; ", (unsigned)ctx->site_id.dmr_t3_syscode);
        watchdog_event_str_append(event_string, event_size, token);
    }
    if (watchdog_event_site_has(ctx, DSD_RXID_DMR_SITE_TEXT)) {
        char parts[64];
        watchdog_event_dmr_site_parts(ctx->site_id.dmr_site_text, sizeof(ctx->site_id.dmr_site_text), parts,
                                      sizeof parts);
        if (parts[0] != '\0') {
            DSD_SNPRINTF(token, sizeof token, "SITE: %s; ", parts);
            watchdog_event_str_append(event_string, event_size, token);
        }
    }
    const char* kind = dsd_call_channel_kind_label(ctx->channel_kind);
    if (ctx->channel != 0U && kind[0] != '\0') {
        DSD_SNPRINTF(token, sizeof token, "%s: %u; ", kind, (unsigned)ctx->channel);
        watchdog_event_str_append(event_string, event_size, token);
    }
}

static void
watchdog_event_current_build_event_dmr(const watchdog_event_current_ctx* ctx, const char* datestr, const char* timestr,
                                       const char* sys_string, char* event_string, size_t event_size) {
    // The row's colour code, as the system identity names it.
    char cc_buf[12];
    const char* cc = watchdog_event_code_text(
        cc_buf, sizeof cc_buf, ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, ctx->access_code, 1);
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %08u; SRC: %08u; CC: %s; ", datestr, timestr, sys_string,
                 (unsigned)ctx->target_id, (unsigned)ctx->source_id, cc);
    watchdog_event_append_dmr_site(ctx, event_string, event_size);

    if (ctx->enc) {
        watchdog_event_str_append(event_string, event_size, "ENC; ");
    }
    if (ctx->alg_id != 0) {
        char ess_str[30];
        DSD_SNPRINTF(ess_str, sizeof(ess_str), "ALG: %02X; KID: %02X; ", ctx->alg_id, ctx->key_id);
        watchdog_event_str_append(event_string, event_size, ess_str);
    }

    if (ctx->svc_opts & 0x80) {
        watchdog_event_str_append(event_string, event_size, "Emergency; ");
    }
    if (ctx->svc_opts & 0x08) {
        watchdog_event_str_append(event_string, event_size, "Broadcast; ");
    }
    if (ctx->svc_opts & 0x04) {
        watchdog_event_str_append(event_string, event_size, "OVCM; ");
    }

    watchdog_event_append_call_kind(ctx, event_string, event_size);

    if (ctx->env.mfid == 0x10) {
        if (ctx->svc_opts & 0x30) {
            watchdog_event_str_append(event_string, event_size, "TXI; ");
        }

        if (ctx->svc_opts & 0x03) {
            watchdog_event_str_append(event_string, event_size, "PRIORITY; ");
        }
    }
}

// The ALG/KID annotation carried by the protocols that use P25-style ESS. A row persists only the
// derived enc flag, so a merged row that lost the live classification still reports encryption.
static void
watchdog_event_append_ess_crypto(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    if (ctx->alg_id != 0 && ctx->alg_id != 0x80) {
        char ess_str[30];
        DSD_SNPRINTF(ess_str, sizeof(ess_str), "ENC; ALG: %02X; KID: %04X; ", ctx->alg_id, ctx->key_id);
        watchdog_event_str_append(event_string, event_size, ess_str);
    } else if (ctx->crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING || ctx->crypto == DSD_CALL_CRYPTO_ENCRYPTED
               || ctx->enc) {
        watchdog_event_str_append(event_string, event_size, "ENC; ");
    }
}

// The P25 row's system and site, each part from its valid bit: with a WACN, "NET_STS: WACN:SYS[:RFSS.SITE]; ";
// without one, "[SYS: SYS; ][SITE: RFSS.SITE; ]". A part not received is left out, never printed as 0.
static void
watchdog_event_append_p25_site(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    const dsd_received_identity* id = &ctx->site_id;
    const int site = watchdog_event_site_has(ctx, DSD_RXID_P25_SITE);
    char site_str[16] = "";
    char token[64];
    if (site) {
        DSD_SNPRINTF(site_str, sizeof site_str, "%u.%u", (unsigned)id->p25_rfss, (unsigned)id->p25_site);
    }
    if (watchdog_event_site_has(ctx, DSD_RXID_P25_WACN)) {
        DSD_SNPRINTF(token, sizeof token, "NET_STS: %05X:%03X%s%s; ", (unsigned)id->p25_wacn, (unsigned)id->p25_sysid,
                     site ? ":" : "", site_str);
        watchdog_event_str_append(event_string, event_size, token);
        return;
    }
    if (watchdog_event_site_has(ctx, DSD_RXID_P25_SYSID)) {
        DSD_SNPRINTF(token, sizeof token, "SYS: %03X; ", (unsigned)id->p25_sysid);
        watchdog_event_str_append(event_string, event_size, token);
    }
    if (site) {
        DSD_SNPRINTF(token, sizeof token, "SITE: %s; ", site_str);
        watchdog_event_str_append(event_string, event_size, token);
    }
}

static void
watchdog_event_current_build_event_p25(const watchdog_event_current_ctx* ctx, const char* datestr, const char* timestr,
                                       const char* sys_string, char* event_string, size_t event_size) {
    char nac_buf[8];
    const char* nac = watchdog_event_nac_text(nac_buf, sizeof nac_buf, ctx->access_code_kind, ctx->access_code);
    /* A roaming radio named only by its home identity has no working address: the line shows that identity. */
    char src_buf[sizeof ctx->src_home];
    if (ctx->source_id == 0U && ctx->src_home[0] != '\0') {
        DSD_SNPRINTF(src_buf, sizeof src_buf, "%s", ctx->src_home);
    } else {
        DSD_SNPRINTF(src_buf, sizeof src_buf, "%08u", (unsigned)ctx->source_id);
    }
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %08u; SRC: %s; NAC: %s; ", datestr, timestr, sys_string,
                 (unsigned)ctx->target_id, src_buf, nac);
    watchdog_event_append_p25_site(ctx, event_string, event_size);

    watchdog_event_append_ess_crypto(ctx, event_string, event_size);
    if (ctx->svc_opts & 0x80) {
        watchdog_event_str_append(event_string, event_size, "Emergency; ");
    }
    watchdog_event_append_call_kind(ctx, event_string, event_size);
}

// X2-TDMA parses no call identity: the link control it collects is never decoded into a talkgroup
// or a source, so those fields stay zero for the life of the call. The row still has to exist --
// without one the transmission is absent from history and from the log entirely, and the operator
// has no record that the slot carried voice at all. Deliberately not routed through the P25
// builder despite the shared ESS crypto model: X2-TDMA has no NAC, and rendering "NAC: 000" would
// assert something the decoder never read.
static void
watchdog_event_current_build_event_x2tdma(const watchdog_event_current_ctx* ctx, const char* datestr,
                                          const char* timestr, const char* sys_string, char* event_string,
                                          size_t event_size) {
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %08u; SRC: %08u; ", datestr, timestr, sys_string,
                 (unsigned)ctx->target_id, (unsigned)ctx->source_id);
    watchdog_event_append_ess_crypto(ctx, event_string, event_size);
    watchdog_event_append_call_kind(ctx, event_string, event_size);
}

// The NXDN row's system and site, each part from its valid bit: a Type-C location "SYS: sys.site; "; IDAS its site
// code (the SCCH site ID's, else the Type-D system ID's) "SITE: n; " and the Type-D system "SYS: n; ".
static void
watchdog_event_append_nxdn_site(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    const dsd_received_identity* id = &ctx->site_id;
    char token[48];
    if (watchdog_event_site_has(ctx, DSD_RXID_NXDN_LOCATION)) {
        DSD_SNPRINTF(token, sizeof token, "SYS: %u.%u; ", (unsigned)id->nxdn_sys, (unsigned)id->nxdn_site);
        watchdog_event_str_append(event_string, event_size, token);
        return;
    }
    const int typed = watchdog_event_site_has(ctx, DSD_RXID_NXDN_TYPED_SYSTEM);
    if (watchdog_event_site_has(ctx, DSD_RXID_NXDN_IDAS_SITE) || typed) {
        const unsigned site =
            watchdog_event_site_has(ctx, DSD_RXID_NXDN_IDAS_SITE) ? id->nxdn_idas_site_code : id->nxdn_typed_site;
        DSD_SNPRINTF(token, sizeof token, "SITE: %u; ", site);
        watchdog_event_str_append(event_string, event_size, token);
    }
    if (typed) {
        DSD_SNPRINTF(token, sizeof token, "SYS: %u; ", (unsigned)id->nxdn_typed_sys);
        watchdog_event_str_append(event_string, event_size, token);
    }
}

static void
watchdog_event_current_build_event_nxdn(const watchdog_event_current_ctx* ctx, const char* datestr, const char* timestr,
                                        const char* sys_string, char* event_string, size_t event_size) {
    // The row's RAN, its access code: never a stand-in, nor a RAN the live state learned after the call (issue #575).
    char ran_buf[12];
    const char* ran = watchdog_event_code_text(
        ran_buf, sizeof ran_buf, ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_RAN, ctx->access_code, 1);
    // An IDAS (Type-D) party is named by its text, "pp-iiii" under its home repeater prefix (issue #903): its 11-bit
    // number alone does not tell two prefixes apart. Any other party prints as the number.
    char tgt_buf[16];
    char src_buf[16];
    DSD_SNPRINTF(tgt_buf, sizeof tgt_buf, "%08u", (unsigned)ctx->target_id);
    DSD_SNPRINTF(src_buf, sizeof src_buf, "%08u", (unsigned)ctx->source_id);
    DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %s; SRC: %s; RAN: %s; ", datestr, timestr, sys_string,
                 ctx->tgt_str[0] != '\0' ? ctx->tgt_str : tgt_buf, ctx->src_str[0] != '\0' ? ctx->src_str : src_buf,
                 ran);
    watchdog_event_append_nxdn_site(ctx, event_string, event_size);

    // The call's own channel and the row's own frequency, never the last grant decoded: that is
    // global, and a duplicate assignment for another call decoded while tuned, or a -Y control-channel
    // row's last grant carried onto a conventional row, would name another call's channel here. The
    // NXDN VCALL names a channel only for a grant the receiver followed.
    char ch_str[96];
    ch_str[0] = '\0';
    if (ctx->channel != 0U && ctx->freq_hz > 0) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "CH: %u; FREQ: %.6lf MHz; ", ctx->channel,
                     (double)ctx->freq_hz / 1000000.0);
    } else if (ctx->channel != 0U) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "CH: %u; ", ctx->channel);
    } else if (ctx->freq_hz > 0) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "FREQ: %.6lf MHz; ", (double)ctx->freq_hz / 1000000.0);
    }
    if (ch_str[0] != '\0') {
        watchdog_event_str_append(event_string, event_size, ch_str);
    }

    if (ctx->enc) {
        watchdog_event_str_append(event_string, event_size, "ENC; ");
    }
    if (ctx->alg_id != 0) {
        char ess_str[30];
        DSD_SNPRINTF(ess_str, sizeof(ess_str), "ALG: %d; KID: %02X; ", ctx->alg_id, ctx->key_id);
        watchdog_event_str_append(event_string, event_size, ess_str);
    }

    watchdog_event_append_call_kind(ctx, event_string, event_size);
}

// The TETRA row's network "MCC: n; MNC: n; " and location area "LA: n; ", each from its valid bit.
static void
watchdog_event_append_tetra_site(const watchdog_event_current_ctx* ctx, char* event_string, size_t event_size) {
    char token[48];
    if (watchdog_event_site_has(ctx, DSD_RXID_TETRA_NET)) {
        DSD_SNPRINTF(token, sizeof token, "MCC: %u; MNC: %u; ", (unsigned)ctx->site_id.tetra_mcc,
                     (unsigned)ctx->site_id.tetra_mnc);
        watchdog_event_str_append(event_string, event_size, token);
    }
    if (watchdog_event_site_has(ctx, DSD_RXID_TETRA_LA)) {
        DSD_SNPRINTF(token, sizeof token, "LA: %u; ", (unsigned)ctx->site_id.tetra_la);
        watchdog_event_str_append(event_string, event_size, token);
    }
}

// TETRA: the called party (GSSI or ISSI) and the talker, the colour code (trunked mode), the carrier number and
// frequency of the traffic channel, the network and location area the call was heard on, and whether the call is
// encrypted or carries circuit mode data (the basic service information of EN 300 392-2 table 14.35 in the service
// options).
static void
watchdog_event_current_build_event_tetra(const watchdog_event_current_ctx* ctx, const char* datestr,
                                         const char* timestr, const char* sys_string, char* event_string,
                                         size_t event_size) {
    if (ctx->sys_id3 == 1U) {
        DSD_SNPRINTF(event_string, event_size, "%s %s %s DMO TGT: %08u; SRC: %08u; ", datestr, timestr, sys_string,
                     (unsigned)ctx->target_id, (unsigned)ctx->source_id);
    } else {
        char cc_buf[12];
        const char* cc = watchdog_event_code_text(
            cc_buf, sizeof cc_buf, ctx->access_code_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, ctx->access_code, 1);
        DSD_SNPRINTF(event_string, event_size, "%s %s %s TGT: %08u; SRC: %08u; CC: %s; ", datestr, timestr, sys_string,
                     (unsigned)ctx->target_id, (unsigned)ctx->source_id, cc);
    }
    char ch_str[96];
    ch_str[0] = '\0';
    if (ctx->channel != 0U && ctx->freq_hz > 0) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "CARRIER: %u; FREQ: %.6lf MHz; ", ctx->channel,
                     (double)ctx->freq_hz / 1000000.0);
    } else if (ctx->channel != 0U) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "CARRIER: %u; ", ctx->channel);
    } else if (ctx->freq_hz > 0) {
        DSD_SNPRINTF(ch_str, sizeof(ch_str), "FREQ: %.6lf MHz; ", (double)ctx->freq_hz / 1000000.0);
    }
    if (ch_str[0] != '\0') {
        watchdog_event_str_append(event_string, event_size, ch_str);
    }
    watchdog_event_append_tetra_site(ctx, event_string, event_size);
    if (ctx->enc) {
        watchdog_event_str_append(event_string, event_size, "ENC; ");
    }
    if (ctx->kind == DSD_CALL_KIND_DATA) {
        watchdog_event_str_append(event_string, event_size, "Data; ");
    }
    watchdog_event_append_call_kind(ctx, event_string, event_size);
}

// The scan channel a row was heard on, folded into the protocol token every builder renders
// third: "2026-04-30 00:00:00 [Fire Dispatch] P25p1 TGT: ...". Done here rather than in the eight
// builders so there is one place it can be wrong, and done after the timestamp so the 20-character
// "YYYY-MM-DD HH:MM:SS " prefix that watchdog_event_row_datetime() and the frontends
// (app_control/ui_history.c) both key on stays exactly where it was. An unlabelled row gets the
// unchanged sys_string back and renders byte for byte what it always did.
//
// The bracket is display only. A channel name is operator-supplied and may itself contain ']', so
// the prefix is not delimited unambiguously and nothing may parse it back out; a consumer that
// wants the label reads Event_History::channel_label.
static const char*
watchdog_event_sys_label(const char* label, const char* sys_string, char* buf, size_t buf_sz) {
    if (label == NULL || label[0] == '\0' || buf == NULL || buf_sz == 0) {
        return sys_string;
    }
    DSD_SNPRINTF(buf, buf_sz, "[%s] %s", label, sys_string != NULL ? sys_string : "");
    return buf;
}

// Swap the row's provenance marker for the one new_flags call for, right after the timestamp. Keep the timestamp
// parseable and the marker visible even when the payload fills the row.
//
// old_flags are the bits the row was rendered with, so the only text removed is the marker those bits put there. A
// scan channel label sits in the same place on an unmarked row ("... 00:00:00 [RAS] DMR ..."), and guessing at the
// text instead would strip an operator's "[RAS]" label.
static void
watchdog_event_mark_crc(char* text, size_t cap, uint8_t old_flags, uint8_t new_flags) {
    const char* old_marker = dsd_crc_marker(old_flags);
    const char* new_marker = dsd_crc_marker(new_flags);
    if (strcmp(old_marker, new_marker) == 0) {
        return;
    }
    const size_t prefix = k_watchdog_event_stamp_len + 1U;
    const size_t old_len = strlen(old_marker);
    const size_t marker_len = strlen(new_marker);
    size_t len = strnlen(text, cap);
    if (len >= cap || len < prefix || cap <= prefix + marker_len) {
        return;
    }
    if (old_len != 0U && len - prefix >= old_len && strncmp(text + prefix, old_marker, old_len) == 0) {
        // Shift the tail and its terminator left over the old marker.
        DSD_MEMMOVE(text + prefix, text + prefix + old_len, len - prefix - old_len + 1U);
        len -= old_len;
    }
    if (marker_len == 0U) {
        return;
    }
    size_t rest = len - prefix;
    if (rest > cap - prefix - marker_len - 1U) {
        rest = cap - prefix - marker_len - 1U;
    }
    DSD_MEMMOVE(text + prefix + marker_len, text + prefix, rest);
    DSD_MEMCPY(text + prefix, new_marker, marker_len);
    text[prefix + marker_len + rest] = '\0';
}

// The tone token of an analog row: the CTCSS tone or DCS code the call's carrier was confirmed on, as Call Info's Rx
// tone line spells it (both DCS spellings, the canonical one first), or nothing for an untoned call or one whose tone
// was never confirmed. The call keeps its confirmed tone after the carrier drops, so a tone lost at the end (a reverse
// burst, a turn-off code) still shows.
static void
watchdog_event_analog_tone_text(const dsd_receive_identity* identity, char* out, size_t out_size) {
    out[0] = '\0';
    if (!identity->known) {
        return;
    }
    int written = -1;
    if (identity->kind == (uint8_t)DSD_RECEIVE_CTCSS) {
        written = dsd_ctcss_format_label((int)identity->value, out, out_size);
    } else if (identity->kind == (uint8_t)DSD_RECEIVE_DCS) {
        /* The value is the canonical code * 2 + its polarity (dsd_receive_identity_current()). */
        written = dsd_dcs_format_label((int)(identity->value / 2U), (int)(identity->value % 2U), out, out_size);
    }
    if (written > 0) {
        watchdog_event_str_append(out, out_size, "; ");
    }
}

// The analog row (issue #667): the mode word as the demodulator ran (NFM or AM; none on audio input, where another
// receiver demodulated), the frequency in MHz as the digital rows give it (left out when there is none: an audio input
// tunes nothing), then the confirmed tone.
static void
watchdog_event_current_build_event_analog(const watchdog_event_current_ctx* ctx, const char* datestr,
                                          const char* timestr, const char* sys, char* event_string, size_t event_size) {
    const int mode_known = dsd_analog_mode_known(ctx->analog_mode);
    char freq_str[40];
    freq_str[0] = '\0';
    if (ctx->freq_hz > 0 && ctx->freq_hz <= (int64_t)UINT32_MAX) {
        char mhz[16];
        (void)dsd_freq_hz_mhz_text((uint32_t)ctx->freq_hz, mhz, sizeof mhz);
        DSD_SNPRINTF(freq_str, sizeof freq_str, "FREQ: %s MHz; ", mhz);
    }
    char tone_str[DSD_CTCSS_LABEL_SIZE + DSD_DCS_LABEL_SIZE + 2]; /* room for either label, and its "; " */
    watchdog_event_analog_tone_text(&ctx->receive_identity, tone_str, sizeof tone_str);
    DSD_SNPRINTF(event_string, event_size, "%s %s %s%s%s; %s%s", datestr, timestr, sys, mode_known ? " " : "",
                 mode_known ? dsd_analog_mode_name(ctx->analog_mode) : "", freq_str, tone_str);
}

// Every builder renders purely from ctx -- the identity and metadata copied off the call or the
// row, plus the render env captured with it. Nothing here reads live decoder state, so the same
// ctx always produces the same string no matter when it is rebuilt.
static void
watchdog_event_current_build_event_string(const watchdog_event_current_ctx* ctx, const char* datestr,
                                          const char* timestr, const char* sys_string, char* event_string,
                                          size_t event_size) {
    char sys_label[DSD_CHANNEL_LABEL_SIZE + 32];
    const char* sys = watchdog_event_sys_label(ctx->service_label[0] ? ctx->service_label : ctx->channel_label,
                                               sys_string, sys_label, sizeof(sys_label));
    if (DSD_SYNC_IS_YSF(ctx->protocol) || DSD_SYNC_IS_DSTAR(ctx->protocol)) {
        watchdog_event_current_build_event_text_ids(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_M17(ctx->protocol)) {
        watchdog_event_current_build_event_m17(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_DPMR(ctx->protocol)) {
        watchdog_event_current_build_event_dpmr(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_EDACS(ctx->protocol)) {
        watchdog_event_current_build_event_edacs(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_DMR(ctx->protocol)) {
        watchdog_event_current_build_event_dmr(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_P25(ctx->protocol)) {
        watchdog_event_current_build_event_p25(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_X2TDMA(ctx->protocol)) {
        watchdog_event_current_build_event_x2tdma(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_NXDN(ctx->protocol)) {
        watchdog_event_current_build_event_nxdn(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (DSD_SYNC_IS_TETRA(ctx->protocol)) {
        watchdog_event_current_build_event_tetra(ctx, datestr, timestr, sys, event_string, event_size);
    } else if (ctx->protocol == DSD_SYNC_ANALOG) {
        watchdog_event_current_build_event_analog(ctx, datestr, timestr, sys, event_string, event_size);
    }
    // A fresh string carries no marker yet.
    watchdog_event_mark_crc(event_string, event_size, 0U, ctx->crc_invalid);
}

static void
watchdog_event_current_append_policy_labels(const watchdog_event_current_ctx* ctx, char* event_string,
                                            size_t event_size) {
    if (ctx->t_name_loaded) {
        char group[420];
        if (ctx->t_mode[0]) {
            DSD_SNPRINTF(group, sizeof(group), "TName: %s; Mode: %s; ", ctx->t_name, ctx->t_mode);
        } else {
            DSD_SNPRINTF(group, sizeof(group), "TName: %s; ", ctx->t_name);
        }
        watchdog_event_str_append(event_string, event_size, group);
    }

    if (ctx->s_name_loaded) {
        char private[420];
        if (ctx->s_mode[0]) {
            DSD_SNPRINTF(private, sizeof(private), "SName: %s; Mode: %s; ", ctx->s_name, ctx->s_mode);
        } else {
            DSD_SNPRINTF(private, sizeof(private), "SName: %s; ", ctx->s_name);
        }
        watchdog_event_str_append(event_string, event_size, private);
    }
}

// Recover the render kind a row was built from. watchdog_event_current_update_item() folds kind
// down to gi, and the per-protocol builders only ever test for group or private, so anything
// else maps back to plain voice.
static dsd_call_kind
watchdog_event_row_kind(const Event_History* item) {
    if (item->gi == 0) {
        return DSD_CALL_KIND_GROUP_VOICE;
    }
    if (item->gi == 1) {
        return DSD_CALL_KIND_PRIVATE_VOICE;
    }
    return DSD_CALL_KIND_VOICE;
}

// Rebuild the render context from a history row plus the environment captured when that row was
// committed. Used when a reacquired segment merges into a row already in history: the row's
// fields have just gained information and its event_string has to say so. Nothing is read from
// live decoder state, so a retune or a manufacturer-id change between the commit and the merge
// cannot rewrite the row with a context the call never ran under.
static void
watchdog_event_ctx_from_row(const dsd_call_event_render_env* env, const Event_History* item,
                            watchdog_event_current_ctx* ctx) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->severity = (dsd_event_severity)item->severity;
    ctx->category = (dsd_event_category)item->category;
    ctx->crc_invalid = item->crc_invalid;
    // Synctype ids are stored signed and negative sentinels are meaningful, so the widening
    // must sign-extend; the cast is explicit to say so.
    ctx->protocol = (int)item->systype;
    ctx->kind = watchdog_event_row_kind(item);
    ctx->subtype = (uint8_t)item->subtype;
    ctx->env = *env;
    ctx->source_id = item->source_id;
    ctx->target_id = item->target_id;
    // A committed row's export verdict stands as its last render judged it; a merge re-renders only its text.
    ctx->policy_target_id = item->policy_target_id;
    ctx->stream_blocked = item->stream_blocked;
    ctx->fallback_blocked = item->fallback_blocked;
    ctx->source_zero_checked = item->source_zero_checked;
    ctx->svc_opts = item->svc;
    ctx->enc = item->enc;
    ctx->emergency = item->emergency;
    ctx->priority = item->priority;
    // A row persists only the derived flag, so the classification is rebuilt from it rather than
    // left at UNKNOWN. The P25 builder tests crypto and enc together; leaving crypto zero made
    // its first two disjuncts dead on every merged row, so any future classification that set
    // crypto without setting enc would have dropped the encryption marker from a merged row while
    // the unmerged path still showed it.
    ctx->crypto = item->enc ? DSD_CALL_CRYPTO_ENCRYPTED : DSD_CALL_CRYPTO_UNKNOWN;
    ctx->alg_id = item->enc_alg;
    ctx->key_id = item->enc_key;
    ctx->mi = item->mi;
    ctx->channel = item->channel;
    ctx->channel_kind = item->call_channel_kind;
    ctx->freq_hz = item->freq_hz;
    ctx->access_code_kind = item->access_code_kind;
    ctx->access_code = item->access_code;
    ctx->sys_id1 = item->sys_id1;
    ctx->sys_id2 = item->sys_id2;
    ctx->sys_id3 = item->sys_id3;
    ctx->sys_id4 = item->sys_id4;
    ctx->sys_id5 = item->sys_id5;
    DSD_MEMCPY(&ctx->site_id, &item->site_id, sizeof(ctx->site_id));
    DSD_SNPRINTF(ctx->sysid_string, sizeof(ctx->sysid_string), "%s", item->sysid_string);
    DSD_SNPRINTF(ctx->src_str, sizeof(ctx->src_str), "%s", item->src_str);
    DSD_SNPRINTF(ctx->src_home, sizeof(ctx->src_home), "%s", item->src_home);
    ctx->src_home_key = item->src_home_key;
    ctx->src_home_withdrawn = item->src_home_withdrawn;
    DSD_SNPRINTF(ctx->tgt_str, sizeof(ctx->tgt_str), "%s", item->tgt_str);
    DSD_SNPRINTF(ctx->t_name, sizeof(ctx->t_name), "%s", item->t_name);
    DSD_SNPRINTF(ctx->s_name, sizeof(ctx->s_name), "%s", item->s_name);
    DSD_SNPRINTF(ctx->t_mode, sizeof(ctx->t_mode), "%s", item->t_mode);
    DSD_SNPRINTF(ctx->s_mode, sizeof(ctx->s_mode), "%s", item->s_mode);
    DSD_SNPRINTF(ctx->channel_label, sizeof(ctx->channel_label), "%s", item->channel_label);
    DSD_SNPRINTF(ctx->service_label, sizeof(ctx->service_label), "%s", item->service_label);
    ctx->receive_identity = item->receive_identity;
    ctx->analog_mode = item->analog_mode;
    ctx->channel_label_resolved = item->channel_label_resolved;
    ctx->operator_tuned = item->operator_tuned;
    ctx->scan_member = item->scan_member;
    ctx->tuning_moved = item->tuning_moved;
    ctx->scan_list_row = item->scan_list_row;
    ctx->scan_list_rev = item->scan_list_rev;
    ctx->t_name_loaded = item->t_name[0] != '\0' ? 1U : 0U;
    ctx->s_name_loaded = item->s_name[0] != '\0' ? 1U : 0U;
}

// Recover the "YYYY-MM-DD HH:MM:SS " prefix every builder emits, straight from the string the row
// is already displaying, and only fall back to item->event_time when that string carries no
// parseable prefix -- a row a protocol staged directly rather than rendering.
//
// The displayed string is preferred rather than the stamp because the two are not always the same
// clock. Every builder renders the prefix from the render's decode-clock reading (watchdog_event_decode_second(); an
// ended analog row's from its own event_time, watchdog_event_text_time()), but watchdog_event_current_update_item()
// only stamps event_time when opts->playfiles == 0; under --playfiles over an sdrtrunk recording it
// is left as the recording's own timestamp instead (dsd_file.c). Formatting the stamp there would
// rewrite a committed row's visible date and time to a value none of its siblings use, purely
// because it was merged -- and would make the re-render report a change on every merge. Stamped or
// not, a merge must never restamp the row. Returns non-zero on success.
static int
watchdog_event_row_datetime(const Event_History* item, char* datestr, size_t datestr_size, char* timestr,
                            size_t timestr_size) {
    // Field widths of the prefix, including the terminator each is written with -- not the caller's
    // buffer capacities. The size parameters below only reject a buffer too small to hold a field;
    // widening one must not copy more of the timestamp than the field itself.
    enum { k_datestr_len = 11U, k_timestr_len = 9U };

    if (datestr_size < k_datestr_len || timestr_size < k_timestr_len) {
        return 0;
    }
    if (watchdog_event_parse_datetime_prefix(item->event_string, sizeof(item->event_string), datestr, timestr)) {
        return 1;
    }

    // No prefix to preserve. A stamp is better than nothing; a zero one would render 1970-01-01,
    // so leave the row alone instead.
    if (item->event_time > 0) {
        (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COLON, timestr, timestr_size);
        (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, datestr_size);
        return 1;
    }
    return 0;
}

static int
watchdog_event_rerender_row(const dsd_call_event_render_env* env, Event_History* item, int* changed) {
    char timestr[9];
    char datestr[11];
    if (changed != NULL) {
        *changed = 0;
    }
    // The row's own timestamp, not the merge instant: it still describes the transmission
    // that opened at the first commit. Without a trustworthy one, leave the row as it stands
    // rather than restamping it with an invented time.
    if (!watchdog_event_row_datetime(item, datestr, sizeof datestr, timestr, sizeof timestr)) {
        return 0;
    }

    watchdog_event_current_ctx ctx;
    watchdog_event_ctx_from_row(env, item, &ctx);

    char event_string[2000];
    DSD_MEMSET(event_string, 0, sizeof(event_string));
    watchdog_event_current_build_event_string(&ctx, datestr, timestr, dsd_synctype_to_string(ctx.protocol),
                                              event_string, sizeof(event_string));
    watchdog_event_current_append_policy_labels(&ctx, event_string, sizeof(event_string));
    if (event_string[0] == '\0') {
        return 0;
    }
    // Compared here, against the buffer that already exists, so the caller does not have to keep
    // a second full-size copy of the row's string alive across the merge.
    if (changed != NULL) {
        *changed = strncmp(item->event_string, event_string, sizeof(item->event_string)) != 0;
    }
    DSD_SNPRINTF(item->event_string, sizeof(item->event_string), "%s", event_string);
    return 1;
}

static int
watchdog_event_current_args_valid(const dsd_opts* opts, const dsd_state* state, uint8_t slot) {
    return opts != NULL && state != NULL && state->event_history_s != NULL && slot <= 1U;
}

static int
watchdog_event_current_skip_ended(const dsd_call_snapshot* call, const dsd_call_event_lifecycle* lifecycle) {
    if (!call || !lifecycle || call->phase != DSD_CALL_PHASE_ENDED) {
        return 0;
    }
    return lifecycle->epoch == call->epoch && lifecycle->ended_committed;
}

static void
watchdog_event_commit_candidate(Event_History_I* event_struct, const Event_History* candidate) {
    // The candidate starts as an exact byte copy of the current row, so padding bytes remain identical.
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c)
    if (memcmp(candidate, &event_struct->Event_History_Items[0], sizeof(*candidate)) != 0) {
        DSD_MEMCPY(&event_struct->Event_History_Items[0], candidate, sizeof(*candidate));
        dsd_event_history_mark_dirty(event_struct);
    }
}

// Non-zero while the keep-or-drop verdict for the staged row must stay open. An identity-less
// row that would be dropped is not dropped while its recoverable end can still be explained: a
// terminator decoding in the hangtime after a fade retracts the end reason, the next render's
// verdicts then vouch for the row, and the finalize pass -- re-run every sync pass because
// ended_committed stays clear -- commits it normally. An immediate drop would be irrevocable:
// the retraction succeeds in the canonical layer but the staged row is already zeroed with
// nothing left to re-render. The hold expires on the same reason-keyed window reacquisition
// uses; a window that closes with the end still unexplained falls through to the drop the
// verdicts already called for.
static int
watchdog_event_drop_verdict_held(dsd_call_event_lifecycle* lifecycle, const dsd_call_snapshot* call,
                                 const Event_History_I* event_struct, int deferred_end) {
    if (!deferred_end || !watchdog_event_voice_row_is_identityless(&event_struct->Event_History_Items[0])
        || watchdog_event_staged_epoch_vouches(&lifecycle->staged_env)) {
        return 0;
    }
    const double now_m = dsd_decode_now_mono_s();
    if (!lifecycle->drop_hold_pending) {
        lifecycle->drop_hold_pending = 1U;
        lifecycle->drop_hold_due_m = now_m + dsd_call_state_end_reason_reacquire_gap_s(call->end_reason);
        return 1;
    }
    return now_m < lifecycle->drop_hold_due_m;
}

// Keep the label the epoch's row resolved for its source on the canonical call (dsd_call_snapshot::source_label), so a
// view of the ended call can still name the talker once the staged row has committed, and without searching the
// source tables per render. Keyed by epoch and source, so it never names another call. Caller holds the call-state
// lock.
static void
watchdog_event_cache_source_label(dsd_state* state, uint8_t slot, uint64_t epoch, const Event_History* row) {
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (ext == NULL || slot >= DSD_CALL_STATE_SLOT_COUNT || row == NULL || row->source_id == 0U) {
        return;
    }
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->epoch != epoch || call->ota_source_id != row->source_id) {
        return;
    }
    char label[sizeof call->source_label];
    DSD_SNPRINTF(label, sizeof label, "%s", row->s_name);
    if (call->source_label_id == call->ota_source_id && strcmp(call->source_label, label) == 0) {
        return;
    }
    DSD_MEMCPY(call->source_label, label, sizeof call->source_label);
    call->source_label_id = call->ota_source_id;
    call->revision = call->revision == UINT64_MAX ? 1U : call->revision + 1U;
    ext->calls.revision = ext->calls.revision == UINT64_MAX ? 1U : ext->calls.revision + 1U;
}

// The same for the label the row resolved for its target (dsd_call_snapshot::target_label, issue #773 B11), so the
// ended-call hold still names the group once the staged row has committed. Keyed by epoch and the target the row
// names (the call's OTA target, else its policy target); a row with no label caches an empty one. Caller holds the
// call-state lock.
static void
watchdog_event_cache_target_label(dsd_state* state, uint8_t slot, uint64_t epoch, const Event_History* row) {
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (ext == NULL || slot >= DSD_CALL_STATE_SLOT_COUNT || row == NULL || row->target_id == 0U) {
        return;
    }
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->epoch != epoch || watchdog_event_call_target_id(call) != row->target_id) {
        return;
    }
    char label[sizeof call->target_label];
    DSD_SNPRINTF(label, sizeof label, "%s", row->t_name);
    if (call->target_label_id == row->target_id && strcmp(call->target_label, label) == 0) {
        return;
    }
    DSD_MEMCPY(call->target_label, label, sizeof call->target_label);
    call->target_label_id = row->target_id;
    call->revision = call->revision == UINT64_MAX ? 1U : call->revision + 1U;
    ext->calls.revision = ext->calls.revision == UINT64_MAX ? 1U : ext->calls.revision + 1U;
}

_Static_assert(sizeof(((dsd_call_snapshot*)0)->channel_label) == sizeof(((Event_History*)0)->channel_label),
               "a call's cached channel label holds a row's");

// Keep the label of the channel the epoch's row was heard on (a `-Y` row name or a trunk-scan target label) on the
// canonical call (dsd_call_snapshot::channel_label), so a view of the ended call names it as it did while active once
// the staged row has committed (issue #782): read from the staged row, a held call with no name of its own fell back
// to its talkgroup number for the whole hold. Keyed by epoch. Caller holds the call-state lock.
static void
watchdog_event_cache_channel_label(dsd_state* state, uint8_t slot, uint64_t epoch, const Event_History* row) {
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (ext == NULL || slot >= DSD_CALL_STATE_SLOT_COUNT || row == NULL) {
        return;
    }
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->epoch != epoch) {
        return;
    }
    const char* channel = row->channel_label_resolved != 0U ? row->channel_label : "";
    if (call->channel_label_epoch == epoch && strcmp(call->channel_label, channel) == 0) {
        return;
    }
    DSD_SNPRINTF(call->channel_label, sizeof call->channel_label, "%s", channel);
    call->channel_label_epoch = epoch;
}

static void
watchdog_event_finalize_ended(const dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                              dsd_call_event_lifecycle* lifecycle, Event_History_I* event_struct, int finalize_ended) {
    if (!finalize_ended || !call || !lifecycle) {
        return;
    }
    if (call->phase != DSD_CALL_PHASE_ENDED || lifecycle->epoch != call->epoch || lifecycle->ended_committed) {
        return;
    }
    // A recoverable end -- a sync loss, or a terminator whose link control failed verification
    // -- may be the middle of a transmission rather than its end, so its VOICE_END alert is
    // held until the reacquisition window closes. Each further segment re-arms it, and the
    // alert lands once the call really has stopped flapping; a corroborating terminator repeat
    // tightens the reason to TERMINATOR, which releases the hold at the next sync pass. A
    // verified terminator is unambiguous and alerts immediately.
    //
    // This describes what happened on the air, so it is derived from the air alone. Whether the
    // operator wants to hear the result is a separate question, answered where the beep is
    // actually emitted -- folding the alert setting in here would make a disposition that other
    // side effects hang off silently change with an unrelated preference.
    const int deferred_end =
        dsd_call_state_end_reason_is_recoverable(call->end_reason) && call->kind != DSD_CALL_KIND_DATA;
    const dsd_event_end_disposition disposition = deferred_end ? DSD_EVENT_END_DEFERRED : DSD_EVENT_END_FINAL;
    if (watchdog_event_item_has_content(&event_struct->Event_History_Items[0])) {
        if (watchdog_event_drop_verdict_held(lifecycle, call, event_struct, deferred_end)) {
            return;
        }
        // Read before the commit below clears the staged row: an analog row holds no END either.
        const int analog = watchdog_event_row_is_analog(&event_struct->Event_History_Items[0]);
        // The staged row is about to leave index 0, where views of the ended call read its source and target labels.
        watchdog_event_cache_source_label(state, slot, call->epoch, &event_struct->Event_History_Items[0]);
        watchdog_event_cache_target_label(state, slot, call->epoch, &event_struct->Event_History_Items[0]);
        watchdog_event_cache_channel_label(state, slot, call->epoch, &event_struct->Event_History_Items[0]);
        // A new row, a merge into the row the interrupted transmission already owns, or -- for
        // a voice epoch that never learned an identity -- a drop. The empty-staged-row branch
        // has nothing to commit; enrichment resolves that case by push sequence and declines.
        const int committed = watchdog_event_commit_staged_row((dsd_opts*)opts, state, event_struct, slot, lifecycle,
                                                               call->kind == DSD_CALL_KIND_DATA, 1, disposition);
        if (deferred_end && committed && !analog) {
            // Armed only where a row reached history, which is what makes this the same rule the
            // FINAL disposition follows: its alert is emitted inside the commit above, so it too
            // cannot fire for a staged row with nothing in it. A signal that renders no event
            // string -- one never classified into a protocol with a builder -- would otherwise beep
            // the end of a transmission the operator never saw.
            lifecycle->end_alert_pending = 1U;
            // Deliberately a fresh decode-clock read rather than call->ended_m: the deadline is
            // only ever compared against this same clock, and ended_m carries whatever timeline
            // the caller supplied. In production the two coincide; keeping both endpoints on one
            // clock means a caller-supplied timeline can never make the alert fire early. The gap
            // is selected by end reason -- the same rule reacquisition applies -- so the alert is
            // not held open past the moment the canonical layer stops accepting a heal.
            lifecycle->end_alert_due_m =
                dsd_decode_now_mono_s() + dsd_call_state_end_reason_reacquire_gap_s(call->end_reason);
        }
    } else {
        init_event_history(event_struct, 0, 1);
    }
    lifecycle->drop_hold_pending = 0U;
    lifecycle->drop_hold_due_m = 0.0;
    lifecycle->ended_committed = 1U;
}

// The time a rendered row's text is stamped with: the render's, except an ended analog row's, which reads its own end
// (event_time), so a commit the input delayed (a stalled stdin) still reads when the call ended (issue #667 A2). Every
// other row, and --playfiles, keeps the render's clock: the visible prefix a merge then preserves.
static time_t
watchdog_event_text_time(const dsd_opts* opts, const dsd_call_snapshot* call, const Event_History* item, time_t now) {
    if (opts->playfiles == 0 && call->protocol == DSD_SYNC_ANALOG && call->phase == DSD_CALL_PHASE_ENDED
        && item->event_time > 0) {
        return item->event_time;
    }
    return now;
}

static void
watchdog_event_current_impl(const dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                            dsd_call_event_lifecycle* lifecycle, int finalize_ended) {
    if (!watchdog_event_current_args_valid(opts, state, slot)) {
        return;
    }

    const int authoritative = watchdog_event_call_is_authoritative(call, lifecycle);
    if (!authoritative) {
        return;
    }
    if (watchdog_event_current_skip_ended(call, lifecycle)) {
        return;
    }
    if (call->receive_verdict == DSD_RECEIVE_CHECKING || call->receive_verdict == DSD_RECEIVE_REJECTED) {
        /* Nothing it holds now renders (issue #637), but a segment staged while the policy admitted it (a live edit
           rejected the call part-way) still ends, commits and rotates as its call did. */
        if (lifecycle != NULL && lifecycle->epoch == call->epoch) {
            watchdog_event_finalize_ended(opts, state, slot, call, lifecycle, &state->event_history_s[slot],
                                          finalize_ended);
        }
        return;
    }
    const dsd_call_snapshot* effective_call = call;

    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History candidate;
    DSD_MEMCPY(&candidate, &event_struct->Event_History_Items[0], sizeof(candidate));

    watchdog_event_current_ctx ctx;
    watchdog_event_current_init_base(state, slot, effective_call, &ctx);
    // Rendered with the slot's lifecycle on the epoch it has opened, the staged row is this call's;
    // otherwise it is another epoch's, and its label, frequency, code, system and start stamp are not reused.
    const int staged_is_own = lifecycle != NULL && effective_call != NULL && lifecycle->epoch == effective_call->epoch;
    watchdog_event_current_load_system(opts, state, effective_call, &candidate, staged_is_own, &ctx);

    watchdog_event_current_apply_protocol_metadata(state, &candidate, &ctx);
    watchdog_event_current_load_labels(opts, state, effective_call, &candidate, staged_is_own, &ctx);
    watchdog_event_current_load_channel_label(opts, state, &candidate, staged_is_own, &ctx);
    watchdog_event_current_load_heard(effective_call, staged_is_own, &ctx);
    watchdog_event_current_load_tuning(opts, state, effective_call, &candidate, staged_is_own, &ctx);
    watchdog_event_current_load_rx_scope(opts, state, effective_call, &candidate, staged_is_own, ctx.freq_hz);
    watchdog_event_current_apply_code_identity(&ctx);

    const char* sys_string = dsd_synctype_to_string(ctx.protocol);

    // One reading for the row's stamps and its text, so the start, the end and the prefix agree on the second.
    const double now_wall = dsd_decode_now_realtime_s();
    const time_t now = (time_t)floor(now_wall);
    watchdog_event_current_update_item(opts, state, slot, &candidate, &ctx, now_wall, staged_is_own);
    char timestr[9];
    char datestr[11];
    const time_t text_time = watchdog_event_text_time(opts, call, &candidate, now);
    (void)dsd_format_local_datetime(text_time, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(text_time, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    DSD_SNPRINTF(candidate.service_label, sizeof(candidate.service_label), "%s", call->service_label);
    candidate.receive_identity = call->receive_identity;

    char event_string[2000];
    DSD_MEMSET(event_string, 0, sizeof(event_string));
    watchdog_event_current_build_event_string(&ctx, datestr, timestr, sys_string, event_string, sizeof(event_string));
    watchdog_event_current_append_policy_labels(&ctx, event_string, sizeof(event_string));

    DSD_SNPRINTF(candidate.event_string, sizeof(candidate.event_string), "%s", event_string);

    watchdog_event_commit_candidate(event_struct, &candidate);
    // The staged row, the decoder inputs that produced it, and the epoch verdicts the
    // keep-or-drop decision reads are captured together, so whenever that row is committed --
    // now, or on a later pass once the epoch has already changed and the snapshot is gone -- it
    // carries the environment and the verdicts it was actually rendered under.
    if (lifecycle != NULL) {
        watchdog_event_capture_render_env(state, slot, effective_call, &lifecycle->staged_env);
    }
    watchdog_event_finalize_ended(opts, state, slot, effective_call, lifecycle, event_struct, finalize_ended);

    /* stack buffers; no free */
}

// A render outside dsd_event_sync_slot() -- the DMR P_CLEAR release, or a note through
// dsd_event_note_current_call() -- can run after a protocol observed a new epoch but before any
// sync opened it. DMR is the window: prepare_dmr_bs_voice_slot() observes the tuned call through
// the trunk SM's voice sync, a burst can then end the superframe before its post-skip sync, and the
// control pump runs app-control commands between processFrame() and the next getFrameSync(). (D-STAR
// is not one: processDSTAR() syncs after every voice frame.) Rendering then would draw the new
// call over the outgoing epoch's staged row, and the next sync would commit that row as the
// outgoing epoch's: the outgoing call loses its row and the new call gets two. So the epoch is
// opened first, as the sync does, committing the outgoing row as it stands. The history step can
// commit a row and sound an alert, which is why it takes the mutable options the render's own
// finalize pass already uses.
static void
watchdog_event_current_open_and_render(dsd_opts* opts, dsd_state* state, uint8_t slot, const char* note) {
    dsd_call_state_refresh_receive(opts, state, slot);
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        // No call has been observed: nothing to render, and no call to carry a note.
        return;
    }
    events_ext_lock(ext);
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    dsd_call_event_lifecycle* lifecycle = &ext->events[slot];
    watchdog_event_history_impl(opts, state, slot, call, lifecycle);
    // A note is the slot's call's: with no call to carry it -- none observed, or one that ended and
    // already committed its row -- it is declined. Written into the blank staged row, it became a
    // note-only row when the next epoch opened.
    if (note != NULL && watchdog_event_call_is_authoritative(call, lifecycle)
        && call->receive_verdict != DSD_RECEIVE_CHECKING && call->receive_verdict != DSD_RECEIVE_REJECTED) {
        Event_History_I* event_struct = &state->event_history_s[slot];
        DSD_SNPRINTF(event_struct->Event_History_Items[0].internal_str,
                     sizeof(event_struct->Event_History_Items[0].internal_str), "%s", note);
        dsd_event_history_mark_dirty(event_struct);
    }
    watchdog_event_current_impl(opts, state, slot, call, lifecycle, 1);
    events_ext_unlock(ext);
}

void
watchdog_event_current(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    if (!opts || !state || !state->event_history_s || slot > 1U) {
        return;
    }
    // The render path below already writes through opts on its finalize pass; the const is the
    // historical signature the protocol hook table carries.
    watchdog_event_current_open_and_render((dsd_opts*)opts, state, slot, NULL);
}

void
dsd_event_note_current_call(dsd_opts* opts, dsd_state* state, uint8_t slot, const char* note) {
    if (!opts || !state || !state->event_history_s || slot > 1U || !note) {
        return;
    }
    watchdog_event_current_open_and_render(opts, state, slot, note);
}

// Under the call-state lock: 1 when the slot's staged row belongs to its canonical call, open and
// active -- the call is ACTIVE and the lifecycle has opened its epoch.
static int
watchdog_event_slot_call_is_open(const dsd_call_snapshot* call, const dsd_call_event_lifecycle* lifecycle) {
    return call->epoch != 0U && call->phase == DSD_CALL_PHASE_ACTIVE && lifecycle->epoch == call->epoch
           && call->receive_verdict != DSD_RECEIVE_CHECKING && call->receive_verdict != DSD_RECEIVE_REJECTED;
}

// Detail a protocol decodes without naming the call it belongs to -- D-STAR slow-data text and
// APRS, the NXDN alias and DCR call sign memory -- reaches a row only through the slot's open call.
// Decoded before any call for the transmission was observed (an RF header that failed its CRC,
// late entry, an alias ahead of the VCALL), the detail has no row: written into the blank staged
// row it was committed, when the next epoch opened, as a detail-only row with no summary, and the
// call it belonged to lacked it. Decoded after the slot's call ended, it belongs to whatever keyed
// up next, not to the ended call's row. Opening the epoch first would not help either way, since no
// call for the transmission has been observed. Slow data and aliases repeat, so declined detail
// lands once the call is open. While the previous call is still active, the next transmission's
// detail cannot be told apart from its own: none of these messages names its call. A call of another
// protocol family is never the detail's (a DMR call still open while D-STAR slow data decodes).
int
dsd_event_set_open_call_detail(dsd_state* state, uint8_t slot, int protocol, dsd_event_detail_field field,
                               const char* value) {
    if (!state || !state->event_history_s || slot > 1U || !value || protocol == DSD_SYNC_NONE
        || (field != DSD_EVENT_DETAIL_ALIAS && field != DSD_EVENT_DETAIL_GPS && field != DSD_EVENT_DETAIL_TEXT)) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    events_ext_lock(ext);
    if (!watchdog_event_slot_call_is_open(&ext->calls.slots[slot], &ext->events[slot])
        || !dsd_call_state_update_is_protocols(&ext->calls.slots[slot], protocol)) {
        events_ext_unlock(ext);
        return 0;
    }
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History* item = &event_struct->Event_History_Items[0];
    if (field == DSD_EVENT_DETAIL_ALIAS) {
        DSD_SNPRINTF(item->alias, sizeof(item->alias), "%s", value);
    } else if (field == DSD_EVENT_DETAIL_GPS) {
        DSD_SNPRINTF(item->gps_s, sizeof(item->gps_s), "%s", value);
        dsd_event_pos_drop_position(&item->pos); /* text without a position */
    } else {
        DSD_SNPRINTF(item->text_message, sizeof(item->text_message), "%s", value);
    }
    dsd_event_history_mark_dirty(event_struct);
    events_ext_unlock(ext);
    return 1;
}

void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    dsd_call_state_refresh_receive(opts, state, slot);
    if (!opts || !state || !state->event_history_s || slot > 1U) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    events_ext_lock(ext);
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    dsd_call_event_lifecycle* lifecycle = &ext->events[slot];
    watchdog_event_history_impl(opts, state, slot, call, lifecycle);
    watchdog_event_current_impl(opts, state, slot, call, lifecycle, 1);
    // This runs on every frame-sync pass, so it is also where a VOICE_END alert held open across
    // a possible reacquisition is finally emitted once that window has closed with no resumption.
    // A terminator that decoded after the sync-loss end retracts the reacquisition permission by
    // tightening the reason to EXPLICIT; the hold has nothing left to wait for, so it retires now
    // rather than a further half second later. Read from canonical state rather than signalled
    // from it: call_state.c does not know the event layer exists.
    watchdog_event_flush_pending_end_alert(opts, state, slot, lifecycle,
                                           watchdog_event_end_is_positively_terminated(call, lifecycle));
    events_ext_unlock(ext);
}

void
dsd_event_refresh_stream_verdict(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    if (!opts || !state || !state->event_history_s || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    events_ext_lock(ext);
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    const dsd_call_event_lifecycle* lifecycle = &ext->events[slot];
    // Only the call's own staged row, as a render judges it; a row already committed or another epoch's is left alone.
    if (call->epoch != 0U && lifecycle->epoch == call->epoch && !lifecycle->ended_committed) {
        Event_History* staged = &state->event_history_s[slot].Event_History_Items[0];
        uint8_t blocked = 0U;
        uint32_t judged = 0U;
        watchdog_event_judge_stream_export(opts, state, call, staged, 1, &blocked, &judged);
        staged->stream_blocked = blocked;
        staged->policy_target_id = judged;
    }
    events_ext_unlock(ext);
}

void
dsd_event_flush_pending_alerts(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !state->event_history_s) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    events_ext_lock(ext);
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        watchdog_event_flush_pending_end_alert(opts, state, (uint8_t)slot, &ext->events[slot], 1);
    }
    events_ext_unlock(ext);
}

static void
watchdog_event_lock_if_present(const dsd_call_state_ext* ext) {
    if (ext) {
        events_ext_lock(ext);
    }
}

static void
watchdog_event_unlock_if_present(const dsd_call_state_ext* ext) {
    if (ext) {
        events_ext_unlock(ext);
    }
}

static uint32_t
watchdog_event_notice_target(const dsd_call_snapshot* call) {
    return watchdog_event_call_target_id(call);
}

static int
watchdog_event_notice_already_handled(const dsd_call_event_lifecycle* lifecycle, const dsd_call_snapshot* call) {
    return lifecycle != NULL && lifecycle->notice_handled && lifecycle->notice_epoch == call->epoch
           && lifecycle->notice_target_id == watchdog_event_notice_target(call)
           && lifecycle->notice_kind == (uint8_t)call->kind;
}

static int
watchdog_event_notice_matches_canonical(const dsd_call_snapshot* canonical, const dsd_call_snapshot* call) {
    return canonical != NULL && canonical->epoch == call->epoch && canonical->phase == call->phase
           && canonical->kind == call->kind
           && watchdog_event_notice_target(canonical) == watchdog_event_notice_target(call);
}

static void
watchdog_event_notice_mark_handled(dsd_call_event_lifecycle* lifecycle, const dsd_call_snapshot* call) {
    if (lifecycle == NULL) {
        return;
    }
    lifecycle->notice_epoch = call->epoch;
    lifecycle->notice_target_id = watchdog_event_notice_target(call);
    lifecycle->notice_kind = (uint8_t)call->kind;
    lifecycle->notice_handled = 1U;
}

static int
watchdog_event_notice_matches_history(const Event_History_I* event_struct, const dsd_call_snapshot* call,
                                      const char* detail) {
    if (event_struct == NULL || call == NULL || detail == NULL) {
        return 0;
    }
    const Event_History* previous = &event_struct->Event_History_Items[1];
    const int expected_gi = call->kind == DSD_CALL_KIND_GROUP_VOICE     ? 0
                            : call->kind == DSD_CALL_KIND_PRIVATE_VOICE ? 1
                                                                        : previous->gi;
    return previous->target_id == watchdog_event_notice_target(call) && previous->gi == expected_gi
           && strncmp(previous->internal_str, detail, sizeof(previous->internal_str)) == 0;
}

static int
watchdog_event_notice_already_committed(const dsd_call_state_ext* ext, const dsd_call_event_lifecycle* lifecycle,
                                        const Event_History_I* event_struct, const dsd_call_snapshot* call,
                                        const char* detail) {
    if (watchdog_event_notice_already_handled(lifecycle, call)) {
        return 1;
    }
    return ext == NULL && watchdog_event_notice_matches_history(event_struct, call, detail);
}

// A notice for a call that is not the slot's canonical one -- the P25 encryption lockout's synthetic
// snapshot for a grant the slot's call does not match -- describes a call with no staged row of its
// own. Row 0 is the canonical call's staged row, so the notice renders into a blank row and pushes
// it, and the canonical row is put back exactly as it was, as a data notice does. Rendering over the
// canonical row gave the notice that call's alias, GPS and text, and retiring it afterwards cleared
// the canonical call's row: P25 handle_enc() ends that call right after the notice, so its first
// render then came after its end and its row committed with no access code, no tuned frequency and
// no enrichment.
//
// The canonical commit path's side effects stay with the canonical call: the notice rotates no WAV
// and sounds no end alert, whatever finalize the caller asked for -- the recording and the end
// belong to the slot's call, which this notice does not end -- and it leaves the YSF and D-STAR
// slow-data scratch alone, which feeds the canonical call's row. Under --playfiles the blank row
// keeps the event_time the file reader stamped on the staged row for the recording being played,
// which a render there does not restamp.
static void
watchdog_event_emit_noncanonical_notice(const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                        const dsd_call_snapshot* call, const char* detail) {
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History canonical_row;
    DSD_MEMCPY(&canonical_row, &event_struct->Event_History_Items[0], sizeof(canonical_row));
    init_event_history(event_struct, 0, 1);
    Event_History* item = &event_struct->Event_History_Items[0];
    if (opts->playfiles != 0) {
        item->event_time = canonical_row.event_time;
    }
    watchdog_event_current_impl(opts, state, slot, call, NULL, 0);
    DSD_SNPRINTF(item->internal_str, sizeof(item->internal_str), "%s", detail);
    write_event_to_log_file(opts, state, slot, watchdog_event_should_write_slot(state), item->event_string);
    item->write = 1;
    push_event_history(event_struct);
    DSD_MEMCPY(&event_struct->Event_History_Items[0], &canonical_row, sizeof(canonical_row));
    dsd_event_history_mark_dirty(event_struct);
}

// A notice for the slot's canonical call, rendered over its own staged row. Caller holds the call-state lock.
static void
watchdog_event_emit_canonical_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                     const char* detail, dsd_call_event_lifecycle* lifecycle, int finalize_call) {
    Event_History_I* event_struct = &state->event_history_s[slot];
    watchdog_event_history_authoritative(opts, state, slot, call, lifecycle);
    watchdog_event_current_impl(opts, state, slot, call, lifecycle, 0);
    DSD_SNPRINTF(event_struct->Event_History_Items[0].internal_str,
                 sizeof(event_struct->Event_History_Items[0].internal_str), "%s", detail);
    dsd_event_history_mark_dirty(event_struct);
    // Routed through the commit path rather than pushing directly: a notice raised during a
    // reacquired segment -- P25 encryption first detected after the gap, say -- describes the
    // transmission that is already in history, so it has to fold into that row. Pushing here
    // unconditionally would give one transmission two rows and leave the first one orphaned.
    // The commit path keeps the notice detail: internal_str is merged progressively, so the
    // detail that just fired supersedes whatever the row carried.
    (void)watchdog_event_commit_staged_row(opts, state, event_struct, slot, lifecycle, call->kind == DSD_CALL_KIND_DATA,
                                           finalize_call, finalize_call ? DSD_EVENT_END_FINAL : DSD_EVENT_END_NONE);
    // committed_seq/committed_epoch are maintained by the commit path itself; only the
    // end-of-epoch marker is this function's to set.
    if (call->phase == DSD_CALL_PHASE_ENDED) {
        lifecycle->ended_committed = 1U;
    }
}

static int
dsd_event_emit_call_notice_impl(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                const char* detail, int finalize_call) {
    if (!opts || !state || !state->event_history_s || !call || call->epoch == 0U || !detail || slot > 1U) {
        return -1;
    }
    if (!dsd_receive_allows(opts, state, call->protocol, slot)) {
        return 0;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    watchdog_event_lock_if_present(ext);
    dsd_call_event_lifecycle* lifecycle = ext ? &ext->events[slot] : NULL;
    const Event_History_I* event_struct = &state->event_history_s[slot];
    if (watchdog_event_notice_already_committed(ext, lifecycle, event_struct, call, detail)) {
        watchdog_event_unlock_if_present(ext);
        return 0;
    }

    if (ext != NULL && watchdog_event_notice_matches_canonical(&ext->calls.slots[slot], call)) {
        watchdog_event_emit_canonical_notice(opts, state, slot, call, detail, lifecycle, finalize_call);
    } else {
        watchdog_event_emit_noncanonical_notice(opts, state, slot, call, detail);
    }
    watchdog_event_notice_mark_handled(lifecycle, call);
    watchdog_event_unlock_if_present(ext);
    return 1;
}

int
dsd_event_emit_call_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                           const char* detail) {
    return dsd_event_emit_call_notice_impl(opts, state, slot, call, detail, 1);
}

int
dsd_event_emit_call_notice_nonfinalizing(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_snapshot* call,
                                         const char* detail) {
    return dsd_event_emit_call_notice_impl(opts, state, slot, call, detail, 0);
}

typedef enum {
    DSD_EVENT_ENRICH_ALIAS,
    DSD_EVENT_ENRICH_GPS,
    DSD_EVENT_ENRICH_TEXT,
} dsd_event_enrichment_kind;

/* The per-slot generic alias the live display reads, tagged with the call @p epoch it belongs to. */
static void
dsd_event_set_live_alias(dsd_state* state, uint8_t slot, uint64_t epoch, const char* value) {
    DSD_SNPRINTF(state->generic_talker_alias[slot], sizeof(state->generic_talker_alias[slot]), "%s", value);
    state->generic_talker_alias_epoch[slot] = epoch;
    state->generic_talker_alias_rx_gen[slot] = dsd_state_reception_generation(state);
}

// Write one enrichment payload into its row field. An alias also feeds the per-slot
// generic alias the live display reads.
static void
dsd_event_enrich_apply(dsd_state* state, uint8_t slot, uint64_t epoch, Event_History* item, const char* value,
                       dsd_event_enrichment_kind kind) {
    if (kind == DSD_EVENT_ENRICH_ALIAS) {
        DSD_SNPRINTF(item->alias, sizeof(item->alias), "%s", value);
        dsd_event_set_live_alias(state, slot, epoch, value);
    } else if (kind == DSD_EVENT_ENRICH_GPS) {
        DSD_SNPRINTF(item->gps_s, sizeof(item->gps_s), "%s", value);
        dsd_event_pos_drop_position(&item->pos); /* text without a position */
    } else {
        DSD_SNPRINTF(item->text_message, sizeof(item->text_message), "%s", value);
    }
}

// Caller holds the call-state lock. The enrichment's CRC provenance belongs to the transmission,
// so the canonical call takes its bits whether or not a row takes the enrichment.
static void
dsd_event_enrich_mark_call_crc(dsd_call_state_ext* ext, dsd_call_snapshot* call, uint8_t crc_flags) {
    if ((uint8_t)(crc_flags & ~call->crc_invalid) != 0U) {
        call->crc_invalid |= crc_flags;
        call->revision = call->revision == UINT64_MAX ? 1U : call->revision + 1U;
        ext->calls.revision = ext->calls.revision == UINT64_MAX ? 1U : ext->calls.revision + 1U;
    }
}

// Caller holds the call-state lock, and item is the epoch's own row: its committed row, or the
// staged row once the lifecycle has opened the epoch (dsd_event_enrich_epoch() declines otherwise).
// A committed row is never rendered again, so the marker is swapped in place: a failure arriving
// on a [RAS] row turns it into a [CRC ERR] row rather than leaving the weaker marker behind.
static void
dsd_event_enrich_mark_crc(dsd_call_state_ext* ext, dsd_call_snapshot* call, Event_History* item, uint8_t crc_flags) {
    dsd_event_enrich_mark_call_crc(ext, call, crc_flags);
    const uint8_t old_flags = item->crc_invalid;
    if ((uint8_t)(crc_flags & ~old_flags) != 0U) {
        item->crc_invalid = (uint8_t)(old_flags | crc_flags);
        if (dsd_crc_is_failed(item->crc_invalid)) {
            dsd_event_history_item_set_metadata(item, DSD_EVENT_SEVERITY_WARNING, (dsd_event_category)item->category);
        }
        watchdog_event_mark_crc(item->event_string, sizeof(item->event_string), old_flags, item->crc_invalid);
    }
}

// Where an enrichment of the epoch lands. Caller holds the call-state lock.
typedef enum {
    DSD_EVENT_ENRICH_TARGET_ROW = 0,  // the epoch's own row, at the index returned beside it
    DSD_EVENT_ENRICH_TARGET_NONE,     // the epoch committed a row that can no longer be located
    DSD_EVENT_ENRICH_TARGET_UNOPENED, // the call was observed but no sync has opened its epoch yet
} dsd_event_enrich_target;

static dsd_event_enrich_target
dsd_event_enrich_find_row(const dsd_state* state, uint8_t slot, uint64_t epoch,
                          const dsd_call_event_lifecycle* lifecycle, uint8_t* history_index) {
    *history_index = 0U;
    // Once this epoch's row has been committed the row has to be located by push sequence: an
    // interleaved data or system notice pushes it deeper than index 1. The test is on
    // committed_epoch rather than the lifecycle's current epoch, so an epoch that never pushed a
    // row of its own cannot enrich an older epoch's row that committed_seq still points at.
    if (lifecycle->committed_valid && lifecycle->committed_epoch == epoch) {
        *history_index = watchdog_event_committed_row_index(&state->event_history_s[slot], lifecycle);
        return *history_index != 0U ? DSD_EVENT_ENRICH_TARGET_ROW : DSD_EVENT_ENRICH_TARGET_NONE;
    }
    if (lifecycle->epoch == epoch && lifecycle->ended_committed) {
        // Committed but not locatable (the row aged out of the ring, or a context restore
        // invalidated the reference). Enriching row 0 would write into an unrelated staged row.
        return DSD_EVENT_ENRICH_TARGET_NONE;
    }
    return lifecycle->epoch == epoch ? DSD_EVENT_ENRICH_TARGET_ROW : DSD_EVENT_ENRICH_TARGET_UNOPENED;
}

// The call has been observed but no sync has opened its epoch yet, so row 0 is still the
// outgoing epoch's staged row -- or blank, and written here it would commit at the epoch
// open as a detail-only row. The row declines; the live alias display and the call's CRC
// verdict still follow the call, as they did. Aliases and positions repeat, and the next
// one lands on the call's own row. Caller holds the call-state lock.
static void
dsd_event_enrich_unopened(dsd_state* state, uint8_t slot, dsd_call_state_ext* ext, dsd_call_snapshot* call,
                          const char* value, dsd_event_enrichment_kind kind) {
    if (kind == DSD_EVENT_ENRICH_ALIAS) {
        dsd_event_set_live_alias(state, slot, call->epoch, value);
    }
    if (state->event_crc_invalid[slot]) {
        dsd_event_enrich_mark_call_crc(ext, call, state->event_crc_invalid[slot]);
    }
}

// A talker alias that lands on the epoch's committed row: Motorola sends it in hangtime, after the row committed, and
// the alias may have just taught the source's policy row a name. The row's source label is resolved again through the
// usual precedence (dsd_source_label_lookup(): an imported source alias, else the group-list exact row, where an
// imported row outranks a learned one), the row re-rendered against the environment it committed under, the label
// cached on the call for views of the ended call, and one continuation appended to the event log -- the row's own
// stamp, no end effects. opts NULL writes no log line. Caller holds the call-state lock.
static void
dsd_event_enrich_committed_alias(const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                 const dsd_call_event_lifecycle* lifecycle, uint64_t epoch, Event_History* item,
                                 int alias_changed, int withdrawal_rendered) {
    /* A withdrawn home already re-rendered the row (dsd_event_enrich_follow_home_withdrawal()): the corrected line goes
       to the log with the alias, once, whatever the source label does below. */
    int rendered_changed = withdrawal_rendered;
    if (item->source_id != 0U) {
        char mode[sizeof item->s_mode];
        char name[sizeof item->s_name];
        if (dsd_source_label_lookup(state, item->source_id, mode, sizeof mode, name, sizeof name) && name[0] != '\0'
            && (strcmp(name, item->s_name) != 0 || strcmp(mode, item->s_mode) != 0)) {
            DSD_SNPRINTF(item->s_name, sizeof item->s_name, "%s", name);
            DSD_SNPRINTF(item->s_mode, sizeof item->s_mode, "%s", mode);
            (void)watchdog_event_rerender_row(&lifecycle->committed_env, item, &rendered_changed);
        }
        watchdog_event_cache_source_label(state, slot, epoch, item);
    }
    if (opts == NULL || (!alias_changed && !rendered_changed)) {
        return;
    }
    watchdog_event_merge_added added;
    DSD_MEMSET(&added, 0, sizeof added);
    added.alias = alias_changed ? 1U : 0U;
    const char* rendered = (rendered_changed && item->event_string[0] != '\0') ? item->event_string : NULL;
    watchdog_event_write_log_entry(opts, slot, (uint8_t)(dsd_event_systype_has_slots(item->systype) ? 1U : 0U),
                                   "Enriched: ", rendered, item, &added);
}

// A call that withdrew its earlier talker's home (dsd_call_source_home::withdrawn): an alias written to its row now is
// the new talker's, so the row lets the home go with it. Above all on a committed row (a notice committed the
// reacquired segment before the withdrawal): left with the old home, the terminator's merge would read the staged
// row's withdrawal as a replacement of that home and put the staged row's empty alias over the new one.
// A committed row the withdrawal changes (it showed the home) also takes the call's working address, as the staged
// row's fill-if-blank merge would, and is re-rendered against the environment it committed under, so the line both
// frontends show names the talker now rather than the withdrawn radio. Returns 1 when that re-render changed the
// line, which the enrichment then logs (dsd_event_enrich_committed_alias()).
static int
dsd_event_enrich_follow_home_withdrawal(const dsd_call_snapshot* call, const dsd_call_event_lifecycle* lifecycle,
                                        uint8_t history_index, Event_History* item) {
    if (call->source_home.valid != 0U || call->source_home.withdrawn == 0U) {
        return 0;
    }
    const int showed_home = item->src_home_key != 0U || item->src_home[0] != '\0';
    item->src_home_key = 0U;
    item->src_home[0] = '\0';
    item->src_home_withdrawn = 1U;
    if (history_index == 0U || !showed_home) {
        return 0;
    }
    if (item->source_id == 0U && call->ota_source_id != 0U && call->ota_source_id <= UINT32_MAX) {
        item->source_id = (uint32_t)call->ota_source_id;
    }
    int rendered_changed = 0;
    (void)watchdog_event_rerender_row(&lifecycle->committed_env, item, &rendered_changed);
    return rendered_changed;
}

// Caller holds the call-state lock. Write the enrichment into the row the epoch found, staged or committed.
static void
dsd_event_enrich_row_locked(const dsd_opts* opts, dsd_state* state, uint8_t slot, dsd_call_state_ext* ext,
                            dsd_call_snapshot* call, uint64_t epoch, uint8_t history_index, const char* value,
                            dsd_event_enrichment_kind kind) {
    Event_History* item = &state->event_history_s[slot].Event_History_Items[history_index];
    const int alias_changed =
        kind == DSD_EVENT_ENRICH_ALIAS && strncmp(item->alias, value, sizeof(item->alias) - 1U) != 0;
    const int withdrawal_rendered =
        kind == DSD_EVENT_ENRICH_ALIAS
            ? dsd_event_enrich_follow_home_withdrawal(call, &ext->events[slot], history_index, item)
            : 0;
    dsd_event_enrich_apply(state, slot, epoch, item, value, kind);
    if (state->event_crc_invalid[slot]) {
        dsd_event_enrich_mark_crc(ext, call, item, state->event_crc_invalid[slot]);
    }
    if (history_index != 0U) {
        // Late enrichment landed on a committed row, not the staged one.
        if (kind == DSD_EVENT_ENRICH_ALIAS) {
            dsd_event_enrich_committed_alias(opts, state, slot, &ext->events[slot], epoch, item, alias_changed,
                                             withdrawal_rendered);
        }
        state->event_history_s[slot].commit_rev++;
    }
    dsd_event_history_mark_dirty(&state->event_history_s[slot]);
}

static int
dsd_event_enrich_epoch(const dsd_opts* opts, dsd_state* state, uint8_t slot, int protocol, uint64_t epoch,
                       const char* value, dsd_event_enrichment_kind kind) {
    if (!state || !state->event_history_s || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE
        || epoch == 0U || !value) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    events_ext_lock(ext);
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    /* A call the receive policy is still checking or rejects publishes nothing, enrichment included (issue #637); nor
       does another protocol's call take what this protocol decoded. */
    if (call->epoch != epoch || !dsd_call_state_update_is_protocols(call, protocol)
        || call->receive_verdict == DSD_RECEIVE_CHECKING || call->receive_verdict == DSD_RECEIVE_REJECTED) {
        events_ext_unlock(ext);
        return 0;
    }
    uint8_t history_index = 0U;
    const dsd_event_enrich_target target =
        dsd_event_enrich_find_row(state, slot, epoch, &ext->events[slot], &history_index);
    if (target == DSD_EVENT_ENRICH_TARGET_UNOPENED) {
        dsd_event_enrich_unopened(state, slot, ext, call, value, kind);
    }
    if (target != DSD_EVENT_ENRICH_TARGET_ROW) {
        events_ext_unlock(ext);
        return 0;
    }
    dsd_event_enrich_row_locked(opts, state, slot, ext, call, epoch, history_index, value, kind);
    events_ext_unlock(ext);
    return 1;
}

int
dsd_event_enrich_alias(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch, const char* alias) {
    return dsd_event_enrich_epoch(NULL, state, slot, protocol, epoch, alias, DSD_EVENT_ENRICH_ALIAS);
}

int
dsd_event_enrich_alias_ex(const dsd_opts* opts, dsd_state* state, uint8_t slot, int protocol, uint64_t epoch,
                          const char* alias) {
    return dsd_event_enrich_epoch(opts, state, slot, protocol, epoch, alias, DSD_EVENT_ENRICH_ALIAS);
}

int
dsd_event_withdraw_alias(const dsd_opts* opts, dsd_state* state, uint8_t slot, int protocol, uint64_t epoch) {
    if (!state || !state->event_history_s || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE
        || epoch == 0U) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    events_ext_lock(ext);
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->epoch != epoch || !dsd_call_state_update_is_protocols(call, protocol)) {
        events_ext_unlock(ext);
        return 0;
    }
    const int held = call->receive_verdict == DSD_RECEIVE_CHECKING || call->receive_verdict == DSD_RECEIVE_REJECTED;
    uint8_t history_index = 0U;
    const dsd_event_enrich_target target =
        dsd_event_enrich_find_row(state, slot, epoch, &ext->events[slot], &history_index);
    if (target != DSD_EVENT_ENRICH_TARGET_ROW) {
        if (held) {
            dsd_event_set_live_alias(state, slot, epoch, "");
        } else if (target == DSD_EVENT_ENRICH_TARGET_UNOPENED) {
            dsd_event_enrich_unopened(state, slot, ext, call, "", DSD_EVENT_ENRICH_ALIAS);
        }
        events_ext_unlock(ext);
        return 0;
    }
    Event_History_I* history = &state->event_history_s[slot];
    if (held) {
        // Nothing the call names now may reach the row: the alias goes and the rest stays as it was admitted.
        history->Event_History_Items[history_index].alias[0] = '\0';
        dsd_event_set_live_alias(state, slot, epoch, "");
        if (history_index != 0U) {
            history->commit_rev++;
        }
        dsd_event_history_mark_dirty(history);
    } else {
        dsd_event_enrich_row_locked(opts, state, slot, ext, call, epoch, history_index, "", DSD_EVENT_ENRICH_ALIAS);
    }
    events_ext_unlock(ext);
    return 1;
}

int
dsd_event_enrich_gps(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch, const char* gps) {
    return dsd_event_enrich_epoch(NULL, state, slot, protocol, epoch, gps, DSD_EVENT_ENRICH_GPS);
}

int
dsd_event_enrich_text(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch, const char* text) {
    return dsd_event_enrich_epoch(NULL, state, slot, protocol, epoch, text, DSD_EVENT_ENRICH_TEXT);
}

/* ---- Position writers (issue #800) ---- */

/* An admitted report that names no source a row could check: hashed, unverified, or neither ID nor callsign. */
static int
dsd_event_pos_fix_anonymous(const dsd_position_fix* fix) {
    if ((fix->flags & (uint16_t)(DSD_POS_FLAG_SOURCE_HASHED | DSD_POS_FLAG_SOURCE_UNVERIFIED)) != 0U) {
        return 1;
    }
    return fix->source_id == 0U && fix->source_text[0] == '\0';
}

/* The report's callsign against the subject's (a call's or a notice's), both compared as a call keeps identity text
 * (whitespace runs one space). The report keeps DSD_POSITION_SOURCE_TEXT_SIZE - 1 bytes: a report cut there matches
 * the subject's longer callsign by its prefix. */
static int
dsd_event_pos_callsign_matches(const char* text, const char* callsign) {
    char subject[DSD_CALL_IDENTITY_TEXT_SIZE];
    char mine[DSD_CALL_IDENTITY_TEXT_SIZE];
    dsd_call_state_normalize_identity_text(subject, text);
    dsd_call_state_normalize_identity_text(mine, callsign);
    const size_t n = strnlen(mine, sizeof mine);
    if (n == 0U || strncmp(subject, mine, n) != 0) {
        return 0;
    }
    /* Cut: all DSD_POSITION_SOURCE_TEXT_SIZE - 1 bytes used and the last one part of the callsign, not padding. */
    const size_t raw = strnlen(callsign, DSD_POSITION_SOURCE_TEXT_SIZE);
    const int cut = raw == DSD_POSITION_SOURCE_TEXT_SIZE - 1U && !dsd_ascii_isspace((unsigned char)callsign[raw - 1U]);
    return subject[n] == '\0' || cut;
}

/* A report of @p fix_protocol may describe a subject of @p protocol: one protocol class, as attribution compares
 * them (dsd_position_attribution_class(): P25 Phase 1 and Phase 2 apart, else the protocol family). A Phase 2 report
 * never lands on a Phase 1 call still open on the slot, named or anonymous. */
static int
dsd_event_pos_same_class(int protocol, int fix_protocol) {
    return dsd_position_protocol_family(protocol) >= 0
           && dsd_position_attribution_class(protocol) == dsd_position_attribution_class(fix_protocol);
}

/* The typed-source rule (spec 2.7): the report may describe the subject (a call or a notice) of @p protocol, numeric
 * @p source_id and callsign @p text: the same protocol class (dsd_event_pos_same_class()), the same source ID and
 * callsign where the report names them, and an anonymous report only for a subject that names no source (spec
 * 2.14). */
static int
dsd_event_pos_source_compatible(int protocol, uint64_t source_id, const char* text, const dsd_position_fix* fix) {
    if (!dsd_event_pos_same_class(protocol, fix->protocol)) {
        return 0;
    }
    if (dsd_event_pos_fix_anonymous(fix)) {
        return source_id == 0U && text[0] == '\0';
    }
    if (fix->source_id != 0U && source_id != (uint64_t)fix->source_id) {
        return 0;
    }
    return fix->source_text[0] == '\0' || dsd_event_pos_callsign_matches(text, fix->source_text);
}

/* The report was heard where the row was, by the reception rule (dsd_position_same_reception(), fail closed): the
 * row's own reception -- a row a reacquired segment merged into keeps the one it was heard on, never the closing
 * call's -- and the report's reception scope, discriminator and origin epoch. The sender scope is only the track key.
 * And it is newer than the row's position. */
static int
dsd_event_pos_row_takes(const Event_History* item, const dsd_position_fix* fix) {
    dsd_position_reception row_rx;
    dsd_position_reception fix_rx;
    watchdog_event_row_reception(&item->rx_scope, item->systype, &row_rx);
    dsd_position_fix_reception(fix, &fix_rx);
    if (!dsd_position_same_reception(&row_rx, &fix_rx)) {
        return 0;
    }
    return !item->pos.valid || fix->rev > item->pos.rev;
}

/* Text and position in one step. */
static void
dsd_event_pos_write(Event_History* item, const dsd_position_fix* fix, const char* gps_text) {
    DSD_SNPRINTF(item->gps_s, sizeof(item->gps_s), "%s", gps_text);
    dsd_event_pos_set_from_fix(&item->pos, fix);
}

/* A notice that takes a report was heard where the report was (its origin, for a multi-fragment one). */
static void
dsd_event_pos_write_notice(Event_History* item, const dsd_position_fix* fix, const char* gps_text) {
    dsd_event_pos_write(item, fix, gps_text);
    DSD_MEMSET(&item->rx_scope, 0, sizeof(item->rx_scope));
    item->rx_scope.scope = fix->reception_scope;
    item->rx_scope.identity_freq_hz = fix->reception_scope.kind == (uint8_t)DSD_POS_SCOPE_P25_NAC ? fix->freq_hz : 0;
    item->rx_scope.tuned_hz = fix->freq_hz;
    item->rx_scope.rx_gen = fix->origin_gen;
    item->rx_scope.epoch_known = 1U;
    item->rx_scope.resolved = 1U;
}

static int
dsd_event_pos_call_compatible(const dsd_call_snapshot* call, const dsd_position_fix* fix) {
    return dsd_event_pos_source_compatible(call->protocol, call->ota_source_id, call->source_text, fix);
}

/* Caller holds the call-state lock: the epoch's call (ACTIVE, or ENDED when @p allow_ended) is the slot's canonical
 * call and the receive policy publishes it. */
static int
dsd_event_pos_call_open_for(const dsd_call_snapshot* call, uint64_t epoch, int allow_ended) {
    if (call->epoch != epoch || call->receive_verdict == DSD_RECEIVE_CHECKING
        || call->receive_verdict == DSD_RECEIVE_REJECTED) {
        return 0;
    }
    return call->phase == DSD_CALL_PHASE_ACTIVE || (allow_ended && call->phase == DSD_CALL_PHASE_ENDED);
}

/* A position written into row @p item after the row committed: its event log line went out without it, so append the
 * row's GPS line with the row's own stamp, as a late alias does (dsd_event_enrich_committed_alias()). opts NULL writes
 * no log line. */
static void
dsd_event_pos_log_committed(const dsd_opts* opts, uint8_t slot, const Event_History* item) {
    if (opts == NULL) {
        return;
    }
    watchdog_event_merge_added added;
    DSD_MEMSET(&added, 0, sizeof added);
    added.gps = 1U;
    watchdog_event_write_log_entry(opts, slot, (uint8_t)(dsd_event_systype_has_slots(item->systype) ? 1U : 0U),
                                   "Enriched: ", NULL, item, &added);
}

/* Caller holds the call-state lock. Write the report into the epoch's row, or decline. */
static int
dsd_event_enrich_position_locked(const dsd_opts* opts, dsd_state* state, uint8_t slot, dsd_call_state_ext* ext,
                                 uint64_t epoch, const dsd_position_fix* fix, const char* gps_text) {
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    uint8_t history_index = 0U;
    const dsd_event_enrich_target target =
        dsd_event_enrich_find_row(state, slot, epoch, &ext->events[slot], &history_index);
    if (target == DSD_EVENT_ENRICH_TARGET_UNOPENED) {
        dsd_event_enrich_unopened(state, slot, ext, call, gps_text, DSD_EVENT_ENRICH_GPS);
    }
    if (target != DSD_EVENT_ENRICH_TARGET_ROW) {
        return 0;
    }
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History* item = &event_struct->Event_History_Items[history_index];
    /* The transmission's CRC provenance marks the call and its row whether or not the row takes the position, as
       every enrichment of a found row does. */
    const uint8_t crc_flags = state->event_crc_invalid[slot];
    const uint8_t crc_before = item->crc_invalid;
    if (crc_flags) {
        dsd_event_enrich_mark_crc(ext, call, item, crc_flags);
    }
    if (!dsd_event_pos_row_takes(item, fix)) {
        if (item->crc_invalid != crc_before) {
            if (history_index != 0U) {
                event_struct->commit_rev++; /* the committed row's marking changed */
            }
            dsd_event_history_mark_dirty(event_struct);
        }
        return 0;
    }
    dsd_event_pos_write(item, fix, gps_text);
    if (history_index != 0U) {
        event_struct->commit_rev++; /* late enrichment of a committed row */
        dsd_event_pos_log_committed(opts, slot, item);
    }
    dsd_event_history_mark_dirty(event_struct);
    return 1;
}

static int
dsd_event_enrich_position_impl(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint64_t epoch, int allow_ended,
                               const dsd_position_fix* fix, const char* gps_text) {
    if (!state || !state->event_history_s || slot >= DSD_CALL_STATE_SLOT_COUNT || epoch == 0U
        || !dsd_event_pos_fix_admitted(fix) || !gps_text) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    events_ext_lock(ext);
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    int written = 0;
    if (dsd_event_pos_call_open_for(call, epoch, allow_ended) && dsd_event_pos_call_compatible(call, fix)) {
        written = dsd_event_enrich_position_locked(opts, state, slot, ext, epoch, fix, gps_text);
    }
    events_ext_unlock(ext);
    return written;
}

int
dsd_event_enrich_position(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint64_t epoch,
                          const dsd_position_fix* fix, const char* gps_text) {
    return dsd_event_enrich_position_impl(opts, state, slot, epoch, 0, fix, gps_text);
}

int
dsd_event_capture_closing_call(const dsd_state* state, uint8_t slot, dsd_event_closing_call* out) {
    if (!state || !out || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.epoch == 0U || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    out->epoch = call.epoch;
    out->source_id = call.ota_source_id;
    out->target_id = call.ota_target_id;
    out->protocol = call.protocol;
    out->slot = slot;
    out->valid = 1U;
    return 1;
}

int
dsd_event_enrich_position_closing(const dsd_opts* opts, dsd_state* state, const dsd_event_closing_call* closing,
                                  const dsd_position_fix* fix, const char* gps_text) {
    if (!closing) {
        return -1;
    }
    if (!closing->valid) {
        return (!state || !dsd_event_pos_fix_admitted(fix) || !gps_text) ? -1 : 0;
    }
    return dsd_event_enrich_position_impl(opts, state, closing->slot, closing->epoch, 1, fix, gps_text);
}

int
dsd_event_set_open_call_position(dsd_state* state, uint8_t slot, const dsd_position_fix* fix, const char* gps_text) {
    if (!state || !state->event_history_s || slot > 1U || !dsd_event_pos_fix_admitted(fix) || !gps_text) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    events_ext_lock(ext);
    const dsd_call_snapshot* call = &ext->calls.slots[slot];
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History* item = &event_struct->Event_History_Items[0];
    int written = 0;
    if (watchdog_event_slot_call_is_open(call, &ext->events[slot]) && dsd_event_pos_call_compatible(call, fix)
        && dsd_event_pos_row_takes(item, fix)) {
        dsd_event_pos_write(item, fix, gps_text);
        dsd_event_history_mark_dirty(event_struct);
        written = 1;
    }
    events_ext_unlock(ext);
    return written;
}

void
dsd_event_history_reset(dsd_state* state) {
    if (state == NULL || state->event_history_s == NULL) {
        return;
    }
    (void)dsd_call_state_ensure(state);
    dsd_event_history_transaction transaction;
    events_transaction_begin(state, &transaction);
    // The transaction already holds the call-state mutex that guards ext->events, so the rows
    // and the bookkeeping that points into them are cleared together.
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        init_event_history(&state->event_history_s[slot], 0, DSD_EVENT_HISTORY_LEN);
        dsd_event_staging_clear_locked(&state->event_history_s[slot]);
        if (ext != NULL) {
            // epoch and ended_committed are deliberately left alone. They say which call the slot
            // has already finished rendering, not which row it landed in: clearing them would
            // make an ended-but-still-retained call look unrendered, and the next sync pass would
            // commit it all over again -- resurrecting, in a freshly cleared history, the very row
            // the operator just deleted.
            dsd_call_state_invalidate_event_lifecycle(&ext->events[slot]);
        }
        // The cleared rows took the rows recordings were waiting for with them.
        wav_journal_unlink_pending_except((uint8_t)slot, 0U);
    }
    events_transaction_end(&transaction);
}

int
dsd_event_history_copy_snapshot(const dsd_state* state, Event_History_I out[2]) {
    if (!state || !out) {
        return -1;
    }
    if (!state->event_history_s) {
        DSD_MEMSET(out, 0, sizeof(Event_History_I) * 2U);
        return 0;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (ext) {
        events_ext_lock(ext);
    }
    DSD_MEMCPY(out, state->event_history_s, sizeof(Event_History_I) * 2U);
    if (ext) {
        events_ext_unlock(ext);
    }
    return 1;
}

static int
dsd_event_history_copy_incremental_locked(const dsd_state* src, Event_History_I event_history[2],
                                          const uint64_t source_revisions[2], int force_copy, uint8_t copied[2]) {
    if (src->event_history_s == NULL) {
        DSD_MEMSET(event_history, 0, sizeof(Event_History_I) * 2U);
        return 0;
    }
    for (size_t slot = 0; slot < 2U; slot++) {
        const uint64_t revision = src->event_history_s[slot].revision;
        if (force_copy || source_revisions == NULL || source_revisions[slot] != revision) {
            DSD_MEMCPY(&event_history[slot], &src->event_history_s[slot], sizeof(Event_History_I));
            copied[slot] = 1U;
        }
    }
    return 1;
}

int
dsd_event_state_copy_snapshot_incremental(dsd_state* dst, const dsd_state* src, Event_History_I event_history[2],
                                          const uint64_t source_revisions[2], int force_copy, uint8_t copied[2]) {
    if (!dst || !src || !event_history || !copied) {
        return -1;
    }
    copied[0] = 0U;
    copied[1] = 0U;
    const dsd_call_state_ext* src_ext = dsd_call_state_ext_peek(src);
    if (dst == src) {
        if (src_ext) {
            events_ext_lock(src_ext);
        }
        const int copied_history =
            dsd_event_history_copy_incremental_locked(src, event_history, source_revisions, force_copy, copied);
        if (src_ext) {
            events_ext_unlock(src_ext);
        }
        return copied_history;
    }
    dsd_call_state_ext* dst_ext = NULL;
    if (src_ext) {
        dst_ext = dsd_call_state_ext_get(dst, 1);
        if (!dst_ext) {
            (void)dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_CALL_STATE, NULL, NULL);
        }
        events_ext_lock(src_ext);
        if (dst_ext) {
            events_ext_lock(dst_ext);
            dst_ext->calls = src_ext->calls;
            dst_ext->recent = src_ext->recent;
            DSD_MEMCPY(dst_ext->events, src_ext->events, sizeof(dst_ext->events));
            DSD_MEMCPY(dst_ext->epoch_sequence, src_ext->epoch_sequence, sizeof(dst_ext->epoch_sequence));
        }
    } else {
        (void)dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_CALL_STATE, NULL, NULL);
    }

    const int copied_history =
        dsd_event_history_copy_incremental_locked(src, event_history, source_revisions, force_copy, copied);
    if (dst_ext) {
        events_ext_unlock(dst_ext);
    }
    if (src_ext) {
        events_ext_unlock(src_ext);
    }
    return dst_ext || !src_ext ? copied_history : -1;
}

int
dsd_event_state_copy_snapshot(dsd_state* dst, const dsd_state* src, Event_History_I event_history[2]) {
    uint8_t copied[2];
    return dsd_event_state_copy_snapshot_incremental(dst, src, event_history, NULL, 1, copied);
}

void
watchdog_event_status(dsd_state* state, const char* status_string, uint8_t slot) {
    if (state == NULL || state->event_history_s == NULL || status_string == NULL || slot >= 2) {
        return;
    }

    (void)dsd_call_state_ensure(state);
    dsd_event_history_transaction transaction;
    events_transaction_begin(state, &transaction);
    Event_History_I* event_struct = &state->event_history_s[slot];
    init_event_history(event_struct, 0, 1);

    Event_History* item = &event_struct->Event_History_Items[0];
    item->write = 0;
    dsd_event_history_item_set_metadata(item, DSD_EVENT_SEVERITY_INFO, DSD_EVENT_CATEGORY_STATUS);
    item->systype = -1;
    item->subtype = -1;
    item->source_id = 0;
    item->target_id = 0;

    time_t now = watchdog_event_decode_second();
    item->event_time = now;

    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);

    DSD_SNPRINTF(item->event_string, sizeof item->event_string, "%s %s %s", datestr, timestr, status_string);
    dsd_event_history_mark_dirty(event_struct);
    events_transaction_end(&transaction);
}

// A notice line, with the scan channel it was heard on when there is one. Same shape as a voice
// row: the label sits between the 20-character timestamp prefix and the notice text, so a frontend
// parsing that prefix is unaffected, and the bracket is display only for the same reason it is on
// a voice row -- a channel name may contain ']', so read channel_label rather than parsing this.
// dsd_event_emit_system_notice() and watchdog_event_status() deliberately do not use this --
// neither describes traffic heard on a channel.
static void
watchdog_event_render_notice_line(const char* datestr, const char* timestr, const char* label, const char* notice,
                                  char* out, size_t out_sz) {
    if (label != NULL && label[0] != '\0') {
        DSD_SNPRINTF(out, out_sz, "%s %s [%s] %s", datestr, timestr, label, notice);
        return;
    }
    DSD_SNPRINTF(out, out_sz, "%s %s %s", datestr, timestr, notice);
}

static int
dsd_event_data_notice_args_valid(const dsd_opts* opts, const dsd_state* state, uint8_t slot,
                                 const dsd_call_observation* observation, dsd_event_category category,
                                 const char* notice) {
    if (opts == NULL || state == NULL || state->event_history_s == NULL || observation == NULL || notice == NULL
        || slot > 1U || observation->slot != slot || observation->kind != DSD_CALL_KIND_DATA) {
        return 0;
    }
    return category == DSD_EVENT_CATEGORY_DATA || category == DSD_EVENT_CATEGORY_CONTROL;
}

/* A notice's GPS: the text, with the admitted report it describes when there is one (@p fix, rev set). The report goes
 * in only when its typed source is the notice's own; otherwise neither the text nor the position does, so the two never
 * disagree. */
static void
watchdog_event_notice_set_gps(Event_History* item, const dsd_call_observation* observation, const char* gps,
                              const dsd_position_fix* fix) {
    if (fix == NULL || !dsd_event_pos_fix_admitted(fix)) { /* No report, or one admission never saw: text only. */
        DSD_SNPRINTF(item->gps_s, sizeof(item->gps_s), "%s", gps);
        return;
    }
    const int cleared = (fix->flags & (uint16_t)(DSD_POS_FLAG_SOURCE_HASHED | DSD_POS_FLAG_SOURCE_UNVERIFIED)) != 0U;
    if (cleared && dsd_event_pos_same_class(observation->protocol, fix->protocol)) {
        /* Admission cleared the report's identity: the notice names nobody either, and keeps the position. */
        item->source_id = 0U;
        item->target_id = 0U;
        item->src_str[0] = '\0';
        item->src_home[0] = '\0';
        item->src_home_key = 0U;
        item->src_home_withdrawn = 0U;
        item->tgt_str[0] = '\0';
        dsd_event_pos_write_notice(item, fix, gps);
        return;
    }
    if (dsd_event_pos_source_compatible(observation->protocol, observation->ota_source_id, observation->source_text,
                                        fix)) {
        dsd_event_pos_write_notice(item, fix, gps);
    }
}

/* The site a notice was heard on, by the call rows' rule (watchdog_event_current_load_system()): the site parts of the
 * received identity when it is a record of the notice's family; none playing back files, for M17, dPMR, a protocol of
 * no family and a TETRA direct mode carrier. Zero when none. */
static void
watchdog_event_notice_site(const dsd_opts* opts, const dsd_state* state, int protocol, dsd_received_identity* site) {
    const dsd_rxid_family family = dsd_rxid_family_for_sync(protocol);
    if (opts->playfiles != 0 || family == DSD_RXID_FAMILY_NONE || family == DSD_RXID_FAMILY_OTHER
        || DSD_SYNC_IS_M17(protocol) || DSD_SYNC_IS_DPMR(protocol)) {
        return;
    }
    if (watchdog_event_tetra_direct_mode(state, protocol)) {
        return;
    }
    watchdog_event_site_take(&state->rx_id, family, site);
}

/* A notice's identity, stamped at emit so a saved notice row can rebuild its track (spec 2.7): the sender scope its
 * position carries, else the scope of the reception it was heard on (none for the callsign protocols), and its site. */
static void
watchdog_event_notice_stamp_identity(const dsd_opts* opts, const dsd_state* state, Event_History* item,
                                     const dsd_call_observation* observation) {
    if (!item->rx_scope.resolved && opts->playfiles == 0 && dsd_position_protocol_family(observation->protocol) >= 0) {
        watchdog_event_rx_scope_take(&item->rx_scope, observation->protocol, &state->rx_id,
                                     dsd_opts_tuned_freq_hz(opts), dsd_state_reception_generation(state));
    }
    if (!item->pos.valid) {
        item->pos.scope = item->rx_scope.scope;
        item->pos.identity_freq_hz = item->rx_scope.identity_freq_hz;
    }
    watchdog_event_notice_site(opts, state, observation->protocol, &item->site_id);
}

/* The notice's payload: the staged one (consumed) or the caller's own GPS, then its identity. */
static void
watchdog_event_notice_payload(const dsd_opts* opts, const dsd_state* state, Event_History_I* event_struct,
                              Event_History* item, const dsd_call_observation* observation, const char* gps,
                              const dsd_position_fix* fix) {
    if (gps == NULL) {
        const Event_History_Staged* staged = &event_struct->staged;
        watchdog_event_notice_set_gps(item, observation, staged->gps_s, &staged->pos_fix);
        DSD_SNPRINTF(item->text_message, sizeof item->text_message, "%s", staged->text_message);
        dsd_event_staging_clear_locked(event_struct);
    } else {
        watchdog_event_notice_set_gps(item, observation, gps, fix);
    }
    watchdog_event_notice_stamp_identity(opts, state, item, observation);
}

/* gps NULL consumes the slot's staged payload; otherwise the notice carries @p gps (with the admitted @p fix it
 * describes, or NULL) and the staging is left alone. */
static int
dsd_event_emit_data_notice_impl(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                                dsd_event_category category, const char* notice, const char* gps,
                                const dsd_position_fix* fix) {
    const int consume_staged_payload = gps == NULL;
    if (!dsd_event_data_notice_args_valid(opts, state, slot, observation, category, notice)) {
        return -1;
    }
    if (!dsd_receive_allows(opts, state, observation->protocol, slot)) {
        if (consume_staged_payload) {
            dsd_event_stage_clear(state, slot);
        }
        return 0;
    }

    (void)dsd_call_state_ensure(state);
    dsd_event_history_transaction transaction;
    events_transaction_begin(state, &transaction);
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History active;
    DSD_MEMCPY(&active, &event_struct->Event_History_Items[0], sizeof(active));
    init_event_history(event_struct, 0, 1);

    Event_History* item = &event_struct->Event_History_Items[0];
    item->write = 1;
    item->crc_invalid = state->event_crc_invalid[slot];
    dsd_event_history_item_set_metadata(
        item, dsd_crc_is_failed(item->crc_invalid) ? DSD_EVENT_SEVERITY_WARNING : DSD_EVENT_SEVERITY_INFO, category);
    item->systype = observation->protocol;
    item->analog_mode = observation->analog_mode;
    dsd_receive_identity_current(state, observation->protocol, slot, &item->receive_identity);
    DSD_SNPRINTF(item->service_label, sizeof(item->service_label), "%s",
                 dsd_receive_service_name(&opts->receive.names, &item->receive_identity));
    item->subtype = DSD_EVENT_SUBTYPE_EXPLICIT_DATA;
    item->gi = -1;
    item->source_id = observation->ota_source_id <= UINT32_MAX ? (uint32_t)observation->ota_source_id : 0U;
    item->target_id = observation->ota_target_id <= UINT32_MAX ? (uint32_t)observation->ota_target_id : 0U;
    item->channel = observation->channel;
    // Resolved live rather than from a staged row: unlike a voice epoch, a notice is rendered
    // exactly once, and the PDU it reports decoded while the receiver was still tuned here. The
    // question is answered either way, empty label included, so the row says so.
    (void)dsd_channel_label_current(opts, state, item->channel_label, sizeof(item->channel_label));
    item->channel_label_resolved = 1U;
    watchdog_event_stamp_tuner_owner(opts, state, &item->operator_tuned, &item->scan_member, &item->tuning_moved);
    watchdog_event_stamp_scan_list_row(opts, state, &item->scan_list_row, &item->scan_list_rev);
    // Live for the same reason: the notice's own frequency when the PDU named one, else the tuned
    // frequency, and the carrier's access code. Neither is taken playing back files, where the
    // decoder state describes no carrier (see watchdog_event_current_load_tuning()).
    if (observation->frequency_hz > 0) {
        item->freq_hz = observation->frequency_hz;
    } else if (opts->playfiles == 0) {
        item->freq_hz = (int64_t)dsd_opts_tuned_freq_hz(opts);
    }
    if (opts->playfiles == 0) {
        (void)dsd_access_code_current(state, observation->protocol, observation->service_options,
                                      observation->has_service_metadata, &item->access_code_kind, &item->access_code);
    }
    item->event_time = watchdog_event_decode_second();
    DSD_SNPRINTF(item->src_str, sizeof(item->src_str), "%s", observation->source_text);
    item->src_home[0] = '\0';
    item->src_home_key = 0U;
    item->src_home_withdrawn = 0U;
    DSD_SNPRINTF(item->tgt_str, sizeof(item->tgt_str), "%s", observation->target_text);
    watchdog_event_notice_payload(opts, state, event_struct, item, observation, gps, fix);

    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    watchdog_event_render_notice_line(datestr, timestr,
                                      item->service_label[0] ? item->service_label : item->channel_label, notice,
                                      item->event_string, sizeof(item->event_string));
    watchdog_event_mark_crc(item->event_string, sizeof(item->event_string), 0U, item->crc_invalid);

    write_event_to_log_file(opts, state, slot, 0U, item->event_string);
    push_event_history(event_struct);
    DSD_MEMCPY(&event_struct->Event_History_Items[0], &active, sizeof(active));
    dsd_event_history_mark_dirty(event_struct);
    events_transaction_end(&transaction);

    dsd_frame_logf(opts, "FRAME DATA %sslot=%d src=%llu dst=%llu %s", dsd_crc_marker(state->event_crc_invalid[slot]),
                   slot + 1, (unsigned long long)observation->ota_source_id,
                   (unsigned long long)observation->ota_target_id, notice);

    if (dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_DATA)) {
        beeper(opts, state, slot, 80, 3);
    }
    return 0;
}

int
dsd_event_emit_data_notice_classified(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                      const dsd_call_observation* observation, dsd_event_category category,
                                      const char* notice) {
    return dsd_event_emit_data_notice_impl(opts, state, slot, observation, category, notice, NULL, NULL);
}

int
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    return dsd_event_emit_data_notice_classified(opts, state, slot, observation, DSD_EVENT_CATEGORY_DATA, notice);
}

int
dsd_event_emit_data_notice_classified_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                               const dsd_call_observation* observation, dsd_event_category category,
                                               const char* notice, const char* gps) {
    if (gps == NULL) {
        return -1;
    }
    return dsd_event_emit_data_notice_impl(opts, state, slot, observation, category, notice, gps, NULL);
}

int
dsd_event_emit_data_notice_with_position(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                         const dsd_call_observation* observation, dsd_event_category category,
                                         const char* notice, const dsd_position_fix* fix, const char* gps_text) {
    if (!dsd_event_pos_fix_admitted(fix) || gps_text == NULL) {
        return -1;
    }
    return dsd_event_emit_data_notice_impl(opts, state, slot, observation, category, notice, gps_text, fix);
}

int
dsd_event_emit_data_notice_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                    const dsd_call_observation* observation, const char* notice, const char* gps) {
    return dsd_event_emit_data_notice_classified_with_gps(opts, state, slot, observation, DSD_EVENT_CATEGORY_DATA,
                                                          notice, gps);
}

int
dsd_event_emit_system_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const char* notice) {
    if (opts == NULL || state == NULL || state->event_history_s == NULL || notice == NULL || slot > 1U) {
        return -1;
    }

    (void)dsd_call_state_ensure(state);
    dsd_event_history_transaction transaction;
    events_transaction_begin(state, &transaction);
    Event_History_I* event_struct = &state->event_history_s[slot];
    Event_History active;
    DSD_MEMCPY(&active, &event_struct->Event_History_Items[0], sizeof(active));
    init_event_history(event_struct, 0, 1);

    Event_History* item = &event_struct->Event_History_Items[0];
    item->write = 1;
    dsd_event_history_item_set_metadata(item, DSD_EVENT_SEVERITY_INFO, DSD_EVENT_CATEGORY_SYSTEM);
    item->systype = DSD_SYNC_NONE;
    item->subtype = -1;
    item->gi = -1;
    item->event_time = watchdog_event_decode_second();

    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    DSD_SNPRINTF(item->event_string, sizeof(item->event_string), "%s %s %s", datestr, timestr, notice);

    write_event_to_log_file(opts, state, slot, 0U, item->event_string);
    push_event_history(event_struct);
    DSD_MEMCPY(&event_struct->Event_History_Items[0], &active, sizeof(active));
    dsd_event_history_mark_dirty(event_struct);
    events_transaction_end(&transaction);

    dsd_frame_logf(opts, "FRAME SYSTEM slot=%d %s", slot + 1, notice);
    return 0;
}
