// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The encryption session of live NXDN DES and AES voice (dsd_nxdn_cipher_session in dsd_state).
 *
 * A session is 32 voice words of 49 bits, two superframes, keyed by one IV received over the air (NXDN TS 1-D clause
 * 5.4.4.2). The IV waits until a superframe's first frame, where its session replaces the one before. Voice with no
 * session is silent. Decoder thread only.
 */
#ifndef DSD_NEO_CORE_NXDN_SESSION_H
#define DSD_NEO_CORE_NXDN_SESSION_H

#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Hold the received @p iv for the next session. A session in progress goes on. */
void dsd_nxdn_session_hold_iv(dsd_state* state, uint64_t iv);

/** Start the session of the IV that waits, at its first word, with @p cipher (2: DES, 3: AES) and the key loaded now
 * (dsd_state::R or aes_key). Nothing changes when no IV waits. */
void dsd_nxdn_session_start(dsd_state* state, int cipher);

/** A frame of the followed channel that began at @p symbol (dsd_state::symbolcnt) is about to act. Unless it began within
 * @p reach symbols of the last one, on the same symbol clock, frames were lost or another transmission is on: the words'
 * places are not known, so the session and an IV that waits are dropped. Returns whether the frame follows the last one. */
int dsd_nxdn_session_note_frame(dsd_state* state, uint32_t symbol, uint32_t reach);

/** Step the session past @p words voice words that were not decoded: signalling took their place. */
void dsd_nxdn_session_skip(dsd_state* state, int words);

/** Decrypt the next voice word @p word in place. Returns 1, 0 when no session is in progress, or -1 when its 32 words
 * are used up; the last two leave @p word and the position as they are. */
int dsd_nxdn_session_decrypt(dsd_state* state, char word[49]);

/** The transmission is over, or its carrier was left: the session and an IV that waits are gone, and the received IV is
 * no longer the MI a call may publish (dsd_state::nxdn_iv_on_air). */
void dsd_nxdn_session_end(dsd_state* state);

/** Erase the session, its key stream included. */
void dsd_nxdn_session_wipe(dsd_state* state);

#ifdef __cplusplus
}
#endif
#endif
