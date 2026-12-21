// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief P25 channel/frequency mapping helpers.
 *
 * Declares small P25 channel mapping and IDEN trust utilities implemented in
 * `src/protocol/p25/p25_frequency.c`.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_FREQUENCY_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_FREQUENCY_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t channel;
    int iden;
    int chan_type;
    int use_tdma;
    int denom;
    int step;
    int ambiguous;
    int cached;
    long long base_hz; /* the IDEN base in Hz; 64-bit, since the 32-bit field in 5 Hz units overflows a 32-bit long */
    long long spacing_hz; /* the IDEN channel spacing in Hz */
    long freq_hz;
    char source[32];
    char failure[64];
} p25_freq_trace_t;

long int process_channel_to_freq(const dsd_opts* opts, dsd_state* state, int channel);
long int process_channel_to_freq_trace(const dsd_opts* opts, dsd_state* state, int channel, p25_freq_trace_t* trace);
/**
 * process_channel_to_freq_trace() that learns no channel map row (@p trace may be NULL): for a channel named by a
 * message whose check failed (a Phase 2 MAC -F let through), which may still be followed but must not teach the map. A
 * row already learned is used.
 */
long int process_channel_to_freq_unlearned(const dsd_opts* opts, dsd_state* state, int channel,
                                           p25_freq_trace_t* trace);
/**
 * process_channel_to_freq() that prints nothing about a channel that does not resolve (a missing identifier, a result
 * out of range, the unknown-TDMA fallback): for a channel a site broadcast names again and again, whose one line is
 * printed when the announcement is first parked (p25_announce_neighbor_channel()), and for a retry of a parked one.
 * @p learn 0 writes no channel map row, as process_channel_to_freq_unlearned(). A resolved channel prints as ever.
 */
long int p25_broadcast_channel_freq(const dsd_opts* opts, dsd_state* state, int channel, int learn);
long int nxdn_channel_to_frequency(dsd_opts* opts, dsd_state* state, uint16_t channel);
long int nxdn_channel_to_frequency_quiet(dsd_state* state, uint16_t channel);
/**
 * Resolve an NXDN channel for display only: printed as nxdn_channel_to_frequency() prints it, but no channel map row
 * is learned. For channels a message names that the receiver will not follow or keep.
 */
long int nxdn_channel_to_frequency_display(const dsd_state* state, uint16_t channel);

void p25_format_chan_suffix(const dsd_state* state, uint16_t chan, int slot_hint, char* out, size_t outsz);
int p25_channel_type_is_tdma(int chan_type);

static inline int
p25_channel_type_slots_per_carrier(int chan_type) {
    const int type = chan_type & 0xF;
    return type <= 2 ? 1 : (type == 4 ? 4 : 2);
}

void p25_invalidate_chan_map_for_iden(dsd_state* state, int iden);

/**
 * @brief Determine if a base frequency falls in the VHF or UHF band.
 *
 * Returns 1 if @p base_freq (in 5 Hz units, as encoded in IDEN_UP messages)
 * falls within the VHF range (136–172 MHz) or UHF range (380–512 MHz).
 * Returns 0 otherwise.
 *
 * @param base_freq  Raw base frequency value in 5 Hz units.
 * @return 1 if VHF or UHF, 0 otherwise.
 */
int p25_is_vhf_uhf_base_freq(long int base_freq);
int p25_iden_vu_bandwidth_hz(uint8_t bw_vu);

void p25_reset_iden_tables(dsd_state* state);
/** Store WACN/SysID and reset identity-dependent channel and metadata state when they change. */
int p25_update_system_identity(dsd_state* state, unsigned long long wacn, unsigned long long sysid);
void p25_confirm_idens_for_current_site(dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_FREQUENCY_H_ */
