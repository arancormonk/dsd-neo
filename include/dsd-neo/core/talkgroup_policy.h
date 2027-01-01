// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Talkgroup/private policy evaluation and shared mutation helpers.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_TALKGROUP_POLICY_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_TALKGROUP_POLICY_H_H

#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/id_pattern.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * How a lookup matched. Precedence is exact, then range, then pattern: PATTERN is the weakest match even though its
 * value is the largest (values are kept for serialized compatibility).
 */
typedef enum {
    DSD_TG_POLICY_MATCH_NONE = 0,
    DSD_TG_POLICY_MATCH_RANGE = 1,
    DSD_TG_POLICY_MATCH_EXACT = 2,
    DSD_TG_POLICY_MATCH_PATTERN = 3,
} dsd_tg_policy_match_type;

/** A row's ID kind (dsd_tg_policy_entry::kind). */
typedef enum {
    DSD_TG_POLICY_ROW_EXACT = 0, /**< one ID: id_start == id_end */
    DSD_TG_POLICY_ROW_RANGE = 1, /**< id_start..id_end, id_start < id_end */
    DSD_TG_POLICY_ROW_PATTERN =
        2, /**< digit pattern (core/id_pattern.h) in `pattern`; id_start = id_end = 0, never a span */
} dsd_tg_policy_row_kind;

typedef enum {
    DSD_TG_POLICY_SOURCE_IMPORTED = 0,
    DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS = 1,
    DSD_TG_POLICY_SOURCE_USER_LOCKOUT = 2,
    // Legacy/reserved: encrypted-call lockout no longer writes policy rows
    // (it lives in the core/enc_lockout.h ledger), but the value may still
    // appear in serialized policy tables from older sessions. Do not reuse.
    DSD_TG_POLICY_SOURCE_ENC_LOCKOUT = 3,
} dsd_tg_policy_entry_source;

typedef enum {
    DSD_TG_POLICY_UPSERT_ADD_IF_MISSING = 0,
    DSD_TG_POLICY_UPSERT_REPLACE_FIRST = 1,
    DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY = 2,
} dsd_tg_policy_upsert_mode;

typedef enum {
    DSD_TG_POLICY_BLOCK_NONE = 0u,
    DSD_TG_POLICY_BLOCK_GROUP_DISABLED = 1u << 0,
    DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED = 1u << 1,
    DSD_TG_POLICY_BLOCK_DATA_DISABLED = 1u << 2,
    DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED = 1u << 3,
    DSD_TG_POLICY_BLOCK_ALLOWLIST = 1u << 4,
    DSD_TG_POLICY_BLOCK_MODE = 1u << 5,
    DSD_TG_POLICY_BLOCK_HOLD = 1u << 6,
    DSD_TG_POLICY_BLOCK_AUDIO = 1u << 7,
    DSD_TG_POLICY_BLOCK_RECORD = 1u << 8,
    DSD_TG_POLICY_BLOCK_STREAM = 1u << 9,
    DSD_TG_POLICY_BLOCK_ENC_LOCKOUT = 1u << 10,
    DSD_TG_POLICY_BLOCK_SESSION_AVOID = 1u << 11,
    DSD_TG_POLICY_BLOCK_CALL_SKIP = 1u << 12,
    DSD_TG_POLICY_BLOCK_SOURCE = 1u << 13, /**< The radio list blocks a known party (mode B/DE): "radio blocked". */
} dsd_tg_policy_block_reason;

/** @brief Return the highest-priority diagnostic label for a block-reason mask. */
const char* dsd_tg_policy_block_reason_label(uint32_t block_reasons);

typedef struct {
    uint32_t id_start; /* 0 on a pattern row: read the bounds only of exact and range rows. */
    uint32_t id_end;
    char mode[8];
    char name[50];
    char tags[50]; /* Free text from the CSV tags/category column; frontends only, never consulted by policy. */
    int priority;
    uint8_t preempt;
    uint8_t audio;
    uint8_t record;
    uint8_t stream;
    uint8_t kind; /* dsd_tg_policy_row_kind */
    uint8_t source;
    unsigned int row;
    char pattern[DSD_ID_PATTERN_TEXT_MAX]; /* Canonical pattern text on a pattern row; empty otherwise. */
    /* The system a learned alias row (exact, source RUNTIME_ALIAS) was heard on (<dsd-neo/core/alias_learn.h>): it
     * names its radio only in that scope. Zero (invalid) on every other row, and on a learned row heard with no
     * scope; stores zero it there. */
    dsd_alias_scope scope;
} dsd_tg_policy_entry;

typedef struct {
    dsd_tg_policy_match_type match;
    dsd_tg_policy_entry entry;
} dsd_tg_policy_lookup;

typedef struct {
    uint32_t target_id;
    uint32_t source_id;
    int encrypted;
    int data_call;
    int private_call;
    int tune_allowed;
    int audio_allowed;
    int record_allowed;
    int stream_allowed;
    int priority;
    int preempt_requested;
    uint32_t block_reasons;
    int tg_hold_active;
    int tg_hold_match;
    char mode[8];
    char name[50];
    dsd_tg_policy_match_type match;
    /* Provenance. tune/audio/record/stream_allowed above are the combined answer: the talkgroup part AND the radio
     * part. The radio part comes from the radio ID list (<dsd-neo/core/source_alias.h>) for each known party (a group
     * call's source; both parties of a private call; an ID of 0 is unknown). Radio rows only restrict: they never
     * admit (-W) and never lift a talkgroup block. A Hold overrides the talkgroup part only (the media gates compute
     * (hold override || tg_x) && radio_x), and a radio block denies tuning under a Hold too. Without radio policy the
     * radio part allows everything and the talkgroup part equals the combined answer. */
    int radio_match;          /**< A known party matched a radio row with policy. */
    int radio_blocked;        /**< That row's mode is B/DE (DSD_TG_POLICY_BLOCK_SOURCE). */
    int radio_audio_allowed;  /**< Radio part of audio_allowed. */
    int radio_record_allowed; /**< Radio part of record_allowed. */
    int radio_stream_allowed; /**< Radio part of stream_allowed. */
    int tg_audio_allowed;     /**< Talkgroup part of audio_allowed (what a Hold may override). */
    int tg_record_allowed;    /**< Talkgroup part of record_allowed. */
    int tg_stream_allowed;    /**< Talkgroup part of stream_allowed. */
    int tg_tune_allowed;      /**< Talkgroup part of tune_allowed. */
} dsd_tg_policy_decision;

/**
 * @brief Whether tuning is denied by radio rules alone.
 *
 * 1 when @p decision denies tuning, its talkgroup part allows it, and every tuning denial reason is a radio reason
 * (DSD_TG_POLICY_BLOCK_SOURCE). A path that re-judges a call it already follows, because its identity was learned or
 * updated, keeps the call on such a rejection (the per-frame media gates mute and stop recording the radio); a new
 * grant is still refused. 0 for NULL.
 */
int dsd_tg_policy_decision_only_radio_blocks(const dsd_tg_policy_decision* decision);

/**
 * @brief Take the allow list's refusal (-W, DSD_TG_POLICY_BLOCK_ALLOWLIST) out of a finished decision on a call that
 * names no talkgroup, which no list can hold: an EDACS all-call (dsd_call_snapshot_is_edacs_all_call()).
 *
 * Every other reason stands: a Hold, a `0` row of the group list that blocks it, a session avoid, the radio list's
 * rows and the media flags. Tuning is allowed again only when none of those denies it (the talkgroup part by its own
 * reasons, the combined answer by a blocked radio's too). Admission, the audio, record and export gates, the release
 * after a list edit and the frontends' block label all apply it, so an all-call that is tuned is also heard.
 */
void dsd_tg_policy_lift_allow_list(dsd_tg_policy_decision* decision);

/**
 * @brief Whether Hold @p hold (dsd_state::tg_hold) matches a call: a private call by either party (@p source or
 * @p target), any other call by its target alone.
 *
 * The matching rule of the policy evaluators (dsd_tg_policy_decision::tg_hold_match). A path that judges a call
 * without a policy decision (a mixer's slot choice, a trunking hop or release) uses this, so it agrees with them: a
 * private call from the held radio is held, a group call the held radio talks on is not, on NXDN Type-C too
 * (dsd_tg_policy_evaluate_group_source_fallback()). 0 for hold 0. IDs are compared at full width, so an ID wider than
 * 32 bits never matches.
 */
static inline int
dsd_tg_policy_hold_matches(uint32_t hold, int private_call, uint64_t source, uint64_t target) {
    if (hold == 0U) {
        return 0;
    }
    return target == (uint64_t)hold || (private_call && source == (uint64_t)hold);
}

/**
 * @brief Whether the radio list's policy blocks radio @p radio_id (its winning row's mode is B/DE).
 *
 * 0 for radio 0 (unknown), without radio policy, or when no policy row blocks it. For a call whose target is unknown
 * but whose source is known (the -Y voice gate, frontends' block labels).
 */
int dsd_tg_policy_radio_blocked(const dsd_state* state, uint32_t radio_id);

/**
 * @brief Restrict a finished decision on a call whose source was checked as the literal 0 (issue #1036,
 * dsd_call_snapshot::source_zero_checked) by the radio list's exact `0` row (dsd_source_policy_lookup_exact_zero()).
 *
 * The row restricts the radio part as a known radio's row does (B/DE blocks it and denies tuning; audio, record and
 * stream off restrict those media; the block reasons follow), and adds to whatever the decision's radio part already
 * holds (a private call's destination row). The talkgroup part (tg_*) is left as it was. A caller applies it to the
 * decision it finally uses, only for such a call: an evaluator given source 0 treats the source as unknown.
 *
 * @return 1 when an exact `0` row matched and was applied to @p decision (radio_match set; a row that restricts
 * nothing, such as mode A with every medium on, leaves the permissions as they were), 0 when nothing matched (no radio
 * policy, no exact `0` row, NULL). Read the decision, not the return value, to tell whether the call is restricted.
 */
int dsd_tg_policy_apply_checked_zero_source(const dsd_state* state, dsd_tg_policy_decision* decision);

/**
 * @brief dsd_tg_policy_radio_blocked() for a source checked as the literal 0: whether the radio list's exact `0` row
 * blocks it (mode B/DE). 0 without radio policy or such a row.
 */
int dsd_tg_policy_checked_zero_source_blocked(const dsd_state* state);

/**
 * @brief Whether an encrypted call is denied tuning by the options alone (encrypted-call tuning off).
 *
 * The one rule the evaluators apply as DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED; a caller judging a decision evaluated
 * unencrypted (a media resolution) applies it for an encrypted call. 0 for NULL @p opts or a clear call.
 */
int dsd_tg_policy_encrypted_tune_denied(const dsd_opts* opts, int encrypted);

typedef struct {
    uint32_t target_id; /**< The call's over-the-air target: the active-call records match by it, so a patched P25 call
                             is one record (its supergroup) whichever member judges it; the decision carries the policy
                             priority. */
    uint32_t source_id;
    long freq_hz;
    int channel;
    int slot;
    int requires_tuner_retune;
} dsd_tg_policy_call_route;

int dsd_tg_policy_make_exact_entry(uint32_t id, const char* mode, const char* name, dsd_tg_policy_entry_source source,
                                   dsd_tg_policy_entry* out);
int dsd_tg_policy_add_range_entry(dsd_state* state, const dsd_tg_policy_entry* entry);
/**
 * @brief Append a pattern row (kind DSD_TG_POLICY_ROW_PATTERN, bounds 0/0, a valid pattern in `pattern`).
 *
 * The pattern is stored in its canonical form (lower-case `x`, single stars).
 *
 * @return 0 stored, 1 invalid row, -1 allocation failure.
 */
int dsd_tg_policy_add_pattern_entry(dsd_state* state, const dsd_tg_policy_entry* entry);
/** Row lookup for any ID: the first exact row (a talkgroup row before a learned alias), else the narrowest range (last
 * row wins ties), else the most specific pattern (dsd_id_pattern_more_specific(), last row wins ties). Learned alias
 * rows take part only as exact rows: an imported alias row (mode D without a scope), else the learned row of the
 * current reception's scope (dsd_alias_scope_current()), else one learned with no scope. Returns -1 for NULL @p out,
 * 0 otherwise (match NONE when nothing matched). */
int dsd_tg_policy_lookup_id(const dsd_state* state, uint32_t id, dsd_tg_policy_lookup* out);
/** Talkgroup lookup: the row that decides talkgroup @p tg in group evaluation. As dsd_tg_policy_lookup_id(), but a
 * learned alias row (a radio) never matches. Returns -1 for NULL @p out, 0 otherwise. */
int dsd_tg_policy_lookup_group(const dsd_state* state, uint32_t tg, dsd_tg_policy_lookup* out);
/** Number of pattern rows in the effective table; 0 without a policy context. */
size_t dsd_tg_policy_pattern_count(const dsd_state* state);
int dsd_tg_policy_has_entries(const dsd_state* state);
/** Exact-row label for any ID: the first exact row (a talkgroup row before a learned alias) with its mode and name.
 * The radio-side fallback of dsd_source_label_lookup(); a talkgroup is labelled by
 * dsd_tg_policy_lookup_group_label(). Alias rows in the order dsd_tg_policy_lookup_id() reads them. Returns 1 when an
 * exact row matched (its name may be empty). */
int dsd_tg_policy_lookup_label(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name,
                               size_t name_sz);
/** dsd_tg_policy_lookup_label() for a reception of @p scope (NULL: the current one) instead of the current one. */
int dsd_tg_policy_lookup_label_scoped(const dsd_state* state, const dsd_alias_scope* scope, uint32_t id, char* mode,
                                      size_t mode_sz, char* name, size_t name_sz);
/** The name of radio @p id's learned alias row of exactly @p scope (a valid scope): never a talkgroup or user row, an
 * imported row without a scope, a row learned with no scope or in another scope, or the radio list. For a sender heard
 * away from its own system, whose number a local list may give to another radio. Returns 1 only with a non-empty name;
 * otherwise 0 with @p name empty (NULL @p name is accepted). */
int dsd_tg_policy_lookup_learned_label(const dsd_state* state, const dsd_alias_scope* scope, uint32_t id, char* name,
                                       size_t name_sz);
/**
 * @brief Talkgroup label: the mode and name of the row that decides talkgroup @p tg (dsd_tg_policy_lookup_group():
 * a talkgroup exact row, else the narrowest range, else the most specific pattern).
 *
 * A learned alias row names a radio and never labels a talkgroup. Returns 1 only when the deciding row has a non-empty
 * name; otherwise 0 with both outputs empty (a deciding row without a name labels nothing, and no wider row lends it
 * one). NULL outputs are accepted.
 */
int dsd_tg_policy_lookup_group_label(const dsd_state* state, uint32_t tg, char* mode, size_t mode_sz, char* name,
                                     size_t name_sz);
int dsd_tg_policy_copy_snapshot(dsd_state* dst, const dsd_state* src);
int dsd_tg_policy_evaluate_group_call(const dsd_opts* opts, const dsd_state* state, uint32_t tg, uint32_t src,
                                      int encrypted, int data_call, dsd_tg_policy_decision* out);
/**
 * @brief dsd_tg_policy_evaluate_group_call() for a call whose talkgroup is not known and never will be: a played
 * recording that leaves it out (dsd_call_snapshot_played_target_left_out()).
 *
 * It is judged as a talkgroup no row lists: by the `*` pattern, every other talkgroup's row, alone, never by group 0's
 * row or a range or pattern that takes 0. An allow list with no `*` row refuses it, any Hold misses it, and @p src is
 * judged as in any group call. Returns 0, or -1 for a NULL @p out.
 */
int dsd_tg_policy_evaluate_unlisted_group_call(const dsd_opts* opts, const dsd_state* state, uint32_t src,
                                               int encrypted, int data_call, dsd_tg_policy_decision* out);
int dsd_tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                        int encrypted, int data_call, dsd_tg_policy_decision* out);
/**
 * @brief NXDN Type-C source fallback: a group call on @p tg that its calling radio's row can also rank or refuse when
 * @p tg matches no row.
 *
 * dsd_tg_policy_evaluate_group_call(), plus one thing: when @p tg matches no row and @p src (non-zero, not @p tg) has
 * an exact row of its own (never a range, a digit pattern or an alias), a B/DE row refuses tuning
 * (DSD_TG_POLICY_BLOCK_MODE) and any other row gives the call its priority and preemption. The radio's row never
 * admits the call under `-W`, matches the Hold or decides media, and the avoids, skips and lockouts are @p tg's alone:
 * the media gates judge the call by its talkgroup, so a call admitted by its radio would be followed and muted. A
 * group-list row does not say whether its number is a talkgroup or a radio, so a B row meant for talkgroup @p src
 * refuses the radio of that number here too.
 *
 * @return 0 evaluated, -1 for NULL @p out.
 */
int dsd_tg_policy_evaluate_group_source_fallback(const dsd_opts* opts, const dsd_state* state, uint32_t tg,
                                                 uint32_t src, int encrypted, int data_call,
                                                 dsd_tg_policy_decision* out);

/**
 * Blocks on a patched call's over-the-air supergroup (SG) that no member WG
 * overrides: a call skip, the encryption lockout (armed on the SG), a session
 * avoid or a mode B/DE row that knows the SG. Every member rides the SG's
 * traffic, so an allowed or held member must not readmit it. A mode B/DE that
 * only the `*` catch-all row gives the SG is not final: that row stands for
 * "every other talkgroup", as an allow-list miss does, so a listened member
 * admits the patch (dsd_tg_policy_ota_final_reasons() applies that rule). An
 * allow-list or Hold miss on the SG is not in the set either: a listed or held
 * member is how patch-aware following admits the patch.
 */
#define DSD_TG_POLICY_BLOCK_OTA_FINAL                                                                                  \
    ((uint32_t)DSD_TG_POLICY_BLOCK_CALL_SKIP | (uint32_t)DSD_TG_POLICY_BLOCK_ENC_LOCKOUT                               \
     | (uint32_t)DSD_TG_POLICY_BLOCK_SESSION_AVOID | (uint32_t)DSD_TG_POLICY_BLOCK_MODE)

/**
 * @brief The final reasons of a supergroup's own group decision.
 *
 * @p sg_decision is the SG's decision from dsd_tg_policy_evaluate_group_call()
 * (its `target_id` is the SG), as the caller may have adjusted it. Returns its
 * DSD_TG_POLICY_BLOCK_OTA_FINAL reasons, where DSD_TG_POLICY_BLOCK_MODE counts
 * only when the row deciding the SG knows it (an exact or range row, or a digit
 * pattern other than the `*` catch-all). 0 for NULL.
 */
uint32_t dsd_tg_policy_ota_final_reasons(const dsd_state* state, const dsd_tg_policy_decision* sg_decision);

/**
 * @brief Merge a patched call's final supergroup blocks into its member decision.
 *
 * P25 judges a patched call on a member WG (@p policy_target, the decision in
 * @p decision). When @p ota_target differs and its own group evaluation has
 * final reasons (dsd_tg_policy_ota_final_reasons()), those reasons are merged,
 * tuning is denied, and media is denied unless the only reason is the
 * encryption lockout, which never gated media. Nothing else from the supergroup
 * is merged.
 *
 * @return 1 when a block was merged; 0 when none applies, the targets match,
 *         @p ota_target is 0 or @p decision is NULL.
 */
int dsd_tg_policy_apply_ota_final_blocks(const dsd_opts* opts, const dsd_state* state, uint32_t ota_target,
                                         uint32_t policy_target, uint32_t src, dsd_tg_policy_decision* decision);
/**
 * @brief Evaluate a private grant while allowing entirely unlisted endpoints.
 *
 * Explicit source/destination policy entries and all non-allow-list gates still
 * apply. This is used by grant paths where group IDs and radio IDs are separate
 * namespaces, so an absent radio-ID entry is not itself a denial.
 */
int dsd_tg_policy_evaluate_private_grant(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                         int encrypted, int data_call, dsd_tg_policy_decision* out);
int dsd_tg_policy_append_exact(dsd_state* state, const dsd_tg_policy_entry* entry);
/** REPLACE_LEARNED_ONLY replaces a learned row only when its name or mode differs, so a repeat bumps no generation. */
int dsd_tg_policy_upsert_exact(dsd_state* state, const dsd_tg_policy_entry* entry, dsd_tg_policy_upsert_mode mode);

/** Outcome of dsd_tg_policy_learn_exact(). */
typedef enum {
    DSD_TG_POLICY_LEARN_FAILED = -1,   /**< invalid entry, or the row could not be stored */
    DSD_TG_POLICY_LEARN_UNCHANGED = 0, /**< the learned row already has this name and mode; nothing changed */
    DSD_TG_POLICY_LEARN_ADDED = 1,     /**< no exact row for the ID: the learned row was appended */
    DSD_TG_POLICY_LEARN_REPLACED = 2,  /**< the learned row's name or mode changed and was replaced */
    DSD_TG_POLICY_LEARN_KEPT = 3,      /**< an imported or user row holds the ID and wins; nothing changed */
} dsd_tg_policy_learn_result;

/**
 * @brief Learn an over-the-air alias (a DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS exact row) for an ID, in the entry's scope.
 *
 * The scope is `entry->scope`, or, when that is not valid, the current reception's (dsd_alias_scope_current()), so a
 * decoder that builds its entry with dsd_tg_policy_make_exact_entry() (the P25 Phase 1 LSD soft ID) learns in the
 * reception's scope; with no reception scope either the row is learned without one, as before scopes.
 * Compares before it writes: a talkgroup or user row for the ID, or an imported alias row (mode D without a scope),
 * is kept; the learned row of that scope is
 * replaced only when its normalised name or mode (D vs DE) changed, so a repeated alias leaves the table and its
 * generation alone while a renamed radio's new alias replaces the old one; another scope's learned row is never
 * touched, and a scope without one gets its own row (ADDED). Decoders learn through dsd_alias_learn_radio().
 */
dsd_tg_policy_learn_result dsd_tg_policy_learn_exact(dsd_state* state, const dsd_tg_policy_entry* entry);
/**
 * @brief Append one exact row to opts->group_in_file in the file's own schema, creating the file when missing.
 *
 * The file is the one that the list of that name was loaded from, whose "~" and "$NAME" were expanded then, or was
 * exported to, and so it is for a rewrite.
 *
 * A last line without a newline is ended first. @p metadata (free text, may be NULL) never lands in a column the
 * header models as tags: it goes one column further, past an empty tags field. A learned row with a valid scope gets
 * one more cell after the metadata, its `scope=` token (an empty metadata cell before it when @p metadata is empty),
 * which the importer reads back into the row's scope; a file the append creates names it in the header
 * (`id,mode,name,metadata,scope`).
 *
 * The append runs under the managed-file lock (<dsd-neo/core/managed_file.h>) and does not check the rows: it destroys
 * nothing. It makes a file that was never there, but not one that @p state's list was read from or written to and that
 * is gone: that would hold the learned names alone, and pass for the whole list at the next start. A name that is
 * refused so stays in the list that learned it and goes into no other: one learned on a scan row with a list of its own
 * is known there alone, until the program ends. A list read from a managed file shared with other programs
 * (<dsd-neo/core/managed_share.h>) is appended to only while that very file is at the path: one that was put there
 * since is another list. Once that was refused, the list is not rewritten by itself either, as after a refused
 * dsd_tg_policy_write_group_file(). When @p state's list has a baseline for the file
 * (dsd_tg_policy_write_group_file()), the row is folded into it in file order, so an edit made outside dsd-neo before
 * the append still shows at the next rewrite. A row appended to a file it creates starts a baseline. Nothing is read
 * beyond the header and the last byte.
 *
 * @return 0 written or nothing to write (NULL opts/entry, empty path), 1 not an exact row, @p state's list loaded
 *         incomplete (dsd_tg_policy_incomplete()) or a file that is not appended to; the first time that is
 *         DSD_TG_POLICY_WRITE_CHANGED (the file is gone, or a managed one is another by now) or
 *         DSD_TG_POLICY_WRITE_HELD (it cannot be opened, or the library is read-only), for the caller to say. -1 on I/O
 *         failure (including a failed final close).
 */
int dsd_tg_policy_append_group_file_row(const dsd_opts* opts, dsd_state* state, const dsd_tg_policy_entry* entry,
                                        const char* metadata);

/**
 * @brief Whether the group file text @p now is @p before with nothing but learned aliases appended to it.
 *
 * @p before has to be the beginning of @p now, whole and byte for byte, and every line after it one that
 * dsd_tg_policy_append_group_file_row() writes for an alias learned with a scope: an exact ID in mode `D` with nothing
 * else of its policy changed. An alias learned without a scope looks like a radio the user named, and is none here.
 *
 * @return 1 when @p now has such rows and no other change, else 0, also for equal texts and an empty @p before.
 */
int dsd_tg_policy_group_text_grew(const char* before, size_t before_len, const char* now, size_t now_len);

int dsd_tg_policy_should_preempt(const dsd_opts* opts, const dsd_state* state,
                                 const dsd_tg_policy_call_route* candidate_route,
                                 const dsd_tg_policy_decision* candidate, double now_mono_s);
int dsd_tg_policy_note_active_call(dsd_state* state, const dsd_tg_policy_call_route* route,
                                   const dsd_tg_policy_decision* decision, double now_mono_s);
int dsd_tg_policy_clear_active_call(dsd_state* state, int slot);
/**
 * @brief Record the call a protocol is holding, right before it asks dsd_tg_policy_should_preempt().
 *
 * @p start_mono_s is the time the protocol started following that call (a stable stamp, never "now" for a continuing
 * call), so dwell runs from the call rather than from now. A record that already matches @p route (target, channel --
 * the same channel number when both name one, else the same carrier --, slot, call class) keeps its cooldown and takes
 * the fresh priority and start; a missing or different one is replaced.
 * Never stamps a preemption cooldown: describing what is held is not a takeover. Slot -1 describes both slots.
 *
 * @return 0 recorded, 1 invalid arguments or an incomplete route.
 */
int dsd_tg_policy_describe_followed_call(dsd_state* state, const dsd_tg_policy_call_route* route,
                                         const dsd_tg_policy_decision* decision, double start_mono_s,
                                         double now_mono_s);
/**
 * @brief Commit an accepted takeover's cooldown once the preempting call was acquired.
 *
 * A protocol's release clears the displaced records before the preempting call is noted, so the takeover is committed
 * explicitly: this stamps the global cooldown and the records now held.
 *
 * @return 0 committed, 1 invalid state.
 */
int dsd_tg_policy_commit_preemption(dsd_state* state, double now_mono_s);

int dsd_tg_policy_reload_group_file(const dsd_opts* opts, dsd_state* state);

/**
 * @brief Drop every loaded talkgroup entry, leaving an empty policy.
 *
 * The counterpart to dsd_tg_policy_reload_group_file() for a frontend that lets
 * a running session deselect its group file: re-importing cannot express "no
 * list", so without this the previous one keeps naming and blocking talkgroups.
 * Generations advance as they do on a reload, so readers holding one re-read.
 *
 * @return 0 when the policy is empty afterwards (including when none was
 *         loaded), -1 on a null state or allocation failure.
 */
int dsd_tg_policy_clear(dsd_state* state);

/** Temporary exact-ID blocks owned by the effective policy context, never CSV rows.
 * Survive retunes/scan visits; a list reload/replacement or context destruction resets them.
 * Match group targets and private endpoints just like exact mode-B user lockouts.
 * add: 0 applied/already present, 1 invalid (NULL state or zero ID), -1 allocation failure
 * with the previous policy intact. Mutations advance the published policy generation. */
int dsd_tg_policy_session_avoid_add(dsd_state* state, uint32_t id);
int dsd_tg_policy_session_avoid_contains(const dsd_state* state, uint32_t id);
/** Count distinct avoided IDs in inclusive bounds; 0..UINT32_MAX counts the whole scope. */
size_t dsd_tg_policy_session_avoid_count(const dsd_state* state, uint32_t start, uint32_t end);
/** Count distinct avoided IDs a digit pattern (core/id_pattern.h) matches; 0 for a NULL or invalid pattern. */
size_t dsd_tg_policy_session_avoid_count_pattern(const dsd_state* state, const char* pattern);
/** Clear only temporary blocks in the current scope; NULL/empty is a no-op. */
void dsd_tg_policy_session_avoid_clear(dsd_state* state);

/** Maximum concurrent call skips and their monotonic lifetime limits, in seconds. */
#define DSD_TG_CALL_SKIP_MAX       8
#define DSD_TG_CALL_SKIP_QUIET_S   15.0
#define DSD_TG_CALL_SKIP_MAX_AGE_S 600.0

/**
 * @brief Arm or re-arm an exact-ID call skip without changing policy rows or generation.
 *
 * Fresh skips block group targets and private endpoints. Re-arming resets both clocks;
 * a full ledger evicts the entry with the oldest last-seen time. Fallback skips expire
 * from the press time and ignore touches. Retained policy contexts keep their skips.
 * Live mutations require the caller's decoder/watchdog synchronization guard.
 *
 * @return 0 applied, 1 invalid (NULL state or zero ID), -1 allocation failure.
 */
int dsd_tg_policy_call_skip_arm(dsd_state* state, uint32_t id, uint32_t src, int fallback, double now_mono_s);
/** Refresh a fresh non-fallback skip. Returns 1 refreshed, 0 otherwise; expired entries
 * are dropped and missing entries are never armed. Requires the same guard as arm. */
int dsd_tg_policy_call_skip_touch(dsd_state* state, uint32_t id, double now_mono_s);
/** Return whether an ID has a fresh skip, without mutating the store. */
int dsd_tg_policy_call_skip_active(const dsd_state* state, uint32_t id, double now_mono_s);
/** Return whether the ledger has no entries, without reading the clock or checking expiry. */
int dsd_tg_policy_call_skip_empty(const dsd_state* state);
/** Count fresh skips; safe on a frontend snapshot store, without changing its clocks. */
size_t dsd_tg_policy_call_skip_count(const dsd_state* state, double now_mono_s);
/** Clear call skips without changing rows or generation. NULL/empty is a no-op.
 * Live callers require the same guard as arm. */
void dsd_tg_policy_call_skip_clear(dsd_state* state);

/** Rows in table order (file order, then runtime appends). 0 without a policy context.
 * Works on live decoder state and frontend snapshot copies. */
size_t dsd_tg_policy_entry_count(const dsd_state* state);
/** Copy row @p index into @p out. Returns 1 when copied, 0 for NULL out or out of range (out zeroed). */
int dsd_tg_policy_entry_at(const dsd_state* state, size_t index, dsd_tg_policy_entry* out);
/** Live source context identity and table generation; both 0 without a context.
 * Every row mutation advances the generation. Equal pairs mean equal rows; snapshots report their source id. */
void dsd_tg_policy_table_version(const dsd_state* state, uint64_t* out_context_id, unsigned int* out_generation);
/**
 * @brief Whether an edit captured at (@p context, @p generation) still addresses the same rows.
 *
 * True when the context is the live one and nothing but learned over-the-air aliases and session avoids changed since
 * the capture (they move the generation for snapshots but never a row a frontend edits), or when nothing was loaded
 * at capture time (0, 0) and the live context was only created in place by such decoder writes. A reload, clear,
 * another store, or any edit of a talkgroup row makes it stale.
 */
int dsd_tg_policy_edit_version_valid(const dsd_state* state, uint64_t context, unsigned int generation);
/** Set the mode of the first talkgroup (non-alias) row with exactly these bounds, keeping its name, tags,
 * priority, preempt and source, and re-deriving audio/record/stream from mode. An exact id held only by a learned
 * alias takes that row over (empty name, source USER_LOCKOUT); a missing exact id is appended the same way; a
 * missing range is refused.
 * Creates the context when absent.
 * Returns 0 applied, 1 invalid (NULL state/mode, empty or over-long mode, reversed bounds,
 * missing range), -1 allocation failure. Edits by bounds (this, set_fields, remove_bounds) never address a pattern
 * row; edit one by index. */
int dsd_tg_policy_set_mode(dsd_state* state, uint32_t id_start, uint32_t id_end, const char* mode);
/** Same edit on the row at @p index (decoder thread only; indices remain stable while it holds state).
 * Returns 0 applied, 1 bad index or mode. */
int dsd_tg_policy_set_mode_at(dsd_state* state, size_t index, const char* mode);

typedef struct {
    int32_t policy_index; /**< -1 for a heard-only exact ID; otherwise the captured table row. */
    uint32_t id_start;    /**< 0 on a pattern row. */
    uint32_t id_end;
    uint8_t kind;                          /**< Captured row's dsd_tg_policy_row_kind (EXACT when heard-only). */
    char pattern[DSD_ID_PATTERN_TEXT_MAX]; /**< The captured pattern row's text; empty otherwise. */
} dsd_tg_policy_selection;

/** Apply an exact captured selection atomically. Each listed item names its row like a dsd_tg_policy_row_key (index,
 * kind, bounds or pattern; a range may start at 0); a heard-only item is one exact non-zero ID. A stale capture
 * (dsd_tg_policy_edit_version_valid()) or an invalid item returns 1; allocation failure returns -1, leaving policy
 * intact. A heard-only ID held only by a learned alias takes that row over. Ranges, priority and preemption are
 * retained. */
int dsd_tg_policy_set_listening_selection(dsd_state* state, uint64_t context, unsigned int generation,
                                          const dsd_tg_policy_selection* selection, size_t count, int listening);

enum {
    DSD_TG_POLICY_FIELD_LISTEN = 1U << 0,
    DSD_TG_POLICY_FIELD_PRIORITY = 1U << 1,
    DSD_TG_POLICY_FIELD_PREEMPT = 1U << 2,
    DSD_TG_POLICY_FIELD_NAME = 1U << 3,
    DSD_TG_POLICY_FIELD_TAGS = 1U << 4,
    DSD_TG_POLICY_FIELD_RECORD = 1U << 5
};

/** Edit the first talkgroup (non-alias) row with these bounds, or append an exact/range row (default A).
 * Selected values come from entry.mode (A/B), priority (0..100), preempt (0/1), name, tags and record (0/1).
 * Unselected metadata is preserved; changing mode derives media flags. Record is applied after a mode change in the
 * same edit, and a row that blocks or plays no audio keeps record off whatever was asked (issue #708).
 * Learned alias rows (source RUNTIME_ALIAS or mode D) are never edited as such: an exact ID held only by one
 * takes it over as a fresh talkgroup row, as dsd_tg_policy_set_mode() does.
 * Returns 0 applied, 1 invalid fields/bounds, -1 allocation failure. */
int dsd_tg_policy_set_fields(dsd_state* state, uint32_t id_start, uint32_t id_end, const dsd_tg_policy_entry* values,
                             uint32_t mask);
/** Remove the first talkgroup (non-alias) row with these bounds. Returns 0 removed, 1 missing/invalid (an ID held
 * only by a learned alias has nothing to remove).
 * Remaining rows keep their order; a successful edit advances the table generation. */
int dsd_tg_policy_remove_bounds(dsd_state* state, uint32_t id_start, uint32_t id_end);

/**
 * A row token: the row a frontend listed, named by its table index and its key. A duplicate row is a row of its own,
 * and a pattern row is addressed by its text (canonicalised before the compare), never by its 0/0 bounds.
 * table_index -1 is a bounds-only edit of an exact or range row (the first talkgroup row with these bounds, as
 * dsd_tg_policy_set_fields() and dsd_tg_policy_remove_bounds() address it); a pattern row always needs its index.
 */
typedef struct {
    int32_t table_index; /**< Captured table row, or -1 for a bounds-only edit. */
    uint8_t kind;        /**< dsd_tg_policy_row_kind */
    uint32_t id_start;   /**< 0 on a pattern row. */
    uint32_t id_end;
    char pattern[DSD_ID_PATTERN_TEXT_MAX]; /**< Pattern rows only; empty otherwise. */
} dsd_tg_policy_row_key;

/**
 * @brief dsd_tg_policy_set_fields() on the row a token names, captured at (@p context, @p generation).
 *
 * Refused when the capture is stale (dsd_tg_policy_edit_version_valid()), or when the row at the token's index no
 * longer has that kind and key or is a learned alias. A bounds-only token (index -1) edits as
 * dsd_tg_policy_set_fields() does, after the same version check.
 *
 * @return 0 applied, 1 stale or invalid (nothing changed), -1 allocation failure.
 */
int dsd_tg_policy_set_fields_key(dsd_state* state, uint64_t context, unsigned int generation,
                                 const dsd_tg_policy_row_key* key, const dsd_tg_policy_entry* values, uint32_t mask);
/**
 * @brief Remove the row a token names, captured at (@p context, @p generation); the same checks as
 *        dsd_tg_policy_set_fields_key(). A bounds-only token removes as dsd_tg_policy_remove_bounds() does.
 *
 * @return 0 removed, 1 stale or invalid (nothing changed), -1 allocation failure.
 */
int dsd_tg_policy_remove_key(dsd_state* state, uint64_t context, unsigned int generation,
                             const dsd_tg_policy_row_key* key);
/** Atomically rewrite opts->group_in_file from the effective table using a sibling temporary file.
 * Keeps an extended policy header, or promotes for priority, preempt or media overrides. Otherwise uses
 * id,mode,name,tags when any row has tags, or id,mode,name. Ranges are written as start-end, patterns as their
 * canonical text. Unmodelled free-text columns (e.g. alias metadata)
 * are not preserved. A scoped learned alias row keeps its scope as a `scope=` cell after the modelled columns (the
 * header then ends in `scope`); a learned row without a scope is written as a plain row, as before.
 *
 * External-edit guard: the list keeps a baseline, the rows hash of the file it was last read from or written to (every
 * load of the file, this write, an export, and each appended alias row keep it current). Before replacing a file the
 * baseline describes, the write reads the file with the importer and compares: when the rows differ, someone changed
 * the file outside dsd-neo (an editor, or a frontend's replacement whose reload has not run yet), and nothing is
 * written. A destination with no baseline (a new export path, a file never read) is written as before, and becomes the
 * baseline. The temporary file is staged first; the check and the replace run under the managed-file lock.
 * Limits: an outside save landing between the check and the replace (milliseconds) is still lost, and an outside edit
 * of only unmodelled columns or malformed rows is not seen (the rewrite drops those anyway).
 *
 *
 * A managed file shared with other programs (<dsd-neo/core/managed_share.h>) is written only when no other one uses it,
 * and only over the very file the list was read from or last wrote. When another program holds the lock, the write is
 * owed: dsd_tg_policy_save_owed() makes it up. After any other refusal the list is not written again by itself, since a
 * change the user was told stays in this session would become permanent with the next one; a reload ends that, and so
 * does an export.
 *
 * Returns 0 written or nothing to write (NULL opts, empty path), else a DSD_TG_POLICY_WRITE_* with the old file intact. */
int dsd_tg_policy_write_group_file(const dsd_opts* opts, dsd_state* state);

/** Why a group list was not written. */
enum {
    DSD_TG_POLICY_WRITE_FAILED = -1,    /**< I/O failure */
    DSD_TG_POLICY_WRITE_INCOMPLETE = 1, /**< the list was loaded incomplete (dsd_tg_policy_incomplete()) */
    DSD_TG_POLICY_WRITE_CHANGED = 2,    /**< the file changed on disk since dsd-neo last read or wrote it */
    DSD_TG_POLICY_WRITE_OWED = 3,       /**< another program holds the lock; dsd_tg_policy_save_owed() tries again */
    DSD_TG_POLICY_WRITE_REFUSED = 4,    /**< not now, as dsd_managed_refusal() says: another program uses it */
    DSD_TG_POLICY_WRITE_HELD = 5,       /**< refused before; reload the list or export it */
    DSD_TG_POLICY_WRITE_NOT_CHOSEN = 6, /**< an export's path does not hold what it did when it was chosen */
};

/** Write the session's list, in force or held aside while a row's or a target's own is, to the path of its baseline, if
 * it owes that: one try, and once the decoder has stopped up to a second. 0 written or nothing owed; else as
 * dsd_tg_policy_write_group_file(), owed still for DSD_TG_POLICY_WRITE_OWED alone. */
int dsd_tg_policy_save_owed(dsd_state* state);

/** The file dsd_tg_policy_save_owed() has to write, until the list changes; NULL when nothing is owed. */
const char* dsd_tg_policy_owed_path(dsd_state* state);

/** Write the effective table to @p path, which the user chose, as dsd_tg_policy_write_group_file() writes the list's own
 * file, and make it the list's file. A managed @p path is written over only as it was when it was chosen
 * (dsd_managed_choose()), and is on the lease only once it was written. A write the list owes its own file goes first,
 * and @p own receives what came of it, as dsd_tg_policy_save_owed(); while that is refused as busy, so is this. */
int dsd_tg_policy_export_group_file(const char* path, dsd_state* state, int* own);

/**
 * Decoder-thread owned, reference-counted policy context. References preserve row-local
 * aliases and lockouts across scan visits. Frontend snapshots still deep-copy their
 * effective context. Ownership protocol: every dsd_tg_policy_retain()/dsd_tg_policy_load()/
 * dsd_tg_policy_load_group_file() result is one reference the caller must eventually
 * dsd_tg_policy_release(); the state's own extension slot holds its own reference, so
 * installing a store never transfers the caller's.
 * Stores observable by a running P25 watchdog may only be replaced or edited (every
 * replacement or edit: reload_group_file, adopt_group_file, clear, install, restore, the
 * table editors, the session-avoid and call-skip ledgers) with the P25 SM tick guard held
 * by the caller: release-time audio flushes read
 * policy under that guard. These functions are non-acquiring. Detached construction
 * (dsd_tg_policy_load, dsd_tg_policy_load_group_file, snapshot copies) and
 * pre-start/post-stop lifecycle work are exceptions.
 */
typedef struct dsd_tg_policy_store dsd_tg_policy_store;
/** Take one reference on the state's effective context. NULL (no context) represents an
 * empty policy and needs no release. */
dsd_tg_policy_store* dsd_tg_policy_retain(const dsd_state* state);
/** Drop one reference; the context is freed with the last one. NULL is ignored. */
void dsd_tg_policy_release(dsd_tg_policy_store* store);
/**
 * Make @p store the state's effective context without allocating: the state takes its own
 * reference (the caller keeps and still owns theirs), the previously installed context is
 * released, and the installed store's active-call bookkeeping restarts. NULL installs an
 * empty policy. Reinstalling the current context only restarts the bookkeeping.
 */
void dsd_tg_policy_install(dsd_state* state, dsd_tg_policy_store* store);
/**
 * Restore a retained context after a temporary suspension, preserving active calls and
 * preemption cooldowns. Reference ownership is the same as dsd_tg_policy_install().
 * Use install instead for a target transition that must restart call bookkeeping.
 */
void dsd_tg_policy_restore(dsd_state* state, dsd_tg_policy_store* store);

/** What one read of a group list file found. A load fills it in every case, failures included. */
typedef struct {
    unsigned int accepted; /**< data rows loaded, in file order */
    unsigned int skipped;  /**< malformed data rows, each logged and left out (blank lines are not rows) */
    unsigned int failed;   /**< data rows read but not stored for want of memory */
    uint8_t not_found;     /**< the file could not be opened because it does not exist */
    uint8_t unreadable;    /**< the file exists but could not be opened, or a read failed part way through */
} dsd_tg_policy_load_report;

/**
 * Whether a load left rows of the file out of its table for a reason other than a malformed row the user can see in
 * the log: a row not stored for want of memory, a read that stopped part way, or data rows none of which loaded
 * (a file in another format, such as an Excel CSV with ';' separators). A header-only or empty file is complete.
 * A store loaded incomplete is still used for decoding, but nothing writes it back to its file
 * (dsd_tg_policy_incomplete()). NULL is complete.
 */
int dsd_tg_policy_load_report_incomplete(const dsd_tg_policy_load_report* report);
/**
 * Whether the state's effective list was loaded incomplete (dsd_tg_policy_load_report_incomplete()). Such a list
 * cannot stand for its file: dsd_tg_policy_write_group_file() refuses to rewrite it, and learned aliases are not
 * appended, until a complete load of the file replaces it.
 */
int dsd_tg_policy_incomplete(const dsd_state* state);

/**
 * Load a standalone policy from a group file, with csvGroupImportPath() semantics (rows the
 * importer cannot store are skipped with a warning, and an incomplete load is logged and marked
 * as such). On success `*out` is overwritten with a
 * new reference, so release any reference it held first. On failure `*out` is untouched.
 * Returns 0 on success, -1 otherwise.
 */
int dsd_tg_policy_load(const char* path, dsd_tg_policy_store** out);
/**
 * dsd_tg_policy_load() reporting what it read in @p report (may be NULL), and logging nothing about an incomplete load:
 * the caller decides what to keep. Returns -1 when the file could not be opened or read to the end (report's
 * not_found/unreadable), 0 otherwise, with the store marked incomplete when the report says so.
 */
int dsd_tg_policy_load_counted(const char* path, dsd_tg_policy_store** out, dsd_tg_policy_load_report* report);
/**
 * dsd_tg_policy_reload_group_file() in two steps, for a caller that must know the file loads before it changes
 * anything. The load reads and checks @p path as a reload does and touches no state: on success `*out` is overwritten
 * with a new reference to a detached store (0); a file that cannot be opened or read, a row that cannot be stored, or
 * an incomplete load (dsd_tg_policy_load_report_incomplete()) leaves it untouched (-1). @p report (may be NULL) says
 * what the read found either way. A complete file with no data rows loads as an empty list; refusing that is the
 * caller's call. The adopt then makes that store the
 * state's policy as a reload does: its generations advance past the current context's and the calls being followed
 * carry over. The state takes its own reference, the caller keeps and releases theirs; a store is adopted once, never
 * one already installed. Adopting cannot fail; NULL arguments do nothing. Same guard rule as a reload.
 */
int dsd_tg_policy_load_group_file(const char* path, dsd_tg_policy_store** out, dsd_tg_policy_load_report* report);
void dsd_tg_policy_adopt_group_file(dsd_state* state, dsd_tg_policy_store* loaded);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_TALKGROUP_POLICY_H_H */
