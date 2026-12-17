// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief M17 protocol decode entrypoints.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_M17_M17_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_M17_M17_H_H

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The four RF frame decoders return non-zero when the frame validated something -- a CRC, a
 * LICH, a PRBS9 lock -- or, for the stream, LSF and BERT decoders, when an earlier frame in the
 * same transmission already did. A zero means the decoder consumed a frame's worth of symbols and
 * proved nothing, which is what the SPS hunt needs to hear to stop crediting a false sync (#399,
 * #419). A frame any of them drops as cut by a flagged interruption or a carrier boundary
 * (dsd_state_frame_read_lost()) returns zero. processM17STR(), processM17LSF() and processM17PKT()
 * also count the input's end inside the frame (shutdown, or a pending fallback to another input)
 * as a cut, marking it interrupted (dsd_state_note_input_end()) and returning zero, and the stream
 * and LSF readers drop a frame the symbol clock restarted inside (split between two receptions)
 * the same way, before any of it is decoded (issue #890); the BERT reader checks only
 * dsd_state_frame_read_lost(). processM17PKT() returns only the packet frame's own verdict (issue #890): 1 for a
 * chunk the strict RF packet rule accepted in order, or for a last frame (EOF) whose packet's CRC
 * passed, only the latter verifying the packet; zero for a frame the rule rejects (a chunk out of
 * order or out of step, malformed metadata, an empty packet, a failed packet CRC) even while the
 * transmission stays confirmed (m17_confirm_is_confirmed()), so a caller tells a rejected frame
 * from a lost confirmation by asking the latter. */
int processM17STR(dsd_opts* opts, dsd_state* state);
int processM17PKT(dsd_opts* opts, dsd_state* state);
int processM17LSF(dsd_opts* opts, dsd_state* state);
int processM17BRT(dsd_opts* opts, dsd_state* state);
/** @brief M17 UDP/IP frame receiver: m17_ip_receiver_open(), m17_ip_receiver_run(), m17_ip_receiver_close(). */
int processM17IPF(dsd_opts* opts, dsd_state* state);

/** @brief The one M17 transmission boundary: drop everything held from the current transmission (what it proved, its
 * link setup, raw LSF bits and LICH chunks, packet, BERT receiver, signature and texts being assembled), so nothing of
 * it is combined with the next one, which proves itself again (src/protocol/m17/m17_confirm.h). */
void m17_confirm_reset(dsd_state* state);

/**
 * @brief The decoder session ends (dsd_engine_cleanup(), before the state's extensions are freed): what M17 keeps for
 * the session with the M17 extension goes with it, the network lost-end fallback (dsd_state::m17_ip_ended_lost)
 * included, so the next session starts with an empty ended-stream table and no fallback. Transmission boundaries never
 * clear it.
 */
void m17_end_session(dsd_state* state);

/** @brief Whether the current M17 transmission has produced CRC-verified content. */
int m17_confirm_is_confirmed(const dsd_state* state);

/**
 * @brief End the slot's call for an M17 end (the EOT marker, a stream frame's EOS bit, an IP stream's EOT, EOTX or
 * DISC, a packet's end) with @p reason, and sync its event.
 *
 * Only an M17 call ends, and with @p data_only only a data one: another protocol's call on the slot is no transmission
 * this end belongs to. An M17 call a fade already ended (recoverable) is made final by it (dsd_call_state_end_ex()).
 */
void m17_end_call(const dsd_opts* opts, dsd_state* state, dsd_call_end_reason reason, int data_only);

/**
 * @brief The RF transmission ended (its EOT marker): a signature it advertised and has not judged is reported
 * incomplete, before m17_confirm_reset() forgets it.
 */
void m17_note_transmission_end(dsd_state* state);

/** The most samples a stream encoder Codec2 frame holds (1600 bit/s; 3200 takes 160). */
#define M17_STR_MAX_SAMPLES 320

/**
 * @brief What an M17 transmitter (the stream encoder -fZ or the packet encoder -fP) set up before it sends anything:
 * every fallible step of a session, so a session that cannot run is refused before its first frame.
 */
typedef struct {
    int use_ip;  /**< 1: the M17 UDP/IP output (-o m17udp) is open in dsd_opts::m17_udp_sock, which it owns */
    uint8_t st;  /**< stream encoder: the stream's data type, 2 (3200 bit/s) or 3 (1600 bit/s) */
    size_t nsam; /**< stream encoder: the samples of each Codec2 frame, 160 or 320 (160 in a build without Codec2) */
} m17_tx_prepared;

/**
 * @brief Prepare a stream encoder session into @p tx: an input it reads (Pulse, stdin with its handle, TCP, UDP, or a
 * radio in a build with radio support), in a build with Codec2 the selected Codec2 encoder present with a frame of 160
 * or 320 samples, then the requested M17 UDP/IP output opened. 0 when prepared; -1 with a diagnostic when refused, with
 * nothing left open. A build without Codec2 has no encoder to check: it logs one warning (no encoded voice, receivers
 * may play noise), prepares 160-sample frames, and the run sends every voice payload zero-filled.
 */
int m17_str_prepare(dsd_opts* opts, dsd_state* state, m17_tx_prepared* tx);
/** @brief Run a prepared stream encoder session: dead air, CONN on M17 UDP/IP, the stream, DISC. As encodeM17STR(). */
int m17_str_run(dsd_opts* opts, dsd_state* state, const m17_tx_prepared* tx);
/** @brief Prepare a packet encoder session into @p tx: the requested M17 UDP/IP output. 0, or -1 when refused. */
int m17_pkt_prepare(dsd_opts* opts, dsd_state* state, m17_tx_prepared* tx);
/** @brief Run a prepared packet encoder session (dead air, the packet, the end). Returns 0. */
int m17_pkt_run(dsd_opts* opts, dsd_state* state, const m17_tx_prepared* tx);
/**
 * @brief Close what @p tx opened (the M17 UDP/IP output, through the M17 UDP hooks' close) and mark it closed in
 * @p opts. A caller that hands the socket to the engine's cleanup (which closes dsd_opts::m17_udp_sock) does not call
 * it.
 */
void m17_tx_release(dsd_opts* opts, m17_tx_prepared* tx);

/** @brief Stream encoder: m17_str_prepare(), m17_str_run(), m17_tx_release(). -1 when refused or on an input error. */
int encodeM17STR(dsd_opts* opts, dsd_state* state);
void encodeM17BRT(dsd_opts* opts, dsd_state* state);
/** @brief Packet encoder: m17_pkt_prepare(), m17_pkt_run(), m17_tx_release(). -1 when refused. */
int encodeM17PKT(dsd_opts* opts, dsd_state* state);

/**
 * @brief Bind the M17 UDP/IP frame receiver's own socket (dsd_opts::m17_ip_rx_sock) through the M17 UDP hooks: the
 * bind and its receive timeout, both checked by the backend. 0 when bound; -1 when refused, with nothing open.
 */
int m17_ip_receiver_open(dsd_opts* opts);
/** @brief Receive and decode M17 UDP/IP frames on the bound socket until the exit flag: 0, or -1 on a receive error. */
int m17_ip_receiver_run(dsd_opts* opts, dsd_state* state);
/** @brief Close the receiver's socket through the M17 UDP hooks' close and mark it closed. */
void m17_ip_receiver_close(dsd_opts* opts);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_M17_M17_H_H */
