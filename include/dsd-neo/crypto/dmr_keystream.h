// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief DMR privacy/keystream helper entrypoints.
 *
 * Declares optional key/keystream generation helpers used by CLI/UI controls.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_DMR_KEYSTREAM_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_DMR_KEYSTREAM_H_H

#include <stddef.h>
#include <stdint.h>

#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Results of a checked vendor key loader (`*_key_load_checked()`). */
enum {
    DSD_KEY_LOAD_OK = 0,         /**< parsed, built and loaded; the load notice printed */
    DSD_KEY_LOAD_INVALID = -1,   /**< refused by the key's grammar (vendor_key_grammar.h) */
    DSD_KEY_LOAD_NO_MEMORY = -2, /**< valid, but its storage could not be allocated (Retevis AP only) */
};

/*
 * Checked vendor key loaders. Each validates @p input against its key's grammar (vendor_key_grammar.h), builds every
 * derived value in locals, writes the decoder (and, for TYT AP/EP, the crypto module's process-wide storage) only
 * after that succeeded, and prints its load notice (redacted unless @p show_keys) only after the write. Any other
 * result writes nothing and prints nothing: the caller reports it. On success:
 *   - TYT EP: the EP keystream (apart from the AP schedule) and tyt_ep;
 *   - TYT AP: the PC4 key schedule (one copy of a schedule built aside) and tyt_ap;
 *   - Retevis AP: a new RC2 context and retevis_ap;
 *   - Kenwood, Anytone BP and static (XOR): the static keystream, whole. It is one keystream with one counter per
 *     slot, and each of the three keys is forced onto every DMR voice frame, so one of them is in force at a time
 *     (issue #991): the last one loaded. A load turns the other two off, clears both 882-bit arrays, both
 *     static_ks_counter and straight_*, then writes its own bits and flag; it says so on stderr, before its load
 *     notice, when another of the three was in force.
 */
int tyt_ep_aes_key_load_checked(dsd_state* state, const char* input, int show_keys);
int tyt_ap_pc4_key_load_checked(dsd_state* state, const char* input, int show_keys);
int retevis_rc2_key_load_checked(dsd_state* state, const char* input, int show_keys);
int ken_dmr_scrambler_key_load_checked(dsd_state* state, const char* input, int show_keys);
int anytone_bp_key_load_checked(dsd_state* state, const char* input, int show_keys);
/** As the loaders above; @p reason (may be NULL) receives the refusal's dsd_static_ks_reason, 0 on success. */
int straight_mod_xor_key_load_checked(dsd_state* state, const char* input, int show_keys, int* reason);

/** Which key holds the static keystream -9, -A and -S share (dmr_static_ks_mode()). */
typedef enum {
    DMR_STATIC_KS_NONE = 0,
    DMR_STATIC_KS_KENWOOD,  /**< -9, ken_sc */
    DMR_STATIC_KS_ANYTONE,  /**< -A, any_bp */
    DMR_STATIC_KS_STRAIGHT, /**< -S, straight_ks */
} dmr_static_ks_kind;

/** The key in force on the shared static keystream; DMR_STATIC_KS_NONE for none or a NULL @p state. */
dmr_static_ks_kind dmr_static_ks_mode(const dsd_state* state);
/** What a message calls @p kind's keystream, never its value; "" for DMR_STATIC_KS_NONE. */
const char* dmr_static_ks_mode_name(dmr_static_ks_kind kind);

/*
 * The legacy loaders: the checked loader, then a refusal's diagnostic on stderr and the failure effect the key has
 * always had. A refused TYT EP, TYT AP, Kenwood or Anytone value clears its key's flag; a refused Retevis AP value also
 * releases the RC2 context; the static loader resets straight_* and both counters before it parses, and returns early,
 * changing nothing, for a NULL input. None of them clears the PC4 schedule or the EP keystream, which other states
 * may use. A Retevis AP key whose schedule cannot be allocated keeps the earlier key loaded and its flag set.
 */
void tyt_ep_aes_keystream_creation(dsd_state* state, const char* input, int show_keys);
void tyt_ap_pc4_keystream_creation(dsd_state* state, const char* input, int show_keys);
void retevis_rc2_keystream_creation(dsd_state* state, const char* input, int show_keys);
int retevis_rc2_apply_frame49(dsd_state* state, char ambe_d[49]);
/** Wipe (DSD_SECURE_ZERO) and free the Retevis AP RC2 key schedule the state holds, if any. */
void retevis_rc2_context_release(dsd_state* state);
/** Wipe (DSD_SECURE_ZERO) the TYT AP (PC4) and Baofeng AP (PC5) key schedules and the TYT EP keystream (held apart
 * from the PC4 schedule and its frame scratch). They are the crypto module's, one set for the process, not the
 * state's: freeState() wipes them with the session's keys. */
void dmr_vendor_key_contexts_wipe(void);
int baofeng_ap_pc5_keystream_creation(dsd_state* state, const char* input, int show_keys);
int baofeng_pc5_apply_frame49(const dsd_state* state, char ambe_d[49]);
int connect_systems_ee72_key_creation(dsd_state* state, const char* input, int show_keys);
void ken_dmr_scrambler_keystream_creation(dsd_state* state, const char* input, int show_keys);
int ken_dmr_scrambler_apply_frame49(dsd_state* state, int slot, char ambe_d[49]);
void anytone_bp_keystream_creation(dsd_state* state, const char* input, int show_keys);
int anytone_bp_apply_frame49(dsd_state* state, int slot, char ambe_d[49]);
int dmr_parse_static_keystream_spec(const char* input, uint8_t out_bits[882], int* out_mod, int* out_frame_mode,
                                    int* out_frame_off, int* out_frame_step, char* err, size_t err_cap);
void straight_mod_xor_keystream_creation(dsd_state* state, const char* input, int show_keys);
void straight_mod_xor_apply_frame49(dsd_state* state, int slot, char ambe_d[49]);
int dmr_ambe49_is_default_silence(const char ambe_d[49]);
int dmr_ambe49_has_zero_tail(const char ambe_d[49]);
int dmr_ambe49_should_skip_crypto(const char ambe_d[49]);
/**
 * XOR one 49-bit AMBE frame with the next bits of a DMR voice keystream and advance @p bit_counter past the frame
 * (49 bits for Hytera Enhanced 0x02, 56 for every other ALG ID). @p ks_bit_count is how many bits of @p ks_bits
 * hold generated keystream. A default-silence frame is left as is and only advances the counter.
 *
 * @return 1 when the frame was decrypted, 0 when it was skipped as silence (or an argument is NULL), -1 when the
 *         frame's bits lie outside the generated keystream: the frame and the counter are left unchanged.
 */
int dmr_voice_stream_apply_frame49(const uint8_t* ks_bits, size_t ks_bit_count, long int* bit_counter, int algid,
                                   char ambe_d[49]);
/** Advance the DMR RC4 message indicator by one 32-bit LFSR cycle. */
uint32_t dmr_mi_advance32(uint32_t mi);
/** Expand a DMR AES 32-bit MI into 16 IV bytes; return the next superframe's MI.
 * Uses the same x^32 + x^22 + x^2 + x + 1 recurrence as live DMR AES.
 * Does not mutate decoder state. Null output leaves the MI unchanged.
 */
uint32_t dmr_aes_expand_iv(uint32_t mi, uint8_t iv[16]);
/** Expand a DMR DES 32-bit MI into the 64-bit IV (the MI, then 32 more bits of the same recurrence as AES); the next
 * superframe's MI is the IV's low 32 bits. Does not mutate decoder state. */
uint64_t dmr_des_expand_iv(uint32_t mi);
int dmr_basic_privacy_apply_frame49(unsigned long long key_id, char ambe_d[49]);
int tyt_ap_pc4_apply_frame49(const dsd_state* state, char ambe_d[49]);
int tyt_ep_aes_apply_frame49(const dsd_state* state, char ambe_d[49]);
int hytera_bp_apply_frame49(unsigned long long k1, unsigned long long k2, unsigned long long k3, unsigned long long k4,
                            int* frame_counter, char ambe_d[49]);
int vertex_key_map_apply_frame49(dsd_state* state, int slot, unsigned long long key, char ambe_d[49]);
/** As vertex_key_map_apply_frame49(), for the frame at position @p pos (0..17) of its superframe; -1 keeps the
 * slot's running counter. */
int vertex_key_map_apply_frame49_at(dsd_state* state, int slot, unsigned long long key, int pos, char ambe_d[49]);
void tyt16_ambe2_codeword_keystream(const dsd_state* state, char ambe_fr[4][24], int fnum);
void csi72_ambe2_codeword_keystream(dsd_state* state, char ambe_fr[4][24]);
void kirisun_adv_keystream_creation(dsd_state* state);
void kirisun_uni_keystream_creation(dsd_state* state);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_DMR_KEYSTREAM_H_H */
