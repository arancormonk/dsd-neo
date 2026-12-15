// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */
/*
 * Issue #800, fail closed: a DMR data packet's blocks bind to its data header only when they came in a burst of the
 * same sender kind (by its sync word) on the same over-the-air slot, on the same reception. The bursts go through the
 * real single-slot data path (dmrMSData() -> dmr_data_sync() -> the burst handler -> the data header and the block
 * assembler); only the symbol reader is replaced (linker wraps of getDibitSoft, get_dibit_and_analog_signal and
 * getSymbol), and
 * each burst's sync word and sync type are what frame sync leaves for it.
 *
 * The packet is a UDT (TS 102 361-4) from radio 123456 whose one block is a LIP short location report (22.5 S, 45 W):
 * heard whole from one sender kind on one slot it gives that position; a repeater-mode block after a direct-mode header
 * (or the reverse) gives none, nor, on the single-slot decoder's one lane, a block proven on the other slot than its
 * header, so the header's radio never names another transmission's position. (The direct-mode sync words also put
 * their slots on lanes of their own, so through the reader a block on the other slot finds no header at all.)
 */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dmr_cach.h"
#include "dmr_rs_test_encoder.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position_attribution.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/core/synctype_ids.h"

// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
int __wrap_getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
int __wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
float __wrap_getSymbol(dsd_opts* opts, dsd_state* state, int have_sync);

/* The burst's live half (54 dibits), then what the reader skips after it (the other slot's 144 dibits, in Tier I
   continuous mode its copy of the burst), then filler for the reads past it. Every symbol read moves the symbol clock
   one on, as the real reader does (dsd_symbol.c), so a burst's position is what the reader actually read and skipped;
   the sync word frame sync reads before handing a burst over is added by receive_burst(). */
static int g_live[54];
static int g_skip[144];
static size_t g_live_next;

static int
next_dibit(void) {
    int dibit = 1;
    if (g_live_next < 54U) {
        dibit = g_live[g_live_next];
    } else if (g_live_next < 54U + 144U) {
        dibit = g_skip[g_live_next - 54U];
    }
    g_live_next++;
    return dibit;
}

int
__wrap_getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    state->symbol_clock++;
    const int dibit = next_dibit();
    if (out_soft != NULL) {
        DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        out_soft->reliability = 200U;
    }
    return dibit;
}

int
__wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    state->symbol_clock++;
    if (out_analog_signal != NULL) {
        *out_analog_signal = 0;
    }
    return next_dibit();
}

/* A repeater burst read on the two-slot path's single-slot form reads past its tail symbol by symbol (skipDibit()): no
   input stands behind it. */
float
__wrap_getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) {
    (void)opts;
    (void)have_sync;
    state->symbol_clock++;
    return 0.0F;
}

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

/* The colour code the bursts built below carry in their slot type. */
static unsigned g_color_code = 1U;

/* The slot type: colour code g_color_code and @p type, with its Golay(20,8) parity. */
static int
slot_type_bits(unsigned type, unsigned char st[20]) {
    unsigned char check[20];
    DSD_MEMSET(st, 0, 20);
    const unsigned cc = g_color_code;
    for (unsigned b = 0; b < 4U; b++) {
        st[b] = (unsigned char)((cc >> (3U - b)) & 1U);
        st[4U + b] = (unsigned char)((type >> (3U - b)) & 1U);
    }
    for (unsigned parity = 0; parity < 4096U; parity++) {
        for (unsigned b = 0; b < 12U; b++) {
            st[8U + b] = (unsigned char)((parity >> (11U - b)) & 1U);
        }
        DSD_MEMCPY(check, st, sizeof check);
        if (Golay_20_8_decode(check) && memcmp(check, st, sizeof check) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Corrupt the slot type @p st so its Golay(20,8) check fails: the fewest bits flipped from the first that decode
   cannot correct. */
static int
break_slot_type(unsigned char st[20]) {
    unsigned char check[20] = {0};
    for (unsigned mask = 1U; mask < (1U << 20); mask++) {
        unsigned bits = 0U;
        for (unsigned m = mask; m != 0U; m &= m - 1U) {
            bits++;
        }
        if (bits < 4U) {
            continue;
        }
        DSD_MEMCPY(check, st, sizeof check);
        for (unsigned b = 0; b < 20U; b++) {
            check[b] = (unsigned char)(check[b] ^ ((mask >> b) & 1U));
        }
        unsigned char trial[20] = {0};
        DSD_MEMCPY(trial, check, sizeof trial);
        if (!Golay_20_8_decode(trial)) {
            DSD_MEMCPY(st, check, sizeof check);
            return 1;
        }
    }
    return 0;
}

/* The 144 dibits of a BPTC burst as sent (CACH, payload, slot type, @p sync) carrying the 12 octets @p bytes; its slot
   type fails its check when @p bad_slot_type. */
static int
build_burst(const char* sync, unsigned type, const uint8_t bytes[12], int dibits[144], int bad_slot_type) {
    static const uint8_t reserved[3] = {0, 0, 0};
    uint8_t payload[96];
    unpack(bytes, payload, 12);
    uint8_t info[196];
    dmr_test_encode_bptc_196x96(payload, reserved, info);
    unsigned char st[20] = {0};
    if (!slot_type_bits(type, st) || (bad_slot_type && !break_slot_type(st))) {
        return 0;
    }
    DSD_MEMSET(dibits, 0, 144 * sizeof(int));
    for (size_t i = 0; i < 49U; i++) {
        dibits[12U + i] = (info[2U * i] << 1) | info[2U * i + 1U];
        dibits[95U + i] = (info[98U + 2U * i] << 1) | info[99U + 2U * i];
    }
    for (size_t i = 0; i < 5U; i++) {
        dibits[61U + i] = (st[2U * i] << 1) | st[2U * i + 1U];
        dibits[90U + i] = (st[10U + 2U * i] << 1) | st[11U + 2U * i];
    }
    for (size_t i = 0; i < 24U; i++) {
        dibits[66U + i] = sync[i] == '3' ? 3 : 1;
    }
    return 1;
}

/* Who sends a burst: its sync word, and what frame sync leaves for it (the sync type and the direct-mode slot). */
typedef struct {
    const char* sync;
    int synctype;
    uint8_t dm_slot;
    uint8_t bad_slot_type; /* 1: the burst's slot type fails its check, so no reader dispatches it */
} burst_source;

static const burst_source k_direct_ts1 = {DMR_DIRECT_MODE_TS1_DATA_SYNC, DSD_SYNC_DMR_MS_DATA, 1U, 0U};
static const burst_source k_direct_ts2 = {DMR_DIRECT_MODE_TS2_DATA_SYNC, DSD_SYNC_DMR_MS_DATA, 2U, 0U};
static const burst_source k_ms = {DMR_MS_DATA_SYNC, DSD_SYNC_DMR_MS_DATA, 0U, 0U};
static const burst_source k_ms_unreadable = {DMR_MS_DATA_SYNC, DSD_SYNC_DMR_MS_DATA, 0U, 1U};

static int put_cach_at(int dibits[144], unsigned slot, unsigned busy);

/* The CACH the next burst receive_burst() sends carries (TACT AT busy, TC this channel), -1 for an all-zero CACH. */
static int g_burst_cach_tc = -1;

/* Receive one burst of data type @p type through the single-slot reader. */
static int
receive_burst(dsd_opts* opts, dsd_state* state, const burst_source* from, unsigned type, const uint8_t bytes[12]) {
    static int payload[90];
    int dibits[144];
    if (!build_burst(from->sync, type, bytes, dibits, from->bad_slot_type)
        || (g_burst_cach_tc >= 0 && !put_cach_at(dibits, (unsigned)g_burst_cach_tc, 1U))) {
        return 0;
    }
    for (size_t i = 0; i < 90U; i++) {
        payload[i] = dibits[i];
    }
    for (size_t i = 0; i < 54U; i++) {
        g_live[i] = dibits[90U + i];
    }
    g_live_next = 0;
    state->symbol_clock += 24U; /* the sync word frame sync read */
    state->dmr_payload_p = payload + 90;
    state->synctype = from->synctype;
    state->lastsynctype = from->synctype;
    state->dmr_dm_sync_slot = from->dm_slot;
    dsd_rxid_note_sync(state, state->synctype); /* as processFrame() notes every frame it dispatches */
    dmrMSData(opts, state);
    return 1;
}

/* The UDT header: DPF 0, target 42, source 123456, format 0x08 (LIP), one appended block, CRC-CCITT with the data
   header mask. */
static void
udt_header(uint8_t out[12]) {
    static const uint8_t hdr[10] = {0, 0x0B, 0, 0, 42, 0x01, 0xE2, 0x40, 0x08, 0};
    uint8_t bits[96] = {0};
    DSD_MEMCPY(out, hdr, sizeof hdr);
    unpack(out, bits, 10);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xCCCCU);
    out[10] = (uint8_t)(crc >> 8);
    out[11] = (uint8_t)crc;
}

static void
set_bits(uint8_t* bits, size_t offset, unsigned width, uint32_t value) {
    for (unsigned i = 0; i < width; ++i) {
        bits[offset + i] = (uint8_t)((value >> (width - i - 1U)) & 1U);
    }
}

/* The UDT block: a LIP short location report (22.5 S, 45 W, as DMR_LIP_CARRIERS sends it) and the UDT CRC-CCITT over
   it. */
static void
udt_block(uint8_t out[12]) {
    uint8_t bits[96] = {0};
    set_bits(bits, 2, 2, 1);
    set_bits(bits, 4, 1, 1);
    set_bits(bits, 5, 24, 0xC00000);
    set_bits(bits, 29, 1, 1);
    set_bits(bits, 30, 23, 0x600000);
    set_bits(bits, 53, 3, 1);
    set_bits(bits, 56, 7, 20);
    set_bits(bits, 68, 8, 32);
    DSD_MEMSET(out, 0, 12);
    for (size_t i = 0; i < 80U; ++i) {
        out[i / 8U] |= (uint8_t)(bits[i] << (7U - i % 8U));
    }
    const uint16_t crc = dsd_crc_ccitt16_bits(bits, 80);
    out[10] = (uint8_t)(crc >> 8);
    out[11] = (uint8_t)crc;
}

static void
reset_state(dsd_state* state) {
    Event_History_I* history = state->event_history_s;
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof *state);
    DSD_MEMSET(history, 0, 2 * sizeof *history);
    for (int slot = 0; slot < 2; ++slot) {
        init_event_history(&history[slot], 0, 255);
    }
    state->event_history_s = history;
    state->dmr_color_code = 16;
}

/* The fix the position feed holds: 1 when it holds the report as radio 123456's, 0 when it holds none, -1 for anything
   else. */
static int
feed_result(dsd_state* state) {
    dsd_position_fix kept[4];
    dsd_position_feed_meta meta;
    const int n = dsd_position_feed_copy_since(state, 0U, kept, 4U, &meta);
    if (n == 0) {
        return 0;
    }
    return n == 1 && kept[0].source_id == 123456U && kept[0].lat_e7 == -225000000 && kept[0].lon_e7 == -450000000 ? 1
                                                                                                                  : -1;
}

/* Send the header from @p header_from, an idle burst from @p between_from (none when NULL) @p between_at symbols after
   it, and the block from @p block_from: the slot's next burst after the header, or after the burst between when that
   was on the header's own slot (@p between_at a whole frame, 288). Frame sync placed each burst there; the reader
   then reads it. With @p revokes the burst between is of another sender kind on the header's lane, which must revoke
   the header's burst identity there at once (dsd_position_dmr_note_lane_burst()), whatever the block's timing then
   decides: -2 when it did not. Returns feed_result(). */
static int
send_packet(dsd_opts* opts, dsd_state* state, const burst_source* header_from, const burst_source* between_from,
            unsigned between_at, int revokes, const burst_source* block_from) {
    reset_state(state);
    if (dsd_position_feed_start(state) != 0) {
        return -1;
    }
    uint8_t hdr[12];
    uint8_t block[12];
    static const uint8_t idle[12] = {0};
    udt_header(hdr);
    udt_block(block);
    const uint64_t start = state->symbol_clock;
    const unsigned block_at = (between_from != NULL && between_at == 288U) ? 576U : 288U;
    if (!receive_burst(opts, state, header_from, 0x06U, hdr)) {
        return -1;
    }
    const uint8_t lane = (uint8_t)(state->currentslot & 1);
    state->symbol_clock = start + between_at;
    if (between_from != NULL && !receive_burst(opts, state, between_from, 0x09U, idle)) {
        return -1;
    }
    if (revokes && state->dmr_data_air[lane] != DSD_POSITION_DMR_AIR_UNKNOWN) {
        DSD_FPRINTF(stderr, "\nthe burst between left the header's identity %02X on lane %u\n",
                    (unsigned)state->dmr_data_air[lane], (unsigned)lane);
        return -2;
    }
    state->symbol_clock = start + block_at;
    if (!receive_burst(opts, state, block_from, 0x07U, block)) {
        return -1;
    }
    return feed_result(state);
}

/* The single-slot decoder's one lane carrying both slots (dsd_state::dmr_mono_rx_slot), driven at the header and
   assembler: a checked UDT header proven on slot 2, then a checked block proven on slot 1 whose own header was
   missed. 1 when the feed holds a report, 0 when none. */
static int
send_lane0_packet(dsd_opts* opts, dsd_state* state, uint8_t header_slot, uint8_t block_slot) {
    reset_state(state);
    if (dsd_position_feed_start(state) != 0) {
        return -1;
    }
    uint8_t hdr[12];
    uint8_t block[12];
    uint8_t bits[96];
    udt_header(hdr);
    udt_block(block);
    unpack(hdr, bits, 12);
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_MS_DATA;
    state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
    state->dmr_dm_sync_slot = header_slot;
    state->dmr_mono_rx_slot = (uint8_t)(DSD_DMR_MONO_RX_TS1 + header_slot - 1U);
    dmr_dheader(opts, state, hdr, bits, 1, 0);
    state->dmr_dm_sync_slot = block_slot;
    state->dmr_mono_rx_slot = (uint8_t)(DSD_DMR_MONO_RX_TS1 + block_slot - 1U);
    state->symbol_clock += 288U; /* the header's slot's next burst: only the slot proof differs */
    dmr_block_assembler(opts, state, block, 12, 0x07, 3);
    dsd_position_fix kept[4];
    dsd_position_feed_meta meta;
    return dsd_position_feed_copy_since(state, 0U, kept, 4U, &meta);
}

/* The voice LC header of radio @p source's group call to 2002 (FLCO 0), its RS(12,9) parity under the voice LC header
   mask. */
static void
voice_lc_header(uint8_t out[12], uint32_t source) {
    const uint8_t lc[9] = {0, 0, 0, 0, 0x07, 0xD2, (uint8_t)(source >> 16), (uint8_t)(source >> 8), (uint8_t)source};
    DSD_MEMCPY(out, lc, sizeof lc);
    dmr_test_encode_rs_12_9(lc, out + 9);
    for (size_t i = 9; i < 12U; ++i) {
        out[i] ^= 0x96U;
    }
}

/* The CACH dibits (0-11) of a burst on channel @p slot (0: TS1, 1: TS2), the TACT's AT bit @p busy: a TACT whose
   Hamming(7,4) check passes, the rest of the CACH zero. */
static int
put_cach_at(int dibits[144], unsigned slot, unsigned busy) {
    unsigned char tact[7] = {0};
    unsigned char check[7];
    tact[0] = (unsigned char)(busy & 1U);
    tact[1] = (unsigned char)(slot & 1U);
    for (unsigned parity = 0; parity < 8U; parity++) {
        for (unsigned b = 0; b < 3U; b++) {
            tact[4U + b] = (unsigned char)((parity >> (2U - b)) & 1U);
        }
        DSD_MEMCPY(check, tact, sizeof check);
        if (Hamming_7_4_decode(check) && memcmp(check, tact, sizeof check) == 0) {
            uint8_t cach[24] = {0};
            for (size_t i = 0; i < 7U; i++) {
                cach[i] = tact[i];
            }
            for (size_t i = 0; i < 12U; i++) {
                dibits[i] = (cach[dmr_cach_interleave[2U * i]] << 1) | cach[dmr_cach_interleave[(2U * i) + 1U]];
            }
            return 1;
        }
    }
    return 0;
}

/* A repeater burst's CACH on slot @p slot (put_cach_at(), AT clear). */
static int
put_cach(int dibits[144], unsigned slot) {
    return put_cach_at(dibits, slot, 0U);
}

/* -fr -T on a voice channel the grant tuned: the single-slot decoder, trunking, the carrier's colour code already
   locked (slot types of colour code 1). */
static void
trunked_mono_fixture(dsd_opts* opts, dsd_state* state) {
    reset_state(state);
    opts->dmr_mono = 1;
    opts->trunk_enable = 1;
    state->dmr_stereo = 0;
    state->dmr_confidence_locked = 1U;
    state->dmr_confidence_color_code = 1U;
    state->dmr_color_code = 1;
}

/* A repeater burst of data type @p type carrying @p bytes on slot @p slot (0: TS1, 1: TS2) through the real
   dmr_data_sync() the engine dispatches a standalone repeater burst to, where frame sync found its sync word (24 symbols
   on from where the reader left off). 0 when the burst could not be built. */
static int
send_bs_burst(dsd_state* state, dsd_opts* opts, unsigned slot, unsigned type, const uint8_t bytes[12]) {
    /* The burst's first 90 dibits as frame sync buffered them, then room for the dibits its tail is read past into. */
    static int payload[256];
    static int dibit_buf[256];
    int dibits[144];
    if (!build_burst(DMR_BS_DATA_SYNC, type, bytes, dibits, 0) || !put_cach(dibits, slot)) {
        return 0;
    }
    for (size_t i = 0; i < 90U; i++) {
        payload[i] = dibits[i];
    }
    for (size_t i = 0; i < 54U; i++) {
        g_live[i] = dibits[90U + i];
    }
    g_live_next = 0;
    state->symbol_clock += 24U; /* the sync word frame sync read */
    state->dmr_payload_buf = payload;
    state->dmr_payload_p = payload + 90;
    state->dibit_buf = dibit_buf;
    state->dibit_buf_p = dibit_buf;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dsd_rxid_note_sync(state, state->synctype);
    dmr_data_sync(opts, state);
    return 1;
}

/* A checked voice LC header of radio @p source's call on slot @p slot (0: TS1, 1: TS2), as send_bs_burst() sends it. */
static int
send_trunked_header(dsd_state* state, dsd_opts* opts, unsigned slot, uint32_t source) {
    uint8_t hdr[12];
    voice_lc_header(hdr, source);
    return send_bs_burst(state, opts, slot, 0x01U, hdr);
}

/* Issue #637 with -fr -T: a header for one slot sets no lane proof, so it leaves the other slot's call alone. A TS1
   call is open; two checked TS2 headers of another call come before its voice bootstrap. The TS1 call keeps its
   receive slot when frame sync refreshes it (dsd_call_state_refresh_receive()), with no receive filter at all. 1 when
   the TS1 call is still open on TS1, 0 when it ended or moved, -1 for anything else. */
static int
send_trunked_headers_beside_a_call(dsd_opts* opts, dsd_state* state) {
    trunked_mono_fixture(opts, state);
    if (!send_trunked_header(state, opts, 0U, 3003U)) {
        return -1;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.ota_source_id != 3003U
        || call.receive_identity.slot != 1U) {
        DSD_FPRINTF(stderr, "\n-fr -T: the TS1 header opened no TS1 call\n");
        return -1;
    }
    const uint64_t epoch = call.epoch;
    for (int i = 0; i < 2; i++) {
        if (!send_trunked_header(state, opts, 1U, 1001U)) {
            return -1;
        }
    }
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_call_state_refresh_receive(opts, state, 0U);
    const int kept = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                     && call.epoch == epoch && call.receive_identity.slot == 1U;
    if (!kept) {
        DSD_FPRINTF(stderr, "\n-fr -T: TS1 call phase %d epoch %llu slot %u; lane proof %u\n", (int)call.phase,
                    (unsigned long long)call.epoch, (unsigned)call.receive_identity.slot,
                    (unsigned)state->dmr_mono_rx_slot);
    }
    opts->dmr_mono = 0;
    opts->trunk_enable = 0;
    state->dmr_stereo = 0;
    return kept && state->dmr_mono_rx_slot == DSD_DMR_MONO_RX_NONE ? 1 : 0;
}

/* Issue #637: trunking turned on without a retune after -fr proved a slot. Two conventional TS2 headers prove TS2 for
   the single-slot lane; with trunking on, a TS1 header opens a TS1 call, decoded on both slots, and the conventional
   proof does not come back after it: the TS1 call keeps its receive slot when frame sync refreshes it, with no receive
   filter. 1 when the TS1 call is still open on TS1 with no lane proof, 0 otherwise, -1 for anything else. */
static int
send_trunked_header_after_a_conventional_proof(dsd_opts* opts, dsd_state* state) {
    trunked_mono_fixture(opts, state);
    opts->trunk_enable = 0;
    for (int i = 0; i < 2; i++) {
        if (!send_trunked_header(state, opts, 1U, 1001U)) {
            return -1;
        }
    }
    if (state->dmr_mono_rx_slot != DSD_DMR_MONO_RX_TS2) {
        DSD_FPRINTF(stderr, "\n-fr: two TS2 headers proved no TS2 (lane proof %u)\n",
                    (unsigned)state->dmr_mono_rx_slot);
        return -1;
    }
    opts->trunk_enable = 1;
    if (!send_trunked_header(state, opts, 0U, 3003U)) {
        return -1;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.ota_source_id != 3003U
        || call.receive_identity.slot != 1U) {
        DSD_FPRINTF(stderr, "\n-fr then -T: the TS1 header opened no TS1 call\n");
        return -1;
    }
    const uint64_t epoch = call.epoch;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_call_state_refresh_receive(opts, state, 0U);
    const int kept = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                     && call.epoch == epoch && call.receive_identity.slot == 1U;
    if (!kept) {
        DSD_FPRINTF(stderr, "\n-fr then -T: TS1 call phase %d slot %u; lane proof %u\n", (int)call.phase,
                    (unsigned)call.receive_identity.slot, (unsigned)state->dmr_mono_rx_slot);
    }
    const int cleared =
        state->dmr_mono_rx_slot == DSD_DMR_MONO_RX_NONE && state->dmr_mono_rx_candidate == DSD_DMR_MONO_RX_NONE;
    opts->dmr_mono = 0;
    opts->trunk_enable = 0;
    state->dmr_stereo = 0;
    return kept && cleared ? 1 : 0;
}

/* Issue #800 with -fr -T: under trunking the single-slot decoder decodes a repeater's standalone bursts and its voice
   on both slots, as the two-slot decoder does (dmr_mono_folds_standalone_burst(), dmr_bootstrap_mono()). A checked
   standalone voice LC header on TS2 (the real dmr_data_sync() the engine dispatches it to), then the embedded GPS LC of
   that call's voice on TS2, decoded in the state dmrBSBootstrap() leaves (dmr_mono_slot_forget(), two-slot): the
   header's checked source names the fix. 1 when the feed holds the report as radio 1001's, 0 when it holds it
   anonymous, -1 for anything else. */
static int
send_trunked_mono_header_then_gps(dsd_opts* opts, dsd_state* state) {
    trunked_mono_fixture(opts, state);
    if (dsd_position_feed_start(state) != 0) {
        return -1;
    }
    if (!send_trunked_header(state, opts, 1U, 1001U)) {
        return -1;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 1U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_source_id != 1001U) {
        DSD_FPRINTF(stderr, "\n-fr -T: the TS2 header opened no call on its slot\n");
        return -1;
    }

    /* The call's voice: dmrBSBootstrap() decodes it on both slots. */
    state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_NONE;
    state->dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
    state->dmr_stereo = 1;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_rxid_note_sync(state, state->synctype);
    state->currentslot = 1;
    uint8_t gps[96] = {0};
    set_bits(gps, 2, 6, 0x08);
    set_bits(gps, 20, 3, 1);
    set_bits(gps, 23, 1, 1);
    set_bits(gps, 24, 24, 0xC00000);
    set_bits(gps, 48, 1, 1);
    set_bits(gps, 49, 23, 0x600000);
    uint32_t errors = 0;
    dmr_flco(opts, state, gps, 1U, &errors, 3U);
    opts->dmr_mono = 0;
    opts->trunk_enable = 0;
    state->dmr_stereo = 0;

    dsd_position_fix kept[4];
    dsd_position_feed_meta meta;
    const int n = dsd_position_feed_copy_since(state, 0U, kept, 4U, &meta);
    if (n != 1 || kept[0].lat_e7 != -225000000 || kept[0].lon_e7 != -450000000) {
        return -1;
    }
    if (kept[0].source_id == 1001U && kept[0].target_id == 2002U
        && (kept[0].flags & DSD_POS_FLAG_SOURCE_UNVERIFIED) == 0U) {
        return 1;
    }
    return kept[0].source_id == 0U ? 0 : -1;
}

/* A packet's bursts are consecutive on its slot (TS 102 361-4 6.5.0 for a UDT): a block joins its header only as the
   slot's next burst, one TDMA frame (288 symbols) on, on the same carrier and symbol timeline, with the colour code the
   header's slot type decoded. These run the single-slot reader on its own timing: after each burst it reads its live
   half and skips the other slot and the next burst's CACH and first half (dmrMSData()), and frame sync reads the sync
   word; nothing here sets the clock but what the reader read. */
typedef struct {
    const burst_source* from;
    unsigned header_cc;  /* colour code of the header's slot type */
    unsigned block_cc;   /* colour code of the block's slot type */
    unsigned missed;     /* own-slot bursts the reader missed between the two (frame sync hunted a frame each) */
    int new_epoch;       /* the symbol timeline restarted between them (a flush or an input switch) */
    int new_carrier;     /* the carrier changed between them */
    int tier1_duplicate; /* Tier I continuous mode: the header's copy fills the other slot the reader skips */
    int want;
    const char* tag;
} reader_case;

static int
send_reader_packet(dsd_opts* opts, dsd_state* state, const reader_case* c) {
    reset_state(state);
    if (dsd_position_feed_start(state) != 0) {
        return -1;
    }
    uint8_t hdr[12];
    uint8_t block[12];
    udt_header(hdr);
    udt_block(block);
    DSD_MEMSET(g_skip, 0, sizeof g_skip);
    g_color_code = c->header_cc;
    if (c->tier1_duplicate) {
        /* TS 102 361-1 5.1.4.5: the same burst one burst later on channel 2, which the reader skips. The MS sends the
           CACH too: AT busy, and TC naming the channel, channel 1 for the original and the continuation. */
        int dup[144];
        if (!build_burst(c->from->sync, 0x06U, hdr, dup, 0) || !put_cach_at(dup, 1U, 1U)) {
            return -1;
        }
        DSD_MEMCPY(g_skip, dup, sizeof g_skip);
        g_burst_cach_tc = 0;
    }
    const int sent = receive_burst(opts, state, c->from, 0x06U, hdr);
    DSD_MEMSET(g_skip, 0, sizeof g_skip);
    state->symbol_clock += (uint64_t)288U * (uint64_t)c->missed;
    state->symbol_clock_epoch += c->new_epoch ? 1U : 0U;
    state->carrier_seq += c->new_carrier ? 1U : 0U;
    g_color_code = c->block_cc;
    const int sent_block = sent && receive_burst(opts, state, c->from, 0x07U, block);
    g_burst_cach_tc = -1;
    g_color_code = 1U;
    return sent_block ? feed_result(state) : -1;
}

/* A repeater's standalone bursts, each found by frame sync and read by dmr_data_sync() (the two-slot reader's buffered
   hand-over, with voice on the companion slot, is DMR_BS_SYNC_TIMES's): a TS1 header, other traffic on TS2 one burst
   (144 symbols) later, and the TS1 block one frame after the header joins it. Standalone repeater data stays on the
   slot its CACH names, the single-slot decoder's (-fr, @p mono) included; only an LC folds onto lane 0. With
   @p own_slot_idle an idle burst takes the header's next TS1 position instead, so the block a frame later joins
   nothing. Returns feed_result(), -1 also when the TS2 burst left its CACH slot. */
static int
send_bs_packet(dsd_opts* opts, dsd_state* state, int mono, int own_slot_idle) {
    reset_state(state);
    if (dsd_position_feed_start(state) != 0) {
        return -1;
    }
    opts->dmr_mono = mono;
    opts->trunk_enable = 0;
    state->dmr_stereo = 0;
    state->dmr_confidence_locked = 1U;
    state->dmr_confidence_color_code = 1U;
    state->dmr_color_code = 1;
    uint8_t hdr[12];
    uint8_t block[12];
    static const uint8_t idle[12] = {0};
    udt_header(hdr);
    udt_block(block);
    int sent = send_bs_burst(state, opts, 0U, 0x06U, hdr) && send_bs_burst(state, opts, 1U, 0x09U, idle);
    sent = sent && state->currentslot == 1;
    if (own_slot_idle) {
        sent = sent && send_bs_burst(state, opts, 0U, 0x09U, idle) && send_bs_burst(state, opts, 1U, 0x09U, idle);
    }
    sent = sent && send_bs_burst(state, opts, 0U, 0x07U, block);
    opts->dmr_mono = 0;
    state->dmr_stereo = 0;
    return sent ? feed_result(state) : -1;
}

static int
run_continuity_cases(dsd_opts* opts, dsd_state* state) {
    static const reader_case cases[] = {
        {&k_ms, 1U, 1U, 0U, 0, 0, 0, 1, "MS reader: the block after the other slot it skipped"},
        {&k_ms, 1U, 1U, 0U, 0, 0, 1, 1, "Tier I continuous mode: the duplicate on the other slot is skipped"},
        {&k_direct_ts2, 1U, 1U, 0U, 0, 0, 0, 1, "direct mode, explicit TS2 sync"},
        {&k_ms, 1U, 1U, 1U, 0, 0, 0, 0, "MS reader: an own-slot burst missed between"},
        {&k_ms, 1U, 1U, 0U, 1, 0, 0, 0, "MS reader: a new symbol timeline between"},
        {&k_ms, 1U, 1U, 0U, 0, 1, 0, 0, "MS reader: a new carrier between"},
        {&k_ms, 2U, 2U, 0U, 0, 0, 0, 1, "MS reader before the colour code locks: one colour code"},
        {&k_ms, 1U, 2U, 0U, 0, 0, 0, 0, "MS reader before the colour code locks: the block of another colour code"},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const int got = send_reader_packet(opts, state, &cases[i]);
        if (got != cases[i].want) {
            DSD_FPRINTF(stderr, "\n%s: got %d, want %d\n", cases[i].tag, got, cases[i].want);
            failed = 1;
        }
    }

    static const struct {
        int mono;
        int own_slot_idle;
        int want;
        const char* tag;
    } bs[] = {
        {0, 0, 1, "standalone repeater bursts: TS1 header, TS2 traffic, TS1 block"},
        {1, 0, 1, "standalone repeater bursts with -fr (each on its CACH slot): TS1 header, TS2 traffic, TS1 block"},
        {0, 1, 0, "standalone repeater bursts: an idle burst in the header's next TS1 position"},
    };

    for (size_t i = 0; i < sizeof bs / sizeof bs[0]; ++i) {
        const int got = send_bs_packet(opts, state, bs[i].mono, bs[i].own_slot_idle);
        if (got != bs[i].want) {
            DSD_FPRINTF(stderr, "\n%s: got %d, want %d\n", bs[i].tag, got, bs[i].want);
            failed = 1;
        }
    }
    return failed;
}

/* A voice LC header Hytera OTA Encrypt encrypted (TG 1000, SRC 900) and its key, both public test vectors (dsd-fme's
   hytera_ota_unit_testing()). */
static const uint8_t k_ota_vlc[12] = {0xDE, 0x49, 0x98, 0x49, 0x1F, 0xE4, 0xDA, 0x82, 0x2D, 0x5D, 0x55, 0x68};
static const uint8_t k_ota_key[16] = {0x17, 0xBF, 0xE5, 0x9B, 0x29, 0xA0, 0x61, 0x36,
                                      0xFB, 0x7D, 0x38, 0x11, 0xFD, 0x1A, 0x49, 0x04};

/* 1 when lane @p lane's call names TG 1000 and SRC 900. */
static int
ota_call_published(const dsd_state* state, uint8_t lane) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, lane, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && call.ota_target_id == 1000U && call.ota_source_id == 900U;
}

/* The header @p vlc (none sent when NULL) on a repeater from reset, TS1 headers with TS2 idle between them, up to six:
   the header after which the call names TG 1000 and SRC 900, 0 when none did, -1 when a burst could not be built. */
static int
repeater_header_published_at(dsd_opts* opts, dsd_state* state, const uint8_t* key, const uint8_t vlc[12]) {
    static const uint8_t idle[12] = {0};
    reset_state(state);
    dsd_key_set_dmr_ota(state, key);
    for (int n = 1; n <= 6; n++) {
        if ((n > 1 && !send_bs_burst(state, opts, 1U, 0x09U, idle)) || !send_bs_burst(state, opts, 0U, 0x01U, vlc)) {
            return -1;
        }
        if (ota_call_published(state, 0U)) {
            return n;
        }
    }
    return 0;
}

/* Cold start, from reset through the real readers, no colour code lock set up: Hytera OTA Encrypt adds no acquisition
   step. On a repeater the confidence gate withholds the carrier's first header until the colour code locks, the same
   header sent in clear is published at the second, and so is the encrypted one with the key, never without it. An MS
   and a direct-mode transmission (either slot) publish the first header. 0 when all held, 1 otherwise. */
static int
send_ota_header_cold(dsd_opts* opts, dsd_state* state) {
    static const uint8_t lc[9] = {0x00, 0x00, 0x00, 0x00, 0x03, 0xE8, 0x00, 0x03, 0x84}; /* TG 1000, SRC 900 */
    uint8_t clear[12];
    DSD_MEMCPY(clear, lc, sizeof lc);
    dmr_test_encode_rs_12_9(lc, clear + 9);
    for (size_t i = 9; i < 12U; ++i) {
        clear[i] ^= 0x96U;
    }
    int failed = 0;
    const int clear_at = repeater_header_published_at(opts, state, NULL, clear);
    const int keyed_at = repeater_header_published_at(opts, state, k_ota_key, k_ota_vlc);
    const int none_at = repeater_header_published_at(opts, state, NULL, k_ota_vlc);
    if (clear_at != 2 || keyed_at != 2 || none_at != 0) {
        DSD_FPRINTF(stderr, "\nOTA cold start, repeater: published at header %d clear, %d with the key, %d without\n",
                    clear_at, keyed_at, none_at);
        failed = 1;
    }
    for (int keyed = 0; keyed <= 1; keyed++) {
        static const burst_source* const froms[] = {&k_ms, &k_direct_ts1, &k_direct_ts2};
        for (size_t i = 0; i < sizeof froms / sizeof froms[0]; i++) {
            reset_state(state);
            dsd_key_set_dmr_ota(state, keyed ? k_ota_key : NULL);
            const int sent = receive_burst(opts, state, froms[i], 0x01U, k_ota_vlc);
            if (!sent || ota_call_published(state, 0U) != keyed) {
                DSD_FPRINTF(stderr, "\nOTA cold start, %zu, key %d: first header published %d\n", i, keyed,
                            ota_call_published(state, 0U));
                failed = 1;
            }
        }
    }
    dsd_key_set_dmr_ota(state, NULL);
    return failed;
}

int
main(void) {
    InitAllFecFunction();
    if (!dmr_test_check_reference_burst()) {
        return 100;
    }
    static dsd_opts opts;
    static dsd_state state;
    state.event_history_s = calloc(2, sizeof *state.event_history_s);
    if (state.event_history_s == NULL) {
        return 101;
    }
    opts.aggressive_framesync = 1;

    /* A burst of another mode between the header and its block on the header's lane (issue #800, fail closed): the
       transmission the header began was interrupted there, so a block of the header's own mode after it is not shown to
       be that packet's. A burst on another lane (direct mode's slot 2 is lane 1; an MS-sourced burst, which has no
       slot, is read on lane 0) leaves the header's binding alone. */
    static const struct {
        const burst_source* header;
        const burst_source* between;
        const burst_source* block;
        const char* tag;
        unsigned between_at; /* symbols after the header: 288 its own slot's next burst, 144 the other slot's */
        int want;
        int revokes; /* the burst between is another sender kind's on the header's lane: send_packet() */
    } cases[] = {
        {&k_direct_ts2, NULL, &k_direct_ts2, "direct mode, header and block on slot 2", 0U, 1, 0},
        {&k_direct_ts1, NULL, &k_direct_ts1, "direct mode, header and block on slot 1", 0U, 1, 0},
        {&k_direct_ts2, NULL, &k_direct_ts1, "direct mode, header on slot 2, block on slot 1", 0U, 0, 0},
        {&k_direct_ts1, NULL, &k_direct_ts2, "direct mode, header on slot 1, block on slot 2", 0U, 0, 0},
        {&k_direct_ts1, NULL, &k_ms, "direct-mode header, repeater-mode (MS-sourced) block", 0U, 0, 0},
        {&k_ms, NULL, &k_direct_ts1, "repeater-mode (MS-sourced) header, direct-mode block", 0U, 0, 0},
        {&k_ms, NULL, &k_ms, "repeater-mode (MS-sourced) header and block", 0U, 1, 0},
        /* TS 102 361-4 6.5.0: all UDT blocks shall be transmitted consecutively. An idle burst in the slot's next
           position after the header ends the UDT, so the block a frame later joins nothing (it was kept before). */
        {&k_direct_ts1, &k_direct_ts1, &k_direct_ts1, "direct mode, an idle burst of the same mode between", 288U, 0,
         0},
        {&k_direct_ts1, &k_ms, &k_direct_ts1, "direct mode, a repeater-mode burst between on its lane", 288U, 0, 1},
        {&k_ms, &k_direct_ts1, &k_ms, "repeater mode, a direct-mode burst between on its lane", 288U, 0, 1},
        {&k_direct_ts2, &k_ms, &k_direct_ts2, "direct mode slot 2, a repeater-mode burst on the other lane", 144U, 1,
         0},
        {&k_direct_ts1, &k_ms_unreadable, &k_direct_ts1, "direct mode, an unreadable repeater-mode burst between", 288U,
         0, 1},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const int got = send_packet(&opts, &state, cases[i].header, cases[i].between, cases[i].between_at,
                                    cases[i].revokes, cases[i].block);
        if (got != cases[i].want) {
            DSD_FPRINTF(stderr, "\n%s: got %d, want %d\n", cases[i].tag, got, cases[i].want);
            failed = 1;
        }
    }

    static const struct {
        uint8_t header_slot;
        uint8_t block_slot;
        int want;
    } lane0[] = {{2U, 2U, 1}, {2U, 1U, 0}, {1U, 2U, 0}};

    for (size_t i = 0; i < sizeof lane0 / sizeof lane0[0]; ++i) {
        const int got = send_lane0_packet(&opts, &state, lane0[i].header_slot, lane0[i].block_slot);
        if (got != lane0[i].want) {
            DSD_FPRINTF(stderr, "\none lane, header on slot %u, block on slot %u: got %d, want %d\n",
                        (unsigned)lane0[i].header_slot, (unsigned)lane0[i].block_slot, got, lane0[i].want);
            failed = 1;
        }
    }
    failed |= run_continuity_cases(&opts, &state);
    failed |= send_ota_header_cold(&opts, &state);
    const int trunked = send_trunked_mono_header_then_gps(&opts, &state);
    if (trunked != 1) {
        DSD_FPRINTF(stderr, "\n-fr -T, TS2 voice LC header then its embedded GPS on TS2: got %d, want 1\n", trunked);
        failed = 1;
    }
    const int after_proof = send_trunked_header_after_a_conventional_proof(&opts, &state);
    if (after_proof != 1) {
        DSD_FPRINTF(stderr, "\n-fr proving TS2, then -T and a TS1 voice LC header: got %d, want 1\n", after_proof);
        failed = 1;
    }
    const int beside = send_trunked_headers_beside_a_call(&opts, &state);
    if (beside != 1) {
        DSD_FPRINTF(stderr, "\n-fr -T, a TS1 call, then two TS2 voice LC headers: got %d, want 1\n", beside);
        failed = 1;
    }
    dsd_state_ext_free_all(&state);
    free(state.event_history_s);
    if (failed == 0) {
        DSD_FPRINTF(stdout, "DMR_DATA_HEADER_AIR: PASS\n");
    }
    return failed;
}
