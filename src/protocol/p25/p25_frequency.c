// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * p25_frequency.c
 * P25 Channel to Frequency Calculator
 *
 * NXDN Channel to Frequency Calculator
 *
 * LWVMOBILE
 * 2022-11 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/trunk_tuning_hooks.h"

enum {
    P25_FREQ_MODE_AUTO = -1,
    P25_FREQ_MODE_FDMA = 0,
    P25_FREQ_MODE_TDMA = 1,
};

int
p25_channel_type_is_tdma(int chan_type) {
    int type = chan_type & 0xF;
    return p25_channel_type_slots_per_carrier(type) > 1 ? 1 : 0;
}

void
p25_invalidate_chan_map_for_iden(dsd_state* state, int iden) {
    dsd_state_p25_invalidate_iden_chan_map(state, iden);
}

static void
p25_invalidate_chan_map(dsd_state* state) {
    for (int iden = 0; iden < 16; iden++) {
        p25_invalidate_chan_map_for_iden(state, iden);
    }
}

static int
p25_auto_prefers_tdma(const dsd_state* state, int iden) {
    int explicit_hint = state->p25_chan_tdma_explicit[iden];
    if (explicit_hint == 0x02) {
        return 1;
    }
    if (explicit_hint == 0x01) {
        return 0;
    }
    if (explicit_hint == 0x03) {
        /* Both tables hold this identifier: the phase of the checked block being dispatched decides, whatever the
           stored control-channel type says; outside one the sync, then the stored type. */
        const int block_phase = p25_block_phase();
        if (block_phase != DSD_P25_CC_PHASE_NONE) {
            return block_phase == DSD_P25_CC_PHASE_TDMA ? 1 : 0;
        }
        if (DSD_SYNC_IS_P25P2(state->synctype) || state->p25_cc_is_tdma == 1) {
            return 1;
        }
        return 0;
    }
    return 0;
}

static const p25_iden_entry_t*
p25_select_iden_entry(const dsd_state* state, int iden, int mode, int* out_use_tdma) {
    int prefer_tdma = (mode == P25_FREQ_MODE_TDMA) ? 1 : 0;
    const p25_iden_entry_t* primary = NULL;
    const p25_iden_entry_t* fallback = NULL;

    if (mode == P25_FREQ_MODE_AUTO) {
        prefer_tdma = p25_auto_prefers_tdma(state, iden);
    }

    primary = prefer_tdma ? &state->p25_iden_tdma[iden] : &state->p25_iden_fdma[iden];
    fallback = prefer_tdma ? &state->p25_iden_fdma[iden] : &state->p25_iden_tdma[iden];

    if (primary->populated) {
        if (out_use_tdma) {
            *out_use_tdma = prefer_tdma;
        }
        return primary;
    }
    if (fallback->populated) {
        if (out_use_tdma) {
            *out_use_tdma = !prefer_tdma;
        }
        return fallback;
    }
    if (out_use_tdma) {
        *out_use_tdma = prefer_tdma;
    }
    return primary;
}

static int
p25_iden_slot_is_ambiguous(const dsd_state* state, int iden) {
    return state->p25_iden_fdma[iden].populated && state->p25_iden_tdma[iden].populated;
}

static int
p25_chan16_valid(uint16_t chan16) {
    return chan16 != 0xFFFFU;
}

static int
p25_iden_valid(int iden) {
    return iden >= 0 && iden <= 15;
}

/* What one resolution does besides computing: P25_FREQ_LEARN writes the channel map row, P25_FREQ_QUIET prints nothing
   about a channel that does not resolve (p25_broadcast_channel_freq()). */
#define P25_FREQ_LEARN 0x1U
#define P25_FREQ_QUIET 0x2U

static int
p25_channel_tdma_denom(const dsd_opts* opts, const dsd_state* state, int iden, int mode, int use_tdma_denom, int type,
                       unsigned int flags, int* out_denom) {
    const int report = (flags & P25_FREQ_QUIET) == 0U;
    int denom = 1;
    if (use_tdma_denom) {
        if (type < 0 || type > 15) {
            if (report) {
                DSD_FPRINTF(stderr, "\n  P25 FREQ: unknown iden type %d (iden %d)", type, iden);
            }
            return 0;
        }
        denom = p25_channel_type_slots_per_carrier(type);
        if (denom <= 0) {
            if (report) {
                DSD_FPRINTF(stderr, "\n  P25 FREQ: invalid slots/carrier for type %d", type);
            }
            return 0;
        }
    } else if (mode == P25_FREQ_MODE_AUTO && state->p25_chan_tdma_explicit[iden] == 0 && state->p25_sys_is_tdma == 1) {
        denom = 2;
        if (report && opts && opts->verbose > 1) {
            DSD_FPRINTF(stderr, "\n  P25 FREQ: iden %d tdma unknown; fallback denom=2 (P2 CC)", iden);
        }
    }
    *out_denom = denom;
    return 1;
}

static int
p25_channel_cached_freq(const dsd_state* state, uint16_t chan16, int ambiguous, long int* out_freq) {
    if (ambiguous || state->trunk_chan_map[chan16] == 0) {
        return 0;
    }
    *out_freq = state->trunk_chan_map[chan16];
    DSD_FPRINTF(stderr, "\n  P25 FREQ: map ch=0x%04X -> %.6lf MHz", chan16, (double)(*out_freq) / 1000000.0);
    return 1;
}

static void
p25_freq_trace_init(p25_freq_trace_t* trace, int channel) {
    if (!trace) {
        return;
    }
    DSD_MEMSET(trace, 0, sizeof(*trace));
    trace->channel = (uint16_t)channel;
    trace->iden = -1;
    trace->chan_type = -1;
    DSD_SNPRINTF(trace->source, sizeof trace->source, "%s", "unknown");
}

static void
p25_freq_trace_set_source(p25_freq_trace_t* trace, const char* source) {
    if (!trace || !source) {
        return;
    }
    DSD_SNPRINTF(trace->source, sizeof trace->source, "%s", source);
    trace->source[sizeof trace->source - 1] = '\0';
}

static void
p25_freq_trace_set_failure(p25_freq_trace_t* trace, const char* failure) {
    if (!trace || !failure) {
        return;
    }
    DSD_SNPRINTF(trace->failure, sizeof trace->failure, "%s", failure);
    trace->failure[sizeof trace->failure - 1] = '\0';
}

static int
p25_iden_entry_ready(const p25_iden_entry_t* entry) {
    return entry->populated && entry->base_freq != 0 && entry->chan_spac != 0;
}

static void
p25_freq_trace_set_entry(p25_freq_trace_t* trace, int iden, int use_tdma_denom, int type) {
    if (!trace) {
        return;
    }
    trace->iden = iden;
    trace->use_tdma = use_tdma_denom;
    trace->chan_type = type;
}

static void
p25_freq_trace_set_math(p25_freq_trace_t* trace, int denom, int step, int ambiguous) {
    if (!trace) {
        return;
    }
    trace->denom = denom;
    trace->step = step;
    trace->ambiguous = ambiguous;
}

static void
p25_freq_trace_set_cached(p25_freq_trace_t* trace, long freq) {
    if (!trace) {
        return;
    }
    trace->cached = 1;
    trace->freq_hz = freq;
    p25_freq_trace_set_source(trace, "cached-map");
}

static void
p25_freq_trace_set_computed(p25_freq_trace_t* trace, const dsd_state* state, int iden, int mode, int use_tdma_denom,
                            int denom, long long base, long long spac, long freq) {
    if (!trace) {
        return;
    }
    trace->base_hz = base * 5LL;
    trace->spacing_hz = spac * 125LL;
    trace->freq_hz = freq;
    if (mode == P25_FREQ_MODE_AUTO && state->p25_chan_tdma_explicit[iden] == 0 && state->p25_sys_is_tdma == 1
        && !use_tdma_denom && denom == 2) {
        p25_freq_trace_set_source(trace, "iden-fdma-tdma-fallback");
    } else {
        p25_freq_trace_set_source(trace, use_tdma_denom ? "iden-tdma" : "iden-fdma");
    }
}

/* What a channel that does not resolve prints, unless the lookup is a quiet one (P25_FREQ_QUIET). */
static void
p25_freq_report_invalid_iden(unsigned int flags, int iden) {
    if ((flags & P25_FREQ_QUIET) == 0U) {
        DSD_FPRINTF(stderr, "\n  P25 FREQ: invalid iden %d", iden);
    }
}

static void
p25_freq_report_missing_iden(unsigned int flags, int iden, const p25_iden_entry_t* entry) {
    if ((flags & P25_FREQ_QUIET) == 0U) {
        DSD_FPRINTF(stderr, "\n  P25 FREQ: missing iden %d params (populated=%d, base=%ld, spac=%d); refusing tune",
                    iden, entry->populated, entry->base_freq, entry->chan_spac);
    }
}

static void
p25_freq_report_out_of_range(unsigned int flags, int iden, uint16_t chan16, long long freq_hz) {
    if ((flags & P25_FREQ_QUIET) == 0U) {
        DSD_FPRINTF(stderr, "\n  P25 FREQ: iden=%d ch=0x%04X computes %lld Hz, outside 1..%ld Hz; refusing tune", iden,
                    chan16, freq_hz, DSD_TRUNK_FREQ_MAX_HZ);
    }
}

/* @p flags: P25_FREQ_LEARN and P25_FREQ_QUIET. Without P25_FREQ_LEARN it resolves and writes no channel map row
   (process_channel_to_freq_unlearned()). */
static long int
p25_channel_to_freq_impl(const dsd_opts* opts, dsd_state* state, int channel, int mode, unsigned int flags,
                         p25_freq_trace_t* trace) {
    p25_freq_trace_init(trace, channel);
    if (!state) {
        p25_freq_trace_set_source(trace, "invalid-state");
        p25_freq_trace_set_failure(trace, "missing-state");
        return 0;
    }

    //RX and SU TX frequencies.
    //SU RX = (Base Frequency) + (Channel Number) x (Channel Spacing).

    /*
	Channel Spacing: This is a frequency multiplier for the channel
	number. It is used as a multiplier in other messages that specify
	a channel field value. The channel spacing (kHz) is computed as
	(Channel Spacing) x (0.125 kHz).
	*/

    // Sanitize to 16-bit channel (iden:4 | chan:12)
    uint16_t chan16 = (uint16_t)channel;

    //0x0000 is a valid channel when IDEN 0 exists; 0xFFFF is the sentinel.
    if (!p25_chan16_valid(chan16)) {
        p25_freq_trace_set_source(trace, "invalid-channel");
        p25_freq_trace_set_failure(trace, "sentinel-channel");
        return 0;
    }

    //Note: Base Frequency is calculated as (Base Frequency) x (0.000005 MHz) from the IDEN_UP message.

    long int freq = 0;
    int iden = (chan16 >> 12) & 0xF;
    if (!p25_iden_valid(iden)) {
        p25_freq_report_invalid_iden(flags, iden);
        p25_freq_trace_set_source(trace, "invalid-iden");
        p25_freq_trace_set_failure(trace, "invalid-iden");
        return 0;
    }

    int use_tdma_denom = 0;
    const p25_iden_entry_t* entry = p25_select_iden_entry(state, iden, mode, &use_tdma_denom);
    int type = entry->chan_type & 0xF;
    p25_freq_trace_set_entry(trace, iden, use_tdma_denom, type);

    int denom = 1;
    if (!p25_channel_tdma_denom(opts, state, iden, mode, use_tdma_denom, type, flags, &denom)) {
        p25_freq_trace_set_source(trace, "invalid-denom");
        p25_freq_trace_set_failure(trace, "invalid-tdma-denom");
        return 0;
    }
    int step = (chan16 & 0xFFF) / denom;

    int ambiguous = p25_iden_slot_is_ambiguous(state, iden);
    p25_freq_trace_set_math(trace, denom, step, ambiguous);
    if (p25_channel_cached_freq(state, chan16, ambiguous, &freq)) {
        p25_freq_trace_set_cached(trace, freq);
        return freq;
    }

    if (!p25_iden_entry_ready(entry)) {
        p25_freq_report_missing_iden(flags, iden, entry);
        p25_freq_trace_set_source(trace, use_tdma_denom ? "missing-iden-tdma" : "missing-iden-fdma");
        p25_freq_trace_set_failure(trace, "missing-iden-params");
        return 0;
    }

    /* In 64 bits: the IDEN base is a 32-bit over-the-air field in 5 Hz units, so base * 5 alone overflows a 32-bit long
       (Windows) once it passes about 2.147 GHz. A result outside 1..DSD_TRUNK_FREQ_MAX_HZ names no tunable channel. A
       stored base at or below 0 is one too: where long is 32-bit, a raw base of 2^31 or more (past 10 GHz) is stored
       negative, and a channel offset could otherwise lift it to a small, plausible frequency. */
    const long long base = entry->base_freq;
    const long long spac = entry->chan_spac;
    const long long freq_hz = (base * 5LL) + ((long long)step * spac * 125LL);
    if (base <= 0 || freq_hz <= 0 || freq_hz > DSD_TRUNK_FREQ_MAX_HZ) {
        p25_freq_report_out_of_range(flags, iden, chan16, freq_hz);
        p25_freq_trace_set_computed(trace, state, iden, mode, use_tdma_denom, denom, base, spac, 0);
        p25_freq_trace_set_failure(trace, "freq-out-of-range");
        return 0;
    }
    freq = (long int)freq_hz;
    p25_freq_trace_set_computed(trace, state, iden, mode, use_tdma_denom, denom, base, spac, freq);
    DSD_FPRINTF(stderr, "\n  P25 FREQ: iden=%d type=%d ch=0x%04X -> %.6lf MHz", iden, type, chan16,
                (double)freq / 1000000.0);
    if (opts && opts->verbose > 1) {
        DSD_FPRINTF(stderr, " (base5=%lldHz spac125=%lldHz denom=%d step=%d)", base * 5LL, spac * 125LL, denom, step);
    }
    /* freq is in 1..DSD_TRUNK_FREQ_MAX_HZ here (checked above), so only an ambiguous IDEN slot keeps it uncached. */
    if (!ambiguous && (flags & P25_FREQ_LEARN) != 0U) {
        dsd_state_set_trunk_chan_freq(state, chan16, freq);
    }
    return freq;
}

static void
p25_promote_iden_if_site_match(const dsd_state* state, p25_iden_entry_t* entry, unsigned long long cur_wacn,
                               unsigned long long cur_sys) {
    if (!entry->populated || entry->trust >= 2 || entry->wacn != cur_wacn || entry->sysid != cur_sys) {
        return;
    }
    int rf_ok = (entry->rfss == 0 || entry->rfss == state->p2_rfssid);
    int st_ok = (entry->site == 0 || entry->site == state->p2_siteid);
    if (rf_ok && st_ok) {
        entry->trust = 2;
    }
}

// P25 channel -> frequency mapping
// - Channel format: 4-bit iden (MSBs) + 12-bit channel number.
// - Frequency calculation per OP25 practice:
//     freq_hz = base[iden]*5 + (step * spacing[iden] * 125)
//   Where:
//     base[iden] is in units of 5 Hz (per IDEN_UP encoding),
//     spacing[iden] is in units of 125 Hz,
//     step = channel_number / slots_per_carrier[type]
// - channel types and slots-per-carrier follow the observed TDMA channel type mapping.
long int
process_channel_to_freq(const dsd_opts* opts, dsd_state* state, int channel) {
    return p25_channel_to_freq_impl(opts, state, channel, P25_FREQ_MODE_AUTO, P25_FREQ_LEARN, NULL);
}

long int
process_channel_to_freq_trace(const dsd_opts* opts, dsd_state* state, int channel, p25_freq_trace_t* trace) {
    return p25_channel_to_freq_impl(opts, state, channel, P25_FREQ_MODE_AUTO, P25_FREQ_LEARN, trace);
}

long int
process_channel_to_freq_unlearned(const dsd_opts* opts, dsd_state* state, int channel, p25_freq_trace_t* trace) {
    return p25_channel_to_freq_impl(opts, state, channel, P25_FREQ_MODE_AUTO, 0U, trace);
}

long int
p25_broadcast_channel_freq(const dsd_opts* opts, dsd_state* state, int channel, int learn) {
    return p25_channel_to_freq_impl(opts, state, channel, P25_FREQ_MODE_AUTO,
                                    P25_FREQ_QUIET | (learn ? P25_FREQ_LEARN : 0U), NULL);
}

// Format the suffix printed after a four-hex-digit P25 channel ("Active Ch: 2A46%s").
//
// It always starts with the channel as <iden>-<chan> -- identifier, dash, decimal
// 12-bit channel, the notation DSDPlus uses and the channel-map CSV accepts as a
// key -- so a line from the event history can be pasted into a -C map as-is.
// For a TDMA identifier it adds the FDMA-equivalent channel and slot, since Phase 2
// grants use 6.25 kHz channel numbering (e.g. 0x0148) while the Learned Channels
// list is keyed by the 12.5 kHz FDMA channel (e.g. 0x00A4).
//
// Example output: " (0-328) (FDMA 00A4 S1)" for TDMA, " (2-2630)" for FDMA.
// The widest output is 25 bytes; call sites use 32-byte buffers.
void
p25_format_chan_suffix(const dsd_state* state, uint16_t chan, int slot_hint, char* out, size_t outsz) {
    if (!out || outsz == 0) {
        return;
    }
    out[0] = '\0';

    int iden = (chan >> 12) & 0xF;
    int raw = chan & 0xFFF;

    const int key_len = DSD_SNPRINTF(out, outsz, " (%d-%d)", iden, raw);
    if (key_len < 0 || (size_t)key_len >= outsz || !state) {
        return;
    }

    int use_tdma_denom = 0;
    const p25_iden_entry_t* entry = p25_select_iden_entry(state, iden, P25_FREQ_MODE_AUTO, &use_tdma_denom);

    // Derive the channel type from the selected FDMA/TDMA identity entry.
    int type = entry->chan_type & 0xF;
    int denom = 1;
    if (use_tdma_denom) {
        if (type >= 0 && type <= 15) {
            denom = p25_channel_type_slots_per_carrier(type);
        }
    } else if (state->p25_chan_tdma_explicit[iden] == 0 && state->p25_sys_is_tdma == 1) {
        // Conservative fallback when TDMA IDEN not yet learned
        denom = 2;
    }

    if (denom <= 1) {
        // FDMA: the key is the whole story
        return;
    }

    int fdma = raw / denom;
    int slot = raw % denom;
    if (slot_hint >= 0 && slot_hint < denom) {
        slot = slot_hint;
    }

    // Print only the 12-bit channel index for FDMA to match the Learned list
    // (which commonly shows values like 00A4), and include slot.
    // Display slots as 1-based (S1/S2) to match UI conventions
    DSD_SNPRINTF(out + key_len, outsz - (size_t)key_len, " (FDMA %04X S%d)", fdma & 0xFFF, slot + 1);
}

void
p25_reset_iden_tables(dsd_state* state) {
    if (!state) {
        return;
    }
    for (int i = 0; i < 16; i++) {
        state->p25_chan_tdma_explicit[i] = 0;
    }

    // Reset the dual-array IDEN storage
    DSD_MEMSET(state->p25_iden_fdma, 0, sizeof(state->p25_iden_fdma));
    DSD_MEMSET(state->p25_iden_tdma, 0, sizeof(state->p25_iden_tdma));

    state->p25_pending_announcement_count = 0;
    DSD_MEMSET(state->p25_pending_announcements, 0, sizeof(state->p25_pending_announcements));

    state->p25_secondary_cc_count = 0;
    DSD_MEMSET(state->p25_secondary_cc_entries, 0, sizeof(state->p25_secondary_cc_entries));
}

static void
p25_reset_system_metadata(dsd_state* state) {
    state->p25_cc_prot_valid = 0;
    state->p25_cc_prot_algid = 0;

    state->p25_sys_services_valid = 0;
    state->p25_sys_services_available = 0;
    state->p25_sys_services_supported = 0;
    state->p25_sys_services_request_priority = 0;

    state->p25_site_lra_valid = 0;
    state->p25_site_lra = 0;
    state->p25_site_network_active_valid = 0;
    state->p25_site_network_active = 0;
}

static int
p25_drop_foreign_iden(p25_iden_entry_t* entry, const dsd_state* state) {
    if (!entry->populated || (entry->wacn == 0ULL && entry->sysid == 0ULL)
        || (entry->wacn == state->p2_wacn && entry->sysid == state->p2_sysid)) {
        return 0;
    }
    DSD_MEMSET(entry, 0, sizeof *entry);
    return 1;
}

static uint16_t
p25_drop_foreign_idens(dsd_state* state) {
    uint16_t mask = 0;
    for (int iden = 0; iden < 16; iden++) {
        if (p25_drop_foreign_iden(&state->p25_iden_fdma[iden], state)) {
            state->p25_chan_tdma_explicit[iden] &= 0xFEU; // clear the FDMA bit
            mask |= (uint16_t)(1U << iden);
        }
        if (p25_drop_foreign_iden(&state->p25_iden_tdma[iden], state)) {
            state->p25_chan_tdma_explicit[iden] &= 0xFDU; // clear the TDMA bit
            mask |= (uint16_t)(1U << iden);
        }
    }
    return mask;
}

int
p25_update_system_identity(dsd_state* state, unsigned long long wacn, unsigned long long sysid) {
    if (!state || (wacn == 0 && sysid == 0)) {
        return 0;
    }
    if (state->p2_wacn == wacn && state->p2_sysid == sysid) {
        return 1;
    }
    /* Patches are another system's too: a table owned by another system goes (dsd_p25_patch_note_system()). */
    (void)dsd_p25_patch_note_system(state, (uint32_t)wacn, (uint16_t)sysid);
    const int was_known = state->p2_wacn != 0 || state->p2_sysid != 0;
    if (was_known) {
        p25_reset_iden_tables(state);
        p25_reset_system_metadata(state);
        p25_invalidate_chan_map(state);
    }
    state->p2_wacn = wacn;
    state->p2_sysid = sysid;
    /* Registration owners are per system: the old system's go, its registered addresses stay. */
    p25_aff_drop_foreign_owners(state);
    /* WACN and SYSID are two thirds of the Phase 2 seed, so a proof of the seed they replace does not carry over
       (issue #804): a burst or a checked network status proves the new one, and the NAC it names (issue #802). */
    dsd_state_forget_p2_proof(state);
    uint16_t mask = was_known ? 0 : p25_drop_foreign_idens(state);
    uint16_t seed_mask = 0;
    (void)dsd_state_p25_bandplan_seed_mask(state, &seed_mask);
    mask |= seed_mask;
    // The seed reconciles even with no rows. Coalesce first-learn drops and replacements;
    // a known-system change already cleared the whole map.
    for (int iden = 0; iden < 16; iden++) {
        if (!was_known && (mask & (1U << iden))) {
            p25_invalidate_chan_map_for_iden(state, iden);
        }
    }
    return 1;
}

// Promote any IDENs whose provenance matches the current site to trusted
void
p25_confirm_idens_for_current_site(dsd_state* state) {
    if (!state) {
        return;
    }
    unsigned long long cur_wacn = state->p2_wacn;
    unsigned long long cur_sys = state->p2_sysid;
    if (cur_wacn == 0 && cur_sys == 0) {
        return;
    }

    // Promote trust in dual-array entries
    for (int i = 0; i < 16; i++) {
        p25_promote_iden_if_site_match(state, &state->p25_iden_fdma[i], cur_wacn, cur_sys);
        p25_promote_iden_if_site_match(state, &state->p25_iden_tdma[i], cur_wacn, cur_sys);
    }
}

/* VHF/UHF base frequency boundaries (in 5 Hz units, as encoded in IDEN_UP).
 * freq_hz = base_freq * 5, so:
 *   VHF: 136.000 MHz = 27200000 * 5 Hz → base_freq = 0x019F0A00
 *         172.000 MHz = 34400000 * 5 Hz → base_freq = 0x020CE700
 *   UHF: 380.000 MHz = 76000000 * 5 Hz → base_freq = 0x0487AB00 (approx)
 *         512.000 MHz = 102400000 * 5 Hz → base_freq = 0x061A8000
 */
#define P25_VHF_BASE_MIN 0x019F0A00L
#define P25_VHF_BASE_MAX 0x020CE700L
#define P25_UHF_BASE_MIN 0x0487AB00L
#define P25_UHF_BASE_MAX 0x061A8000L

/**
 * @brief Determine if a base frequency falls in the VHF or UHF band.
 *
 * Checks whether @p base_freq (encoded in 5 Hz units per IDEN_UP) falls
 * within VHF (136–172 MHz) or UHF (380–512 MHz). Used as a sanity check for
 * VHF/UHF identifier updates.
 *
 * @param base_freq  Raw base frequency value in 5 Hz units.
 * @return 1 if VHF or UHF range, 0 otherwise.
 */
int
p25_is_vhf_uhf_base_freq(long int base_freq) {
    // VHF: 136–172 MHz
    if (base_freq >= P25_VHF_BASE_MIN && base_freq <= P25_VHF_BASE_MAX) {
        return 1;
    }
    // UHF: 380–512 MHz
    if (base_freq >= P25_UHF_BASE_MIN && base_freq <= P25_UHF_BASE_MAX) {
        return 1;
    }
    return 0;
}

int
p25_iden_vu_bandwidth_hz(uint8_t bw_vu) {
    switch (bw_vu & 0x0FU) {
        case 0x4U: return 6250;
        case 0x5U: return 12500;
        default: return 0;
    }
}

/* The DFA base frequency (TS 1-A §6.5.36) in Hz; 0 for a code with no fixed value (system definable). */
static long int
nxdn_dfa_base_hz(uint8_t code) {
    switch (code) {
        case 1U: return 100000000L; //100 MHz
        case 2U: return 330000000L; //330 MHz
        case 3U: return 400000000L; //400 MHz
        case 4U: return 750000000L; //750 MHz
        default: return 0;
    }
}

/* The DFA step (TS 1-A §6.5.36) in Hz; 0 for a code with no fixed value (system definable). */
static long int
nxdn_dfa_step_hz(uint8_t code) {
    switch (code) {
        case 2U: return 1250L; //1.25 kHz
        case 3U: return 3125L; //3.125 kHz
        default: return 0;
    }
}

/*
 * Resolve an NXDN channel number without changing anything: an imported or learned channel map row first (a DFA site
 * most likely needs no import, unless it has 'system definable' attributes), then DFA arithmetic, only while the
 * channel access parameters are a SITE_INFO's and hold (<dsd-neo/core/nxdn_channel_access.h>). *from_dfa says the
 * frequency was computed rather than read from the map.
 */
static long int
nxdn_channel_resolve(const dsd_state* state, uint16_t channel, int verbose, int* from_dfa) {
    *from_dfa = 0;
    // trunk_chan_map holds DSD_TRUNK_CHAN_MAP_SIZE entries, so the largest uint16_t channel is one
    // past the end; a miscorrected 16-bit outbound number reaches here unfiltered. Only the map
    // lookup is bounded -- DFA below is arithmetic and stays valid for every channel number.
    const long int mapped = dsd_state_trunk_chan_valid(channel) ? state->trunk_chan_map[channel] : 0;
    if (mapped != 0) {
        if (verbose) {
            DSD_FPRINTF(stderr, "\n  Frequency [%.6lf] MHz", (double)mapped / 1000000);
        }
        return mapped;
    }

    if (state->nxdn_rcn != 1) {
        if (verbose) {
            DSD_FPRINTF(stderr, "\n    Channel not found in import file");
        }
        return 0;
    }
    if (!dsd_nxdn_ca_valid(state)) {
        if (verbose) {
            DSD_FPRINTF(stderr, "\n    DFA Settings Not Known -- Unknown Freq;");
        }
        return 0;
    }

    //6.5.45. Outbound/Inbound Frequency Number (OFN/IFN)
    const long int base = nxdn_dfa_base_hz(state->nxdn_base_freq);
    const long int step = nxdn_dfa_step_hz(state->nxdn_step);
    if (!base || !step) {
        if (verbose) {
            DSD_FPRINTF(stderr, "\n    Custom DFA Settings -- Unknown Freq;");
        }
        return 0;
    }
    const long int freq = base + ((long int)channel * step);
    if (verbose) {
        DSD_FPRINTF(stderr, "\n  DFA Frequency [%.6lf] MHz", (double)freq / 1000000);
    }
    *from_dfa = 1;
    return freq;
}

long int
nxdn_channel_to_frequency(dsd_opts* opts, dsd_state* state, uint16_t channel) {
    UNUSED(opts);
    int from_dfa = 0;
    const long int freq = nxdn_channel_resolve(state, channel, 1, &from_dfa);
    // Kept for UI visibility and later reuse, recorded with the parameters it was computed under.
    if (from_dfa) {
        dsd_nxdn_dfa_learn(state, channel, freq);
    }
    return freq;
}

long int
nxdn_channel_to_frequency_quiet(dsd_state* state, uint16_t channel) {
    if (!state) {
        return 0;
    }
    int from_dfa = 0;
    const long int freq = nxdn_channel_resolve(state, channel, 0, &from_dfa);
    if (from_dfa) {
        dsd_nxdn_dfa_learn(state, channel, freq);
    }
    return freq;
}

long int
nxdn_channel_to_frequency_display(const dsd_state* state, uint16_t channel) {
    if (!state) {
        return 0;
    }
    int from_dfa = 0;
    return nxdn_channel_resolve(state, channel, 1, &from_dfa);
}
