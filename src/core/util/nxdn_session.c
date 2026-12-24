// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The encryption session of live NXDN DES and AES voice (<dsd-neo/core/nxdn_session.h>). It is NXDN's own: the key
 * stream buffers, position and AES IV beside it in dsd_state belong to DMR and P25, which overwrite and clear them.
 */

#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/nxdn_keystream.h>
#include <stddef.h>
#include <stdint.h>

#include "dsd-neo/core/state_fwd.h"

enum {
    NXDN_SESSION_WORD_BITS = 49,
    NXDN_SESSION_BITS = 32 * NXDN_SESSION_WORD_BITS,
    /* The first output block is not used (TS 1-D clauses 5.3.2 and 5.3.3); the blocks after it cover the session. */
    NXDN_SESSION_DES_BLOCKS = 26,
    NXDN_SESSION_AES_BLOCKS = 14,
    NXDN_SESSION_AES_OCTETS = NXDN_SESSION_AES_BLOCKS * 16,
};

_Static_assert(sizeof(((dsd_nxdn_cipher_session*)0)->stream) * 8U == NXDN_SESSION_BITS,
               "the stream holds one session's 32 words");
_Static_assert((NXDN_SESSION_DES_BLOCKS - 1) * 64 >= NXDN_SESSION_BITS, "DES blocks cover the session");
_Static_assert((NXDN_SESSION_AES_BLOCKS - 1) * 128 >= NXDN_SESSION_BITS, "AES blocks cover the session");

void
dsd_nxdn_session_hold_iv(dsd_state* state, uint64_t iv) {
    state->nxdn_session.iv = iv;
    state->nxdn_session.iv_waits = 1U;
}

void
dsd_nxdn_session_start(dsd_state* state, int cipher) {
    dsd_nxdn_cipher_session* const session = &state->nxdn_session;
    if (session->iv_waits == 0U) {
        return;
    }
    uint8_t octets[NXDN_SESSION_AES_OCTETS];
    DSD_MEMSET(octets, 0, sizeof(octets));
    size_t unused = 8U;
    if (cipher == 0x03) {
        uint8_t iv[16];
        nxdn_lfsr128_expand_iv_from_mi64(session->iv, iv);
        aes_ofb_keystream_output(iv, state->aes_key, octets, DSD_AES_KEY_256, NXDN_SESSION_AES_BLOCKS);
        unused = 16U;
    } else {
        des_ofb_keystream_output(session->iv, state->R, octets, NXDN_SESSION_DES_BLOCKS);
    }
    DSD_MEMCPY(session->stream, octets + unused, sizeof(session->stream));
    DSD_SECURE_ZERO(octets, sizeof(octets));
    session->position = 0;
    session->iv_waits = 0U;
    session->active = 1U;
}

static void
nxdn_session_drop(dsd_nxdn_cipher_session* session) {
    session->active = 0U;
    session->iv_waits = 0U;
    session->position = 0;
}

int
dsd_nxdn_session_note_frame(dsd_state* state, uint32_t symbol, uint32_t reach) {
    dsd_nxdn_cipher_session* const session = &state->nxdn_session;
    const int follows = session->frame_read != 0U && session->frame_epoch == state->symbol_clock_epoch
                        && symbol - session->frame_symbol <= reach;
    if (!follows) {
        nxdn_session_drop(session);
    }
    session->frame_read = 1U;
    session->frame_symbol = symbol;
    session->frame_epoch = state->symbol_clock_epoch;
    return follows;
}

void
dsd_nxdn_session_skip(dsd_state* state, int words) {
    dsd_nxdn_cipher_session* const session = &state->nxdn_session;
    /* A session used up stays so, however long the channel goes on. */
    if (session->position < NXDN_SESSION_BITS) {
        session->position += words * NXDN_SESSION_WORD_BITS;
    }
}

int
dsd_nxdn_session_decrypt(dsd_state* state, char word[49]) {
    dsd_nxdn_cipher_session* const session = &state->nxdn_session;
    if (session->active == 0U) {
        return 0;
    }
    if (session->position < 0 || session->position > NXDN_SESSION_BITS - NXDN_SESSION_WORD_BITS) {
        return -1;
    }
    for (int i = 0; i < NXDN_SESSION_WORD_BITS; i++) {
        const int at = session->position++;
        word[i] = (char)(word[i] ^ (char)((session->stream[at / 8] >> (7 - (at % 8))) & 1U));
    }
    return 1;
}

void
dsd_nxdn_session_end(dsd_state* state) {
    nxdn_session_drop(&state->nxdn_session);
    if (state->nxdn_iv_on_air != 0U) {
        state->nxdn_payload_mi = 0ULL;
        state->nxdn_iv_on_air = 0U;
    }
}

void
dsd_nxdn_session_wipe(dsd_state* state) {
    DSD_SECURE_ZERO(&state->nxdn_session, sizeof(state->nxdn_session));
}
