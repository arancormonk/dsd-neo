// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * m17.c
 * M17 Decoder and Encoder
 *
 * m17_scramble Bit Array from SDR++
 * CRC16, CSD encoder from libM17 / M17-Implementations (thanks again, sp5wwp)
 *
 *-----------------------------------------------------------------------------*/
#include <dsd-neo/core/bit_packing.h>

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/ecdsa.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/analog_voice.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/fec/viterbi.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/nonce.h>
#include <dsd-neo/platform/pcm_stream.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/m17/m17.h>
#include <dsd-neo/protocol/m17/m17_parse.h>
#include <dsd-neo/protocol/m17/m17_tables.h>
#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/m17_udp_hooks.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m17_algorithms.h"
#include "m17_confirm.h"
#include "m17_internal.h"
#include "m17_rrc_taps.h"
#include "m17_state_ext.h"

#ifdef USE_CODEC2
#include <codec2/codec2.h>
#include <dsd-neo/core/voice_chain.h>
#endif

static void decodeM17PKT(const dsd_opts* opts, const dsd_state* state, struct m17_meta_text_assembler* text,
                         const uint8_t* input, int len);

/* The transmission an LSF belongs to, for the GNSS META repeat rule: RF (the call it publishes), or a network
   stream. */
typedef struct {
    uint8_t network; /* 1 for an IP stream or MPKT frame */
    uint16_t stream_id;
    uint8_t call_observed;    /* set by M17decodeLSF(): this LSF observed the slot's call (m17_publish_lsf()) */
    uint32_t stream_gen;      /* an IP stream frame: the admitted stream (m17_state_ext::ip_stream_gen); 0 otherwise */
    uint32_t datagram_len;    /* a network frame: its length, CRC included (m17_datagram_digest()); 0 on RF */
    uint64_t datagram_digest; /* and the digest of all of it */
    /* The text META assembler of the transmission the LSF belongs to: an MPKT's own; NULL for the RF transmission's or
       the admitted network stream's (m17_state_ext::text_meta). */
    struct m17_meta_text_assembler* text;
    /* An MPKT's call (m17_mpkt_call): M17_MPKT_CALL_DATA, a data call whatever its LSF's Packet/Stream bit says (an
       MPKT is a packet; a stream-mode LSF in one is taken for its META only, never as a live voice stream);
       M17_MPKT_CALL_NONE, an MPKT heard while a network stream is open: its LSF is applied for its own payload and
       META, but it publishes no call and notes no received identity, so the open stream's call and the carrier's
       identity stay the stream's. 0 for anything else. */
    uint8_t mpkt_call;
    /* ext_given 1: ext is the M17 extension this LSF frame obtained, once (m17_finalize_lsf_crc(); NULL when it could
       not be made or the LSF failed its CRC), and its META text and GNSS repeat state use that one result: no second
       request is made for that LSF (issue #890). 0: they request it as they need it. */
    uint8_t ext_given;
    m17_state_ext* ext;
} m17_lsf_carrier;

enum { M17_MPKT_CALL_DATA = 1, M17_MPKT_CALL_NONE = 2 };

static const m17_lsf_carrier k_m17_rf_carrier = {0U, 0U, 0U, 0U, 0U, 0U, NULL, 0U, 0U, NULL};

/* 64-bit FNV-1a over a network frame's @p len bytes (its CRC included): what tells a byte-identical copy of a datagram
 * from another frame for the GNSS META repeat rule. Not a check (the frame's own CRC is that), and nothing secret. */
static uint64_t
m17_datagram_digest(const uint8_t* bytes, size_t len) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0U; i < len; i++) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

static int M17decodeLSF(const dsd_opts* opts, dsd_state* state, int publish_canonical, const m17_lsf_carrier* carrier);
static int m17_received_protocol(const dsd_state* state);
static void M17decodeLSFFields(dsd_state* state, const struct m17_lsf_result* res);
static void m17_retire_if_ended(dsd_state* state);
static void m17_pkt_arm(dsd_state* state, m17_state_ext* g);
static void m17_pkt_disarm(dsd_state* state);
static m17_state_ext* m17_ext_st(dsd_state* state);
static int m17_lsf_result_usable(const struct m17_lsf_result* res);
static void M17logLSFSummary(const struct m17_lsf_result* res);
static void M17storeLSFMeta(dsd_state* state, const struct m17_lsf_result* res);
static void M17decodeLSFMeta(const dsd_opts* opts, dsd_state* state, const struct m17_lsf_result* res,
                             const m17_lsf_carrier* carrier, struct m17_meta_text_assembler* text);
static void m17_decode_pkt_print_extended_csd(const uint8_t* input, int len);
/* @p text: the transmission's text META assembler a block joins; NULL shows the block and commits it nowhere. */
static void m17_decode_pkt_print_meta_or_arb(struct m17_meta_text_assembler* text, const uint8_t* input, int len,
                                             uint32_t protocol);
static struct m17_meta_text_assembler* m17_transmission_text(dsd_state* state);

/* What admission made of a GNSS META report: the console shows its coordinates only when admitted. */
typedef enum {
    M17_GNSS_NO_POSITION = 0, /* no valid, in-range latitude and longitude */
    M17_GNSS_REFUSED = 1,     /* a position admission refused */
    M17_GNSS_ADMITTED = 2,    /* admitted now, or the repeat of the one admitted in this transmission */
} m17_gnss_verdict;

static void m17_print_gnss(const struct m17_gnss_result* gnss, m17_gnss_verdict verdict);
static void M17logLSFTrailer(const struct m17_lsf_result* res);
static int m17_can_matches_state(const dsd_state* state);
static int m17_load_aes_key(const dsd_state* state, uint8_t subtype, uint8_t key[32]);

static void
m17_write_wav_short_block(SNDFILE* file, const short* samples, sf_count_t sample_count, const char* context) {
    if (file == NULL || samples == NULL || sample_count <= 0) {
        return;
    }
    sf_count_t written = sf_write_short(file, samples, sample_count);
    if (written != sample_count) {
        LOG_WARN("%s: wrote %lld/%lld samples to WAV output", context, (long long)written, (long long)sample_count);
    }
}

#define M17_BASEBAND_SAMPLES ((size_t)M17_FRAME_SYMBOLS * (size_t)M17_RECOMMENDED_UPSAMPLE_FACTOR)
#define M17_BASEBAND_BYTES   (M17_BASEBAND_SAMPLES * sizeof(short))

enum {
    M17_SIGNATURE_VERIFY_NOT_RUN = 0,
    M17_SIGNATURE_VERIFY_VALID = 1,
    M17_SIGNATURE_VERIFY_INVALID = 2,
    M17_SIGNATURE_VERIFY_ERROR = 3,
    M17_SIGNATURE_VERIFY_NO_PUBLIC_KEY = 4,
    /* The stream ended without every voice frame (once, in order) and every signature chunk before or with its end:
       the digest is not the whole stream's, so the signature is not judged (never "invalid" for a frame lost). */
    M17_SIGNATURE_VERIFY_INCOMPLETE = 5,
    /* A network (IP) stream's signature is not verified (issue #890: the network path does not collect or judge it). */
    M17_SIGNATURE_VERIFY_NOT_OVER_NETWORK = 6,
};

short
m17_clip_float_to_short(float value) {
    if (value > 32767.0f) {
        return 32767;
    }
    if (value < -32768.0f) {
        return -32768;
    }
    return (short)lrintf(value);
}

static void
M17decodeCSD(unsigned long long int dst, unsigned long long int src) {
    //evaluate dst and src, and determine if they need to be converted to callsign
    const uint8_t dst_kind = m17_address_classify(dst);
    const uint8_t src_kind = m17_address_classify(src);
    if (dst_kind == M17_ADDRESS_BROADCAST_KIND) {
        DSD_FPRINTF(stderr, " DST: BROADCAST");
    } else if (dst_kind == M17_ADDRESS_EXTENDED) {
        DSD_FPRINTF(stderr, " DST: EXTENDED %012llx", dst);
    } else if (dst_kind == M17_ADDRESS_RESERVED) {
        DSD_FPRINTF(stderr, " DST: RESERVED %012llx", dst);
    } else {
        char callsign[10];
        DSD_MEMSET(callsign, 0, sizeof(callsign));
        (void)m17_address_decode_csd(dst, callsign);
        DSD_FPRINTF(stderr, " DST: %s", callsign);
    }

    if (src_kind == M17_ADDRESS_BROADCAST_KIND) {
        DSD_FPRINTF(stderr, " SRC:  UNKNOWN FFFFFFFFFFFF");
    } else if (src_kind == M17_ADDRESS_EXTENDED) {
        DSD_FPRINTF(stderr, " SRC: EXTENDED %012llx", src);
    } else if (src_kind == M17_ADDRESS_RESERVED) {
        DSD_FPRINTF(stderr, " SRC: RESERVED %012llx", src);
    } else {
        char callsign[10];
        DSD_MEMSET(callsign, 0, sizeof(callsign));
        (void)m17_address_decode_csd(src, callsign);
        DSD_FPRINTF(stderr, " SRC: %s", callsign);
    }

    //debug
}

uint16_t
m17_compose_frame_info(uint16_t ps, uint16_t dt, uint16_t et, uint16_t es, uint16_t cn, uint16_t signature,
                       uint16_t reserved) {
    return (uint16_t)((ps & 0x1U) | ((dt & 0x3U) << 1) | ((et & 0x3U) << 3) | ((es & 0x3U) << 5) | ((cn & 0xFU) << 7)
                      | ((signature & 0x1U) << 11) | ((reserved & 0xFU) << 12));
}

static void
M17logDataType(uint8_t dt) {
    switch (dt) {
        case 0: LOG_INFO_CONT(" Reserved"); break;
        case 1: LOG_INFO_CONT(" Data"); break;
        case 2: LOG_INFO_CONT(" Voice (3200bps)"); break;
        case 3: LOG_INFO_CONT(" Voice (1600bps)"); break;
        default: break;
    }
}

static void
M17logEncryption(uint8_t et, uint8_t es) {
    if (et == 0U) {
        return;
    }

    LOG_INFO_CONT(" ENC:");
    switch (et) {
        case 1: LOG_INFO_CONT(" Scrambler - %d", es); break;
        case 2: LOG_INFO_CONT(" AES-CTR"); break;
        default: break;
    }
}

static uint8_t
M17streamDataTypeFromLSF(const struct m17_lsf_result* res) {
    if (res->packet_stream == 0U) {
        return 20U;
    }
    return res->dt;
}

static void
M17printLICH(const uint8_t* lich_decoded) {
    DSD_FPRINTF(stderr, " LICH: ");
    for (int i = 0; i < 6; i++) {
        DSD_FPRINTF(stderr, "[%02X]", (uint8_t)convert_bits_into_output(&lich_decoded[((size_t)i * 8)], 8));
    }
}

static void
M17printLSF(const uint8_t* lsf_packed, uint16_t crc_ext, uint16_t crc_cmp) {
    DSD_FPRINTF(stderr, "\n LSF: ");
    for (int i = 0; i < 30; i++) {
        if (i == 15) {
            DSD_FPRINTF(stderr, "\n      ");
        }
        DSD_FPRINTF(stderr, "[%02X]", lsf_packed[i]);
    }
    DSD_FPRINTF(stderr, "\n      (CRC CHK) E: %04X; C: %04X;", crc_ext, crc_cmp);
}

unsigned long long
m17_read_ip_source(const uint8_t* ip_frame) {
    if (ip_frame == NULL) {
        return 0ULL;
    }
    return ((unsigned long long int)ip_frame[4] << 40ULL) + ((unsigned long long int)ip_frame[5] << 32ULL)
           + ((unsigned long long int)ip_frame[6] << 24ULL) + ((unsigned long long int)ip_frame[7] << 16ULL)
           + ((unsigned long long int)ip_frame[8] << 8ULL) + ((unsigned long long int)ip_frame[9] << 0ULL);
}

static void
M17printIpSource(unsigned long long int src) {
    const uint8_t kind = m17_address_classify(src);
    if (kind == M17_ADDRESS_BROADCAST_KIND) {
        DSD_FPRINTF(stderr, "UNKNOWN FFFFFFFFFFFF");
    } else if (kind == M17_ADDRESS_EXTENDED) {
        DSD_FPRINTF(stderr, "EXTENDED %012llx", src);
    } else if (kind == M17_ADDRESS_RESERVED) {
        DSD_FPRINTF(stderr, "RESERVED %012llx", src);
    } else {
        char csd[10];
        (void)m17_address_decode_csd(src, csd);
        DSD_FPRINTF(stderr, "%s", csd);
    }
}

/* ---- The LSF assembled from LICH chunks (state.h m17_lich_assembly) ---- */

#define M17_LICH_ALL_CHUNKS 0x3FU

/* The slot 0 ACTIVE M17 call's epoch: the transmission a chunk is heard in; 0 when there is none. */
static uint64_t
m17_lich_call_epoch(const dsd_state* state) {
    dsd_call_snapshot call;
    return (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && DSD_SYNC_IS_M17(call.protocol))
               ? call.epoch
               : 0U;
}

/* 1 while everything the assembly's first chunk was heard under still holds: the same transmission, confirmation and
 * reception generation. */
static int
m17_lich_binding_holds(const dsd_state* state, const m17_lich_assembly* a) {
    return a->call_epoch == m17_lich_call_epoch(state) && a->confirmed == (uint8_t)m17_confirm_is_confirmed(state)
           && dsd_position_origin_matches(state, &a->origin);
}

/* Empty the assembly: its chunks and what they were bound to. */
static void
m17_lich_reset(dsd_state* state) {
    DSD_MEMSET(state->m17_lsf, 0, sizeof(state->m17_lsf));
    DSD_MEMSET(&state->m17_lich, 0, sizeof(state->m17_lich));
}

/* Chunk @p counter is about to be stored: what the assembly holds from another transmission, confirmation or reception
 * is dropped first, and a first chunk binds it. */
static void
m17_lich_note_chunk(const dsd_opts* opts, dsd_state* state, uint8_t counter) {
    m17_lich_assembly* a = &state->m17_lich;
    if (a->held != 0U && !m17_lich_binding_holds(state, a)) {
        m17_lich_reset(state);
    }
    if (a->held == 0U) {
        a->call_epoch = m17_lich_call_epoch(state);
        a->confirmed = (uint8_t)m17_confirm_is_confirmed(state);
        dsd_position_origin_capture(opts, state, &a->origin);
    }
    a->held |= (uint8_t)(1U << counter);
}

/* A clean LICH chunk @p counter checked against the checked LSF bound to the transmission (issue #890). Bits of its
   DST, SRC and TYPE (bits 0-111, M17 spec 2.0.11, Link Setup Frame; the LICH carries the transmission's LSF, 40 bits a
   frame, so chunks 0 to 2) that disagree make the chunk another transmission's (its EOT and its LSF frame went
   unheard) or a Golay miscorrection: either way the binding is disputed (m17_state_ext::lsf_disputed), so a scan hold
   takes nothing of the last checked LSF's CAN, encryption or type for it until an LSF is checked again. The decoder's
   checked fields stay (a relaxed LSF still replaces none of them). The META bits are left out: a transmission's META
   may change from LSF to LSF (text, GNSS). */
static void
m17_lich_note_other_link(const dsd_state* state, uint8_t counter, const uint8_t* chunk) {
    m17_state_ext* g = m17_state_ext_find(state);
    if (g == NULL || state->m17_lsf_checked == 0U || g->lsf_disputed != 0U) {
        return;
    }
    const size_t head_bits = sizeof(g->lsf_checked_head) * 8U;
    for (size_t i = 0; i < M17_LICH_CHUNK_BITS; i++) {
        const size_t bit = ((size_t)counter * M17_LICH_CHUNK_BITS) + i;
        if (bit >= head_bits) {
            return;
        }
        const uint8_t checked = (uint8_t)((g->lsf_checked_head[bit / 8U] >> (7U - (bit % 8U))) & 1U);
        if ((chunk[i] & 1U) != checked) {
            g->lsf_disputed = 1U;
            return;
        }
    }
}

/* RF continuity broke (issue #890): the scan side's binding is void until the next LSF whose CRC passes
   (m17_state_ext::lsf_unbroken, set by m17_bind_checked_link()), the LICH chunks held from before the break are dropped,
   so a rebuilt LSF is made only of chunks received after it, and the weak streak starts again, so a clean LICH on each
   side of the break makes no pair (m17_confirm_break_streak()). @p g may be NULL (no extension: nothing to void). */
static void
m17_rf_continuity_break(dsd_state* state, m17_state_ext* g) {
    if (g != NULL) {
        g->lsf_unbroken = 0U;
    }
    m17_lich_reset(state);
    m17_confirm_break_streak(state);
}

/* An RF LSF or stream frame M17 read whole, checked before anything of it is decoded (issue #890). A frame that does
   not end one M17 frame (192 symbols, within 32, as the strict RF packet rule measures, in one symbol clock epoch)
   after the RF frame before it follows a break in RF continuity: a frame was lost, or it is another transmission's
   after a missed EOS, EOT and LSF frame (m17_rf_continuity_break()). An LSF frame whose CRC fails binds nothing, so it
   never vouches again. @p g: the extension, NULL when there is none, and then the frames' continuity cannot be told:
   the break is taken at every frame (fail closed). */
static void
m17_rf_frame_check(dsd_state* state, m17_state_ext* g) {
    enum { M17_RF_FRAME_SYMBOLS = 192, M17_RF_FRAME_SLACK = 32 };

    const uint32_t since = g != NULL ? state->symbolcnt - g->rf_frame_symbol : 0U;
    const int continuous = g != NULL && g->rf_frame_valid != 0U && g->rf_frame_epoch == state->symbol_clock_epoch
                           && since >= (uint32_t)(M17_RF_FRAME_SYMBOLS - M17_RF_FRAME_SLACK)
                           && since <= (uint32_t)(M17_RF_FRAME_SYMBOLS + M17_RF_FRAME_SLACK);
    if (!continuous) {
        m17_rf_continuity_break(state, g);
    }
}

/* Where the RF frame just read ended, for the next frame's continuity check (m17_rf_frame_check()). */
static void
m17_rf_frame_record(const dsd_state* state, m17_state_ext* g) {
    if (g != NULL) {
        g->rf_frame_valid = 1U;
        g->rf_frame_symbol = state->symbolcnt;
        g->rf_frame_epoch = state->symbol_clock_epoch;
    }
}

/* An RF LSF or stream frame whose read was cut (a carrier boundary, an input interruption, the input's end): a break
   in RF continuity at once, whatever the next frame's spacing says (a cut read counts no stood-in symbols), and the
   next frame is measured from nothing. Never makes the extension. */
static void
m17_rf_frame_cut(dsd_state* state) {
    m17_state_ext* g = m17_state_ext_find(state);
    m17_rf_continuity_break(state, g);
    if (g != NULL) {
        g->rf_frame_valid = 0U;
    }
}

/* Whether the transmission's link setup vouches for it (issue #890): a checked LSF bound its CAN, encryption and type
   (dsd_state::m17_lsf_checked), no clean LICH chunk has disputed it since (m17_lich_note_other_link()), and RF
   continuity has not broken since (m17_state_ext::lsf_unbroken, m17_rf_continuity_break()); with no M17 extension (out
   of memory) it vouches for nothing. Everything the scan takes from the binding asks here: the activity report's
   fields and the speech it credits. */
static int
m17_link_setup_vouched(const dsd_state* state) {
    const m17_state_ext* g = m17_state_ext_find(state);
    return g != NULL && state->m17_lsf_checked != 0U && g->lsf_disputed == 0U && g->lsf_unbroken != 0U;
}

/* Checked M17 content to trunk scan's policy table (issue #890): an LSF whose CRC passed (its frame's, or rebuilt whole
   from the LICH), a packet whose CRC passed (@p packet) or a stream frame whose clean LICH completed a pair. What the
   report says of the call is only the checked link setup bound to the transmission (dsd_state::m17_lsf_checked: its
   CAN, 0 included, its encryption type and its stream or packet type, M17 spec 2.0.11, Link Setup Frame), and not once
   a clean LICH chunk disputed it (m17_lich_note_other_link()); before one,
   the report is anonymous and its fields unknown, so a scan restriction that depends on them holds nothing until the
   LSF is checked. The receive side's own CAN gate (dsd_state::m17_can_en, m17_can_filter_allows()) is kept: a CAN it
   refuses, and an unknown CAN while it is set, is reported refused (receive_refused) and never holds. M17 names stations by 48-bit callsigns, outside talkgroup
   policy, and has no party bit. A BERT frame (a test) and an LSF -F decodes despite a failed CRC never report. */
static void
m17_report_scan_activity(const dsd_opts* opts, const dsd_state* state, int packet) {
    const int checked = m17_link_setup_vouched(state);
    dsd_trunk_scan_activity_identity identity;
    DSD_MEMSET(&identity, 0, sizeof(identity));
    if (state->m17_can_en >= 0 && (!checked || !m17_can_filter_allows(state->m17_can_en, state->m17_can))) {
        /* The receive CAN filter refuses the transmission (or cannot tell its CAN): reported as refused, so a typed
           -Y row its frames keep busy renews no wait on it (a packet's chunks waiting on their end's CRC), and nothing
           holds on it. */
        identity.receive_refused = 1U;
        dsd_trunk_scan_hook_digital_conventional_activity(opts, state, m17_received_protocol(state), -1, &identity);
        return;
    }
    if (checked) {
        identity.known |= DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED;
        identity.encrypted = (uint8_t)(state->m17_enc != 0U);
        /* M17streamDataTypeFromLSF(): 20 a packet, else the stream's data type (1 data, 2 and 3 voice, 0 reserved). */
        if (state->m17_str_dt == 20U || state->m17_str_dt == 1U || state->m17_str_dt == 2U || state->m17_str_dt == 3U) {
            identity.known |= DSD_SCAN_ACTIVITY_KNOWN_DATA;
            identity.data_call = (uint8_t)(state->m17_str_dt == 20U || state->m17_str_dt == 1U);
        }
    }
    if (packet) {
        identity.known |= DSD_SCAN_ACTIVITY_KNOWN_DATA;
        identity.data_call = 1U;
    }
    dsd_trunk_scan_hook_digital_conventional_activity(opts, state, m17_received_protocol(state), -1, &identity);
}

static void
M17finalizeLICH(dsd_state* state, const dsd_opts* opts) {
    /* All six chunks under one binding (m17_lich_note_chunk() reset the assembly at any change): only then is the LSF
       one transmission's, heard on one reception, and only then may its CRC make it the carrier's identity. */
    const int whole = state->m17_lich.held == M17_LICH_ALL_CHUNKS && m17_lich_binding_holds(state, &state->m17_lich);
    uint8_t lsf_packed[M17_LSF_BYTES];
    DSD_MEMSET(lsf_packed, 0, sizeof(lsf_packed));

    //need to pack bytes for the sw5wwp variant of the crc (might as well, may be useful in the future)
    for (int i = 0; i < M17_LSF_BYTES; i++) {
        lsf_packed[i] = (uint8_t)convert_bits_into_output(&state->m17_lsf[((size_t)i * 8)], 8);
    }

    const uint16_t crc_cmp = m17_crc16(lsf_packed, M17_LSF_LSD_BYTES);
    const uint16_t crc_ext = (uint16_t)convert_bits_into_output(&state->m17_lsf[M17_LSF_LSD_BITS], M17_LSF_CRC_BITS);
    const uint8_t crc_err = (crc_cmp != crc_ext) ? 1U : 0U;

    int checked = 0;
    if (crc_err == 0U || opts->aggressive_framesync == 0) {
        checked = M17decodeLSF(opts, state, crc_err == 0U && whole, &k_m17_rf_carrier);
    }
    if (checked) {
        /* A rebuilt LSF whose CRC passed, all six chunks heard under one binding, is checked content as the LSF frame's
           own CRC is: it proves the transmission (issue #890). Noted once its call is published, as there. One -F
           decoded despite a failed CRC proves nothing. */
        m17_confirm_note_evidence(opts, state, M17_EVIDENCE_STRONG);
        m17_report_scan_activity(opts, state, 0);
    }

    if (opts->payload == 1) {
        M17printLSF(lsf_packed, crc_ext, crc_cmp);
    }

    m17_lich_reset(state);

    if (crc_err != 0U) {
        DSD_FPRINTF(stderr, " EMB LSF CRC ERR");
    }
}

static void
m17_format_address(uint64_t address, int source, char out[DSD_CALL_IDENTITY_TEXT_SIZE]) {
    const uint8_t kind = m17_address_classify(address);
    if (kind == M17_ADDRESS_BROADCAST_KIND) {
        DSD_SNPRINTF(out, DSD_CALL_IDENTITY_TEXT_SIZE, "%s", source ? "UNKNOWN" : "BROADCAST");
    } else if (kind == M17_ADDRESS_EXTENDED) {
        DSD_SNPRINTF(out, DSD_CALL_IDENTITY_TEXT_SIZE, "EXTENDED %012llX", (unsigned long long)address);
    } else if (kind == M17_ADDRESS_RESERVED) {
        DSD_SNPRINTF(out, DSD_CALL_IDENTITY_TEXT_SIZE, "RESERVED %012llX", (unsigned long long)address);
    } else {
        char callsign[10];
        DSD_MEMSET(callsign, 0, sizeof(callsign));
        (void)m17_address_decode_csd(address, callsign);
        DSD_SNPRINTF(out, DSD_CALL_IDENTITY_TEXT_SIZE, "%s", callsign);
    }
}

static int
m17_load_scrambler_seed(const dsd_state* state, uint8_t subtype, uint32_t* seed) {
    if (state == NULL || seed == NULL) {
        return 0;
    }
    const uint32_t mask = m17_scrambler_mask_for_subtype(subtype);
    *seed = (uint32_t)state->R & mask;
    return mask != 0U && *seed != 0U;
}

static int
m17_lsf_has_key(const dsd_state* state, const struct m17_lsf_result* res) {
    if (state == NULL || res == NULL) {
        return 0;
    }
    if (res->et == 1U) {
        uint32_t seed = 0U;
        return m17_load_scrambler_seed(state, res->es, &seed);
    }
    if (res->et == 2U) {
        uint8_t key[32];
        return m17_load_aes_key(state, res->es, key);
    }
    return 0;
}

static void
m17_note_key_selection(dsd_state* state, dsd_call_crypto_state classification) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0, &call) > 0) {
        const int available = classification == DSD_CALL_CRYPTO_DECRYPTABLE         ? 1
                              : classification >= DSD_CALL_CRYPTO_ENCRYPTED_PENDING ? 0
                                                                                    : -1;
        (void)dsd_call_state_note_key_selection(state, 0, DSD_SYNC_M17_LSF_POS, call.epoch, DSD_CALL_KEY_DIRECT,
                                                call.kid, -1, available, 0);
    }
}

/* The M17 sync type an LSF just decoded belongs to. */
static int
m17_received_protocol(const dsd_state* state) {
    int protocol = DSD_SYNC_IS_M17(state->synctype) ? state->synctype : state->lastsynctype;
    if (!DSD_SYNC_IS_M17(protocol)) {
        protocol = DSD_SYNC_M17_LSF_POS;
    }
    return protocol;
}

/* The kind of call a checked LSF describes: voice for a stream of voice, data for a packet or a stream of data, none
   (DSD_CALL_KIND_UNKNOWN) for a stream of data type 0. @p as_data: an MPKT's, always a data call (M17 spec 2.0.11,
   Packet Mode). */
static dsd_call_kind
m17_lsf_call_kind(const struct m17_lsf_result* res, int as_data) {
    if (as_data || res->packet_stream == 0U || res->dt == 1U) {
        return DSD_CALL_KIND_DATA;
    }
    return (res->dt == 2U || res->dt == 3U) ? DSD_CALL_KIND_VOICE : DSD_CALL_KIND_UNKNOWN;
}

/* An M17 call a fade ended (a sync loss, or a no-carrier, recoverable) is made final, its end time kept: what comes
   next is never healed into its transmission. An active call, or any other, is left as it is. */
static void
m17_finalize_faded_call(const dsd_opts* opts, dsd_state* state) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED
        && dsd_call_state_end_reason_is_recoverable(call.end_reason)) {
        m17_end_call(opts, state, DSD_CALL_END_EXPLICIT, 0);
    }
}

/* Publish the call a checked LSF describes; 1 when it observed the slot's call, 0 when it observed none (a stream of
   data type 0 is neither voice nor data). @p as_data: an MPKT's, always a data call. */
static int
m17_publish_lsf(const dsd_opts* opts, dsd_state* state, const struct m17_lsf_result* res, int as_data) {
    const dsd_call_kind kind = m17_lsf_call_kind(res, as_data);
    if (kind == DSD_CALL_KIND_UNKNOWN) {
        return 0;
    }
    dsd_call_observation observation = {
        .protocol = m17_received_protocol(state),
        .slot = 0U,
        .kind = kind,
        .ota_target_id = res->dst,
        .ota_source_id = res->src,
        .service_options = res->cn,
        .has_service_metadata = 1U,
    };
    m17_format_address(res->src, 1, observation.source_text);
    m17_format_address(res->dst, 0, observation.target_text);
    /* A standalone MPKT (as_data) is a whole transmission and always starts its own call, even when the slot still holds
       an idle stream's call of the same source, destination and CAN (issue #890), or one a fade ended. */
    if (as_data) {
        m17_finalize_faded_call(opts, state);
    }
    if (dsd_call_state_observe(state, &observation, as_data ? DSD_CALL_BOUNDARY_BEGIN : DSD_CALL_BOUNDARY_CONTINUE)
        < 0) {
        return 0;
    }

    const int has_key = m17_lsf_has_key(state, res);
    uint64_t mi = 0U;
    for (int i = 0; i < 8; i++) {
        mi = (mi << 8U) | state->m17_meta[i];
    }
    const dsd_call_crypto_update crypto = {
        .classification = res->et == 0U ? DSD_CALL_CRYPTO_CLEAR
                          : has_key     ? DSD_CALL_CRYPTO_DECRYPTABLE
                                        : DSD_CALL_CRYPTO_ENCRYPTED_PENDING,
        .algid = res->et,
        .kid = res->es,
        .mi = mi,
        .audio_permitted = (uint8_t)(res->et == 0U || has_key),
        /* Every caller passed the LSF's CRC-16: its encryption type is received. The subtype is not a key id. */
        .received = (uint8_t)DSD_CALL_CRYPTO_RX_ALG,
        .enc_observed = res->et == 0U ? DSD_CALL_ENC_OBSERVED_CLEAR : DSD_CALL_ENC_OBSERVED_ENCRYPTED,
    };
    (void)dsd_call_state_update_crypto(state, 0U, DSD_SYNC_M17_LSF_POS, &crypto);
    m17_note_key_selection(state, crypto.classification);
    if (opts) {
        dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
    }
    return 1;
}

/* Set while the encoder decodes what this station transmits through the receive path, to monitor it: that is no
   identity received on the carrier. Decoder thread only. */
static int s_m17_monitoring_local_tx;

/* Decode the LSF in state->m17_lsf. @p publish_canonical: its CRC passed (and, rebuilt from LICH chunks, it is whole),
   so it is checked: its values bind to the transmission (dsd_state::m17_lsf_checked) and it names the call. One that
   failed (decoded under -F) applies only while no checked LSF bound the transmission; after that it is shown and
   nothing more (issue #890). Returns 1 when a checked LSF was applied. */
/* A checked LSF binds the transmission for the scan side (m17_state_ext::lsf_checked_head, undisputed, unbroken). The extension is the LSF's own result when its frame obtained one (m17_lsf_carrier::ext_given),
   else requested here; with none the binding vouches for nothing (m17_link_setup_vouched()). */
static void
m17_bind_checked_link(dsd_state* state, const m17_lsf_carrier* carrier) {
    m17_state_ext* g = carrier->ext_given != 0U ? carrier->ext : m17_ext_st(state);
    if (g == NULL) {
        return;
    }
    g->lsf_disputed = 0U;
    g->lsf_unbroken = 1U;
    for (size_t i = 0; i < sizeof(g->lsf_checked_head); i++) {
        g->lsf_checked_head[i] = (uint8_t)convert_bits_into_output(&state->m17_lsf[i * 8U], 8);
    }
}

static int
M17decodeLSF(const dsd_opts* opts, dsd_state* state, int publish_canonical, const m17_lsf_carrier* carrier) {
    struct m17_lsf_result res;
    if (m17_parse_lsf(state->m17_lsf, sizeof(state->m17_lsf), &res) != 0) {
        LOG_WARN("M17: failed to parse LSF\n");
        return 0;
    }

    if (publish_canonical == 0 && state->m17_lsf_checked != 0U) {
        if (m17_lsf_result_usable(&res)) {
            M17logLSFSummary(&res);
            M17logLSFTrailer(&res);
        }
        return 0;
    }

    if (m17_apply_lsf_result(state, &res) != 1) {
        return 0;
    }
    if (publish_canonical != 0) {
        state->m17_lsf_checked = 1U;
        m17_bind_checked_link(state, carrier);
        /* Only an LSF whose CRC passed names the carrier's CAN: -F decodes one that failed, never as identity. It
           is noted before the call is published, so a CAN that moves the received identity to another epoch
           opens the call on that reception, the one the same LSF's META position is admitted against. */
        const int publishes = carrier->mpkt_call != (uint8_t)M17_MPKT_CALL_NONE;
        if (!s_m17_monitoring_local_tx && publishes) {
            dsd_rxid_note_access(state, DSD_RXID_FAMILY_M17, (uint8_t)DSD_ACCESS_CODE_CAN, (uint16_t)res.cn);
            /* A Signal search reads the CAN from the call this LSF publishes; one of stream data type 0 publishes
               none, so the CAN travels with the note itself (issue #748 B14). */
            dsd_signal_search_note_access_code(state, m17_received_protocol(state), (uint8_t)DSD_ACCESS_CODE_CAN,
                                               (uint16_t)res.cn);
        }
        m17_lsf_carrier bound = *carrier;
        bound.call_observed =
            (uint8_t)(publishes ? m17_publish_lsf(opts, state, &res, carrier->mpkt_call == (uint8_t)M17_MPKT_CALL_DATA)
                                : 0);
        /* The META is read only from a checked LSF too, and never from what this station transmits (issue #800
           2.2): a META position is the received station's, and the call it describes is the one just published,
           when this LSF published one. */
        if (!s_m17_monitoring_local_tx) {
            struct m17_meta_text_assembler* text = carrier->text;
            if (text == NULL && carrier->ext_given == 0U) {
                text = m17_transmission_text(state);
            }
            M17decodeLSFMeta(opts, state, &res, &bound, text);
        }
    }
    M17logLSFTrailer(&res);
    return publish_canonical != 0;
}

static void
M17decodeLSFFields(dsd_state* state, const struct m17_lsf_result* res) {
    //store this so we can reference it for playing voice and/or decoding data, dst/src etc
    state->m17_str_dt = M17streamDataTypeFromLSF(res);
    state->m17_can = res->cn;
    state->m17_enc = res->et;
    state->m17_enc_st = res->es;
    state->m17_payload_decrypted = 0U;
    /* The digest and the signature collected so far are the transmission's, not this LSF's: an LSF applied mid-stream
       (rebuilt from the LICH, or an IP frame's) leaves them (m17_confirm_reset_signature() runs at a boundary). */
    state->m17_signature_advertised = res->signature;
}

static void
M17logLSFSummary(const struct m17_lsf_result* res) {
    /* Preserve the established log format while routing through LOG_* macros. */
    LOG_INFO("\n");

    LOG_INFO_CONT(" CAN: %d", res->cn);
    M17decodeCSD(res->dst, res->src);

    M17logDataType(res->dt);

    if (res->signature != 0U) {
        LOG_INFO_CONT(" Signed (secp256r1);");
    } else if (res->rs != 0U) {
        LOG_INFO_CONT(" RS: %02X", res->rs);
    }
    LOG_INFO("\n");
    M17logEncryption(res->et, res->es);
}

static void
M17storeLSFMeta(dsd_state* state, const struct m17_lsf_result* res) {
    //compare incoming META/IV value on AES, if timestamp 32-bits are not within a time 5 minute window, then throw a warning
    // long long int epoch = 1577836800LL;                                     //Jan 1, 2020, 00:00:00 UTC
    // uint32_t tsn = ( (time(NULL)-epoch) & 0xFFFFFFFF); //current LSB 32-bit value
    // uint32_t tsi = (uint32_t)convert_bits_into_output(&state->m17_lsf[112], 32); //OTA LSB 32-bit value
    // uint32_t dif = abs(tsn-tsi);

    //debug

    //pack meta bits into 14 bytes, using state->m17_meta as the AES-IV buffer for M17
    DSD_MEMSET(state->m17_meta, 0, sizeof(state->m17_meta));
    if (res->has_meta != 0U || res->meta_is_iv != 0U) {
        DSD_MEMCPY(state->m17_meta, res->meta, sizeof(res->meta));
    }
}

size_t
m17_encode_packet_protocol_id(uint32_t identifier, uint8_t* out) {
    if (out == NULL || identifier > M17_PACKET_PROTOCOL_MAX) {
        return 0U;
    }

    if (identifier < 0x80U) {
        out[0] = (uint8_t)identifier;
        return 1U;
    }
    if (identifier < 0x800U) {
        out[0] = (uint8_t)(0xC0U | ((identifier >> 6U) & 0x1FU));
        out[1] = (uint8_t)(0x80U | (identifier & 0x3FU));
        return 2U;
    }
    if (identifier < 0x10000U) {
        out[0] = (uint8_t)(0xE0U | ((identifier >> 12U) & 0x0FU));
        out[1] = (uint8_t)(0x80U | ((identifier >> 6U) & 0x3FU));
        out[2] = (uint8_t)(0x80U | (identifier & 0x3FU));
        return 3U;
    }

    out[0] = (uint8_t)(0xF0U | ((identifier >> 18U) & 0x07U));
    out[1] = (uint8_t)(0x80U | ((identifier >> 12U) & 0x3FU));
    out[2] = (uint8_t)(0x80U | ((identifier >> 6U) & 0x3FU));
    out[3] = (uint8_t)(0x80U | (identifier & 0x3FU));
    return 4U;
}

/* Round a 24-bit META coordinate (+-8388607 = +-@p full_e7) to degrees x 1e7. */
static int32_t
m17_gnss_coord_e7(int32_t raw, int64_t full_e7) {
    const int64_t magnitude = raw < 0 ? -(int64_t)raw : (int64_t)raw;
    const int64_t scaled = ((magnitude * full_e7) + 4194303) / 8388607;
    return (int32_t)(raw < 0 ? -scaled : scaled);
}

/* The parts of a checked GNSS META the position record carries; each only when marked valid and in range. */
static void
m17_gnss_fill_fix(const struct m17_gnss_result* gnss, dsd_position_fix* fix) {
    fix->lat_e7 = m17_gnss_coord_e7(gnss->latitude_raw, 900000000);
    fix->lon_e7 = m17_gnss_coord_e7(gnss->longitude_raw, 1800000000);
    if ((gnss->validity & M17_GNSS_VALID_ALTITUDE) != 0U) {
        fix->alt_dm = ((int32_t)gnss->altitude_raw * 5) - 5000; /* 0.5 m steps above -500 m */
    }
    if ((gnss->validity & M17_GNSS_VALID_VELOCITY) != 0U) {
        fix->speed_dkmh = (uint16_t)(gnss->speed_raw * 5U); /* 0.5 km/h steps */
        if ((gnss->out_of_range_fields & M17_GNSS_VALID_VELOCITY) == 0U) {
            fix->heading_ddeg = (uint16_t)(gnss->bearing_deg * 10U);
        }
    }
    if ((gnss->validity & M17_GNSS_VALID_RADIUS) != 0U) {
        /* The smallest n whose 2^n m the radius does not exceed; 7 also stands for every radius above 128 m, so it
           only says "more than 64 m". */
        if (gnss->radius_exponent >= 7U) {
            fix->err_m = 64U;
            fix->flags |= (uint16_t)DSD_POS_FLAG_ERR_LOWER_BOUND;
        } else {
            fix->err_m = 1U << gnss->radius_exponent;
        }
    }
}

/* The row text of an admitted GNSS META position. */
static void
m17_gnss_row_text(const dsd_position_fix* fix, char* out, size_t cap) {
    int n = DSD_SNPRINTF(out, cap, "GPS: (%.6f, %.6f)", (double)fix->lat_e7 / 1e7, (double)fix->lon_e7 / 1e7);
    if (n > 0 && (size_t)n < cap && fix->alt_dm != DSD_POSITION_ALT_UNKNOWN) {
        n += DSD_SNPRINTF(out + n, cap - (size_t)n, " Alt: %.1f m", (double)fix->alt_dm / 10.0);
    }
    if (n > 0 && (size_t)n < cap && fix->speed_dkmh != DSD_POSITION_SPEED_UNKNOWN) {
        n += DSD_SNPRINTF(out + n, cap - (size_t)n, " Spd: %.1f km/h", (double)fix->speed_dkmh / 10.0);
    }
    if (n > 0 && (size_t)n < cap && fix->heading_ddeg != DSD_POSITION_HEADING_UNKNOWN) {
        (void)DSD_SNPRINTF(out + n, cap - (size_t)n, " Brg: %u", (unsigned)(fix->heading_ddeg / 10U));
    }
}

/* The slot's ACTIVE M17 call: another protocol's call still open on the slot is no transmission of an M17 report. */
static int
m17_active_call(const dsd_state* state, dsd_call_snapshot* call) {
    return dsd_call_state_get(state, 0U, call) > 0 && call->phase == DSD_CALL_PHASE_ACTIVE
           && DSD_SYNC_IS_M17(call->protocol);
}

/*
 * A GNSS META position from an LSF (or a stream's LSD) whose CRC passed, decoded from what this station received
 * (issue #800 2.2). Its check is that CRC (an IP stream frame's or MPKT's own CRC for the network carriers), and the
 * source is the same LSF's callsign. The LSF's transmission is the call m17_publish_lsf() just observed for it; an LSF
 * that observed none (a stream of data type 0) is bound to no call, whatever M17 call is still ACTIVE on the slot: that
 * call may be another station's. Nothing else in M17 carries a position (D13).
 */
_Static_assert((int)DSD_STATE_EXT_PROTO_M17_GNSS < (int)DSD_STATE_EXT_MAX,
               "the M17 extension slot must fit the state's extension table");

/* The state's M17 extension (m17_state_ext.h: the GNSS META repeat rule, the network streams, the 1600 bit/s arbitrary
   data being assembled), created empty on first use; NULL when it could not be created. */
static m17_state_ext*
m17_ext_st(dsd_state* state) {
    m17_state_ext* g = m17_state_ext_find(state);
    if (g) {
        return g;
    }
    g = (m17_state_ext*)calloc(1, sizeof(*g));
    if (!g) {
        return NULL;
    }
    if (dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_M17_GNSS, g, free) != 0) {
        free(g);
        return NULL;
    }
    return g;
}

/* The text META assembler of the transmission now received: the RF transmission's, or the admitted network stream's
   (m17_state_ext::text_meta, emptied at every boundary by m17_confirm_reset()). An MPKT has its own (m17_lsf_carrier).
   NULL when the extension cannot be created: the blocks are then shown and not assembled. */
static struct m17_meta_text_assembler*
m17_transmission_text(dsd_state* state) {
    m17_state_ext* g = m17_ext_st(state);
    return g != NULL ? &g->text_meta : NULL;
}

/* The network stream ended (its EOT, EOTX, DISC, another stream replacing it): a later one that reuses its stream ID is another.
 * The frames remembered stay: a copy of one is still no new transmission. Never creates the state. */
static void
m17_gnss_tx_end(const dsd_state* state) {
    m17_state_ext* g = m17_state_ext_find(state);
    if (g) {
        g->gnss_last.kind = 0U;
    }
}

/* A network stream's key: the station its LSF names and its stream ID. */
static uint64_t
m17_ip_stream_key(uint16_t sid, uint64_t src) {
    return ((src & 0xFFFFFFFFFFFFULL) << 16U) | sid;
}

/* The index of the ended stream @p key in @p g's table, or -1. */
static int
m17_ip_ended_index(const m17_state_ext* g, uint64_t key) {
    for (int i = 0; i < (int)M17_IP_ENDED_CAPACITY; i++) {
        if (g->ip_ended[i].used != 0U && g->ip_ended[i].key == key) {
            return i;
        }
    }
    return -1;
}

/* 1 when the network stream @p sid of station @p src ended and has not started again (m17_ip_note_ended()). With no
   state it ended nowhere. */
static int
m17_ip_stream_ended(const dsd_state* state, uint16_t sid, uint64_t src) {
    const m17_state_ext* g = m17_state_ext_find(state);
    return g != NULL && m17_ip_ended_index(g, m17_ip_stream_key(sid, src)) >= 0;
}

/* The slot a new ended key takes: a free one, else the one whose end is longest ago (ages taken modulo the counter, so
   its wrap changes nothing), which is forgotten (dsd_state::m17_ip_ended_lost). */
static m17_ip_ended_key*
m17_ip_ended_take_slot(dsd_state* state, m17_state_ext* g) {
    for (size_t i = 0U; i < (size_t)M17_IP_ENDED_CAPACITY; i++) {
        if (g->ip_ended[i].used == 0U) {
            return &g->ip_ended[i];
        }
    }
    m17_ip_ended_key* oldest = &g->ip_ended[0];
    for (size_t i = 1U; i < (size_t)M17_IP_ENDED_CAPACITY; i++) {
        if ((uint32_t)(g->ip_ended_seq - g->ip_ended[i].seq) > (uint32_t)(g->ip_ended_seq - oldest->seq)) {
            oldest = &g->ip_ended[i];
        }
    }
    state->m17_ip_ended_lost = 1U;
    return oldest;
}

/* 1 once an end may have gone unrecorded: an ended stream was forgotten to make room (m17_ip_ended_take_slot()), or no
   table could be made to record an end (m17_ip_note_ended(), m17_ip_admit_frame() refusing a final frame). A stream
   neither open nor remembered may then be one whose end was lost, so it is started only by its frame 0. The flag lives
   in dsd_state, outside the allocation it stands in for, with the extension's lifetime: the decoder session
   (m17_end_session(), initState()), never a transmission. */
static int
m17_ip_ended_forgot(const dsd_state* state) {
    return state->m17_ip_ended_lost != 0U;
}

/* Remember that the network stream @p sid of station @p src ended, or (@p ended 0) forget it: frame 0 started it
   again. The table is fixed (M17_IP_ENDED_CAPACITY, m17_ip_ended_take_slot()). Never allocates: admission created the
   state before it opened the stream (m17_ip_admit_frame()); an end with no table to take it is a lost end
   (dsd_state::m17_ip_ended_lost), never a silently forgotten one. */
static void
m17_ip_note_ended(dsd_state* state, uint16_t sid, uint64_t src, int ended) {
    m17_state_ext* g = m17_state_ext_find(state);
    if (!g) {
        if (ended) {
            state->m17_ip_ended_lost = 1U;
        }
        return;
    }
    const uint64_t key = m17_ip_stream_key(sid, src);
    const int at = m17_ip_ended_index(g, key);
    if (!ended) {
        if (at >= 0) {
            g->ip_ended[at].used = 0U;
        }
        return;
    }
    if (at >= 0) {
        return;
    }
    m17_ip_ended_key* slot = m17_ip_ended_take_slot(state, g);
    slot->key = key;
    slot->seq = g->ip_ended_seq++;
    slot->used = 1U;
}

/* 1 when the META now held repeats the last admitted one within the same transmission, LSF and reception. A network
 * stream is the one admission opened (m17_ip_admit_frame(): each frame number of it used once and in order), so its
 * frames are one transmission whatever their numbers, an unsigned stream's wrap included; a copy of a frame already
 * heard is a repeat too (m17_gnss_is_duplicate()). */
static int
m17_gnss_is_repeat(const m17_state_ext* g, const dsd_state* state, const m17_gnss_tx_key* key) {
    const m17_gnss_tx_key* last = &g->gnss_last;
    return last->kind == key->kind && last->id == key->id && last->epoch == key->epoch && last->src == key->src
           && last->dst == key->dst && last->type_word == key->type_word && last->gen == key->gen
           && last->stream_gen == key->stream_gen
           && memcmp(g->gnss_meta_admitted, state->m17_meta, M17_META_BYTES) == 0;
}

/* The remembered network frame @p carrier is a byte-identical copy of, heard on reception @p gen less than
 * DSD_POSITION_REPEAT_MS ago; NULL when none. */
static m17_gnss_dgram*
m17_gnss_find_dgram(m17_state_ext* g, const m17_lsf_carrier* carrier, uint64_t gen, uint64_t now_ms) {
    if (carrier->datagram_len == 0U) {
        return NULL;
    }
    for (size_t i = 0U; i < (size_t)M17_GNSS_DGRAM_RING; i++) {
        m17_gnss_dgram* d = &g->gnss_dgram[i];
        if (d->len == carrier->datagram_len && d->digest == carrier->datagram_digest && d->gen == gen && now_ms >= d->ms
            && (now_ms - d->ms) < DSD_POSITION_REPEAT_MS) {
            return d;
        }
    }
    return NULL;
}

/* 1 when the network frame now held (@p carrier) is a byte-identical copy of any frame whose GNSS META was admitted
 * or repeated on this reception within DSD_POSITION_REPEAT_MS (a duplicated datagram, the latest frame's or one a
 * few frames older, as two network paths deliver it). A copy proves no new transmission, so its META is a repeat
 * whatever happened between the two: an EOT or MPKT's end, the call it opens, a frame number that did not rise. */
static int
m17_gnss_is_duplicate(m17_state_ext* g, const m17_lsf_carrier* carrier, uint64_t gen, uint64_t now_ms) {
    m17_gnss_dgram* d = m17_gnss_find_dgram(g, carrier, gen, now_ms);
    if (d == NULL) {
        return 0;
    }
    d->ms = now_ms;
    return 1;
}

/* The network frame (@p carrier) whose GNSS META was just admitted or repeated, for m17_gnss_is_duplicate(): it takes
 * the oldest place in the ring. RF frames are not remembered (they cannot be copied). */
static void
m17_gnss_note_datagram(m17_state_ext* g, const m17_lsf_carrier* carrier, uint64_t gen, uint64_t now_ms) {
    if (carrier->datagram_len == 0U) {
        return;
    }
    m17_gnss_dgram* d = &g->gnss_dgram[g->gnss_dgram_next % (uint8_t)M17_GNSS_DGRAM_RING];
    g->gnss_dgram_next = (uint8_t)((g->gnss_dgram_next + 1U) % (unsigned)M17_GNSS_DGRAM_RING);
    d->len = carrier->datagram_len;
    d->digest = carrier->datagram_digest;
    d->gen = gen;
    d->ms = now_ms;
}

static void
m17_gnss_note_admitted(m17_state_ext* g, const dsd_state* state, const m17_gnss_tx_key* key) {
    g->gnss_last = *key;
    DSD_MEMCPY(g->gnss_meta_admitted, state->m17_meta, M17_META_BYTES);
}

/* The repeat key of a report from @p res on @p carrier, in the call of epoch @p epoch (0 none), heard on reception
   generation @p gen (m17_gnss_tx_key). */
static void
m17_gnss_build_key(m17_gnss_tx_key* key, const struct m17_lsf_result* res, const m17_lsf_carrier* carrier,
                   uint64_t epoch, uint64_t gen) {
    DSD_MEMSET(key, 0, sizeof(*key));
    key->kind = carrier->network ? 2U : 1U;
    key->epoch = epoch;
    key->id = carrier->network ? (uint64_t)carrier->stream_id : epoch;
    key->src = res->src;
    key->dst = res->dst;
    key->type_word = res->type_word;
    key->stream_gen = carrier->stream_gen;
    key->gen = gen;
}

/* Remember the report just admitted as the one its transmission repeats. An MPKT is a whole transmission of its own,
   with its own repeat scope (as its own text assembler): its only repeats are byte copies of it
   (m17_gnss_is_duplicate()), so it neither reads (m17_publish_gnss_position()) nor replaces the repeat key, which stays
   the RF transmission's or the network stream's, an open one it interleaves with included (issue #890). An RF report
   with no active call has no transmission to repeat within: the next one is admitted again. */
static void
m17_gnss_remember(m17_state_ext* g, const dsd_state* state, const m17_lsf_carrier* carrier, m17_gnss_tx_key* key) {
    if (carrier->mpkt_call != 0U) {
        return;
    }
    if (!carrier->network && key->id == 0U) {
        key->kind = 0U;
    }
    m17_gnss_note_admitted(g, state, key);
}

static m17_gnss_verdict
m17_publish_gnss_position(const dsd_opts* opts, dsd_state* state, const struct m17_lsf_result* res,
                          const struct m17_gnss_result* gnss, const m17_lsf_carrier* carrier) {
    if ((gnss->validity & M17_GNSS_VALID_LATLON) == 0U || (gnss->out_of_range_fields & M17_GNSS_VALID_LATLON) != 0U) {
        return M17_GNSS_NO_POSITION;
    }
    dsd_position_fix fix;
    dsd_position_fix_init(&fix);
    fix.kind = (uint8_t)DSD_POS_M17_GNSS;
    fix.protocol = (uint8_t)m17_received_protocol(state);
    fix.slot = 0U;
    m17_gnss_fill_fix(gnss, &fix);
    char callsign[DSD_CALL_IDENTITY_TEXT_SIZE];
    m17_format_address(res->src, 1, callsign);
    DSD_SNPRINTF(fix.source_text, sizeof(fix.source_text), "%s", callsign);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    const int active = carrier->call_observed != 0U && m17_active_call(state, &call);
    /* One report per transmission and META content: an RF stream's call (the one m17_publish_lsf() just observed for
       this LSF), or a network stream's ID within its call. The call epoch is part of both, so however a call ended
       (stream EOT, EOTX, DISC, an MPKT's end, a timeout, a lost sync) the next one is another transmission. An LSF that
       observed no call has no epoch, so the whole checked LSF is part of the key too (two stations, or one station
       sending to another destination, reusing one stream ID are two transmissions), as is the network stream admission
       opened (m17_ip_admit_frame(); never a frame number that falls: a long stream numbers on through its counter's
       wrap), and the reception generation: a repeat is only ever one heard on the same reception. */
    dsd_position_origin heard;
    dsd_position_origin_capture(opts, state, &heard);
    m17_gnss_tx_key key;
    m17_gnss_build_key(&key, res, carrier, active ? call.epoch : 0U, heard.gen);
    m17_state_ext* g = carrier->ext_given != 0U ? carrier->ext : m17_ext_st(state);
    if (g == NULL) {
        return M17_GNSS_REFUSED; /* no repeat rule to tell one report from its repeats: none is admitted */
    }
    const uint64_t now_ms = dsd_decode_now_mono_ms();
    if (m17_gnss_is_duplicate(g, carrier, key.gen, now_ms)) {
        return M17_GNSS_ADMITTED; /* a copy of a frame it came in, admitted or repeated already */
    }
    /* An MPKT has its own repeat scope (m17_gnss_remember()): it never reads the repeat key. */
    if (carrier->mpkt_call == 0U && m17_gnss_is_repeat(g, state, &key)) {
        m17_gnss_note_datagram(g, carrier, key.gen, now_ms);
        return M17_GNSS_ADMITTED; /* admitted already, on this reception, within this transmission */
    }
    if (dsd_position_admit(opts, state, &fix, 1, 1, NULL) == DSD_POSITION_REFUSED) {
        return M17_GNSS_REFUSED;
    }
    m17_gnss_note_datagram(g, carrier, key.gen, now_ms);
    m17_gnss_remember(g, state, carrier, &key);
    char text[128];
    m17_gnss_row_text(&fix, text, sizeof(text));
    if (active) {
        (void)dsd_event_enrich_position(opts, state, 0U, call.epoch, &fix, text);
    }
    return M17_GNSS_ADMITTED;
}

static void
M17decodeMetaGnss(const dsd_opts* opts, dsd_state* state, const struct m17_lsf_result* res,
                  const m17_lsf_carrier* carrier) {
    struct m17_gnss_result gnss;
    if (m17_parse_gnss_meta(state->m17_meta, M17_META_BYTES, &gnss) != 0) {
        DSD_FPRINTF(stderr, " Invalid GNSS META;");
        return;
    }
    /* Admission first: the console shows the coordinates of an admitted report only (issue #800 position-producer
       contract), a refused one its other fields. */
    const m17_gnss_verdict verdict = m17_publish_gnss_position(opts, state, res, &gnss, carrier);
    m17_print_gnss(&gnss, verdict);
}

/* The META field of an LSF whose CRC passed, decoded by its subtype straight from the 14 META bytes (issue #800 N1:
 * no packet protocol specifier stands in front of them). */
static void
M17decodeLSFMeta(const dsd_opts* opts, dsd_state* state, const struct m17_lsf_result* res,
                 const m17_lsf_carrier* carrier, struct m17_meta_text_assembler* text) {
    //Decode Meta Data when not ENC (if meta field is populated with something)
    if (state == NULL || res == NULL || res->et != 0U || res->has_meta == 0U) {
        return;
    }
    if (!m17_can_matches_state(state)) {
        LOG_INFO_CONT(" META CAN Filtered;");
        return;
    }
    const uint8_t identifier = m17_null_meta_protocol_for_subtype(res->es);
    if (identifier == 0U) {
        LOG_INFO_CONT(" Reserved META subtype;");
        return;
    }
    LOG_INFO("\n ");
    DSD_FPRINTF(stderr, " Protocol: %s;", m17_packet_protocol_name_u32(identifier));
    if (identifier == 0x81U) {
        M17decodeMetaGnss(opts, state, res, carrier);
    } else if (identifier == 0x82U) {
        m17_decode_pkt_print_extended_csd(state->m17_meta, (int)M17_META_BYTES);
    } else {
        m17_decode_pkt_print_meta_or_arb(text, state->m17_meta, (int)M17_META_BYTES, identifier);
    }
}

static void
M17logLSFTrailer(const struct m17_lsf_result* res) {
    /* The nonce this LSF carries, as received: one -F only shows (m17_lsf_checked) leaves the bound IV in m17_meta, which
       is the checked LSF's, not this one's. */
    if (res->et == 2) {
        LOG_INFO_CONT(" IV: ");
        for (size_t i = 0; i < sizeof(res->meta); i++) {
            LOG_INFO_CONT("%02X", res->meta[i]);
        }
    }

    LOG_INFO("\n FT: %04X; P/S: %X; DT: %X; ET: %X; ES: %X; SIG: %X; RS: %X;", res->type_word, res->packet_stream,
             res->dt, res->et, res->es, res->signature, res->rs);
}

int
m17_process_lich(dsd_state* state, const dsd_opts* opts, const uint8_t* lich_bits) {
    if (state == NULL || opts == NULL || lich_bits == NULL) {
        return -1;
    }
    uint8_t lich_decoded[M17_LICH_CONTENT_BITS];
    DSD_MEMSET(lich_decoded, 0, sizeof(lich_decoded));
    m17_retire_if_ended(state);

    int err = m17_lich_decode_bits(lich_bits, lich_decoded);
    uint8_t lich_counter = 0U;
    uint8_t lich_reserve = 0U;
    if (m17_lich_parse_content(lich_decoded, &lich_counter, &lich_reserve) != 0) {
        err = -1;
    }

    if (err == 0) {
        DSD_FPRINTF(stderr, "LC: %d/6 ", lich_counter + 1);
    } else {
        DSD_FPRINTF(stderr, "LICH G24 ERR");
    }

    if (err == 0) {
        if (lich_reserve != 0U) {
            DSD_FPRINTF(stderr, "LICH RSV:%02X ", lich_reserve);
        }
        m17_lich_note_other_link(state, lich_counter, lich_decoded);
        m17_lich_note_chunk(opts, state, lich_counter);
        for (int i = 0; i < M17_LICH_CHUNK_BITS; i++) {
            state->m17_lsf[((size_t)lich_counter * M17_LICH_CHUNK_BITS) + i] = lich_decoded[i];
        }
    }

    if (opts->payload == 1) {
        M17printLICH(lich_decoded);
    }

    if (err == 0 && lich_counter == (M17_LICH_CHUNKS - 1U)) {
        M17finalizeLICH(state, opts);
    }

    return err;
}

static void
m17_unpack_voice_octets(const uint8_t* payload, unsigned char* voice1, unsigned char* voice2) {
    for (int i = 0; i < 8; i++) {
        voice1[i] = (unsigned char)convert_bits_into_output(&payload[((size_t)i * 8) + 0], 8);
        voice2[i] = (unsigned char)convert_bits_into_output(&payload[((size_t)i * 8) + 64], 8);
    }
}

static void
m17_print_codec_line(const char* label, const unsigned char* bytes) {
    DSD_FPRINTF(stderr, "%s", label);
    for (int i = 0; i < 8; i++) {
        DSD_FPRINTF(stderr, "%02X", bytes[i]);
    }
}

static int
m17_any_nonzero_octets(const uint8_t* bytes, int len) {
    for (int i = 0; i < len; i++) {
        if (bytes[i] != 0U) {
            return 1;
        }
    }
    return 0;
}

static int
m17_load_aes_key(const dsd_state* state, uint8_t subtype, uint8_t key[32]) {
    if (state == NULL || key == NULL) {
        return 0;
    }

    DSD_MEMSET(key, 0, 32U);
    const uint8_t key_bytes = m17_aes_key_bytes_for_subtype(subtype);
    if (key_bytes == 0U) {
        return 0;
    }

    if (state->aes_key_loaded[0] == 1) {
        if (state->aes_key_segments[0] != 0U && ((uint8_t)(state->aes_key_segments[0] * 8U) < key_bytes)) {
            return 0;
        }
        DSD_MEMCPY(key, state->aes_key, key_bytes);
        return m17_any_nonzero_octets(key, key_bytes);
    }

    return 0;
}

static void
m17_store_current_aes_counter(dsd_state* state, uint16_t frame_number) {
    uint8_t counter[M17_AES_COUNTER_BYTES];
    DSD_MEMSET(counter, 0, sizeof(counter));
    m17_aes_build_counter(state->m17_meta, frame_number, counter);
    state->m17_meta[14] = counter[14];
    state->m17_meta[15] = counter[15];
}

static int
m17_decrypt_stream_payload(dsd_state* state, uint16_t frame_number, const uint8_t* input_bits, uint8_t* output_bits) {
    if (state == NULL || input_bits == NULL || output_bits == NULL) {
        return 0;
    }

    if (state->m17_enc == 0U) {
        DSD_MEMCPY(output_bits, input_bits, M17_STREAM_PAYLOAD_BITS);
        return 1;
    }

    if (state->m17_enc == 1U) {
        uint32_t seed = 0U;
        if (!m17_load_scrambler_seed(state, state->m17_enc_st, &seed)) {
            return 0;
        }
        return m17_scrambler_apply_bits(state->m17_enc_st, seed, frame_number, input_bits, output_bits,
                                        M17_STREAM_PAYLOAD_BITS)
               == 0;
    }

    if (state->m17_enc == 2U) {
        uint8_t key[32];
        uint8_t counter[M17_AES_COUNTER_BYTES];
        uint8_t payload[M17_SIGNATURE_DIGEST_BYTES];
        if (!m17_load_aes_key(state, state->m17_enc_st, key)) {
            return 0;
        }
        m17_aes_build_counter(state->m17_meta, frame_number, counter);
        // input_bits/output_bits span M17_STREAM_PAYLOAD_BITS elements by contract.
        dsd_pack_bits_to_bytes(input_bits, M17_STREAM_PAYLOAD_BITS, payload, sizeof(payload), sizeof(payload));
        const dsd_aes_key_size key_size = (state->m17_enc_st == 0U)   ? DSD_AES_KEY_128
                                          : (state->m17_enc_st == 1U) ? DSD_AES_KEY_192
                                                                      : DSD_AES_KEY_256;
        aes_ctr_xcrypt_bytes(counter, key, payload, key_size, sizeof(payload));
        dsd_unpack_bytes_to_bits(payload, sizeof(payload), output_bits, M17_STREAM_PAYLOAD_BITS, sizeof(payload));
        return 1;
    }

    return 0;
}

static int
m17_can_matches_state(const dsd_state* state) {
    return state == NULL || m17_can_filter_allows(state->m17_can_en, state->m17_can);
}

/* Set while a network (IP) stream frame is dispatched (m17_ip_take_stream_frame()). Decoder thread only. */
static int s_m17_network_frame;

#ifdef USE_CODEC2
/*
 * Speech Codec2 decoded from what this station received, about to play (issue #890). A network frame's media is its
 * decoded speech, never the datagram alone, so the canonical call's media is marked here for it (an RF frame's was
 * marked with the frame, m17_mark_stream_media()). Speech counts as the transmission's checked speech only once a
 * checked LSF bound its type, encryption and CAN (m17_lsf_checked), and not while a clean LICH chunk disputes that
 * binding (m17_link_setup_vouched()): under -F a relaxed LSF, or the LICH alone, may name an encrypted stream clear
 * voice and play its ciphertext, and after a missed EOT and LSF frame the next transmission (encrypted, or on another
 * CAN) plays under the last one's fields; neither is speech to credit. Credit resumes once an LSF is checked again.
 * Returns 1 for checked speech: any checked-speech credit belongs behind it.
 */
static int
m17_note_received_speech(const dsd_opts* opts, dsd_state* state) {
    if (s_m17_network_frame != 0) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && DSD_SYNC_IS_M17(call.protocol) && dsd_call_state_update_media(state, 0U, 1, 0.0) > 0) {
            dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
        }
    }
    return m17_link_setup_vouched(state);
}

/* Decoded Codec2 voice plays through the digital voice output the other modes use (issue #658): the adapter runs the
   shared high-pass and gain, then the mixers apply the slot 1 switch, mute, channel count and sample format. The WAVs
   consume the same chained samples.
   M17 is outside talkgroup policy, so it settles its own gates here: an encrypted stream plays only once decrypted, and
   only a CAN the filter allows plays. @p nsam is the decoder's real output: 160 samples per 3200 frame, 320 at 1600.
   What plays is then decoded, decrypted, admitted speech of a confirmed stream; the encoder's own transmission, decoded
   back for its monitor, is not received speech: it plays at the level it was sent at, on the chain's monitor stage,
   and teaches the receive slot nothing (issue #518). */
static void
m17_play_codec2_voice(const dsd_opts* opts, dsd_state* state, const short* samples, size_t nsam) {
    if ((state->m17_enc != 0 && state->m17_payload_decrypted == 0U) || !m17_can_matches_state(state)) {
        return;
    }
    static const dsd_voice_frame_info k_received = {(uint8_t)DSD_VOICE_MEDIA_SPEECH, 1U, 1U, 0U};
    static const dsd_voice_frame_info k_tx_monitor = {(uint8_t)DSD_VOICE_MEDIA_TX_MONITOR, 1U, 1U, 0U};
    if (!s_m17_monitoring_local_tx) {
        /* Received speech Codec2 decoded marks a network call's media (m17_note_received_speech()), and is the scan's
           voice credit (issue #890) only as checked speech: a checked LSF bound its type, encryption and CAN, and no
           clean LICH has disputed it since. The media
           mark before the payload is decoded, which a build without Codec2 makes too, is no credit. */
        const int checked_speech = m17_note_received_speech(opts, state);
        if (checked_speech && dsd_scan_uses_checked_media(opts, state)) {
            (void)dsd_call_state_note_checked_media(state, 0U, DSD_SYNC_M17_STR_POS, 0.0);
        }
    }
    dsd_audio_play_decoded_pcm16(opts, state, samples, nsam, s_m17_monitoring_local_tx ? &k_tx_monitor : &k_received);
}
#endif

static void
M17processCodec2_1600(const dsd_opts* opts, dsd_state* state, const uint8_t* payload, uint16_t frame_number) {

    unsigned char voice1[8];
    unsigned char voice2[8];
    m17_unpack_voice_octets(payload, voice1, voice2);

    (void)state->m17_enc;

    if (opts->payload == 1) {
        m17_print_codec_line("\n CODEC2: ", voice1);
        DSD_FPRINTF(stderr, " (1600)");
        m17_print_codec_line("\n A_DATA: ", voice2); //arbitrary data
    }

#ifdef USE_CODEC2
    /* A state with no decoder (its creation failed, or a session's cleanup destroyed it) plays no voice. */
    if (state->codec2_1600 != NULL) {
        const size_t nsam = 320;
        /* Use fixed-size stack buffers to avoid per-frame heap churn */
        short samp1[320];
        codec2_decode(state->codec2_1600, samp1, voice1);
        m17_play_codec2_voice(opts, state, samp1, nsam);
    }

#endif

    //handle arbitrary data
    uint8_t adata[9];
    adata[0] = 0x89; //set so pkt decoder will rip these out as just utf-8 chars
    for (int i = 0; i < 8; i++) {
        adata[i + 1] = (unsigned char)convert_bits_into_output(&payload[((size_t)i * 8) + 64], 8);
    }

    if (m17_any_nonzero_octets(adata + 1, 8)) {
        DSD_FPRINTF(stderr, "\n");                 //linebreak
        decodeM17PKT(opts, state, NULL, adata, 9); //decode Arbitrary Data as UTF-8
    }

    /* The group being assembled is decoder scratch: it lives in the M17 extension, never in what frontends copy. With
       no extension (out of memory) the group is not assembled. */
    m17_state_ext* ext = m17_ext_st(state);
    if (ext == NULL) {
        return;
    }
    uint8_t aggregate[49];
    DSD_MEMSET(aggregate, 0, sizeof(aggregate));
    const int assembled = m17_stream_1600_arbitrary_assemble(ext->adata.data, &ext->adata.mask, &ext->adata.group,
                                                             frame_number, (const uint8_t*)voice2, aggregate);
    if (assembled > 0 && m17_any_nonzero_octets(aggregate + 1, 48)) {
        DSD_FPRINTF(stderr, "\n");
        decodeM17PKT(opts, state, NULL, aggregate, 49);
    }
}

static void
// cppcheck-suppress constParameterPointer ; state is mutable when USE_CODEC2 stages the decoded voice for output
M17processCodec2_3200(const dsd_opts* opts, dsd_state* state, const uint8_t* payload) {
    unsigned char voice1[8];
    unsigned char voice2[8];
    m17_unpack_voice_octets(payload, voice1, voice2);

    (void)state->m17_enc;

    if (opts->payload == 1) {
        m17_print_codec_line("\n CODEC2: ", voice1);
        DSD_FPRINTF(stderr, " (3200)");
        m17_print_codec_line("\n CODEC2: ", voice2);
        DSD_FPRINTF(stderr, " (3200)");
    }

#ifdef USE_CODEC2
    const size_t nsam = 160;

    /* Use fixed-size stack buffers to avoid per-frame heap churn */
    short samp1[160];
    short samp2[160];

    /* A state with no decoder (its creation failed, or a session's cleanup destroyed it) plays no voice. */
    if (state->codec2_3200 == NULL) {
        return;
    }
    codec2_decode(state->codec2_3200, samp1, voice1);
    codec2_decode(state->codec2_3200, samp2, voice2);

    m17_play_codec2_voice(opts, state, samp1, nsam);
    m17_play_codec2_voice(opts, state, samp2, nsam);

#endif
}

static void
M17printStreamBits(const uint8_t* trellis_buf) {
    DSD_FPRINTF(stderr, "\n STREAM: ");
    for (int i = 0; i < 18; i++) {
        DSD_FPRINTF(stderr, "[%02X]", (uint8_t)convert_bits_into_output(&trellis_buf[((size_t)i * 8)], 8));
    }
}

static void
M17printSignatureBits(const uint8_t* trellis_buf) {
    DSD_FPRINTF(stderr, "\n SIG: ");
    for (int i = 2; i < 18; i++) {
        DSD_FPRINTF(stderr, "[%02X]", (uint8_t)convert_bits_into_output(&trellis_buf[((size_t)i * 8)], 8));
    }
}

static void
M17verifyCollectedSignature(dsd_state* state) {
    if (state->m17_signature_complete == 0U
        || state->m17_signature_verification_status != M17_SIGNATURE_VERIFY_NOT_RUN) {
        return;
    }

    if (state->m17_signature_public_key_loaded == 0U) {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_NO_PUBLIC_KEY;
        DSD_FPRINTF(stderr, " NO PUBKEY;");
        return;
    }

    const int verify_rc = dsd_ecdsa_p256_verify_digest(state->m17_signature_digest, sizeof(state->m17_signature_digest),
                                                       state->m17_signature_public_key, state->m17_signature);
    if (verify_rc == 1) {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_VALID;
        DSD_FPRINTF(stderr, " VERIFIED;");
    } else if (verify_rc == 0) {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_INVALID;
        DSD_FPRINTF(stderr, " VERIFY FAIL;");
    } else {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_ERROR;
        DSD_FPRINTF(stderr, " VERIFY ERR;");
    }
}

/* Whether @p frame_number is one of the four signature frames of a voice stream that advertises a signature (M17 spec
   2.0.11, Signature Generation and Transmission): its payload is a signature chunk, never voice. */
static int
m17_is_signature_frame(const dsd_state* state, uint16_t frame_number) {
    return state->m17_signature_advertised != 0U && m17_stream_signature_frame_index(frame_number) >= 0
           && (state->m17_str_dt == 2U || state->m17_str_dt == 3U);
}

/* Whether @p frame_number (its end bit either way) is in the signature range of a voice stream that advertises a
   signature: 0x7FFC to 0x7FFF. Signature use takes those four numbers from the voice (M17 spec 2.0.11, Digital
   Signatures: it shortens the stream by four frames, and the signature frames are numbered 0x7FFC, 0x7FFD, 0x7FFE and
   0xFFFF), so no frame there is voice: one that is no signature chunk (m17_is_signature_frame()) is malformed. */
static int
m17_in_signature_range(const dsd_state* state, uint16_t frame_number) {
    return state->m17_signature_advertised != 0U && (state->m17_str_dt == 2U || state->m17_str_dt == 3U)
           && (uint16_t)(frame_number & M17_STREAM_FRAME_COUNTER_MAX) >= M17_STREAM_SIGNATURE_FN0;
}

/* Whether every voice frame of the stream entered the digest once and in order, from frame 0. A voice frame lost at the
   very end, just before the signature frames, cannot be told from the stream's end (the signature frames carry their
   own numbers): such a stream is judged, and fails. */
static int
m17_signature_voice_complete(const dsd_state* state) {
    return state->m17_signature_voice_next != 0U && state->m17_signature_voice_gap == 0U;
}

static void
m17_signature_note_incomplete(dsd_state* state) {
    if (state->m17_signature_advertised != 0U
        && state->m17_signature_verification_status == M17_SIGNATURE_VERIFY_NOT_RUN) {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_INCOMPLETE;
        DSD_FPRINTF(stderr, " SIG INCOMPLETE;");
    }
}

/* A network stream that advertises a signature (issue #890: M17 signatures are not verified on network streams): its
   verdict is set as soon as its link setup is, so however the stream ends no over-the-air verdict is given. */
static void
m17_signature_note_not_over_network(dsd_state* state) {
    if (state->m17_signature_verification_status == M17_SIGNATURE_VERIFY_NOT_RUN) {
        state->m17_signature_verification_status = M17_SIGNATURE_VERIFY_NOT_OVER_NETWORK;
        DSD_FPRINTF(stderr, " SIG NOT VERIFIED OVER NETWORK;");
    }
}

/* The transmission ended (a stream frame's EOS bit, an IP EOT): a signature not judged by now is incomplete, and the
   next transmission starts with nothing of this one (m17_retire_if_ended()). */
static void
m17_signature_end_transmission(dsd_state* state) {
    m17_signature_note_incomplete(state);
    state->m17_tx_ended = 1U;
}

/* At an RF stream, LSF, packet or BERT frame: the transmission before it ended (its EOS, or its packet's end), and no
   EOT marker came between, so all of it is dropped before this frame counts toward its own (m17_confirm_reset(), the
   one boundary): nothing of it, its link setup, the raw LSF bits and LICH chunks, its packet, signature or text, is
   ever combined with this transmission's. One acquired from its LICH alone then plays nothing, earns no media and
   publishes nothing until its own LSF applies. Until this frame the ended transmission's evidence stands, so the EOT
   marker that follows an EOS or a packet is still recognized (issue #890). */
static void
m17_retire_if_ended(dsd_state* state) {
    if (state->m17_tx_ended != 0U) {
        m17_confirm_reset(state);
    }
}

void
m17_end_session(dsd_state* state) {
    if (state != NULL) {
        /* The lost-end fallback goes with the ended-stream table it stands in for (dsd_state_ext_free_all() follows). */
        state->m17_ip_ended_lost = 0U;
    }
}

void
m17_note_transmission_end(dsd_state* state) {
    if (state != NULL) {
        m17_signature_end_transmission(state);
    }
}

static int
M17collectSignaturePayload(dsd_state* state, const uint8_t* payload_bytes, const uint8_t* trellis_buf,
                           uint16_t frame_number) {
    if (!m17_is_signature_frame(state, frame_number)) {
        return 0;
    }

    struct m17_signature_collector collector;
    DSD_MEMCPY(collector.signature, state->m17_signature, sizeof(collector.signature));
    collector.received_mask = state->m17_signature_received_mask;
    collector.complete = state->m17_signature_complete;
    collector.bad_sequence = state->m17_signature_bad_sequence;

    const int collected = m17_signature_collector_push(&collector, frame_number, payload_bytes);
    DSD_MEMCPY(state->m17_signature, collector.signature, sizeof(state->m17_signature));
    state->m17_signature_received_mask = collector.received_mask;
    state->m17_signature_complete = collector.complete;
    state->m17_signature_bad_sequence = collector.bad_sequence;

    M17printSignatureBits(trellis_buf);
    if (collected < 0) {
        DSD_FPRINTF(stderr, " SEQUENCE ERR;");
    }
    if (collected > 0 && m17_signature_voice_complete(state)) {
        DSD_FPRINTF(stderr, " COMPLETE;");
        M17verifyCollectedSignature(state);
    } else if (m17_stream_signature_frame_index(frame_number) == 3) {
        /* The last chunk is the end: a set or a voice run still missing something is never judged. */
        m17_signature_note_incomplete(state);
    }
    return 1;
}

/* Count an RF stream frame's payload into the digest (M17 spec 2.0.11, Message Digest Algorithm for Voice Streams: XOR
   the payload in, rotate left one byte, frame by frame from frame 0): every voice frame before the signature frames, in
   order. Any other frame number (frames lost, or one played again) makes the signature incomplete
   (m17_signature_voice_complete()). A network stream has no digest (its signature is not verified). The digest is kept whether or not the signature is advertised yet: a transmission
   whose LSF frame was lost learns it from a LICH rebuild later, and the digest covers the stream from its start. */
static void
M17updateSignatureDigest(dsd_state* state, const uint8_t* payload_bytes, uint16_t payload_frame_number) {
    if (payload_frame_number >= M17_STREAM_SIGNATURE_FN0) {
        /* A frame numbered in the signature range that was not taken as a signature chunk (the stream was not known to
           be signed yet): no signed stream's voice has that number, and the digest never covers it, so a signature
           learned later is incomplete. */
        state->m17_signature_voice_gap = 1U;
        return;
    }
    if (payload_frame_number != state->m17_signature_voice_next) {
        /* A frame lost, or one played again (a repeated frame number: the digest takes it once, yet it plays): either
           way the verdict would not cover all the audio played, so the signature is incomplete. */
        state->m17_signature_voice_gap = 1U;
        if (payload_frame_number < state->m17_signature_voice_next) {
            return;
        }
    } else {
        m17_signature_digest_update(state->m17_signature_digest, payload_bytes);
    }
    state->m17_signature_voice_next = (uint16_t)(payload_frame_number + 1U);
}

static void
M17processStreamPayloadBits(const dsd_opts* opts, dsd_state* state, const uint8_t* processed_payload,
                            uint16_t payload_frame_number) {
    switch (state->m17_str_dt) {
        case 2: M17processCodec2_3200(opts, state, processed_payload); break;
        case 3: M17processCodec2_1600(opts, state, processed_payload, payload_frame_number); break;
        case 1: DSD_FPRINTF(stderr, " DATA;"); break;
        case 0: DSD_FPRINTF(stderr, "  RES;"); break;
        default: break;
    }
}

static void
m17_mark_stream_media(const dsd_opts* opts, dsd_state* state) {
    if (state->m17_str_dt != 2U && state->m17_str_dt != 3U) {
        return;
    }
    if (!m17_confirm_is_confirmed(state)) {
        /* Nothing in this transmission has cleared a CRC yet, so there is no reason to believe
         * the callsign or the audio behind it. Opening a call here is what put invented M17
         * identity on screen under AUTO (#399). */
        return;
    }
    dsd_call_snapshot call;
    if (!(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
          && DSD_SYNC_IS_M17(call.protocol))) {
        int protocol = DSD_SYNC_IS_M17(state->synctype) ? state->synctype : DSD_SYNC_M17_STR_POS;
        const dsd_call_observation observation = {
            .protocol = protocol,
            .slot = 0U,
            .kind = DSD_CALL_KIND_VOICE,
        };
        (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    }
    (void)dsd_call_state_update_media(state, 0U, 1, 0.0);
    dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
}

/**
 * @brief Whether a stream frame's payload may be turned into audio.
 *
 * Over the air, held behind the same evidence as the call record: an unconfirmed stream is an
 * alternating run that reached the LICH, and playing it is the audible half of the false
 * detection (#399). A network frame reaches here only when its own CRC passed and its link setup applied
 * (m17_ip_take_stream_frame()), which is its check. Data and reserved stream types still print.
 */
static int
m17_stream_payload_may_play(const dsd_state* state, int network) {
    if (network != 0 || (state->m17_str_dt != 2U && state->m17_str_dt != 3U)) {
        return 1;
    }
    return m17_confirm_is_confirmed(state);
}

/* A stream frame's part in the signature: 1 when it is consumed, never voice. Every frame that may reach playback in a
   signed RF stream is either counted into the digest or leaves the signature incomplete. Over the air a signature
   chunk is collected, and a frame in the signature range that is no chunk (0x7FFF without the end bit, 0xFFFC to
   0xFFFE) is consumed and leaves the signature incomplete; every other frame enters the digest. M17 signatures are not
   verified on network streams (issue #890): no digest and no collection; a frame in the signature range is still no
   voice, so it is consumed. */
static int
m17_stream_signature_step(dsd_state* state, const uint8_t* payload_bytes, const uint8_t* trellis_buf,
                          uint16_t frame_number, int network) {
    if (network == 0) {
        if (M17collectSignaturePayload(state, payload_bytes, trellis_buf, frame_number) != 0) {
            return 1;
        }
        if (m17_in_signature_range(state, frame_number)) {
            state->m17_signature_voice_gap = 1U;
            DSD_FPRINTF(stderr, " SIG FRAME ERR;");
            return 1;
        }
        M17updateSignatureDigest(state, payload_bytes, (uint16_t)(frame_number & M17_STREAM_FRAME_COUNTER_MAX));
        return 0;
    }
    if (!m17_in_signature_range(state, frame_number)) {
        return 0;
    }
    m17_signature_note_not_over_network(state);
    return 1;
}

/* @p network: an IP stream frame (whose CRC passed); 0 for RF. */
static int
m17_dispatch_stream_payload_internal(const dsd_opts* opts, dsd_state* state, const uint8_t* payload,
                                     uint16_t frame_number, uint8_t* processed_payload, int network) {
    if (opts == NULL || state == NULL || payload == NULL || processed_payload == NULL) {
        return M17_STREAM_INVALID;
    }

    uint8_t payload_bytes[M17_SIGNATURE_DIGEST_BYTES];
    uint8_t trellis_buf[M17_STREAM_TYPE1_FLUSH_BITS];
    DSD_MEMSET(payload_bytes, 0, sizeof(payload_bytes));
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));
    DSD_MEMSET(processed_payload, 0, M17_STREAM_PAYLOAD_BITS);
    // payload spans M17_STREAM_PAYLOAD_BITS elements by contract.
    dsd_pack_bits_to_bytes(payload, M17_STREAM_PAYLOAD_BITS, payload_bytes, sizeof(payload_bytes),
                           sizeof(payload_bytes));
    m17_stream_build_type1_bits(frame_number, payload, trellis_buf);

    const uint16_t payload_frame_number = (uint16_t)(frame_number & M17_STREAM_FRAME_COUNTER_MAX);
    if (m17_stream_signature_step(state, payload_bytes, trellis_buf, frame_number, network)) {
        return M17_STREAM_SIGNATURE_CONSUMED;
    }

    if (!m17_can_matches_state(state)) {
        DSD_FPRINTF(stderr, " CAN Filtered;");
        return M17_STREAM_CAN_FILTERED;
    }

    const int payload_ready = m17_decrypt_stream_payload(state, frame_number, payload, processed_payload);
    if (payload_ready == 0) {
        DSD_FPRINTF(stderr, " *Encrypted*");
        return M17_STREAM_ENCRYPTED_LOCKED;
    }

    const uint8_t old_payload_decrypted = state->m17_payload_decrypted;
    state->m17_payload_decrypted = (state->m17_enc != 0U) ? 1U : 0U;
    /* Over the air the media mark is the call's; a network frame's media comes from the speech decoded, never from the
       datagram alone. */
    if (network == 0) {
        m17_mark_stream_media(opts, state);
    }
    if (m17_stream_payload_may_play(state, network)) {
        M17processStreamPayloadBits(opts, state, processed_payload, payload_frame_number);
    }
    const int result = (state->m17_enc != 0U) ? M17_STREAM_ENCRYPTED_DISPATCHED : M17_STREAM_CLEAR_DISPATCHED;
    state->m17_payload_decrypted = old_payload_decrypted;

    if (opts->payload == 1 && state->m17_str_dt < 2) {
        M17printStreamBits(trellis_buf);
    }
    return result;
}

int
m17_dispatch_stream_payload(const dsd_opts* opts, dsd_state* state, const uint8_t* payload, uint16_t frame_number,
                            uint8_t* processed_payload) {
    return m17_dispatch_stream_payload_internal(opts, state, payload, frame_number, processed_payload, 0);
}

/* Whether a parsed LSF's fields can be used at all (the reasons it cannot are logged). */
static int
m17_lsf_result_usable(const struct m17_lsf_result* res) {
    if (res->rs != 0U) {
        LOG_INFO_CONT(" Unknown LSF TYPE;");
        return 0;
    }
    if (res->type_reserved_valid == 0U) {
        LOG_INFO_CONT(" Reserved LSF TYPE fields;");
        return 0;
    }
    if (res->dst_is_valid == 0U) {
        LOG_INFO_CONT(" Invalid DST address;");
        return 0;
    }
    if (res->src_is_valid == 0U) {
        LOG_INFO_CONT(" Invalid SRC address for transmitting station;");
        return 0;
    }
    return 1;
}

int
m17_apply_lsf_result(dsd_state* state, const struct m17_lsf_result* res) {
    if (state == NULL || res == NULL) {
        return -1;
    }
    if (!m17_lsf_result_usable(res)) {
        return 0;
    }

    M17decodeLSFFields(state, res);
    M17logLSFSummary(res);
    M17storeLSFMeta(state, res);
    return 1;
}

static void
M17prepareStream(const dsd_opts* opts, dsd_state* state, const uint8_t* m17_bits) {

    int i, k, x;
    uint8_t m17_punc[275]; //25 * 11 = 275
    DSD_MEMSET(m17_punc, 0, sizeof(m17_punc));
    for (i = 0; i < 272; i++) {
        m17_punc[i] = m17_bits[i + 96];
    }

    //depuncture the bits
    uint8_t m17_depunc[300]; //25 * 12 = 300
    DSD_MEMSET(m17_depunc, 0, sizeof(m17_depunc));
    k = 0;
    x = 0;
    for (i = 0; i < 25; i++) {
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = m17_punc[x++];
        m17_depunc[k++] = 0;
    }

    //setup the convolutional decoder
    uint8_t temp[300];
    uint8_t m_data[28];
    uint8_t trellis_buf[144];
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));
    DSD_MEMSET(temp, 0, sizeof(temp));
    DSD_MEMSET(m_data, 0, sizeof(m_data));

    for (i = 0; i < 296; i++) {
        temp[i] = m17_depunc[i] << 1;
    }

    CNXDNConvolution_start_m17();
    for (i = 0; i < 148; i++) {
        const uint8_t s0 = temp[((size_t)2 * i)];
        const uint8_t s1 = temp[((size_t)2 * i) + 1];

        CNXDNConvolution_decode(s0, s1);
    }

    CNXDNConvolution_chainback(m_data, 144);

    //144/8 = 18, last 4 (144-148) are trailing zeroes
    DSD_UNPACK_ARRAY_TO_BITS(m_data, trellis_buf, 18);

    //load m_data into bits for either data packets or voice packets
    uint8_t payload[128];
    DSD_MEMSET(payload, 0, sizeof(payload));

    uint16_t stream_frame_number = 0U;
    (void)m17_stream_parse_type1_bits(trellis_buf, &stream_frame_number, payload);
    const uint8_t end = (uint8_t)((stream_frame_number & M17_STREAM_FRAME_END_MASK) != 0U);
    const uint16_t fn = (uint16_t)(stream_frame_number & M17_STREAM_FRAME_COUNTER_MAX);

    m17_store_current_aes_counter(state, stream_frame_number);

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " FSN: %05d", fn);
    }

    if (end == 1) {
        DSD_FPRINTF(stderr, " END;");
    }

    uint8_t processed_payload[M17_STREAM_PAYLOAD_BITS];
    (void)m17_dispatch_stream_payload((const dsd_opts*)opts, state, payload, stream_frame_number, processed_payload);
    // The stream frame's end-of-stream flag is an over-the-air terminator: it lets the event
    // layer keep an audible epoch whose LSF never decoded, where EXPLICIT would read as a retune.
    if (end != 0U) {
        m17_stream_end_of_stream(opts, state);
    }
}

void
m17_stream_end_of_stream(const dsd_opts* opts, dsd_state* state) {
    m17_end_call(opts, state, DSD_CALL_END_TERMINATOR, 0);
    /* The EOS is the transmission's end: the next one starts its own signature even when no EOT marker or LSF frame
       comes between (a missed marker, a stream joined late). */
    m17_signature_end_transmission(state);
}

int
processM17STR(dsd_opts* opts, dsd_state* state) {

    int i;
    uint8_t dbuf[384];         //384-bit frame - 16-bit (8 symbol) sync pattern (184 dibits)
    uint8_t m17_rnd_bits[368]; //368 bits that are still scrambled (randomized)
    uint8_t m17_int_bits[368]; //368 bits that are still interleaved
    uint8_t m17_bits[368];     //368 bits that have been de-interleaved and de-scramble
    uint8_t lich_bits[96];
    int lich_err = -1;

    DSD_MEMSET(dbuf, 0, sizeof(dbuf));
    DSD_MEMSET(m17_rnd_bits, 0, sizeof(m17_rnd_bits));
    DSD_MEMSET(m17_int_bits, 0, sizeof(m17_int_bits));
    DSD_MEMSET(m17_bits, 0, sizeof(m17_bits));
    DSD_MEMSET(lich_bits, 0, sizeof(lich_bits));

    /* The LICH and the payload are interleaved over the whole frame and decode only once it is read. A carrier
       boundary that moved the carrier count meanwhile (issue #575) left the rest of it another carrier's, and an input
       interruption that cut it (a Signal search left the frame, or a live read gave up on a stalled input) left the
       rest erasures getSymbol() stood in, which the LICH's Golay blocks can take for codewords and the Viterbi decode
       for a frame number with its end flag set. So did the input's end inside it (a symbol or binary capture's end,
       shutdown, a fallback to another input: dsd_state_note_input_end()), and a symbol clock restart inside its read
       (a stream flush: the frame is split between two receptions, issue #890). Either way the frame is dropped, as on
       a sync loss: no LICH chunk, no evidence and no wait, no voice and no end of the call, and RF continuity breaks
       there (m17_rf_frame_cut()). */
    const uint32_t carrier_seq = state->carrier_seq;
    const uint32_t epoch_at_start = state->symbol_clock_epoch;

    //load dibits into dibit buffer
    for (i = 0; i < 184; i++) {
        dbuf[i] = (uint8_t)get_dibit_and_analog_signal(opts, state, NULL);
    }
    dsd_state_note_input_end(state, dsd_exitflag_load() == 1);
    if (dsd_state_frame_read_lost(state, carrier_seq) || state->symbol_clock_epoch != epoch_at_start) {
        m17_rf_frame_cut(state);
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }
    /* RF continuity (issue #890; the extension is made here on a stream's first frame, so a late entry's LICH can be
       measured). */
    m17_state_ext* const rf = m17_ext_st(state);
    m17_rf_frame_check(state, rf);
    m17_rf_frame_record(state, rf);

    m17_confirm_begin_frame(state);

    //convert dbuf into a bit array
    for (i = 0; i < 184; i++) {
        m17_rnd_bits[i * 2 + 0] = (dbuf[i] >> 1) & 1;
        m17_rnd_bits[i * 2 + 1] = (dbuf[i] >> 0) & 1;
    }

    //descramble the frame
    for (i = 0; i < 368; i++) {
        m17_int_bits[i] = (m17_rnd_bits[i] ^ m17_scramble[i]) & 1;
    }

    //deinterleave the bit array using Quadratic Permutation Polynomial
    //function π(x) = (45x + 92x^2 ) mod 368
    for (i = 0; i < 368; i++) {
        const int x = ((45 * i) + (92 * i * i)) % 368;
        m17_bits[i] = m17_int_bits[x];
    }

    for (i = 0; i < 96; i++) {
        lich_bits[i] = m17_bits[i];
    }

    //check lich first, and handle LSF chunk and completed LSF
    lich_err = m17_process_lich(state, opts, lich_bits);

    if (lich_err == 0) {
        /* Four Golay(24,12) blocks clearing at once is real evidence, but not proof: extended
         * Golay accepts enough random words that a clean LICH still turns up on noise, so it
         * has to repeat before the decoder acts on the stream (#399). */
        m17_confirm_note_evidence(opts, state, M17_EVIDENCE_WEAK);
        /* A clean LICH in a row with the frame's before it (the pair that confirms on its own, M17_CONFIRM_WEAK_OBSERVES)
           is activity too: anonymous until a checked LSF binds the transmission (m17_report_scan_activity()). */
        if (state->m17_confirm_weak_streak >= M17_CONFIRM_WEAK_OBSERVES) {
            m17_report_scan_activity(opts, state, 0);
        }
        M17prepareStream(opts, state, m17_bits);
    }
    m17_confirm_end_frame(state);

    //ending linebreak
    DSD_FPRINTF(stderr, "\n");

    return (lich_err == 0 || m17_confirm_is_confirmed(state)) ? 1 : 0;
} //end processM17STR

static void
m17_capture_soft_symbols(dsd_opts* opts, dsd_state* state, float* soft_symbols) {
    soft_symbol_frame_begin(state);
    for (int i = 0; i < 184; i++) {
        (void)getDibitAndSoftSymbol(opts, state, &soft_symbols[i]);
    }
}

static void
m17_soft_bits_from_symbols(const float* soft_symbols, const dsd_state* state, uint16_t* soft_bits) {
    uint16_t soft_rnd[368];
    uint16_t soft_int[368];

    for (int i = 0; i < 184; i++) {
        soft_rnd[i * 2 + 0] = soft_symbol_to_viterbi_cost(soft_symbols[i], state, 0);
        soft_rnd[i * 2 + 1] = soft_symbol_to_viterbi_cost(soft_symbols[i], state, 1);
    }

    for (int i = 0; i < 368; i++) {
        soft_int[i] = m17_scramble[i] ? (uint16_t)(0xFFFFU - soft_rnd[i]) : soft_rnd[i];
    }

    for (int i = 0; i < 368; i++) {
        const int x = ((45 * i) + (92 * i * i)) % 368;
        soft_bits[i] = soft_int[x];
    }
}

static void
m17_soft_depuncture_p1(const uint16_t* soft_bits, uint16_t* depunc) {
    int bit_index = 0;
    for (int i = 0; i < 488; i++) {
        if (m17_puncture_pattern_1[i % M17_PUNCTURE_P1_LEN] == 1) {
            depunc[i] = soft_bits[bit_index++];
        } else {
            depunc[i] = 0x7FFF;
        }
    }
}

static void
m17_read_payload_randomized_bits(dsd_opts* opts, dsd_state* state, uint8_t* out_bits) {
    uint8_t dbuf[M17_PAYLOAD_SYMBOLS];
    DSD_MEMSET(dbuf, 0, sizeof(dbuf));
    for (int i = 0; i < M17_PAYLOAD_SYMBOLS; i++) {
        dbuf[i] = (uint8_t)get_dibit_and_analog_signal(opts, state, NULL);
    }

    for (int i = 0; i < M17_PAYLOAD_SYMBOLS; i++) {
        out_bits[i * 2 + 0] = (dbuf[i] >> 1) & 1U;
        out_bits[i * 2 + 1] = (dbuf[i] >> 0) & 1U;
    }
}

void
m17_depuncture_p2_hard(const uint8_t* punctured, uint8_t* depunc, int depunc_bits) {
    if (punctured == NULL || depunc == NULL || depunc_bits < 0) {
        return;
    }
    int bit_in = 0;
    for (int i = 0; i < depunc_bits; i++) {
        if (m17_puncture_pattern_2[i % M17_PUNCTURE_P2_LEN] == 1U && bit_in < M17_PAYLOAD_BITS) {
            depunc[i] = punctured[bit_in++];
        } else {
            depunc[i] = 0U;
        }
    }
}

void
m17_decode_bert_payload_bits(const uint8_t* m17_bits, uint8_t* bert_bits) {
    if (m17_bits == NULL || bert_bits == NULL) {
        return;
    }
    uint8_t depunc[M17_BERT_TYPE2_BITS];
    uint8_t temp[M17_BERT_TYPE2_BITS];
    uint8_t m_data[25];
    uint8_t decoded_bits[200];
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(temp, 0, sizeof(temp));
    DSD_MEMSET(m_data, 0, sizeof(m_data));
    DSD_MEMSET(decoded_bits, 0, sizeof(decoded_bits));
    DSD_MEMSET(bert_bits, 0, M17_BERT_PAYLOAD_BITS);

    m17_depuncture_p2_hard(m17_bits, depunc, M17_BERT_TYPE2_BITS);
    for (int i = 0; i < M17_BERT_TYPE2_BITS; i++) {
        temp[i] = depunc[i] << 1U;
    }

    CNXDNConvolution_start_m17();
    for (int i = 0; i < (M17_BERT_PAYLOAD_BITS + M17_BERT_FLUSH_BITS); i++) {
        const uint8_t s0 = temp[((size_t)2 * i)];
        const uint8_t s1 = temp[((size_t)2 * i) + 1];
        CNXDNConvolution_decode(s0, s1);
    }
    CNXDNConvolution_chainback(m_data, M17_BERT_PAYLOAD_BITS);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, decoded_bits, (int)sizeof(m_data));
    DSD_MEMCPY(bert_bits, decoded_bits, M17_BERT_PAYLOAD_BITS);
}

static void
m17_load_bert_rx_state(const dsd_state* state, m17_prbs9_rx_state* rx) {
    m17_prbs9_rx_init(rx, state->m17_bert_lfsr);
    rx->lock_count = state->m17_bert_lock_count;
    rx->window_bits = state->m17_bert_window_bits;
    rx->window_errors = state->m17_bert_window_errors;
    rx->total_bits = state->m17_bert_bits;
    rx->total_errors = state->m17_bert_errors;
    rx->resync_count = state->m17_bert_resyncs;
    rx->locked = state->m17_bert_locked;
}

static void
m17_store_bert_rx_state(dsd_state* state, const m17_prbs9_rx_state* rx) {
    state->m17_bert_lfsr = rx->lfsr;
    state->m17_bert_lock_count = rx->lock_count;
    state->m17_bert_window_bits = rx->window_bits;
    state->m17_bert_window_errors = rx->window_errors;
    state->m17_bert_bits = rx->total_bits;
    state->m17_bert_errors = rx->total_errors;
    state->m17_bert_resyncs = rx->resync_count;
    state->m17_bert_locked = rx->locked;
}

void
m17_process_bert_payload(const dsd_opts* opts, dsd_state* state, const uint8_t* bert_bits) {
    if (opts == NULL || state == NULL || bert_bits == NULL) {
        return;
    }
    m17_prbs9_rx_state rx;
    m17_load_bert_rx_state(state, &rx);

    const uint32_t prev_bits = rx.total_bits;
    const uint32_t prev_errors = rx.total_errors;
    const uint32_t prev_resyncs = rx.resync_count;
    for (int i = 0; i < M17_BERT_PAYLOAD_BITS; i++) {
        (void)m17_prbs9_rx_push_bit(&rx, bert_bits[i]);
    }
    m17_store_bert_rx_state(state, &rx);

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " BERT: %s bits:%u +%u errors:%u +%u resync:%u", rx.locked ? "LOCK" : "SYNCING",
                    rx.total_bits, rx.total_bits - prev_bits, rx.total_errors, rx.total_errors - prev_errors,
                    rx.resync_count - prev_resyncs);
    }
}

int
processM17BRT(dsd_opts* opts, dsd_state* state) {
    uint8_t m17_rnd_bits[M17_PAYLOAD_BITS];
    uint8_t m17_bits[M17_PAYLOAD_BITS];
    uint8_t bert_bits[M17_BERT_PAYLOAD_BITS];
    DSD_MEMSET(m17_rnd_bits, 0, sizeof(m17_rnd_bits));
    DSD_MEMSET(m17_bits, 0, sizeof(m17_bits));
    DSD_MEMSET(bert_bits, 0, sizeof(bert_bits));

    /* A frame a carrier boundary split (issue #575) or an input interruption cut (a Signal search left it, or a live
       read gave up on a stalled input) counts no bits, errors or lock: the rest of it is another carrier's or erasures
       the reader stood in. It is dropped, as on a sync loss. */
    const uint32_t carrier_seq = state->carrier_seq;
    m17_read_payload_randomized_bits(opts, state, m17_rnd_bits);
    if (dsd_state_frame_read_lost(state, carrier_seq)) {
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }

    /* A test transmission that follows a decoded EOS is the next transmission (issue #890). */
    m17_retire_if_ended(state);
    m17_confirm_begin_frame(state);
    m17_payload_decode_bits(m17_rnd_bits, m17_bits);
    m17_decode_bert_payload_bits(m17_bits, bert_bits);
    m17_process_bert_payload(opts, state, bert_bits);

    /* A BERT frame carries no CRC, so a PRBS9 lock is the only thing here that can tell a real
     * test transmission from the alternating run that reaches this matcher on noise (#399). */
    const int locked = state->m17_bert_locked != 0U;
    if (locked) {
        /* A test transmission: no traffic to a typed m17 scan row, and no call for trunk scan (issue #890 F3). */
        m17_confirm_note_evidence(opts, state, M17_EVIDENCE_TEST);
    }
    m17_confirm_end_frame(state);

    DSD_FPRINTF(stderr, "\n");

    return (locked || m17_confirm_is_confirmed(state)) ? 1 : 0;
}

int
m17_finalize_lsf_crc(const dsd_opts* opts, dsd_state* state, const uint8_t* lsf_packed, uint16_t crc_ext) {
    const uint16_t crc_cmp = m17_crc16(lsf_packed, 28);
    const int crc_err = (crc_cmp != crc_ext);
    /* After a decoded EOS or a packet's end the ended transmission goes first, all of it (m17_confirm_reset()): a
       repeat LSF keeps a checked binding only within one transmission. An LSF frame whose CRC passed opens a
       transmission, so it is the same boundary; one that failed is no evidence of a new transmission, and under -F is
       only shown while a checked binding stands (issue #890). Either way no stream frame has been sent yet, so the
       digest starts empty (M17 spec 2.0.11, Digital Signatures; a repeated LSF comes before any stream frame too). */
    m17_retire_if_ended(state);
    if (crc_err == 0) {
        m17_confirm_reset(state);
    } else {
        m17_confirm_reset_signature(state);
    }
    /* Any LSF frame drops whatever was being assembled, as an LSF frame never stands between one packet's chunks; only
       a checked packet-mode LSF frame that M17decodeLSF() applied starts a packet (below). */
    m17_pkt_disarm(state);
    /* The M17 extension is requested once for this LSF frame, and only when its CRC passed (a failed LSF assembles no
       META and arms no packet, so it makes nothing): its META text, its GNSS repeat state and the packet it may start
       all use that one result. An allocation that failed for one is not retried for another, so a packet is never
       armed, nor a position admitted, behind an LSF whose own state could not be made. */
    m17_state_ext* const ext = crc_err == 0 ? m17_ext_st(state) : NULL;
    m17_lsf_carrier rf_carrier = k_m17_rf_carrier;
    rf_carrier.text = ext != NULL ? &ext->text_meta : NULL;
    rf_carrier.ext_given = 1U;
    rf_carrier.ext = ext;
    /* The boundary emptied the raw LSF bits: this frame's own go back in for its decode. */
    (void)dsd_unpack_bytes_to_bits(lsf_packed, M17_LSF_BYTES, state->m17_lsf, sizeof(state->m17_lsf), M17_LSF_BYTES);
    /* TYPE is bytes 12-13; its bit 0 is the packet/stream indicator. Only an LSF whose CRC passed says which. */
    state->m17_lsf_stream_mode = (uint8_t)((crc_err == 0) ? (lsf_packed[13] & 1U) : 0U);

    int applied = 0;
    if (crc_err == 0 || opts->aggressive_framesync == 0) {
        applied = M17decodeLSF(opts, state, crc_err == 0, &rf_carrier);
    }
    if (applied && (lsf_packed[13] & 1U) == 0U) {
        /* The strict RF packet rule (m17_pkt_arm()): its own checked packet-mode link setup, applied (an invalid
           address or reserved TYPE bits leave it unapplied, and nothing armed). */
        m17_pkt_arm(state, ext);
    }

    if (crc_err == 0) {
        /* A CRC-16 over the link setup is proof the preamble that led here was real (#399). Noted once the LSF's
         * call is published: a signal search reads the callsigns and CAN from that call when it hears the
         * confirmation, and this LSF may be the only one the transmission delivers. */
        m17_confirm_note_evidence(opts, state, M17_EVIDENCE_STRONG);
        /* A scan hold only from an LSF M17decodeLSF() applied (issue #890), as M17finalizeLICH() reports: one whose
           TYPE or addresses are unusable binds nothing to the transmission. */
        if (applied) {
            m17_report_scan_activity(opts, state, 0);
        }
    }

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n LSF: ");
        for (int i = 0; i < 30; i++) {
            if (i == 15) {
                DSD_FPRINTF(stderr, "\n      ");
            }
            DSD_FPRINTF(stderr, "[%02X]", lsf_packed[i]);
        }
        DSD_FPRINTF(stderr, " (CRC CHK) E: %04X; C: %04X;", crc_ext, crc_cmp);
    }

    if (crc_err != 0) {
        DSD_FPRINTF(stderr, " CRC ERR");
    }

    return crc_err;
}

static int
m17_decode_lsf_soft_bits(const dsd_opts* opts, dsd_state* state, const uint16_t* m17_soft_bits) {
    if (!state || !m17_soft_bits) {
        return 1;
    }

    uint16_t m17_depunc[M17_LSF_TYPE2_BITS];
    uint8_t lsf_bytes[M17_LSF_BYTES + 1];
    uint8_t lsf_packed[M17_LSF_BYTES];

    DSD_MEMSET(m17_depunc, 0, sizeof(m17_depunc));
    DSD_MEMSET(lsf_bytes, 0, sizeof(lsf_bytes));
    DSD_MEMSET(lsf_packed, 0, sizeof(lsf_packed));

    m17_soft_depuncture_p1(m17_soft_bits, m17_depunc);
    (void)viterbi_decode(lsf_bytes, m17_depunc, M17_LSF_TYPE2_BITS);
    DSD_MEMCPY(lsf_packed, lsf_bytes + 1, M17_LSF_BYTES);

    m17_lich_reset(state);
    DSD_UNPACK_ARRAY_TO_BITS(lsf_packed, state->m17_lsf, M17_LSF_BYTES);

    const uint16_t crc_ext = (uint16_t)((lsf_packed[M17_LSF_LSD_BYTES] << 8) + lsf_packed[M17_LSF_LSD_BYTES + 1]);
    return m17_finalize_lsf_crc(opts, state, lsf_packed, crc_ext);
}

// Decode an RF LSF using captured soft symbols.
int
processM17LSF(dsd_opts* opts, dsd_state* state) {
    float soft_symbols[M17_PAYLOAD_SYMBOLS];
    uint16_t m17_soft_bits[M17_PAYLOAD_BITS];

    DSD_MEMSET(soft_symbols, 0, sizeof(soft_symbols));
    DSD_MEMSET(m17_soft_bits, 0, sizeof(m17_soft_bits));
    /* What an earlier LSF declared says nothing about this transmission's (issue #834). */
    state->m17_lsf_stream_mode = 0U;

    /* An LSF a carrier boundary split (issue #575) or an input interruption cut (a Signal search left it, or a live
       read gave up on a stalled input) decodes nothing: the rest of it is another carrier's or erasures the reader
       stood in, through which the soft Viterbi decode can still clear the CRC and publish and confirm a link setup
       that is not this transmission's. So does a symbol clock restart inside its read (split between two receptions,
       issue #890), whose CRC may still pass. It is dropped, as on a sync loss, before anything of it is published,
       reported or armed. */
    const uint32_t carrier_seq = state->carrier_seq;
    const uint32_t epoch_at_start = state->symbol_clock_epoch;
    m17_capture_soft_symbols(opts, state, soft_symbols);
    /* The input ended inside the frame (a symbol or binary capture's end, a short read, shutdown, a fallback to
       another input): past the end the reader stood in silence or erasures, so the frame counts as cut. */
    dsd_state_note_input_end(state, dsd_exitflag_load() == 1);
    if (dsd_state_frame_read_lost(state, carrier_seq) || state->symbol_clock_epoch != epoch_at_start) {
        /* No checked LSF frame: nothing a packet could be assembled behind (the strict RF packet rule). */
        m17_pkt_disarm(state);
        m17_rf_frame_cut(state);
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }
    /* RF continuity (issue #890), checked without making the extension: an RF LSF frame requests it once, and only
       once its CRC passed (m17_finalize_lsf_crc()); the frame end is recorded with whatever that left. */
    m17_rf_frame_check(state, m17_state_ext_find(state));

    m17_confirm_begin_frame(state);
    m17_soft_bits_from_symbols(soft_symbols, state, m17_soft_bits);
    const int crc_err = m17_decode_lsf_soft_bits(opts, state, m17_soft_bits);
    m17_confirm_end_frame(state);
    m17_rf_frame_record(state, m17_state_ext_find(state));

    DSD_FPRINTF(stderr, "\n");
    /* The CRC is a check this frame actually ran; a transmission already proved by earlier
     * content keeps its verdict while it fades (#419). */
    return (crc_err == 0 || m17_confirm_is_confirmed(state)) ? 1 : 0;
} //end processM17LSF

void
m17_monitor_encoded_lsf(const dsd_opts* opts, dsd_state* state, const uint8_t* m17_rnd_bits) {
    uint8_t m17_bits[M17_PAYLOAD_BITS];
    uint16_t m17_soft_bits[M17_PAYLOAD_BITS];

    DSD_MEMSET(m17_bits, 0, sizeof(m17_bits));
    DSD_MEMSET(m17_soft_bits, 0, sizeof(m17_soft_bits));

    m17_payload_decode_bits(m17_rnd_bits, m17_bits);
    for (size_t i = 0U; i < M17_PAYLOAD_BITS; i++) {
        m17_soft_bits[i] = m17_bits[i] ? 0xFFFFU : 0U;
    }
    s_m17_monitoring_local_tx = 1;
    (void)m17_decode_lsf_soft_bits(opts, state, m17_soft_bits);
    s_m17_monitoring_local_tx = 0;
}

/* Decode the transmitted frame through the receive path for encoded-audio monitoring and state reporting. */
void
m17_monitor_encoded_stream(const dsd_opts* opts, dsd_state* state, const uint8_t* m17_rnd_bits) {
    uint8_t m17_bits[M17_PAYLOAD_BITS];
    DSD_MEMSET(m17_bits, 0, sizeof(m17_bits));

    m17_payload_decode_bits(m17_rnd_bits, m17_bits);
    s_m17_monitoring_local_tx = 1;
    if (m17_process_lich(state, opts, m17_bits) == 0) {
        M17prepareStream(opts, state, m17_bits);
    }
    s_m17_monitoring_local_tx = 0;
}

_Static_assert(M17_RRC_RECOMMENDED_TAPS == DSD_M17_RRC_48KHZ_TAP_COUNT, "M17 RRC tap count mismatch");

static float mem[M17_RRC_RECOMMENDED_TAPS];

void
m17_dibits_to_symbols(const uint8_t* output_dibits, int* output_symbols) {
    if (output_dibits == NULL || output_symbols == NULL) {
        return;
    }
    for (int i = 0; i < M17_FRAME_SYMBOLS; i++) {
        output_symbols[i] = m17_symbol_from_dibit(output_dibits[i]);
    }
}

void
m17_upsample_symbols_10x(const int* output_symbols, int* output_up) {
    if (output_symbols == NULL || output_up == NULL) {
        return;
    }
    for (int i = 0; i < M17_FRAME_SYMBOLS; i++) {
        for (int j = 0; j < M17_RECOMMENDED_UPSAMPLE_FACTOR; j++) {
            output_up[((size_t)i * M17_RECOMMENDED_UPSAMPLE_FACTOR) + j] = output_symbols[i];
        }
    }
}

void
m17_baseband_no_filter(const int* output_up, short* baseband) {
    if (output_up == NULL || baseband == NULL) {
        return;
    }
    for (size_t i = 0U; i < M17_BASEBAND_SAMPLES; i++) {
        baseband[i] = (short)(output_up[i] * 7168.0f);
    }
}

static void
m17_baseband_rrc_filter(const int* output_symbols, short* baseband) {
    int out = 0;
    for (int i = 0; i < M17_FRAME_SYMBOLS; i++) {
        mem[0] = (float)output_symbols[i] * 7168.0f;
        for (int j = 0; j < M17_RECOMMENDED_UPSAMPLE_FACTOR; j++) {
            float mac = 0.0f;
            for (int k = 0; k < M17_RRC_RECOMMENDED_TAPS; k++) {
                mac += mem[k] * dsd_m17_rrc_48khz_taps[k] * sqrtf((float)M17_RECOMMENDED_UPSAMPLE_FACTOR);
            }
            for (int k = M17_RRC_RECOMMENDED_TAPS - 1; k > 0; k--) {
                mem[k] = mem[k - 1];
            }
            mem[0] = 0.0f;
            baseband[out++] = (short)mac;
        }
    }
}

static void
m17_build_baseband(const dsd_opts* opts, const int* output_symbols, const int* output_up, short* baseband) {
    if (opts->use_cosine_filter == 1) {
        m17_baseband_rrc_filter(output_symbols, baseband);
    } else {
        m17_baseband_no_filter(output_up, baseband);
    }
}

void
m17_maybe_apply_dead_air(int type, uint8_t* output_dibits, short* baseband) {
    if (output_dibits == NULL || baseband == NULL) {
        return;
    }
    if (type == 99) {
        DSD_MEMSET(output_dibits, 0xFF, M17_FRAME_SYMBOLS);
        DSD_MEMSET(baseband, 0, M17_BASEBAND_BYTES);
    }
}

static void
m17_write_symbol_capture_if_enabled(dsd_opts* opts, dsd_state* state, const uint8_t* output_dibits,
                                    const int* output_symbols) {
    if (!opts->symbol_out_f) {
        return;
    }
    for (int i = 0; i < M17_FRAME_SYMBOLS; i++) {
        write_symbol_capture_record(opts, state, output_dibits[i], (float)output_symbols[i], NULL);
    }
}

static void
m17_write_dsp_symbols_if_enabled(const dsd_opts* opts, const int* output_symbols) {
    if (!opts->use_dsp_output) {
        return;
    }

    FILE* pfile = dsd_fopen_private(opts->dsp_out_file, "a");
    if (pfile == NULL) {
        return;
    }

    for (int i = 0; i < M17_FRAME_SYMBOLS; i++) {
        const float val = (float)output_symbols[i];
        fwrite(&val, 4, 1, pfile);
    }
    fclose(pfile);
}

static void
m17_monitor_baseband_if_enabled(dsd_opts* opts, dsd_state* state, const short* baseband) {
    if (!(opts->monitor_input_audio == 1 && opts->audio_out == 1)) {
        return;
    }

    if (opts->audio_out_type == 0) {
        (void)dsd_audio_sink_write_device(DSD_AUDIO_SINK_RAW, opts->audio_raw_out, baseband, M17_BASEBAND_SAMPLES);
        return;
    }

    if (opts->audio_out_type == 8) {
        dsd_udp_audio_hook_blast_analog(opts, state, M17_BASEBAND_BYTES, (short*)baseband);
        return;
    }

    if (opts->audio_out_type == 1) {
        (void)dsd_audio_sink_write_fd(opts->audio_out_fd, baseband, M17_BASEBAND_BYTES, sizeof(short));
    }
}

static void
m17_write_baseband_wav_if_enabled(const dsd_opts* opts, const short* baseband) {
    if (opts->wav_out_raw != NULL) {
        m17_write_wav_short_block(opts->wav_out_raw, baseband, (sf_count_t)M17_BASEBAND_SAMPLES, "M17 raw WAV");
        sf_write_sync(opts->wav_out_raw);
    }
}

void
m17_reverse_brt_bits(const uint8_t* input, uint8_t* output) {
    if (input == NULL || output == NULL) {
        return;
    }
    DSD_MEMSET(output, 0, 208);
    for (int i = 0; i < M17_BERT_PAYLOAD_BITS; i++) {
        output[i + 3] = input[(M17_BERT_PAYLOAD_BITS - 1) - i];
    }
}

static void
m17_print_brt_sequence(const uint8_t* m17_b1) {
    uint8_t m17_b1r[208];
    m17_reverse_brt_bits(m17_b1, m17_b1r);
    DSD_FPRINTF(stderr, "\n M17 BERT   (ENCODER): ");
    for (int i = 0; i < 25; i++) {
        DSD_FPRINTF(stderr, "%02X", (uint8_t)convert_bits_into_output(&m17_b1r[((size_t)i * 8)], 8));
    }
}

//convert bit array into symbols and RF/Audio
static void
encodeM17RF(dsd_opts* opts, dsd_state* state, const uint8_t* input, int type) {
    uint8_t output_dibits[M17_FRAME_SYMBOLS];
    DSD_MEMSET(output_dibits, 0, sizeof(output_dibits));
    switch (type) {
        case 1: m17_frame_build_dibits(M17_SYNC_LSF_WORD, input, output_dibits); break;
        case 2: m17_frame_build_dibits(M17_SYNC_STREAM_WORD, input, output_dibits); break;
        case 3: m17_frame_build_dibits(M17_SYNC_BERT_WORD, input, output_dibits); break;
        case 4: m17_frame_build_dibits(M17_SYNC_PACKET_WORD, input, output_dibits); break;
        case 11: m17_fill_repeating_16bit_dibits(M17_PREAMBLE_LSF_WORD, output_dibits); break;
        case 33: m17_fill_repeating_16bit_dibits(M17_PREAMBLE_BERT_WORD, output_dibits); break;
        case 55: m17_fill_repeating_16bit_dibits(M17_EOT_MARKER_WORD, output_dibits); break;
        default: break;
    }

    int output_symbols[M17_FRAME_SYMBOLS];
    DSD_MEMSET(output_symbols, 0, sizeof(output_symbols));
    m17_dibits_to_symbols(output_dibits, output_symbols);

    int output_up[M17_FRAME_SYMBOLS * M17_RECOMMENDED_UPSAMPLE_FACTOR];
    DSD_MEMSET(output_up, 0, sizeof(output_up));
    m17_upsample_symbols_10x(output_symbols, output_up);

    short baseband[M17_FRAME_SYMBOLS * M17_RECOMMENDED_UPSAMPLE_FACTOR];
    DSD_MEMSET(baseband, 0, sizeof(baseband));
    m17_build_baseband(opts, output_symbols, output_up, baseband);
    m17_maybe_apply_dead_air(type, output_dibits, baseband);
    m17_write_symbol_capture_if_enabled(opts, state, output_dibits, output_symbols);
    m17_write_dsp_symbols_if_enabled(opts, output_symbols);
    m17_monitor_baseband_if_enabled(opts, state, baseband);
    m17_write_baseband_wav_if_enabled(opts, baseband);

    //NOTE: Internal voice decoding is disabled when tx audio over a hardware device, wav/bin still enabled
    UNUSED(state);
}

static const uint8_t m17_ip_magic_stream[4] = {0x4D, 0x31, 0x37, 0x20};
static const uint8_t m17_ip_magic_mpkt[4] = {0x4D, 0x50, 0x4B, 0x54};

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    uint8_t st;
    uint8_t can;
    int use_ip;
    int udpport;
    unsigned long long int dst;
    unsigned long long int src;
    char d40[50];
    char s40[50];
    uint8_t nil[368];
    size_t nsam;
    int sql_hit;
    /* The current read's VOX decision (m17_str_decide_key()), made once, before the microphone chain. */
    int vox_keyed;
    int eot_out;
    /* The iteration's read under the dynamic squelch (issue #625): whether it ran the stream's gate, and whether any
       sample was heard. */
    int squelch_gated;
    int squelch_heard;
    /* The end of stream the VOX asked for (issue #625): the EOS frame and the EOT marker, without the dead air a manual
       unkey or a shutdown sends, so the encoder goes back to its input at once. */
    int eot_vox;
    /* Set when the input stopped with a transmission open: the next frame carries the EOS bit (m17_str_end_open()). */
    int ending;
    /* The two Codec2 frames of a stream frame, nsam samples each (160 at 3200 bit/s, 320 at 1600), in voice_frames:
       no allocation, so a prepared session has nothing left to fail on. */
    short voice_frames[2][M17_STR_MAX_SAMPLES];
    short* voice1;
    short* voice2;
    uint16_t fsn;
    uint8_t eot;
    uint8_t lich_cnt;
    uint8_t lsf_chunk[6][48];
    uint8_t m17_lsf[240];
    uint8_t lsf_packed[30];
    uint16_t crc_cmp;
    uint8_t m17_lsfs[368];
    uint8_t conn[11];
    uint8_t disc[10];
    uint8_t eotx[10];
    uint8_t sid[2];
    uint8_t m17_ip_frame[432];
    uint8_t m17_ip_packed[54];
    uint64_t monitored_call_epoch;
    int new_lsf;
    /* The input side: one sample in dec, low-passed first (m17_encoder_read_block()). */
    m17_encoder_input input;
    /* The microphone chain at codec2's 8 kHz (m17_str_voice_chain()). */
    m17_voice_chain voice_chain;
} m17_str_ctx;

typedef struct {
    uint8_t vc1_bytes[8];
    uint8_t vc2_bytes[8];
    uint8_t v1_bits[64];
    uint8_t v2_bits[64];
    uint8_t m17_t4s[368];
} m17_str_frame_ctx;

static void
m17_send_dead_air_frames(dsd_opts* opts, dsd_state* state, uint8_t* nil, int count) {
    DSD_MEMSET(nil, 0, 368);
    for (int i = 0; i < count; i++) {
        encodeM17RF(opts, state, nil, 99);
    }
}

static int
m17_open_udp_if_enabled(dsd_opts* opts, dsd_state* state) {
    if (opts->m17_use_ip != 1) {
        return 0;
    }
    const int sock_err = dsd_m17_udp_hook_connect(opts, state);
    if (sock_err != 0) {
        DSD_DIAG_FPRINTF(stderr, "Error Configuring UDP Socket for M17 IP Frame :( \n");
        return -1;
    }
    return 1;
}

void
m17_setup_conn_disc_eotx(unsigned long long int src, uint8_t reflector_module, uint8_t* conn, uint8_t* disc,
                         uint8_t* eotx) {
    if (conn == NULL || disc == NULL || eotx == NULL) {
        return;
    }
    DSD_MEMSET(conn, 0, 11);
    DSD_MEMSET(disc, 0, 10);
    DSD_MEMSET(eotx, 0, 10);

    conn[0] = 0x43;
    conn[1] = 0x4F;
    conn[2] = 0x4E;
    conn[3] = 0x4E;
    conn[10] = reflector_module;

    disc[0] = 0x44;
    disc[1] = 0x49;
    disc[2] = 0x53;
    disc[3] = 0x43;

    eotx[0] = 0x45;
    eotx[1] = 0x4F;
    eotx[2] = 0x54;
    eotx[3] = 0x58;

    conn[4] = (src >> 40ULL) & 0xFF;
    conn[5] = (src >> 32ULL) & 0xFF;
    conn[6] = (src >> 24ULL) & 0xFF;
    conn[7] = (src >> 16ULL) & 0xFF;
    conn[8] = (src >> 8ULL) & 0xFF;
    conn[9] = (src >> 0ULL) & 0xFF;
    for (int i = 0; i < 6; i++) {
        disc[i + 4] = conn[i + 4];
        eotx[i + 4] = conn[i + 4];
    }
}

void
m17_load_lsf_callsigns(uint8_t* m17_lsf, unsigned long long int dst, unsigned long long int src) {
    if (m17_lsf == NULL) {
        return;
    }
    for (int i = 0; i < 48; i++) {
        m17_lsf[i] = (dst >> (47ULL - (unsigned long long int)i)) & 1;
    }
    for (int i = 0; i < 48; i++) {
        m17_lsf[i + 48] = (src >> (47ULL - (unsigned long long int)i)) & 1;
    }
}

uint16_t
m17_attach_lsf_crc(uint8_t* m17_lsf, uint8_t* lsf_packed) {
    if (m17_lsf == NULL || lsf_packed == NULL) {
        return 0U;
    }
    DSD_MEMSET(lsf_packed, 0, 30);
    for (int i = 0; i < 28; i++) {
        lsf_packed[i] = (uint8_t)convert_bits_into_output(&m17_lsf[((size_t)i * 8)], 8);
    }
    const uint16_t crc_cmp = m17_crc16(lsf_packed, 28);
    for (int i = 0; i < 16; i++) {
        m17_lsf[224 + i] = (crc_cmp >> (15 - i)) & 1;
    }
    return crc_cmp;
}

static void
m17_encode_lsf_for_rf(const uint8_t m17_lsf[M17_LSF_TYPE1_BITS], uint8_t m17_lsfs[M17_PAYLOAD_BITS]) {
    uint8_t type1_flush_bits[M17_LSF_TYPE1_FLUSH_BITS];
    DSD_MEMSET(type1_flush_bits, 0, sizeof(type1_flush_bits));
    DSD_MEMCPY(type1_flush_bits, m17_lsf, M17_LSF_TYPE1_BITS);
    (void)m17_lsf_encode_type1_bits(type1_flush_bits, m17_lsfs, NULL);
}

static float
m17_scale_input_sample(float sample, int multiplier) {
    if (multiplier > 1) {
        int v = (int)sample * multiplier;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        sample = (float)v;
    }
    return sample;
}

enum m17_str_read_result {
    M17_STR_READ_ERROR = -1,
    M17_STR_READ_STOP = 0,
    M17_STR_READ_OK = 1,
    /* The input was silent for a stream pause while a command waited (issue #634), a gap in the RTL stream cut the
       block (issue #518 D5), or the RTL read gave way to a queued command while the radio has no stream (D4):
       nothing is encoded from it, and the encoder applies any command before it reads the block again. */
    M17_STR_READ_AGAIN = 2,
};

enum { M17_STR_INPUT_WAIT_SLICE_MS = 100 };

/* A bounded read of the encoder's input: 1 with a sample, 0 when the input ended, -1 when none came within the
   timeout. */
typedef int (*m17_str_read_wait_fn)(dsd_opts* opts, int16_t* out, unsigned int timeout_ms);

/* What m17_str_wait_sample() returns when shutdown ends a silent wait. */
enum { M17_STR_WAIT_SHUTDOWN = -2 };

/* Wait for the next sample of an input that may go quiet (UDP, TCP or stdin, issue #667 D12), leaving the wait for a
   queued command, or for a frontend publication a P25 watchdog tick put off (dsd_runtime_publish_pending()), once the
   input has been silent for a stream pause (DSD_ANALOG_STREAM_PAUSE_MIN_MS), counted from the first wait that came
   back empty, as the decoder's frame-sync hunt does (issue #634). A quiet sender is no end of input. Returns 1 with a
   sample, 0 when the input ended, -1 when a command or a publication waits, and M17_STR_WAIT_SHUTDOWN when shutdown
   was asked for meanwhile. */
static int
m17_str_wait_sample(dsd_opts* opts, int16_t* out, m17_str_read_wait_fn read_wait) {
    uint64_t silent_since_ms = 0U;
    int silent = 0;
    for (;;) {
        const int got = read_wait(opts, out, M17_STR_INPUT_WAIT_SLICE_MS);
        if (got >= 0) {
            return got;
        }
        if (dsd_exitflag_load() == 1) {
            return M17_STR_WAIT_SHUTDOWN;
        }
        const uint64_t now_ms = dsd_realtime_mono_ms();
        if (!silent) {
            silent = 1;
            silent_since_ms = now_ms;
            continue;
        }
        if (now_ms - silent_since_ms >= DSD_ANALOG_STREAM_PAUSE_MIN_MS
            && (dsd_runtime_controls_pending() || dsd_runtime_publish_pending())) {
            return -1;
        }
    }
}

static int
m17_str_tcp_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    return dsd_net_audio_input_hook_tcp_read_sample_wait(opts->tcp_in_ctx, out, timeout_ms);
}

static int
m17_str_stdin_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    return dsd_pcm_stream_read_wait(opts->audio_in_stdin, out, timeout_ms);
}

/* What a wait that brought no sample makes of the block: shutdown stops the encoder, a waiting command gives the block
   up for it. */
static int
m17_str_wait_gave_up(int got) {
    return got == M17_STR_WAIT_SHUTDOWN ? M17_STR_READ_STOP : M17_STR_READ_AGAIN;
}

/* One input sample through the anti-alias low-pass, which runs at the input rate; the reader keeps the last of every dec
   samples. Without it, audio above 4 kHz at the input rate aliased into the voice band (issue #618). */
static float
m17_str_input_filter(dsd_voice_bandpass* lowpass, float x) {
    dsd_voice_bandpass_process(lowpass, &x, 1);
    return x;
}

static int
m17_str_read_block_pulse(dsd_opts* opts, m17_encoder_input* in, short* out, size_t nsam) {
    for (size_t i = 0; i < nsam; i++) {
        for (int j = 0; j < in->dec; j++) {
            short s = 0;
            if (dsd_audio_read(opts->audio_in_stream, &s, 1) > 0 && !in->sample_read) {
                /* A sample arrived: the run processes its input (issue #1024). A device whose reads fail still feeds
                   silence on, as before, but writes no config at exit. */
                in->sample_read = 1;
                dsd_input_processing_note_started();
            }
            in->sample = m17_str_input_filter(&in->lowpass, (float)s);
        }
        out[i] = m17_clip_float_to_short(m17_scale_input_sample(in->sample, opts->input_volume_multiplier));
    }
    return M17_STR_READ_OK;
}

/* stdin's end of input: the reader closed, and the session ends; a read error is reported as one. */
static int
m17_str_stdin_ended(dsd_opts* opts) {
    const int read_error = dsd_pcm_stream_failed(opts->audio_in_stdin);
    if (read_error) {
        LOG_ERROR("M17 stream encoder failed to read STDIN");
    }
    dsd_pcm_stream_close(opts->audio_in_stdin);
    opts->audio_in_stdin = NULL;
    dsd_exitflag_store(1);
    if (read_error) {
        return M17_STR_READ_ERROR;
    }
    DSD_DIAG_FPRINTF(stderr, "Connection to STDIN Disconnected.\n");
    DSD_DIAG_FPRINTF(stderr, "Closing DSD-neo.\n");
    return M17_STR_READ_STOP;
}

/* stdin through the input's one reader (issue #667 D12), the symbol path's too, in bounded waits: a quiet pipe is no end
   of input, and shutdown or a queued command still gets through. */
static int
m17_str_read_block_stdin(dsd_opts* opts, m17_encoder_input* in, short* out, size_t nsam) {
    if (opts->audio_in_stdin == NULL) {
        LOG_ERROR("M17 stream encoder has no STDIN audio handle");
        return M17_STR_READ_ERROR;
    }

    for (size_t i = 0; i < nsam; i++) {
        for (int j = 0; j < in->dec; j++) {
            int16_t s = 0;
            const int got = m17_str_wait_sample(opts, &s, m17_str_stdin_read_wait);
            if (got < 0) {
                return m17_str_wait_gave_up(got);
            }
            if (got == 0) {
                return m17_str_stdin_ended(opts);
            }
            in->sample = m17_str_input_filter(&in->lowpass, (float)s);
        }
        out[i] = m17_clip_float_to_short(m17_scale_input_sample(in->sample, opts->input_volume_multiplier));
    }
    return M17_STR_READ_OK;
}

/* TCP in bounded waits (issue #667 D12): a sender quiet past the socket's receive timeout keeps the connection, and only
   its close or an error ends the session, as before. */
static int
m17_str_read_block_tcp(dsd_opts* opts, m17_encoder_input* in, short* out, size_t nsam) {
    for (size_t i = 0; i < nsam; i++) {
        for (int j = 0; j < in->dec; j++) {
            int16_t s = 0;
            const int got = m17_str_wait_sample(opts, &s, m17_str_tcp_read_wait);
            if (got < 0) {
                return m17_str_wait_gave_up(got);
            }
            if (got == 0) {
                dsd_net_audio_input_hook_tcp_close(opts->tcp_in_ctx);
                opts->tcp_in_ctx = NULL;
                DSD_DIAG_FPRINTF(stderr, "Connection to TCP Server Disconnected.\n");
                DSD_DIAG_FPRINTF(stderr, "Closing DSD-neo.\n");
                dsd_exitflag_store(1);
                return M17_STR_READ_STOP;
            }
            in->sample = m17_str_input_filter(&in->lowpass, (float)s);
        }
        out[i] = m17_clip_float_to_short(m17_scale_input_sample(in->sample, opts->input_volume_multiplier));
    }
    return M17_STR_READ_OK;
}

static int
m17_str_read_block_udp(dsd_opts* opts, m17_encoder_input* in, short* out, size_t nsam) {
    for (size_t i = 0; i < nsam; i++) {
        for (int j = 0; j < in->dec; j++) {
            short s = 0;
            const int got = m17_str_wait_sample(opts, (int16_t*)&s, dsd_net_audio_input_hook_udp_read_sample_wait);
            if (got < 0) {
                return m17_str_wait_gave_up(got);
            }
            if (got == 0) {
                DSD_DIAG_FPRINTF(stderr, "UDP input stopped.\n");
                dsd_exitflag_store(1);
                return M17_STR_READ_STOP;
            }
            in->sample = m17_str_input_filter(&in->lowpass, (float)s);
        }
        out[i] = m17_clip_float_to_short(m17_scale_input_sample(in->sample, opts->input_volume_multiplier));
    }
    return M17_STR_READ_OK;
}

static int
m17_str_read_block_rtl(dsd_opts* opts, dsd_state* state, m17_encoder_input* in, short* out, size_t nsam) {
#ifdef USE_RADIO
    /* The m17encoder front end delivers the analog monitor's normalised audio (1 kHz at 3 kHz deviation reads 0.125
       before the `vol` trim). Converted to short as it stood, every sample rounded to 0 and codec2 encoded silence
       (issue #618); the analog chain's RTL monitor gain takes the reference signal to -12 dBFS peak, PCM scale. */
    const float gain =
        (float)opts->rtl_volume_multiplier * (float)dsd_analog_audio_source_gain(DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR);
    /* Under an AUTO or NOISE setting the stream flags each sample (issue #625): a closed one fades to exact silence
       (5 ms in, 10 ms out at the input rate, the monitor sink's ramps) before the anti-alias filter, as the level
       squelch's zeroed block reaches the encoder silent, and the VOX counts the read closed unless a sample was heard.
       Whether the gate runs is asked once the block's first sample is in: the demodulator publishes a block's status
       before its samples, so the answer covers them, where one asked before the stream's first block could only say
       no (and the level comparison, open under AUTO, would key the VOX on noise). */
    int gated = -1;
    const float rate = (float)(in->dec * 8000);
    const float up = 1.0f / (rate * 0.005f);
    const float down = 1.0f / (rate * 0.010f);
    int heard_any = 0;
    for (size_t i = 0; i < nsam; i++) {
        for (int j = 0; j < in->dec; j++) {
            if (!state->rtl_ctx) {
                dsd_request_shutdown(opts, state);
                return M17_STR_READ_STOP;
            }
            float raw = 0.0f;
            uint8_t flag = 0U;
            int got = 0;
            const int read_rc = dsd_rtl_stream_io_hook_read_ex(state, &raw, &flag, 1, &got);
            /* The radio has no stream (a USB stall recovery runs, rtl_tcp is not connected) and a command waits: not
               an end. The block read so far is given up, as for a gap, which follows once the stream is back. */
            if (read_rc == DSD_RTL_READ_YIELD) {
                return M17_STR_READ_AGAIN;
            }
            if (read_rc < 0 || got != 1) {
                dsd_request_shutdown(opts, state);
                return M17_STR_READ_STOP;
            }
            /* A gap in the stream (issue #518 D5: a USB recovery, an rtl_tcp reconnect): the block read so far, the
               sample that showed the gap with it, is the audio from before, and the input filter's memory too. The
               encoder takes the gap up itself, so the symbol reader never raises it again. */
            const uint64_t gap_seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(state->rtl_stream_gap_seq);
            if (gap_seq != state->rtl_stream_gap_seq) {
                state->rtl_stream_gap_seq = gap_seq;
                dsd_voice_bandpass_reset(&in->lowpass);
                in->sample = 0.0f;
                in->squelch_gain = 0.0f;
                return M17_STR_READ_AGAIN;
            }
            /* An I/Q replay's sample runs the decode clock to its capture time (issue #572) and notes the centre it
               was captured on (issue #575). */
            uint32_t replay_center_hz = 0U;
            (void)dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&replay_center_hz);
            if (dsd_opts_iq_replay_center_is_new(opts, replay_center_hz)) {
                dsd_frame_sync_note_replay_center(opts, state, replay_center_hz);
            }
            if (gated < 0) {
                gated = dsd_squelch_stream_gate_running(opts, state);
            }
            float sample = raw * gain;
            if (gated) {
                const int heard = (flag & DSD_SQUELCH_FLAG_CLOSED) == 0U;
                heard_any |= heard;
                in->squelch_gain = heard ? fminf(1.0f, in->squelch_gain + up) : fmaxf(0.0f, in->squelch_gain - down);
                sample *= in->squelch_gain;
            }
            in->sample = m17_str_input_filter(&in->lowpass, sample);
        }
        out[i] = m17_clip_float_to_short(in->sample);
    }
    in->squelch_gated = gated > 0 ? 1 : 0;
    in->squelch_heard = gated > 0 ? heard_any : 1;
    opts->rtl_pwr = dsd_rtl_stream_io_hook_return_pwr(state);
    return M17_STR_READ_OK;
#else
    UNUSED(opts);
    UNUSED(state);
    UNUSED(in);
    UNUSED(out);
    UNUSED(nsam);
    return M17_STR_READ_ERROR;
#endif
}

void
m17_encoder_input_init(m17_encoder_input* in, int input_rate_hz) {
    if (!in) {
        return;
    }
    DSD_MEMSET(in, 0, sizeof(*in));
    /* -M takes only multiples of 8000 up to 48000 (m17_finalize_userdata_log()); a lower rate would keep no sample at
       all and read nothing, so it runs as 8 kHz. */
    in->dec = input_rate_hz >= 8000 ? input_rate_hz / 8000 : 1;
    /* With dec 1 the input already runs at 8 kHz and needs no anti-alias filter: a rate of 0 designs a pass-through. */
    (void)dsd_voice_bandpass_design(&in->lowpass, DSD_VOICE_BAND_LOWPASS, in->dec > 1 ? input_rate_hz : 0);
}

int
m17_encoder_read_block(dsd_opts* opts, dsd_state* state, m17_encoder_input* in, short* out, size_t nsam) {
    if (!opts || !state || !in || !out) {
        return M17_STR_READ_ERROR;
    }
    /* A rigctl peer's confirmed retune (a manual tune, a watchdog's post) left the channel it left's audio queued in
       the input (issue #834): the encoder reads its blocks itself, not through symbol_read(), so it takes the drop
       before its next block, as that reader does, and the input filter's memory of the old channel goes with it. */
    if (opts->use_rigctl == 1) {
        dsd_frame_sync_take_off_thread_unflushed_retunes(opts, state);
    }
    if (state->input_drop_pending) {
        dsd_symbol_apply_input_drop(opts, state);
        dsd_voice_bandpass_reset(&in->lowpass);
        in->sample = 0.0f;
    }
    /* Only an RTL stream carries the dynamic squelch's gate; every other read leaves it to the level squelch. */
    in->squelch_gated = 0;
    in->squelch_heard = 1;
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE: return m17_str_read_block_pulse(opts, in, out, nsam);
        case AUDIO_IN_STDIN: return m17_str_read_block_stdin(opts, in, out, nsam);
        case AUDIO_IN_TCP: return m17_str_read_block_tcp(opts, in, out, nsam);
        case AUDIO_IN_UDP: return m17_str_read_block_udp(opts, in, out, nsam);
        case AUDIO_IN_RTL: return m17_str_read_block_rtl(opts, state, in, out, nsam);
        default: return M17_STR_READ_ERROR;
    }
}

static int
m17_str_read_audio_block(m17_str_ctx* ctx, short* out) {
    const int result = m17_encoder_read_block(ctx->opts, ctx->state, &ctx->input, out, ctx->nsam);
    /* A block read whole: the run processes its input from here (issue #1024), also when the input ends before the
       next one; an input that refuses its first read leaves the config as it was. A Pulse block counts only once a
       sample arrived (m17_str_read_block_pulse()). */
    if (result == M17_STR_READ_OK && ctx->opts->audio_in_type != AUDIO_IN_PULSE) {
        dsd_input_processing_note_started();
    }
    return result;
}

static int
m17_str_read_audio_inputs(m17_str_ctx* ctx) {
    int result = m17_str_read_audio_block(ctx, ctx->voice1);
    if (result != M17_STR_READ_OK) {
        return result;
    }
    ctx->squelch_gated = ctx->input.squelch_gated;
    ctx->squelch_heard = ctx->input.squelch_heard;

    if (ctx->st == 2) {
        result = m17_str_read_audio_block(ctx, ctx->voice2);
        if (result != M17_STR_READ_OK) {
            return result;
        }
        ctx->squelch_gated |= ctx->input.squelch_gated;
        ctx->squelch_heard |= ctx->input.squelch_heard;
    }
    return M17_STR_READ_OK;
}

void
m17_end_monitored_tx_call(const dsd_opts* opts, dsd_state* state, uint64_t* active_epoch) {
    if (state == NULL || active_epoch == NULL || *active_epoch == 0U) {
        return;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE && call.epoch == *active_epoch
        && DSD_SYNC_IS_M17(call.protocol) && dsd_call_state_end(state, 0U, 0.0) > 0) {
        dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
    }
    *active_epoch = 0U;
}

void
m17_sync_monitored_tx_call(const dsd_opts* opts, dsd_state* state, uint64_t dst, uint64_t src, const char* dst_text,
                           const char* src_text, uint8_t can, uint64_t* active_epoch) {
    if (opts == NULL || state == NULL || active_epoch == NULL || opts->monitor_input_audio != 1) {
        return;
    }
    if (state->m17encoder_tx != 1) {
        m17_end_monitored_tx_call(opts, state, active_epoch);
        return;
    }
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_M17_LSF_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .ota_target_id = dst,
        .ota_source_id = src,
        .source_text = {0},
        .target_text = {0},
        .service_options = can,
        .has_service_metadata = 1U,
    };
    dsd_call_observation enriched = observation;
    DSD_SNPRINTF(enriched.source_text, sizeof(enriched.source_text), "%s", src_text ? src_text : "");
    DSD_SNPRINTF(enriched.target_text, sizeof(enriched.target_text), "%s", dst_text ? dst_text : "");
    (void)dsd_call_state_observe(state, &enriched,
                                 *active_epoch == 0U ? DSD_CALL_BOUNDARY_BEGIN : DSD_CALL_BOUNDARY_CONTINUE);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
        && DSD_SYNC_IS_M17(call.protocol)) {
        *active_epoch = call.epoch;
    }
    const dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_CLEAR,
        .audio_permitted = 1U,
    };
    (void)dsd_call_state_update_crypto(state, 0U, DSD_SYNC_M17_LSF_POS, &crypto);
    m17_note_key_selection(state, crypto.classification);
    (void)dsd_call_state_update_media(state, 0U, 1, 0.0);
    state->m17_can = can;
    state->m17_enc = 0;
    state->m17_enc_st = 0;
    state->m17_payload_decrypted = 0;
    state->m17_signature_advertised = 0;
    m17_confirm_reset_signature(state);
    for (int i = 0; i < 16; i++) {
        state->m17_meta[i] = 0;
    }
    dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
}

static void
m17_str_update_input_power(m17_str_ctx* ctx) {
    dsd_input_level_snapshot snapshot;
    if (ctx->opts->audio_in_type == AUDIO_IN_RTL) {
        dsd_input_level_publish_radio(ctx->opts, ctx->state);
        return;
    }
    if (dsd_input_level_metrics_from_pcm_i16(ctx->voice1, (size_t)ctx->nsam, 1U, DSD_INPUT_LEVEL_SOURCE_PCM, &snapshot)
        == 0) {
        dsd_input_level_publish(ctx->opts, ctx->state, &snapshot, DSD_INPUT_LEVEL_NOTIFY_ALL);
    }
}

void
m17_voice_chain_init(m17_voice_chain* chain) {
    if (!chain) {
        return;
    }
    (void)dsd_voice_bandpass_design(&chain->bandpass, DSD_VOICE_BAND_FM, 8000);
    (void)dsd_voice_onepole_design(&chain->onepole, 8000);
    (void)dsd_voice_agc_init(&chain->agc, 8000, dsd_analog_audio_source_gain(DSD_ANALOG_AUDIO_SOURCE_PCM16));
}

/* One codec2 frame of microphone audio at 8 kHz, all @p nsam samples of it (160 at 3200 bit/s, 320 at 1600): the voice
   band-pass (`use_pbf`), the legacy 960 Hz filters, then, with the gain on auto, the voice AGC referenced to PCM input;
   an explicit -n keeps analog_gain()'s 0..5x. The filters and the AGC carry their state from piece to piece, so the
   frame is processed as one run whatever its length. The 960 Hz filters are the chain's own, designed at 8 kHz: run
   from dsd_state's, designed for the monitor's input rate, they acted at 160 Hz on 48 kHz input (issue #617).
   The AGC learns only from a @p keyed frame and holds through the rest without a rollback (issue #518): what one
   transmission taught, however short, carries to the next, and nothing the microphone hears between them moves it. */
static void
m17_voice_filter_piece(const dsd_opts* opts, m17_voice_chain* chain, float* tmp, size_t len) {
    if (opts->use_pbf == 1) {
        dsd_voice_bandpass_process(&chain->bandpass, tmp, len);
    }
    if (opts->use_lpf == 1) {
        dsd_voice_onepole_lowpass(&chain->onepole, tmp, len);
    }
    if (opts->use_hpf == 1) {
        dsd_voice_onepole_highpass(&chain->onepole, tmp, len);
    }
}

static void
m17_voice_store_piece(const float* tmp, short* out, size_t len) {
    for (size_t i = 0; i < len; i++) {
        const float v = tmp[i];
        if (v >= 32767.0f) {
            out[i] = 32767;
        } else if (v <= -32768.0f) {
            out[i] = -32768;
        } else {
            out[i] = (short)lrintf(v);
        }
    }
}

void
m17_voice_chain_process(const dsd_opts* opts, dsd_state* state, m17_voice_chain* chain, short* voice, size_t nsam,
                        int keyed) {
    if (!opts || !state || !chain || !voice) {
        return;
    }
    const int is_auto = dsd_analog_gain_is_auto(opts->audio_gainA);
    float tmp[160];
    for (size_t done = 0; done < nsam;) {
        const size_t len = (nsam - done) < 160U ? (nsam - done) : 160U;
        for (size_t i = 0; i < len; i++) {
            tmp[i] = (float)voice[done + i];
        }
        m17_voice_filter_piece(opts, chain, tmp, len);
        if (is_auto && keyed) {
            dsd_voice_agc_process(&chain->agc, tmp, len, 1);
        } else if (is_auto) {
            dsd_voice_agc_process_held(&chain->agc, tmp, len);
        }
        m17_voice_store_piece(tmp, voice + done, len);
        done += len;
    }
    if (!is_auto) {
        analog_gain(opts, state, voice, (int)nsam);
    }
}

static void
m17_str_encode_codec2(const m17_str_ctx* ctx, m17_str_frame_ctx* frame) {
    DSD_MEMSET(frame->vc1_bytes, 0, sizeof(frame->vc1_bytes));
    DSD_MEMSET(frame->vc2_bytes, 0, sizeof(frame->vc2_bytes));

#ifdef USE_CODEC2
    if (ctx->st == 2) {
        codec2_encode(ctx->state->codec2_3200, frame->vc1_bytes, ctx->voice1);
        codec2_encode(ctx->state->codec2_3200, frame->vc2_bytes, ctx->voice2);
    } else if (ctx->st == 3) {
        codec2_encode(ctx->state->codec2_1600, frame->vc1_bytes, ctx->voice1);
    }
#endif

    if (ctx->st == 3) {
        DSD_MEMCPY(frame->vc2_bytes, ctx->state->m17sms + ((size_t)ctx->lich_cnt * 8), 8);
    }
}

static void
m17_str_pack_voice_bits(m17_str_frame_ctx* frame) {
    int k = 0;
    int x = 0;
    DSD_MEMSET(frame->v1_bits, 0, sizeof(frame->v1_bits));
    DSD_MEMSET(frame->v2_bits, 0, sizeof(frame->v2_bits));
    for (int j = 0; j < 8; j++) {
        for (int i = 0; i < 8; i++) {
            frame->v1_bits[k++] = (frame->vc1_bytes[j] >> (7 - i)) & 1;
            frame->v2_bits[x++] = (frame->vc2_bytes[j] >> (7 - i)) & 1;
        }
    }
}

int
m17_encoder_squelch_heard(const dsd_opts* opts, int gated, int flags_heard) {
    return gated ? (flags_heard ? 1 : 0) : dsd_squelch_level_open(opts);
}

int
m17_encoder_vox_keyed(int heard, int lich_cnt, int* sql_hit) {
    if (!sql_hit) {
        return 1;
    }
    if (heard) {
        *sql_hit = 0;
    } else {
        (*sql_hit)++;
    }
    return (*sql_hit > 10 && lich_cnt == 0) ? 0 : 1;
}

/* The VOX's decision for the current read, from what it hears (the squelch flags, or the input level the read published
   before any filter or gain). Once per read, before the microphone chain, so the AGC learns from the frames the read
   keys and the frame built after it reuses the decision: the VOX counts each read once, as it always did. */
static void
m17_str_decide_key(m17_str_ctx* ctx) {
    const int heard = m17_encoder_squelch_heard(ctx->opts, ctx->squelch_gated, ctx->squelch_heard);
    ctx->vox_keyed = m17_encoder_vox_keyed(heard, ctx->lich_cnt, &ctx->sql_hit);
}

/* Whether the current read is transmitted: the VOX's decision with VOX on, the TX toggle (or the automatic key-up of a
   run without a terminal) otherwise. */
static int
m17_str_read_keyed(const m17_str_ctx* ctx) {
    return ctx->state->m17_vox == 1 ? ctx->vox_keyed : ctx->state->m17encoder_tx == 1;
}

static void
m17_str_voice_chain(m17_str_ctx* ctx, short* voice) {
    m17_voice_chain_process(ctx->opts, ctx->state, &ctx->voice_chain, voice, ctx->nsam, m17_str_read_keyed(ctx));
}

static void
m17_str_apply_filters_and_gain(m17_str_ctx* ctx) {
    m17_str_voice_chain(ctx, ctx->voice1);
    if (ctx->st == 2) {
        m17_str_voice_chain(ctx, ctx->voice2);
    }
}

static void
m17_str_update_vox_and_eot(m17_str_ctx* ctx) {
    if (ctx->state->m17_vox == 1) {
        if (!ctx->vox_keyed) {
            /* Unkeying ends the open stream (issue #625): this frame carries the EOS bit and the EOT marker follows,
               without dead air. */
            if (ctx->state->m17encoder_tx == 1 && !ctx->eot_out) {
                ctx->eot = 1;
                ctx->eot_vox = 1;
            }
            ctx->state->m17encoder_tx = 0;
        } else {
            ctx->state->m17encoder_tx = 1;
            ctx->eot = 0;
            ctx->eot_vox = 0;
        }
    }

    /* A shutdown and a manual unkey end it with the dead air after. */
    if (dsd_exitflag_load() || ctx->ending || ctx->state->m17encoder_eot) {
        ctx->eot = 1;
        ctx->eot_vox = 0;
    }
}

static void
m17_str_build_stream_frame(m17_str_ctx* ctx, m17_str_frame_ctx* frame) {
    uint8_t m17_v1[M17_STREAM_TYPE1_FLUSH_BITS];
    uint8_t m17_v1p[M17_STREAM_PUNCTURED_BITS];
    uint8_t m17_l1g[M17_LICH_BITS];
    uint8_t m17_t4c[M17_PAYLOAD_BITS];
    DSD_MEMSET(m17_v1, 0, sizeof(m17_v1));
    DSD_MEMSET(m17_v1p, 0, sizeof(m17_v1p));
    DSD_MEMSET(m17_l1g, 0, sizeof(m17_l1g));
    DSD_MEMSET(m17_t4c, 0, sizeof(m17_t4c));
    DSD_MEMSET(frame->m17_t4s, 0, sizeof(frame->m17_t4s));

    m17_str_pack_voice_bits(frame);
    m17_str_update_vox_and_eot(ctx);
    uint8_t payload[M17_STREAM_PAYLOAD_BITS];
    m17_stream_pack_payload_halves(frame->v1_bits, frame->v2_bits, payload);
    const uint16_t frame_number = (uint16_t)((ctx->eot != 0U ? M17_STREAM_FRAME_END_MASK : 0U) | ctx->fsn);
    m17_stream_build_type1_bits(frame_number, payload, m17_v1);

    m17_stream_encode_type1_bits(m17_v1, m17_v1p);

    (void)m17_lich_build_content(ctx->m17_lsf, ctx->lich_cnt, ctx->lsf_chunk[ctx->lich_cnt]);
    m17_lich_encode_bits(ctx->lsf_chunk[ctx->lich_cnt], m17_l1g);
    m17_stream_combine_frame_bits(m17_l1g, m17_v1p, m17_t4c);
    m17_payload_encode_bits(m17_t4c, frame->m17_t4s);
}

static void
m17_str_build_ip_frame(m17_str_ctx* ctx, const m17_str_frame_ctx* frame) {
    DSD_MEMSET(ctx->m17_ip_frame, 0, sizeof(ctx->m17_ip_frame));
    DSD_MEMSET(ctx->m17_ip_packed, 0, sizeof(ctx->m17_ip_packed));

    int k = 0;
    for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 8; i++) {
            ctx->m17_ip_frame[k++] = (m17_ip_magic_stream[j] >> (7 - i)) & 1;
        }
    }
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 8; i++) {
            ctx->m17_ip_frame[k++] = (ctx->sid[j] >> (7 - i)) & 1;
        }
    }
    for (int i = 0; i < 224; i++) {
        ctx->m17_ip_frame[k++] = ctx->m17_lsf[i];
    }

    ctx->m17_ip_frame[k++] = ctx->eot & 1;
    for (int i = 0; i < 15; i++) {
        ctx->m17_ip_frame[k++] = (ctx->fsn >> (14 - i)) & 1;
    }
    for (int i = 0; i < 64; i++) {
        ctx->m17_ip_frame[k++] = frame->v1_bits[i];
    }
    for (int i = 0; i < 64; i++) {
        ctx->m17_ip_frame[k++] = frame->v2_bits[i];
    }

    for (int i = 0; i < 52; i++) {
        ctx->m17_ip_packed[i] = (uint8_t)convert_bits_into_output(&ctx->m17_ip_frame[((size_t)i * 8)], 8);
    }
    const uint16_t ip_crc = m17_crc16(ctx->m17_ip_packed, 52);
    for (int i = 0; i < 16; i++) {
        ctx->m17_ip_frame[k++] = (ip_crc >> (15 - i)) & 1;
    }
    for (int i = 52; i < 54; i++) {
        ctx->m17_ip_packed[i] = (uint8_t)convert_bits_into_output(&ctx->m17_ip_frame[((size_t)i * 8)], 8);
    }
}

static void
m17_str_send_lsf_if_needed(m17_str_ctx* ctx) {
    if (ctx->new_lsf != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n M17 LSF    (ENCODER): ");
    if (ctx->opts->monitor_input_audio == 0) {
        m17_monitor_encoded_lsf(ctx->opts, ctx->state, ctx->m17_lsfs);
    } else {
        DSD_FPRINTF(stderr, " To Audio Out Device Type: %d; ", ctx->opts->audio_out_type);
    }

    DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
    encodeM17RF(ctx->opts, ctx->state, ctx->nil, 11);
    encodeM17RF(ctx->opts, ctx->state, ctx->m17_lsfs, 1);

    ctx->new_lsf = 0;
    ctx->eot_out = 0;
}

static void
m17_str_report_encoded_stream(const m17_str_ctx* ctx, const m17_str_frame_ctx* frame, int udp_gate_on_lich5) {
    DSD_FPRINTF(stderr, "\n M17 Stream (ENCODER): ");
    if (ctx->opts->monitor_input_audio == 0) {
        m17_monitor_encoded_stream(ctx->opts, ctx->state, frame->m17_t4s);
    } else {
        DSD_FPRINTF(stderr, " To Audio Out Device Type: %d; ", ctx->opts->audio_out_type);
    }

    if (ctx->use_ip == 1 && (!udp_gate_on_lich5 || ctx->lich_cnt != 5)) {
        DSD_FPRINTF(stderr, " UDP: %s:%d", ctx->opts->m17_hostname, ctx->udpport);
    }
    if (ctx->state->m17_vox == 1) {
        DSD_FPRINTF(stderr, " PWR: %.1f dB", pwr_to_dB(ctx->opts->rtl_pwr));
        DSD_FPRINTF(stderr, " SQL HIT: %d;", ctx->sql_hit);
    }
}

static void m17_str_reset_tx_idle_state(m17_str_ctx* ctx);

/* The end of the open stream: @p frame (the EOS-flagged one; NULL when it went out already), the EOT marker, the dead
   air unless the VOX asked for the end (issue #625), and IP's EOTX. Once per stream: eot_out holds until the next
   LSF. */
static void
m17_str_end_stream(m17_str_ctx* ctx, const m17_str_frame_ctx* frame) {
    if (frame) {
        m17_str_report_encoded_stream(ctx, frame, 0);
        encodeM17RF(ctx->opts, ctx->state, frame->m17_t4s, 2);
    }

    DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
    encodeM17RF(ctx->opts, ctx->state, ctx->nil, 55);
    if (!ctx->eot_vox) {
        /* A local output that plays asynchronously drops its oldest samples when it is full: the frame and the marker
           play out before a second of dead air could push them out, and at shutdown the dead air plays out before the
           engine closes the output (issue #625). */
        dsd_drain_audio_output(ctx->opts);
        m17_send_dead_air_frames(ctx->opts, ctx->state, ctx->nil, 25);
        if (ctx->ending || dsd_exitflag_load()) {
            dsd_drain_audio_output(ctx->opts);
        }
    }

    if (ctx->use_ip == 1) {
        if (frame) {
            (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 54, ctx->m17_ip_packed);
        }
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 10, ctx->eotx);
    }

    ctx->eot = 0;
    ctx->eot_vox = 0;
    ctx->eot_out = 1;
    ctx->state->m17encoder_eot = 0;
}

static void
m17_str_handle_tx_active(m17_str_ctx* ctx, const m17_str_frame_ctx* frame) {
    ctx->state->carrier = 1;
    ctx->state->synctype = DSD_SYNC_M17_STR_POS;

    m17_str_send_lsf_if_needed(ctx);
    m17_str_report_encoded_stream(ctx, frame, 1);
    encodeM17RF(ctx->opts, ctx->state, frame->m17_t4s, 2);

    m17_str_build_ip_frame(ctx, frame);
    if (ctx->use_ip == 1) {
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 54, ctx->m17_ip_packed);
    }

    ctx->lich_cnt++;
    if (ctx->lich_cnt == 6) {
        ctx->lich_cnt = 0;
    }
    ctx->fsn = m17_stream_next_frame_counter(ctx->fsn);
    /* A stream that ends while keyed (a shutdown, or a manual unkey while VOX still hears a carrier): that frame
       carried the EOS bit, the EOT marker follows it, and the stream starts over as the idle path's end does, so a
       later key-up opens a new one with its LSF and, monitored, its own call (issue #625). */
    if (ctx->eot && !ctx->eot_out) {
        m17_str_end_stream(ctx, NULL);
        m17_end_monitored_tx_call(ctx->opts, ctx->state, &ctx->monitored_call_epoch);
        m17_str_reset_tx_idle_state(ctx);
        ctx->new_lsf = 1;
        DSD_MEMSET(ctx->state->m17_meta, 0, sizeof(ctx->state->m17_meta));
        m17_lich_reset(ctx->state);
    }
}

static void
m17_str_reset_tx_idle_state(m17_str_ctx* ctx) {
    ctx->lich_cnt = 0;
    ctx->fsn = 0;
    ctx->state->carrier = 0;
    ctx->state->synctype = DSD_SYNC_NONE;

    dsd_nonce_fill(ctx->sid, sizeof(ctx->sid));

    ctx->crc_cmp = m17_attach_lsf_crc(ctx->m17_lsf, ctx->lsf_packed);
    m17_encode_lsf_for_rf(ctx->m17_lsf, ctx->m17_lsfs);
}

static void
m17_str_flush_eot_if_needed(m17_str_ctx* ctx, const m17_str_frame_ctx* frame) {
    if (!(ctx->eot && !ctx->eot_out)) {
        return;
    }
    m17_str_end_stream(ctx, frame);
}

static void
m17_str_handle_tx_idle(m17_str_ctx* ctx, const m17_str_frame_ctx* frame) {
    m17_str_build_ip_frame(ctx, frame);
    m17_str_reset_tx_idle_state(ctx);
    m17_str_flush_eot_if_needed(ctx, frame);
    ctx->new_lsf = 1;
    DSD_MEMSET(ctx->state->m17_meta, 0, sizeof(ctx->state->m17_meta));
    m17_lich_reset(ctx->state);
}

static void
m17_str_iter_tail(m17_str_ctx* ctx) {
    if (dsd_telemetry_is_active()) {
        /* The encoder never runs frame sync, which publishes the squelch's status for the readouts. */
        dsd_squelch_publish_status(ctx->opts, ctx->state);
        dsd_telemetry_publish_both_and_redraw(ctx->opts, ctx->state);
    }
    dsd_event_sync_slot(ctx->opts, ctx->state, 0);
}

static void
m17_str_prepare_lsf(m17_str_ctx* ctx) {
    DSD_MEMSET(ctx->m17_lsf, 0, sizeof(ctx->m17_lsf));
    DSD_MEMSET(ctx->lsf_chunk, 0, sizeof(ctx->lsf_chunk));

    const uint16_t lsf_fi = m17_compose_frame_info(1, ctx->st, 0, 0, ctx->can, 0, 0);
    for (int i = 0; i < 16; i++) {
        ctx->m17_lsf[96 + i] = (lsf_fi >> (15 - i)) & 1;
    }

    ctx->dst = m17_encode_b40_callsign(ctx->dst, ctx->d40);
    ctx->src = m17_encode_b40_callsign(ctx->src, ctx->s40);

    m17_load_lsf_callsigns(ctx->m17_lsf, ctx->dst, ctx->src);
    ctx->crc_cmp = m17_attach_lsf_crc(ctx->m17_lsf, ctx->lsf_packed);
    m17_encode_lsf_for_rf(ctx->m17_lsf, ctx->m17_lsfs);
}

/* The inputs the stream encoder reads (m17_encoder_read_block()); a radio input only in a build with radio support. */
static int
m17_str_input_check(const dsd_opts* opts) {
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
        case AUDIO_IN_TCP:
        case AUDIO_IN_UDP: return 0;
        case AUDIO_IN_STDIN:
            if (opts->audio_in_stdin == NULL) {
                LOG_ERROR("M17 stream encoder has no STDIN audio handle\n");
                return -1;
            }
            return 0;
        case AUDIO_IN_RTL:
#ifdef USE_RADIO
            return 0;
#else
            LOG_ERROR("M17 stream encoder: this build has no radio input\n");
            return -1;
#endif
        default:
            LOG_ERROR(
                "M17 stream encoder cannot read the input %s: it reads Pulse audio, stdin, TCP or UDP audio, or a "
                "radio\n",
                opts->audio_in_dev[0] != '\0' ? opts->audio_in_dev : "selected");
            return -1;
    }
}

#ifdef USE_CODEC2
/* The selected Codec2 encoder's frame: 160 samples at 3200 bit/s (@p st 2), 320 at 1600 (3); 0 when it is missing or
   takes another frame size than its mode carries. */
static size_t
m17_str_codec_samples(const dsd_state* state, uint8_t st) {
    struct CODEC2* codec = st == 3 ? state->codec2_1600 : state->codec2_3200;
    if (codec == NULL) {
        LOG_ERROR("M17 stream encoder has no Codec2 %s encoder\n", st == 3 ? "1600" : "3200");
        return 0U;
    }
    /* Each mode carries one frame size: 160 samples at 3200 bit/s, 320 at 1600 (two frames, or one, a stream frame). */
    const int expected = st == 3 ? 320 : 160;
    const int samples = codec2_samples_per_frame(codec);
    if (samples != expected) {
        LOG_ERROR("M17 stream encoder: the Codec2 %s encoder takes %d samples a frame, not %d\n",
                  st == 3 ? "1600" : "3200", samples, expected);
        return 0U;
    }
    return (size_t)samples;
}
#endif

int
m17_str_prepare(dsd_opts* opts, dsd_state* state, m17_tx_prepared* tx) {
    if (!opts || !state || !tx) {
        return -1;
    }
    DSD_MEMSET(tx, 0, sizeof(*tx));
    if (m17_str_input_check(opts) != 0) {
        return -1;
    }
    tx->st = (state->m17_str_dt == 3) ? 3 : 2;
#ifdef USE_CODEC2
    tx->nsam = m17_str_codec_samples(state, tx->st);
    if (tx->nsam == 0U) {
        return -1;
    }
#else
    /* No Codec2: the stream still goes out, its frames sized for 3200 bit/s with zero-filled voice payloads, which a
       receiver's Codec2 decodes as noise, not silence; said once a session. */
    LOG_WARN("WARNING: this build has no Codec2 encoder: M17 stream frames (-fZ) carry no encoded voice, and receivers "
             "may play noise\n");
    tx->nsam = 160U;
#endif
    /* Last: a refusal above opens nothing. */
    const int use_ip = m17_open_udp_if_enabled(opts, state);
    if (use_ip < 0) {
        return -1;
    }
    tx->use_ip = use_ip;
    return 0;
}

void
m17_tx_release(dsd_opts* opts, m17_tx_prepared* tx) {
    if (!opts || !tx || tx->use_ip != 1) {
        return;
    }
    /* The socket the preparation opened, closed by the backend that opened it, and marked closed at once. */
    (void)dsd_m17_udp_hook_close(opts->m17_udp_sock);
    opts->m17_udp_sock = DSD_INVALID_SOCKET;
    tx->use_ip = 0;
}

static void
m17_str_init(m17_str_ctx* ctx, dsd_opts* opts, dsd_state* state, const m17_tx_prepared* tx) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->udpport = opts->m17_portno;
    ctx->can = 7;
    ctx->dst = 0;
    ctx->src = 0;
    ctx->st = tx->st;
    DSD_SNPRINTF(ctx->d40, sizeof(ctx->d40), "%s", "BROADCAST");
    DSD_SNPRINTF(ctx->s40, sizeof(ctx->s40), "%s", "DSD-neo  ");
    ctx->nsam = tx->nsam;
    ctx->voice1 = ctx->voice_frames[0];
    ctx->voice2 = ctx->voice_frames[1];
    ctx->sql_hit = 11;
    ctx->eot_out = 1;
    ctx->new_lsf = 1;
    m17_encoder_input_init(&ctx->input, state->m17_rate);
    m17_voice_chain_init(&ctx->voice_chain);

    DSD_MEMSET(mem, 0, M17_RRC_RECOMMENDED_TAPS * sizeof(float));
    DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
    opts->frame_m17 = 1;
    state->m17encoder_tx = 1;
    /* Frontend kind on purpose, not dsd_telemetry_is_active(): this asks whether a
     * terminal session is present to key the transmitter by hand. Without one -- a
     * headless run, or a host driving the engine programmatically -- transmission has
     * to start on its own or nothing would ever key it. */
    if (dsd_opts_frontend_active(opts) && state->m17_vox == 0) {
        state->m17encoder_tx = 0;
    }

    if (state->m17_can_en != -1) {
        ctx->can = state->m17_can_en;
    }
    if (state->str50c[0] != 0) {
        DSD_SNPRINTF(ctx->s40, sizeof(ctx->s40), "%s", state->str50c);
    }
    if (state->str50b[0] != 0) {
        DSD_SNPRINTF(ctx->d40, sizeof(ctx->d40), "%s", state->str50b);
    }
    if (strcmp(ctx->d40, "BROADCAST") == 0 || strcmp(ctx->d40, "ALL") == 0) {
        ctx->dst = 0xFFFFFFFFFFFFULL;
    }

    ctx->use_ip = tx->use_ip;
    m17_send_dead_air_frames(opts, state, ctx->nil, 25);

    dsd_nonce_fill(ctx->sid, sizeof(ctx->sid));

    m17_str_prepare_lsf(ctx);

    m17_setup_conn_disc_eotx(ctx->src, 0x41, ctx->conn, ctx->disc, ctx->eotx);
    if (ctx->use_ip == 1) {
        (void)dsd_m17_udp_hook_blaster(opts, state, 11, ctx->conn);
    }
}

static int
m17_str_run_iteration(m17_str_ctx* ctx) {
    m17_str_frame_ctx frame;
    DSD_MEMSET(&frame, 0, sizeof(frame));

    dsd_runtime_pump_controls(ctx->opts, ctx->state);
    const int read_result = m17_str_read_audio_inputs(ctx);
    if (read_result == M17_STR_READ_AGAIN) {
        /* Nothing is encoded from the block the wait gave up; the next iteration pumps the command first. */
        return M17_STR_READ_OK;
    }
    if (read_result != M17_STR_READ_OK) {
        return read_result;
    }
    m17_str_update_input_power(ctx);
    m17_str_decide_key(ctx);
    m17_str_apply_filters_and_gain(ctx);
    m17_str_encode_codec2(ctx, &frame);
    m17_str_build_stream_frame(ctx, &frame);
    ctx->state->m17_str_dt = ctx->st;
    m17_sync_monitored_tx_call(ctx->opts, ctx->state, ctx->dst, ctx->src, ctx->d40, ctx->s40, ctx->can,
                               &ctx->monitored_call_epoch);

    if (ctx->state->m17encoder_tx == 1) {
        m17_str_handle_tx_active(ctx, &frame);
    } else {
        m17_str_handle_tx_idle(ctx, &frame);
    }

    m17_str_iter_tail(ctx);
    return M17_STR_READ_OK;
}

/* A stream still open when the encoder stops (the input ended or failed, or an exit came between iterations), a manual
   unkey's pending end included: one silent frame with the EOS bit, the EOT marker and the dead air (issue #625). */
static void
m17_str_end_open(m17_str_ctx* ctx) {
    if (ctx->eot_out) {
        return;
    }
    m17_str_frame_ctx frame;
    DSD_MEMSET(&frame, 0, sizeof(frame));
    DSD_MEMSET(ctx->voice1, 0, sizeof(short) * ctx->nsam);
    DSD_MEMSET(ctx->voice2, 0, sizeof(short) * ctx->nsam);
    ctx->ending = 1;
    m17_str_decide_key(ctx);
    m17_str_encode_codec2(ctx, &frame);
    m17_str_build_stream_frame(ctx, &frame);
    m17_str_build_ip_frame(ctx, &frame);
    m17_str_end_stream(ctx, &frame);
}

static void
m17_str_finalize(m17_str_ctx* ctx) {
    m17_str_end_open(ctx);
    /* Whatever ended the last stream (a VOX or manual unkey just before the input stopped, or the end just sent), its
       frames play out before the engine closes a local output, which it does without a drain (issue #625). */
    dsd_drain_audio_output(ctx->opts);
    m17_end_monitored_tx_call(ctx->opts, ctx->state, &ctx->monitored_call_epoch);
    if (ctx->use_ip == 1) {
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 10, ctx->disc);
    }
}

int
m17_str_run(dsd_opts* opts, dsd_state* state, const m17_tx_prepared* tx) {
    if (!opts || !state || !tx || tx->nsam == 0U || tx->nsam > M17_STR_MAX_SAMPLES) {
        return -1;
    }
    m17_str_ctx ctx;
    m17_str_init(&ctx, opts, state, tx);

    int result = 0;
    while (!dsd_exitflag_load()) {
        const int iteration_result = m17_str_run_iteration(&ctx);
        if (iteration_result != M17_STR_READ_OK) {
            result = iteration_result == M17_STR_READ_ERROR ? -1 : 0;
            break;
        }
    }

    m17_str_finalize(&ctx);
    return result;
}

//encode and create audio of a Project M17 Stream signal
int
encodeM17STR(dsd_opts* opts, dsd_state* state) {
    m17_tx_prepared tx;
    if (m17_str_prepare(opts, state, &tx) != 0) {
        return -1;
    }
    const int result = m17_str_run(opts, state, &tx);
    m17_tx_release(opts, &tx);
    return result;
}

//encode and create audio of a Project M17 BERT signal
void
encodeM17BRT(dsd_opts* opts, dsd_state* state) {

    //initialize RRC memory buffer
    DSD_MEMSET(mem, 0, M17_RRC_RECOMMENDED_TAPS * sizeof(float));

    //NOTE: BERT will not use the nucrses terminal,
    //just strictly for making a BERT test signal

    uint8_t nil[368]; //empty array
    DSD_MEMSET(nil, 0, sizeof(nil));

    int i; //basic utility counter

    //send dead air with type 99
    for (i = 0; i < 25; i++) {
        encodeM17RF(opts, state, nil, 99);
    }

    //send preamble_b for the BERT frame
    encodeM17RF(opts, state, nil, 33);

    uint16_t lfsr = 1; //starting value of the LFSR

    while (!dsd_exitflag_load()) {
        // Drain UI commands so queued actions take effect during BERT loop
        dsd_runtime_pump_controls(opts, state);

        // BERT frames contain 197 continuous PRBS9 bits followed by 4 zero flush bits.
        uint8_t m17_b1[M17_BERT_PAYLOAD_BITS + M17_BERT_FLUSH_BITS];
        uint8_t m17_b4s[M17_PAYLOAD_BITS];
        int k = 0;
        int x = 0;
        DSD_MEMSET(m17_b1, 0, sizeof(m17_b1));
        DSD_MEMSET(m17_b4s, 0, sizeof(m17_b4s));
        m17_prbs9_fill_bits(&lfsr, m17_b1, M17_BERT_PAYLOAD_BITS);
        uint16_t consumed = 0U;
        k = (int)m17_bert_encode_type1_bits(m17_b1, m17_b4s, &consumed);
        x = (int)consumed;

        //debug K and X bit positions
        DSD_FPRINTF(stderr, " K: %d; X: %d", k, x);
        m17_print_brt_sequence(m17_b1);

        //convert bit array into symbols and RF/Audio
        encodeM17RF(opts, state, m17_b4s, 3);
    }
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    uint8_t nil[368];
    uint8_t can;
    unsigned long long int dst;
    unsigned long long int src;
    char d40[50];
    char s40[50];
    char text[M17_PACKET_MAX_APPLICATION_BYTES];
    uint8_t m17_lsf[240];
    uint8_t lsf_packed[30];
    uint16_t crc_cmp;
    uint8_t m17_lsfs[368];
    uint8_t m17_p1_full[M17_PACKET_MAX_FRAMES * M17_PACKET_CHUNK_BITS];
    uint8_t m17_p1_packed[M17_PACKET_MAX_TOTAL_BYTES];
    uint16_t app_len;
    int block;
    int ptr;
    int lst;
    uint8_t pbc;
    uint8_t eot;
    int use_ip;
    uint8_t conn[11];
    uint8_t disc[10];
    uint8_t eotx[10];
    uint8_t sid[2];
    uint8_t m17_ip_frame[8000];
    uint8_t m17_ip_packed[34 + M17_PACKET_MAX_APPLICATION_BYTES + M17_PACKET_CRC_BYTES];
} m17_pkt_ctx;

static void
m17_pkt_init_defaults(m17_pkt_ctx* ctx, dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->can = 7;
    DSD_SNPRINTF(ctx->d40, sizeof(ctx->d40), "%s", "BROADCAST");
    DSD_SNPRINTF(ctx->s40, sizeof(ctx->s40), "%s", "DSD-neo  ");
    DSD_SNPRINTF(ctx->text, sizeof(ctx->text), "%s",
                 "Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod tempor incididunt ut "
                 "labore et dolore magna aliqua. Ut enim ad minim veniam, quis nostrud exercitation ullamco "
                 "laboris nisi ut aliquip ex ea commodo consequat. Duis aute irure dolor in reprehenderit in "
                 "voluptate velit esse cillum dolore eu fugiat nulla pariatur. Excepteur sint occaecat cupidatat "
                 "non proident, sunt in culpa qui officia deserunt mollit anim id est laborum.");

    DSD_MEMSET(mem, 0, sizeof(mem));
    DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
    DSD_MEMSET(ctx->m17_lsf, 0, sizeof(ctx->m17_lsf));
    DSD_MEMSET(ctx->m17_lsfs, 0, sizeof(ctx->m17_lsfs));
    DSD_MEMSET(ctx->m17_p1_full, 0, sizeof(ctx->m17_p1_full));
    DSD_MEMSET(ctx->m17_p1_packed, 0, sizeof(ctx->m17_p1_packed));
    DSD_MEMSET(ctx->m17_ip_frame, 0, sizeof(ctx->m17_ip_frame));
    DSD_MEMSET(ctx->m17_ip_packed, 0, sizeof(ctx->m17_ip_packed));
}

static void
m17_pkt_apply_cli_overrides(m17_pkt_ctx* ctx) {
    if (ctx->state->m17_can_en != -1) {
        ctx->can = ctx->state->m17_can_en;
    }
    if (ctx->state->str50c[0] != 0) {
        DSD_SNPRINTF(ctx->s40, sizeof(ctx->s40), "%s", ctx->state->str50c);
    }
    if (ctx->state->str50b[0] != 0) {
        DSD_SNPRINTF(ctx->d40, sizeof(ctx->d40), "%s", ctx->state->str50b);
    }
    if (ctx->state->m17sms[0] != 0) {
        DSD_SNPRINTF(ctx->text, sizeof(ctx->text), "%s", ctx->state->m17sms);
    }
    if (strcmp(ctx->d40, "BROADCAST") == 0 || strcmp(ctx->d40, "ALL") == 0) {
        ctx->dst = 0xFFFFFFFFFFFFULL;
    }
}

static void
m17_pkt_prepare_lsf(m17_pkt_ctx* ctx) {
    const uint16_t lsf_fi = m17_compose_frame_info(0, 0, 0, 0, ctx->can, 0, 0);
    for (int i = 0; i < 16; i++) {
        ctx->m17_lsf[96 + i] = (lsf_fi >> (15 - i)) & 1;
    }

    ctx->dst = m17_encode_b40_callsign(ctx->dst, ctx->d40);
    ctx->src = m17_encode_b40_callsign(ctx->src, ctx->s40);
    m17_load_lsf_callsigns(ctx->m17_lsf, ctx->dst, ctx->src);
    ctx->crc_cmp = m17_attach_lsf_crc(ctx->m17_lsf, ctx->lsf_packed);
    m17_encode_lsf_for_rf(ctx->m17_lsf, ctx->m17_lsfs);
}

static void
m17_pkt_prepare_payload_layout(m17_pkt_ctx* ctx) {
    const size_t max_sms_text = M17_PACKET_MAX_APPLICATION_BYTES - 2U;
    const size_t text_len = strnlen(ctx->text, max_sms_text);

    DSD_FPRINTF(stderr, "\n SMS: ");
    for (size_t i = 0U; i < text_len; i++) {
        DSD_FPRINTF(stderr, "%c", (uint8_t)ctx->text[i]);
        if ((i % 71U) == 70U) {
            DSD_FPRINTF(stderr, "\n      ");
        }
    }
    DSD_FPRINTF(stderr, "\n");

    uint8_t last_frame_bytes = 0U;
    (void)m17_packet_prepare_sms_payload(ctx->text, ctx->m17_p1_packed, ctx->m17_p1_full, &ctx->app_len, &ctx->block,
                                         &last_frame_bytes, &ctx->crc_cmp);
    ctx->lst = last_frame_bytes;
}

static void
m17_pkt_print_full_payload(const m17_pkt_ctx* ctx) {
    DSD_FPRINTF(stderr, "\n M17 Packet      FULL: ");
    for (int i = 0; i < M17_PACKET_CHUNK_BYTES * ctx->block; i++) {
        if ((i % M17_PACKET_CHUNK_BYTES) == 0 && i != 0) {
            DSD_FPRINTF(stderr, "\n                       ");
        }
        DSD_FPRINTF(stderr, "%02X", ctx->m17_p1_packed[i]);
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
m17_pkt_send_mpkt_if_enabled(m17_pkt_ctx* ctx) {
    m17_setup_conn_disc_eotx(ctx->src, 0x41, ctx->conn, ctx->disc, ctx->eotx);
    if (ctx->use_ip == 1) {
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 11, ctx->conn);
    }

    int k = 0;
    for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 8; i++) {
            ctx->m17_ip_frame[k++] = (m17_ip_magic_mpkt[j] >> (7 - i)) & 1;
        }
    }

    dsd_nonce_fill(ctx->sid, sizeof(ctx->sid));
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 8; i++) {
            ctx->m17_ip_frame[k++] = (ctx->sid[j] >> (7 - i)) & 1;
        }
    }
    for (int i = 0; i < 224; i++) {
        ctx->m17_ip_frame[k++] = ctx->m17_lsf[i];
    }

    for (int i = 0; i < 34; i++) {
        ctx->m17_ip_packed[i] = (uint8_t)convert_bits_into_output(&ctx->m17_ip_frame[((size_t)i * 8)], 8);
    }
    for (uint16_t i = 0U; i < ctx->app_len; i++) {
        ctx->m17_ip_packed[i + 34] = ctx->m17_p1_packed[i];
    }

    const uint16_t ip_crc = m17_crc16(ctx->m17_ip_packed, (uint16_t)(34U + ctx->app_len));
    uint8_t crc_bits[16];
    DSD_MEMSET(crc_bits, 0, sizeof(crc_bits));
    for (int i = 0; i < 16; i++) {
        crc_bits[i] = (ip_crc >> (15 - i)) & 1;
    }
    for (int i = (int)(ctx->app_len + 34U), j = 0; i < (int)(ctx->app_len + 34U + 2U); i++, j++) {
        ctx->m17_ip_packed[i] = (uint8_t)convert_bits_into_output(&crc_bits[(size_t)j * 8], 8);
    }

    if (ctx->use_ip == 1) {
        const int udp_len = (int)(ctx->app_len + 34U + 2U);
        const int udp_return = dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, udp_len, ctx->m17_ip_packed);
        DSD_FPRINTF(stderr, " UDP IP Frame CRC: %04X; UDP RETURN: %d: LEN: %d; SENT: %d;", ip_crc, udp_return,
                    ctx->app_len, udp_len);
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 10, ctx->eotx);
        (void)dsd_m17_udp_hook_blaster(ctx->opts, ctx->state, 10, ctx->disc);
    }
}

static void
m17_pkt_send_lsf_once(m17_pkt_ctx* ctx, int* new_lsf) {
    if (*new_lsf != 1) {
        return;
    }
    DSD_FPRINTF(stderr, "\n M17 LSF    (ENCODER): ");
    m17_monitor_encoded_lsf(ctx->opts, ctx->state, ctx->m17_lsfs);
    DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
    encodeM17RF(ctx->opts, ctx->state, ctx->nil, 11);
    encodeM17RF(ctx->opts, ctx->state, ctx->m17_lsfs, 1);
    *new_lsf = 0;
    ctx->ptr = 0;
}

static void
m17_pkt_send_data_frame(m17_pkt_ctx* ctx) {
    uint8_t m17_p1[M17_PACKET_TYPE1_FLUSH_BITS];
    uint8_t m17_p4s[M17_PAYLOAD_BITS];
    DSD_MEMSET(m17_p1, 0, sizeof(m17_p1));
    DSD_MEMSET(m17_p4s, 0, sizeof(m17_p4s));

    const int chunk_bit_offset = ctx->ptr;
    ctx->ptr += M17_PACKET_CHUNK_BITS;
    if (ctx->ptr / 8 >= ctx->block * M17_PACKET_CHUNK_BYTES) {
        ctx->eot = 1;
        ctx->pbc = ctx->lst;
    }
    uint8_t metadata_byte = 0U;
    (void)m17_packet_metadata_byte(ctx->eot, ctx->pbc, &metadata_byte);
    m17_packet_build_type1_bits(&ctx->m17_p1_full[chunk_bit_offset], metadata_byte, m17_p1);
    (void)m17_packet_encode_type1_bits(m17_p1, m17_p4s, NULL);

    DSD_FPRINTF(stderr, "\n M17 Packet (ENCODER): ");
    for (int i = 0; i < 26; i++) {
        DSD_FPRINTF(stderr, "%02X", (uint8_t)convert_bits_into_output(&m17_p1[((size_t)i * 8)], 8));
    }
    encodeM17RF(ctx->opts, ctx->state, m17_p4s, 4);

    if (ctx->eot) {
        DSD_MEMSET(ctx->nil, 0, sizeof(ctx->nil));
        encodeM17RF(ctx->opts, ctx->state, ctx->nil, 55);
        /* As the stream encoder's end (m17_str_end_stream()): the last frame and the marker play out before the dead
           air could push them out of an asynchronous local output, and the dead air before the engine closes it. */
        dsd_drain_audio_output(ctx->opts);
        m17_send_dead_air_frames(ctx->opts, ctx->state, ctx->nil, 25);
        dsd_drain_audio_output(ctx->opts);
        dsd_exitflag_store(1);
    }
    ctx->pbc++;
}

static void
m17_pkt_run_loop(m17_pkt_ctx* ctx) {
    int new_lsf = 1;
    while (!dsd_exitflag_load()) {
        dsd_runtime_pump_controls(ctx->opts, ctx->state);
        m17_pkt_send_lsf_once(ctx, &new_lsf);
        m17_pkt_send_data_frame(ctx);
    }
}

int
m17_pkt_prepare(dsd_opts* opts, dsd_state* state, m17_tx_prepared* tx) {
    if (!opts || !state || !tx) {
        return -1;
    }
    DSD_MEMSET(tx, 0, sizeof(*tx));
    const int use_ip = m17_open_udp_if_enabled(opts, state);
    if (use_ip < 0) {
        return -1;
    }
    tx->use_ip = use_ip;
    return 0;
}

int
m17_pkt_run(dsd_opts* opts, dsd_state* state, const m17_tx_prepared* tx) {
    if (!opts || !state || !tx) {
        return -1;
    }
    m17_pkt_ctx ctx;
    m17_pkt_init_defaults(&ctx, opts, state);
    m17_pkt_apply_cli_overrides(&ctx);
    ctx.use_ip = tx->use_ip;
    if (!dsd_exitflag_load()) {
        dsd_input_processing_note_started(); /* set up: the run encodes from here (issue #1024) */
    }
    m17_send_dead_air_frames(opts, state, ctx.nil, 25);
    m17_pkt_prepare_lsf(&ctx);
    m17_pkt_prepare_payload_layout(&ctx);
    m17_pkt_print_full_payload(&ctx);
    m17_pkt_send_mpkt_if_enabled(&ctx);
    m17_pkt_run_loop(&ctx);
    m17_end_call(opts, state, DSD_CALL_END_EXPLICIT, 1);
    return 0;
}

//encode and create audio of a Project M17 PKT signal
int
encodeM17PKT(dsd_opts* opts, dsd_state* state) {
    m17_tx_prepared tx;
    if (m17_pkt_prepare(opts, state, &tx) != 0) {
        return -1;
    }
    const int result = m17_pkt_run(opts, state, &tx);
    m17_tx_release(opts, &tx);
    return result;
}

static void
m17_decode_pkt_print_text(const char* label, const uint8_t* input, int len) {
    DSD_FPRINTF(stderr, "%s", label);
    for (int i = 0; i < len; i++) {
        if (input[i] == '\0') {
            break;
        }
        DSD_FPRINTF(stderr, "%c", input[i]);
        if (((i + 1) % 71) == 0) {
            DSD_FPRINTF(stderr, "\n      ");
        }
    }
}

static void
m17_decode_pkt_print_extended_csd(const uint8_t* input, int len) {
    struct m17_extended_callsign_result ext;
    const size_t input_len = (len > 0) ? (size_t)len : 0U;
    if (m17_parse_extended_callsign_meta(input, input_len, &ext) != 0) {
        DSD_FPRINTF(stderr, " Invalid Extended Callsign META;");
        return;
    }

    DSD_FPRINTF(stderr, " CF1: %s", ext.field1_csd);
    if (ext.has_field2 != 0U) {
        DSD_FPRINTF(stderr, " REF: %s", ext.field2_csd);
    }
}

static void
m17_decode_pkt_print_gnss_source(uint8_t data_source) {
    switch (data_source) {
        case 0: DSD_FPRINTF(stderr, " M17 Client;"); break;
        case 1: DSD_FPRINTF(stderr, " OpenRTX;"); break;
        default: DSD_FPRINTF(stderr, " Other Data Source: %0X;", data_source); break;
    }
}

static void
m17_decode_pkt_print_station_type(uint8_t station_type) {
    switch (station_type) {
        case 0: DSD_FPRINTF(stderr, " Fixed Station;"); break;
        case 1: DSD_FPRINTF(stderr, " Mobile Station;"); break;
        case 2: DSD_FPRINTF(stderr, " Handheld;"); break;
        default: DSD_FPRINTF(stderr, " Reserved Station Type: %02X;", station_type); break;
    }
}

static void
m17_print_gnss(const struct m17_gnss_result* gnss, m17_gnss_verdict verdict) {
    if (verdict == M17_GNSS_ADMITTED) {
        DSD_FPRINTF(stderr, "\n GPS: (%f, %f);", gnss->latitude_deg, gnss->longitude_deg);
    } else if (verdict == M17_GNSS_REFUSED) {
        DSD_FPRINTF(stderr, "\n GPS: (refused);");
    } else {
        DSD_FPRINTF(stderr, "\n GPS Not Valid;");
    }

    if ((gnss->validity & M17_GNSS_VALID_ALTITUDE) != 0U) {
        DSD_FPRINTF(stderr, " Altitude: %.1f m;", gnss->altitude_m);
    }
    if ((gnss->validity & M17_GNSS_VALID_VELOCITY) != 0U) {
        DSD_FPRINTF(stderr, " Speed: %.1f km/h;", gnss->speed_kmh);
        if ((gnss->out_of_range_fields & M17_GNSS_VALID_VELOCITY) == 0U) {
            DSD_FPRINTF(stderr, " Bearing: %u Degrees;", gnss->bearing_deg);
        } else {
            DSD_FPRINTF(stderr, " Bearing: Invalid;");
        }
    }
    if ((gnss->validity & M17_GNSS_VALID_RADIUS) != 0U) {
        /* On the GPS line: a part of the report carries the producer's label (issue #800, D10). */
        if (gnss->radius_exponent >= 7U) {
            /* Code 7 is every radius above 64 m (M17 spec 2.0.11: radii above 128 m are encoded as 7 too; the M17
               Project's libm17 encoder gives 7 to any radius over 64 m): a lower bound, as m17_gnss_fill_fix() records
               it, never 128 m. */
            DSD_FPRINTF(stderr, " Radius: >64 m;");
        } else {
            DSD_FPRINTF(stderr, " Radius: %.1f m;", gnss->radius_m);
        }
    }
    if (gnss->invalid_zero_fields != 0U) {
        DSD_FPRINTF(stderr, " Nonzero Invalid Fields: %X;", gnss->invalid_zero_fields);
    }

    m17_decode_pkt_print_gnss_source(gnss->data_source);
    m17_decode_pkt_print_station_type(gnss->station_type);
}

static void
m17_decode_pkt_print_meta_or_arb(struct m17_meta_text_assembler* text, const uint8_t* input, int len,
                                 uint32_t protocol) {
    DSD_FPRINTF(stderr, " ");
    if (protocol == 0x80U) {
        if (len < (int)M17_META_BYTES) {
            DSD_FPRINTF(stderr, " Invalid Text META;");
            return;
        }
        struct m17_meta_text_block block;
        if (m17_meta_text_parse_block(input, &block) != 0) {
            DSD_FPRINTF(stderr, " Invalid Text META;");
            return;
        }
        if (block.has_text == 0U) {
            DSD_FPRINTF(stderr, " No Text Data;");
            return;
        }

        DSD_FPRINTF(stderr, "%u/%u; ", (unsigned)(block.block_index + 1U), (unsigned)block.total_blocks);
        for (uint8_t i = 0U; i < M17_TEXT_BLOCK_BYTES; i++) {
            DSD_FPRINTF(stderr, "%c", block.text[i]);
        }

        /* A block joins only the assembler of the transmission it arrived in, and only from content whose check
           passed (a checked LSF's META, a packet whose CRC passed); otherwise it is shown and nothing more. */
        if (text != NULL) {
            char assembled[M17_TEXT_MAX_BYTES + 1U];
            uint8_t assembled_len = 0U;
            DSD_MEMSET(assembled, 0, sizeof(assembled));
            if (m17_meta_text_assembler_push(text, &block, assembled, &assembled_len) > 0) {
                DSD_FPRINTF(stderr, " Complete: %s", assembled);
            }
        }
        return;
    }

    if (protocol == 0x83U && len > 0) {
        uint8_t segment_num = 1U;
        uint8_t segment_len = 1U;
        (void)m17_meta_text_segment_info((uint8_t)protocol, input[0], &segment_num, &segment_len);
        DSD_FPRINTF(stderr, "%d/%d; ", segment_num, segment_len);
        for (int i = 1; i < len; i++) {
            DSD_FPRINTF(stderr, "%c", input[i]);
        }
        return;
    }

    for (int i = 0; i < len; i++) {
        DSD_FPRINTF(stderr, "%c", input[i]);
    }
}

static void
m17_decode_pkt_print_hex(const uint8_t* input, int len) {
    DSD_FPRINTF(stderr, " ");
    for (int i = 0; i < len; i++) {
        DSD_FPRINTF(stderr, "%02X", input[i]);
    }
}

int
m17_decode_pkt_should_report_encrypted(const dsd_state* state, uint32_t protocol) {
    if (state == NULL || state->m17_enc == 0 || state->m17_payload_decrypted != 0U) {
        return 0;
    }
    if (protocol == 0x69U || (protocol >= 0x80U && protocol <= 0x83U)) {
        return 0;
    }
    return 1;
}

static void
m17_decode_pkt_dispatch_payload(struct m17_meta_text_assembler* text, const uint8_t* payload, int payload_len,
                                uint32_t protocol) {
    switch (protocol) {
        case 0x05: m17_decode_pkt_print_text("\n SMS: ", payload, payload_len); break;
        case 0x07: m17_decode_pkt_print_text(" TLE:\n", payload, payload_len); break;
        /* An ECD in a packet carries the META layout behind its specifier. GNSS position data has no packet protocol
           (M17 reserves only 0x00-0x06; 0x81 names META here and 0x91 nothing): such a packet is shown, never read
           as a position (issue #800 D13). */
        case 0x82: m17_decode_pkt_print_extended_csd(payload, payload_len); break;
        case 0x80:
        case 0x83:
        case 0x89:
        case 0x99: m17_decode_pkt_print_meta_or_arb(text, payload, payload_len, protocol); break;
        default: m17_decode_pkt_print_hex(payload, payload_len); break;
    }
}

/* Decode a whole packet (or the 1600 bit/s arbitrary data, shown the same way). @p text: the assembler of the
   transmission whose checked content this is; NULL to show the packet only. */
static void
decodeM17PKT(const dsd_opts* opts, const dsd_state* state, struct m17_meta_text_assembler* text, const uint8_t* input,
             int len) {
    //Decode the completed packet
    UNUSED(opts);
    if (input == NULL || len <= 0) {
        return;
    }

    struct m17_packet_protocol_result protocol_spec;
    if (m17_packet_protocol_decode(input, (size_t)len, &protocol_spec) != 0) {
        DSD_FPRINTF(stderr, " Protocol: Invalid;");
        m17_decode_pkt_print_hex(input, len);
        return;
    }

    const uint32_t protocol = protocol_spec.identifier;
    const uint8_t* payload = input + protocol_spec.length;
    const int payload_len = len - (int)protocol_spec.length;
    const char* protocol_name = m17_packet_protocol_name_u32(protocol);
    DSD_FPRINTF(stderr, " Protocol:");
    if (protocol_name != NULL) {
        DSD_FPRINTF(stderr, " %s;", protocol_name);
    } else {
        DSD_FPRINTF(stderr, " Res/Unk: %06X;", protocol);
    }

    if (!m17_can_matches_state(state)) {
        DSD_FPRINTF(stderr, " CAN Filtered;");
        return;
    }

    if (m17_decode_pkt_should_report_encrypted(state, protocol)) {
        DSD_FPRINTF(stderr, " *Encrypted*");
        return;
    }

    m17_decode_pkt_dispatch_payload(text, payload, payload_len, protocol);
}

static void
m17_soft_depuncture_p3(const uint16_t* soft_bits, uint16_t* depunc) {
    int bit_index = 0;
    for (int i = 0; i < M17_PACKET_TYPE2_BITS; i++) {
        if (m17_puncture_pattern_3[i % M17_PUNCTURE_P3_LEN] == 1) {
            depunc[i] = soft_bits[bit_index++];
        } else {
            depunc[i] = 0x7FFF;
        }
    }
}

int
m17_pkt_ptr_clamped(int pbc_count) {
    int ptr = pbc_count * M17_PACKET_CHUNK_BYTES;
    if (ptr > M17_PACKET_MAX_TOTAL_BYTES) {
        return M17_PACKET_MAX_TOTAL_BYTES;
    }
    if (ptr < 0) {
        return 0;
    }
    return ptr;
}

static void
m17_pkt_log_counter(int pbc_count, uint8_t counter, uint8_t eot) {
    if (eot == 0U) {
        DSD_FPRINTF(stderr, " CNT: %02d; PBC: %02d; EOT: %d;", pbc_count, counter, eot);
    } else {
        DSD_FPRINTF(stderr, " CNT: %02d; LST: %02d; EOT: %d;", pbc_count, counter, eot);
    }
}

static void
m17_pkt_log_frame_if_enabled(const dsd_opts* opts, const uint8_t* pkt_packed) {
    if (opts->payload != 1) {
        return;
    }
    DSD_FPRINTF(stderr, "\n pkt: ");
    for (int i = 0; i < 26; i++) {
        DSD_FPRINTF(stderr, " %02X", pkt_packed[i]);
    }
}

static void
m17_pkt_log_final_if_enabled(const dsd_opts* opts, const dsd_state* state, int end, uint16_t crc_cmp,
                             uint16_t crc_ext) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n PKT:");
    for (int i = 0; i < end; i++) {
        if ((i % M17_PACKET_CHUNK_BYTES) == 0 && i != 0) {
            DSD_FPRINTF(stderr, "\n     ");
        }
        DSD_FPRINTF(stderr, " %02X", state->m17_pkt[i]);
    }
    DSD_FPRINTF(stderr, "\n      CRC - C: %04X; E: %04X", crc_cmp, crc_ext);
}

/* How far one M17 frame ends after the one before it (M17 spec 2.0.11: 8 sync and 184 payload symbols), and the slack
   either way a packet frame's end may stand from that and still be the next frame: a few symbols of timing slip, far
   less than the frame a wholly lost one would add. */
enum { M17_PACKET_FRAME_SYMBOLS = 192, M17_PACKET_SPACING_SLACK = 32 };

/* The strict RF packet rule (decided, issue #890): an RF packet is decoded and credited only when its own CRC-checked
   packet-mode LSF frame is followed by its chunks 0, 1, 2, ... in order, each ending exactly one frame (within
   M17_PACKET_SPACING_SLACK) after the frame before, up to its EOF. The chunk counters and the EOF's byte count are not
   covered by the packet's CRC (M17 spec 2.0.11, Packet Frames), so anything else (a counter out of order, a frame lost
   or cut, a CRC-failed LSF frame, no extension to hold the assembly) drops the whole packet, and nothing more is
   assembled until the next checked LSF frame arms the assembler again (m17_state_ext::pkt_armed). */

/* Drop the packet being assembled and stop assembling until the next checked LSF frame. Never allocates. */
static void
m17_pkt_disarm(dsd_state* state) {
    DSD_MEMSET(state->m17_pkt, 0, sizeof(state->m17_pkt));
    state->m17_pbc_ct = 0;
    m17_state_ext* g = m17_state_ext_find(state);
    if (g != NULL) {
        g->pkt_armed = 0U;
    }
}

/* A checked packet-mode LSF frame ends here: a packet starts, its chunk 0 due one frame on. @p g: the extension that LSF
   frame obtained (m17_finalize_lsf_crc()); with none (out of memory) nothing is armed, and its packet is not decoded,
   even if a later request made one. */
static void
m17_pkt_arm(dsd_state* state, m17_state_ext* g) {
    m17_pkt_disarm(state);
    if (g != NULL) {
        g->pkt_armed = 1U;
        g->pkt_ref_symbol = state->symbolcnt;
        g->pkt_ref_epoch = state->symbol_clock_epoch;
    }
}

/* Whether the packet frame now ending (dsd_state::symbolcnt) is the next frame of an armed assembly: one frame after
   the frame before it. */
static int
m17_pkt_in_step(const dsd_state* state) {
    const m17_state_ext* g = m17_state_ext_find(state);
    if (g == NULL || g->pkt_armed == 0U || g->pkt_ref_epoch != state->symbol_clock_epoch) {
        /* Not armed, or the symbol clock was restarted since the frame before (a rewound file, another input): the
           count since then measures nothing of this reception. */
        return 0;
    }
    const uint32_t since = state->symbolcnt - g->pkt_ref_symbol;
    return since >= (uint32_t)(M17_PACKET_FRAME_SYMBOLS - M17_PACKET_SPACING_SLACK)
           && since <= (uint32_t)(M17_PACKET_FRAME_SYMBOLS + M17_PACKET_SPACING_SLACK);
}

/* A packet's last frame (a valid EOF): the packet transmission ends, whether its packet was whole and its CRC passed
   or not. A packet is a whole transmission with its own LSF (M17 spec 2.0.11, Packet Mode), so its call ends and all of
   it goes at the next transmission's first frame (m17_retire_if_ended()); until then its evidence stands for its EOT
   marker. */
static void
m17_pkt_end_transmission(const dsd_opts* opts, dsd_state* state) {
    m17_pkt_disarm(state);
    m17_end_call(opts, state, DSD_CALL_END_EXPLICIT, 1);
    state->m17_tx_ended = 1U;
}

int
m17_pkt_finalize_eot(const dsd_opts* opts, dsd_state* state, uint16_t app_len, int end) {
    if (opts == NULL || state == NULL) {
        return 0;
    }
    if (app_len > M17_PACKET_MAX_APPLICATION_BYTES) {
        app_len = M17_PACKET_MAX_APPLICATION_BYTES;
    }
    if (app_len == 0U) {
        /* No application byte (M17 Packet Data begins with its protocol byte): two bytes FF FF are the CRC of nothing,
           which is no proof of anything. Nothing is decoded or credited; the packet transmission ends. */
        DSD_FPRINTF(stderr, " PKT empty;");
        m17_pkt_end_transmission(opts, state);
        return 0;
    }
    const uint16_t crc_cmp = m17_crc16(state->m17_pkt, app_len);
    const uint16_t crc_ext = (uint16_t)(((uint16_t)state->m17_pkt[app_len] << 8U) | state->m17_pkt[app_len + 1U]);

    if (crc_cmp == crc_ext) {
        /* A CRC-16 over the reassembled packet is proof the chain that carried it was real. */
        m17_confirm_note_evidence(opts, state, M17_EVIDENCE_STRONG);
        m17_report_scan_activity(opts, state, 1);
    }

    if (crc_cmp == crc_ext || opts->aggressive_framesync == 0) {
        /* Only a packet whose CRC passed is the transmission's text; one -F shows despite a failed CRC commits nothing
           and clears nothing. */
        decodeM17PKT(opts, state, crc_cmp == crc_ext ? m17_transmission_text(state) : NULL, state->m17_pkt, app_len);
    }
    if (crc_cmp != crc_ext) {
        DSD_FPRINTF(stderr, " (CRC ERR) ");
    }

    m17_pkt_log_final_if_enabled(opts, state, end, crc_cmp, crc_ext);
    m17_pkt_end_transmission(opts, state);
    return crc_cmp == crc_ext ? 1 : 0;
}

/* Decodes the frame's @p soft_symbols. Returns the frame's own verdict (m17_packet_take_chunk()): non-zero for a chunk
 * taken in order or an EOF whose packet's CRC passed; every rejection there is a check this frame ran and failed, which
 * is what the SPS hunt wants to hear about (#419). */
static int
m17_process_packet_frame(const dsd_opts* opts, dsd_state* state, const float* soft_symbols) {

    uint16_t m17_soft_bits[M17_PAYLOAD_BITS];   //368 soft costs (de-interleaved and de-scrambled)
    uint16_t m17_depunc[M17_PACKET_TYPE2_BITS]; //420 weighted values after depuncturing
    uint8_t pkt_packed[50];
    uint8_t pkt_bytes[48];

    m17_lich_reset(state);
    DSD_MEMSET(m17_soft_bits, 0, sizeof(m17_soft_bits));
    DSD_MEMSET(m17_depunc, 0, sizeof(m17_depunc));

    DSD_MEMSET(pkt_packed, 0, sizeof(pkt_packed));
    DSD_MEMSET(pkt_bytes, 0, sizeof(pkt_bytes));

    m17_soft_bits_from_symbols(soft_symbols, state, m17_soft_bits);
    m17_soft_depuncture_p3(m17_soft_bits, m17_depunc);
    (void)viterbi_decode(pkt_bytes, m17_depunc, M17_PACKET_TYPE2_BITS);
    DSD_MEMCPY(pkt_packed, pkt_bytes + 1, 26);
    return m17_packet_take_chunk(opts, state, pkt_packed);
}

int
m17_packet_take_chunk(const dsd_opts* opts, dsd_state* state, const uint8_t* pkt_packed) {
    if (opts == NULL || state == NULL || pkt_packed == NULL) {
        return 0;
    }
    const int in_step = m17_pkt_in_step(state);
    m17_state_ext* g = m17_state_ext_find(state);
    if (g != NULL) {
        g->pkt_ref_symbol = state->symbolcnt;
        g->pkt_ref_epoch = state->symbol_clock_epoch;
    }
    uint8_t counter = 0U;
    uint8_t eot = 0U;
    if (m17_packet_parse_metadata_byte(pkt_packed[25], &eot, &counter) != 0) {
        DSD_FPRINTF(stderr, " PKT metadata invalid;\n");
        m17_pkt_disarm(state);
        return 0;
    }
    uint16_t app_len = 0U;
    const int in_order = eot != 0U || counter == (uint8_t)state->m17_pbc_ct;
    const int whole_eof =
        eot == 0U || m17_packet_app_bytes_from_eof((uint8_t)state->m17_pbc_ct, counter, &app_len) == 0;
    if (!in_step || !in_order || !whole_eof) {
        /* Not the next frame of a packet its checked LSF frame started (the strict RF packet rule): the whole packet is
           dropped. A valid last frame (EOF) still ends the packet transmission (issue #890). */
        DSD_FPRINTF(stderr, " PKT not whole: dropped;\n");
        if (eot != 0U) {
            m17_pkt_end_transmission(opts, state);
        } else {
            m17_pkt_disarm(state);
        }
        return 0;
    }

    const int ptr = m17_pkt_ptr_clamped(state->m17_pbc_ct);
    m17_pkt_log_counter(state->m17_pbc_ct, counter, eot);
    DSD_MEMCPY(state->m17_pkt + ptr, pkt_packed, M17_PACKET_CHUNK_BYTES);
    m17_pkt_log_frame_if_enabled(opts, pkt_packed);
    if (eot != 0U) {
        /* The EOF's verdict is its packet's CRC: an empty packet, or one whose CRC failed, earns no consumption credit
           (it still ends the transmission, and -F still shows a failed one). */
        const int taken = m17_pkt_finalize_eot(opts, state, app_len, ptr + counter);
        DSD_FPRINTF(stderr, "\n");
        return taken;
    }
    if (state->m17_pbc_ct >= (M17_PACKET_MAX_FRAMES - 1)) {
        DSD_FPRINTF(stderr, " PKT frame count overflow;\n");
        m17_pkt_disarm(state);
        return 0;
    }
    state->m17_pbc_ct++;
    /* A chunk the packet's CRC checks only at its end-of-transmission frame: the quiet check waits for it. */
    m17_confirm_note_unchecked_frame(opts, state);
    DSD_FPRINTF(stderr, "\n");
    return 1;
}

//WIP PKT decoder - soft symbol enhanced
int
processM17PKT(dsd_opts* opts, dsd_state* state) {
    float soft_symbols[M17_PAYLOAD_SYMBOLS]; //Raw float symbol values for soft-decision Viterbi
    DSD_MEMSET(soft_symbols, 0, sizeof(soft_symbols));

    /* A packet frame a carrier boundary split (issue #575) or an input interruption cut (a Signal search left it, or a
       live read gave up on a stalled input) adds no chunk and ends, decodes and confirms no packet: the rest of it is
       another carrier's or erasures the reader stood in, which the soft Viterbi decode reads as symbols. It is
       dropped, as on a sync loss. */
    const uint32_t carrier_seq = state->carrier_seq;
    m17_capture_soft_symbols(opts, state, soft_symbols);
    /* The input ended inside the frame (a symbol or binary capture's end, a short read, shutdown, a fallback to
       another input): past the end the reader stood in silence or erasures, so the frame counts as cut. */
    dsd_state_note_input_end(state, dsd_exitflag_load() == 1);
    if (dsd_state_frame_read_lost(state, carrier_seq)) {
        /* The lost frame was one of the packet's: the whole packet goes (the strict RF packet rule), whatever the
           symbol count since the frame before says (a cut read counts no stood-in symbols). */
        m17_pkt_disarm(state);
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }

    /* A packet frame that follows a decoded EOS is the next transmission's: its packet is never decoded under the ended
       stream's CAN or encryption (issue #890). */
    m17_retire_if_ended(state);
    m17_confirm_begin_frame(state);
    const int decoded = m17_process_packet_frame(opts, state, soft_symbols);
    m17_confirm_end_frame(state);
    /* Every packet frame answers for itself (m17_packet_take_chunk()): a chunk taken in order, or an EOF whose packet's
       CRC passed. Anything the strict RF packet rule rejects earns no consumption credit, though the transmission's
       confirmation stands for its EOT marker. */
    return decoded != 0 ? 1 : 0;
} //end processM17PKT

static const uint8_t m17_ip_ackn[4] = {0x41, 0x43, 0x4B, 0x4E};
static const uint8_t m17_ip_nack[4] = {0x4E, 0x41, 0x43, 0x4B};
static const uint8_t m17_ip_conn[4] = {0x43, 0x4F, 0x4E, 0x4E};
static const uint8_t m17_ip_disc[4] = {0x44, 0x49, 0x53, 0x43};
static const uint8_t m17_ip_ping[4] = {0x50, 0x49, 0x4E, 0x47};
static const uint8_t m17_ip_pong[4] = {0x50, 0x4F, 0x4E, 0x47};
static const uint8_t m17_ip_eotx[4] = {0x45, 0x4F, 0x54, 0x58};

typedef struct m17_ip_ctrl_desc {
    const uint8_t* magic;
    const char* label;
    int dump_len;
    int print_source;
    int print_module;
    int drop_carrier;
} m17_ip_ctrl_desc;

static void
m17_ip_bits_from_bytes(const uint8_t* ip_frame, size_t count, uint8_t* ip_bits) {
    int k = 0;
    for (size_t i = 0; i < count; i++) {
        for (int j = 0; j < 8; j++) {
            ip_bits[k++] = (ip_frame[i] >> (7 - j)) & 1U;
        }
    }
}

static void
m17_ip_dump_bytes_wrapped(const uint8_t* ip_frame, int len, int wrap, const char* indent) {
    for (int i = 0; i < len; i++) {
        if ((i % wrap) == 0) {
            DSD_FPRINTF(stderr, "\n%s", indent);
        }
        DSD_FPRINTF(stderr, "[%02X]", ip_frame[i]);
    }
}

static void
m17_ip_dump_bytes_spaced(const uint8_t* ip_frame, int len, int wrap, const char* indent) {
    for (int i = 0; i < len; i++) {
        if ((i % wrap) == 0) {
            DSD_FPRINTF(stderr, "\n%s", indent);
        }
        DSD_FPRINTF(stderr, "%02X ", ip_frame[i]);
    }
}

static void
m17_ip_copy_lsf_from_bits(dsd_state* state, const uint8_t* ip_bits) {
    for (int i = 0; i < 224; i++) {
        state->m17_lsf[i] = ip_bits[i + 48];
    }
}

/* The link setup in an IP stream frame's bits, parsed: 1 when its fields can be used (m17_lsf_result_usable()) and it
   is a stream-mode LSF (M17 spec 2.0.11, Stream Mode: the Packet/Stream bit 1). Packet traffic has its own datagram
   (MPKT); a packet-mode LSF in a stream datagram is nothing. */
static int
m17_ip_frame_lsf(const uint8_t* ip_bits, struct m17_lsf_result* res) {
    uint8_t lsf[M17_LSF_BYTES * 8];
    DSD_MEMSET(lsf, 0, sizeof(lsf));
    for (int i = 0; i < M17_LSF_LSD_BITS; i++) {
        lsf[i] = ip_bits[i + 48];
    }
    if (m17_parse_lsf(lsf, sizeof(lsf), res) != 0 || res->packet_stream == 0U) {
        return 0;
    }
    return m17_lsf_result_usable(res);
}

/* The open network stream ended: by its EOT or a matching EOTX or DISC (@p in_band_end 1: the carrier goes with it), or
   by another stream replacing it (0: the next stream's frame follows at once). Its call ends, its stream (ID and
   station) is ignored from now until frame 0 starts it again, and everything held from it is dropped
   (m17_confirm_reset(), the one boundary): the next stream starts with nothing of this one. */
static void
m17_ip_end_stream(const dsd_opts* opts, dsd_state* state, dsd_call_end_reason reason, int in_band_end) {
    m17_end_call(opts, state, reason, 0);
    /* A later stream that reuses its ID is another transmission. */
    m17_gnss_tx_end(state);
    m17_signature_end_transmission(state);
    m17_ip_note_ended(state, state->m17_ip_stream_sid, state->m17_ip_stream_src, 1);
    m17_confirm_reset(state);
    if (in_band_end) {
        state->carrier = 0;
        state->synctype = DSD_SYNC_NONE;
    }
}

/* Whether frame number @p fn comes after @p last in a stream. An unsigned stream numbers on through the 15-bit
   counter's wrap (0x7FFF to 0): a frame half the counter or more behind is a late one. A signed stream (@p is_signed)
   never wraps (M17 spec 2.0.11, Digital Signatures: signature use takes the counter's last four numbers, 0x7FFC to
   0x7FFF, for the signature frames after the voice), so its numbers only rise: a voice frame delayed past a signature
   frame is late, never a few frames ahead. */
static int
m17_ip_fn_after(uint16_t fn, uint16_t last, int is_signed) {
    if (is_signed) {
        return fn > last;
    }
    const uint16_t ahead = (uint16_t)((fn - last) & M17_STREAM_FRAME_COUNTER_MAX);
    return ahead != 0U && ahead < 0x4000U;
}

/* The open stream's next frame (@p fn, @p is_signed its LSF's signature bit): 1 when taken, 0 when it is a copy or a
   late datagram. Signed once, signed for the rest of the stream: a datagram whose LSF says otherwise does not reopen
   the counter's wrap. A signed datagram's order is checked as signed, but the stream becomes signed only when one is
   taken: a rejected copy (another stream's of the same ID and station, its end received) changes nothing. */
static int
m17_ip_continue_stream(dsd_state* state, uint16_t fn, int is_signed) {
    const int signed_stream = state->m17_ip_stream_signed != 0U || is_signed;
    if (!m17_ip_fn_after(fn, state->m17_ip_stream_last_fn, signed_stream)) {
        return 0;
    }
    state->m17_ip_stream_last_fn = fn;
    state->m17_ip_stream_signed = (uint8_t)(signed_stream ? 1U : 0U);
    return 1;
}

/* Whether frame @p fn of a stream that is not the open one (@p sid of station @p src) may open it. An ended stream
   opens again only at frame 0, which forgets its end. Once the ended-stream table had to forget one (fail closed), an
   ended stream it forgot cannot be told from one never heard, so a stream neither open nor remembered opens only at
   frame 0 too. */
static int
m17_ip_may_open(dsd_state* state, uint16_t sid, uint64_t src, uint16_t fn) {
    if (m17_ip_stream_ended(state, sid, src)) {
        if (fn != 0U) {
            return 0; /* the ended stream's datagram, delivered late */
        }
        m17_ip_note_ended(state, sid, src, 0);
        return 1;
    }
    return fn == 0U || !m17_ip_ended_forgot(state);
}

/* Whether a frame of network stream @p sid whose LSF is @p res (the station it names), frame number @p fn (@p eot its
   EOT bit), opens a stream or continues the open one (1), or is dropped (0). */
static int
m17_ip_admit_frame(const dsd_opts* opts, dsd_state* state, uint16_t sid, const struct m17_lsf_result* res, uint16_t fn,
                   uint8_t eot) {
    const uint64_t src = res->src;
    const int open = state->m17_ip_stream == DSD_M17_IP_STREAM_OPEN;
    if (open && sid == state->m17_ip_stream_sid && src == state->m17_ip_stream_src) {
        return m17_ip_continue_stream(state, fn, res->signature != 0U);
    }
    /* A final frame that is not the open stream's does not replace it (it would end at once, taking the open stream
       with it); frame 0 (a one-frame stream) is a stream start like any frame 0. It is that stream's end all the same:
       the stream is remembered as ended, so an earlier frame of it arriving late opens nothing either. With no stream
       open, a final frame is a stream joined at its end. */
    if (open && eot != 0U && fn != 0U) {
        m17_ip_note_ended(state, sid, src, 1);
        return 0;
    }
    if (!m17_ip_may_open(state, sid, src, fn)) {
        return 0;
    }
    /* The ended-stream table must take this stream's end: no stream opens without it. The frame is refused; when it
       is a final frame (its EOT bit, CRC-checked) the end it carries could not be recorded, which is a lost end (fail
       closed). Any other frame lost nothing: a later frame of the stream may open it once the table can be made. */
    m17_state_ext* g = m17_ext_st(state);
    if (g == NULL) {
        if (eot != 0U) {
            state->m17_ip_ended_lost = 1U;
        }
        return 0;
    }
    if (open) {
        /* Another stream (ID or station) replaces the open one, whose end was lost: that one is over, its call ends
           before the next is published (so the two transmissions are two calls), and its late datagrams are ignored
           too. */
        m17_ip_end_stream(opts, state, DSD_CALL_END_EXPLICIT, 0);
    }
    m17_confirm_reset(state);
    state->m17_ip_stream = DSD_M17_IP_STREAM_OPEN;
    state->m17_ip_stream_sid = sid;
    state->m17_ip_stream_src = src;
    state->m17_ip_stream_last_fn = fn;
    state->m17_ip_stream_signed = (uint8_t)(res->signature != 0U ? 1U : 0U);
    g->ip_stream_gen++;
    return 1;
}

/*
 * A network stream frame whose CRC passed (M17 IP stream frame: stream ID, LSF, frame number with the EOT bit,
 * payload), by one rule set that fails closed (issue #890):
 * - a frame whose own link setup cannot be used (reserved TYPE fields, an invalid address, a packet-mode LSF) is
 *   nothing: the previous stream's type, encryption and CAN never stand in for it;
 * - each frame number of a stream (its stream ID and the station its LSF names) is used once and in order (an unsigned
 *   stream through the 15-bit counter's wrap; a signed one never wraps): a copy, or a datagram arriving after a later
 *   one, is dropped before playback and everything else;
 * - another stream ID or station opens a stream, ending the open one; a final frame (EOT) other than frame 0 is taken
 *   only for the open stream, and ends the stream it names all the same;
 * - after a stream ended (its EOT, a matching EOTX or DISC, or another stream replacing it) every datagram of it (its
 *   stream ID and station) is ignored until frame 0 starts it again; once the ended-stream table had to forget one, a
 *   stream neither open nor remembered starts only at frame 0. Accepted limit: a copy of a one-frame stream's frame 0
 *   arriving after its EOT starts it again and may open a second call row.
 * M17 signatures are not verified on network streams: a signed stream is reported so from its link setup.
 */
static void
m17_ip_take_stream_frame(const dsd_opts* opts, dsd_state* state, const uint8_t* ip_frame, const uint8_t* ip_bits,
                         const uint8_t* payload) {
    const uint16_t sid = (uint16_t)convert_bits_into_output(&ip_bits[32], 16);
    const uint16_t fn = (uint16_t)convert_bits_into_output(&ip_bits[273], 15);
    const uint8_t eot = ip_bits[272];
    const uint16_t stream_frame_number = (uint16_t)((eot != 0U ? M17_STREAM_FRAME_END_MASK : 0U) | fn);
    struct m17_lsf_result res;
    if (!m17_ip_frame_lsf(ip_bits, &res) || !m17_ip_admit_frame(opts, state, sid, &res, fn, eot)) {
        return;
    }
    m17_state_ext* live = m17_state_ext_find(state);
    if (live != NULL) {
        live->ip_stream_last_ms = dsd_realtime_mono_ms(); /* the stream is live (m17_ip_stream_live()) */
    }
    state->carrier = 1;
    state->synctype = DSD_SYNC_M17_STR_POS;
    m17_ip_copy_lsf_from_bits(state, ip_bits);
    m17_store_current_aes_counter(state, stream_frame_number);
    const m17_state_ext* g = m17_state_ext_find(state);
    const m17_lsf_carrier carrier = {
        1U, sid, 0U, g != NULL ? g->ip_stream_gen : 0U, 54U, m17_datagram_digest(ip_frame, 54U), NULL, 0U, 0U, NULL};
    (void)M17decodeLSF(opts, state, 1, &carrier);
    if (state->m17_ip_stream_signed != 0U) {
        /* Signed once, signed for the rest of the stream (m17_ip_continue_stream()): its signature range stays no
           voice even under a datagram whose LSF says otherwise. Whatever becomes of the signature datagrams (all lost,
           or the stream ended by EOTX, DISC or another stream), a network stream's verdict is the network's, never the
           over-the-air "incomplete". */
        state->m17_signature_advertised = 1U;
        m17_signature_note_not_over_network(state);
    }
    uint8_t processed_payload[M17_STREAM_PAYLOAD_BITS];
    s_m17_network_frame = 1;
    (void)m17_dispatch_stream_payload_internal(opts, state, payload, stream_frame_number, processed_payload, 1);
    s_m17_network_frame = 0;
    // CRC-verified IP-frame EOT: positive end evidence, like the RF stream's end flag above.
    if (eot != 0U) {
        m17_ip_end_stream(opts, state, DSD_CALL_END_TERMINATOR, 1);
    }
}

static void
m17_ip_handle_stream_frame(const dsd_opts* opts, dsd_state* state, const uint8_t* ip_frame) {
    uint8_t ip_bits[462];
    uint8_t payload[128];
    DSD_MEMSET(ip_bits, 0, sizeof(ip_bits));
    DSD_MEMSET(payload, 0, sizeof(payload));
    m17_ip_bits_from_bytes(ip_frame, 54U, ip_bits);

    const uint16_t sid = (uint16_t)convert_bits_into_output(&ip_bits[32], 16);
    const uint16_t fn = (uint16_t)convert_bits_into_output(&ip_bits[273], 15);
    const uint8_t eot = ip_bits[272];
    DSD_FPRINTF(stderr, "\n M17 IP Stream: %04X; FN: %05d;", sid, fn);
    if (eot) {
        DSD_FPRINTF(stderr, " EOT;");
    }

    for (int i = 0; i < 128; i++) {
        payload[i] = ip_bits[i + 288];
    }

    const uint16_t crc_ext = (uint16_t)((ip_frame[52] << 8) + ip_frame[53]);
    const uint16_t crc_cmp = m17_crc16(ip_frame, 52);
    if (crc_ext == crc_cmp) {
        m17_ip_take_stream_frame(opts, state, ip_frame, ip_bits, payload);
    }
    /* An IP frame whose CRC failed is nothing of the stream's: no stream state, no LSF, no media, no audio, no
       signature chunk (issue #890). */

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n IP:");
        m17_ip_dump_bytes_wrapped(ip_frame, 54, 14, "    ");
        DSD_FPRINTF(stderr, " (CRC CHK) E: %04X; C: %04X;", crc_ext, crc_cmp);
    }
    if (crc_ext != crc_cmp) {
        DSD_FPRINTF(stderr, " IP CRC ERR");
    }
}

static int
m17_ip_handle_control_frame(const m17_ip_ctrl_desc* desc, const dsd_opts* opts, dsd_state* state,
                            const uint8_t* ip_frame, int len) {
    if (memcmp(ip_frame, desc->magic, 4) != 0) {
        return 0;
    }
    if (len < desc->dump_len) {
        return 1;
    }

    DSD_FPRINTF(stderr, "\n M17 IP   %s: ", desc->label);
    if (desc->print_source) {
        M17printIpSource(m17_read_ip_source(ip_frame));
    }
    if (desc->print_module) {
        DSD_FPRINTF(stderr, "Module: %c; ", ip_frame[10]);
    }
    if (opts->payload == 1) {
        m17_ip_dump_bytes_spaced(ip_frame, desc->dump_len, desc->dump_len, "");
    }
    /* EOTX and DISC end the open stream only when they name its station (the source its LSF names): a delayed one from
       another station is not its end (issue #890). */
    if (desc->drop_carrier && state->m17_ip_stream == DSD_M17_IP_STREAM_OPEN
        && m17_read_ip_source(ip_frame) == state->m17_ip_stream_src) {
        m17_ip_end_stream(opts, state, DSD_CALL_END_EXPLICIT, 1);
    }
    return 1;
}

/* How long an open network stream may go with no frame taken and still hold an MPKT's call back
   (m17_ip_stream_live()): 2 s, fifty 40 ms frame periods. A live stream sends a frame every 40 ms with no pauses (M17
   spec 2.0.11, Stream Mode), and network jitter or a reflector's buffering delays frames by a few hundred ms at most,
   so a stream silent this long has ended with its final frame, EOTX and DISC lost. */
enum { M17_IP_STREAM_IDLE_MS = 2000 };

/* Whether a network stream is open and live: a frame of it was taken within M17_IP_STREAM_IDLE_MS (both sides on the
   real-time clock, dsd_realtime_mono_ms()). Only a live stream holds an MPKT's call back. An idle one stays open
   otherwise: its ended-stream and admission rules are unchanged, and its next frame continues it. */
static int
m17_ip_stream_live(const dsd_state* state) {
    const m17_state_ext* g = m17_state_ext_find(state);
    return state->m17_ip_stream == DSD_M17_IP_STREAM_OPEN && g != NULL
           && (dsd_realtime_mono_ms() - g->ip_stream_last_ms) < (uint64_t)M17_IP_STREAM_IDLE_MS;
}

/* The decoded link setup an MPKT applies for itself (its LSF) and gives back at its end: the raw LSF bits and every
   field M17decodeLSF() sets. */
typedef struct {
    uint8_t lsf[360];
    uint8_t meta[16];
    uint8_t checked;
    uint8_t checked_head[14];
    uint8_t disputed;
    uint8_t unbroken;
    uint8_t str_dt;
    uint8_t can;
    uint8_t enc;
    uint8_t enc_st;
    uint8_t decrypted;
    uint8_t advertised;
} m17_link_setup_held;

_Static_assert(sizeof(((m17_link_setup_held*)0)->lsf) == sizeof(((dsd_state*)0)->m17_lsf), "the LSF bits fit");
_Static_assert(sizeof(((m17_link_setup_held*)0)->meta) == sizeof(((dsd_state*)0)->m17_meta), "the META fits");
_Static_assert(sizeof(((m17_link_setup_held*)0)->checked_head) == sizeof(((m17_state_ext*)0)->lsf_checked_head),
               "the checked LSF head fits");

static void
m17_link_setup_hold(const dsd_state* state, m17_link_setup_held* held) {
    DSD_MEMCPY(held->lsf, state->m17_lsf, sizeof(held->lsf));
    DSD_MEMCPY(held->meta, state->m17_meta, sizeof(held->meta));
    held->checked = state->m17_lsf_checked;
    const m17_state_ext* g = m17_state_ext_find(state);
    if (g != NULL) {
        DSD_MEMCPY(held->checked_head, g->lsf_checked_head, sizeof(held->checked_head));
        held->disputed = g->lsf_disputed;
        held->unbroken = g->lsf_unbroken;
    } else {
        DSD_MEMSET(held->checked_head, 0, sizeof(held->checked_head));
        held->disputed = 0U;
        held->unbroken = 0U;
    }
    held->str_dt = state->m17_str_dt;
    held->can = state->m17_can;
    held->enc = state->m17_enc;
    held->enc_st = state->m17_enc_st;
    held->decrypted = state->m17_payload_decrypted;
    held->advertised = state->m17_signature_advertised;
}

static void
m17_link_setup_give_back(dsd_state* state, const m17_link_setup_held* held) {
    DSD_MEMCPY(state->m17_lsf, held->lsf, sizeof(held->lsf));
    DSD_MEMCPY(state->m17_meta, held->meta, sizeof(held->meta));
    state->m17_lsf_checked = held->checked;
    m17_state_ext* g = m17_state_ext_find(state);
    if (g != NULL) {
        DSD_MEMCPY(g->lsf_checked_head, held->checked_head, sizeof(held->checked_head));
        g->lsf_disputed = held->disputed;
        g->lsf_unbroken = held->unbroken;
    }
    state->m17_str_dt = held->str_dt;
    state->m17_can = held->can;
    state->m17_enc = held->enc;
    state->m17_enc_st = held->enc_st;
    state->m17_payload_decrypted = held->decrypted;
    state->m17_signature_advertised = held->advertised;
}

/* One MPKT is one whole transmission (M17 spec 2.0.11, Packet Mode: a packet with its own LSF): its payload is decoded
   against its own LSF, applied for it alone, and with its own text META assembler. At its end its settings are retired
   by giving back the decoded link setup it found, so a network stream it interleaves with keeps its own, and nothing of
   the MPKT stays for what follows. An MPKT whose LSF is not applied (a reserved TYPE, an invalid address) has no setup to
   decode its payload against: the payload is not decoded, and inherits nothing. Its call is a data call whatever its
   LSF's Packet/Stream bit says (M17 spec 2.0.11, Packet Mode; a stream-mode LSF, which can carry GNSS META, is taken for
   its META and never opens a live voice stream), and it ends with the MPKT. Heard while a network stream is open, an
   MPKT neither ends, splits nor replaces the stream's call and notes no received identity: it publishes no call
   (m17_lsf_carrier::mpkt_call). */
static void
m17_ip_handle_mpkt_frame(const dsd_opts* opts, dsd_state* state, const uint8_t* ip_frame, int err) {
    if (err < 37) {
        return;
    }

    uint8_t ip_bits[462];
    DSD_MEMSET(ip_bits, 0, sizeof(ip_bits));
    /* MPKT needs only its magic, stream ID and LSF (34 bytes). Valid short packets need not hold the 54 bytes a
       stream frame does, and no packet payload belongs in this header conversion. */
    m17_ip_bits_from_bytes(ip_frame, 34U, ip_bits);
    const uint16_t sid = (uint16_t)convert_bits_into_output(&ip_bits[32], 16);

    const uint16_t crc_ext = (uint16_t)((ip_frame[err - 2] << 8) + ip_frame[err - 1]);
    const uint16_t crc_cmp = m17_crc16(ip_frame, (uint16_t)(err - 2));
    DSD_FPRINTF(stderr, "\n M17 IP   MPKT: %04X;", sid);

    const int interleaved = m17_ip_stream_live(state);
    m17_link_setup_held held;
    m17_link_setup_hold(state, &held);
    struct m17_meta_text_assembler text;
    DSD_MEMSET(&text, 0, sizeof(text));
    int applied = 0;
    if (crc_ext == crc_cmp) {
        m17_ip_copy_lsf_from_bits(state, ip_bits);
        const m17_lsf_carrier carrier = {1U,
                                         sid,
                                         0U,
                                         0U,
                                         (uint32_t)err,
                                         m17_datagram_digest(ip_frame, (size_t)err),
                                         &text,
                                         (uint8_t)(interleaved ? M17_MPKT_CALL_NONE : M17_MPKT_CALL_DATA),
                                         0U,
                                         NULL};
        applied = M17decodeLSF(opts, state, 1, &carrier);
    }
    if (opts->payload == 1) {
        m17_ip_dump_bytes_spaced(ip_frame, err, 25, "                ");
        DSD_FPRINTF(stderr, " (CRC CHK) E: %04X; C: %04X;", crc_ext, crc_cmp);
        DSD_FPRINTF(stderr, "\n M17 IP   RECD: %d", err);
    }
    if (crc_ext != crc_cmp) {
        DSD_FPRINTF(stderr, " IP CRC ERR");
    } else if (applied) {
        /* The MPKT trailer is CRC2 only; decodeM17PKT consumes the protocol identifier itself. */
        decodeM17PKT(opts, state, &text, ip_frame + 34, err - 34 - 2);
        if (!interleaved) {
            m17_end_call(opts, state, DSD_CALL_END_EXPLICIT, 1);
        }
    } else {
        DSD_FPRINTF(stderr, " MPKT link setup not usable: packet not decoded;");
    }
    m17_link_setup_give_back(state, &held);
}

void
m17_ip_dispatch_frame(const dsd_opts* opts, dsd_state* state, const uint8_t* ip_frame, int len) {
    if (opts == NULL || state == NULL || ip_frame == NULL || len < 4) {
        return;
    }
    if (memcmp(ip_frame, m17_ip_magic_stream, 4) == 0) {
        if (len < 54) {
            return;
        }
        m17_ip_handle_stream_frame(opts, state, ip_frame);
        return;
    }

    if (memcmp(ip_frame, m17_ip_magic_mpkt, 4) == 0) {
        m17_ip_handle_mpkt_frame(opts, state, ip_frame, len);
        return;
    }

    static const m17_ip_ctrl_desc ctrl[] = {
        {m17_ip_ackn, "ACKN", 0, 0, 0, 0},  {m17_ip_nack, "NACK", 0, 0, 0, 0},  {m17_ip_conn, "CONN", 11, 1, 1, 0},
        {m17_ip_disc, "DISC", 10, 1, 0, 1}, {m17_ip_eotx, "EOTX", 10, 1, 0, 1}, {m17_ip_ping, "PING", 10, 1, 0, 0},
        {m17_ip_pong, "PONG", 10, 1, 0, 0},
    };

    for (size_t i = 0; i < sizeof(ctrl) / sizeof(ctrl[0]); i++) {
        if (m17_ip_handle_control_frame(&ctrl[i], opts, state, ip_frame, len)) {
            return;
        }
    }
}

int
m17_ip_receiver_open(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    /* A socket of its own: the UDP audio output (-o udp) keeps udp_sockfd and its destination. */
    /* Stored before the check: a refused bind leaves the field invalid, never a stale or zeroed descriptor the
       cleanup would close. */
    opts->m17_ip_rx_sock = dsd_m17_udp_hook_udp_bind(opts->m17_hostname, opts->m17_portno);
    return dsd_m17_udp_socket_is_valid(opts->m17_ip_rx_sock) ? 0 : -1;
}

void
m17_ip_receiver_close(dsd_opts* opts) {
    if (!opts || opts->m17_ip_rx_sock == DSD_INVALID_SOCKET) {
        return;
    }
    (void)dsd_m17_udp_hook_close(opts->m17_ip_rx_sock);
    opts->m17_ip_rx_sock = DSD_INVALID_SOCKET;
}

int
m17_ip_receiver_run(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    opts->dmr_stereo = 0;
    opts->audio_in_type = AUDIO_IN_NULL;

    uint8_t ip_frame[1000];
    DSD_MEMSET(ip_frame, 0, sizeof(ip_frame));

    while (!dsd_exitflag_load()) {
        /* Bound: the run processes its input from here (issue #1024), so a later receive failure keeps the autosave. */
        dsd_input_processing_note_started();
        dsd_runtime_pump_controls(opts, state);

        const int err = dsd_m17_udp_hook_receiver(opts, &ip_frame);
        if (err < 0) {
            return -1;
        }
        if (err > 0) {
            m17_ip_dispatch_frame(opts, state, ip_frame, err);
        }

        if (dsd_telemetry_is_active()) {
            dsd_telemetry_publish_both_and_redraw(opts, state);
        }
        dsd_event_sync_slot(opts, state, 0);
        DSD_MEMSET(ip_frame, 0, sizeof(ip_frame));
    }
    return 0;
}

//Process Received IP Frames
int
processM17IPF(dsd_opts* opts, dsd_state* state) {
    if (m17_ip_receiver_open(opts) != 0) {
        return -1;
    }
    const int result = m17_ip_receiver_run(opts, state);
    m17_ip_receiver_close(opts);
    return result;
}
