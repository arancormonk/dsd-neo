// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#ifndef DSD_NEO_SRC_CORE_UTIL_TALKGROUP_POLICY_INTERNAL_H_
#define DSD_NEO_SRC_CORE_UTIL_TALKGROUP_POLICY_INTERNAL_H_

#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <stddef.h>
#include <stdint.h>

/* Standalone CSV imports need only a policy store, not a decoder state. The created
 * reference is released with dsd_tg_policy_release(). Append has the public exact/range
 * insertion return convention: 0 stored, 1 invalid, -1 allocation failure. */
dsd_tg_policy_store* dsd_tg_policy_store_create(void);
int dsd_tg_policy_store_append(dsd_tg_policy_store* store, const dsd_tg_policy_entry* entry);
/* Mark a list loaded incomplete (dsd_tg_policy_load_report_incomplete()): a detached store, or the state's effective
 * one, created empty when the load stored no row at all. The mark lasts as long as the store; only a complete load
 * replaces it. The state form returns -1 when no store could be created to carry the mark, else 0. */
void dsd_tg_policy_store_mark_incomplete(dsd_tg_policy_store* store);
int dsd_tg_policy_mark_incomplete(dsd_state* state);

/* A group file's rows hash: 64-bit FNV-1a over the rows the importer accepts from it, in file order, each in the
 * canonical form a store keeps it (kind, bounds or pattern, mode, name, tags, priority, preempt, media). Line endings,
 * unmodelled columns and malformed rows do not enter it. A list's baseline is that hash for the file it was last read
 * from or written to, so a rewrite can tell whether the file still holds what dsd-neo last saw there. */
/* 64-bit FNV-1a: offset basis and prime (the core's non-cryptographic change hashes; nothing secret). */
#define DSD_FNV1A64_OFFSET_BASIS     0xcbf29ce484222325ULL
#define DSD_FNV1A64_PRIME            0x100000001b3ULL
#define DSD_TG_POLICY_ROWS_HASH_INIT DSD_FNV1A64_OFFSET_BASIS
/* Fold one row into @p hash as a store would keep it: 0 folded, 1 a row a store refuses (nothing folded). */
int dsd_tg_policy_rows_hash_fold(uint64_t* hash, const dsd_tg_policy_entry* entry);
/* Record that @p file held the rows @p rows_hash describes: on a detached store, or on the state's store (created when
 * missing; -1 when it cannot be). @p there is 0 when no file was there yet: an append makes one then, and never again in
 * the place of one that was there. That stays known of a path, also when a later look finds nothing. @p named is
 * what the user calls the file, with its "~" and "$NAME", or NULL to leave that: who appends to or writes the list of
 * that name does it to @p file. */
void dsd_tg_policy_store_set_baseline(dsd_tg_policy_store* store, const char* named, const char* file,
                                      uint64_t rows_hash, int there);
int dsd_tg_policy_set_baseline(dsd_state* state, const char* named, const char* file, uint64_t rows_hash, int there);
/* The baseline's file is a managed one shared with other programs (<dsd-neo/core/managed_share.h>), and @p file is which
 * file was read, zero-filled for none: from then on only that file, or the one a rewrite puts in its place, is appended
 * to or rewritten for this list. On the session's thread. */
void dsd_tg_policy_store_guard_file(dsd_tg_policy_store* store, const dsd_file_object_t* file);
void dsd_tg_policy_guard_file(dsd_state* state, const dsd_file_object_t* file);

/* The importer's side (dsd_import.c). A group file's first line as the importer reads it, parsed once for the
 * lines below it. */
typedef struct {
    int policy_active;
    unsigned int prefix_len;
    int invalid_order;
    int basic_tags;
} dsd_tg_policy_group_header;

void dsd_tg_policy_group_header_parse(const char* header_line, dsd_tg_policy_group_header* out);
/* Fold into @p hash the row the importer would store from data line @p line (trimmed in place; no row warning) under
 * @p header. Returns 1 folded, 0 the importer would skip the line. */
int dsd_tg_policy_rows_hash_line(uint64_t* hash, const dsd_tg_policy_group_header* header, char* line);
/* Set @p hash to the rows hash of the file at @p path, its rows read as a load reads them, without storing one. Nothing
 * is expanded, and no lease is asked for. Returns 0 read to the end, -1 not (@p report, which may be NULL, says why:
 * not_found or unreadable). */
int dsd_tg_policy_rows_hash_file(const char* path, uint64_t* hash, dsd_tg_policy_load_report* report);

/* A learned alias row's scope in the group file (docs/csv-formats.md): one cell `scope=<kind>:<a>:<b>`, kind `p25`,
 * `dmr`, `nxdn`, `tetra` or `p25nac` and a, b in hexadecimal (<dsd-neo/core/alias_learn.h> gives a and b per kind),
 * after every column the header models. */
#define DSD_TG_POLICY_SCOPE_PREFIX   "scope="
#define DSD_TG_POLICY_SCOPE_TEXT_MAX 32
/* Write @p scope's cell into @p out: 1 written, 0 for an invalid scope or a buffer too small (@p out emptied). */
int dsd_tg_policy_scope_format(const dsd_alias_scope* scope, char* out, size_t out_sz);
/* Read a trimmed cell: 1 a scope cell (@p out set, valid), 0 not one (no `scope=` prefix), -1 a malformed one (an
 * unknown kind, a field that is not 1 to 8 hex digits). @p out is zeroed unless 0 is returned. */
int dsd_tg_policy_scope_parse(const char* cell, dsd_alias_scope* out);

/* Merge a supergroup's final reasons @p final (dsd_tg_policy_ota_final_reasons()) into a member's decision, as
 * dsd_tg_policy_apply_ota_final_blocks() does: tuning is denied, and media too unless the encryption lockout is the only
 * reason. Nothing for NULL or no reason. */
void dsd_tg_policy_merge_ota_final(dsd_tg_policy_decision* decision, uint32_t final);

/* Mode rules shared by the group list and the radio list's policy columns. Mode `B` or `DE` blocks: no tuning and
 * every medium off. */
int dsd_tg_policy_mode_blocks(const char* mode);
/* Make media flags consistent with the mode: each flag 0/1, a blocking mode forces all three off, and audio off forces
 * record and stream off. Does nothing when a flag pointer is NULL. */
void dsd_tg_policy_media_normalize(const char* mode, uint8_t* audio, uint8_t* record, uint8_t* stream);

#endif
