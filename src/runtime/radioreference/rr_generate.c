// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * RadioReference records -> dsd-neo import files.
 *
 * Pure and I/O-free, compiled unconditionally: none of this needs curl or expat.
 * Every rule here encodes a verified property of src/core/file/dsd_import.c or of
 * the consuming protocol, not a formatting preference. The two that bite hardest:
 *
 * - The importer's LCN list is POSITIONAL. csv_chan_import_apply_field() takes a
 *   slot only when column 1 parses as a decimal in [0, 65535) AND the row yields
 *   a second token, so a malformed row silently renumbers every LCN below it.
 *   That is why a gap is written as an explicit "<lcn>,0" placeholder rather than
 *   omitted, and why no row ever carries an empty or non-numeric column.
 * - The header line is discarded unconditionally and never validated, so omitting
 *   it would silently eat the first data row.
 */

#include "rr_internal.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The fourth field opts into categories without being mistaken for an extended
 * policy header, whose fourth field must read "priority". */
#define RR_GROUP_HEADER "DEC,Mode,Name,Category,(generated from RadioReference)\n"
#define RR_CHAN_HEADER  "ChannelNumber(dec),frequency(Hz) (generated from RadioReference; do not delete this line)\n"

/* The importer's opt-in for the channel map's name column is the header's
 * third field, trimmed and compared case-insensitively, reading exactly
 * "name" (chan_header_has_name_column() in dsd_import.c); the generator note
 * moves to a fourth field so it is never mistaken for one. Trunked systems
 * have no per-channel name to offer (see dsd_rr_site_freq below), so they keep
 * RR_CHAN_HEADER and its "default cc" note is never read as a name. */
#define RR_CHAN_CONV_HEADER                                                                                            \
    "ChannelNumber(dec),frequency(Hz),name,(generated from RadioReference; do not delete this line)\n"

/* dsd_tg_policy_entry::name is char[50]: the shared cap for every RR label the
 * generator writes, talkgroup names and conventional repeater names alike, so
 * there is one sanitiser and one cap rather than a second one per label kind.
 * A 49-byte name already pushes the terminal's Scan Mode row past 80 columns,
 * which is a reason to leave the cap alone, not to raise it. */
#define RR_NAME_MAX           49U

/* csv_chan_import_apply_field() returns before both the map write and the LCN
 * append when column 1 is < 0 or >= 0xFFFF, so such a row contributes nothing. */
#define RR_CHAN_NUMBER_MAX    65534L

/* csv_chan_freq_plausible(): anything outside this is dropped by the importer. */
#define RR_FREQ_MIN_HZ        100000LL
#define RR_FREQ_MAX_HZ        ((long long)DSD_TRUNK_FREQ_MAX_HZ)

/* EDACS indexes the runtime's scan list as lcn - 1 with lcn < 26, so only the
 * first 25 slots are reachable for EDACS. The list itself is heap-backed and
 * unbounded; scanner mode rolls over 0..lcn_freq_count-1. */
#define RR_EDACS_LCN_MAX      25U

/* Connect Plus LCNs are 4 bits (dmr_csbk.c); Tier III channel numbers are 12
 * bits with 0 and 0xFFF reserved, so 1..4094 is usable. */
#define RR_CONPLUS_LCN_MAX    15L
#define RR_TIER3_CHAN_MAX     4094L

/* Capacity Plus and XPT expand RR LCN n into LSNs 2n-1 and 2n. */
#define RR_LSN_SOURCE_MAX     (RR_CHAN_NUMBER_MAX / 2L)

/* Connect Plus only, by convention - nothing special-cases 999. Its effects are
 * trunk_chan_map[999] and the CC taking positional slot 0 of the LCN list; a
 * 4-bit Con+ grant never names it. Tier III cannot use it: 999 is a channel
 * number there (1..4094), so a grant to it would tune the control channel. */
#define RR_DEFAULT_CC_CHAN    999L

/* Tier III seeds its control frequencies under LPCN 0, CHNULL: never a grant's
 * channel (dmr_t3_lpcn_is_channel()), while the row still takes its positional
 * slot in the LCN list the control-channel hunt walks. */
#define RR_TIER3_SEED_CHAN    0L

/* A P25 lcn small enough to be a row index is not a (iden << 12) | chan grant
 * identifier. Real RR data is always in that range, so the verbatim branch below
 * is currently dead - it is kept because RR could start populating ch_id. */
#define RR_P25_IDENTIFIER_MIN 4096L

/* ------------------------------------------------------------------------- */
/* Small text and string helpers                                              */
/* ------------------------------------------------------------------------- */

/** Growable output text with a sticky failure (RR_GENERATE_*), so row loops stay branch-free. */
typedef struct {
    char* data;
    size_t len;
    size_t cap;
    int failed;
} rr_text;

/**
 * @brief Append a counted string, growing the buffer by doubling.
 *
 * A failure is sticky: later appends become no-ops and the caller checks once.
 *
 * @param text    Buffer.
 * @param add     Bytes to append.
 * @param add_len Length of @p add, not counting the terminator.
 */
static void
rr_text_add_n(rr_text* text, const char* add, size_t add_len) {
    if (text->failed) {
        return;
    }
    if (add == NULL) {
        text->failed = RR_GENERATE_REFUSED;
        return;
    }

    const size_t needed = text->len + add_len + 1U;
    if (needed > text->cap) {
        size_t next = (text->cap == 0U) ? 1024U : text->cap;
        while (next < needed) {
            if (next > SIZE_MAX / 2U) {
                text->failed = RR_GENERATE_NO_MEMORY;
                return;
            }
            next *= 2U;
        }
        char* grown = (char*)rr_realloc(text->data, next);
        if (grown == NULL) {
            text->failed = RR_GENERATE_NO_MEMORY;
            return;
        }
        text->data = grown;
        text->cap = next;
    }

    DSD_MEMCPY(text->data + text->len, add, add_len);
    text->len += add_len;
    text->data[text->len] = '\0';
}

/**
 * @brief Append a NUL-terminated string.
 *
 * @param text Buffer.
 * @param add  String to append.
 */
static void
rr_text_add(rr_text* text, const char* add) {
    if (text->failed) {
        return;
    }
    if (add == NULL) {
        text->failed = RR_GENERATE_REFUSED;
        return;
    }
    rr_text_add_n(text, add, strlen(add));
}

/**
 * @brief Release a text buffer.
 *
 * @param text Buffer.
 */
static void
rr_text_free(rr_text* text) {
    free(text->data);
    text->data = NULL;
    text->len = 0;
    text->cap = 0;
}

/**
 * @brief Append one channel-map row.
 *
 * @param text    Buffer.
 * @param chan    Column 1. Callers guarantee [0, RR_CHAN_NUMBER_MAX].
 * @param freq_hz Column 2. 0 is the deliberate placeholder for a known gap.
 * @param note    Optional third column. Under RR_CHAN_HEADER it is a free-text
 *                note the importer ignores; under RR_CHAN_CONV_HEADER it is
 *                the sanitized repeater name the importer stores. NULL omits
 *                the column entirely rather than writing it empty, which is
 *                what an unnamed row under either header must do.
 */
static void
rr_text_chan_row(rr_text* text, long chan, long long freq_hz, const char* note) {
    char line[160];
    const int written = (note != NULL) ? DSD_SNPRINTF(line, sizeof(line), "%ld,%lld,%s\n", chan, freq_hz, note)
                                       : DSD_SNPRINTF(line, sizeof(line), "%ld,%lld\n", chan, freq_hz);
    if (written <= 0 || (size_t)written >= sizeof(line)) {
        text->failed = RR_GENERATE_REFUSED;
        return;
    }
    rr_text_add_n(text, line, (size_t)written);
}

/**
 * @brief Append a preview warning, ignoring allocation failure.
 *
 * A warning that cannot be recorded must not fail the import it describes.
 *
 * @param list Warning list, or NULL.
 * @param text Warning text.
 */
static void
rr_warn(dsd_rr_warning_list* list, const char* text) {
    if (list == NULL) {
        return;
    }
    (void)dsd_rr_warning_list_add(list, text);
}

/**
 * @brief Case-insensitive substring test.
 *
 * @param haystack Text to search, or NULL.
 * @param needle   Text to find; an empty needle never matches.
 * @return 1 on a match, 0 otherwise.
 */
static int
rr_contains_ci(const char* haystack, const char* needle) {
    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return 0;
    }
    const size_t needle_len = strlen(needle);
    const size_t hay_len = strlen(haystack);
    if (needle_len > hay_len) {
        return 0;
    }
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (dsd_strncasecmp(haystack + i, needle, needle_len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Protocol table                                                             */
/* ------------------------------------------------------------------------- */

/*
 * One row per protocol, so classification, the decode flag, the channel-map
 * requirement and the conventional predicate can never drift apart.
 *
 * `alternate` is the simulcast form for P25 and the ESK form for EDACS, and
 * `alt_on` records WHICH of the two answers selects it. Testing both together
 * would cross the families: dsd_rr_site_is_simulcast() keys off siteDescr and
 * siteModulation and fires for any protocol, so an EDACS site described as
 * "Simulcast" would otherwise be handed -fH and decode nothing. `scan` is the
 * conventional multi-repeater form, which is the only place -Y appears, and
 * `scan_alternate` covers the one case that needs both (a simulcast P25
 * repeater list).
 *
 * Trunked P25 always carries -^: supplying a channel map sets
 * p25_has_user_lcn_list(), which would otherwise disable the decoder's own
 * learned SCCB candidates. Conventional P25 does not, because -Y turns trunking
 * off outright and there is no control channel to hunt. Simulcast P25 is -mq
 * alone, as the Qt P25 Simulcast chip carries it (saved_systems_model.cpp):
 * -mq alone runs the default decoder set, Auto, with Phase 1 and Phase 2; under
 * its modulation lock the symbol-rate search only steps between the profiles
 * with the locked timing (4800/4 and 4800/2 at 48 kHz), so the NXDN48, dPMR and
 * ProVoice profiles Auto adds are never tried there.
 */
#define RR_ALT_NEVER        0U /* no alternate form */
#define RR_ALT_ON_SIMULCAST 1U
#define RR_ALT_ON_ESK       2U

typedef struct {
    dsd_rr_protocol protocol;
    unsigned char conventional;
    unsigned char map_need; /* 0 none, 1 optional, 2 required */
    unsigned char alt_on;   /* which answer selects `alternate`: RR_ALT_* */
    const char* base;
    const char* alternate;
    const char* scan;
    const char* scan_alternate;
    /* token is the on-disk identity of the enum value: a provenance sidecar
       written by one build is read by another, so it is never localised, never
       renamed and never renumbered. short_name is display only - a terminal list
       column, at most DSD_RR_PROTO_SHORT_NAME_MAX bytes - and may be reworded
       freely because nothing reads it back. Both are columns of THIS row rather
       than a parallel table so a protocol cannot gain a decode flag without also
       gaining an on-disk identity, which would silently write recipe-less
       sidecars. */
    const char* token;
    const char* short_name;
    /* Largest talkgroup ID the protocol can carry, inclusive; 0 sets none. */
    uint32_t id_max;
} rr_protocol_entry;

static const rr_protocol_entry k_protocols[] = {
    {DSD_RR_PROTO_P25, 0U, 1U, RR_ALT_ON_SIMULCAST, "-ft -^", "-mq -^", NULL, NULL, "p25", "P25", 0U},
    {DSD_RR_PROTO_DMR_CONPLUS, 0U, 2U, RR_ALT_NEVER, "-fs", NULL, NULL, NULL, "dmr_conplus", "DMR Con+", 0U},
    {DSD_RR_PROTO_DMR_CAPPLUS, 0U, 2U, RR_ALT_NEVER, "-fs", NULL, NULL, NULL, "dmr_capplus", "DMR Cap+", 0U},
    {DSD_RR_PROTO_DMR_TIER3, 0U, 2U, RR_ALT_NEVER, "-fs", NULL, NULL, NULL, "dmr_tier3", "DMR TIII", 0U},
    {DSD_RR_PROTO_DMR_XPT, 0U, 2U, RR_ALT_NEVER, "-fs", NULL, NULL, NULL, "dmr_xpt", "DMR XPT", 0U},
    {DSD_RR_PROTO_NXDN48, 0U, 1U, RR_ALT_NEVER, "-fi", NULL, NULL, NULL, "nxdn48", "NXDN48", 0U},
    {DSD_RR_PROTO_NXDN96, 0U, 1U, RR_ALT_NEVER, "-fn", NULL, NULL, NULL, "nxdn96", "NXDN96", 0U},
    {DSD_RR_PROTO_EDACS_STD, 0U, 2U, RR_ALT_ON_ESK, "-fh", "-fH", NULL, NULL, "edacs_std", "EDACS", 0U},
    {DSD_RR_PROTO_EDACS_EA, 0U, 2U, RR_ALT_ON_ESK, "-fe", "-fE", NULL, NULL, "edacs_ea", "EDACS EA", 0U},
    {DSD_RR_PROTO_P25_CONV, 1U, 1U, RR_ALT_ON_SIMULCAST, "-ft", "-mq", "-ft -Y", "-mq -Y", "p25_conv", "P25 conv", 0U},
    {DSD_RR_PROTO_DMR_CONV, 1U, 1U, RR_ALT_NEVER, "-fs", NULL, "-fs -Y", NULL, "dmr_conv", "DMR conv", 0U},
    {DSD_RR_PROTO_NXDN48_CONV, 1U, 1U, RR_ALT_NEVER, "-fi", NULL, "-fi -Y", NULL, "nxdn48_conv", "NXDN48 conv", 0U},
    {DSD_RR_PROTO_NXDN96_CONV, 1U, 1U, RR_ALT_NEVER, "-fn", NULL, "-fn -Y", NULL, "nxdn96_conv", "NXDN96 conv", 0U},
    {DSD_RR_PROTO_TETRA, 0U, 0U, RR_ALT_NEVER, "-fT", NULL, NULL, NULL, "tetra", "TETRA", 0xFFFFFFU},
};

/**
 * @brief Find a protocol's table row.
 *
 * @param protocol Protocol.
 * @return The row, or NULL for DSD_RR_PROTO_UNSUPPORTED and anything unknown.
 */
static const rr_protocol_entry*
rr_protocol_row(dsd_rr_protocol protocol) {
    for (size_t i = 0; i < sizeof(k_protocols) / sizeof(k_protocols[0]); i++) {
        if (k_protocols[i].protocol == protocol) {
            return &k_protocols[i];
        }
    }
    return NULL;
}

int
dsd_rr_protocol_is_conventional(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL && row->conventional != 0U) ? 1 : 0;
}

int
dsd_rr_protocol_is_trunked(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL && row->conventional == 0U) ? 1 : 0;
}

int
dsd_rr_chan_map_need(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL) ? (int)row->map_need : 0;
}

uint32_t
dsd_rr_protocol_id_max(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL) ? row->id_max : 0U;
}

int
dsd_rr_talkgroup_writable(const dsd_rr_talkgroup* talkgroup, dsd_rr_protocol protocol) {
    if (talkgroup == NULL || !talkgroup->tg_dec_valid) {
        return 0;
    }
    const uint32_t id_max = dsd_rr_protocol_id_max(protocol);
    return (id_max == 0U || talkgroup->tg_dec <= id_max) ? 1 : 0;
}

const char*
dsd_rr_protocol_token(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL) ? row->token : NULL;
}

const char*
dsd_rr_protocol_short_name(dsd_rr_protocol protocol) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    return (row != NULL) ? row->short_name : NULL;
}

dsd_rr_protocol
dsd_rr_protocol_from_token(const char* token) {
    if (token == NULL || token[0] == '\0') {
        return DSD_RR_PROTO_UNSUPPORTED;
    }
    for (size_t i = 0; i < sizeof(k_protocols) / sizeof(k_protocols[0]); i++) {
        if (strcmp(k_protocols[i].token, token) == 0) {
            return k_protocols[i].protocol;
        }
    }
    return DSD_RR_PROTO_UNSUPPORTED;
}

const char*
dsd_rr_decode_flag(dsd_rr_protocol protocol, int simulcast, int esk, int scan_list) {
    const rr_protocol_entry* row = rr_protocol_row(protocol);
    if (row == NULL) {
        return NULL;
    }
    /* Each answer only selects the alternate for the family it belongs to: a
     * simulcast-described EDACS site must not pick up the ESK form, and an ESK
     * answer must not turn P25 into QPSK. */
    const int alternate =
        (row->alt_on == RR_ALT_ON_SIMULCAST && simulcast != 0) || (row->alt_on == RR_ALT_ON_ESK && esk != 0);
    if (scan_list != 0 && row->scan != NULL) {
        return (alternate && row->scan_alternate != NULL) ? row->scan_alternate : row->scan;
    }
    if (alternate && row->alternate != NULL) {
        return row->alternate;
    }
    return row->base;
}

/* ------------------------------------------------------------------------- */
/* Classification                                                             */
/* ------------------------------------------------------------------------- */

/**
 * @brief Classify a DMR system from its flavor description.
 *
 * "Conventional" is tested first and deliberately: without it the Tier 3
 * fallback would claim flavor 43, and dsd-neo would hunt for a control channel
 * a Conventional Networked system does not have.
 *
 * @param flavor Flavor description.
 * @return The DMR protocol kind.
 */
static dsd_rr_protocol
rr_classify_dmr(const char* flavor) {
    if (rr_contains_ci(flavor, "Conventional")) {
        return DSD_RR_PROTO_DMR_CONV;
    }
    if (rr_contains_ci(flavor, "Connect Plus")) {
        return DSD_RR_PROTO_DMR_CONPLUS;
    }
    if (rr_contains_ci(flavor, "Capacity Plus")) {
        return DSD_RR_PROTO_DMR_CAPPLUS;
    }
    if (rr_contains_ci(flavor, "XPT")) {
        return DSD_RR_PROTO_DMR_XPT;
    }
    return DSD_RR_PROTO_DMR_TIER3;
}

/**
 * @brief Classify an NXDN system, resolving its rate.
 *
 * The rate lives in the flavor for the NEXEDGE rows ("NEXEDGE 9600") and only in
 * the voice description for the IDAS/Kenwood ones, which carry no rate at all -
 * so both are consulted, flavor first, defaulting to 4800.
 *
 * @param flavor Flavor description.
 * @param voice  Voice description.
 * @return The NXDN protocol kind.
 */
static dsd_rr_protocol
rr_classify_nxdn(const char* flavor, const char* voice) {
    /* The flavor answers when it names a rate at all; only then does the voice
     * string get a say, which is what the IDAS and Kenwood rows need. */
    const int flavor_wide = rr_contains_ci(flavor, "9600");
    const int flavor_narrow = rr_contains_ci(flavor, "4800");
    const int wide = flavor_wide || (!flavor_narrow && rr_contains_ci(voice, "9600"));

    if (rr_contains_ci(flavor, "Conventional")) {
        return wide ? DSD_RR_PROTO_NXDN96_CONV : DSD_RR_PROTO_NXDN48_CONV;
    }
    return wide ? DSD_RR_PROTO_NXDN96 : DSD_RR_PROTO_NXDN48;
}

/**
 * @brief Classify an EDACS system from its flavor description.
 *
 * The Extended Addressing branch matches the full words: the abbreviation "EA"
 * never appears on the wire. SCAT is a single-channel variant dsd-neo's EDACS
 * trunking cannot follow.
 *
 * @param flavor Flavor description.
 * @return EDACS_STD, EDACS_EA or UNSUPPORTED.
 */
static dsd_rr_protocol
rr_classify_edacs(const char* flavor) {
    if (rr_contains_ci(flavor, "SCAT")) {
        return DSD_RR_PROTO_UNSUPPORTED;
    }
    if (rr_contains_ci(flavor, "Extended Addressing")) {
        return DSD_RR_PROTO_EDACS_EA;
    }
    /* Standard, Networked Standard and both Narrowband rows all decode as
     * EDACS Standard; the w/ESK suffix is a mode toggle, not a variant. */
    if (rr_contains_ci(flavor, "Standard") || rr_contains_ci(flavor, "Networked")
        || rr_contains_ci(flavor, "Narrowband")) {
        return DSD_RR_PROTO_EDACS_STD;
    }
    return DSD_RR_PROTO_UNSUPPORTED;
}

dsd_rr_protocol
dsd_rr_protocol_classify(const char* type_descr, const char* flavor_descr, const char* voice_descr) {
    const char* type = (type_descr != NULL) ? type_descr : "";
    const char* flavor = (flavor_descr != NULL) ? flavor_descr : "";
    const char* voice = (voice_descr != NULL) ? voice_descr : "";

    /* Type is checked before the MOTOTRBO fallback so the "Motorola" type -
     * which is Type II/SmartZone and unsupported - can never be read as DMR. */
    if (rr_contains_ci(type, "Project 25")) {
        /* RR carries "Conventional Networked" under P25 too (flavor 48). It has
         * no control channel, so it must never reach the trunked P25 path. */
        return rr_contains_ci(flavor, "Conventional") ? DSD_RR_PROTO_P25_CONV : DSD_RR_PROTO_P25;
    }
    if (rr_contains_ci(type, "NXDN")) {
        return rr_classify_nxdn(flavor, voice);
    }
    if (rr_contains_ci(type, "EDACS")) {
        return rr_classify_edacs(flavor);
    }
    /* RadioReference has one TETRA flavor ("Standard"); the type alone decides
     * so a flavor it adds later still imports. */
    if (rr_contains_ci(type, "TETRA")) {
        return DSD_RR_PROTO_TETRA;
    }
    if (rr_contains_ci(type, "DMR") || rr_contains_ci(flavor, "MOTOTRBO")) {
        return rr_classify_dmr(flavor);
    }
    return DSD_RR_PROTO_UNSUPPORTED;
}

dsd_rr_protocol
dsd_rr_protocol_classify_details(const dsd_rr_trs_details* details, const dsd_rr_support_maps* maps) {
    if (details == NULL || maps == NULL) {
        return DSD_RR_PROTO_UNSUPPORTED;
    }
    /* Flavor and voice IDs are namespaced by system type, so both lookups are
     * keyed on the (sType, id) pair. For the type list, stype == id. */
    const char* type = dsd_rr_support_lookup(&maps->types, details->type_id, details->type_id);
    const char* flavor = dsd_rr_support_lookup(&maps->flavors, details->type_id, details->flavor_id);
    const char* voice = dsd_rr_support_lookup(&maps->voices, details->type_id, details->voice_id);
    return dsd_rr_protocol_classify(type, flavor, voice);
}

int
dsd_rr_flavor_has_esk(const char* flavor_descr) {
    return rr_contains_ci(flavor_descr, "ESK") ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Site helpers                                                               */
/* ------------------------------------------------------------------------- */

/**
 * @brief Whether a frequency is one the importer would accept.
 *
 * @param freq_hz Frequency in Hz; 0 is what an unparseable MHz text leaves.
 * @return 1 when usable.
 */
static int
rr_freq_usable(long long freq_hz) {
    return (freq_hz >= RR_FREQ_MIN_HZ && freq_hz <= RR_FREQ_MAX_HZ) ? 1 : 0;
}

long long
dsd_rr_site_control_freq_hz(const dsd_rr_site* site) {
    if (site == NULL || site->freqs == NULL) {
        return 0;
    }
    for (size_t i = 0; i < site->freq_count; i++) {
        if (site->freqs[i].is_control && rr_freq_usable(site->freqs[i].freq_hz)) {
            return site->freqs[i].freq_hz;
        }
    }
    for (size_t i = 0; i < site->freq_count; i++) {
        if (site->freqs[i].is_alt_control && rr_freq_usable(site->freqs[i].freq_hz)) {
            return site->freqs[i].freq_hz;
        }
    }
    return 0;
}

long long
dsd_rr_site_first_freq_hz(const dsd_rr_site* site) {
    if (site == NULL || site->freqs == NULL) {
        return 0;
    }
    for (size_t i = 0; i < site->freq_count; i++) {
        if (rr_freq_usable(site->freqs[i].freq_hz)) {
            return site->freqs[i].freq_hz;
        }
    }
    return 0;
}

int
dsd_rr_site_is_simulcast(const dsd_rr_site* site) {
    if (site == NULL) {
        return 0;
    }
    if (rr_contains_ci(site->descr, "Simulcast")) {
        return 1;
    }
    /* Substring, not equality: the field reads "CQPSK Phase 1" or
     * "WCQPSK Phase 1 (NFM)", and no site anywhere carries the bare "LSM". */
    return (rr_contains_ci(site->modulation, "CQPSK") || rr_contains_ci(site->modulation, "LSM")) ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Channel-map row collection                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    long chan;
    long long freq_hz;
} rr_chan_row;

/** Why frequencies were left out, so the caller can word the warning. */
typedef struct {
    size_t no_freq;
    size_t no_chan;
    size_t out_of_range;
    size_t duplicate_chan;
} rr_skip_counts;

/**
 * @brief Resolve a frequency's channel number.
 *
 * ch_id overrides lcn, mirroring the reference decoder. A ch_id that does not
 * parse leaves lcn in place silently, except on Tier III, where lcn is a
 * meaningless 1-based row index and ch_id carries the real channel number: there
 * a frequency without a parseable ch_id has no channel number at all.
 *
 * @param freq       Site frequency.
 * @param ch_id_only Non-zero for Tier III: no lcn fallback.
 * @return The channel number, or -1 when there is none.
 */
static long
rr_freq_channel(const dsd_rr_site_freq* freq, int ch_id_only) {
    long value = (!ch_id_only && freq->lcn >= 0) ? (long)freq->lcn : -1L;
    if (freq->ch_id[0] != '\0') {
        long parsed = 0;
        if (rr_parse_long_strict(freq->ch_id, &parsed) == 0 && parsed >= 0) {
            value = parsed;
        }
    }
    return value;
}

/** @brief qsort comparator: channel ascending, then frequency. */
static int
rr_chan_row_cmp(const void* lhs, const void* rhs) {
    const rr_chan_row* a = (const rr_chan_row*)lhs;
    const rr_chan_row* b = (const rr_chan_row*)rhs;
    if (a->chan != b->chan) {
        return (a->chan < b->chan) ? -1 : 1;
    }
    if (a->freq_hz != b->freq_hz) {
        return (a->freq_hz < b->freq_hz) ? -1 : 1;
    }
    return 0;
}

/**
 * @brief Collect a site's usable (channel, frequency) pairs, sorted and deduped.
 *
 * @param site      Site to walk.
 * @param ch_id_only Non-zero when only ch_id names a channel (rr_freq_channel()).
 * @param min_chan  Lowest channel number this protocol can express.
 * @param max_chan  Highest channel number this protocol can express.
 * @param out_rows  Receives the heap array; caller frees. NULL when count is 0.
 * @param out_count Receives the row count.
 * @param skips     Receives per-reason skip counts.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_collect_rows(const dsd_rr_site* site, int ch_id_only, long min_chan, long max_chan, rr_chan_row** out_rows,
                size_t* out_count, rr_skip_counts* skips) {
    *out_rows = NULL;
    *out_count = 0;
    if (site->freq_count == 0U || site->freqs == NULL) {
        return 0;
    }

    rr_chan_row* rows = (rr_chan_row*)rr_calloc(site->freq_count, sizeof(*rows));
    if (rows == NULL) {
        return RR_GENERATE_NO_MEMORY;
    }

    size_t count = 0;
    for (size_t i = 0; i < site->freq_count; i++) {
        const dsd_rr_site_freq* freq = &site->freqs[i];
        const long chan = rr_freq_channel(freq, ch_id_only);
        if (!rr_freq_usable(freq->freq_hz)) {
            skips->no_freq++;
        } else if (chan < 0) {
            skips->no_chan++;
        } else if (chan < min_chan || chan > max_chan) {
            skips->out_of_range++;
        } else {
            rows[count].chan = chan;
            rows[count].freq_hz = freq->freq_hz;
            count++;
        }
    }

    qsort(rows, count, sizeof(*rows), rr_chan_row_cmp);

    /* One channel number can only hold one frequency in trunk_chan_map[], so the
     * emitted file keeps the first and says so rather than letting the importer
     * silently pick the last. */
    size_t unique = 0;
    for (size_t i = 0; i < count; i++) {
        if (unique > 0U && rows[unique - 1U].chan == rows[i].chan) {
            skips->duplicate_chan++;
            continue;
        }
        rows[unique] = rows[i];
        unique++;
    }

    *out_rows = rows;
    *out_count = unique;
    return 0;
}

/**
 * @brief Emit the warnings a collection pass accumulated.
 *
 * @param skips    Skip counts.
 * @param label    Protocol name for the message.
 * @param range    Human description of the legal channel range.
 * @param warnings Warning list, or NULL.
 */
static void
rr_warn_skips(const rr_skip_counts* skips, const char* label, const char* range, dsd_rr_warning_list* warnings) {
    char msg[DSD_RR_WARNING_TEXT_MAX];
    if (skips->no_freq > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu site frequency/frequencies had no usable value and were skipped.",
                           skips->no_freq);
        rr_warn(warnings, msg);
    }
    if (skips->no_chan > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu %s frequency/frequencies carry no channel number and were skipped.",
                           skips->no_chan, label);
        rr_warn(warnings, msg);
    }
    if (skips->out_of_range > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu %s channel number(s) fall outside %s and were dropped.",
                           skips->out_of_range, label, range);
        rr_warn(warnings, msg);
    }
    if (skips->duplicate_chan > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu duplicate %s channel number(s) were dropped; the first one wins.",
                           skips->duplicate_chan, label);
        rr_warn(warnings, msg);
    }
}

/* ------------------------------------------------------------------------- */
/* Per-protocol channel maps                                                  */
/* ------------------------------------------------------------------------- */

/** Why P25 frequencies did not reach the hunt list. */
typedef struct {
    size_t unusable;
    size_t duplicate;
} rr_p25_skips;

/**
 * @brief Rank a P25 site's frequencies into control-channel hunt order.
 *
 * Column 2 in row order IS the hunt rotation try_next_cc() walks, so the primary
 * control channel goes first, then the alternates, then every remaining site
 * frequency - on a Phase 2 system any site channel can carry the CC after a
 * rotation or failover. Duplicates are dropped; the ranked list is bounded by
 * the site's own frequency count. Nothing is ever padded: a 0 slot does not skip
 * to the next row, it burns a hunt cycle on the known primary, and LCN-sourced
 * probes never get the cooldown a failed candidate-array entry gets.
 *
 * @param site  Site.
 * @param order Receives frequency indexes, ranked. Sized for site->freq_count,
 *              which every ranked entry consumes exactly one of, so the write
 *              can never run past it.
 * @param skips Receives per-reason drop counts.
 * @return Number of indexes written.
 */
static size_t
rr_p25_rank_freqs(const dsd_rr_site* site, size_t* order, rr_p25_skips* skips) {
    size_t count = 0;

    for (int pass = 0; pass < 3; pass++) {
        for (size_t i = 0; i < site->freq_count; i++) {
            const dsd_rr_site_freq* freq = &site->freqs[i];
            const int rank = freq->is_control ? 0 : (freq->is_alt_control ? 1 : 2);
            if (rank != pass) {
                continue;
            }
            if (!rr_freq_usable(freq->freq_hz)) {
                skips->unusable++;
                continue;
            }
            /* The kept frequencies are exactly site->freqs[order[0..count-1]], so
             * the dedup reads them back through `order` rather than carrying a
             * second copy of the list. */
            int duplicate = 0;
            for (size_t k = 0; k < count; k++) {
                if (site->freqs[order[k]].freq_hz == freq->freq_hz) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                skips->duplicate++;
                continue;
            }
            order[count] = i;
            count++;
        }
    }
    return count;
}

/**
 * @brief Whether every ranked P25 frequency carries a real grant identifier.
 *
 * A P25 map row's column 1 is an index into trunk_chan_map[] looked up by the
 * full 16-bit (iden << 12) | chan grant identifier, and that lookup wins over
 * the IDEN band plan with no provenance check - so the identifiers are only
 * emitted verbatim when ALL of them look like real ones and none repeats. Mixing
 * real identifiers with placeholders would be worse than using placeholders
 * throughout.
 *
 * @param site  Site.
 * @param order Ranked frequency indexes.
 * @param count Number of indexes.
 * @return 1 when the identifiers can be trusted, 0 when not, RR_GENERATE_NO_MEMORY when that cannot be told.
 */
static int
rr_p25_identifiers_usable(const dsd_rr_site* site, const size_t* order, size_t count) {
    if (count == 0U) {
        return 0;
    }
    long* seen = (long*)rr_calloc(count, sizeof *seen);
    if (!seen) {
        return RR_GENERATE_NO_MEMORY;
    }
    int usable = 1;
    for (size_t i = 0; i < count; i++) {
        const long chan = rr_freq_channel(&site->freqs[order[i]], 0);
        if (chan < RR_P25_IDENTIFIER_MIN || chan > RR_CHAN_NUMBER_MAX) {
            usable = 0;
            break;
        }
        for (size_t k = 0; k < i; k++) {
            if (seen[k] == chan) {
                usable = 0;
                break;
            }
        }
        if (!usable) {
            break;
        }
        seen[i] = chan;
    }
    free(seen);
    return usable;
}

/**
 * @brief Emit the P25 control-channel hunt list.
 *
 * @param site     Site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_chan_p25(const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    if (site->freq_count == 0U) {
        rr_warn(warnings, "This P25 site lists no usable frequencies, so no channel map was generated.");
        return 0;
    }
    size_t* order = (size_t*)rr_calloc(site->freq_count, sizeof *order);
    if (!order) {
        rr_warn(warnings, "could not allocate the scan list");
        return RR_GENERATE_NO_MEMORY;
    }
    rr_p25_skips skips = {0U, 0U};
    const size_t count = rr_p25_rank_freqs(site, order, &skips);
    if (count == 0U) {
        free(order);
        rr_warn(warnings, "This P25 site lists no usable frequencies, so no channel map was generated.");
        return 0;
    }

    char msg[DSD_RR_WARNING_TEXT_MAX];
    if (skips.unusable > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu site frequency/frequencies had no usable value and were skipped.",
                           skips.unusable);
        rr_warn(warnings, msg);
    }
    if (skips.duplicate > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu duplicate site frequency/frequencies were dropped.", skips.duplicate);
        rr_warn(warnings, msg);
    }

    const int verbatim = rr_p25_identifiers_usable(site, order, count);
    if (verbatim < 0) {
        free(order);
        return verbatim;
    }
    if (!verbatim) {
        rr_warn(warnings, "RadioReference lists no P25 channel identifiers for this site, so column 1 is a "
                          "placeholder: the frequencies are correct and the control-channel hunt list works, but the "
                          "channel-map half is unverified until the site broadcasts its band plan.");
    }

    for (size_t i = 0; i < count; i++) {
        const dsd_rr_site_freq* freq = &site->freqs[order[i]];
        const long chan = verbatim ? rr_freq_channel(freq, 0) : (long)(i + 1U);
        rr_text_chan_row(text, chan, freq->freq_hz, NULL);
    }
    free(order);
    return 0;
}

/** @brief Whether any collected row already holds @p freq_hz. */
static int
rr_rows_hold_freq(const rr_chan_row* rows, size_t count, long long freq_hz) {
    for (size_t i = 0; i < count; i++) {
        if (rows[i].freq_hz == freq_hz) {
            return 1;
        }
    }
    return 0;
}

/**
 * @brief Whether site frequency @p idx is a Tier III control frequency to seed in pass @p pass.
 *
 * Pass 0 takes the primary control frequencies, pass 1 the alternates.
 */
static int
rr_tier3_seed_candidate(const dsd_rr_site* site, int pass, size_t idx) {
    const dsd_rr_site_freq* freq = &site->freqs[idx];
    const int marked = (pass == 0) ? freq->is_control : freq->is_alt_control;
    return marked && rr_freq_usable(freq->freq_hz);
}

/** @brief Whether a seed candidate before (@p pass, @p idx) carries the same frequency, so it was written already. */
static int
rr_tier3_seed_written(const dsd_rr_site* site, int pass, size_t idx) {
    const long long freq_hz = site->freqs[idx].freq_hz;
    for (int p = 0; p <= pass; p++) {
        const size_t end = (p == pass) ? idx : site->freq_count;
        for (size_t i = 0; i < end; i++) {
            if (rr_tier3_seed_candidate(site, p, i) && site->freqs[i].freq_hz == freq_hz) {
                return 1;
            }
        }
    }
    return 0;
}

/**
 * @brief Emit a Tier III site's control-frequency seed rows of passes @p first_pass to @p last_pass (0 primary,
 *        1 alternate).
 *
 * Every marked control frequency of those passes the rows do not hold already
 * is written once under RR_TIER3_SEED_CHAN, ahead of the other rows, so the
 * hunt list starts on a control channel.
 */
static void
rr_tier3_seed_controls(const dsd_rr_site* site, const rr_chan_row* rows, size_t count, int first_pass, int last_pass,
                       rr_text* text) {
    if (!site->freqs) {
        return;
    }
    for (int pass = first_pass; pass <= last_pass; pass++) {
        for (size_t i = 0; i < site->freq_count; i++) {
            const long long freq_hz = site->freqs[i].freq_hz;
            if (rr_tier3_seed_candidate(site, pass, i) && !rr_rows_hold_freq(rows, count, freq_hz)
                && !rr_tier3_seed_written(site, pass, i)) {
                rr_text_chan_row(text, RR_TIER3_SEED_CHAN, freq_hz, "default cc");
            }
        }
    }
}

/** @brief Whether @p freq_hz is a usable control frequency the site marks in pass @p pass (0 primary, 1 alternate). */
static int
rr_tier3_freq_marked(const dsd_rr_site* site, int pass, long long freq_hz) {
    for (size_t i = 0; site->freqs != NULL && i < site->freq_count; i++) {
        if (rr_tier3_seed_candidate(site, pass, i) && site->freqs[i].freq_hz == freq_hz) {
            return 1;
        }
    }
    return 0;
}

/** @brief Emit the rows whose frequency is a marked control frequency of pass @p pass (an alternate only when it is no
 *  primary). Returns how many it wrote. */
static size_t
rr_tier3_emit_marked_rows(const dsd_rr_site* site, const rr_chan_row* rows, size_t count, int pass, rr_text* text) {
    size_t written = 0U;
    for (size_t i = 0; i < count; i++) {
        if (rr_tier3_freq_marked(site, pass, rows[i].freq_hz)
            && !(pass == 1 && rr_tier3_freq_marked(site, 0, rows[i].freq_hz))) {
            rr_text_chan_row(text, rows[i].chan, rows[i].freq_hz, NULL);
            written++;
        }
    }
    return written;
}

/**
 * @brief Emit a Tier III site's rows in hunt order.
 *
 * The rows whose frequency is a marked primary control frequency come first,
 * or with none, the key-0 seeds of the primaries no row holds
 * (rr_tier3_seed_controls()); then the rows of the alternates, then the seeds
 * not written yet (the primaries', after numbered primaries, then the
 * alternates'), then every other row in channel order. A cold hunt so reaches a
 * known primary before any alternate. The rows hold each frequency once, and a
 * seed only one no row holds, so no frequency repeats.
 */
static void
rr_tier3_emit_rows(const dsd_rr_site* site, const rr_chan_row* rows, size_t count, rr_text* text) {
    const int numbered_primary = rr_tier3_emit_marked_rows(site, rows, count, 0, text) != 0U;
    if (!numbered_primary) {
        rr_tier3_seed_controls(site, rows, count, 0, 0, text);
    }
    (void)rr_tier3_emit_marked_rows(site, rows, count, 1, text);
    rr_tier3_seed_controls(site, rows, count, numbered_primary ? 0 : 1, 1, text);
    for (size_t i = 0; i < count; i++) {
        if (!rr_tier3_freq_marked(site, 0, rows[i].freq_hz) && !rr_tier3_freq_marked(site, 1, rows[i].freq_hz)) {
            rr_text_chan_row(text, rows[i].chan, rows[i].freq_hz, NULL);
        }
    }
}

/**
 * @brief Emit a Connect Plus or Tier III channel map.
 *
 * Both index trunk_chan_map[] by the announced channel number. Connect Plus
 * rows are ascending by channel, with the control frequency seeded at the
 * conventional 999 slot when the site marks one; Tier III rows are in hunt
 * order (rr_tier3_emit_rows()), and a frequency without a ch_id is skipped
 * rather than keyed by its row ordinal.
 *
 * @param protocol CONPLUS or TIER3.
 * @param site     Site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_chan_dmr_lcn(dsd_rr_protocol protocol, const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    const int conplus = (protocol == DSD_RR_PROTO_DMR_CONPLUS);
    const long max_chan = conplus ? RR_CONPLUS_LCN_MAX : RR_TIER3_CHAN_MAX;
    rr_chan_row* rows = NULL;
    size_t count = 0;
    rr_skip_counts skips = {0U, 0U, 0U, 0U};

    if (rr_collect_rows(site, !conplus, 1L, max_chan, &rows, &count, &skips) != 0) {
        return RR_GENERATE_NO_MEMORY;
    }
    if (!conplus && skips.no_chan > 0U) {
        char msg[DSD_RR_WARNING_TEXT_MAX];
        const int one = skips.no_chan == 1U;
        (void)DSD_SNPRINTF(msg, sizeof(msg), "RadioReference lists no channel number for %zu %s; add %s in the app.",
                           skips.no_chan, one ? "frequency" : "frequencies", one ? "it" : "them");
        rr_warn(warnings, msg);
        skips.no_chan = 0U;
    }
    rr_warn_skips(&skips, conplus ? "Connect Plus" : "Tier III", conplus ? "1..15" : "1..4094", warnings);

    if (conplus) {
        const long long cc_hz = dsd_rr_site_control_freq_hz(site);
        int seeded = 0;
        for (size_t i = 0; i < count; i++) {
            if (rows[i].chan == RR_DEFAULT_CC_CHAN) {
                seeded = 1;
            }
        }
        if (cc_hz > 0 && !seeded) {
            rr_text_chan_row(text, RR_DEFAULT_CC_CHAN, cc_hz, "default cc");
        }
        for (size_t i = 0; i < count; i++) {
            rr_text_chan_row(text, rows[i].chan, rows[i].freq_hz, NULL);
        }
    } else {
        rr_tier3_emit_rows(site, rows, count, text);
    }

    free(rows);
    return 0;
}

/**
 * @brief Emit a Capacity Plus or XPT channel map.
 *
 * Both consumers index by LSN, and each RR LCN n covers the two timeslots
 * 2n-1 and 2n on the same frequency: dmr_cspdu_xpt_try_tune() walks
 * trunk_chan_map[slot_idx + 1], and dmr_xpt_lcn_to_lsn() converts an
 * announced LCN with LSN = 2n-1. There is no control channel to seed.
 *
 * @param site     Site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_chan_dmr_lsn(const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    rr_chan_row* rows = NULL;
    size_t count = 0;
    rr_skip_counts skips = {0U, 0U, 0U, 0U};

    if (rr_collect_rows(site, 0, 1L, RR_LSN_SOURCE_MAX, &rows, &count, &skips) != 0) {
        return RR_GENERATE_NO_MEMORY;
    }
    rr_warn_skips(&skips, "Capacity Plus/XPT", "1..32767", warnings);

    for (size_t i = 0; i < count; i++) {
        rr_text_chan_row(text, (rows[i].chan * 2L) - 1L, rows[i].freq_hz, NULL);
        rr_text_chan_row(text, rows[i].chan * 2L, rows[i].freq_hz, NULL);
    }

    free(rows);
    return 0;
}

/**
 * @brief Emit an NXDN channel map.
 *
 * NXDN tunes from the map when channel numbers exist and falls back to the DFA
 * calculation when they do not, so an empty result is a valid outcome rather
 * than a failure.
 *
 * @param site     Site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_chan_nxdn(const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    rr_chan_row* rows = NULL;
    size_t count = 0;
    rr_skip_counts skips = {0U, 0U, 0U, 0U};

    if (rr_collect_rows(site, 0, 1L, RR_CHAN_NUMBER_MAX, &rows, &count, &skips) != 0) {
        return RR_GENERATE_NO_MEMORY;
    }
    rr_warn_skips(&skips, "NXDN", "1..65534", warnings);

    if (count == 0U) {
        rr_warn(warnings, "This NXDN site lists no channel numbers, so no channel map was generated; the decoder "
                          "computes frequencies from the channel access data instead.");
    }
    for (size_t i = 0; i < count; i++) {
        rr_text_chan_row(text, rows[i].chan, rows[i].freq_hz, NULL);
    }

    free(rows);
    return 0;
}

/**
 * @brief Emit an EDACS channel map.
 *
 * EDACS resolves an LCN as trunk_lcn_freq[lcn - 1] and never reads
 * trunk_chan_map at all, so data-row order IS the LCN: a gap has to be written
 * as an explicit placeholder or every LCN below it shifts. The importer counts
 * those placeholder rows as skipped, which is why they are also a warning.
 *
 * @param site     Site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 */
static void
rr_chan_edacs(const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    long long by_lcn[RR_EDACS_LCN_MAX + 1U];
    size_t highest = 0;
    size_t dropped = 0;
    DSD_MEMSET(by_lcn, 0, sizeof(by_lcn));

    for (size_t i = 0; i < site->freq_count; i++) {
        const dsd_rr_site_freq* freq = &site->freqs[i];
        /* ch_id is nil on every EDACS frequency, so the LCN is the only source. */
        const long lcn = (freq->lcn >= 0) ? (long)freq->lcn : -1L;
        if (lcn < 1L || !rr_freq_usable(freq->freq_hz)) {
            continue;
        }
        if (lcn > (long)RR_EDACS_LCN_MAX) {
            dropped++;
            continue;
        }
        by_lcn[lcn] = freq->freq_hz;
        if ((size_t)lcn > highest) {
            highest = (size_t)lcn;
        }
    }

    if (dropped > 0U) {
        char msg[DSD_RR_WARNING_TEXT_MAX];
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu EDACS LCN(s) above 25 were dropped; only 25 are reachable.", dropped);
        rr_warn(warnings, msg);
    }

    if (highest == 0U) {
        /* EDACS resolves a voice grant through trunk_lcn_freq[], so an empty map
         * means the session can follow nothing. Silence here would ship a
         * decode-dead import: dsd_rr_generate_chan_csv() reports "no file" and
         * the preview reads as a clean success. */
        rr_warn(warnings, "RadioReference lists no LCN for any frequency on this EDACS site, so no channel map could "
                          "be generated and the decoder cannot follow a voice call. Add the LCNs by hand or pick "
                          "another site.");
        return;
    }

    size_t gaps = 0;
    for (size_t lcn = 1U; lcn <= highest; lcn++) {
        if (by_lcn[lcn] == 0) {
            gaps++;
        }
        rr_text_chan_row(text, (long)lcn, by_lcn[lcn], NULL);
    }
    if (gaps > 0U) {
        char msg[DSD_RR_WARNING_TEXT_MAX];
        (void)DSD_SNPRINTF(msg, sizeof(msg),
                           "%zu EDACS LCN slot(s) have no frequency and were written as placeholders; the import "
                           "reports them as skipped rows, which keeps every later LCN in position.",
                           gaps);
        rr_warn(warnings, msg);
    }
}

/* Defined below beside rr_collapse_label(): sanitizes free text into a name
 * column exactly the way rr_group_emit() sanitizes a talkgroup name. Forward
 * declared here because a conventional row picks its name this early, while
 * the shared label helpers live down in the Group CSV section. */
static int rr_sanitize_name(const char* in, char* out, size_t out_sz);

/**
 * @brief Emit a conventional scanner list.
 *
 * These systems have no control channel and no LCN space: one RR site is one
 * repeater on one frequency, and lcn is 1 on every one of them. The file is the
 * positional frequency list scanner mode walks, so column 1 is the selection
 * order, never RR's lcn - duplicate column-1 values would overwrite each other
 * in trunk_chan_map[]. Column 3 is that repeater's RR site description,
 * sanitized and capped like a talkgroup name; a row whose name sanitizes away
 * to nothing is written with no third column at all, never a trailing comma.
 *
 * @param sites      Selected repeaters, in selection order.
 * @param site_count Number of repeaters.
 * @param text       Output buffer.
 * @param warnings   Warning list, or NULL.
 * @return RR_GENERATE_OK or RR_GENERATE_NO_MEMORY.
 */
static int
rr_chan_conventional(const dsd_rr_site* sites, size_t site_count, rr_text* text, dsd_rr_warning_list* warnings) {
    const size_t cap = site_count > 0U ? site_count : 1U;
    long long* chosen = (long long*)rr_calloc(cap, sizeof *chosen);
    /* Parallel to `chosen`: chosen_site[k] is the index into `sites` that
     * contributed chosen[k], so the name column can be looked up after
     * duplicates and empties have been filtered out. */
    size_t* chosen_site = (size_t*)rr_calloc(cap, sizeof *chosen_site);
    if (!chosen || !chosen_site) {
        free(chosen);
        free(chosen_site);
        rr_warn(warnings, "could not allocate the scan list");
        return RR_GENERATE_NO_MEMORY;
    }
    size_t count = 0;
    size_t duplicates = 0;
    size_t empty = 0;

    for (size_t i = 0; i < site_count; i++) {
        const long long freq_hz = dsd_rr_site_first_freq_hz(&sites[i]);
        if (freq_hz == 0) {
            empty++;
            continue;
        }
        int duplicate = 0;
        for (size_t k = 0; k < count; k++) {
            if (chosen[k] == freq_hz) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            duplicates++;
            continue;
        }
        chosen[count] = freq_hz;
        chosen_site[count] = i;
        count++;
    }

    char msg[DSD_RR_WARNING_TEXT_MAX];
    if (empty > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu selected repeater(s) list no usable frequency and were skipped.",
                           empty);
        rr_warn(warnings, msg);
    }
    if (duplicates > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg),
                           "%zu selected repeater(s) share a frequency already in the list and were "
                           "dropped.",
                           duplicates);
        rr_warn(warnings, msg);
    }

    /* One repeater means "tune it and decode": a one-entry scan list makes
     * no_carrier_step_scanner_mode_if_needed() retune to the frequency it is
     * already on at every hangtime expiry, which is pure churn. */
    if (count < 2U) {
        free(chosen);
        free(chosen_site);
        return 0;
    }

    size_t shortened = 0;
    for (size_t i = 0; i < count; i++) {
        char name[RR_NAME_MAX + 1U] = {0};
        shortened += (size_t)rr_sanitize_name(sites[chosen_site[i]].descr, name, sizeof(name));
        rr_text_chan_row(text, (long)(i + 1U), chosen[i], name[0] != '\0' ? name : NULL);
    }
    if (shortened > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu repeater name(s) were shortened to the 49-byte import limit.",
                           shortened);
        rr_warn(warnings, msg);
    }
    /* Every live radio input retunes for -Y; an I/Q replay or an audio input does not, unless rigctl drives the radio
       behind it. */
    rr_warn(warnings, "Scanning across repeaters needs an RTL-SDR, rtl_tcp, SoapySDR or Airspy input, or a "
                      "rigctl-controlled radio; on any other input the session stays on the first frequency.");
    free(chosen);
    free(chosen_site);
    return 0;
}

/**
 * @brief Dispatch a trunked protocol to its channel-map writer.
 *
 * @param protocol Trunked protocol.
 * @param site     The one selected site.
 * @param text     Output buffer.
 * @param warnings Warning list, or NULL.
 * @return RR_GENERATE_OK, RR_GENERATE_NO_MEMORY, or RR_GENERATE_REFUSED for a kind with no writer.
 */
static int
rr_chan_trunked(dsd_rr_protocol protocol, const dsd_rr_site* site, rr_text* text, dsd_rr_warning_list* warnings) {
    switch (protocol) {
        case DSD_RR_PROTO_P25: return rr_chan_p25(site, text, warnings);
        case DSD_RR_PROTO_DMR_CONPLUS:
        case DSD_RR_PROTO_DMR_TIER3: return rr_chan_dmr_lcn(protocol, site, text, warnings);
        case DSD_RR_PROTO_DMR_CAPPLUS:
        case DSD_RR_PROTO_DMR_XPT: return rr_chan_dmr_lsn(site, text, warnings);
        case DSD_RR_PROTO_NXDN48:
        case DSD_RR_PROTO_NXDN96: return rr_chan_nxdn(site, text, warnings);
        case DSD_RR_PROTO_EDACS_STD:
        case DSD_RR_PROTO_EDACS_EA: rr_chan_edacs(site, text, warnings); return 0;
        default: return RR_GENERATE_REFUSED;
    }
}

int
rr_generate_chan_text(dsd_rr_protocol protocol, const dsd_rr_site* sites, size_t site_count, char** out,
                      size_t* out_len, dsd_rr_warning_list* warnings) {
    if (out == NULL || out_len == NULL) {
        return RR_GENERATE_REFUSED;
    }
    *out = NULL;
    *out_len = 0;
    if (sites == NULL || site_count == 0U || rr_protocol_row(protocol) == NULL) {
        return RR_GENERATE_REFUSED;
    }

    const int conventional = dsd_rr_protocol_is_conventional(protocol);
    rr_text text = {NULL, 0U, 0U, 0};
    rr_text_add(&text, conventional ? RR_CHAN_CONV_HEADER : RR_CHAN_HEADER);
    const size_t header_len = text.len;

    int rc;
    if (conventional) {
        rc = rr_chan_conventional(sites, site_count, &text, warnings);
    } else {
        if (site_count > 1U) {
            rr_warn(warnings, "This system is trunked, so only the first selected site was used.");
        }
        /* A kind with no channel map (TETRA, which learns its carriers from the
         * control channel) emits no rows, so the header-only check below
         * returns the valid "no -C file" result. */
        rc = (dsd_rr_chan_map_need(protocol) == 0) ? 0 : rr_chan_trunked(protocol, &sites[0], &text, warnings);
    }

    if (rc != 0 || text.failed) {
        rr_text_free(&text);
        return rc != 0 ? rc : text.failed;
    }
    if (text.len == header_len) {
        /* Nothing to emit is a valid outcome: no -C file should be written. */
        rr_text_free(&text);
        return RR_GENERATE_OK;
    }

    *out = text.data;
    *out_len = text.len;
    return RR_GENERATE_OK;
}

int
dsd_rr_generate_chan_csv(dsd_rr_protocol protocol, const dsd_rr_site* sites, size_t site_count, char** out,
                         size_t* out_len, dsd_rr_warning_list* warnings) {
    return rr_generate_chan_text(protocol, sites, site_count, out, out_len, warnings) == RR_GENERATE_OK ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Group CSV                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * @brief Whether a byte is whitespace the label should collapse.
 *
 * @param c Byte.
 * @return 1 when it is ASCII whitespace.
 */
static int
rr_is_space(unsigned char c) {
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') ? 1 : 0;
}

/**
 * @brief Shared body of the two label collapsers.
 *
 * @param csv_safe Non-zero to rewrite ',' as '/', which is what a label bound
 *                 for a quoting-free CSV column needs and what a label bound
 *                 for a filename or a screen must not have done to it.
 */
static size_t
rr_collapse_label_impl(const char* in, char* out, size_t out_sz, int csv_safe) {
    size_t len = 0;
    int pending_space = 0;

    /* Two slots of headroom: one iteration can emit a collapsed space and a
     * character before the NUL goes on. */
    for (const unsigned char* p = (const unsigned char*)in; *p != '\0' && len + 2U < out_sz; p++) {
        const unsigned char c = *p;
        if (rr_is_space(c)) {
            pending_space = 1;
            continue;
        }
        if (c < 0x20U || c == 0x7FU) {
            continue;
        }
        if (pending_space && len > 0U) {
            out[len++] = ' ';
        }
        pending_space = 0;
        out[len++] = (csv_safe && c == ',') ? '/' : (char)c;
    }
    out[len] = '\0';
    return len;
}

size_t
rr_collapse_label(const char* in, char* out, size_t out_sz) {
    return rr_collapse_label_impl(in, out, out_sz, 1);
}

size_t
rr_collapse_display_label(const char* in, char* out, size_t out_sz) {
    return rr_collapse_label_impl(in, out, out_sz, 0);
}

size_t
rr_utf8_prefix(const char* text, size_t len, size_t limit) {
    size_t cut = 0;
    while (cut < len) {
        const unsigned char c = (unsigned char)text[cut];
        size_t seq = 1U;
        if ((c & 0xE0U) == 0xC0U) {
            seq = 2U;
        } else if ((c & 0xF0U) == 0xE0U) {
            seq = 3U;
        } else if ((c & 0xF8U) == 0xF0U) {
            seq = 4U;
        }
        if (cut + seq > len) {
            seq = len - cut; /* truncated input: take what is there */
        }
        if (cut + seq > limit) {
            break;
        }
        cut += seq;
    }
    return cut;
}

/**
 * @brief Copy a talkgroup label into a form the group parser can read back.
 *
 * @param in     Source label.
 * @param out    Destination buffer.
 * @param out_sz Destination size in bytes, passed explicitly.
 * @return 1 when the label was shortened, 0 otherwise.
 */
static int
rr_sanitize_name(const char* in, char* out, size_t out_sz) {
    char scratch[256];
    const size_t len = rr_collapse_label(in, scratch, sizeof(scratch));

    const size_t limit = (out_sz - 1U < RR_NAME_MAX) ? out_sz - 1U : RR_NAME_MAX;
    size_t cut = rr_utf8_prefix(scratch, len, limit);
    while (cut > 0U && scratch[cut - 1U] == ' ') {
        cut--;
    }

    DSD_MEMCPY(out, scratch, cut);
    out[cut] = '\0';
    return (cut < len) ? 1 : 0;
}

/** One talkgroup's sort key; `order` keeps equal IDs in input order. */
typedef struct {
    uint32_t dec;
    size_t order;
} rr_tg_key;

/** @brief qsort comparator: ID ascending, then input order, so "first wins" is stable. */
static int
rr_tg_key_cmp(const void* lhs, const void* rhs) {
    const rr_tg_key* a = (const rr_tg_key*)lhs;
    const rr_tg_key* b = (const rr_tg_key*)rhs;
    if (a->dec != b->dec) {
        return (a->dec < b->dec) ? -1 : 1;
    }
    if (a->order != b->order) {
        return (a->order < b->order) ? -1 : 1;
    }
    return 0;
}

/**
 * @brief Pick the mode column for a talkgroup.
 *
 * Only the exact byte sequences "B" and "DE" mean anything to the parser, and
 * the comparison is case-sensitive. "DE" blocks tuning, audio, recording and
 * streaming for that ID, which is what an encrypted talkgroup should do; "A" is
 * not a recognised token, it simply means neither of those.
 *
 * @param talkgroup         Talkgroup.
 * @param partial_enc_as_de Treat enc == 1 as blocked.
 * @return "DE" or "A".
 */
static const char*
rr_group_mode(const dsd_rr_talkgroup* talkgroup, dsd_rr_encrypted_tg_policy policy) {
    if (talkgroup->enc >= 2 && policy != DSD_RR_TG_KEEP_ENABLED) {
        return "DE";
    }
    if (talkgroup->enc == 1 && policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        return "DE";
    }
    return "A";
}

/**
 * @brief Append one talkgroup row.
 *
 * No space follows a comma: the importer trims the mode column but hands
 * the name column through verbatim, so " Fire Dispatch" would keep its space in
 * the UI and in event history.
 *
 * @param text      Output buffer.
 * @param talkgroup Talkgroup.
 * @param mode      Mode column.
 * @param name      Sanitized name column.
 * @param category  Sanitized category column; omitted when empty.
 */
static void
rr_text_group_row(rr_text* text, const dsd_rr_talkgroup* talkgroup, const char* mode, const char* name,
                  const char* category) {
    char line[256];
    const int written =
        category[0]
            ? DSD_SNPRINTF(line, sizeof(line), "%lu,%s,%s,%s\n", (unsigned long)talkgroup->tg_dec, mode, name, category)
            : DSD_SNPRINTF(line, sizeof(line), "%lu,%s,%s\n", (unsigned long)talkgroup->tg_dec, mode, name);
    /* BSIZE is 999 and the importer reads with fgets, so a longer line would be
     * split into two malformed rows. The 49-byte name and category caps make this
     * unreachable; the check is here so it stays unreachable. */
    if (written <= 0 || (size_t)written >= sizeof(line)) {
        text->failed = RR_GENERATE_REFUSED;
        return;
    }
    rr_text_add_n(text, line, (size_t)written);
}

/** What a group-CSV pass did, so the warnings can be worded once at the end. */
typedef struct {
    size_t no_id;
    size_t over_max;
    size_t duplicates;
    size_t shortened;
    size_t emitted;
} rr_group_counts;

/**
 * @brief Emit one talkgroup row, choosing and sanitizing its name.
 *
 * The alpha tag is preferred, then the description; a talkgroup with neither -
 * or whose label sanitizes away to nothing - still gets a row, because a
 * nameless ID is more useful in the UI than a missing one.
 *
 * @param text              Output buffer.
 * @param talkgroup         Talkgroup.
 * @param partial_enc_as_de Treat enc == 1 as blocked.
 * @param counts            Running tallies.
 */
static void
rr_group_emit(rr_text* text, const dsd_rr_talkgroup* talkgroup, dsd_rr_encrypted_tg_policy policy,
              rr_group_counts* counts) {
    const char* label = (talkgroup->alpha_tag[0] != '\0')     ? talkgroup->alpha_tag
                        : (talkgroup->description[0] != '\0') ? talkgroup->description
                                                              : NULL;

    char name[RR_NAME_MAX + 1U] = {0};
    if (label != NULL) {
        counts->shortened += (size_t)rr_sanitize_name(label, name, sizeof(name));
    }
    if (name[0] == '\0') {
        (void)DSD_SNPRINTF(name, sizeof(name), "TG %lu", (unsigned long)talkgroup->tg_dec);
    }
    char category[RR_NAME_MAX + 1U] = {0};
    if (talkgroup->category[0]) {
        (void)rr_sanitize_name(talkgroup->category, category, sizeof(category));
    }
    rr_text_group_row(text, talkgroup, rr_group_mode(talkgroup, policy), name, category);
    counts->emitted++;
}

/**
 * @brief Emit the group-CSV preview warnings.
 *
 * @param protocol Protocol the IDs were checked against.
 * @param warnings Warning list, or NULL.
 * @param counts   Tallies from the emit pass.
 */
static void
rr_group_warn(dsd_rr_protocol protocol, dsd_rr_warning_list* warnings, const rr_group_counts* counts) {
    char msg[DSD_RR_WARNING_TEXT_MAX];
    if (counts->over_max > 0U) {
        const char* name = dsd_rr_protocol_short_name(protocol);
        (void)DSD_SNPRINTF(
            msg, sizeof(msg), "%zu talkgroup(s) were skipped because their IDs are larger than %s allows (%lu).",
            counts->over_max, (name != NULL) ? name : "this system", (unsigned long)dsd_rr_protocol_id_max(protocol));
        rr_warn(warnings, msg);
    }
    if (counts->no_id > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg),
                           "%zu talkgroup(s) were skipped because RadioReference lists no usable ID for them.",
                           counts->no_id);
        rr_warn(warnings, msg);
    }
    if (counts->duplicates > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu duplicate talkgroup ID(s) were dropped; the first one wins.",
                           counts->duplicates);
        rr_warn(warnings, msg);
    }
    if (counts->shortened > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu talkgroup name(s) were shortened to the 49-byte import limit.",
                           counts->shortened);
        rr_warn(warnings, msg);
    }
    if (counts->emitted > 0U) {
        (void)DSD_SNPRINTF(msg, sizeof(msg), "%zu talkgroup(s) written.", counts->emitted);
        rr_warn(warnings, msg);
    }
}

/**
 * @brief Collect the sort keys of the talkgroups that can be written.
 *
 * Runs before duplicate selection, so a row with no usable ID - or one the
 * protocol cannot carry - can never be the "first" of a duplicate pair and push
 * a real one out (dsd_rr_talkgroup_writable(), the rule a preview shares).
 *
 * @param protocol   Protocol the IDs are written for.
 * @param talkgroups Talkgroups.
 * @param count      Number of talkgroups.
 * @param keys       Receives the keys, sized for @p count.
 * @param counts     Running tallies; the skip counts are filled in.
 * @return The number of keys written.
 */
static size_t
rr_group_keys(dsd_rr_protocol protocol, const dsd_rr_talkgroup* talkgroups, size_t count, rr_tg_key* keys,
              rr_group_counts* counts) {
    size_t kept = 0;
    for (size_t i = 0; i < count; i++) {
        if (!dsd_rr_talkgroup_writable(&talkgroups[i], protocol)) {
            /* One rule, two warnings: no usable ID, or one above the ceiling. */
            if (talkgroups[i].tg_dec_valid) {
                counts->over_max++;
            } else {
                counts->no_id++;
            }
            continue;
        }
        keys[kept].dec = talkgroups[i].tg_dec;
        keys[kept].order = i;
        kept++;
    }
    return kept;
}

int
dsd_rr_generate_group_csv(dsd_rr_protocol protocol, const dsd_rr_talkgroup* talkgroups, size_t count,
                          int partial_enc_as_de, char** out, size_t* out_len, dsd_rr_warning_list* warnings) {
    return dsd_rr_generate_group_csv_with_policy(
        protocol, talkgroups, count, partial_enc_as_de ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL,
        out, out_len, warnings);
}

int
rr_generate_group_text(dsd_rr_protocol protocol, const dsd_rr_talkgroup* talkgroups, size_t count,
                       dsd_rr_encrypted_tg_policy policy, char** out, size_t* out_len, dsd_rr_warning_list* warnings) {
    if (out == NULL || out_len == NULL) {
        return RR_GENERATE_REFUSED;
    }
    *out = NULL;
    *out_len = 0;
    if (talkgroups == NULL || count == 0U || policy < DSD_RR_TG_KEEP_ENABLED
        || policy > DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        return RR_GENERATE_REFUSED;
    }

    rr_tg_key* keys = (rr_tg_key*)rr_calloc(count, sizeof(*keys));
    if (keys == NULL) {
        return RR_GENERATE_NO_MEMORY;
    }
    rr_group_counts counts = {0U, 0U, 0U, 0U, 0U};
    const size_t kept = rr_group_keys(protocol, talkgroups, count, keys, &counts);
    if (kept == 0U) {
        /* Nothing writable: no file, but the skip counts still say why. */
        free(keys);
        rr_group_warn(protocol, warnings, &counts);
        return RR_GENERATE_OK;
    }
    qsort(keys, kept, sizeof(*keys), rr_tg_key_cmp);

    rr_text text = {NULL, 0U, 0U, 0};
    rr_text_add(&text, RR_GROUP_HEADER);

    for (size_t i = 0; i < kept; i++) {
        if (i > 0U && keys[i].dec == keys[i - 1U].dec) {
            counts.duplicates++;
            continue;
        }
        rr_group_emit(&text, &talkgroups[keys[i].order], policy, &counts);
    }
    free(keys);

    if (text.failed) {
        rr_text_free(&text);
        return text.failed;
    }
    rr_group_warn(protocol, warnings, &counts);

    *out = text.data;
    *out_len = text.len;
    return RR_GENERATE_OK;
}

int
dsd_rr_generate_group_csv_with_policy(dsd_rr_protocol protocol, const dsd_rr_talkgroup* talkgroups, size_t count,
                                      dsd_rr_encrypted_tg_policy policy, char** out, size_t* out_len,
                                      dsd_rr_warning_list* warnings) {
    return rr_generate_group_text(protocol, talkgroups, count, policy, out, out_len, warnings) == RR_GENERATE_OK ? 0
                                                                                                                 : -1;
}
