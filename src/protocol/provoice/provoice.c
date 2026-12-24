// SPDX-License-Identifier: ISC
#include <dsd-neo/core/bit_packing.h>

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/protocol/edacs/edacs_afs.h>
#include <dsd-neo/protocol/provoice/provoice.h>
#include <dsd-neo/runtime/colors.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/core/synctype_ids.h"
#include "provoice_confirm.h"
#include "provoice_frame.h"

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    uint8_t* raw_bits;
    uint16_t bit_count;
} provoice_reader;

/* One two-level symbol: its hard bit goes to raw_bits, which the header and BF fields are read from, and, when
 * out_reliability is given, the confidence in that bit goes to the soft IMBE decode (issue #588). */
static int
provoice_next_bit(provoice_reader* reader, uint8_t* out_reliability) {
    float symbol = 0.0f;
    int bit = getDibitAndSoftSymbol(reader->opts, reader->state, &symbol);
    reader->raw_bits[reader->bit_count++] = (uint8_t)bit;
    if (out_reliability != NULL) {
        *out_reliability = dsd_two_level_symbol_reliability(reader->opts, reader->state, symbol);
    }
    return bit;
}

static int
provoice_next_bit_callback(void* user, int* out_bit, uint8_t* out_reliability) {
    provoice_reader* reader = (provoice_reader*)user;
    if (reader == NULL || out_bit == NULL || out_reliability == NULL) {
        return -1;
    }
    *out_bit = provoice_next_bit(reader, out_reliability);
    return 0;
}

static void
provoice_read_raw_bits(provoice_reader* reader, int count) {
    int i;
    for (i = 0; i < count; i++) {
        (void)provoice_next_bit(reader, NULL);
    }
}

/* Who an EDACS voice channel's call is to and from, as its grant said (dsd_call_snapshot::kind): every radio, one radio,
   or a group, which standard addressing names by its agency, fleet and subfleet. */
static void
provoice_print_call_info(const dsd_opts* opts, const dsd_state* state) {
    dsd_call_snapshot call;
    if (opts->trunk_enable != 1 || opts->trunk_is_tuned != 1 || (state->ea_mode != 0 && state->ea_mode != 1)
        || dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return;
    }
    /* Only a digital grant names this transmission: an analog call whose channel is not left yet is another one, and a
       call the vocoder alone marked names nobody. */
    if (!DSD_SYNC_IS_PROVOICE(call.protocol) || call.has_service_metadata == 0U) {
        return;
    }
    const unsigned long long target = (unsigned long long)call.ota_target_id;
    const unsigned long long source = (unsigned long long)call.ota_source_id;
    DSD_FPRINTF(stderr, "%s Site: %lld ", KGRN, state->edacs_site_id);
    if (dsd_call_snapshot_is_edacs_all_call(&call)) {
        DSD_FPRINTF(stderr, "All-Call Source: %llu ", source);
    } else if (call.kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        DSD_FPRINTF(stderr, "Target: %llu Source: %llu ", target, source);
    } else if (state->ea_mode == 1) {
        DSD_FPRINTF(stderr, "Group: %llu Source: %llu ", target, source);
    } else {
        const int afs = (int)call.ota_target_id;
        char afs_text[DSD_EDACS_AFS_TEXT_SIZE];
        getAfsString(state, afs_text, (afs >> state->edacs_a_shift) & state->edacs_a_mask,
                     (afs >> state->edacs_f_shift) & state->edacs_f_mask, afs & state->edacs_s_mask);
        DSD_FPRINTF(stderr, "AFS: %s ", afs_text);
    }
    DSD_FPRINTF(stderr, "LCN: %d %s", state->edacs_tuned_lcn, KNRM);
}

static void
provoice_play_voice(dsd_opts* opts, dsd_state* state) {
    playSynthesizedVoiceMS(opts, state);
}

/* A pair reaches the vocoder, the speaker, the recordings and the call record only from a confirmed transmission
   (provoice_confirm.h): this frame ran on from the one before it, one frame later. One sync word is no call: matched once on noise, it played
   the frame behind it as speech. A transmission's first frame (four IMBE frames, 80 ms) is read past, as the hunt's
   credit already was. */
static void
provoice_decode_imbe_pair(dsd_opts* opts, dsd_state* state, dsd_provoice_imbe_frame frame1,
                          dsd_provoice_imbe_frame frame2) {
    if (!provoice_confirm_is_confirmed(state)) {
        return;
    }
    processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_PROVOICE, NULL, NULL, frame1);
    provoice_play_voice(opts, state);
    processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_PROVOICE, NULL, NULL, frame2);
    provoice_play_voice(opts, state);
}

int
processProVoice(dsd_opts* opts, dsd_state* state) {
    uint8_t raw_bits[800];
    dsd_provoice_imbe_frame imbe7100_fr1;
    dsd_provoice_imbe_frame imbe7100_fr2;
    unsigned long long int initial;
    unsigned long long int secondary;
    uint16_t lid;
    uint16_t bf;
    provoice_reader reader;

    DSD_MEMSET(raw_bits, 0, sizeof(raw_bits));

    /* Nothing in the frame below can fail a check, so the evidence is that this one arrived
     * behind its own exact 32-symbol sync word. Weak on its own; two in a row confirm the
     * transmission -- see provoice_confirm.h. */
    provoice_confirm_note_frame_start(state, state->symbolcnt);
    provoice_confirm_begin_frame(state);
    provoice_confirm_note_evidence(state, PROVOICE_EVIDENCE_WEAK);

    reader.opts = opts;
    reader.state = state;
    reader.raw_bits = raw_bits;
    reader.bit_count = 0;

    DSD_FPRINTF(stderr, " VOICE");
    provoice_print_call_info(opts, state);

    provoice_read_raw_bits(&reader, 64 + 16 + 64);
    initial = (unsigned long long int)convert_bits_into_output(&raw_bits[0], 64);
    lid = (uint16_t)convert_bits_into_output(&raw_bits[64], 16);
    secondary = (unsigned long long int)convert_bits_into_output(&raw_bits[80], 64);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n N64: %016llX", initial);
        DSD_FPRINTF(stderr, "\n LID: %04X", lid);
        DSD_FPRINTF(stderr, " %016llX", secondary);
    }

    /* Each pair plays as soon as it is read. Once an input interruption is set, it has cut the frame (a Signal search
       left it, or a live read gave up on a stalled input): every symbol from the cut is an erasure the reader stood in,
       so the frame ends there, as when a pair does not load, and no pair read across or after the cut plays. */
    if (dsd_provoice_load_imbe_frame_pair(provoice_next_bit_callback, &reader, imbe7100_fr1, imbe7100_fr2) < 0
        || state->input_interrupted) {
        DSD_FPRINTF(stderr, "\n");
        provoice_confirm_end_frame(state);
        return provoice_confirm_is_confirmed(state);
    }
    provoice_decode_imbe_pair(opts, state, imbe7100_fr1, imbe7100_fr2);

    provoice_read_raw_bits(&reader, 2);
    provoice_read_raw_bits(&reader, 16);
    bf = (uint16_t)convert_bits_into_output(&raw_bits[(size_t)54u * 8u], 16);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n BF: %04X ", bf);
    }

    if (dsd_provoice_load_imbe_frame_pair(provoice_next_bit_callback, &reader, imbe7100_fr1, imbe7100_fr2) < 0
        || state->input_interrupted) {
        DSD_FPRINTF(stderr, "\n");
        provoice_confirm_end_frame(state);
        return provoice_confirm_is_confirmed(state);
    }
    provoice_decode_imbe_pair(opts, state, imbe7100_fr1, imbe7100_fr2);

    provoice_read_raw_bits(&reader, 2);
    DSD_FPRINTF(stderr, "\n");

    provoice_confirm_end_frame(state);
    return provoice_confirm_is_confirmed(state);
}
