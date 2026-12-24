// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The [input] of the config a session loaded, which a session running an I/Q replay saves in place of its own input
 * (issue #743): a replay has no INI form, and a save that wrote it as a file input left a config the next start
 * refuses. See <dsd-neo/runtime/config.h> for who sets, replaces and drops it.
 */

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

/* The [input] block of dsdneoUserConfig, has_input through input_warn_db_is_set. */
#define RETAINED_INPUT_BEGIN offsetof(dsdneoUserConfig, has_input)
#define RETAINED_INPUT_END                                                                                             \
    (offsetof(dsdneoUserConfig, input_warn_db_is_set) + sizeof(((dsdneoUserConfig*)0)->input_warn_db_is_set))

typedef struct {
    /* Which retain the copy came from, unique for the process, so a snapshot that holds it copies nothing again; a
       per-state count would repeat in the next session's state, which may land at the freed one's address. */
    uint64_t revision;
    unsigned char input[RETAINED_INPUT_END - RETAINED_INPUT_BEGIN];
} retained_input;

static dsd_atomic_u64 g_retained_input_revision = {0U};

static retained_input*
retained_input_of(const dsd_state* state) {
    return (retained_input*)dsd_state_ext_get(state, DSD_STATE_EXT_RUNTIME_CONFIG_INPUT);
}

/* The state's copy, allocated empty when it has none; NULL when that allocation fails. */
static retained_input*
retained_input_slot(dsd_state* state) {
    retained_input* kept = retained_input_of(state);
    if (kept != NULL) {
        return kept;
    }
    kept = (retained_input*)malloc(sizeof *kept);
    if (kept != NULL) {
        DSD_MEMSET(kept, 0, sizeof *kept);
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_RUNTIME_CONFIG_INPUT, kept, free);
    }
    return kept;
}

/* A marker's key name, read within its field: a C caller's field may not end inside it, still a refusal. */
static const char*
if_key_text(const char* field, size_t size) {
    return memchr(field, '\0', size) != NULL ? field : "if_*";
}

const char*
dsd_user_config_if_keys_refused_key(const dsdneoUserConfig* cfg) {
    /* A config with no [input] names no IF key, whatever a load left in it. */
    if (cfg == NULL || !cfg->has_input) {
        return NULL;
    }
    if (cfg->if_key_refused[0] != '\0') {
        return if_key_text(cfg->if_key_refused, sizeof cfg->if_key_refused);
    }
    if (cfg->input_source == DSDCFG_INPUT_IFAUDIO) {
        return NULL;
    }
    if (cfg->if_key_named[0] != '\0') {
        return if_key_text(cfg->if_key_named, sizeof cfg->if_key_named);
    }

    static const struct {
        size_t flag_offset;
        const char* key;
    } k_if_keys[] = {
        {offsetof(dsdneoUserConfig, if_device_is_set), "if_device"},
        {offsetof(dsdneoUserConfig, if_freq_is_set), "if_freq"},
        {offsetof(dsdneoUserConfig, if_hz_is_set), "if_hz"},
        {offsetof(dsdneoUserConfig, if_spectrum_is_set), "if_spectrum"},
        {offsetof(dsdneoUserConfig, if_channel_is_set), "if_channel"},
    };

    for (size_t i = 0; i < sizeof k_if_keys / sizeof k_if_keys[0]; i++) {
        int flag = 0;
        DSD_MEMCPY(&flag, (const unsigned char*)cfg + k_if_keys[i].flag_offset, sizeof flag);
        if (flag != 0) {
            return k_if_keys[i].key;
        }
    }
    return NULL;
}

void
dsd_user_config_drop_if_keys(dsdneoUserConfig* cfg) {
    if (cfg == NULL) {
        return;
    }
    DSD_MEMSET(cfg->if_device, 0, sizeof cfg->if_device);
    DSD_MEMSET(cfg->if_freq, 0, sizeof cfg->if_freq);
    dsd_real_if_settings_default(&cfg->if_settings);
    cfg->if_device_is_set = 0;
    cfg->if_freq_is_set = 0;
    cfg->if_hz_is_set = 0;
    cfg->if_spectrum_is_set = 0;
    cfg->if_channel_is_set = 0;
    /* The key an API-built config named goes with them; a loaded section's refusal (if_key_refused) stays. */
    DSD_MEMSET(cfg->if_key_named, 0, sizeof cfg->if_key_named);
}

const char*
dsd_user_config_if_settings_refused_key(const dsdneoUserConfig* cfg) {
    if (cfg == NULL || !cfg->has_input) {
        return NULL;
    }
    if (cfg->if_channel_is_set && cfg->if_settings.lane != DSD_REAL_IF_SETTINGS_LANE_MIX
        && cfg->if_settings.lane != DSD_REAL_IF_SETTINGS_LANE_LEFT
        && cfg->if_settings.lane != DSD_REAL_IF_SETTINGS_LANE_RIGHT) {
        return "if_channel";
    }
    if (cfg->if_spectrum_is_set && cfg->if_settings.inverted > 1U) {
        return "if_spectrum";
    }
    /* No IF centre is 0 Hz: the loader refuses that value, so one flagged would be saved as a key that never loads. */
    if (cfg->if_hz_is_set && cfg->if_settings.if_hz == 0U) {
        return "if_hz";
    }
    return NULL;
}

/* A raw I/Q stream [input] whose keys build no spec, or whose rate is past the stream ceiling (DSD_IQ_NET_MAX_RATE_HZ),
   which --validate-config and the start refuse: the replay's command line overrode it at the start, but a save would
   write it. 1 with the reason in @p why (@p why_size bytes), 0 when it starts. */
static int
iq_stream_input_unstartable(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    char spec[DSD_IQ_NET_SPEC_TEXT_MAX];
    dsd_iq_net_spec parsed;
    if (dsd_user_config_iq_stream_input_spec(cfg, spec, sizeof spec, why, why_size) != 0
        || dsd_iq_net_spec_parse(spec, &parsed, why, why_size) != 0) {
        return 1;
    }
    if (parsed.rate_hz <= DSD_IQ_NET_MAX_RATE_HZ) {
        return 0;
    }
    DSD_SNPRINTF(why, why_size, "the stream's rate (%u Hz) is above %u Hz", (unsigned)parsed.rate_hz,
                 (unsigned)DSD_IQ_NET_MAX_RATE_HZ);
    return 1;
}

/* An IF audio [input] whose keys build no spec, or whose if_hz the sound card's 48 kHz cannot convert (the start
   refuses it, dsd_real_if_check()). 1 with the reason in @p why, 0 when it starts. */
static int
if_audio_input_unstartable(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    char spec[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    if (dsd_user_config_if_audio_input_spec(cfg, spec, sizeof spec, why, why_size) != 0) {
        return 1;
    }
    const uint32_t if_hz = cfg->if_hz_is_set ? cfg->if_settings.if_hz : DSD_REAL_IF_SETTINGS_DEFAULT_HZ;
    const dsd_real_if_status status = dsd_real_if_check(DSD_IF_AUDIO_RATE_HZ, if_hz);
    if (status == DSD_REAL_IF_OK) {
        return 0;
    }
    DSD_SNPRINTF(why, why_size, "an IF of %u Hz at 48 kHz cannot be converted: %s", (unsigned)if_hz,
                 dsd_real_if_status_text(status));
    return 1;
}

/* An [input] no config can start, its reason in @p why: a file input whose file_path is an input spec (an I/Q replay).
   A config saved by the bug this copy fixes has one; retaining it would write it back. So is a raw I/Q stream or an IF
   audio input whose keys build no spec (issues #743, #947), which a replay's command line overrode at the start: a save
   would write the config its next start refuses; an IF audio input whose if_hz the sound card's 48 kHz cannot convert;
   and any [input] whose flagged IF lane or orientation no INI text gives (dsd_user_config_if_settings_refused_key()),
   which a save would write as another, or that names an IF key without source = "ifaudio". */
static int
input_unstartable(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    if (!cfg->has_input) {
        return 0;
    }
    /* Nor is an [input] holding a value a snapshot could not hold whole (issue #1027 B27): a save of the replay could not
       write it, so it is never retained (the radio row that would return to the replay refuses it first). */
    if (cfg->input_unholdable != 0U) {
        const char* unholdable = dsd_user_config_unholdable_key(cfg);
        DSD_SNPRINTF(why, why_size, "%s is longer than a config can hold",
                     unholdable != NULL ? unholdable : "an [input] value");
        return 1;
    }
    /* Nor is an Airspy [input] whose settings other than the serial the rules refuse (a C caller's raw gain or rate,
       review round 3): a refused serial alone is a refusal the save writes; these it cannot write. */
    if (cfg->input_source == DSDCFG_INPUT_AIRSPY && !dsd_airspy_config_settings_valid(&cfg->airspy)) {
        const char* refused = dsd_airspy_config_refused_key_name(dsd_airspy_config_refused_keys(&cfg->airspy) & ~1U);
        DSD_SNPRINTF(why, why_size, "%s is not a value a config can hold",
                     refused != NULL ? refused : "an Airspy setting");
        return 1;
    }
    const char* key = dsd_user_config_if_settings_refused_key(cfg);
    if (key != NULL) {
        DSD_SNPRINTF(why, why_size, "%s is not a value a config can hold", key);
        return 1;
    }
    key = dsd_user_config_if_keys_refused_key(cfg);
    if (key != NULL) {
        DSD_SNPRINTF(why, why_size, "%s needs source = \"ifaudio\"", key);
        return 1;
    }
    switch (cfg->input_source) {
        case DSDCFG_INPUT_FILE: {
            const char* refusal = dsd_user_config_file_path_refusal(cfg->file_path);
            if (refusal == NULL) {
                return 0;
            }
            DSD_SNPRINTF(why, why_size, "%s", refusal);
            return 1;
        }
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: return iq_stream_input_unstartable(cfg, why, why_size);
        case DSDCFG_INPUT_IFAUDIO: return if_audio_input_unstartable(cfg, why, why_size);
        default: return 0;
    }
}

static int
input_is_unstartable(const dsdneoUserConfig* cfg) {
    char why[DSD_USER_CONFIG_INPUT_REASON_MAX];
    return input_unstartable(cfg, why, sizeof why);
}

const char*
dsd_user_config_input_unstartable_reason(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    char text[DSD_USER_CONFIG_INPUT_REASON_MAX];
    if (cfg == NULL || !input_unstartable(cfg, text, sizeof text)) {
        return NULL;
    }
    if (why == NULL || why_size == 0U) {
        return "[input] cannot start";
    }
    DSD_SNPRINTF(why, why_size, "%s", text);
    return why;
}

/* The device selectors refused at the load that @p cfg's [input] opens with, one bit each, in an [input] that opens a
   device (dsd_user_config_input_sets_device(): an RTL-SDR source only with rtl_freq; one that opens none leaves its
   refused selector dormant): bit 0 an RTL-SDR source's refused or malformed rtl_serial, bit 1 an Airspy source's
   airspy_serial refused at the load (airspy_invalid). */
static uint32_t
input_refused_markers(const dsdneoUserConfig* cfg) {
    if (!dsd_user_config_input_sets_device(cfg)) {
        return 0U;
    }
    if (cfg->input_source == DSDCFG_INPUT_RTL) {
        const int refused = cfg->rtl_serial_invalid || memchr(cfg->rtl_serial, '\0', sizeof cfg->rtl_serial) == NULL
                            || (cfg->rtl_serial[0] != '\0' && !dsd_rtl_serial_is_valid(cfg->rtl_serial));
        return refused ? 1U : 0U;
    }
    if (cfg->input_source == DSDCFG_INPUT_AIRSPY && cfg->airspy_invalid) {
        return 2U;
    }
    return 0U;
}

const char*
dsd_user_config_merged_selector_refused(const dsdneoUserConfig* before, const dsdneoUserConfig* merged) {
    if (merged == NULL) {
        return NULL;
    }
    /* An Airspy [input] whose settings the writer cannot write (dsd_airspy_config_render() omits them all) is refused
       whatever it held before and whatever marker it carries: the first key that does not validate. */
    if (dsd_user_config_input_sets_device(merged) && merged->input_source == DSDCFG_INPUT_AIRSPY) {
        const char* key = dsd_airspy_config_refused_key(&merged->airspy);
        if (key != NULL) {
            return key;
        }
    }
    /* A selector refused at the load stays through a patch; one the merge newly makes the one it opens is refused. */
    const uint32_t held = before != NULL ? input_refused_markers(before) : 0U;
    const uint32_t added = input_refused_markers(merged) & ~held;
    if (added == 0U) {
        return NULL;
    }
    return (added & 1U) ? "rtl_serial" : "airspy_serial";
}

int
dsd_user_config_retain_input(dsd_state* state, const dsdneoUserConfig* cfg) {
    if (state == NULL) {
        return -1;
    }
    if (cfg == NULL || !cfg->has_input) {
        dsd_user_config_forget_retained_input(state);
        return 0;
    }
    if (input_is_unstartable(cfg)) {
        return 0;
    }
    retained_input* kept = retained_input_slot(state);
    if (kept == NULL) {
        return -1;
    }
    DSD_MEMCPY(kept->input, (const unsigned char*)cfg + RETAINED_INPUT_BEGIN, sizeof kept->input);
    kept->revision = dsd_atomic_u64_fetch_add_relaxed(&g_retained_input_revision, 1U) + 1U;
    return 0;
}

int
dsd_user_config_retain_input_checked(dsd_state* state, const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    if (why != NULL && why_size > 0U) {
        why[0] = '\0';
    }
    if (cfg != NULL && dsd_user_config_input_unstartable_reason(cfg, why, why_size) != NULL) {
        return DSD_RETAIN_INPUT_NOT_STARTABLE;
    }
    return dsd_user_config_retain_input(state, cfg) == 0 ? DSD_RETAIN_INPUT_KEPT : DSD_RETAIN_INPUT_NOMEM;
}

/* One [input] key of the merge: its field, and the field of its `_is_set` flag (0 for none: has_input, at offset 0, is
   no key's flag). A flagged key counts as set when its flag is; any other when it differs from the default. */
typedef struct {
    size_t offset;
    size_t size;
    size_t flag_offset;
} input_key;

#define INPUT_KEY(field) {offsetof(dsdneoUserConfig, field), sizeof(((dsdneoUserConfig*)0)->field), 0U}
#define INPUT_FLAGGED_KEY(field, flag)                                                                                 \
    {offsetof(dsdneoUserConfig, field), sizeof(((dsdneoUserConfig*)0)->field), offsetof(dsdneoUserConfig, flag)}

/* Every [input] field but has_input, the flags (merged with their keys), rtl_auto_ppm (merge_input_keys()), the RTL-SDR
   selector and airspy with its serial's refusal (each merged whole, below) and input_unholdable (a patch's marks make the merge unstartable, below). */
static const input_key k_input_keys[] = {
    INPUT_KEY(input_source),
    INPUT_KEY(pulse_input),
    INPUT_KEY(rtl_freq),
    INPUT_FLAGGED_KEY(rtl_gain, rtl_gain_is_set),
    INPUT_FLAGGED_KEY(rtl_ppm, rtl_ppm_is_set),
    INPUT_KEY(rtl_bw_khz),
    INPUT_FLAGGED_KEY(rtl_sql, rtl_sql_is_set),
    INPUT_FLAGGED_KEY(rtl_sql_mode, rtl_sql_is_set),
    INPUT_FLAGGED_KEY(rtl_sql_margin_db, rtl_sql_is_set),
    /* The note that rtl_sql was rounded (issue #899 B15) goes with rtl_sql: a merged whole dB clears it. */
    INPUT_FLAGGED_KEY(rtl_sql_rounded, rtl_sql_is_set),
    INPUT_FLAGGED_KEY(rtl_sql_unrounded_db, rtl_sql_is_set),
    /* So does the note that the analog default was in force: a patch naming a squelch key clears it. */
    INPUT_FLAGGED_KEY(rtl_sql_analog_default, rtl_sql_is_set),
    INPUT_KEY(rtl_volume),
    INPUT_KEY(rtltcp_host),
    INPUT_KEY(rtltcp_port),
    INPUT_KEY(soapy_args),
    INPUT_KEY(soapy_profile),
    INPUT_KEY(soapy_stream_format),
    INPUT_KEY(soapy_antenna),
    INPUT_KEY(soapy_clock),
    INPUT_KEY(soapy_settings),
    INPUT_KEY(soapy_gains),
    INPUT_FLAGGED_KEY(soapy_bandwidth_hz, soapy_bandwidth_hz_is_set),
    INPUT_KEY(digital_resample),
    INPUT_KEY(file_path),
    INPUT_KEY(file_sample_rate),
    INPUT_KEY(tcp_host),
    INPUT_KEY(tcp_port),
    INPUT_KEY(udp_addr),
    INPUT_KEY(udp_port),
    INPUT_KEY(iq_host),
    INPUT_KEY(iq_port),
    INPUT_KEY(iq_rate),
    INPUT_KEY(iq_format),
    INPUT_KEY(iq_freq),
    INPUT_FLAGGED_KEY(input_warn_db, input_warn_db_is_set),
};

/* The IF audio input's keys and the IF settings (issue #947), by their flags, merged from a patch that names
   source = "ifaudio" only: a patch naming a default value (the default input, an unknown FREQ, 12000, upright, mix)
   applies it. */
static const input_key k_if_input_keys[] = {
    INPUT_FLAGGED_KEY(if_device, if_device_is_set),         INPUT_FLAGGED_KEY(if_freq, if_freq_is_set),
    INPUT_FLAGGED_KEY(if_settings.if_hz, if_hz_is_set),     INPUT_FLAGGED_KEY(if_settings.inverted, if_spectrum_is_set),
    INPUT_FLAGGED_KEY(if_settings.lane, if_channel_is_set),
};

static int
input_key_is_set(const input_key* key, const unsigned char* patch, const unsigned char* defaults) {
    if (key->flag_offset != 0U) {
        int flag = 0;
        DSD_MEMCPY(&flag, patch + key->flag_offset, sizeof flag);
        return flag != 0;
    }
    return memcmp(patch + key->offset, defaults + key->offset, key->size) != 0;
}

/* Field by field: the struct has padding after the serial. */
static int
airspy_config_differs(const dsd_airspy_config* a, const dsd_airspy_config* b) {
    return memcmp(a->serial, b->serial, sizeof a->serial) != 0 || a->sample_rate != b->sample_rate
           || a->gain_mode != b->gain_mode || a->sensitivity_gain != b->sensitivity_gain
           || a->linearity_gain != b->linearity_gain || a->lna_gain != b->lna_gain || a->mixer_gain != b->mixer_gain
           || a->vga_gain != b->vga_gain || a->lna_agc != b->lna_agc || a->mixer_agc != b->mixer_agc
           || a->bias_tee != b->bias_tee;
}

/* The Airspy keys travel as one struct: set when it differs from both the defaults and an all-zero one (a payload
   built from zero rather than from dsd_user_config_init()). */
static int
airspy_keys_are_set(const dsdneoUserConfig* patch, const dsdneoUserConfig* defaults) {
    static const dsd_airspy_config k_zero_airspy = {0};
    return airspy_config_differs(&patch->airspy, &defaults->airspy)
           && airspy_config_differs(&patch->airspy, &k_zero_airspy);
}

/* The RTL-SDR a patch names is one choice, rtl_serial over rtl_device, by the keys it names (index 0 and an empty serial
   are the defaults): a serial when it names rtl_serial (an empty one selects by index, a refused one stays refused),
   else the index when it names rtl_device, which drops the serial the retained [input] held. A patch naming neither
   (tuning alone) keeps the retained choice. The index a patch does not name is kept, for a serial selection to fall
   back on once cleared. A key counts as named when its value is not the default, as every other [input] key does, so a
   config a C caller filled in (dsd_app_command_apply_config()) names its index without the loader's flags; the flags
   say a default value was named (`rtl_device = 0`, `rtl_serial = ""`). */
static void
merge_rtl_selector(dsdneoUserConfig* merged, const dsdneoUserConfig* patch, const dsdneoUserConfig* defaults) {
    const int names_device = patch->rtl_device_is_set || patch->rtl_device != defaults->rtl_device;
    const int names_serial = patch->rtl_serial_is_set || patch->rtl_serial[0] != '\0' || patch->rtl_serial_invalid;
    if (!names_serial && !names_device) {
        return;
    }
    if (names_device) {
        merged->rtl_device = patch->rtl_device;
        merged->rtl_device_is_set = 1;
    }
    if (names_serial) {
        DSD_MEMCPY(merged->rtl_serial, patch->rtl_serial, sizeof merged->rtl_serial);
        merged->rtl_serial_invalid = patch->rtl_serial_invalid;
    } else {
        DSD_MEMSET(merged->rtl_serial, 0, sizeof merged->rtl_serial);
        merged->rtl_serial_invalid = 0;
    }
    merged->rtl_serial_is_set = 1;
}

/* The Airspy keys travel as one struct (airspy_keys_are_set()). The serial's refusal (airspy_invalid) goes with the
   serial (issue #1027 B25): a patch that names the serial (airspy_serial_is_set, a refusal, or a C caller's serial other
   than the default) takes its serial and its refusal, so a valid serial clears the retained refusal and an empty one
   selects the first Airspy; a patch naming other Airspy keys alone keeps the retained refusal. */
static void
merge_airspy(dsdneoUserConfig* merged, const dsdneoUserConfig* patch, const dsdneoUserConfig* defaults) {
    const int names_serial = patch->airspy_serial_is_set || patch->airspy_invalid
                             || memcmp(patch->airspy.serial, defaults->airspy.serial, sizeof patch->airspy.serial) != 0;
    if (airspy_keys_are_set(patch, defaults)) {
        merged->airspy = patch->airspy;
    }
    if (names_serial) {
        DSD_MEMCPY(merged->airspy.serial, patch->airspy.serial, sizeof merged->airspy.serial);
        /* A C caller's serial the rules refuse, without its refusal flag, refuses the selection too: it never clears a
           refusal held (review round 2). */
        merged->airspy_invalid = patch->airspy_invalid || !dsd_airspy_config_serial_valid(&merged->airspy);
        merged->airspy_serial_is_set = 1;
    }
}

/* @p merged takes each of the @p count @p keys @p patch sets. */
static void
merge_key_table(dsdneoUserConfig* merged, const dsdneoUserConfig* patch, const dsdneoUserConfig* defaults,
                const input_key* keys, size_t count) {
    unsigned char* to = (unsigned char*)merged;
    const unsigned char* from = (const unsigned char*)patch;
    for (size_t i = 0; i < count; i++) {
        const input_key* key = &keys[i];
        if (!input_key_is_set(key, from, (const unsigned char*)defaults)) {
            continue;
        }
        DSD_MEMCPY(to + key->offset, from + key->offset, key->size);
        if (key->flag_offset != 0U) {
            DSD_MEMCPY(to + key->flag_offset, from + key->flag_offset, sizeof(int));
        }
    }
}

/* @p merged (holding the retained [input]) takes every key @p patch sets, the IF keys only from an IF audio patch. */
static void
merge_input_keys(dsdneoUserConfig* merged, const dsdneoUserConfig* patch, const dsdneoUserConfig* defaults) {
    /* A retained [input] never holds a value a snapshot could not hold whole (issue #1027): a patch carrying one makes
       the merge an [input] no config can start (input_is_unstartable()), and the copy held stays. */
    merged->input_unholdable |= patch->input_unholdable;
    merge_key_table(merged, patch, defaults, k_input_keys, sizeof k_input_keys / sizeof k_input_keys[0]);
    /* auto_ppm comes from a patch that names an RTL-SDR or rtl_tcp source only, as the running session takes it (issue
       #1072). */
    if (dsd_user_config_auto_ppm_is_set(patch)
        && (patch->input_source == DSDCFG_INPUT_RTL || patch->input_source == DSDCFG_INPUT_RTLTCP)) {
        merged->rtl_auto_ppm = patch->rtl_auto_ppm;
        merged->rtl_auto_ppm_is_set = 1;
    }
    if (patch->input_source == DSDCFG_INPUT_IFAUDIO) {
        merge_key_table(merged, patch, defaults, k_if_input_keys, sizeof k_if_input_keys / sizeof k_if_input_keys[0]);
    }
    merge_rtl_selector(merged, patch, defaults);
    merge_airspy(merged, patch, defaults);
    merged->has_input = 1;
    if (merged->input_source != DSDCFG_INPUT_IFAUDIO) {
        /* The IF keys belong to an IF audio [input] (issue #947): a patch to another source drops them. */
        dsd_user_config_drop_if_keys(merged);
    }
}

int
dsd_user_config_retained_input_patched(const dsd_state* state, const dsdneoUserConfig* patch, dsdneoUserConfig* out) {
    if (state == NULL || patch == NULL || out == NULL || !patch->has_input || retained_input_of(state) == NULL) {
        return 0;
    }
    /* The defaults a patch is built on. */
    dsdneoUserConfig* defaults = (dsdneoUserConfig*)malloc(sizeof *defaults);
    if (defaults == NULL) {
        return -1;
    }
    dsd_user_config_init(defaults);
    DSD_MEMSET(out, 0, sizeof *out);
    (void)dsd_user_config_retained_input(state, out);
    merge_input_keys(out, patch, defaults);
    free(defaults);
    return 1;
}

int
dsd_user_config_merge_retained_input(dsd_state* state, const dsdneoUserConfig* patch) {
    if (state == NULL) {
        return -1;
    }
    if (patch == NULL || !patch->has_input) {
        return 0;
    }
    if (retained_input_of(state) == NULL) {
        return dsd_user_config_retain_input(state, patch);
    }
    dsdneoUserConfig* merged = (dsdneoUserConfig*)malloc(sizeof *merged);
    if (merged == NULL) {
        return -1;
    }
    int rc = dsd_user_config_retained_input_patched(state, patch, merged);
    if (rc == 1) {
        rc = dsd_user_config_retain_input(state, merged);
    }
    DSD_SECURE_ZERO(merged, sizeof *merged);
    free(merged);
    return rc;
}

int
dsd_user_config_merge_retained_input_checked(dsd_state* state, const dsdneoUserConfig* patch, char* why,
                                             size_t why_size) {
    if (why != NULL && why_size > 0U) {
        why[0] = '\0';
    }
    if (state == NULL) {
        return DSD_RETAIN_INPUT_NOMEM;
    }
    if (patch == NULL || !patch->has_input) {
        return DSD_RETAIN_INPUT_KEPT;
    }
    if (retained_input_of(state) == NULL) {
        /* The first [input] kept: none was held before it, so any refused selector it opens with is new. */
        const char* key = dsd_user_config_merged_selector_refused(NULL, patch);
        if (key != NULL) {
            if (why != NULL && why_size > 0U) {
                DSD_SNPRINTF(why, why_size, "%s was refused, and the [input] would open with it", key);
            }
            return DSD_RETAIN_INPUT_NOT_STARTABLE;
        }
        return dsd_user_config_retain_input_checked(state, patch, why, why_size);
    }
    dsdneoUserConfig* pair = (dsdneoUserConfig*)calloc(2, sizeof *pair);
    if (pair == NULL) {
        return DSD_RETAIN_INPUT_NOMEM;
    }
    dsdneoUserConfig* before = &pair[0];
    dsdneoUserConfig* merged = &pair[1];
    int rc = DSD_RETAIN_INPUT_NOMEM;
    (void)dsd_user_config_retained_input(state, before);
    before->has_input = 1;
    if (dsd_user_config_retained_input_patched(state, patch, merged) == 1) {
        const char* key = dsd_user_config_merged_selector_refused(before, merged);
        if (key != NULL) {
            if (why != NULL && why_size > 0U) {
                DSD_SNPRINTF(why, why_size, "%s was refused, and the merge would make the [input] open with it", key);
            }
            rc = DSD_RETAIN_INPUT_NOT_STARTABLE;
        } else {
            rc = dsd_user_config_retain_input_checked(state, merged, why, why_size);
        }
    }
    DSD_SECURE_ZERO(pair, 2U * sizeof *pair);
    free(pair);
    return rc;
}

void
dsd_user_config_forget_retained_input(dsd_state* state) {
    if (retained_input_of(state) != NULL) {
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_RUNTIME_CONFIG_INPUT, NULL, NULL);
    }
}

int
dsd_user_config_retained_input(const dsd_state* state, dsdneoUserConfig* cfg) {
    const retained_input* kept =
        (const retained_input*)dsd_state_ext_get_const(state, DSD_STATE_EXT_RUNTIME_CONFIG_INPUT);
    if (kept == NULL || cfg == NULL) {
        return 0;
    }
    DSD_MEMCPY((unsigned char*)cfg + RETAINED_INPUT_BEGIN, kept->input, sizeof kept->input);
    return 1;
}

int
dsd_user_config_copy_retained_input(dsd_state* dst, const dsd_state* src) {
    if (dst == NULL || dst == src) {
        return 0;
    }
    if (src == NULL) {
        dsd_user_config_forget_retained_input(dst);
        dst->config_snapshot_unsavable = 0;
        return 0;
    }
    const retained_input* from = retained_input_of(src);
    /* A snapshot copied from one that lost its copy is as unsavable as its source (review round 3): the flag goes
       with every copy, the decoder's state never holding it. */
    if (from == NULL) {
        dsd_user_config_forget_retained_input(dst);
        dst->config_snapshot_unsavable = src->config_snapshot_unsavable;
        return 0;
    }
    const retained_input* held = retained_input_of(dst);
    if (held != NULL && held->revision == from->revision) {
        dst->config_snapshot_unsavable = src->config_snapshot_unsavable;
        return 0;
    }
    retained_input* to = retained_input_slot(dst);
    if (to == NULL) {
        /* Without the copy a save of @p dst would write no [input], or an earlier one (issue #1027): refused. */
        dst->config_snapshot_unsavable = 1;
        return -1;
    }
    DSD_MEMCPY(to, from, sizeof *to);
    dst->config_snapshot_unsavable = src->config_snapshot_unsavable;
    return 0;
}

/* The hold starting or lifting, said in the log (a frontend adds its own notice). */
static void
composition_log_change(const dsd_state* state, int change, const char* why) {
    if (change == DSD_CONFIG_COMPOSITION_CHANGE_HELD) {
        LOG_WARN(
            "Config: the [input] this replay saves (a receiver's IF audio input) cannot carry the session's analog "
            "monitor: %s. The replay runs on; the exit autosave is held and a save is refused until the width, "
            "the mode or the DSP bandwidth fits it.\n",
            why);
    } else if (change == DSD_CONFIG_COMPOSITION_CHANGE_LEFT) {
        LOG_INFO("Config: the session left the replay; the exit autosave is no longer held for its saved [input].\n");
    } else if (state->config_autosave_enabled && dsd_config_load_guard_held()) {
        /* Lifted by whatever made the saved config whole again (a width that fits, a mode with no analog monitor, an
           [input] that replaced the IF one): the words claim none of them. */
        LOG_INFO("Config: the config this replay saves can be written again; a save works again, but the exit autosave "
                 "stays held: a config load did not apply.\n");
    } else {
        LOG_INFO("Config: the config this replay saves can be written again; the exit autosave is no longer held.\n");
    }
}

int
dsd_config_composition_judge(const dsd_opts* opts, dsd_state* state, char* why, size_t why_size) {
    char text[256];
    text[0] = '\0';
    if (why != NULL && why_size > 0U) {
        why[0] = '\0';
    }
    if (opts == NULL || state == NULL) {
        return DSD_CONFIG_COMPOSITION_CHANGE_NONE;
    }
    const int was_held = state->config_composition == DSD_CONFIG_COMPOSITION_HELD;
    int refused = 0;
    if (dsd_opts_input_saves_loaded_input(opts)) {
        dsdneoUserConfig* saves = (dsdneoUserConfig*)calloc(1, sizeof *saves);
        if (saves == NULL) {
            /* Unjudged, never the verdict before it: the next drain judges again, and so does the exit autosave. */
            state->config_composition = DSD_CONFIG_COMPOSITION_UNJUDGED;
            return -1;
        }
        dsd_snapshot_opts_to_user_config(opts, state, saves);
        refused = dsd_user_config_if_monitor_refused(saves, text, sizeof text) ? 1 : 0;
        DSD_SECURE_ZERO(saves, sizeof *saves);
        free(saves);
    }
    state->config_composition = refused ? DSD_CONFIG_COMPOSITION_HELD : DSD_CONFIG_COMPOSITION_SAVES;
    /* Why it holds, whenever it holds: a refusal as it was, or one width's in place of another's. */
    if (refused && why != NULL && why_size > 0U) {
        DSD_SNPRINTF(why, why_size, "%s", text);
    }
    if (refused == was_held) {
        return DSD_CONFIG_COMPOSITION_CHANGE_NONE;
    }
    const int change = refused                                   ? DSD_CONFIG_COMPOSITION_CHANGE_HELD
                       : dsd_opts_input_saves_loaded_input(opts) ? DSD_CONFIG_COMPOSITION_CHANGE_LIFTED
                                                                 : DSD_CONFIG_COMPOSITION_CHANGE_LEFT;
    composition_log_change(state, change, text);
    return change;
}

void
dsd_config_composition_judge_start(const dsd_opts* opts, dsd_state* state) {
    if (state == NULL) {
        return;
    }
    /* Every run judges its own start: a verdict or a notice an earlier run on this state left (an embedder runs the
       engine again with no bootstrap between) is not this run's. */
    state->config_composition = DSD_CONFIG_COMPOSITION_UNJUDGED;
    state->config_composition_unshown = 0;
    if (dsd_config_composition_judge(opts, state, NULL, 0U) == DSD_CONFIG_COMPOSITION_CHANGE_HELD) {
        state->config_composition_unshown = 1;
    }
}
