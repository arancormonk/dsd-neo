// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Sparse per-row keyring copy plus the scan key swap state machine.
 *
 * A `dsd_key_set` is a sparse copy of the live keyring (`rkey_array` /
 * `rkey_array_loaded`) with the `keyloader` flag and the scalar key block it
 * was captured with. File-backed row sets carry a zeroed scalar block so
 * installing them clears stale direct scalars; embedded direct-key sets carry
 * their parsed `-b`/`-H` equivalents. The lazily captured baseline carries the
 * live scalars so leaving a keyed row restores them.
 *
 * Only core headers plus `runtime/log.h`; engine and app_control call down
 * into it, so no hook table.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_KEY_SET_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_KEY_SET_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h> // IWYU pragma: keep -- inline ownership cleanup uses secure-zero macros.
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t index;
    uint64_t value;
    uint8_t loaded;
} dsd_key_set_entry;

/** TETRA air-interface keys a session can hold, of both kinds together. */
enum { DSD_TETRA_AIR_KEY_SLOTS = 16 };

/** What a TETRA air-interface key is (dsd_tetra_air_key::kind). */
enum {
    DSD_TETRA_AIR_KEY_CK = 0,           /**< An 80-bit cipher key (SCK or CCK) of a whole network. */
    DSD_TETRA_AIR_KEY_TEA1_REDUCED = 1, /**< TEA1's 32-bit key register (the reduced ECK) of one channel. */
};

/**
 * An operator TEA1/TEA2/TEA3 air-interface key (`--tetra-key`): an 80-bit cipher key of one network
 * (`mcc,mnc,key[,teaN]`), or a TEA1 reduced key of one channel (`mcc,mnc,key,la=,cc=,carrier=`). TB5 binds the ECK, and
 * so TEA1's register, to the carrier number, location area and colour code (EN 300 392-7 clause 6.3.2.2), so a reduced
 * key belongs to that channel only.
 */
typedef struct {
    uint8_t loaded;
    uint8_t kind;     /**< DSD_TETRA_AIR_KEY_* */
    uint8_t alg;      /**< The algorithm the key names: 0 none (network signalling decides), 1..3 TEA1..TEA3. */
    uint8_t cc;       /**< Reduced key: the 6-bit colour code of its channel. */
    uint16_t mcc;     /**< 10-bit Mobile Country Code */
    uint16_t mnc;     /**< 14-bit Mobile Network Code */
    uint16_t la;      /**< Reduced key: the 14-bit location area of its channel. */
    uint16_t carrier; /**< Reduced key: the 12-bit carrier number of its channel. */
    uint8_t key[10];  /**< The 80-bit key; a reduced key's register big-endian in key[0..3], the rest zero. */
} dsd_tetra_air_key;

/**
 * The scalar key slots that per-call activation and the keyloader-gated resets
 * write beside the keyring. Mirrors the `dsd_state` field types exactly so the
 * block moves with one copy.
 */
typedef struct {
    unsigned long long K;
    unsigned long long K1;
    unsigned long long K2;
    unsigned long long K3;
    unsigned long long K4;
    unsigned long long R;
    unsigned long long RR;
    uint8_t scalar_key_present[2];
    uint8_t basic_key_present;
    unsigned long long H;
    uint8_t hytera_key_segments;
    unsigned long long A1[2];
    unsigned long long A2[2];
    unsigned long long A3[2];
    unsigned long long A4[2];
    int aes_key_loaded[2];
    uint8_t aes_key_segments[2];
    uint8_t aes_key[32];
    dsd_tetra_air_key tetra_air_keys[DSD_TETRA_AIR_KEY_SLOTS];
} dsd_key_scalars;

typedef struct {
    dsd_key_set_entry* entries; /* heap, NULL when empty */
    size_t count;
    uint8_t present; /* a key source was supplied on this row/target */
    int keyloader;   /* state->keyloader to install with the entries */
    /* Captured for the baseline or parsed directly; zeroed for file-backed sets. */
    dsd_key_scalars scalars;
    /** Optional opaque identity of the installed collection, never key material. */
    char profile_ref[64];
} dsd_key_set;

/**
 * Release a set's entries and zero the struct. Inline so translation units
 * that compile `dsd_state_trunk_lcn.c` directly (several tests) can free
 * without linking `key_set.c`. Wipes entry contents before free.
 */
static inline void
dsd_key_set_free(dsd_key_set* ks) {
    if (ks == NULL) {
        return;
    }
    if (ks->entries != NULL) {
        DSD_SECURE_ZERO(ks->entries, ks->count * sizeof(*ks->entries));
        free(ks->entries);
    }
    DSD_SECURE_ZERO(ks, sizeof(*ks));
}

typedef enum {
    DSD_KEY_DIRECT_OK = 0,
    DSD_KEY_DIRECT_INVALID_ARGUMENT = -1,
    DSD_KEY_DIRECT_INVALID_DEC = -2,
    DSD_KEY_DIRECT_INVALID_HEX = -3,
} dsd_key_direct_result;

/** Frontend-neutral direct key types; app_control translates its wire enum. */
typedef enum {
    DSD_KEY_TYPE_BASIC = 0,
    DSD_KEY_TYPE_HEX = 1,
    DSD_KEY_TYPE_RC4 = 2,
    DSD_KEY_TYPE_SCRAMBLER = 3,
    DSD_KEY_TYPE_M17_SCRAMBLER = 4,
    DSD_KEY_TYPE_M17_AES = 5,
    /** "mcc,mnc,key[,tea1|tea2|tea3]": decimal MCC (0-1023) and MNC (0-16383), 20 hex digits; or a TEA1 reduced key,
        "mcc,mnc,key,la=N,cc=N,carrier=N": 8 hex digits, then LA 0-16383, CC 0-63 and carrier 0-4095. */
    DSD_KEY_TYPE_TETRA_AIR = 6,
} dsd_key_type;

typedef enum { DSD_KEY_APPLY_OVERLAY, DSD_KEY_APPLY_REPLACE } dsd_key_apply_mode;

/** Prepare a typed direct source without mutating decoder state. Failure leaves
 * out untouched. M17 accepts 2/4/6 hex-digit seeds and 32/48/64-digit AES keys. */
dsd_key_direct_result dsd_key_set_load_typed(dsd_key_set* out, dsd_key_type type, const char* text);

/** Parse before mutating. Overlay preserves the keyring and unrelated scalars;
 * hex replaces the Hytera/AES block, RC4 writes R/RR, scrambler writes R only.
 * Replace clears the keyring and scalar block first. Errors contain no text.
 * Call dsd_key_apply_mute_policy after success at either entry point. */
dsd_key_direct_result dsd_key_apply_direct(dsd_state* state, dsd_key_type key_type, const char* text,
                                           dsd_key_apply_mode mode);
/** Any supplied value arms decryption; encrypted-lockout decides audibility. The DMR encrypted-audio mute is left
 * as the user set it: a call the key decrypts plays by the vocoder's verdict, one it cannot stays muted. Undecodable
 * P25 audio is muted. */
void dsd_key_apply_mute_policy(dsd_opts* opts, dsd_state* state);
/** 0 = normal identifiers, 1 = force privacy, 2 = force RC4. */
dsd_key_direct_result dsd_key_apply_force(dsd_state* state, int mode);

/**
 * Capture the live keyring plus scalar block into @p out (frees prior).
 * Returns 0 on success, -1 on a bad argument or allocation failure; on
 * failure @p out is left empty.
 */
int dsd_key_set_capture(dsd_key_set* out, const dsd_state* state);

/**
 * Install @p ks onto the live state: zero both keyring arrays, write entries,
 * set `keyloader`, then write the scalar block. The zeroing lives here rather
 * than relying on the keyloader-gated resets, which is what makes trunk-scan
 * switches safe outside `noCarrier`.
 */
void dsd_key_set_install(dsd_state* state, const dsd_key_set* ks);

/**
 * Deep copy @p src into @p dst (frees prior @p dst entries). Returns 0 on
 * success, -1 on a bad argument or allocation failure; on failure @p dst is
 * left as it was.
 */
int dsd_key_set_copy(dsd_key_set* dst, const dsd_key_set* src);

/** Non-zero when two sets hold the same metadata, scalar block, and entries. */
int dsd_key_set_equal(const dsd_key_set* a, const dsd_key_set* b);

/**
 * Set the session's Hytera OTA Encrypt key (`--dmr-hytera-ota-key`) to the 16 octets @p key, or clear it when @p key
 * is NULL (the old octets wiped either way). The only writer of `dsd_state::dmr_hytera_ota_key` and its presence flag:
 * key sets (capture, install, copy, equality), scan rows, global replacement and an empty set never touch them. An
 * all-zero key is a key.
 */
void dsd_key_set_dmr_ota(dsd_state* state, const uint8_t key[16]);

/**
 * Load hex then dec key files into @p out via a throwaway state. Either path
 * may be NULL/empty. Sets `present = 1`, `keyloader = 1`. Returns 0 on
 * success, -1 on any importer failure with @p out untouched.
 */
int dsd_key_set_load_csv(dsd_key_set* out, const char* hex_path, const char* dec_path, int show_keys);

/**
 * dsd_key_set_load_csv() that names the file it stopped at: on -1, `*failed_path` (when @p failed_path is non-NULL) is
 * @p hex_path or @p dec_path, whichever could not be read or was refused, or NULL when neither was (an allocation
 * failed). A caller given both files names the right one in its own error.
 */
int dsd_key_set_load_csv_naming(dsd_key_set* out, const char* hex_path, const char* dec_path, int show_keys,
                                const char** failed_path);

/**
 * dsd_key_set_load_csv() for a channel map's validation or preview (issue #1037): the same files load and the same are
 * refused (a file with data rows none of which loads), but nothing is printed per row and no summary; a refused or
 * unreadable file is still reported.
 */
int dsd_key_set_load_csv_preview(dsd_key_set* out, const char* hex_path, const char* dec_path);

/**
 * Parse direct `-H`/`-b` equivalents into a scalar-only set. Either value may
 * be NULL or ASCII-whitespace-only, but at least one must be present. Hex input
 * accepts an optional leading `0x`, ignores embedded ASCII whitespace, and
 * requires exactly 10, 32, or 64 digits. Decimal input is an unsigned value in
 * `[0, 255]`. Both inputs may be supplied together.
 *
 * On success the set has `present = 1` and `keyloader = 0`. On failure @p out
 * is untouched and the result identifies the invalid field without exposing
 * its value to callers' diagnostics.
 */
dsd_key_direct_result dsd_key_set_load_direct(dsd_key_set* out, const char* single_hex, const char* single_dec);

/**
 * Prepared key transition: owns every allocation the commit needs, so the commit itself
 * cannot fail. Zero-initialize before the first prepare. Lifecycle:
 *  - dsd_scan_key_change_prepare() fills it (or, on failure, leaves it empty: no partial
 *    ownership, `prepared` clear);
 *  - dsd_scan_key_change_commit() consumes it, moving the sets into the state's scan
 *    swap and clearing the object, so a commit followed by a clear is safe and a change
 *    can be re-prepared in place;
 *  - dsd_scan_key_change_clear() discards a prepared-but-uncommitted change (rollback).
 * Every path wipes the key material. The baseline is captured at prepare time; it is
 * the caller's job to re-prepare when the keyring may have changed in between (the
 * conventional scanner restages on a lockout key-epoch change for that reason).
 */
typedef struct {
    dsd_key_set baseline;
    dsd_key_set active;
    int capture_baseline;
    int keyed;
    int changed;
    int prepared;
} dsd_scan_key_change;

/** Release everything the change owns and zero it. Safe on an empty or NULL change. */
void dsd_scan_key_change_clear(dsd_scan_key_change* change);
/**
 * Prepare without changing live keys. A NULL row, or one with `present == 0`, means the
 * commit restores the globals. Any prior content of @p change is released first. Returns
 * 0 on success, -1 on a bad argument or allocation failure with @p change left empty.
 */
int dsd_scan_key_change_prepare(const dsd_state* state, const dsd_key_set* row, dsd_scan_key_change* change);
/**
 * Install the prepared transition without allocating and consume @p change. Returns
 * nonzero when the effective key identity changed. A change that was never prepared, or
 * whose prepare failed, is a no-op that returns 0.
 */
int dsd_scan_key_change_commit(dsd_state* state, dsd_scan_key_change* change);

/**
 * Enter the scan swap: capture the baseline from live state when no set is
 * active, copy @p row_set into the active slot, install it. Returns 1 when
 * the installed set identity changed, 0 when it was already installed or the
 * swap could not be made (allocation failure leaves the live keyring as it
 * was, so a later leave never installs an empty baseline).
 */
int dsd_scan_keys_enter(dsd_state* state, const dsd_key_set* row_set);

/** Leave the scan swap: reinstall the baseline, free baseline and active. */
void dsd_scan_keys_leave(dsd_state* state);

/** Install the baseline without dropping it; runtime key commands edit globals. */
void dsd_scan_keys_suspend(dsd_state* state);

/** Re-capture the baseline from live state, reinstall the active set. */
void dsd_scan_keys_resume(dsd_state* state);

/**
 * Import a `-k` (@p hex 0) or `-K` (@p hex 1) key file over the global keys, as one change. The file is read into a
 * copy of the global keyring: the parked baseline's entries while a keyed `-Y` row or trunk-scan target is active,
 * else the live keyring. Rows the file does not name keep their entries, explicit-zero presence flags included. Only
 * a successful import is committed: into the baseline's entries while parked (the row's effective keys, and any
 * activation since it was entered, stay installed), else into the live keyring; either way the global keyring is
 * armed (keyloader 1). A missing, unreadable or refused file (one with rows none of which loads) changes nothing and
 * reinstalls no set. No line is printed per key: a committed import prints one summary (the key-set loads' "Loaded N of M
 * entries"), a failed one none; a refused row is named either way. Returns 0, or -1.
 */
int dsd_scan_keys_import_csv(dsd_state* state, const char* path, int hex);

/** Validate into erased temporary storage, then overlay a direct key onto globals.
 * With an active scan row, only the baseline scalars/keyloader change; effective
 * keys and signalled call identifiers stay untouched. Without a row this uses
 * dsd_key_apply_direct in overlay mode. No allocation or live key swap. */
dsd_key_direct_result dsd_scan_keys_apply_direct(dsd_state* state, dsd_key_type type, const char* text);

/**
 * `-Y` helper: look up the row's set; present sets enter, absent sets leave.
 * Bumps the encrypted-lockout key epoch when the installed set changed
 * (global ledger under `-Y`; trunk scan never bumps). Returns the bump flag.
 */
int dsd_scan_row_keys_apply(dsd_state* state, int row);

/**
 * Warn once that a channel map's per-row keys are stored but will never be
 * applied, because row keys ride the `-Y` scanner only. No-op when the map
 * carries no row keys or @p scanner_mode is on.
 */
void dsd_scan_row_keys_warn_if_unused(const dsd_state* state, int scanner_mode);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_KEY_SET_H_H */
