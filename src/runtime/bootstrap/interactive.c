// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/spec_fields.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "answer_line.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

#ifndef DSD_RUNTIME_HAS_TERMINAL_UI
#define DSD_RUNTIME_HAS_TERMINAL_UI 1
#endif

static int
path_is_regular_file(const char* path) {
    dsd_stat_t st;
    if (!path || path[0] == '\0') {
        return 0;
    }
    if (dsd_stat_path(path, &st) != 0) {
        return 0;
    }
    return dsd_stat_is_regular(&st);
}

static void
trim_newline(char* s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

/* dsd_bootstrap_on_first_question() */
static dsd_bootstrap_first_question g_first_question;
static int g_awaits_answer; /* the hook's @c before was called, and nobody has typed since */

void
dsd_bootstrap_on_first_question(const dsd_bootstrap_first_question* hook) {
    static const dsd_bootstrap_first_question k_none = {NULL, NULL, NULL};
    g_first_question = hook != NULL ? *hook : k_none;
    g_awaits_answer = 0;
}

static void
first_question_comes(void) {
    if (g_first_question.before != NULL) {
        g_first_question.before(g_first_question.user);
        g_awaits_answer = 1;
    }
}

/* One answer: the line read into @p buf (at most @p size - 1 bytes, its newline dropped), NULL at end of input. Whatever
   is left of a line longer than @p buf is read and dropped, so the next question never takes the rest of this answer
   as its own (a pasted line of 1023 X's then `1` was refused, then read again as index 1). */
static char*
read_answer_line(char* buf, int size) {
    if (!fgets(buf, size, stdin)) {
        return NULL;
    }
    int consumed_newline = strchr(buf, '\n') != NULL;
    if (!consumed_newline) {
        int ch = 0;
        while ((ch = getchar()) != EOF && ch != '\n') {}
        consumed_newline = ch == '\n';
    }
    dsd_bootstrap_answer_done(consumed_newline);
    if (g_awaits_answer) {
        g_awaits_answer = 0;
        g_first_question.answered(g_first_question.user);
    }
    trim_newline(buf);
    return buf;
}

char*
dsd_bootstrap_ask_line(const char* question, char* buf, int size) {
    DSD_FPRINTF(stderr, "%s", question);
    return read_answer_line(buf, size);
}

static int
prompt_yes_no(const char* q, int def_yes) {
    char buf[32];
    DSD_FPRINTF(stderr, "%s [%c/%c]: ", q, def_yes ? 'Y' : 'y', def_yes ? 'n' : 'N');
    if (!read_answer_line(buf, (int)sizeof buf)) {
        return def_yes;
    }
    trim_newline(buf);
    if (buf[0] == '\0') {
        return def_yes;
    }
    if (buf[0] == 'y' || buf[0] == 'Y') {
        return 1;
    }
    if (buf[0] == 'n' || buf[0] == 'N') {
        return 0;
    }
    return def_yes;
}

static int
prompt_int(const char* q, int def_val, int min_val, int max_val) {
    char buf[64];
    DSD_FPRINTF(stderr, "%s [%d]: ", q, def_val);
    if (!read_answer_line(buf, (int)sizeof buf)) {
        return def_val;
    }
    trim_newline(buf);
    if (buf[0] == '\0') {
        return def_val;
    }
    char* end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) {
        return def_val;
    }
    if (v < min_val) {
        v = min_val;
    }
    if (v > max_val) {
        v = max_val;
    }
    return (int)v;
}

static void
prompt_string(const char* q, const char* def_val, char* out, size_t out_sz) {
    char buf[1024];
    if (!out || out_sz == 0) {
        return;
    }
    DSD_FPRINTF(stderr, "%s [%s]: ", q, (def_val && *def_val) ? def_val : "");
    if (!read_answer_line(buf, (int)sizeof buf)) {
        if (def_val) {
            DSD_SNPRINTF(out, out_sz, "%s", def_val);
        } else {
            out[0] = '\0';
        }
        return;
    }
    trim_newline(buf);
    if (buf[0] == '\0') {
        if (def_val) {
            DSD_SNPRINTF(out, out_sz, "%s", def_val);
        } else {
            out[0] = '\0';
        }
        return;
    }
    DSD_SNPRINTF(out, out_sz, "%s", buf);
}

static int
interactive_choose_input_source(void) {
    DSD_FPRINTF(stderr, "\nChoose input source:\n");
    DSD_FPRINTF(stderr, "  1) PulseAudio (mic/loopback) [default]\n");
    DSD_FPRINTF(stderr, "  2) RTL-SDR USB dongle\n");
    DSD_FPRINTF(stderr, "  3) rtl_tcp (network RTL-SDR)\n");
    DSD_FPRINTF(stderr, "  4) File (WAV/BIN)\n");
    DSD_FPRINTF(stderr, "  5) TCP audio (7355)\n");
    DSD_FPRINTF(stderr, "  6) UDP audio (7355)\n");
    return prompt_int("Selection", 1, 1, 6);
}

/* The DSP bandwidth an RTL-SDR or rtl_tcp spec's bandwidth field runs at, read as startup reads it (an unsupported
   value runs at 48 kHz). The wizard keeps it in the options with the spec it writes, so its AM entry can hold the AM
   channel to it (interactive_am_refused()). */
static int
interactive_dsp_bw_khz(int bw) {
    return dsd_analog_rtl_dsp_bw_or_default(bw);
}

/* The DSP bandwidth question, naming the selectable bandwidths (dsd_analog_rtl_dsp_bw_list()). */
static int
prompt_dsp_bw_khz(void) {
    char list[64];
    char question[96];
    (void)dsd_analog_rtl_dsp_bw_list(DSD_ANALOG_RTL_DSP_BW_MAX_KHZ, list, sizeof list);
    DSD_SNPRINTF(question, sizeof question, "DSP bandwidth (kHz: %s)", list);
    return prompt_int(question, DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ, 4, DSD_ANALOG_RTL_DSP_BW_MAX_KHZ);
}

#ifdef USE_RTLSDR
/* The RTL-SDR question: an index or a USB serial, read as `-i rtl:<dev>` reads its device field
   (dsd_rtl_device_field_parse()), written to @p out as that field (dsd_rtl_device_field_format(): `serial=<sn>` for a
   serial, so one of digits stays a serial). Enter answers index 0; an answer that names neither says what to enter and
   is asked again (end of input answers with the default). The answer field holds `serial=` and the longest serial, so
   a longer one is refused, never cut into another serial. */
static void
prompt_rtl_device(char* out, size_t out_size) {
    for (;;) {
        char answer[DSD_RTL_SERIAL_MAX + 9];
        prompt_string("RTL device (index or serial)", "0", answer, sizeof answer);
        int index = 0;
        char serial[DSD_RTL_SERIAL_MAX + 1];
        serial[0] = '\0';
        const dsd_rtl_dev_kind kind = dsd_rtl_device_field_parse(answer, &index, serial, sizeof serial);
        if (kind != DSD_RTL_DEV_INVALID
            && dsd_rtl_device_field_format(index, kind == DSD_RTL_DEV_SERIAL ? serial : NULL, out, out_size) == 0) {
            return;
        }
        DSD_FPRINTF(stderr, "Enter an index like 0 or a serial like 00000001.\n");
    }
}
#endif

static void
interactive_configure_rtl_input(dsd_opts* opts, int* src) {
#ifdef USE_RTLSDR
    char freq[64];
    prompt_string("Center frequency in Hz (K/M/G suffix ok, e.g., 851.375M or 851375000)", "", freq, sizeof freq);
    if (freq[0] == '\0') {
        LOG_WARN("WARNING: No frequency entered; falling back to PulseAudio input.\n");
        *src = 1;
        return;
    }
    char dev[DSD_RTL_SERIAL_MAX + 16];
    prompt_rtl_device(dev, sizeof dev);
    int gain = prompt_int("RTL gain (dB)", 22, 0, 60);
    int ppm = prompt_int("PPM error", 0, -200, 200);
    int bw = prompt_dsp_bw_khz();
    int sql = prompt_int("Squelch (0=off; negative dB ok via CLI later)", 0, -1000, 100000);
    int vol = prompt_int("Monitor gain multiplier (1..3)", 1, 1, 3);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtl:%s:%s:%d:%d:%d:%d:%d", dev, freq, gain, ppm, bw,
                 sql, vol);
    dsd_opts_set_rtl_dsp_bw(opts, interactive_dsp_bw_khz(bw), DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
#else
    (void)opts;
    LOG_WARN("WARNING: RTL-SDR support not enabled in this build.\n");
    *src = 1;
#endif
}

static void
interactive_configure_rtltcp_input(dsd_opts* opts) {
    char host[128];
    prompt_string("rtl_tcp host", "127.0.0.1", host, sizeof host);
    int port = prompt_int("rtl_tcp port", 1234, 1, 65535);
    char freq[64];
    prompt_string("Center frequency in Hz (K/M/G suffix ok, optional — Enter to skip)", "", freq, sizeof freq);
    if (freq[0] == '\0') {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtltcp:%s:%d", host, port);
        return;
    }
    int gain = prompt_int("RTL gain (dB)", 22, 0, 60);
    int ppm = prompt_int("PPM error", 0, -200, 200);
    int bw = prompt_dsp_bw_khz();
    int sql = prompt_int("Squelch (0=off)", 0, -1000, 100000);
    int vol = prompt_int("Monitor gain multiplier (1..3)", 1, 1, 3);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtltcp:%s:%d:%s:%d:%d:%d:%d:%d", host, port, freq,
                 gain, ppm, bw, sql, vol);
    dsd_opts_set_rtl_dsp_bw(opts, interactive_dsp_bw_khz(bw), DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
}

/* Whether @p path, entered as a file, reads as an input a file input cannot start: an I/Q replay, an I/Q stream or
   the IF audio input, its scheme in any case, as -i and a config's file_path read it (issue #947,
   dsd_user_config_file_path_is_input_spec()). Only the scheme is read: the copy holds every scheme and its ':'. */
static int
interactive_file_names_an_input(const char* path) {
    char scheme[32];
    DSD_SNPRINTF(scheme, sizeof scheme, "%s", path);
    dsd_input_spec_normalize_scheme(scheme);
    /* A name starting with '-' (other than '-', stdin) is no input either (issue #1037). */
    return dsd_opts_audio_in_dev_is_iqreplay_spec(scheme) || dsd_opts_audio_in_dev_is_iqtcp_spec(scheme)
           || dsd_opts_audio_in_dev_is_iqudp_spec(scheme) || dsd_opts_audio_in_dev_is_if_audio_spec(scheme)
           || dsd_input_file_path_is_dash_name(path);
}

static void
interactive_configure_file_input(dsd_opts* opts, int* src) {
    char path[1024];
    for (;;) {
        prompt_string("Path to WAV/BIN/RAW/SYM file", "", path, sizeof path);
        if (path[0] == '\0' || !interactive_file_names_an_input(path)) {
            break;
        }
        DSD_FPRINTF(stderr, "\"%s\" does not open as a file here; for a file of that name, enter ./%s\n", path, path);
    }
    if (path[0] == '\0') {
        LOG_WARN("WARNING: No file provided; falling back to PulseAudio input.\n");
        *src = 1;
        return;
    }
    int sr = prompt_int("Sample rate for WAV/RAW (48000 or 96000)", 48000, 8000, 192000);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", path);
    /* The rate entered here is the file's: a config's staged file rate gives way, as it does to -s. The rate only: the
       symbol timing is converted once, when the file opens (issue #1027). */
    dsd_opts_clear_staged_file_sample_rate(opts);
    dsd_opts_apply_input_sample_rate(opts, sr);
}

static void
interactive_configure_tcp_input(dsd_opts* opts) {
    char host[128];
    prompt_string("TCP host", "127.0.0.1", host, sizeof host);
    int port = prompt_int("TCP port", 7355, 1, 65535);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "tcp:%s:%d", host, port);
}

static void
interactive_configure_udp_input(dsd_opts* opts) {
    char addr[64];
    prompt_string("UDP bind address", "127.0.0.1", addr, sizeof addr);
    int port = prompt_int("UDP port", 7355, 1, 65535);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "udp:%s:%d", addr, port);
}

static void
interactive_configure_input_source(dsd_opts* opts, int* src) {
    switch (*src) {
        case 2: interactive_configure_rtl_input(opts, src); break;
        case 3: interactive_configure_rtltcp_input(opts); break;
        case 4: interactive_configure_file_input(opts, src); break;
        case 5: interactive_configure_tcp_input(opts); break;
        case 6: interactive_configure_udp_input(opts); break;
        case 1:
        default: break;
    }
}

/* The wizard's AM entry. Whether the configured source delivers I/Q is the shared pre-open rule
   (dsd_decode_mode_input_spec_is_iq()) applied to the input it has just configured: of its sources only RTL-SDR and
   rtl_tcp do (an RTL-SDR choice on a build without RTL-SDR support falls back to PulseAudio); PulseAudio, files and
   network audio arrive demodulated. */
#define INTERACTIVE_MODE_AM    15
/* The wizard's last entry. */
#define INTERACTIVE_MODE_TETRA 16

static int
interactive_prompt_decode_mode(void) {
    DSD_FPRINTF(stderr, "\nWhat do you want to decode?\n");
    DSD_FPRINTF(stderr, "  1) Auto (all digital modes) [default]\n");
    DSD_FPRINTF(stderr, "  2) P25 Phase 1 only\n");
    DSD_FPRINTF(stderr, "  3) P25 Phase 2 only\n");
    DSD_FPRINTF(stderr, "  4) DMR\n");
    DSD_FPRINTF(stderr, "  5) NXDN48 (6.25 kHz)\n");
    DSD_FPRINTF(stderr, "  6) NXDN96 (12.5 kHz)\n");
    DSD_FPRINTF(stderr, "  7) X2-TDMA\n");
    DSD_FPRINTF(stderr, "  8) YSF\n");
    DSD_FPRINTF(stderr, "  9) D-STAR\n");
    DSD_FPRINTF(stderr, " 10) EDACS/ProVoice (std/net)\n");
    DSD_FPRINTF(stderr, " 11) dPMR\n");
    DSD_FPRINTF(stderr, " 12) M17\n");
    DSD_FPRINTF(stderr, " 13) P25 + DMR (TDMA)\n");
    DSD_FPRINTF(stderr, " 14) Analog monitor (passive)\n");
    DSD_FPRINTF(stderr, " 15) AM receiver (I/Q inputs)\n");
    DSD_FPRINTF(stderr, " 16) TETRA (pi/4-DQPSK, 18 kHz)\n");
    return prompt_int("Selection", 1, 1, INTERACTIVE_MODE_TETRA);
}

/* Why AM cannot run on the source the wizard configured, written to @p err; 0 when it can. Beyond the I/Q, its channel
   (the configured AM width, or the 6 kHz default) has to fit the DSP bandwidth that source runs at, which startup holds
   it to before the device opens (dsd_engine_setup_check_analog_width()): the bandwidth the wizard just read for an
   RTL-SDR or rtl_tcp spec, or the one the options hold for an rtl_tcp source given no centre frequency. At a 4 or
   6 kHz DSP bandwidth no AM width fits, so the wizard says so here rather than finishing a setup that stops at start. */
static int
interactive_am_refused(const dsd_opts* opts, char* err, size_t err_size) {
    if (!dsd_decode_mode_input_spec_is_iq(opts)) {
        DSD_SNPRINTF(err, err_size, "%s", DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT);
        return 1;
    }
    const int width_hz = dsd_analog_width_effective_hz(DSD_ANALOG_DEMOD_AM, opts->analog_am_bandwidth_hz);
    const int rate_hz = interactive_dsp_bw_khz(opts->rtl_dsp_bw_khz) * 1000;
    return dsd_analog_width_check(DSD_ANALOG_DEMOD_AM, width_hz, rate_hz, err, err_size) != 0;
}

/* Why the wizard's @p mode cannot run on the source it configured, written to @p err; 0 when it can. AM is held to the
   I/Q and the DSP bandwidth (interactive_am_refused()); TETRA needs an I/Q radio input or a symbol capture file, since
   its pi/4-DQPSK symbols cannot be read from demodulated audio (dsd_decode_mode_runs_on_input_spec()). */
static int
interactive_mode_refused(int mode, const dsd_opts* opts, char* err, size_t err_size) {
    if (mode == INTERACTIVE_MODE_AM) {
        return interactive_am_refused(opts, err, err_size);
    }
    if (mode == INTERACTIVE_MODE_TETRA && !dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_TETRA, opts)) {
        DSD_SNPRINTF(err, err_size, "%s", DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT);
        return 1;
    }
    return 0;
}

/* A mode the configured source cannot run is refused with the reason and asked again (end of input answers with the
   default). */
static int
interactive_choose_decode_mode(const dsd_opts* opts) {
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    int mode = interactive_prompt_decode_mode();
    while (interactive_mode_refused(mode, opts, err, sizeof err)) {
        DSD_FPRINTF(stderr, "%s.\n", err);
        mode = interactive_prompt_decode_mode();
    }
    return mode;
}

/* Writes the DSP bandwidth @p khz into the RTL-SDR or rtl_tcp spec the wizard made, which ends in it, the squelch and
   the monitor gain; 0 for an rtl_tcp spec without a frequency, which has none of them. */
static int
interactive_spec_set_dsp_bw(dsd_opts* opts, int khz) {
    char parts[sizeof opts->audio_in_dev];
    char* first[1];
    if (dsd_spec_split_fields(opts->audio_in_dev, parts, sizeof parts, first, 1U) <= 3) {
        return 0;
    }
    char spec[sizeof opts->audio_in_dev];
    DSD_SNPRINTF(spec, sizeof spec, "%s", opts->audio_in_dev);
    char* ends[3] = {NULL, NULL, NULL}; /* the ':' before the monitor gain, the squelch and the bandwidth */
    for (size_t i = 0; i < 3U; i++) {
        ends[i] = strrchr(spec, ':');
        if (ends[i] == NULL) {
            return 0;
        }
        *ends[i] = '\0';
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s:%d:%s:%s", spec, khz, ends[1] + 1, ends[0] + 1);
    return 1;
}

/* Whether TETRA runs on the RTL-SDR or rtl_tcp spec that was typed as a file, at the bandwidth it names or else at the
   preset's. */
static int
interactive_typed_spec_runs_tetra(const dsd_opts* opts) {
    dsd_opts* typed = (dsd_opts*)malloc(sizeof *typed);
    if (typed == NULL) {
        return 1; /* the start says it then */
    }
    DSD_MEMCPY(typed, opts, sizeof *typed);
    typed->rtl_dsp_bw_khz = DSD_TETRA_DSP_BW_KHZ;
    (void)dsd_rtl_input_spec_apply(typed);
    const int runs = dsd_tetra_dsp_rate_runs(interactive_dsp_bw_khz(typed->rtl_dsp_bw_khz) * 1000);
    DSD_SECURE_ZERO(typed, sizeof *typed);
    free(typed);
    return runs;
}

/* TETRA decodes nothing at the 48 kHz that the bandwidth question proposes, before the mode is known: on a radio at a
   rate it cannot run at, it gets its own. An rtl_tcp source without a frequency has the bandwidth in the options alone,
   as -fT leaves it there. A spec that was typed as a file (@p asked is 0) stays as it is. */
static void
interactive_set_tetra_dsp_bw(dsd_opts* opts, int asked) {
    if (!dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)
        && !dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)) {
        return;
    }
    if (!asked) {
        if (!interactive_typed_spec_runs_tetra(opts)) {
            DSD_FPRINTF(stderr, "TETRA needs a DSP bandwidth of %d kHz, which this input does not have.\n",
                        DSD_TETRA_DSP_BW_KHZ);
        }
        return;
    }
    if (dsd_tetra_dsp_rate_runs(interactive_dsp_bw_khz(opts->rtl_dsp_bw_khz) * 1000)) {
        return;
    }
    const int in_spec = interactive_spec_set_dsp_bw(opts, DSD_TETRA_DSP_BW_KHZ);
    dsd_opts_set_rtl_dsp_bw(opts, DSD_TETRA_DSP_BW_KHZ,
                            in_spec ? DSD_RTL_DSP_BW_SOURCE_EXPLICIT : DSD_RTL_DSP_BW_SOURCE_PRESET);
    DSD_FPRINTF(stderr, "TETRA needs a DSP bandwidth of %d kHz: it is set to that.\n", DSD_TETRA_DSP_BW_KHZ);
}

/* The wizard's menu numbers, in menu order (0 is not an entry). A table, so a new entry adds a row. */
static const dsdneoUserDecodeMode k_interactive_menu_modes[] = {
    DSDCFG_MODE_UNSET,    DSDCFG_MODE_AUTO,   DSDCFG_MODE_P25P1,  DSDCFG_MODE_P25P2, DSDCFG_MODE_DMR,
    DSDCFG_MODE_NXDN48,   DSDCFG_MODE_NXDN96, DSDCFG_MODE_X2TDMA, DSDCFG_MODE_YSF,   DSDCFG_MODE_DSTAR,
    DSDCFG_MODE_EDACS_PV, DSDCFG_MODE_DPMR,   DSDCFG_MODE_M17,    DSDCFG_MODE_TDMA,  DSDCFG_MODE_ANALOG,
    DSDCFG_MODE_AM,       DSDCFG_MODE_TETRA,
};
_Static_assert(sizeof k_interactive_menu_modes / sizeof k_interactive_menu_modes[0] == INTERACTIVE_MODE_TETRA + 1,
               "every wizard entry maps to a decode mode");

static dsdneoUserDecodeMode
interactive_mode_to_decode_mode(int mode) {
    if (mode < 1 || mode > INTERACTIVE_MODE_TETRA) {
        return DSDCFG_MODE_UNSET;
    }
    return k_interactive_menu_modes[mode];
}

/* The entries that can follow calls off a control channel. TETRA is one: -fT decodes a trunked (TMO) network, whose
   call following needs the trunking answer, as well as direct mode (DMO), which is not trunked and keeps the
   question's default, No. */
static int
interactive_mode_supports_trunk(int mode) {
    switch (mode) {
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6:
        case 10:
        case 13:
        case INTERACTIVE_MODE_TETRA: return 1;
        default: return 0;
    }
}

/* A map that fails to import part way (a row the importer refuses, a key file it refuses) has its earlier rows in
   @p state already, and the engine imports no map over one it holds: the setup stops there, as -C does (issue #1037),
   rather than start on part of the map. Returns 0, or -1 when the setup must stop. */
static int
interactive_maybe_import_channel_map(dsd_opts* opts, dsd_state* state) {
    char cpath[1024];
    prompt_string("Channel map CSV path (optional)", "", cpath, sizeof cpath);
    if (cpath[0] == '\0') {
        return 0;
    }
    if (!path_is_regular_file(cpath)) {
        LOG_WARN("WARNING: Channel map file not found: %s — skipping import.\n", cpath);
        return 0;
    }
    DSD_STRNCPY(opts->chan_in_file, cpath, sizeof opts->chan_in_file - 1);
    opts->chan_in_file[sizeof opts->chan_in_file - 1] = '\0';
    if (csvChanImport(opts, state) != 0) {
        LOG_ERROR("Failed to import channel map from %s; setup stopped.\n", opts->chan_in_file);
        return -1;
    }
    LOG_INFO("NOTICE: Imported channel map from %s\n", opts->chan_in_file);
    dsd_scan_option_baseline configured;
    dsd_scan_option_baseline_configured(opts, state, &configured);
    csvChanWarnUnreachableNames(state, &configured);
    return 0;
}

static void
interactive_maybe_import_group_list(dsd_opts* opts, dsd_state* state) {
    char gpath[1024];
    prompt_string("Group list CSV path (optional)", "", gpath, sizeof gpath);
    if (gpath[0] == '\0') {
        return;
    }
    if (!path_is_regular_file(gpath)) {
        LOG_WARN("WARNING: Group list file not found: %s — skipping import.\n", gpath);
        return;
    }
    DSD_STRNCPY(opts->group_in_file, gpath, sizeof opts->group_in_file - 1);
    opts->group_in_file[sizeof opts->group_in_file - 1] = '\0';
    if (csvGroupImport(opts, state) == 0) {
        LOG_INFO("NOTICE: Imported group list from %s\n", opts->group_in_file);
    } else {
        LOG_WARN("WARNING: Failed to import group list from %s\n", opts->group_in_file);
    }
    if (prompt_yes_no("Use group list as allow/white list?", 0)) {
        opts->trunk_use_allow_list = 1;
        LOG_INFO("NOTICE: Allow/white list: Enabled.\n");
    }
}

static int
interactive_maybe_configure_trunking(int mode, int src, dsd_opts* opts, dsd_state* state) {
    if (!interactive_mode_supports_trunk(mode) || (src != 2 && src != 3 && src != 5)) {
        return 0;
    }
    if (!prompt_yes_no("Is this a trunked system?", 0)) {
        return 0;
    }
    opts->trunk_enable = 1;
    opts->scanner_mode = 0;
    if (src == 5) {
        if (opts->rigctlportno == 0) {
            opts->rigctlportno = 4532;
        }
        opts->use_rigctl = 1;
    }
    LOG_INFO("NOTICE: Trunking: Enabled.\n");
    if (interactive_maybe_import_channel_map(opts, state) != 0) {
        return -1;
    }
    interactive_maybe_import_group_list(opts, state);
    return 0;
}

static void
interactive_maybe_configure_output(dsd_opts* opts, int src) {
    if (src == 1) {
        return;
    }
    if (prompt_yes_no("Use PulseAudio for output?", 1)) {
        dsd_bootstrap_choose_audio_output(opts);
        return;
    }
    if (prompt_yes_no("Mute audio output (null sink)?", 0)) {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "null");
    }
}

static void
interactive_maybe_enable_terminal_frontend(dsd_opts* opts) {
#if DSD_RUNTIME_HAS_TERMINAL_UI
    int want_terminal = prompt_yes_no("Enable terminal frontend (--frontend terminal)?", 1);
    if (want_terminal) {
        opts->frontend_kind = DSD_FRONTEND_TERMINAL;
    }
#else
    if (opts) {
        opts->frontend_kind = DSD_FRONTEND_NONE;
    }
#endif
}

int
dsd_bootstrap_interactive(dsd_opts* opts, dsd_state* state) {
    if (!dsd_isatty(DSD_STDIN_FILENO) || !dsd_isatty(DSD_STDOUT_FILENO)) {
        // Non-interactive environment: keep defaults
        return 0;
    }

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    if (cfg && cfg->no_bootstrap_enable) {
        return 0;
    }

    LOG_INFO("NOTICE: Starting interactive setup.\n");
    LOG_INFO("NOTICE: Press Enter to accept defaults in [brackets].\n");

    first_question_comes();
    int src = interactive_choose_input_source();
    interactive_configure_input_source(opts, &src);

    if (src == 1) {
        LOG_INFO("NOTICE: PulseAudio selected; choose devices.\n");
        dsd_bootstrap_choose_audio_input(opts);
        dsd_bootstrap_choose_audio_output(opts);
    }

    int mode = interactive_choose_decode_mode(opts);
    dsdneoUserDecodeMode decode_mode = interactive_mode_to_decode_mode(mode);
    if (decode_mode == DSDCFG_MODE_TETRA) {
        interactive_set_tetra_dsp_bw(opts, src == 2 || src == 3);
    }
    if (decode_mode != DSDCFG_MODE_UNSET) {
        (void)dsd_apply_decode_mode_preset(decode_mode, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, opts, state);
        /* On its own timing, not the timing of a preset the command line or the config gave before (issue #1027). */
        (void)dsd_decode_mode_set_start_symbol_timing(decode_mode, opts, state);
    }

    if (interactive_maybe_configure_trunking(mode, src, opts, state) != 0) {
        return -1;
    }
    interactive_maybe_configure_output(opts, src);
    interactive_maybe_enable_terminal_frontend(opts);

    LOG_INFO("NOTICE: Interactive setup complete.\n");
    return 0;
}
