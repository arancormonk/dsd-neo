// SPDX-License-Identifier: ISC
/**
 * @file
 * @brief Private M17 decode, encode, and packet helpers.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_M17_M17_INTERNAL_H_
#define DSD_NEO_SRC_PROTOCOL_M17_M17_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/dsp/analog_voice.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct m17_lsf_result;

enum m17_stream_result {
    M17_STREAM_INVALID = -1,
    M17_STREAM_CAN_FILTERED = 0,
    M17_STREAM_CLEAR_DISPATCHED = 1,
    M17_STREAM_ENCRYPTED_LOCKED = 2,
    M17_STREAM_ENCRYPTED_DISPATCHED = 3,
    M17_STREAM_SIGNATURE_CONSUMED = 4,
};

short m17_clip_float_to_short(float value);
uint16_t m17_compose_frame_info(uint16_t ps, uint16_t dt, uint16_t et, uint16_t es, uint16_t cn, uint16_t signature,
                                uint16_t reserved);
unsigned long long m17_read_ip_source(const uint8_t* ip_frame);
size_t m17_encode_packet_protocol_id(uint32_t identifier, uint8_t* out);

int m17_process_lich(dsd_state* state, const dsd_opts* opts, const uint8_t* lich_bits);
int m17_apply_lsf_result(dsd_state* state, const struct m17_lsf_result* res);
int m17_finalize_lsf_crc(const dsd_opts* opts, dsd_state* state, const uint8_t* lsf_packed, uint16_t crc_ext);
int m17_dispatch_stream_payload(const dsd_opts* opts, dsd_state* state, const uint8_t* payload, uint16_t frame_number,
                                uint8_t* processed_payload);
/* An RF stream frame's EOS bit (m17.c): the slot's M17 call ends as by a terminator, a signature not judged by then is
   incomplete, and the next transmission starts with a fresh signature state. */
void m17_stream_end_of_stream(const dsd_opts* opts, dsd_state* state);

void m17_process_bert_payload(const dsd_opts* opts, dsd_state* state, const uint8_t* bert_bits);
/* The observations the hard Viterbi step (CNXDNConvolution_decode()) reads for @p coded_bits P2-punctured coded bits,
   of which @p sent_bits were sent (@p sent): a sent bit is 0 or 2, and a position the pattern punctures or the frame does
   not carry is 1, an erasure that costs both of its bit values the same. */
void m17_depuncture_p2_observations(const uint8_t* sent, int sent_bits, uint8_t* obs, int coded_bits);
void m17_decode_bert_payload_bits(const uint8_t* m17_bits, uint8_t* bert_bits);

void m17_dibits_to_symbols(const uint8_t* output_dibits, int* output_symbols);
void m17_upsample_symbols_10x(const int* output_symbols, int* output_up);
void m17_baseband_no_filter(const int* output_up, short* baseband);
void m17_maybe_apply_dead_air(int type, uint8_t* output_dibits, short* baseband);
void m17_reverse_brt_bits(const uint8_t* input, uint8_t* output);

void m17_setup_conn_disc_eotx(unsigned long long src, uint8_t reflector_module, uint8_t* conn, uint8_t* disc,
                              uint8_t* eotx);
void m17_load_lsf_callsigns(uint8_t* m17_lsf, unsigned long long dst, unsigned long long src);
uint16_t m17_attach_lsf_crc(uint8_t* m17_lsf, uint8_t* lsf_packed);
void m17_sync_monitored_tx_call(const dsd_opts* opts, dsd_state* state, uint64_t dst, uint64_t src,
                                const char* dst_text, const char* src_text, uint8_t can, uint64_t* active_epoch);
void m17_end_monitored_tx_call(const dsd_opts* opts, dsd_state* state, uint64_t* active_epoch);

/* The stream encoder's microphone chain at codec2's 8 kHz: the voice band-pass, the legacy 960 Hz filters and the AGC,
   each the chain's own. */
typedef struct {
    dsd_voice_bandpass bandpass;
    dsd_voice_onepole onepole;
    dsd_voice_agc agc;
} m17_voice_chain;

/* Design @p chain for 8 kHz microphone audio, the AGC referenced to PCM input (m17.c). */
void m17_voice_chain_init(m17_voice_chain* chain);
/* Run @p chain over one codec2 frame of @p nsam samples (m17.c). The AGC learns from the frame when @p keyed and holds,
   with no rollback, when not. */
void m17_voice_chain_process(const dsd_opts* opts, dsd_state* state, m17_voice_chain* chain, short* voice, size_t nsam,
                             int keyed);

/* The stream encoder's input side: one sample kept in dec of the input-rate audio, through the anti-alias low-pass
   first, a pass-through when the input already runs at 8 kHz. */
typedef struct {
    int dec;
    float sample;
    dsd_voice_bandpass lowpass;
    /* The dynamic squelch on an RTL input (issue #625): whether the last block read the stream's per-sample gate
       (dsd_squelch_stream_gate_running()), whether any of its samples was heard (1 whenever no gate runs), and the
       gain that ramps each sample in over 5 ms and out over 10 ms to exact silence, as the monitor's sink does. */
    int squelch_gated;
    int squelch_heard;
    float squelch_gain;
    int sample_read; /* a Pulse read gave a sample (issue #1024: the run processed its input) */
} m17_encoder_input;

/* Set up @p in for audio at @p input_rate_hz, a multiple of 8000 (m17.c). */
void m17_encoder_input_init(m17_encoder_input* in, int input_rate_hz);
/* Read @p nsam 8 kHz samples from the configured audio input into @p out: PCM inputs as they are after the input volume,
   RTL monitor audio scaled to PCM16 by the analog chain's RTL monitor gain after the `vol` trim. Returns 1 when read, 0
   when the input stopped, -1 on an input the encoder cannot read, and 2 when a silent UDP input left the read for a
   queued command, with nothing read (m17.c, issue #634), a gap in the RTL stream cut the block, which is dropped
   with the input filter's memory (issue #518 D5), or the RTL read gave way to a queued command while the radio has no
   stream, the block read so far dropped (D4). */
int m17_encoder_read_block(dsd_opts* opts, dsd_state* state, m17_encoder_input* in, short* out, size_t nsam);

/* Whether a 40 ms encoder read counts as heard for the VOX (issue #625): @p flags_heard (any sample the stream's gate
   heard) while @p gated, else the level squelch (dsd_squelch_level_open()). */
int m17_encoder_squelch_heard(const dsd_opts* opts, int gated, int flags_heard);
/* The VOX: a heard read resets @p sql_hit, a closed one counts it; past 10 closed reads, at a LICH superframe boundary
   (@p lich_cnt 0), the transmitter unkeys. Returns 1 while keyed. */
int m17_encoder_vox_keyed(int heard, int lich_cnt, int* sql_hit);

int m17_decode_pkt_should_report_encrypted(const dsd_state* state, uint32_t protocol);
int m17_pkt_ptr_clamped(int pbc_count);
/* Finalize a packet at its last frame (m17.c): 1 when its CRC passed (decoded), 0 when it failed (shown under -F, marked
   CRC ERR) or the packet had no application byte; neither of those earns credit. Either way the packet transmission
   ends. */
int m17_pkt_finalize_eot(const dsd_opts* opts, dsd_state* state, uint16_t app_len, int end);
/* Take one RF packet frame's 26 decoded bytes (its 25-byte chunk and its metadata byte, m17.c) by the strict RF packet
   rule: the chunk joins the packet only as the next chunk, in order, one frame after the frame before (in one symbol
   clock epoch), of a packet its checked LSF frame started; anything else drops the whole packet until the next checked
   LSF frame. A valid last frame (EOF) finalizes a whole packet, and ends the packet transmission either way. Returns
   the frame's own verdict: 1 for a chunk taken, or an EOF whose packet's CRC passed; 0 for anything rejected. */
int m17_packet_take_chunk(const dsd_opts* opts, dsd_state* state, const uint8_t* pkt_packed);
void m17_ip_dispatch_frame(const dsd_opts* opts, dsd_state* state, const uint8_t* ip_frame, int len);
/** Decode an LSF this station transmits (@p m17_rnd_bits, the randomized on-air payload) through the receive path, to
 * monitor it: its call is shown, but nothing in it is received identity, META or a position. */
void m17_monitor_encoded_lsf(const dsd_opts* opts, dsd_state* state, const uint8_t* m17_rnd_bits);
/** The same for one stream frame this station transmits: its LICH chunk and payload, decoded to monitor them. */
void m17_monitor_encoded_stream(const dsd_opts* opts, dsd_state* state, const uint8_t* m17_rnd_bits);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_M17_M17_INTERNAL_H_ */
